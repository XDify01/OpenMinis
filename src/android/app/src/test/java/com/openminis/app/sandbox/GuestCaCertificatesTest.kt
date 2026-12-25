package com.openminis.app.sandbox

import com.openminis.app.ProductionSources
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotEquals
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File
import java.nio.file.Files
import java.nio.file.Paths

/**
 * The phone's user CA certificates become trust anchors in the Arch guest
 * (/etc/ca-certificates/trust-source/anchors), are spliced into the
 * extracted bundle straight away, and update-ca-trust runs only when the set
 * changed.
 */
class GuestCaCertificatesTest {

    @get:Rule
    val tmp = TemporaryFolder()

    // Two throwaway self-signed EC test CAs ("Minis Test CA a" / "b"); their keys were discarded.
    private val pemA = """
        -----BEGIN CERTIFICATE-----
        MIIBizCCATGgAwIBAgIUTIQ7+CbrU19fUp1c9BSnrSJkE9cwCgYIKoZIzj0EAwIw
        GjEYMBYGA1UEAwwPTWluaXMgVGVzdCBDQSBhMCAXDTI2MTIyNTE2MDU1MVoYDzIx
        MjYxMjAxMTYwNTUxWjAaMRgwFgYDVQQDDA9NaW5pcyBUZXN0IENBIGEwWTATBgcq
        hkjOPQIBBggqhkjOPQMBBwNCAAQWGR64IFydmbYMZgMq0Xpvea2THnZ0HBCiabiK
        umhlBcrxjphD+eMUa9o+siK0uGJAfgGxIAVMEoi1GMVUtxlDo1MwUTAdBgNVHQ4E
        FgQUFje06M4A60sLaNysPTp8PRK2FsYwHwYDVR0jBBgwFoAUFje06M4A60sLaNys
        PTp8PRK2FsYwDwYDVR0TAQH/BAUwAwEB/zAKBggqhkjOPQQDAgNIADBFAiEA+PYU
        Kg+hY/GkA3UNAcAjEWIFCs9XrB/vZAydWHVPiU8CIDhL7P1nLh3r+fMSftCeyEYG
        uMEAEDFt7olilr7/euql
        -----END CERTIFICATE-----
    """.trimIndent() + "\n"

    private val pemB = """
        -----BEGIN CERTIFICATE-----
        MIIBjDCCATGgAwIBAgIUP3YDNUWcLwaJ9xHGYnz+gMnsftIwCgYIKoZIzj0EAwIw
        GjEYMBYGA1UEAwwPTWluaXMgVGVzdCBDQSBiMCAXDTI2MTIyNTE2MDU1MVoYDzIx
        MjYxMjAxMTYwNTUxWjAaMRgwFgYDVQQDDA9NaW5pcyBUZXN0IENBIGIwWTATBgcq
        hkjOPQIBBggqhkjOPQMBBwNCAAThvt0AtkJdqLJxLqSrGqrAuWzf6Y/1wz6QlX3L
        CDp73iyLAX1ILRjDWkbDwbLu5kYiejAtF5OCzR3T015WYdVRo1MwUTAdBgNVHQ4E
        FgQUA90paoweZ6dLTKVna1NW8b3TQVMwHwYDVR0jBBgwFoAUA90paoweZ6dLTKVn
        a1NW8b3TQVMwDwYDVR0TAQH/BAUwAwEB/zAKBggqhkjOPQQDAgNJADBGAiEA7BSg
        kO+D5hex08rNR9ny5UwUppAxpVIPHNA6n1Di9GoCIQCfCeO36rLstiliW0OhIaAT
        bgr2jJLScFKIj+jWSLM3dA==
        -----END CERTIFICATE-----
    """.trimIndent() + "\n"

    private val derA get() = GuestCaCertificates.derFromPem(pemA)!!
    private val derB get() = GuestCaCertificates.derFromPem(pemB)!!

    private val fpA = "2462d7fe1aeca63130850f9bf845ecd4d190669b94648a5e0a89e1a26cf91033"

    // ── PEM / fingerprints ──────────────────────────────────────────────

    @Test
    fun `fingerprint is the SHA-256 of the DER`() {
        assertEquals(fpA, GuestCaCertificates.fingerprint(derA))
    }

    @Test
    fun `pemEncode round-trips and wraps at 64 columns`() {
        val pem = GuestCaCertificates.pemEncode(derA)
        assertEquals(pemA, pem)
        assertTrue(pem.lines().all { it.length <= 64 })
        assertTrue(GuestCaCertificates.derFromPem(pem)!!.contentEquals(derA))
    }

    @Test
    fun `parsePemBlocks finds every block, CRLF included`() {
        val text = "junk\r\n" + pemA.replace("\n", "\r\n") + "# comment\n" + pemB
        val blocks = GuestCaCertificates.parsePemBlocks(text)
        assertEquals(2, blocks.size)
        assertEquals(setOf(fpA, GuestCaCertificates.fingerprint(derB)), GuestCaCertificates.bundleFingerprints(text))
    }

    @Test
    fun `unique keeps the first copy of each certificate`() {
        val u = GuestCaCertificates.unique(listOf(derA, derB, derA.copyOf()))
        assertEquals(listOf(fpA, GuestCaCertificates.fingerprint(derB)), u.keys.toList())
    }

    // ── change detection ────────────────────────────────────────────────

    @Test
    fun `the set hash ignores order and duplicates`() {
        val fpB = GuestCaCertificates.fingerprint(derB)
        assertEquals(GuestCaCertificates.setHash(listOf(fpA, fpB)), GuestCaCertificates.setHash(listOf(fpB, fpA, fpA)))
        assertNotEquals(GuestCaCertificates.setHash(listOf(fpA)), GuestCaCertificates.setHash(listOf(fpA, fpB)))
        assertNotEquals(GuestCaCertificates.setHash(emptyList()), GuestCaCertificates.setHash(listOf(fpA)))
    }

    @Test
    fun `update-ca-trust runs only when the set changed`() {
        val h = GuestCaCertificates.setHash(listOf(fpA))
        // Fresh rootfs, no user CA: the package bundle is already right.
        assertFalse(GuestCaCertificates.needsGuestUpdate(null, GuestCaCertificates.setHash(emptyList()), 0))
        assertTrue(GuestCaCertificates.needsGuestUpdate(null, h, 1))
        assertFalse(GuestCaCertificates.needsGuestUpdate("$h\n", h, 1))
        // Last CA removed after a run: regenerate so it is no longer trusted.
        assertTrue(GuestCaCertificates.needsGuestUpdate(h, GuestCaCertificates.setHash(emptyList()), 0))
    }

    // ── anchors ─────────────────────────────────────────────────────────

    @Test
    fun `anchors are planned by fingerprint and only ours are deleted`() {
        val plan = GuestCaCertificates.planAnchors(
            existingNames = listOf("minis-user-0000000000000000.crt", "corp-root.crt", "minis-user-notes.txt", GuestCaCertificates.anchorFileName(fpA)),
            certs = mapOf(fpA to derA),
        )
        assertEquals(mapOf("minis-user-2462d7fe1aeca631.crt" to pemA), plan.write)
        assertEquals(listOf("minis-user-0000000000000000.crt"), plan.delete)
    }

    // ── bundle splice ───────────────────────────────────────────────────

    @Test
    fun `missing user CAs are appended in one marked block`() {
        val out = GuestCaCertificates.spliceBundle(pemB, listOf(pemA))
        assertTrue(out.startsWith(pemB))
        assertTrue(out.contains(GuestCaCertificates.BLOCK_BEGIN + "\n" + pemA + GuestCaCertificates.BLOCK_END + "\n"))
    }

    @Test
    fun `splicing is idempotent and replaces the old block`() {
        val once = GuestCaCertificates.spliceBundle(pemB, listOf(pemA))
        assertEquals(once, GuestCaCertificates.spliceBundle(once, listOf(pemA)))
        // CA removed from the phone: the block goes, the rest stays byte for byte.
        assertEquals(pemB, GuestCaCertificates.spliceBundle(once, emptyList()))
    }

    @Test
    fun `a CA the bundle already holds is not added twice`() {
        // As after update-ca-trust picked the anchor up.
        val bundle = pemB + pemA
        assertEquals(bundle, GuestCaCertificates.spliceBundle(bundle, listOf(pemA)))
    }

    @Test
    fun `a bundle without a final newline still gets a well-formed block`() {
        val out = GuestCaCertificates.spliceBundle(pemB.trimEnd(), listOf(pemA))
        assertEquals(2, GuestCaCertificates.parsePemBlocks(out).size)
        assertTrue(out.contains("-----END CERTIFICATE-----\n" + GuestCaCertificates.BLOCK_BEGIN))
        // Removing the block again leaves the original, now newline-terminated.
        assertEquals(pemB, GuestCaCertificates.spliceBundle(out, emptyList()))
    }

    // ── rootfs sync ─────────────────────────────────────────────────────

    private fun archRootfs(): File {
        val root = tmp.newFolder("rootfs")
        val extracted = File(root, "etc/ca-certificates/extracted/tls-ca-bundle.pem")
        extracted.parentFile.mkdirs()
        extracted.writeText(pemB)
        val link = File(root, "etc/ssl/certs/ca-certificates.crt")
        link.parentFile.mkdirs()
        Files.createSymbolicLink(link.toPath(), Paths.get("../../ca-certificates/extracted/tls-ca-bundle.pem"))
        return root
    }

    @Test
    fun `sync writes anchors, the node bundle and patches the extracted bundle through no link`() {
        val root = archRootfs()
        val out = GuestCaCertificates.syncIntoRootfs(root, mapOf(fpA to derA))

        assertEquals(1, out.count)
        assertTrue(out.anchorsChanged)
        assertEquals(1, out.bundlesPatched)
        assertTrue(out.needsGuestUpdate)
        assertEquals(pemA, File(root, "etc/ca-certificates/trust-source/anchors/minis-user-2462d7fe1aeca631.crt").readText())
        assertEquals(pemA, File(root, GuestCaCertificates.USER_BUNDLE).readText())
        val bundle = File(root, "etc/ssl/certs/ca-certificates.crt")
        assertTrue("the Arch link stays a link", Files.isSymbolicLink(bundle.toPath()))
        assertTrue(bundle.readText().contains(pemA))
    }

    @Test
    fun `a second sync with the same set writes nothing`() {
        val root = archRootfs()
        GuestCaCertificates.syncIntoRootfs(root, mapOf(fpA to derA))
        val again = GuestCaCertificates.syncIntoRootfs(root, mapOf(fpA to derA))
        assertFalse(again.anchorsChanged)
        assertEquals(0, again.bundlesPatched)
    }

    @Test
    fun `after markApplied no guest update is asked for until the set changes`() {
        val root = archRootfs()
        val first = GuestCaCertificates.syncIntoRootfs(root, mapOf(fpA to derA))
        GuestCaCertificates.markApplied(root, first.hash)
        assertFalse(GuestCaCertificates.syncIntoRootfs(root, mapOf(fpA to derA)).needsGuestUpdate)

        val removed = GuestCaCertificates.syncIntoRootfs(root, emptyMap())
        assertTrue(removed.needsGuestUpdate)
        assertTrue(removed.anchorsChanged)
        assertFalse(File(root, "etc/ca-certificates/trust-source/anchors/minis-user-2462d7fe1aeca631.crt").exists())
        assertFalse(File(root, GuestCaCertificates.USER_BUNDLE).exists())
        assertEquals(pemB, File(root, "etc/ca-certificates/extracted/tls-ca-bundle.pem").readText())
    }

    @Test
    fun `a fresh rootfs with no user CA is left untouched`() {
        val root = archRootfs()
        val out = GuestCaCertificates.syncIntoRootfs(root, emptyMap())
        assertFalse(out.anchorsChanged)
        assertEquals(0, out.bundlesPatched)
        assertFalse(out.needsGuestUpdate)
        assertFalse(File(root, GuestCaCertificates.ANCHOR_DIR).exists())
    }

    @Test
    fun `the cacerts-added reader takes DER and PEM files and skips junk`() {
        val dir = tmp.newFolder("cacerts-added")
        File(dir, "aaaa.0").writeBytes(derA)
        File(dir, "bbbb.0").writeText(pemB)
        File(dir, "junk.0").writeText("not a certificate")
        val got = GuestCaCertificates.unique(GuestCaCertificates.readUserCasFromDir(dir))
        assertEquals(setOf(fpA, GuestCaCertificates.fingerprint(derB)), got.keys)
        assertTrue(GuestCaCertificates.readUserCasFromDir(File(dir, "missing")).isEmpty())
    }

    @Test
    fun `off-device there is no AndroidCAStore and nothing is read`() {
        assertTrue(GuestCaCertificates.readUserCasFromKeyStore().isEmpty())
    }

    // ── wiring (source drift guards) ────────────────────────────────────

    @Test
    fun `boot syncs the user CAs and a trust-store change re-syncs them`() {
        val kernel = ProductionSources.read("sandbox/PRootKernel.kt")
        assertTrue(kernel.contains("syncUserCaCertificatesHostSide()"))
        assertTrue(kernel.contains("GuestCaCertificates.GUEST_UPDATE_COMMAND"))
        val app = ProductionSources.read("MinisApp.kt")
        assertTrue(app.contains("KeyChain.ACTION_TRUST_STORE_CHANGED"))
        assertTrue(app.contains("broadcastTrustStoreChange()"))
    }
}
