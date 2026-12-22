package com.example.core.parser

import android.graphics.BitmapFactory
import java.io.ByteArrayOutputStream
import java.io.File
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.zip.CRC32
import java.util.zip.Deflater
import java.util.zip.Inflater

/**
 * Extracts a crisp, Android-readable app icon from an installed iOS .app bundle.
 * Reads Info.plist CFBundleIcons entries, picks the highest-resolution PNG,
 * and decodes Apple CgBI-crushed PNGs (BGRA, premultiplied alpha, raw deflate)
 * into standard RGBA PNG so BitmapFactory can render them cleanly.
 */
object IosIconExtractor {

    private val PNG_SIGNATURE = byteArrayOf(
        0x89.toByte(), 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A
    )

    fun extractBestIcon(appBundleDir: File, gameRootDir: File): String? {
        if (!appBundleDir.exists() || !appBundleDir.isDirectory) return null

        val outFile = File(gameRootDir, "config/app_icon.png")
        val candidates = findCandidateIconFiles(appBundleDir)
        for (candidate in candidates) {
            val raw = try {
                candidate.readBytes()
            } catch (_: Exception) {
                continue
            }
            if (!isPng(raw)) continue

            val standardPng = if (isCgbiPng(raw)) {
                uncrushCgbiPng(raw) ?: continue
            } else {
                raw
            }

            // Verify Android can genuinely decode this image before persisting
            val bounds = BitmapFactory.Options().apply { inJustDecodeBounds = true }
            BitmapFactory.decodeByteArray(standardPng, 0, standardPng.size, bounds)
            if (bounds.outWidth > 0 && bounds.outHeight > 0) {
                outFile.parentFile?.mkdirs()
                outFile.writeBytes(standardPng)
                return outFile.absolutePath
            }
        }
        return null
    }

    fun isReadableImage(path: String?): Boolean {
        if (path.isNullOrBlank()) return false
        val f = File(path)
        if (!f.exists() || f.length() == 0L) return false
        val opts = BitmapFactory.Options().apply { inJustDecodeBounds = true }
        BitmapFactory.decodeFile(path, opts)
        return opts.outWidth > 0 && opts.outHeight > 0
    }

    private fun findCandidateIconFiles(appDir: File): List<File> {
        val prefixes = LinkedHashSet<String>()
        val plistFile = File(appDir, "Info.plist")
        if (plistFile.exists()) {
            try {
                val (_, dict) = PlistParser.parseRawDict(plistFile.readBytes())
                collectIconNames(dict["CFBundleIcons"], prefixes)
                collectIconNames(dict["CFBundleIcons~ipad"], prefixes)
                collectIconNames(dict["CFBundleIconFiles"], prefixes)
                (dict["CFBundleIconFile"] as? String)?.takeIf { it.isNotBlank() }?.let {
                    prefixes.add(it.removeSuffix(".png"))
                }
            } catch (_: Exception) {
            }
        }

        val allPngs = mutableListOf<File>()
        appDir.listFiles()?.forEach { f ->
            if (f.isFile && f.extension.equals("png", ignoreCase = true)) {
                allPngs.add(f)
            } else if (f.isDirectory && !f.name.endsWith(".framework", ignoreCase = true) &&
                !f.name.endsWith(".bundle", ignoreCase = true)
            ) {
                f.listFiles()?.forEach { child ->
                    if (child.isFile && child.extension.equals("png", ignoreCase = true)) {
                        allPngs.add(child)
                    }
                }
            }
        }

        val matchedFromPlist = if (prefixes.isNotEmpty()) {
            allPngs.filter { file ->
                val base = file.nameWithoutExtension
                prefixes.any { p -> base.startsWith(p, ignoreCase = true) }
            }
        } else {
            emptyList()
        }

        val matchedByName = allPngs.filter { file ->
            val n = file.name.lowercase()
            n.contains("appicon") || n.startsWith("icon") || n.contains("icon-") || n.contains("icon@")
        }

        // Prefer plist matches first, then icon-named PNGs; rank larger resolution/size first
        val ranked = LinkedHashSet<File>()
        ranked.addAll(matchedFromPlist.sortedByDescending { scoreIconFile(it) })
        ranked.addAll(matchedByName.sortedByDescending { scoreIconFile(it) })
        return ranked.toList()
    }

    private fun scoreIconFile(file: File): Long {
        val name = file.name.lowercase()
        var score = file.length()
        if (name.contains("1024")) score += 500_000L
        if (name.contains("76x76") || name.contains("83.5x83.5")) score += 200_000L
        if (name.contains("60x60")) score += 250_000L
        if (name.contains("@3x")) score += 180_000L
        else if (name.contains("@2x")) score += 120_000L
        if (name.contains("20x20") || name.contains("29x29")) score -= 100_000L
        return score
    }

    private fun collectIconNames(node: Any?, out: MutableSet<String>) {
        when (node) {
            is String -> if (node.isNotBlank()) out.add(node.removeSuffix(".png"))
            is List<*> -> node.forEach { collectIconNames(it, out) }
            is Map<*, *> -> {
                collectIconNames(node["CFBundlePrimaryIcon"], out)
                collectIconNames(node["CFBundleIconFiles"], out)
                collectIconNames(node["CFBundleIconName"], out)
            }
        }
    }

    private fun isPng(bytes: ByteArray): Boolean {
        if (bytes.size < 8) return false
        for (i in 0 until 8) {
            if (bytes[i] != PNG_SIGNATURE[i]) return false
        }
        return true
    }

    private fun isCgbiPng(bytes: ByteArray): Boolean {
        if (bytes.size < 20) return false
        val firstType = String(bytes, 12, 4, Charsets.US_ASCII)
        return firstType == "CgBI"
    }

    /**
     * Converts an Apple CgBI-crushed PNG (raw deflate, BGRA, premultiplied alpha)
     * into a standard RGBA PNG readable by Android BitmapFactory.
     */
    private fun uncrushCgbiPng(bytes: ByteArray): ByteArray? {
        return try {
            var pos = 8
            var ihdrData: ByteArray? = null
            val idatStream = ByteArrayOutputStream()
            val otherChunks = mutableListOf<Pair<String, ByteArray>>()

            while (pos + 8 <= bytes.size) {
                val len = ByteBuffer.wrap(bytes, pos, 4).order(ByteOrder.BIG_ENDIAN).int
                if (len < 0 || pos + 12 + len > bytes.size) break
                val type = String(bytes, pos + 4, 4, Charsets.US_ASCII)
                val data = bytes.copyOfRange(pos + 8, pos + 8 + len)
                pos += 12 + len

                when (type) {
                    "CgBI" -> Unit // Strip Apple proprietary header chunk
                    "IHDR" -> ihdrData = data
                    "IDAT" -> idatStream.write(data)
                    "IEND" -> break
                    else -> otherChunks.add(type to data)
                }
            }

            val ihdr = ihdrData ?: return null
            if (ihdr.size < 13) return null
            val bb = ByteBuffer.wrap(ihdr).order(ByteOrder.BIG_ENDIAN)
            val width = bb.int
            val height = bb.int
            val bitDepth = bb.get().toInt() and 0xFF
            val colorType = bb.get().toInt() and 0xFF
            if (width <= 0 || height <= 0 || width > 4096 || height > 4096) return null
            if (bitDepth != 8 || (colorType != 2 && colorType != 6)) return null

            val bpp = if (colorType == 6) 4 else 3
            val rowBytes = width * bpp
            val stride = rowBytes + 1

            // Inflate raw DEFLATE stream (nowrap = true)
            val compressed = idatStream.toByteArray()
            val inflater = Inflater(true)
            inflater.setInput(compressed)
            val inflatedOut = ByteArrayOutputStream(stride * height)
            val tmp = ByteArray(16 * 1024)
            while (!inflater.finished()) {
                val count = inflater.inflate(tmp)
                if (count > 0) {
                    inflatedOut.write(tmp, 0, count)
                } else if (inflater.needsInput() || inflater.needsDictionary()) {
                    break
                }
            }
            inflater.end()

            val rawPixels = inflatedOut.toByteArray()
            if (rawPixels.size < stride * height) return null

            // Reverse PNG scanline filters into clean unfiltered RGBA/RGB rows
            val unfiltered = ByteArray(rowBytes * height)
            for (y in 0 until height) {
                val filterType = rawPixels[y * stride].toInt() and 0xFF
                val srcOff = y * stride + 1
                val dstOff = y * rowBytes
                val prevOff = (y - 1) * rowBytes

                for (x in 0 until rowBytes) {
                    val raw = rawPixels[srcOff + x].toInt() and 0xFF
                    val a = if (x >= bpp) unfiltered[dstOff + x - bpp].toInt() and 0xFF else 0
                    val b = if (y > 0) unfiltered[prevOff + x].toInt() and 0xFF else 0
                    val c = if (y > 0 && x >= bpp) unfiltered[prevOff + x - bpp].toInt() and 0xFF else 0

                    val value = when (filterType) {
                        0 -> raw
                        1 -> (raw + a) and 0xFF
                        2 -> (raw + b) and 0xFF
                        3 -> (raw + ((a + b) ushr 1)) and 0xFF
                        4 -> (raw + paeth(a, b, c)) and 0xFF
                        else -> raw
                    }
                    unfiltered[dstOff + x] = value.toByte()
                }

                // Swap B <-> R and un-premultiply alpha (for RGBA colorType == 6)
                for (px in 0 until width) {
                    val i = dstOff + px * bpp
                    val bVal = unfiltered[i].toInt() and 0xFF
                    val gVal = unfiltered[i + 1].toInt() and 0xFF
                    val rVal = unfiltered[i + 2].toInt() and 0xFF
                    if (bpp == 4) {
                        val aVal = unfiltered[i + 3].toInt() and 0xFF
                        if (aVal in 1..254) {
                            unfiltered[i] = ((rVal * 255) / aVal).coerceIn(0, 255).toByte()
                            unfiltered[i + 1] = ((gVal * 255) / aVal).coerceIn(0, 255).toByte()
                            unfiltered[i + 2] = ((bVal * 255) / aVal).coerceIn(0, 255).toByte()
                        } else {
                            unfiltered[i] = rVal.toByte()
                            unfiltered[i + 2] = bVal.toByte()
                        }
                    } else {
                        unfiltered[i] = rVal.toByte()
                        unfiltered[i + 2] = bVal.toByte()
                    }
                }
            }

            // Re-pack scanlines with filter byte 0 (None)
            val scanlines = ByteArray(stride * height)
            for (y in 0 until height) {
                scanlines[y * stride] = 0
                System.arraycopy(unfiltered, y * rowBytes, scanlines, y * stride + 1, rowBytes)
            }

            // Re-compress using standard zlib Deflater
            val deflater = Deflater(Deflater.DEFAULT_COMPRESSION, false)
            deflater.setInput(scanlines)
            deflater.finish()
            val newIdat = ByteArrayOutputStream()
            while (!deflater.finished()) {
                val n = deflater.deflate(tmp)
                if (n > 0) newIdat.write(tmp, 0, n)
            }
            deflater.end()

            // Rebuild standard PNG file
            val out = ByteArrayOutputStream()
            out.write(PNG_SIGNATURE)
            writeChunk(out, "IHDR", ihdr)
            writeChunk(out, "IDAT", newIdat.toByteArray())
            writeChunk(out, "IEND", ByteArray(0))
            out.toByteArray()
        } catch (_: Exception) {
            null
        }
    }

    private fun paeth(a: Int, b: Int, c: Int): Int {
        val p = a + b - c
        val pa = kotlin.math.abs(p - a)
        val pb = kotlin.math.abs(p - b)
        val pc = kotlin.math.abs(p - c)
        return when {
            pa <= pb && pa <= pc -> a
            pb <= pc -> b
            else -> c
        }
    }

    private fun writeChunk(out: ByteArrayOutputStream, type: String, data: ByteArray) {
        val typeBytes = type.toByteArray(Charsets.US_ASCII)
        val lenBytes = ByteBuffer.allocate(4).order(ByteOrder.BIG_ENDIAN).putInt(data.size).array()
        out.write(lenBytes)
        out.write(typeBytes)
        out.write(data)
        val crc = CRC32()
        crc.update(typeBytes)
        crc.update(data)
        val crcBytes = ByteBuffer.allocate(4).order(ByteOrder.BIG_ENDIAN).putInt(crc.value.toInt()).array()
        out.write(crcBytes)
    }
}
