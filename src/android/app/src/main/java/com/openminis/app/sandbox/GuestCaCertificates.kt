// Portions adapted from OpenMinis-Linux (https://github.com/tall-1997/OpenMinis-Linux, GPL-3.0).
package com.openminis.app.sandbox

import java.io.ByteArrayInputStream
import java.io.File
import java.nio.file.Files
import java.security.KeyStore
import java.security.MessageDigest
import java.security.cert.CertificateFactory
import java.security.cert.X509Certificate
import java.util.Base64

/**
 * The phone's user-installed CA certificates (Settings → Security →
 * Encryption & credentials → Install a certificate → CA certificate), made
 * trusted inside the Arch Linux ARM guest as well.
 *
 * The app itself already trusts them (network_security_config.xml has
 * `<certificates src="user" />`), but the guest has its own trust store, so
 * curl, git, pacman, pip or Python behind a corporate TLS proxy or a
 * debugging proxy such as mitmproxy failed with "unable to get local issuer
 * certificate". The guest's Mozilla roots come from Arch's own
 * `ca-certificates` package; only the user's CAs are added.
 *
 * How, on Arch:
 *  1. Each user CA is written as a PEM anchor to
 *     /etc/ca-certificates/trust-source/anchors/minis-user-<fp>.crt
 *     (anchors with that prefix that are no longer on the phone are deleted).
 *     This is where `update-ca-trust` (p11-kit `trust extract`) takes local
 *     anchors from, so they also survive every later regeneration, such as
 *     the pacman hook that runs when `ca-certificates` is upgraded.
 *  2. Straight away, host-side, the PEMs are also appended in a marked block
 *     to the extracted bundle (/etc/ca-certificates/extracted/tls-ca-bundle.pem,
 *     which /etc/ssl/certs/ca-certificates.crt and /etc/ssl/cert.pem link
 *     to), so HTTPS works from the first command, with no guest process.
 *  3. When the set of user CAs differs from the one `update-ca-trust` last
 *     ran for (a hash in [APPLIED_MARKER]), the app runs `update-ca-trust
 *     extract` once in the guest, in the background (see
 *     PRootKernel.syncUserCaCertificates). That regenerates every format
 *     (bundle, OpenSSL hash dir, Java keystore) and drops a removed CA. If it
 *     cannot run under PRoot, the appended block from step 2 stays.
 *
 * Also writes all user CAs into one file, [USER_BUNDLE], for
 * NODE_EXTRA_CA_CERTS: Node.js ignores the system store and only reads its
 * own Mozilla copy plus that variable.
 *
 * Everything here is plain JVM: the AndroidCAStore read fails off-device and
 * returns nothing. Unit-tested directly.
 */
object GuestCaCertificates {

    /** Rootfs-relative Arch local-anchor directory read by update-ca-trust. */
    const val ANCHOR_DIR = "etc/ca-certificates/trust-source/anchors"

    /** File-name prefix of the anchors this app owns; others are never touched. */
    const val ANCHOR_PREFIX = "minis-user-"

    /** Rootfs-relative file with every user CA, for NODE_EXTRA_CA_CERTS. */
    const val USER_BUNDLE = "etc/ca-certificates/minis-user-cas.pem"

    /** Guest path of [USER_BUNDLE]. */
    const val USER_BUNDLE_GUEST_PATH = "/$USER_BUNDLE"

    /** Hash of the CA set `update-ca-trust` last ran for. */
    const val APPLIED_MARKER = "etc/ca-certificates/.minis-user-ca-applied"

    /**
     * Bundles patched host-side, in order. A symlink is skipped (Arch's
     * /etc/ssl/certs/ca-certificates.crt links to the first one); the second
     * only matters on a rootfs where it is a regular file.
     */
    val BUNDLE_FILES = listOf(
        "etc/ca-certificates/extracted/tls-ca-bundle.pem",
        "etc/ssl/certs/ca-certificates.crt",
    )

    const val BLOCK_BEGIN = "# minis-user-ca begin: the phone's user CA certificates, rewritten by the app"
    const val BLOCK_END = "# minis-user-ca end"

    /** AndroidCAStore alias prefix of user-installed CAs ("system:" for the built-in ones). */
    const val USER_ALIAS_PREFIX = "user:"

    /** Where Android keeps user CAs (DER, one per file); usually not readable by apps. */
    const val HOST_USER_CA_DIR = "/data/misc/user/0/cacerts-added"

    /**
     * Run in the guest when the CA set changed. Exit 127: no update-ca-trust
     * in this rootfs (ca-certificates-utils removed); the appended block stays.
     */
    const val GUEST_UPDATE_COMMAND =
        "command -v update-ca-trust >/dev/null 2>&1 || exit 127; update-ca-trust extract"

    private val pemRegex = Regex(
        "-----BEGIN CERTIFICATE-----\\s+([A-Za-z0-9+/=\\r\\n]+?)\\s*-----END CERTIFICATE-----",
    )

    fun sha256Hex(bytes: ByteArray): String =
        MessageDigest.getInstance("SHA-256").digest(bytes).joinToString("") { "%02x".format(it) }

    /** SHA-256 of the DER encoding; identifies a certificate across formats. */
    fun fingerprint(der: ByteArray): String = sha256Hex(der)

    /** PEM text of one DER certificate, 64-column base64, newline-terminated. */
    fun pemEncode(der: ByteArray): String {
        val b64 = Base64.getEncoder().encodeToString(der)
        val sb = StringBuilder(b64.length + b64.length / 64 + 64)
        sb.append("-----BEGIN CERTIFICATE-----\n")
        var i = 0
        while (i < b64.length) {
            sb.append(b64, i, minOf(i + 64, b64.length)).append('\n')
            i += 64
        }
        sb.append("-----END CERTIFICATE-----\n")
        return sb.toString()
    }

    /** Every PEM certificate block in [text], normalised to `\n` line ends. */
    fun parsePemBlocks(text: String): List<String> =
        pemRegex.findAll(text).map { it.value.replace("\r\n", "\n") }.toList()

    fun derFromPem(pem: String): ByteArray? {
        val b64 = pem
            .replace("-----BEGIN CERTIFICATE-----", "")
            .replace("-----END CERTIFICATE-----", "")
            .replace(Regex("\\s"), "")
        if (b64.isEmpty()) return null
        return try {
            Base64.getDecoder().decode(b64)
        } catch (_: IllegalArgumentException) {
            null
        }
    }

    /** Fingerprints of every certificate in a PEM bundle. */
    fun bundleFingerprints(text: String): Set<String> =
        parsePemBlocks(text).mapNotNullTo(HashSet()) { pem -> derFromPem(pem)?.let(::fingerprint) }

    /** DER certificates keyed by fingerprint; the first copy of each wins, order kept. */
    fun unique(ders: List<ByteArray>): LinkedHashMap<String, ByteArray> {
        val out = LinkedHashMap<String, ByteArray>()
        for (der in ders) out.putIfAbsent(fingerprint(der), der)
        return out
    }

    /** The anchor file name for a fingerprint (64 bits of it: no realistic clash among a few user CAs). */
    fun anchorFileName(fingerprint: String): String = "$ANCHOR_PREFIX${fingerprint.take(16)}.crt"

    /** Order-independent hash of a CA set; "v1" changes if the layout ever does. */
    fun setHash(fingerprints: Collection<String>): String =
        sha256Hex(("minis-user-ca v1\n" + fingerprints.distinct().sorted().joinToString("\n")).toByteArray(Charsets.UTF_8))

    /**
     * Whether `update-ca-trust` has to run in the guest. [marker] is the
     * hash it last ran for, or null when it never ran: a fresh rootfs with
     * no user CAs needs nothing, since its bundle is the package's own.
     */
    fun needsGuestUpdate(marker: String?, hash: String, count: Int): Boolean =
        if (marker == null) count > 0 else marker.trim() != hash

    /** Anchor files to write (name → PEM) and to delete (only ours). */
    data class AnchorPlan(val write: Map<String, String>, val delete: List<String>)

    fun planAnchors(existingNames: Collection<String>, certs: Map<String, ByteArray>): AnchorPlan {
        val write = LinkedHashMap<String, String>()
        for ((fp, der) in certs) write[anchorFileName(fp)] = pemEncode(der)
        val delete = existingNames
            .filter { it.startsWith(ANCHOR_PREFIX) && it.endsWith(".crt") && it !in write }
            .sorted()
        return AnchorPlan(write, delete)
    }

    /**
     * [bundle] with the app's block replaced: any earlier block is removed,
     * then [pems] whose certificate the rest of the bundle does not already
     * hold (as after a successful update-ca-trust) are appended in a new one.
     * No PEM left to add: no block at all.
     */
    fun spliceBundle(bundle: String, pems: List<String>): String {
        val kept = StringBuilder(bundle.length)
        var skipping = false
        for (line in bundle.split('\n')) {
            val t = line.trimEnd('\r')
            when {
                t == BLOCK_BEGIN -> skipping = true
                t == BLOCK_END && skipping -> skipping = false
                !skipping -> kept.append(line).append('\n')
            }
        }
        // split() leaves one empty trailing piece for a final '\n'; drop the extra.
        var base = kept.toString()
        if (!bundle.endsWith("\n") && base.endsWith("\n")) base = base.dropLast(1)
        while (base.endsWith("\n\n")) base = base.dropLast(1)

        val present = bundleFingerprints(base)
        val add = pems.filter { pem ->
            val fp = derFromPem(pem)?.let(::fingerprint)
            fp != null && fp !in present
        }.distinctBy { derFromPem(it)?.let(::fingerprint) }
        if (add.isEmpty()) return base
        val sb = StringBuilder(base)
        if (sb.isNotEmpty() && !base.endsWith("\n")) sb.append('\n')
        sb.append(BLOCK_BEGIN).append('\n')
        for (pem in add) {
            sb.append(pem)
            if (!pem.endsWith("\n")) sb.append('\n')
        }
        sb.append(BLOCK_END).append('\n')
        return sb.toString()
    }

    // ── Reading the phone's user CAs ─────────────────────────────────────

    /** User CAs from AndroidCAStore ("user:" aliases). Empty off-device or on error. */
    fun readUserCasFromKeyStore(): List<ByteArray> {
        val out = ArrayList<ByteArray>()
        try {
            val ks = KeyStore.getInstance("AndroidCAStore")
            ks.load(null)
            val aliases = ks.aliases()
            while (aliases.hasMoreElements()) {
                val alias = aliases.nextElement()
                if (!alias.startsWith(USER_ALIAS_PREFIX)) continue
                val cert = ks.getCertificate(alias) as? X509Certificate ?: continue
                runCatching { cert.encoded }.getOrNull()?.let(out::add)
            }
        } catch (_: Throwable) {
            // No AndroidCAStore (JVM tests) or a vendor store that fails to load.
        }
        return out
    }

    /**
     * User CAs from Android's cacerts-added directory, when readable. Files
     * there are DER; PEM text is accepted too. Anything that is not an X.509
     * certificate is skipped.
     */
    fun readUserCasFromDir(dir: File): List<ByteArray> {
        val files = try {
            dir.listFiles()?.filter { it.isFile }?.sortedBy { it.name }
        } catch (_: SecurityException) {
            null
        } ?: return emptyList()
        val factory = CertificateFactory.getInstance("X.509")
        val out = ArrayList<ByteArray>()
        for (f in files) {
            val bytes = runCatching { f.readBytes() }.getOrNull() ?: continue
            if (bytes.size > 256 * 1024) continue
            val text = String(bytes, Charsets.ISO_8859_1)
            val candidates = if (text.contains("-----BEGIN CERTIFICATE-----")) {
                parsePemBlocks(text).mapNotNull(::derFromPem)
            } else {
                listOf(bytes)
            }
            for (der in candidates) {
                val cert = runCatching {
                    factory.generateCertificate(ByteArrayInputStream(der)) as? X509Certificate
                }.getOrNull() ?: continue
                out += cert.encoded
            }
        }
        return out
    }

    /** Every user CA the app can see, de-duplicated by fingerprint. */
    fun readPhoneUserCas(): LinkedHashMap<String, ByteArray> =
        unique(readUserCasFromKeyStore() + readUserCasFromDir(File(HOST_USER_CA_DIR)))

    // ── Writing them into the rootfs (host side) ─────────────────────────

    data class SyncOutcome(
        /** [setHash] of the CA set written. */
        val hash: String,
        val count: Int,
        /** Anchors or the Node bundle were written or deleted. */
        val anchorsChanged: Boolean,
        /** Bundle files whose block was rewritten. */
        val bundlesPatched: Int,
        /** Run [GUEST_UPDATE_COMMAND] in the guest, then [markApplied]. */
        val needsGuestUpdate: Boolean,
    )

    /**
     * Steps 1 and 2 of the class comment, for the CA set [certs]
     * (fingerprint → DER). Idempotent: unchanged files are not rewritten.
     */
    fun syncIntoRootfs(rootfsDir: File, certs: Map<String, ByteArray>): SyncOutcome {
        var changed = false
        val anchorDir = File(rootfsDir, ANCHOR_DIR)
        if (certs.isNotEmpty() || anchorDir.isDirectory) {
            anchorDir.mkdirs()
            setWorldReadable(anchorDir, dir = true)
            val plan = planAnchors(anchorDir.list()?.toList().orEmpty(), certs)
            for (name in plan.delete) {
                if (File(anchorDir, name).delete()) changed = true
            }
            for ((name, pem) in plan.write) {
                if (writeIfDifferent(File(anchorDir, name), pem)) changed = true
            }
        }

        val pems = certs.values.map(::pemEncode)
        val userBundle = File(rootfsDir, USER_BUNDLE)
        if (pems.isEmpty()) {
            if (userBundle.delete()) changed = true
        } else if (writeIfDifferent(userBundle, pems.joinToString(""))) {
            changed = true
        }

        var patched = 0
        for (rel in BUNDLE_FILES) {
            val f = File(rootfsDir, rel)
            if (Files.isSymbolicLink(f.toPath()) || !f.isFile) continue
            val text = runCatching { f.readText() }.getOrNull() ?: continue
            if (writeIfDifferent(f, spliceBundle(text, pems))) patched++
        }

        val hash = setHash(certs.keys)
        val marker = File(rootfsDir, APPLIED_MARKER).takeIf { it.isFile }
            ?.let { runCatching { it.readText() }.getOrNull() }
        return SyncOutcome(
            hash = hash,
            count = certs.size,
            anchorsChanged = changed,
            bundlesPatched = patched,
            needsGuestUpdate = needsGuestUpdate(marker, hash, certs.size),
        )
    }

    /** Record that update-ca-trust has run for [hash]. */
    fun markApplied(rootfsDir: File, hash: String) {
        val f = File(rootfsDir, APPLIED_MARKER)
        f.parentFile?.mkdirs()
        f.writeText(hash + "\n")
    }

    /** Write [text] unless the file already holds exactly it. True when written. */
    private fun writeIfDifferent(f: File, text: String): Boolean {
        if (f.isFile && runCatching { f.readText() }.getOrNull() == text) return false
        f.parentFile?.mkdirs()
        // Never write through a link the guest (or an older build) left there.
        if (Files.isSymbolicLink(f.toPath())) f.delete()
        f.writeText(text)
        setWorldReadable(f, dir = false)
        return true
    }

    /**
     * Android's umask is 0077. PRoot -0 reads as the app uid either way, but
     * a guest tool that drops to another user (or checks the mode) must still
     * see a readable CA file.
     */
    private fun setWorldReadable(f: File, dir: Boolean) {
        f.setReadable(true, false)
        if (dir) f.setExecutable(true, false)
    }
}
