package com.example.core.installer

import android.content.Context
import android.net.Uri
import android.provider.OpenableColumns
import com.example.core.model.CheckStatus
import com.example.core.model.InstallStepResult
import com.example.core.model.MachOLoadInfo
import com.example.core.model.PlistMetadata
import com.example.core.model.TransferProgress
import com.example.core.parser.MachOParser
import com.example.core.parser.PlistParser
import com.example.core.storage.StorageLayout
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import java.io.BufferedInputStream
import java.io.File
import java.io.FileOutputStream
import java.io.FilterInputStream
import java.io.InputStream
import java.util.Locale
import java.util.UUID
import java.util.zip.ZipInputStream

data class IpaInstallReport(
    val success: Boolean,
    val gameId: String?,
    val displayTitle: String,
    val bundleId: String,
    val version: String,
    val executableName: String,
    val rootPath: String?,
    val appBundlePath: String?,
    val iconPath: String?,
    val installedSizeBytes: Long,
    val plistMetadata: PlistMetadata?,
    val machOInfo: MachOLoadInfo?,
    val installStatusLabel: String,
    val runtimeCompatibilityStatus: String,
    val graphicsCompatibilityStatus: String,
    val steps: List<InstallStepResult>,
    val errorMessage: String? = null
)

/**
 * Genuine IPA archive importer, validator, extractor, Info.plist reader,
 * and Mach-O compatibility auditor.
 * Never confuses archive extraction with playable execution.
 */
class IpaInstaller(
    private val context: Context,
    private val storageLayout: StorageLayout
) {
    private fun formatThroughput(bytes: Long, startMs: Long, nowMs: Long): String {
        val elapsedSec = ((nowMs - startMs).coerceAtLeast(1L)) / 1000.0
        val mbPerSec = (bytes / 1_048_576.0) / elapsedSec
        return if (mbPerSec >= 1.0) String.format(Locale.US, "%.0f MB/s", mbPerSec)
        else String.format(Locale.US, "%.1f MB/s", mbPerSec)
    }

    suspend fun installFromUri(
        uri: Uri,
        onProgress: (TransferProgress) -> Unit = {}
    ): IpaInstallReport = withContext(Dispatchers.IO) {
        val steps = mutableListOf<InstallStepResult>()
        val fileName = resolveDisplayName(uri) ?: "imported.ipa"
        val archiveSizeBytes = resolveFileSize(uri)
        val installStartMs = System.currentTimeMillis()

        // Best-effort cleanup of stale legacy cacheDir staging directories
        runCatching {
            context.cacheDir.listFiles()
                ?.filter { it.isDirectory && it.name.startsWith("ipa_staging_") }
                ?.forEach { it.deleteRecursively() }
        }

        // Stage directly inside LOKO2K root so commit to games/<slug>/app is ALWAYS an O(1) rename
        val tempRoot = File(storageLayout.rootDir, ".ipa_staging_$installStartMs").apply { mkdirs() }

        try {
            onProgress(
                TransferProgress(
                    stage = "Validating archive header",
                    fraction = 0.02f,
                    totalBytes = archiveSizeBytes,
                    currentFile = fileName
                )
            )
            val inputStream = context.contentResolver.openInputStream(uri)
                ?: return@withContext failReport(
                    fileName,
                    steps,
                    "Unable to open selected file stream from Android storage provider."
                )

            // Step 1: Validate ZIP magic bytes & extract safely with 1 MB SAF read-ahead
            var extractedEntries = 0
            var totalBytes = 0L
            var foundAppFolderName: String? = null
            var isZipValid = false
            var lastProgressEmitMs = 0L
            val countingStream = CountingInputStream(inputStream)

            BufferedInputStream(countingStream, 1024 * 1024).use { bis ->
                bis.mark(8)
                val header = ByteArray(4)
                val read = bis.read(header)
                bis.reset()
                isZipValid = read == 4 &&
                    header[0] == 0x50.toByte() && header[1] == 0x4B.toByte() &&
                    (header[2] == 0x03.toByte() || header[2] == 0x05.toByte())

                if (!isZipValid) {
                    steps.add(
                        InstallStepResult(
                            1,
                            "Validate IPA Archive",
                            CheckStatus.FAIL,
                            "File '$fileName' does not start with a valid ZIP/IPA signature (PK)."
                        )
                    )
                    return@withContext failReport(
                        fileName,
                        steps,
                        "Selected file is not a valid ZIP-based IPA archive."
                    )
                }

                steps.add(
                    InstallStepResult(
                        1,
                        "Validate IPA Archive",
                        CheckStatus.PASS,
                        "Valid ZIP/IPA archive header detected for '$fileName'."
                    )
                )

                val extractStartMs = System.currentTimeMillis()
                onProgress(
                    TransferProgress(
                        stage = "Extracting Payload/*.app",
                        fraction = if (archiveSizeBytes > 0L) 0.04f else null,
                        totalBytes = archiveSizeBytes,
                        currentFile = fileName
                    )
                )
                ZipInputStream(bis).use { zis ->
                    val buffer = ByteArray(512 * 1024)
                    val dirCache = HashSet<String>(128)
                    while (true) {
                        val entry = zis.nextEntry ?: break
                        val normalized = entry.name.replace('\\', '/')
                        if (normalized.startsWith("Payload/")) {
                            val slashIdx = normalized.indexOf('/', 8)
                            if (slashIdx > 8 && foundAppFolderName == null) {
                                val candidate = normalized.substring(8, slashIdx)
                                if (candidate.endsWith(".app")) foundAppFolderName = candidate
                            }
                        }
                        val outFile = storageLayout.resolveSafeZipEntry(tempRoot, normalized)
                        if (entry.isDirectory) {
                            if (dirCache.add(outFile.path)) outFile.mkdirs()
                        } else {
                            outFile.parentFile?.let { parent ->
                                if (dirCache.add(parent.path)) parent.mkdirs()
                            }
                            FileOutputStream(outFile).use { fos ->
                                while (true) {
                                    val len = zis.read(buffer)
                                    if (len <= 0) break
                                    fos.write(buffer, 0, len)
                                    totalBytes += len
                                    val now = System.currentTimeMillis()
                                    if (now - lastProgressEmitMs >= 160L) {
                                        lastProgressEmitMs = now
                                        val processed = if (archiveSizeBytes > 0L) {
                                            countingStream.bytesRead.coerceAtMost(archiveSizeBytes)
                                        } else totalBytes
                                        val frac = if (archiveSizeBytes > 0L) {
                                            0.04f + (countingStream.bytesRead.toFloat() / archiveSizeBytes.toFloat())
                                                .coerceIn(0f, 1f) * 0.80f
                                        } else null
                                        val speed = formatThroughput(totalBytes, extractStartMs, now)
                                        onProgress(
                                            TransferProgress(
                                                stage = "Extracting Payload/*.app · $speed",
                                                fraction = frac,
                                                bytesProcessed = processed,
                                                totalBytes = archiveSizeBytes,
                                                itemsProcessed = extractedEntries,
                                                currentFile = normalized.substringAfterLast('/')
                                            )
                                        )
                                    }
                                }
                            }
                            extractedEntries++
                        }
                        zis.closeEntry()
                    }
                }
            }

            // Step 2: Check Payload directory
            val payloadDir = File(tempRoot, "Payload")
            if (!payloadDir.exists() || !payloadDir.isDirectory) {
                steps.add(
                    InstallStepResult(
                        2,
                        "Locate Payload Directory",
                        CheckStatus.FAIL,
                        "No Payload/ directory found inside '$fileName' (extracted $extractedEntries entries)."
                    )
                )
                return@withContext failReport(
                    fileName,
                    steps,
                    "Archive extracted but is missing the required iOS Payload/ folder."
                )
            }
            val elapsedSec = ((System.currentTimeMillis() - installStartMs).coerceAtLeast(1L)) / 1000.0
            steps.add(
                InstallStepResult(
                    2,
                    "Locate Payload Directory",
                    CheckStatus.PASS,
                    String.format(
                        Locale.US,
                        "Extracted %d files (%s) in %.1fs.",
                        extractedEntries,
                        StorageLayout.formatBytes(totalBytes),
                        elapsedSec
                    )
                )
            )

            // Step 3: Detect .app bundle
            val appBundleDir = payloadDir.listFiles()
                ?.firstOrNull { it.isDirectory && it.name.endsWith(".app") }
            if (appBundleDir == null) {
                steps.add(
                    InstallStepResult(
                        3,
                        "Detect .app Bundle",
                        CheckStatus.FAIL,
                        "No .app bundle directory found inside Payload/."
                    )
                )
                return@withContext failReport(
                    fileName,
                    steps,
                    "Payload/ directory does not contain an iOS .app bundle."
                )
            }
            steps.add(
                InstallStepResult(
                    3,
                    "Detect .app Bundle",
                    CheckStatus.PASS,
                    "Found bundle: ${appBundleDir.name}"
                )
            )

            // Step 4: Parse Info.plist
            onProgress(
                TransferProgress(
                    stage = "Parsing Info.plist metadata",
                    fraction = 0.80f,
                    bytesProcessed = totalBytes,
                    totalBytes = totalBytes,
                    itemsProcessed = extractedEntries,
                    currentFile = "Info.plist"
                )
            )
            val infoPlistFile = File(appBundleDir, "Info.plist")
            if (!infoPlistFile.exists()) {
                steps.add(
                    InstallStepResult(
                        4,
                        "Parse Info.plist",
                        CheckStatus.FAIL,
                        "Info.plist is missing from ${appBundleDir.name}."
                    )
                )
                return@withContext failReport(
                    appBundleDir.nameWithoutExtension,
                    steps,
                    "Missing required Info.plist inside ${appBundleDir.name}."
                )
            }

            val plist = PlistParser.parse(infoPlistFile.readBytes())
            val bundleId = plist.bundleId ?: "unknown.${StorageLayout.sanitizeSlug(appBundleDir.nameWithoutExtension)}"
            val executableName = plist.executableName ?: appBundleDir.nameWithoutExtension
            val title = plist.displayName?.takeIf { it.isNotBlank() }
                ?: plist.bundleName?.takeIf { it.isNotBlank() }
                ?: appBundleDir.nameWithoutExtension
            val version = buildString {
                append(plist.shortVersion ?: "0.0")
                if (!plist.buildVersion.isNullOrBlank() && plist.buildVersion != plist.shortVersion) {
                    append(" (${plist.buildVersion})")
                }
            }

            steps.add(
                InstallStepResult(
                    4,
                    "Parse Info.plist",
                    if (plist.bundleId != null && plist.executableName != null) CheckStatus.PASS else CheckStatus.WARN,
                    buildString {
                        append("${plist.formatDetected}: id=$bundleId, exec=$executableName, ver=$version, minOS=${plist.minimumOsVersion ?: "unknown"}")
                        if (!plist.parseError.isNullOrBlank()) append(" (${plist.parseError})")
                    }
                )
            )

            // Step 5: Move/copy bundle into managed LOKO2K directory hierarchy with live progress
            val folderSlug = StorageLayout.sanitizeSlug(
                if (bundleId.contains("nba2k", ignoreCase = true)) "NBA2K26" else title
            )
            val gameRoot = storageLayout.ensureGameDirectories(folderSlug)
            val targetAppDir = File(gameRoot, "app/${appBundleDir.name}")
            val stagingAppDir = File(gameRoot, "app/.staging_${appBundleDir.name}")
            if (stagingAppDir.exists()) stagingAppDir.deleteRecursively()

            // Fast path: O(1) instant rename since tempRoot lives inside storageLayout.rootDir
            var bundleCopiedBytes = totalBytes
            var bundleCopiedCount = extractedEntries
            val fastMoved = stagingAppDir.parentFile?.mkdirs() != false && appBundleDir.renameTo(stagingAppDir)
            if (fastMoved) {
                onProgress(
                    TransferProgress(
                        stage = "Moved bundle into LOKO2K storage (instant)",
                        fraction = 0.94f,
                        bytesProcessed = totalBytes,
                        totalBytes = totalBytes,
                        itemsProcessed = extractedEntries,
                        currentFile = appBundleDir.name
                    )
                )
            } else {
                val bundleFiles = appBundleDir.walkTopDown().filter { it.isFile }.toList()
                val bundleTotalBytes = bundleFiles.sumOf { it.length() }.coerceAtLeast(1L)
                bundleCopiedBytes = 0L
                bundleCopiedCount = 0
                stagingAppDir.mkdirs()
                val copyBuf = ByteArray(1024 * 1024)
                val copyStartMs = System.currentTimeMillis()
                lastProgressEmitMs = 0L

                bundleFiles.forEach { src ->
                    val rel = src.relativeTo(appBundleDir).path
                    val dst = File(stagingAppDir, rel)
                    dst.parentFile?.mkdirs()
                    BufferedInputStream(src.inputStream(), 1024 * 1024).use { ins ->
                        FileOutputStream(dst).use { out ->
                            while (true) {
                                val len = ins.read(copyBuf)
                                if (len <= 0) break
                                out.write(copyBuf, 0, len)
                                bundleCopiedBytes += len
                                val now = System.currentTimeMillis()
                                if (now - lastProgressEmitMs >= 160L) {
                                    lastProgressEmitMs = now
                                    val copyFrac = (bundleCopiedBytes.toFloat() / bundleTotalBytes.toFloat()).coerceIn(0f, 1f)
                                    val speed = formatThroughput(bundleCopiedBytes, copyStartMs, now)
                                    onProgress(
                                        TransferProgress(
                                            stage = "Installing bundle · $speed",
                                            fraction = 0.85f + copyFrac * 0.09f,
                                            bytesProcessed = bundleCopiedBytes,
                                            totalBytes = bundleTotalBytes,
                                            itemsProcessed = bundleCopiedCount,
                                            currentFile = src.name
                                        )
                                    )
                                }
                            }
                        }
                    }
                    bundleCopiedCount++
                }
            }

            fun findExecutableIn(dir: File): File {
                val exact = File(dir, executableName)
                if (exact.exists() && exact.length() > 0L) return exact
                val trimmed = executableName.trim()
                val topFiles = dir.listFiles()?.filter { it.isFile } ?: emptyList()
                val match = topFiles.firstOrNull {
                    it.name.equals(trimmed, ignoreCase = true) ||
                        it.name.equals(dir.nameWithoutExtension, ignoreCase = true)
                }
                return match ?: exact
            }

            onProgress(
                TransferProgress(
                    stage = "Auditing Mach-O binary & DRM",
                    fraction = 0.96f,
                    bytesProcessed = bundleCopiedBytes,
                    totalBytes = bundleCopiedBytes,
                    itemsProcessed = bundleCopiedCount,
                    currentFile = executableName
                )
            )
            val stagedExecFile = findExecutableIn(stagingAppDir)
            val resolvedExecutableName = stagedExecFile.name
            val stagedMachO = MachOParser.inspectExecutable(stagedExecFile)
            val existingValidExec = if (!stagedMachO.isValidMachO && targetAppDir.exists()) {
                val ex = findExecutableIn(targetAppDir)
                ex.exists() && MachOParser.inspectExecutable(ex).isValidMachO
            } else {
                false
            }
            if (!stagedMachO.isValidMachO && existingValidExec) {
                stagingAppDir.deleteRecursively()
                steps.add(
                    InstallStepResult(
                        5,
                        "Preserve Existing Install",
                        CheckStatus.FAIL,
                        "New import was incomplete (${StorageLayout.formatBytes(bundleCopiedBytes)}, $bundleCopiedCount files) and missing valid '$executableName'. Kept previous working install."
                    )
                )
                return@withContext failReport(
                    fileName,
                    steps,
                    "Incomplete IPA import (${StorageLayout.formatBytes(bundleCopiedBytes)}). Previous working bundle was preserved."
                )
            }

            val backupDir = File(gameRoot, "app/.bak_${appBundleDir.name}")
            if (backupDir.exists()) backupDir.deleteRecursively()
            val movedOld = if (targetAppDir.exists()) targetAppDir.renameTo(backupDir) else true
            if (!movedOld) {
                targetAppDir.deleteRecursively()
            }
            if (stagingAppDir.renameTo(targetAppDir)) {
                if (backupDir.exists()) backupDir.deleteRecursively()
            } else {
                targetAppDir.mkdirs()
                stagingAppDir.copyRecursively(targetAppDir, overwrite = true)
                stagingAppDir.deleteRecursively()
                if (backupDir.exists()) backupDir.deleteRecursively()
            }

            steps.add(
                InstallStepResult(
                    5,
                    "Create Directory Layout",
                    CheckStatus.PASS,
                    "Installed into LOKO2K/games/${gameRoot.name}/{app,data,documents,library,cache,saves,resources,config,logs}/ (${StorageLayout.formatBytes(bundleCopiedBytes)}, $bundleCopiedCount files)"
                )
            )

            // Step 6: Reuse the single Mach-O audit result (avoids reading + hashing 212 MB twice)
            val machO = stagedMachO
            val execStepStatus = when {
                !machO.isValidMachO -> CheckStatus.FAIL
                !machO.hasArm64 -> CheckStatus.FAIL
                machO.isFairPlayEncrypted -> CheckStatus.BLOCKED
                else -> CheckStatus.PASS
            }
            val execSummary = when {
                !machO.isValidMachO -> machO.parseError ?: "Executable '$resolvedExecutableName' invalid or missing (${StorageLayout.formatBytes(bundleCopiedBytes)} extracted across $bundleCopiedCount files)."
                !machO.hasArm64 -> "Architectures: ${machO.architectures.joinToString()} (ARM64 missing)"
                machO.isFairPlayEncrypted -> "ARM64 valid, but FairPlay encrypted (LC_ENCRYPTION_INFO_64 cryptid=${machO.cryptId}). Cannot execute without decrypted binary."
                else -> "${machO.fileFormatLabel} · ${machO.cpuSubtypeLabel} · ${machO.linkedDylibs.size} dylibs · ${StorageLayout.formatBytes(machO.fileSizeBytes)}"
            }
            steps.add(InstallStepResult(6, "Mach-O Executable Audit", execStepStatus, execSummary))

            // Step 7: Runtime & Graphics Framework Dependency Check
            val usesMetal = machO.linkedDylibs.any { it.contains("Metal", ignoreCase = true) }
            val usesUiKit = machO.linkedDylibs.any { it.contains("UIKit", ignoreCase = true) }
            val usesGameKit = machO.linkedDylibs.any { it.contains("GameKit", ignoreCase = true) || it.contains("GameController", ignoreCase = true) }
            val runtimeStatus = when {
                !machO.isValidMachO || !machO.hasArm64 -> "Incompatible Binary"
                machO.isFairPlayEncrypted -> "Blocked (FairPlay DRM)"
                usesUiKit || usesGameKit -> "Missing iOS Frameworks"
                else -> "Partial Audit"
            }
            val gfxStatus = when {
                usesMetal -> "Metal -> Vulkan Required"
                machO.isValidMachO -> "No Direct Metal Dylib"
                else -> "Unknown"
            }
            steps.add(
                InstallStepResult(
                    7,
                    "iOS Framework Dependencies",
                    if (machO.linkedDylibs.isEmpty()) CheckStatus.WARN else CheckStatus.BLOCKED,
                    buildString {
                        append("Detected ${machO.linkedDylibs.size} linked libraries.")
                        if (usesMetal) append(" Metal API translation required.")
                        if (usesUiKit) append(" UIKit lifecycle bridge missing.")
                        if (usesGameKit) append(" GameKit/Arcade entitlements unimplemented.")
                    }
                )
            )

            // Extract & uncrush best iOS app icon from Info.plist / .app bundle
            val iconPath = com.example.core.parser.IosIconExtractor.extractBestIcon(targetAppDir, gameRoot)

            val installStatus = when {
                !machO.isValidMachO -> "Extracted (Invalid Exec)"
                !machO.hasArm64 -> "Extracted (Non-ARM64)"
                machO.isFairPlayEncrypted -> "Installed (DRM Locked)"
                else -> "Installed (Not Playable)"
            }
            val generatedGameId = "game_${StorageLayout.sanitizeSlug(folderSlug)}_${UUID.randomUUID().toString().take(8)}"
            val installedAtMs = System.currentTimeMillis()
            val iconSize = iconPath?.let { runCatching { File(it).length() }.getOrDefault(0L) } ?: 0L
            val installLogFile = File(gameRoot, "logs/install.log")
            installLogFile.writeText(
                steps.joinToString("\n") { "[${it.status}] Step ${it.index}: ${it.title} — ${it.detail}" }
            )
            val approxTotalSize = bundleCopiedBytes + installLogFile.length() + iconSize

            // Write real install manifest with full auto-restore metadata into managed game directory
            val manifestFile = File(gameRoot, "config/install_manifest.txt")
            val manifestText = buildString {
                appendLine("LOKO2K Install Manifest")
                appendLine("GameID: $generatedGameId")
                appendLine("Title: $title")
                appendLine("BundleID: $bundleId")
                appendLine("Version: $version")
                appendLine("Executable: $resolvedExecutableName")
                appendLine("AppBundle: ${targetAppDir.absolutePath}")
                appendLine("IconPath: ${iconPath.orEmpty()}")
                appendLine("TotalSize: $approxTotalSize")
                appendLine("MachOFormat: ${machO.fileFormatLabel}")
                appendLine("Architectures: ${machO.architectures.joinToString()}")
                appendLine("Segments: ${machO.segmentNames.joinToString(", ")}")
                appendLine("HasArm64: ${machO.hasArm64}")
                appendLine("IsValidMachO: ${machO.isValidMachO}")
                appendLine("CryptID: ${machO.cryptId}")
                appendLine("SHA256: ${machO.sha256}")
                appendLine("MinOS: ${machO.minOsVersion ?: plist.minimumOsVersion ?: "unknown"}")
                appendLine("InstallStatus: $installStatus")
                appendLine("RuntimeCompat: $runtimeStatus")
                appendLine("GraphicsCompat: $gfxStatus")
                appendLine("InstalledAt: $installedAtMs")
                appendLine("LinkedDylibs:")
                machO.linkedDylibs.forEach { appendLine("  - $it") }
            }
            manifestFile.writeText(manifestText)

            IpaInstallReport(
                success = true,
                gameId = generatedGameId,
                displayTitle = title,
                bundleId = bundleId,
                version = version,
                executableName = resolvedExecutableName,
                rootPath = gameRoot.absolutePath,
                appBundlePath = targetAppDir.absolutePath,
                iconPath = iconPath,
                installedSizeBytes = approxTotalSize + manifestFile.length(),
                plistMetadata = plist,
                machOInfo = machO,
                installStatusLabel = installStatus,
                runtimeCompatibilityStatus = runtimeStatus,
                graphicsCompatibilityStatus = gfxStatus,
                steps = steps
            )
        } catch (e: Exception) {
            steps.add(
                InstallStepResult(
                    steps.size + 1,
                    "Extraction Error",
                    CheckStatus.FAIL,
                    e.message ?: e.javaClass.simpleName
                )
            )
            failReport(fileName, steps, e.message ?: "Unexpected installation failure.")
        } finally {
            tempRoot.deleteRecursively()
        }
    }

    private fun failReport(
        name: String,
        steps: List<InstallStepResult>,
        error: String
    ) = IpaInstallReport(
        success = false,
        gameId = null,
        displayTitle = name,
        bundleId = "",
        version = "",
        executableName = "",
        rootPath = null,
        appBundlePath = null,
        iconPath = null,
        installedSizeBytes = 0L,
        plistMetadata = null,
        machOInfo = null,
        installStatusLabel = "Install Failed",
        runtimeCompatibilityStatus = "Failed",
        graphicsCompatibilityStatus = "Unknown",
        steps = steps,
        errorMessage = error
    )

    private fun resolveDisplayName(uri: Uri): String? {
        return try {
            context.contentResolver.query(uri, arrayOf(OpenableColumns.DISPLAY_NAME), null, null, null)
                ?.use { cursor ->
                    if (cursor.moveToFirst()) cursor.getString(0) else null
                }
        } catch (_: Exception) {
            uri.lastPathSegment
        }
    }

    private fun resolveFileSize(uri: Uri): Long {
        return try {
            context.contentResolver.query(uri, arrayOf(OpenableColumns.SIZE), null, null, null)
                ?.use { cursor ->
                    if (cursor.moveToFirst() && !cursor.isNull(0)) cursor.getLong(0) else 0L
                } ?: 0L
        } catch (_: Exception) {
            0L
        }
    }
}

internal class CountingInputStream(input: InputStream) : FilterInputStream(input) {
    @Volatile
    var bytesRead: Long = 0L
        private set

    override fun read(): Int {
        val b = super.read()
        if (b >= 0) bytesRead++
        return b
    }

    override fun read(b: ByteArray, off: Int, len: Int): Int {
        val n = super.read(b, off, len)
        if (n > 0) bytesRead += n
        return n
    }

    override fun skip(n: Long): Long {
        val s = super.skip(n)
        if (s > 0) bytesRead += s
        return s
    }
}
