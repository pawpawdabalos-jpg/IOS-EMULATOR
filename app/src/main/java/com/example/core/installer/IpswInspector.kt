package com.example.core.installer

import android.content.Context
import android.net.Uri
import android.provider.OpenableColumns
import com.example.core.model.CheckStatus
import com.example.core.model.InstallStepResult
import com.example.core.model.TransferProgress
import com.example.core.parser.PlistParser
import com.example.core.storage.StorageLayout
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import java.io.BufferedInputStream
import java.io.ByteArrayOutputStream
import java.io.File
import java.util.UUID
import java.util.zip.ZipInputStream

data class IpswInspectionReport(
    val success: Boolean,
    val firmwareId: String?,
    val fileName: String,
    val archiveSizeBytes: Long,
    val iosVersion: String,
    val buildVersion: String,
    val supportedDevices: List<String>,
    val manifestFormat: String,
    val entryCount: Int,
    val uncompressedBytes: Long,
    val kernelCacheName: String?,
    val dmgImages: List<String>,
    val hasAeaEncryptedDmg: Boolean,
    val hasBuildManifest: Boolean,
    val hasRestorePlist: Boolean,
    val hasDeviceTree: Boolean,
    val metadataDirPath: String?,
    val compatibilityStatus: String,
    val steps: List<InstallStepResult>,
    val errorMessage: String? = null
)

/**
 * Real streaming Apple IPSW firmware inspector.
 * Safely reads BuildManifest.plist and Restore.plist plus component inventory
 * WITHOUT dumping 7–10 GB RootFS DMGs onto phone storage.
 */
class IpswInspector(
    private val context: Context,
    private val storageLayout: StorageLayout
) {
    suspend fun inspectAndRegister(
        uri: Uri,
        onProgress: (TransferProgress) -> Unit = {}
    ): IpswInspectionReport = withContext(Dispatchers.IO) {
        val steps = mutableListOf<InstallStepResult>()
        val fileName = resolveDisplayName(uri) ?: "firmware.ipsw"
        val archiveSize = resolveFileSize(uri)

        val input = context.contentResolver.openInputStream(uri)
            ?: return@withContext fail(fileName, archiveSize, steps, "Unable to open selected .ipsw stream.")

        try {
            onProgress(
                TransferProgress(
                    stage = "Validating IPSW header",
                    fraction = 0.02f,
                    totalBytes = archiveSize,
                    currentFile = fileName
                )
            )
            var entryCount = 0
            var uncompressedTotal = 0L
            var hasBuildManifest = false
            var hasRestorePlist = false
            var hasDeviceTree = false
            var kernelCacheName: String? = null
            val dmgImages = mutableListOf<String>()
            var buildManifestBytes: ByteArray? = null
            var restorePlistBytes: ByteArray? = null
            var lastEmitMs = 0L
            val counting = CountingInputStream(input)

            BufferedInputStream(counting, 64 * 1024).use { bis ->
                bis.mark(8)
                val header = ByteArray(4)
                val read = bis.read(header)
                bis.reset()
                val isZip = read == 4 &&
                    header[0] == 0x50.toByte() && header[1] == 0x4B.toByte() &&
                    (header[2] == 0x03.toByte() || header[2] == 0x05.toByte())

                if (!isZip) {
                    steps.add(
                        InstallStepResult(
                            1,
                            "Validate IPSW Archive",
                            CheckStatus.FAIL,
                            "File '$fileName' does not have a valid ZIP/IPSW header (PK)."
                        )
                    )
                    return@withContext fail(fileName, archiveSize, steps, "Selected file is not a valid ZIP-based Apple IPSW firmware package.")
                }

                steps.add(
                    InstallStepResult(
                        1,
                        "Validate IPSW Archive",
                        CheckStatus.PASS,
                        "Valid ZIP/IPSW header (${StorageLayout.formatBytes(archiveSize)} archive)."
                    )
                )

                onProgress(
                    TransferProgress(
                        stage = "Scanning IPSW entries",
                        fraction = if (archiveSize > 0L) 0.04f else null,
                        totalBytes = archiveSize,
                        currentFile = fileName
                    )
                )
                ZipInputStream(bis).use { zis ->
                    val skipBuf = ByteArray(64 * 1024)
                    while (true) {
                        val entry = zis.nextEntry ?: break
                        val name = entry.name.replace('\\', '/')
                        val lower = name.lowercase()
                        entryCount++

                        val reportedSize = entry.size
                        if (reportedSize > 0L) uncompressedTotal += reportedSize

                        if (!entry.isDirectory) {
                            when {
                                name == "BuildManifest.plist" -> {
                                    hasBuildManifest = true
                                    buildManifestBytes = readSmallEntry(zis, MAX_PLIST_BYTES)
                                }
                                name == "Restore.plist" -> {
                                    hasRestorePlist = true
                                    restorePlistBytes = readSmallEntry(zis, MAX_PLIST_BYTES)
                                }
                                lower.contains("kernelcache") && kernelCacheName == null -> {
                                    kernelCacheName = name
                                }
                                lower.endsWith(".dmg") || lower.endsWith(".dmg.aea") -> {
                                    if (dmgImages.size < 40) dmgImages.add(name)
                                }
                                lower.contains("devicetree") -> {
                                    hasDeviceTree = true
                                }
                            }
                        }

                        val now = System.currentTimeMillis()
                        if (entryCount % 15 == 0 || now - lastEmitMs >= 150L) {
                            lastEmitMs = now
                            val frac = if (archiveSize > 0L) {
                                0.04f + (counting.bytesRead.toFloat() / archiveSize.toFloat()).coerceIn(0f, 1f) * 0.86f
                            } else null
                            onProgress(
                                TransferProgress(
                                    stage = "Scanning IPSW entries",
                                    fraction = frac,
                                    bytesProcessed = if (archiveSize > 0L) counting.bytesRead.coerceAtMost(archiveSize) else counting.bytesRead,
                                    totalBytes = archiveSize,
                                    itemsProcessed = entryCount,
                                    currentFile = name.substringAfterLast('/')
                                )
                            )
                        }
                        // Ensure stream advances if entry wasn't read fully
                        if (name != "BuildManifest.plist" && name != "Restore.plist") {
                            if (reportedSize <= 0L) {
                                // Only skip-read unknown sizes briefly to count; avoid huge 8GB stall
                                zis.closeEntry()
                                continue
                            }
                        }
                        // zis.closeEntry handles skipping remaining entry bytes in Java ZipInputStream
                        try {
                            zis.closeEntry()
                        } catch (_: Exception) {
                            while (zis.read(skipBuf) > 0) { /* advance */ }
                        }
                    }
                }
            }

            steps.add(
                InstallStepResult(
                    2,
                    "Scan Firmware Contents",
                    if (entryCount > 0) CheckStatus.PASS else CheckStatus.FAIL,
                    "Indexed $entryCount entries · ${dmgImages.size} DMG image(s) · kernelcache=${kernelCacheName ?: "not found"} · DeviceTree=${if (hasDeviceTree) "found" else "not found"}"
                )
            )

            // Step 3: Parse BuildManifest.plist / Restore.plist
            onProgress(
                TransferProgress(
                    stage = "Parsing BuildManifest & Restore plists",
                    fraction = 0.94f,
                    bytesProcessed = archiveSize,
                    totalBytes = archiveSize,
                    itemsProcessed = entryCount,
                    currentFile = "BuildManifest.plist"
                )
            )
            var iosVersion = "Unknown"
            var buildVersion = "Unknown"
            var manifestFormat = "Missing"
            var supportedDevices = emptyList<String>()

            val targetBytes = buildManifestBytes ?: restorePlistBytes
            if (targetBytes != null) {
                try {
                    val (fmt, dict) = PlistParser.parseRawDict(targetBytes)
                    manifestFormat = fmt
                    iosVersion = dict["ProductVersion"]?.toString() ?: iosVersion
                    buildVersion = dict["ProductBuildVersion"]?.toString() ?: buildVersion
                    val products = (dict["SupportedProductTypes"] as? List<*>)
                        ?.mapNotNull { it?.toString() }
                        ?: emptyList()
                    supportedDevices = products.distinct()
                } catch (e: Exception) {
                    manifestFormat = "Parse Error: ${e.message ?: e.javaClass.simpleName}"
                }
            }
            // Fallback version extraction from Restore.plist if BuildManifest lacked one
            if ((iosVersion == "Unknown" || buildVersion == "Unknown") && restorePlistBytes != null && targetBytes !== restorePlistBytes) {
                try {
                    val (_, rDict) = PlistParser.parseRawDict(restorePlistBytes!!)
                    if (iosVersion == "Unknown") iosVersion = rDict["ProductVersion"]?.toString() ?: iosVersion
                    if (buildVersion == "Unknown") buildVersion = rDict["ProductBuildVersion"]?.toString() ?: buildVersion
                    if (supportedDevices.isEmpty()) {
                        supportedDevices = (rDict["SupportedProductTypes"] as? List<*>)
                            ?.mapNotNull { it?.toString() }?.distinct().orEmpty()
                    }
                } catch (_: Exception) { }
            }

            steps.add(
                InstallStepResult(
                    3,
                    "Parse Manifest Metadata",
                    if (hasBuildManifest || hasRestorePlist) CheckStatus.PASS else CheckStatus.WARN,
                    "$manifestFormat · iOS $iosVersion ($buildVersion) · ${supportedDevices.size} device model(s)"
                )
            )

            // Step 4: Encryption & Bootability Reality Check
            val hasAea = dmgImages.any { it.endsWith(".aea", ignoreCase = true) }
            val bootStatus = when {
                !hasBuildManifest && !hasRestorePlist -> "Incomplete IPSW"
                hasAea -> "Registered (AEA Encrypted • Not Bootable)"
                else -> "Registered (iOS SoC/iBoot Missing)"
            }
            steps.add(
                InstallStepResult(
                    4,
                    "DMG Encryption & IM4P Check",
                    if (hasAea) CheckStatus.BLOCKED else CheckStatus.WARN,
                    if (hasAea) {
                        "Detected Apple Encrypted Archive (.dmg.aea) system image(s). Cannot decrypt or mount without Apple keys."
                    } else {
                        "Found ${dmgImages.size} DMG image(s). RootFS/kernelcache mounting requires LZFSE/IM4P unpacking and Apple silicon SoC emulation."
                    }
                )
            )

            steps.add(
                InstallStepResult(
                    5,
                    "Android Boot Compatibility",
                    CheckStatus.BLOCKED,
                    "LOKO2K cannot boot raw iOS IPSW firmware on Android. Full Apple iBoot/SEP, MMU, AGX Metal GPU, NVMe/ANS, and SoC emulation do not exist on Android."
                )
            )

            // Save small extracted manifests & audit log into LOKO2K/firmware/<slug>/
            val slug = StorageLayout.sanitizeSlug("iOS_${iosVersion}_${buildVersion}")
            val fwDir = File(storageLayout.rootDir, "firmware/$slug").apply { mkdirs() }
            buildManifestBytes?.let { File(fwDir, "BuildManifest.plist").writeBytes(it) }
            restorePlistBytes?.let { File(fwDir, "Restore.plist").writeBytes(it) }
            File(fwDir, "ipsw_audit.log").writeText(
                steps.joinToString("\n") { "[${it.status}] Step ${it.index}: ${it.title} — ${it.detail}" }
            )

            IpswInspectionReport(
                success = true,
                firmwareId = UUID.randomUUID().toString(),
                fileName = fileName,
                archiveSizeBytes = archiveSize,
                iosVersion = iosVersion,
                buildVersion = buildVersion,
                supportedDevices = supportedDevices,
                manifestFormat = manifestFormat,
                entryCount = entryCount,
                uncompressedBytes = uncompressedTotal,
                kernelCacheName = kernelCacheName,
                dmgImages = dmgImages,
                hasAeaEncryptedDmg = hasAea,
                hasBuildManifest = hasBuildManifest,
                hasRestorePlist = hasRestorePlist,
                hasDeviceTree = hasDeviceTree,
                metadataDirPath = fwDir.absolutePath,
                compatibilityStatus = bootStatus,
                steps = steps
            )
        } catch (e: Exception) {
            steps.add(
                InstallStepResult(
                    steps.size + 1,
                    "IPSW Read Error",
                    CheckStatus.FAIL,
                    e.message ?: e.javaClass.simpleName
                )
            )
            fail(fileName, archiveSize, steps, e.message ?: "Unexpected IPSW scan failure.")
        }
    }

    private fun readSmallEntry(zis: ZipInputStream, maxBytes: Int): ByteArray {
        val out = ByteArrayOutputStream()
        val buf = ByteArray(16 * 1024)
        var total = 0
        while (total < maxBytes) {
            val len = zis.read(buf, 0, minOf(buf.size, maxBytes - total))
            if (len <= 0) break
            out.write(buf, 0, len)
            total += len
        }
        return out.toByteArray()
    }

    private fun resolveDisplayName(uri: Uri): String? = try {
        context.contentResolver.query(uri, arrayOf(OpenableColumns.DISPLAY_NAME), null, null, null)
            ?.use { cursor -> if (cursor.moveToFirst()) cursor.getString(0) else null }
    } catch (_: Exception) {
        uri.lastPathSegment
    }

    private fun resolveFileSize(uri: Uri): Long = try {
        context.contentResolver.query(uri, arrayOf(OpenableColumns.SIZE), null, null, null)
            ?.use { cursor -> if (cursor.moveToFirst()) cursor.getLong(0) else 0L } ?: 0L
    } catch (_: Exception) {
        0L
    }

    private fun fail(
        name: String,
        size: Long,
        steps: List<InstallStepResult>,
        error: String
    ) = IpswInspectionReport(
        success = false,
        firmwareId = null,
        fileName = name,
        archiveSizeBytes = size,
        iosVersion = "Unknown",
        buildVersion = "Unknown",
        supportedDevices = emptyList(),
        manifestFormat = "Failed",
        entryCount = 0,
        uncompressedBytes = 0L,
        kernelCacheName = null,
        dmgImages = emptyList(),
        hasAeaEncryptedDmg = false,
        hasBuildManifest = false,
        hasRestorePlist = false,
        hasDeviceTree = false,
        metadataDirPath = null,
        compatibilityStatus = "Scan Failed",
        steps = steps,
        errorMessage = error
    )

    companion object {
        // BuildManifest.plist is usually 50KB - 4MB; cap at 12MB to protect phone RAM
        private const val MAX_PLIST_BYTES = 12 * 1024 * 1024
    }
}
