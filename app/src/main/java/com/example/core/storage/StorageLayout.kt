package com.example.core.storage

import android.content.Context
import com.example.core.model.GameDataDestination
import com.example.core.model.StorageBreakdown
import java.io.File
import java.util.Locale

/**
 * Manages the scoped LOKO2K directory layout inside Android app-specific external storage.
 * Requires zero broad storage permissions while remaining inspectable under Android/data.
 *
 * Structure:
 * LOKO2K/games/<sanitized_id>/
 *   ├── app/
 *   ├── data/
 *   ├── documents/
 *   ├── library/
 *   ├── cache/
 *   ├── saves/
 *   ├── resources/
 *   ├── config/
 *   └── logs/
 */
class StorageLayout(private val context: Context) {

    val rootDir: File
        get() {
            val base = context.getExternalFilesDir(null) ?: context.filesDir
            return File(base, "LOKO2K").also { it.mkdirs() }
        }

    val gamesDir: File
        get() = File(rootDir, "games").also { it.mkdirs() }

    val shaderCacheDir: File
        get() = File(rootDir, "shader_cache").also { it.mkdirs() }

    val globalLogsDir: File
        get() = File(rootDir, "logs").also { it.mkdirs() }

    fun ensureGameDirectories(folderSlug: String): File {
        val gameDir = File(gamesDir, sanitizeSlug(folderSlug))
        val subDirs = listOf(
            "app",
            "data",
            "documents",
            "library",
            "cache",
            "saves",
            "resources",
            "config",
            "logs"
        )
        subDirs.forEach { sub -> File(gameDir, sub).mkdirs() }
        return gameDir
    }

    fun getSubDirectory(gameRootPath: String, destination: GameDataDestination): File {
        return File(gameRootPath, destination.folderName).also { it.mkdirs() }
    }

    fun computeStorageBreakdown(gameRootPath: String): StorageBreakdown {
        val root = File(gameRootPath)
        if (!root.exists()) return StorageBreakdown()
        return StorageBreakdown(
            appBytes = dirSize(File(root, "app")),
            dataBytes = dirSize(File(root, "data")),
            documentsBytes = dirSize(File(root, "documents")),
            libraryBytes = dirSize(File(root, "library")),
            cacheBytes = dirSize(File(root, "cache")),
            savesBytes = dirSize(File(root, "saves")),
            resourcesBytes = dirSize(File(root, "resources")),
            configBytes = dirSize(File(root, "config")),
            logsBytes = dirSize(File(root, "logs"))
        )
    }

    fun computeTotalCacheBytes(): Long {
        var total = dirSize(shaderCacheDir)
        gamesDir.listFiles()?.forEach { gameDir ->
            total += dirSize(File(gameDir, "cache"))
        }
        return total
    }

    fun clearAllCaches(): Long {
        val before = computeTotalCacheBytes()
        deleteChildren(shaderCacheDir)
        gamesDir.listFiles()?.forEach { gameDir ->
            deleteChildren(File(gameDir, "cache"))
        }
        return before
    }

    fun deleteGameDirectory(gameRootPath: String): Boolean {
        val dir = File(gameRootPath)
        if (!dir.exists()) return true
        // Safety guard: ensure target is inside gamesDir
        return if (dir.canonicalPath.startsWith(gamesDir.canonicalPath)) {
            dir.deleteRecursively()
        } else {
            false
        }
    }

    fun resolveSafeZipEntry(destDir: File, entryName: String): File {
        val cleaned = entryName.replace('\\', '/')
        val target = File(destDir, cleaned)
        val destCanonical = destDir.canonicalPath + File.separator
        val targetCanonical = target.canonicalPath
        if (!targetCanonical.startsWith(destCanonical) && targetCanonical != destDir.canonicalPath) {
            throw SecurityException("Blocked Zip Slip path traversal attempt: $entryName")
        }
        return target
    }

    fun dirSize(file: File): Long {
        if (!file.exists()) return 0L
        if (file.isFile) return file.length()
        var total = 0L
        file.listFiles()?.forEach { child ->
            total += dirSize(child)
        }
        return total
    }

    private fun deleteChildren(dir: File) {
        if (!dir.exists() || !dir.isDirectory) return
        dir.listFiles()?.forEach { it.deleteRecursively() }
    }

    companion object {
        fun sanitizeSlug(raw: String): String {
            val cleaned = raw.trim()
                .replace(Regex("[^a-zA-Z0-9._-]"), "_")
                .replace(Regex("_+"), "_")
                .trim('_')
            return cleaned.ifBlank { "ios_app_${System.currentTimeMillis()}" }.take(64)
        }

        fun formatBytes(bytes: Long): String {
            if (bytes < 1024L) return "$bytes B"
            val kb = bytes / 1024.0
            if (kb < 1024.0) return String.format(Locale.US, "%.1f KB", kb)
            val mb = kb / 1024.0
            if (mb < 1024.0) return String.format(Locale.US, "%.1f MB", mb)
            val gb = mb / 1024.0
            return String.format(Locale.US, "%.2f GB", gb)
        }
    }
}
