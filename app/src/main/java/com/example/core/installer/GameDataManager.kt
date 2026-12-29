package com.example.core.installer

import android.content.Context
import android.net.Uri
import android.provider.OpenableColumns
import com.example.core.model.ArchiveEntryPreview
import com.example.core.model.GameDataDestination
import com.example.core.model.TransferProgress
import com.example.core.parser.MachOParser
import com.example.core.storage.StorageLayout
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import java.io.BufferedInputStream
import java.io.File
import java.io.FileOutputStream
import java.security.MessageDigest
import java.util.Locale
import java.util.zip.ZipInputStream

data class DataImportResult(
    val success: Boolean,
    val sourceName: String,
    val sourceType: String,
    val filesCopied: Int,
    val duplicatesSkipped: Int,
    val totalBytesCopied: Long,
    val destinationPath: String,
    val sha256Checksum: String,
    val warnings: List<String>,
    val errorMessage: String? = null
)

data class IntegrityCheckResult(
    val packageName: String,
    val exists: Boolean,
    val fileCount: Int,
    val totalBytes: Long,
    val verifiedOk: Boolean,
    val message: String
)

/**
 * Real Game Data Manager supporting ZIP extraction, raw resource files,
 * and Android OBB detection (with explicit compatibility warning).
 */
class GameDataManager(
    private val context: Context,
    private val storageLayout: StorageLayout
) {
    private fun formatThroughput(bytes: Long, startMs: Long, nowMs: Long): String {
        val elapsedSec = ((nowMs - startMs).coerceAtLeast(1L)) / 1000.0
        val mbPerSec = (bytes / 1_048_576.0) / elapsedSec
        return if (mbPerSec >= 1.0) String.format(Locale.US, "%.0f MB/s", mbPerSec)
        else String.format(Locale.US, "%.1f MB/s", mbPerSec)
    }

    private fun toHex(bytes: ByteArray): String = buildString(bytes.size * 2) {
        for (b in bytes) {
            append(((b.toInt() ushr 4) and 0xF).toString(16))
            append((b.toInt() and 0xF).toString(16))
        }
    }

    suspend fun previewArchive(
        uri: Uri,
        gameRootPath: String,
        destination: GameDataDestination,
        onProgress: (TransferProgress) -> Unit = {}
    ): Pair<String, List<ArchiveEntryPreview>> = withContext(Dispatchers.IO) {
        val fileName = resolveDisplayName(uri) ?: "data_package"
        val archiveSize = resolveFileSize(uri)
        val destDir = storageLayout.getSubDirectory(gameRootPath, destination)
        val previews = mutableListOf<ArchiveEntryPreview>()

        onProgress(
            TransferProgress(
                stage = "Reading package index",
                fraction = if (archiveSize > 0L) 0.05f else null,
                totalBytes = archiveSize,
                currentFile = fileName
            )
        )

        val input = context.contentResolver.openInputStream(uri)
            ?: return@withContext fileName to emptyList()

        val counting = CountingInputStream(input)
        BufferedInputStream(counting, 1024 * 1024).use { bis ->
            bis.mark(8)
            val magic = ByteArray(4)
            val read = bis.read(magic)
            bis.reset()
            val isZip = read == 4 && magic[0] == 0x50.toByte() && magic[1] == 0x4B.toByte()
            if (isZip) {
                ZipInputStream(bis).use { zis ->
                    var count = 0
                    while (count < 250) {
                        val entry = zis.nextEntry ?: break
                        val target = File(destDir, entry.name.replace('\\', '/'))
                        previews.add(
                            ArchiveEntryPreview(
                                path = entry.name,
                                sizeBytes = entry.size.coerceAtLeast(0L),
                                isDirectory = entry.isDirectory,
                                isDuplicate = !entry.isDirectory && target.exists()
                            )
                        )
                        zis.closeEntry()
                        count++
                        if (count % 20 == 0) {
                            onProgress(
                                TransferProgress(
                                    stage = "Previewing ZIP entries",
                                    fraction = if (archiveSize > 0L) {
                                        (counting.bytesRead.toFloat() / archiveSize.toFloat()).coerceIn(0.05f, 0.98f)
                                    } else null,
                                    bytesProcessed = counting.bytesRead,
                                    totalBytes = archiveSize,
                                    itemsProcessed = count,
                                    currentFile = entry.name.substringAfterLast('/')
                                )
                            )
                        }
                    }
                }
            } else {
                val target = File(destDir, fileName)
                previews.add(
                    ArchiveEntryPreview(
                        path = fileName,
                        sizeBytes = archiveSize,
                        isDirectory = false,
                        isDuplicate = target.exists()
                    )
                )
            }
        }
        fileName to previews
    }

    suspend fun importDataFile(
        uri: Uri,
        gameRootPath: String,
        destination: GameDataDestination,
        extractIfZip: Boolean,
        skipDuplicates: Boolean,
        onProgress: (TransferProgress) -> Unit = {}
    ): DataImportResult = withContext(Dispatchers.IO) {
        val fileName = resolveDisplayName(uri) ?: "imported_resource.bin"
        val archiveSize = resolveFileSize(uri)
        val ext = fileName.substringAfterLast('.', "").lowercase()
        val destDir = storageLayout.getSubDirectory(gameRootPath, destination)
        val warnings = mutableListOf<String>()

        if (ext == "obb") {
            warnings.add(
                "Android .obb package detected. OBB expansion files are NOT interchangeable with iOS game data containers; mapped as raw archive only."
            )
        }
        if (destination == GameDataDestination.APP_BUNDLE) {
            warnings.add(
                "Files were mapped into the .app bundle override directory. Standard iOS data belongs in data/, documents/, library/, or resources/."
            )
        }

        val input = context.contentResolver.openInputStream(uri)
            ?: return@withContext DataImportResult(
                success = false,
                sourceName = fileName,
                sourceType = ext.ifBlank { "file" }.uppercase(),
                filesCopied = 0,
                duplicatesSkipped = 0,
                totalBytesCopied = 0L,
                destinationPath = destDir.absolutePath,
                sha256Checksum = "",
                warnings = warnings,
                errorMessage = "Could not open selected data file stream."
            )

        try {
            var copied = 0
            var duplicates = 0
            var bytesCopied = 0L
            var checksum = ""
            var sourceType = when (ext) {
                "zip" -> "ZIP"
                "obb" -> "OBB"
                "pak" -> "PAK"
                "bundle" -> "BUNDLE"
                else -> "RESOURCE"
            }

            val startMs = System.currentTimeMillis()
            val counting = CountingInputStream(input)
            var lastEmitMs = 0L

            BufferedInputStream(counting, 1024 * 1024).use { bis ->
                bis.mark(8)
                val header = ByteArray(4)
                val read = bis.read(header)
                bis.reset()
                val isZipSignature = read == 4 && header[0] == 0x50.toByte() && header[1] == 0x4B.toByte()

                if (isZipSignature && extractIfZip) {
                    sourceType = if (ext == "obb") "OBB (ZIP)" else "ZIP Archive"
                    onProgress(
                        TransferProgress(
                            stage = "Extracting data to ${destination.folderName}/",
                            fraction = if (archiveSize > 0L) 0.02f else null,
                            totalBytes = archiveSize,
                            currentFile = fileName
                        )
                    )
                    ZipInputStream(bis).use { zis ->
                        val buf = ByteArray(512 * 1024)
                        val dirCache = HashSet<String>(128)
                        while (true) {
                            val entry = zis.nextEntry ?: break
                            val target = storageLayout.resolveSafeZipEntry(destDir, entry.name)
                            if (entry.isDirectory) {
                                if (dirCache.add(target.path)) target.mkdirs()
                            } else {
                                if (target.exists() && skipDuplicates) {
                                    duplicates++
                                } else {
                                    target.parentFile?.let { parent ->
                                        if (dirCache.add(parent.path)) parent.mkdirs()
                                    }
                                    // Hash the first reasonable file inline — zero second disk pass
                                    val entryDigest = if (checksum.isEmpty() && entry.size in 0L until 64L * 1024L * 1024L) {
                                        MessageDigest.getInstance("SHA-256")
                                    } else null
                                    var entryBytes = 0L
                                    FileOutputStream(target).use { fos ->
                                        while (true) {
                                            val len = zis.read(buf)
                                            if (len <= 0) break
                                            fos.write(buf, 0, len)
                                            bytesCopied += len
                                            entryBytes += len
                                            if (entryDigest != null && entryBytes <= 64L * 1024L * 1024L) {
                                                entryDigest.update(buf, 0, len)
                                            }
                                            val now = System.currentTimeMillis()
                                            if (now - lastEmitMs >= 160L) {
                                                lastEmitMs = now
                                                val frac = if (archiveSize > 0L) {
                                                    (counting.bytesRead.toFloat() / archiveSize.toFloat()).coerceIn(0f, 0.99f)
                                                } else null
                                                val speed = formatThroughput(bytesCopied, startMs, now)
                                                onProgress(
                                                    TransferProgress(
                                                        stage = "Extracting to ${destination.folderName}/ · $speed",
                                                        fraction = frac,
                                                        bytesProcessed = if (archiveSize > 0L) counting.bytesRead.coerceAtMost(archiveSize) else bytesCopied,
                                                        totalBytes = archiveSize,
                                                        itemsProcessed = copied,
                                                        currentFile = entry.name.substringAfterLast('/')
                                                    )
                                                )
                                            }
                                        }
                                    }
                                    copied++
                                    if (entryDigest != null && entryBytes <= 64L * 1024L * 1024L) {
                                        checksum = toHex(entryDigest.digest())
                                    }
                                }
                            }
                            zis.closeEntry()
                        }
                    }
                } else {
                    val target = File(destDir, StorageLayout.sanitizeSlug(fileName))
                    if (target.exists() && skipDuplicates) {
                        duplicates++
                        checksum = MachOParser.computeSha256(target)
                    } else {
                        onProgress(
                            TransferProgress(
                                stage = "Copying file to ${destination.folderName}/",
                                fraction = if (archiveSize > 0L) 0.02f else null,
                                totalBytes = archiveSize,
                                currentFile = fileName
                            )
                        )
                        val digest = MessageDigest.getInstance("SHA-256")
                        FileOutputStream(target).use { fos ->
                            val buf = ByteArray(1024 * 1024)
                            while (true) {
                                val len = bis.read(buf)
                                if (len <= 0) break
                                fos.write(buf, 0, len)
                                digest.update(buf, 0, len)
                                bytesCopied += len
                                val now = System.currentTimeMillis()
                                if (now - lastEmitMs >= 160L) {
                                    lastEmitMs = now
                                    val frac = if (archiveSize > 0L) {
                                        (bytesCopied.toFloat() / archiveSize.toFloat()).coerceIn(0f, 0.99f)
                                    } else null
                                    val speed = formatThroughput(bytesCopied, startMs, now)
                                    onProgress(
                                        TransferProgress(
                                            stage = "Copying to ${destination.folderName}/ · $speed",
                                            fraction = frac,
                                            bytesProcessed = bytesCopied,
                                            totalBytes = archiveSize,
                                            itemsProcessed = 1,
                                            currentFile = fileName
                                        )
                                    )
                                }
                            }
                        }
                        copied = 1
                        checksum = toHex(digest.digest())
                    }
                }
            }

            DataImportResult(
                success = true,
                sourceName = fileName,
                sourceType = sourceType,
                filesCopied = copied,
                duplicatesSkipped = duplicates,
                totalBytesCopied = bytesCopied,
                destinationPath = destDir.absolutePath,
                sha256Checksum = checksum,
                warnings = warnings
            )
        } catch (e: Exception) {
            DataImportResult(
                success = false,
                sourceName = fileName,
                sourceType = ext.ifBlank { "FILE" }.uppercase(),
                filesCopied = 0,
                duplicatesSkipped = 0,
                totalBytesCopied = 0L,
                destinationPath = destDir.absolutePath,
                sha256Checksum = "",
                warnings = warnings,
                errorMessage = e.message ?: e.javaClass.simpleName
            )
        }
    }

    suspend fun verifyDirectoryIntegrity(
        packageName: String,
        targetPath: String
    ): IntegrityCheckResult = withContext(Dispatchers.IO) {
        val target = File(targetPath)
        if (!target.exists()) {
            return@withContext IntegrityCheckResult(
                packageName = packageName,
                exists = false,
                fileCount = 0,
                totalBytes = 0L,
                verifiedOk = false,
                message = "Target directory missing on disk."
            )
        }
        val files = target.walkTopDown().filter { it.isFile }.toList()
        val totalBytes = files.sumOf { it.length() }
        val unreadable = files.count { !it.canRead() }
        IntegrityCheckResult(
            packageName = packageName,
            exists = true,
            fileCount = files.size,
            totalBytes = totalBytes,
            verifiedOk = files.isNotEmpty() && unreadable == 0,
            message = if (unreadable == 0) {
                "${files.size} readable files (${StorageLayout.formatBytes(totalBytes)})."
            } else {
                "$unreadable unreadable file(s) detected."
            }
        )
    }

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
                    if (cursor.moveToFirst()) cursor.getLong(0) else 0L
                } ?: 0L
        } catch (_: Exception) {
            0L
        }
    }
}
