package com.openminis.app.sandbox

import android.content.Context
import android.net.ConnectivityManager
import android.net.LinkProperties
import android.util.Log
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.withContext
import java.io.File
import java.io.FilterInputStream
import java.io.InputStream
import java.nio.charset.Charset
import java.util.zip.GZIPInputStream

/**
 * Observable state for rootfs installation. Mirrors the conceptual iOS
 * `downloadRootfs(progress:)` contract: discrete phases with a 0..1 fraction
 * during the long-running extract step. Neither platform actually downloads
 * the rootfs from the network today — it ships bundled as an asset — so
 * "progress" tracks asset-stream consumption (compressed bytes) instead of
 * HTTP transfer. The fraction semantics are identical from the UI's viewpoint.
 */
sealed class RootfsInstallState {
    object Idle : RootfsInstallState()
    object Preparing : RootfsInstallState()
    /** progress in 0f..1f, based on compressed asset bytes consumed. */
    data class Extracting(val progress: Float) : RootfsInstallState()
    object Finalizing : RootfsInstallState()
    object Installed : RootfsInstallState()
    data class Failed(val error: String) : RootfsInstallState()
}

/**
 * Manages the Arch Linux ARM (aarch64) rootfs installation and PRoot binary
 * extraction. Corresponds to iOS RootfsManager.swift (which stays on Alpine).
 *
 * The rootfs ships as `assets/archlinuxarm-rootfs.tar.gz`, built by
 * scripts/prepare_android_sandbox.sh from the official Arch Linux ARM aarch64
 * tarball with the kernel, firmware and boot packages pruned out. Installs made
 * by older builds live in `alpine-rootfs`; the first boot of this build
 * replaces that directory (keeping /root) — see [migrateLegacyRootfs].
 */
class RootfsManager private constructor(private val context: Context) {

    val rootfsDir: File = rootfsDir(context)
    val prootBinary: File = File(context.applicationInfo.nativeLibraryDir, "libproot.so")

    private val archFile: File get() = File(rootfsDir, ".arch")

    val isInstalled: Boolean
        get() = rootfsDir.exists() && archFile.exists() &&
                archFile.readText().trim() == ARCH

    /**
     * Observable install progress. UI layers (OnboardingScreen,
     * RootfsManagementScreen) bind this and render a progress bar during
     * `installIfNeeded()` / `reset()`. Emits `Installed` on success and
     * `Failed` on error so callers can surface retry affordances.
     */
    private val _installState = MutableStateFlow<RootfsInstallState>(
        if (isInstalled) RootfsInstallState.Installed else RootfsInstallState.Idle
    )
    val installState: StateFlow<RootfsInstallState> = _installState.asStateFlow()

    /**
     * Install the Arch Linux ARM rootfs from assets if not already present.
     * Extracts archlinuxarm-rootfs.tar.gz using manual tar parsing (ustar,
     * GNU long names and PAX headers).
     * Progress is published to [installState] (Preparing → Extracting(f) →
     * Finalizing → Installed / Failed).
     */
    suspend fun installIfNeeded() = withContext(Dispatchers.IO) {
        if (isInstalled) {
            Log.d(TAG, "Rootfs already installed at $rootfsDir")
            // A previous migration may have stopped between marking the new
            // rootfs installed and deleting the old one.
            migrateLegacyRootfs()
            _installState.value = RootfsInstallState.Installed
            return@withContext
        }

        try {
            _installState.value = RootfsInstallState.Preparing
            Log.i(TAG, "Installing Arch Linux ARM rootfs...")

            // Clean up any partial install
            if (rootfsDir.exists()) {
                deleteTreeNoFollow(rootfsDir)
            }
            rootfsDir.mkdirs()

            // Extract rootfs from assets.
            // AAPT may decompress .tar.gz → .tar automatically, so try both names.
            val assetName = try {
                context.assets.open(ROOTFS_ASSET).close()
                ROOTFS_ASSET
            } catch (_: java.io.FileNotFoundException) {
                ROOTFS_ASSET_TAR
            }

            // Asset size for progress calculation — compressed length (for .gz)
            // or uncompressed length (for .tar). openFd() fails for 0-length
            // assets on some devices; fall back to 0 which disables progress.
            val assetTotal: Long = try {
                context.assets.openFd(assetName).use { it.length }
            } catch (_: Exception) { 0L }

            // Emit an initial 0% so the UI flips from Preparing → progress bar.
            _installState.value = RootfsInstallState.Extracting(0f)

            context.assets.open(assetName).use { rawAsset ->
                // Wrap the ASSET stream (not the gzip stream) so progress tracks
                // compressed bytes consumed — monotonic and matches the size we
                // have a total for. Throttle updates to avoid flooding the StateFlow.
                val progressStream = ProgressInputStream(rawAsset, assetTotal) { fraction ->
                    _installState.value = RootfsInstallState.Extracting(fraction)
                }
                if (assetName.endsWith(".gz")) {
                    GZIPInputStream(progressStream).use { gzipStream ->
                        extractTar(gzipStream, rootfsDir)
                    }
                } else {
                    extractTar(progressStream, rootfsDir)
                }
            }

            _installState.value = RootfsInstallState.Finalizing

            // Carry /root over from an Alpine install made by an older build,
            // then remove that install. Before the arch marker, so a crash
            // here re-runs the whole install rather than leaving a rootfs
            // that looks finished.
            migrateLegacyRootfs()

            // Write arch marker
            archFile.writeText(ARCH)

            // Pre-create /var/minis directories. Mirrors iOS
            // RootfsManager.swift:76-80 (attachments/offloads/workspace/skills/
            // shared) plus Android-specific `memory` kept from prior parity work.
            // T219-6: also pre-create `mounts/` so PRoot's `-b host:/var/minis/mounts/<name>`
            // has the parent directory to bind into; without this, PRoot silently
            // skips bind mounts whose target path doesn't exist.
            val minisSubdirs = listOf("attachments", "offloads", "workspace", "skills", "memory", "shared", "mounts", "docs")
            for (subdir in minisSubdirs) {
                File(rootfsDir, "var/minis/$subdir").mkdirs()
            }

            // Pre-create /opt/bin — appears in PATH so users can drop third-party
            // binaries here without first `mkdir -p`. Matches iOS PATH layout.
            File(rootfsDir, "opt/bin").mkdirs()

            // Write resolv.conf from system DNS (fallback to 8.8.8.8)
            refreshDns()

            // Flag a fresh install so MirrorSpeedTestViewModel.autoDetectOnceIfNeeded()
            // picks the fastest mirror for each category on first boot.
            context.getSharedPreferences("mirror_settings", Context.MODE_PRIVATE)
                .edit()
                .putBoolean("rootfs.freshInstall", true)
                .apply()

            Log.i(TAG, "Rootfs installation complete")
            _installState.value = RootfsInstallState.Installed
        } catch (t: Throwable) {
            Log.e(TAG, "Rootfs installation failed", t)
            _installState.value = RootfsInstallState.Failed(t.message ?: t.javaClass.simpleName)
            throw t
        }
    }

    /**
     * Replace a rootfs left by an older build (Alpine, `alpine-rootfs`).
     *
     * Only `/root` is carried over: it holds the user's own files and
     * dotfiles. Everything else in the old tree (apk packages, musl-linked
     * binaries under /usr/local or /opt) cannot run on the glibc guest and is
     * deleted. The `/var/minis` data is not in the rootfs at all — those
     * directories are bind mounts of host dirs — so nothing there is lost.
     *
     * The move is a rename on the same filesystem, so it is instant whatever
     * the size of /root. Safe to call repeatedly: once the old tree is gone it
     * does nothing.
     */
    private fun migrateLegacyRootfs() {
        for (legacyName in LEGACY_ROOTFS_DIR_NAMES) {
            val legacy = File(context.filesDir, legacyName)
            if (!legacy.exists() && !java.nio.file.Files.isSymbolicLink(legacy.toPath())) continue
            try {
                val oldRoot = File(legacy, "root")
                val newRoot = File(rootfsDir, "root")
                if (rootfsDir.isDirectory && oldRoot.isDirectory &&
                    !java.nio.file.Files.isSymbolicLink(oldRoot.toPath())
                ) {
                    // The Arch tarball's /root is empty apart from skeleton
                    // dotfiles; keep any of those the user's /root lacks.
                    val skeleton = File(context.cacheDir, "rootfs-skel-root")
                    deleteTreeNoFollow(skeleton)
                    if (newRoot.exists()) newRoot.renameTo(skeleton)
                    if (oldRoot.renameTo(newRoot)) {
                        skeleton.listFiles()?.forEach { f ->
                            val dest = File(newRoot, f.name)
                            if (!dest.exists() && !java.nio.file.Files.isSymbolicLink(dest.toPath())) f.renameTo(dest)
                        }
                        Log.i(TAG, "[Migration] carried /root over from $legacyName")
                    } else {
                        Log.w(TAG, "[Migration] could not move /root out of $legacyName; it is dropped with the old rootfs")
                        if (!newRoot.exists()) skeleton.renameTo(newRoot)
                    }
                    deleteTreeNoFollow(skeleton)
                }
                deleteTreeNoFollow(legacy)
                Log.i(TAG, "[Migration] removed old rootfs $legacyName")
            } catch (t: Throwable) {
                Log.w(TAG, "[Migration] cleanup of $legacyName failed: ${t.message}", t)
            }
        }
    }

    /** Directory containing extracted native libraries (read-only, executable). */
    val nativeLibDir: File = File(context.applicationInfo.nativeLibraryDir)

    /**
     * Verify PRoot binary is available in the native library directory.
     */
    suspend fun installProotIfNeeded() = withContext(Dispatchers.IO) {
        if (!prootBinary.exists() || !prootBinary.canExecute()) {
            throw IllegalStateException(
                "PRoot binary not found at $prootBinary. " +
                "It should be auto-extracted from jniLibs."
            )
        }

        // No libtalloc staging: deps/build_proot.sh links talloc statically
        // (the binary carries no DT_NEEDED for libtalloc.so), so there is no
        // shared object to version-rename. Older builds shipped libtalloc.so
        // in jniLibs and copied it here as libtalloc.so.2.

        Log.d(TAG, "PRoot binary available at $prootBinary")
    }

    /**
     * Reset rootfs. Optionally keeps user data (/root).
     * Returns the backup directory if keepUserData is true, null otherwise.
     */
    suspend fun reset(keepUserData: Boolean = false): File? = withContext(Dispatchers.IO) {
        var backupDir: File? = null

        if (keepUserData) {
            val rootHome = File(rootfsDir, "root")
            if (rootHome.exists()) {
                backupDir = File(context.cacheDir, "rootfs-backup-root")
                backupDir.deleteRecursively()
                rootHome.copyRecursively(backupDir, overwrite = true)
            }
        }

        // The host bridge writes /run status files into the tree; not while it goes.
        com.openminis.app.sandbox.hostbridge.HostStatusPublisher.stop()
        deleteTreeNoFollow(rootfsDir)
        installIfNeeded()
        com.openminis.app.sandbox.hostbridge.HostStatusPublisher.start(context, rootfsDir)

        // Restore user data
        if (backupDir != null && backupDir.exists()) {
            val rootHome = File(rootfsDir, "root")
            backupDir.copyRecursively(rootHome, overwrite = true)
            backupDir.deleteRecursively()
        }

        backupDir
    }

    /**
     * Calculate the total size of the rootfs directory in bytes.
     */
    /**
     * [PAR-261120-01] A walk of the whole tree, so only on request. It stops
     * when the calling coroutine is cancelled (the walk itself is blocking
     * and would otherwise run to the end).
     */
    suspend fun getRootfsSize(): Long = withContext(Dispatchers.IO) {
        if (!rootfsDir.exists()) return@withContext 0L
        val job = coroutineContext[kotlinx.coroutines.Job]
        com.openminis.app.data.session.SessionStorage.directorySizeOrNull(rootfsDir) { job?.isActive == false }
            ?: throw kotlinx.coroutines.CancellationException("rootfs size count cancelled")
    }

    /**
     * Restore user data from a backup directory into /root.
     */
    suspend fun restoreUserData(backupDir: File) = withContext(Dispatchers.IO) {
        if (!backupDir.exists()) return@withContext
        val rootHome = File(rootfsDir, "root")
        rootHome.mkdirs()
        backupDir.copyRecursively(rootHome, overwrite = true)
        backupDir.deleteRecursively()
        Log.i(TAG, "User data restored from $backupDir")
    }

    /**
     * [T-android-storage-symlink-inflation] Third copy of the sizing walk —
     * routed through the shared one instead of keeping a following variant
     * alive here.
     *
     * This was hand-rolled recursion over `listFiles()`, and both `isDirectory`
     * and `length()` RESOLVE symlinks: a link to a directory was descended into
     * and its whole subtree counted again (once per link pointing at it), and a
     * link to a file was counted as a second copy of the target. That is the
     * same defect 754e65eac fixed in `SessionStorage.directorySize` and
     * `DebugRPCHandler.dirSize`, and missing it here is why the "Rootfs 管理"
     * screen still read 40.25 GB after the Storage screen had been corrected —
     * two screens sizing the same directory and disagreeing by an order of
     * magnitude.
     *
     * It was also the only one of the three with no cycle protection: a
     * `a/loop -> a` symlink recursed until StackOverflowError rather than
     * merely over-counting.
     */
    private fun calculateDirSize(dir: File): Long =
        com.openminis.app.data.session.SessionStorage.directorySize(dir)

    /**
     * Ensure session-specific directories exist on the host filesystem.
     */
    fun ensureSessionDirs(sessionId: String) {
        val sessionBase = File(context.filesDir, "minis-sessions/$sessionId")
        val subdirs = listOf("attachments", "offloads", "workspace", "browser")
        for (subdir in subdirs) {
            File(sessionBase, subdir).mkdirs()
        }
    }

    /**
     * Read system DNS servers and search domains from ConnectivityManager,
     * then write resolv.conf into the guest rootfs.
     * Mirrors iOS ISHKernel.configureDns / refreshDns.
     * Falls back to 8.8.8.8 / 8.8.4.4 if no system DNS available.
     *
     * [FIX-261029-05] GH #497: [linkProperties] is the default network's, as
     * NetworkMonitor's default-network callback delivers them; without it the
     * active network is read now. [noNetwork] means there is no default
     * network at all, so only the public fallback can answer. Synchronized:
     * the callback, boot and the Settings page can all call this, and the last
     * write must be the newest network's.
     */
    @Synchronized
    fun refreshDns(linkProperties: LinkProperties? = null, noNetwork: Boolean = false) {
        if (!rootfsDir.exists()) return

        // [T-container-network-dns] (OpenMinis#396) Custom mode: the user's
        // servers, verbatim, on every call — install, boot and each network
        // change all land here, so a network switch can no longer wash them
        // out. Custom with no usable server resolves to System (see
        // ContainerDns.plan), so this can never write a resolv.conf with no
        // nameserver. Auto (the default) is the code below, unchanged.
        val plan = ContainerDns.plan(context)
        if (plan is ContainerDns.Plan.Custom) {
            Log.i(TAG, "[DNS] custom mode: ${plan.servers.joinToString(", ")}")
            writeResolvConf(ContainerDns.customResolvConf(plan.servers))
            return
        }

        var domains: String? = null
        val servers = mutableListOf<String>()
        if (!noNetwork) {
            try {
                val linkProps: LinkProperties? = linkProperties ?: run {
                    val cm = context.getSystemService(Context.CONNECTIVITY_SERVICE) as? ConnectivityManager
                    val network = cm?.activeNetwork
                    if (network != null) cm.getLinkProperties(network) else null
                }
                if (linkProps != null) {
                    domains = linkProps.domains
                    linkProps.dnsServers.mapNotNullTo(servers) { it.hostAddress }
                }
            } catch (e: Exception) {
                Log.w(TAG, "[DNS] Failed to read system DNS: ${e.message}")
            }
        }
        if (servers.isEmpty()) Log.i(TAG, "[DNS] no system DNS — using fallback: 8.8.8.8, 8.8.4.4")

        writeResolvConf(autoResolvConf(domains, servers))
    }

    private fun writeResolvConf(content: String) {
        try {
            val file = File(rootfsDir, "etc/resolv.conf")
            // Arch Linux ARM can ship /etc/resolv.conf as a symlink into
            // systemd-resolved's /run tree. Written through, that would land
            // outside the guest's view (or, for an absolute link, on the host
            // path). Replace the link with a plain file.
            if (java.nio.file.Files.isSymbolicLink(file.toPath())) file.delete()
            // [FIX-261029-05] Unchanged: nothing to write, nothing to tell.
            if (file.isFile && runCatching { file.readText() }.getOrNull() == content) return
            file.parentFile?.mkdirs()
            file.writeText(content)
            Log.i(TAG, "[DNS] resolv.conf updated:\n$content")
            // The shell's transparent forwarding takes its resolver list from
            // this file. Its own network callback can run before this write,
            // so it would keep the previous network's servers until the next
            // change; tell it the file moved on.
            com.openminis.app.network.ShellTransparentNet.sync("resolv.conf changed")
        } catch (e: Exception) {
            Log.e(TAG, "[DNS] Failed to write resolv.conf: ${e.message}")
        }
    }

    /**
     * Copy every file under `assets/default_mount/` into the rootfs, preserving
     * the directory layout. Mirrors iOS RootfsManager.applyDefaultMountOverlay
     * (src/ios/iSH/RootfsManager.swift:153-225) — runs on every boot so shipping
     * updated profile scripts / URL wrappers with an app release just works.
     *
     * Files under `bin` / `sbin` paths get the execute bit set. Existing files
     * are overwritten so users see the latest shipped version even if they
     * previously edited the file — matching iOS behavior.
     *
     * No-op when the asset dir is missing or the rootfs hasn't been extracted.
     */
    suspend fun applyDefaultMountOverlay() = withContext(Dispatchers.IO) {
        if (!rootfsDir.exists()) {
            Log.d(TAG, "[DefaultMount] rootfs missing, skipping overlay")
            return@withContext
        }

        // [T-git-createobject-rename] #409: before any shell can run git,
        // repair the invalid core.createObject an older minis.sh wrote.
        migrateSystemGitConfig()

        // AssetManager.list() returns an empty array for both "leaf file" and
        // "missing path", so probe for children before recursing — otherwise
        // a missing overlay dir would be mistaken for a single leaf file.
        val rootEntries = try {
            context.assets.list(DEFAULT_MOUNT_ASSET)
        } catch (t: Throwable) {
            null
        }
        if (rootEntries.isNullOrEmpty()) {
            Log.d(TAG, "[DefaultMount] no default_mount assets found, skipping overlay")
            return@withContext
        }

        val startNs = System.nanoTime()
        var fileCount = 0
        try {
            fileCount = copyAssetDir(DEFAULT_MOUNT_ASSET, rootfsDir)
        } catch (t: Throwable) {
            Log.w(TAG, "[DefaultMount] overlay failed: ${t.message}", t)
            return@withContext
        }

        // Mirror iOS removeExternallyManagedMarker() — drop PEP 668 marker so
        // `pip install` Just Works inside this embedded rootfs even
        // when the shipped pip.conf isn't being read (e.g. pip invoked with
        // --isolated or via a venv). Safe: this is a single-tenant sandbox.
        val markerRemoved = removeExternallyManagedMarker()

        // [T-mcp-cli-readonly-android] Make the shipped minis-mcp-cli Python lib
        // read-only inside the guest so a user can't `vi`-tamper the bundled
        // scripts (mirrors iOS #707). Scoped to /usr/local/lib/minis-mcp-cli/
        // ONLY — the wrapper at /usr/local/bin/minis-mcp-cli stays executable +
        // writable (app-managed). Re-applied on every boot AFTER the copy; the
        // copyAssetDir leaf-copy above re-opens read-only files writable first,
        // so the next app-upgrade overlay still overwrites cleanly.
        val lockedCount = lockMcpCliLibReadOnly()

        val elapsedMs = (System.nanoTime() - startNs) / 1_000_000.0
        Log.i(TAG, "[DefaultMount] Done. $fileCount file(s) overlaid, $markerRemoved EXTERNALLY-MANAGED marker(s) removed, $lockedCount minis-mcp-cli lib path(s) locked read-only in %.1fms".format(elapsedMs))
    }

    /**
     * [T-mcp-cli-readonly-android] Set the `/usr/local/lib/minis-mcp-cli/`
     * subtree read-only for the guest: directories 0555 (read+execute, no
     * write), files 0444 (read-only). Java's File API has no octal chmod, so
     * we use setWritable(false, false) + setReadable(true, false)
     * (+ setExecutable(true, false) on dirs) — the `false` ownerOnly arg makes
     * the permission apply to all users, matching the setReadable style used
     * for libtalloc above. Returns the number of paths adjusted; 0 if the lib
     * dir is absent. Idempotent — the pre-copy unlock in copyAssetDir keeps the
     * upgrade path working across boots.
     */
    private fun lockMcpCliLibReadOnly(): Int {
        val libDir = File(rootfsDir, "usr/local/lib/minis-mcp-cli")
        if (!libDir.isDirectory) return 0
        var count = 0
        // walkBottomUp so child files are locked before their parent dir loses
        // write — dir mode doesn't gate chmod of already-visited children, but
        // bottom-up keeps the intent clear and avoids any traversal surprise.
        for (f in libDir.walkBottomUp()) {
            f.setWritable(false, false)
            f.setReadable(true, false)
            if (f.isDirectory) f.setExecutable(true, false)
            count++
        }
        return count
    }

    /**
     * Remove the PEP 668 EXTERNALLY-MANAGED marker file from every
     * `usr/lib/python3*` directory in the rootfs. Mirrors iOS
     * RootfsManager.removeExternallyManagedMarker (src/ios/iSH/RootfsManager.swift:228-239).
     * Returns the number of markers removed.
     */
    /**
     * [T-git-createobject-rename] openminis/openminis#409: older builds ran
     * `git config --system core.createObject copy` from minis.sh. `copy` is
     * not a valid value, so every git command in the sandbox died with
     * "invalid mode for object creation". Removes that line from the guest's
     * /etc/gitconfig on the host side (no shell needed). Everything else in
     * the file is kept byte for byte; running it again changes nothing.
     * Returns the number of lines removed.
     */
    private fun migrateSystemGitConfig(): Int = migrateGitConfigFile(File(rootfsDir, "etc/gitconfig"))

    private fun removeExternallyManagedMarker(): Int {
        val usrLib = File(rootfsDir, "usr/lib")
        val children = usrLib.listFiles() ?: return 0
        var removed = 0
        for (entry in children) {
            if (!entry.name.startsWith("python3")) continue
            val marker = File(entry, "EXTERNALLY-MANAGED")
            if (marker.exists() && marker.delete()) {
                Log.i(TAG, "[DefaultMount] Removed EXTERNALLY-MANAGED from ${entry.name}")
                removed++
            }
        }
        return removed
    }

    /**
     * Recursively copy an assets path into [targetBase]. Returns the number of
     * regular files written. Files under /bin/, /sbin/, /usr/bin/, /usr/sbin/,
     * /usr/local/bin/, /usr/local/sbin/ get the execute bit set.
     */
    private fun copyAssetDir(assetPath: String, targetBase: File, prefix: String = ""): Int {
        val entries = context.assets.list(assetPath) ?: return 0
        if (entries.isEmpty()) {
            // Leaf: asset is a file. Copy it.
            val dest = File(targetBase, prefix)
            dest.parentFile?.mkdirs()
            // [T-mcp-cli-readonly-android] A prior boot may have set this file
            // (and its dir) read-only — the minis-mcp-cli lib subtree, locked
            // below. Re-open both writable before overwriting, otherwise an app
            // upgrade can't replace the shipped file: truncating an existing
            // file needs write on the FILE, and creating a new one needs write
            // on the PARENT DIR. No-op when already writable / not yet present.
            dest.parentFile?.setWritable(true, true)
            if (dest.exists()) dest.setWritable(true, true)
            context.assets.open(assetPath).use { input ->
                dest.outputStream().use { out -> input.copyTo(out) }
            }
            if (isUnderBinDir(prefix)) {
                dest.setExecutable(true, false)
            }
            return 1
        }
        var count = 0
        for (name in entries) {
            val childAsset = "$assetPath/$name"
            val childPrefix = if (prefix.isEmpty()) name else "$prefix/$name"
            count += copyAssetDir(childAsset, targetBase, childPrefix)
        }
        return count
    }

    private fun isUnderBinDir(relativePath: String): Boolean {
        val normalized = "/$relativePath"
        return BIN_DIR_PREFIXES.any { normalized.startsWith(it) }
    }

    // --- tar extraction ---

    /**
     * Extract a tar stream into the target directory.
     *
     * Handles regular files, directories, symlinks and hard links (copied),
     * in ustar, GNU (`L`/`K` long name and long link entries) and PAX (`x`
     * extended headers carrying `path` / `linkpath`) form. Global PAX headers
     * and anything else unknown are skipped. Entries whose path would land
     * outside [targetDir] (`..` components) are refused.
     * Does not depend on any external library.
     */
    internal fun extractTar(input: InputStream, targetDir: File) {
        val header = ByteArray(512)
        // Overrides for the NEXT entry, from a GNU long-name/long-link entry
        // or a PAX extended header.
        var pendingName: String? = null
        var pendingLink: String? = null

        while (true) {
            val bytesRead = readFully(input, header)
            if (bytesRead < 512) break

            // Check for end-of-archive (two consecutive zero blocks)
            if (header.all { it == 0.toByte() }) break

            val name = extractString(header, 0, 100)
            val modeOctal = extractString(header, 100, 8)
            val sizeOctal = extractString(header, 124, 12)
            val typeFlag = header[156].toInt().toChar()
            val headerLinkName = extractString(header, 157, 100)
            val mode = modeOctal.trim().toIntOrNull(8) ?: 0
            val size = parseTarNumber(header, 124, 12, sizeOctal)

            when (typeFlag) {
                'L', 'K' -> {
                    // GNU long name / long link: the data is the name.
                    val value = readEntryText(input, size)
                    if (typeFlag == 'L') pendingName = value else pendingLink = value
                    continue
                }
                'x' -> {
                    val records = parsePaxRecords(readEntryText(input, size))
                    records["path"]?.let { pendingName = it }
                    records["linkpath"]?.let { pendingLink = it }
                    continue
                }
                'g' -> {
                    // Global PAX header: nothing we use; skip its data.
                    skipFully(input, (size + 511) / 512 * 512)
                    continue
                }
            }

            // Handle POSIX long names via prefix field (bytes 345-500)
            val prefix = extractString(header, 345, 155)
            val rawName = pendingName ?: if (prefix.isNotEmpty()) "$prefix/$name" else name
            val linkName = pendingLink ?: headerLinkName
            pendingName = null
            pendingLink = null

            if (rawName.isEmpty()) break

            val fullName = normalizeEntryName(rawName)
            val outFile = if (isSafeEntryName(fullName)) File(targetDir, fullName) else null
            if (outFile == null) {
                if (fullName.isNotEmpty()) Log.w(TAG, "Skipping tar entry outside the rootfs: $rawName")
                skipFully(input, (size + 511) / 512 * 512)
                continue
            }

            when (typeFlag) {
                '5', 'D' -> {
                    // Directory
                    outFile.mkdirs()
                }
                '2' -> {
                    // Symbolic link
                    outFile.parentFile?.mkdirs()
                    try {
                        if (java.nio.file.Files.isSymbolicLink(outFile.toPath()) || outFile.isFile) outFile.delete()
                        java.nio.file.Files.createSymbolicLink(
                            outFile.toPath(),
                            java.nio.file.Paths.get(linkName)
                        )
                    } catch (_: Exception) {
                        // Symlinks may fail on some Android versions; skip
                        Log.w(TAG, "Failed to create symlink: $fullName -> $linkName")
                    }
                }
                '0', '\u0000', '7' -> {
                    // Regular file (type '0', null/legacy, or contiguous '7')
                    outFile.parentFile?.mkdirs()
                    if (java.nio.file.Files.isSymbolicLink(outFile.toPath())) outFile.delete()
                    outFile.outputStream().use { output ->
                        var remaining = size
                        val buf = ByteArray(8192)
                        while (remaining > 0) {
                            val toRead = minOf(buf.size.toLong(), remaining).toInt()
                            val n = input.read(buf, 0, toRead)
                            if (n < 0) break
                            output.write(buf, 0, n)
                            remaining -= n
                        }
                    }
                    // Preserve executable permission from tar header
                    if (mode and 0b001_001_001 != 0) {
                        outFile.setExecutable(true, false)
                    }
                    // Skip padding to next 512-byte boundary
                    val remainder = (size % 512).toInt()
                    if (remainder != 0) {
                        skipFully(input, (512 - remainder).toLong())
                    }
                    continue // Already consumed data + padding
                }
                '1' -> {
                    // Hard link — create a copy
                    outFile.parentFile?.mkdirs()
                    val targetName = normalizeEntryName(linkName)
                    val linkTarget = File(targetDir, targetName)
                    if (isSafeEntryName(targetName) && linkTarget.isFile) {
                        linkTarget.copyTo(outFile, overwrite = true)
                        if (linkTarget.canExecute()) outFile.setExecutable(true, false)
                    }
                }
                else -> {
                    // Unknown type, skip data
                }
            }

            // Skip data blocks for non-file entries that we didn't consume above
            if (size > 0) {
                val blocks = (size + 511) / 512 * 512
                skipFully(input, blocks)
            }
        }
    }

    /** Read a small entry's data (plus padding) as UTF-8 text, without the trailing NULs. */
    private fun readEntryText(input: InputStream, size: Long): String {
        require(size in 0..(1L shl 20)) { "tar metadata entry too large: $size" }
        val data = ByteArray(size.toInt())
        readFully(input, data)
        val remainder = (size % 512).toInt()
        if (remainder != 0) skipFully(input, (512 - remainder).toLong())
        var end = data.size
        while (end > 0 && data[end - 1] == 0.toByte()) end--
        return String(data, 0, end, Charsets.UTF_8)
    }

    internal fun extractString(header: ByteArray, offset: Int, length: Int): String {
        val end = minOf(offset + length, header.size)
        var actualEnd = offset
        for (i in offset until end) {
            if (header[i] == 0.toByte()) break
            actualEnd = i + 1
        }
        return String(header, offset, actualEnd - offset, Charset.forName("UTF-8"))
    }

    internal fun readFully(input: InputStream, buf: ByteArray): Int {
        var offset = 0
        while (offset < buf.size) {
            val n = input.read(buf, offset, buf.size - offset)
            if (n < 0) return offset
            offset += n
        }
        return offset
    }

    internal fun skipFully(input: InputStream, count: Long) {
        var remaining = count
        val buf = ByteArray(8192)
        while (remaining > 0) {
            val toRead = minOf(buf.size.toLong(), remaining).toInt()
            val n = input.read(buf, 0, toRead)
            if (n < 0) break
            remaining -= n
        }
    }

    /**
     * InputStream wrapper that reports cumulative bytes read as a 0..1 fraction.
     * Throttles updates so each +1% bump emits at most once. Designed to wrap
     * the asset stream (not the gzip stream) so progress is monotonic against
     * a size we can cheaply know up front.
     */
    private class ProgressInputStream(
        inner: InputStream,
        private val total: Long,
        private val onProgress: (Float) -> Unit,
    ) : FilterInputStream(inner) {
        private var read: Long = 0
        private var lastReportedPercent: Int = -1

        override fun read(): Int {
            val b = super.read()
            if (b >= 0) { read += 1; publish() }
            return b
        }

        override fun read(b: ByteArray, off: Int, len: Int): Int {
            val n = super.read(b, off, len)
            if (n > 0) { read += n; publish() }
            return n
        }

        override fun skip(n: Long): Long {
            val skipped = super.skip(n)
            if (skipped > 0) { read += skipped; publish() }
            return skipped
        }

        private fun publish() {
            if (total <= 0) return
            val pct = ((read * 100) / total).toInt().coerceIn(0, 99)
            if (pct != lastReportedPercent) {
                lastReportedPercent = pct
                onProgress(pct / 100f)
            }
        }
    }

    companion object {
        private const val TAG = "RootfsManager"

        /**
         * resolv.conf in Auto mode: the network's search domains and servers,
         * or the public fallback when it has none. Pure, for the unit test.
         */
        internal fun autoResolvConf(domains: String?, servers: List<String>): String = buildString {
            if (!domains.isNullOrBlank()) append("search $domains\n")
            if (servers.isEmpty()) {
                append("nameserver 8.8.8.8\n")
                append("nameserver 8.8.4.4\n")
            } else {
                for (server in servers) append("nameserver $server\n")
            }
        }

        /** [T-git-createobject-rename] Apply [migrateGitConfigText] to [file] in place; 0 when it is absent. */
        internal fun migrateGitConfigFile(file: File): Int {
            if (!file.isFile) return 0
            return try {
                val (migrated, removed) = migrateGitConfigText(file.readText())
                if (removed > 0) {
                    val tmp = File(file.parentFile, "${file.name}.minis-tmp")
                    tmp.writeText(migrated)
                    if (!tmp.renameTo(file)) {
                        file.writeText(migrated)
                        tmp.delete()
                    }
                    Log.i(TAG, "[GitConfigMigration] removed $removed invalid core.createObject line(s) from /etc/gitconfig")
                }
                removed
            } catch (t: Throwable) {
                Log.w(TAG, "[GitConfigMigration] failed: ${t.message}")
                0
            }
        }

        /**
         * [T-git-createobject-rename] The /etc/gitconfig text with every
         * invalid `createObject` entry of a `[core]` section removed, and how
         * many lines went.
         *
         * - The section name and the key are matched case-insensitively, as
         *   Git does.
         * - The value is valid only if it is exactly `link` or `rename`: Git
         *   compares the value case-sensitively (anything else, a missing
         *   value included, is fatal).
         * - Quotes and trailing `#` / `;` comments are ignored when reading
         *   the value.
         * - Other sections, other keys, comments, blank lines and the line
         *   endings are kept as they are. An emptied `[core]` header is kept
         *   too (harmless).
         */
        internal fun migrateGitConfigText(text: String): Pair<String, Int> {
            val lines = text.split("\n")
            val out = ArrayList<String>(lines.size)
            var inCore = false
            var removed = 0
            val header = Regex("""^\s*\[\s*([A-Za-z0-9.-]+)(\s+"[^"]*")?\s*]\s*([#;].*)?$""")
            val entry = Regex("""^\s*createobject\s*(=(.*))?$""", RegexOption.IGNORE_CASE)
            for (line in lines) {
                val bare = line.removeSuffix("\r")
                val h = header.find(bare)
                if (h != null) {
                    inCore = h.groupValues[1].equals("core", ignoreCase = true) && h.groupValues[2].isEmpty()
                    out += line
                    continue
                }
                if (inCore) {
                    val e = entry.find(bare)
                    if (e != null && gitConfigValue(e.groupValues[2], e.groupValues[1].isNotEmpty()) !in VALID_CREATE_OBJECT) {
                        removed++
                        continue
                    }
                }
                out += line
            }
            return (if (removed == 0) text else out.joinToString("\n")) to removed
        }

        private val VALID_CREATE_OBJECT = setOf("link", "rename")

        /** A git-config value without quotes or a trailing comment; null when the key has no `=`. */
        private fun gitConfigValue(raw: String, hasEquals: Boolean): String? {
            if (!hasEquals) return null
            val sb = StringBuilder()
            var quoted = false
            for (c in raw) {
                when {
                    c == '"' -> quoted = !quoted
                    !quoted && (c == '#' || c == ';') -> break
                    else -> sb.append(c)
                }
            }
            return sb.toString().trim()
        }
        private const val ARCH = "aarch64"

        /** Directory under filesDir that holds the guest rootfs. */
        const val ROOTFS_DIR_NAME = "archlinuxarm-rootfs"

        /** Rootfs directories written by older builds, replaced on first boot. */
        internal val LEGACY_ROOTFS_DIR_NAMES = listOf("alpine-rootfs")

        /**
         * A tar entry name relative to the archive root: no leading `./` or
         * `/`, no empty or `.` components. Returns a name containing `..` as
         * is, so [isSafeEntryName] can refuse it.
         */
        internal fun normalizeEntryName(raw: String): String =
            raw.split('/').filter { it.isNotEmpty() && it != "." }.joinToString("/")

        /**
         * True for a [normalizeEntryName] result that stays inside the
         * extraction directory: not empty and no `..` component. Purely on the
         * string, so no file name (in any encoding) can make it throw.
         */
        internal fun isSafeEntryName(normalized: String): Boolean =
            normalized.isNotEmpty() && normalized.split('/').none { it == ".." }

        /**
         * PAX extended-header records (`"<len> <key>=<value>\n"`, repeated).
         * Malformed records end parsing; what was read so far is kept.
         */
        internal fun parsePaxRecords(text: String): Map<String, String> {
            val out = HashMap<String, String>()
            val bytes = text.toByteArray(Charsets.UTF_8)
            var pos = 0
            while (pos < bytes.size) {
                var sp = pos
                while (sp < bytes.size && bytes[sp] != ' '.code.toByte()) sp++
                if (sp >= bytes.size) break
                val len = String(bytes, pos, sp - pos, Charsets.US_ASCII).toIntOrNull() ?: break
                if (len <= 0 || pos + len > bytes.size) break
                // Record body without "<len> " and the trailing newline.
                val body = String(bytes, sp + 1, pos + len - sp - 2, Charsets.UTF_8)
                val eq = body.indexOf('=')
                if (eq > 0) out[body.substring(0, eq)] = body.substring(eq + 1)
                pos += len
            }
            return out
        }

        /** An octal tar number, or GNU base-256 (high bit set) for large sizes. */
        internal fun parseTarNumber(header: ByteArray, offset: Int, length: Int, octal: String): Long {
            if (header[offset].toInt() and 0x80 != 0) {
                var v = 0L
                for (i in offset + 1 until offset + length) v = (v shl 8) or (header[i].toLong() and 0xff)
                return v
            }
            return octal.trim().toLongOrNull(8) ?: 0L
        }

        /**
         * Delete [root] and everything below it WITHOUT following symlinks.
         * A rootfs is full of links (some absolute, pointing at guest paths
         * that on the host mean something else); following them could delete
         * host files the app can reach. A symlink is removed as a link.
         */
        internal fun deleteTreeNoFollow(root: File) {
            val path = root.toPath()
            if (!java.nio.file.Files.exists(path, java.nio.file.LinkOption.NOFOLLOW_LINKS)) return
            if (java.nio.file.Files.isSymbolicLink(path)) {
                java.nio.file.Files.deleteIfExists(path)
                return
            }
            java.nio.file.Files.walkFileTree(path, object : java.nio.file.SimpleFileVisitor<java.nio.file.Path>() {
                override fun preVisitDirectory(dir: java.nio.file.Path, attrs: java.nio.file.attribute.BasicFileAttributes): java.nio.file.FileVisitResult {
                    // A read-only dir (0555, e.g. the locked minis-mcp-cli lib)
                    // must be writable for its entries to be removed.
                    dir.toFile().setWritable(true, true)
                    return java.nio.file.FileVisitResult.CONTINUE
                }
                override fun visitFile(file: java.nio.file.Path, attrs: java.nio.file.attribute.BasicFileAttributes): java.nio.file.FileVisitResult {
                    runCatching { java.nio.file.Files.deleteIfExists(file) }
                    return java.nio.file.FileVisitResult.CONTINUE
                }
                override fun visitFileFailed(file: java.nio.file.Path, exc: java.io.IOException): java.nio.file.FileVisitResult {
                    runCatching { java.nio.file.Files.deleteIfExists(file) }
                    return java.nio.file.FileVisitResult.CONTINUE
                }
                override fun postVisitDirectory(dir: java.nio.file.Path, exc: java.io.IOException?): java.nio.file.FileVisitResult {
                    runCatching { java.nio.file.Files.deleteIfExists(dir) }
                    return java.nio.file.FileVisitResult.CONTINUE
                }
            })
        }

        /** The guest rootfs directory, for code that has no [RootfsManager] instance. */
        fun rootfsDir(context: Context): File = File(context.filesDir, ROOTFS_DIR_NAME)

        private const val ROOTFS_ASSET = "archlinuxarm-rootfs.tar.gz"
        private const val ROOTFS_ASSET_TAR = "archlinuxarm-rootfs.tar"
        private const val PROOT_ASSET = "proot-aarch64"
        private const val DEFAULT_MOUNT_ASSET = "default_mount"

        /**
         * Rootfs paths whose contents must be executable. Matches iOS
         * RootfsManager.swift:199 byte-for-byte so the same overlay tree
         * produces identical file modes on both platforms.
         */
        private val BIN_DIR_PREFIXES = listOf(
            "/bin/",
            "/sbin/",
            "/usr/bin/",
            "/usr/sbin/",
            "/usr/local/bin/",
            "/usr/local/sbin/",
        )

        @Volatile
        private var instance: RootfsManager? = null

        fun getInstance(context: Context): RootfsManager {
            return instance ?: synchronized(this) {
                instance ?: RootfsManager(context.applicationContext).also {
                    instance = it
                }
            }
        }
    }
}
