package com.example.core.parser

import com.example.core.model.PlistMetadata
import org.xmlpull.v1.XmlPullParser
import org.xmlpull.v1.XmlPullParserFactory
import java.io.ByteArrayInputStream
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.nio.charset.StandardCharsets

/**
 * Pure Kotlin Apple Info.plist parser supporting both XML property lists
 * (via Android-safe XmlPullParser — no DocumentBuilderFactory setFeature crashes)
 * and compiled binary property lists (bplist00).
 */
object PlistParser {

    fun parse(bytes: ByteArray): PlistMetadata {
        if (bytes.isEmpty()) {
            return emptyError("Empty", "Info.plist is empty (0 bytes)")
        }

        return try {
            val isBinary = bytes.size >= 8 &&
                String(bytes, 0, 6, StandardCharsets.US_ASCII) == "bplist"
            if (isBinary) {
                parseBinaryPlist(bytes)
            } else {
                parseXmlPlist(bytes)
            }
        } catch (e: Exception) {
            emptyError("Parse Error", "Failed to parse Info.plist: ${e.message ?: e.javaClass.simpleName}")
        }
    }

    fun parseRawDict(bytes: ByteArray): Pair<String, Map<String, Any?>> {
        if (bytes.isEmpty()) return "Empty" to emptyMap()
        val isBinary = bytes.size >= 8 &&
            String(bytes, 0, 6, StandardCharsets.US_ASCII) == "bplist"
        return if (isBinary) {
            val version = String(bytes, 6, 2, StandardCharsets.US_ASCII)
            "Binary Property List (bplist$version)" to parseBinaryDictOnly(bytes)
        } else {
            "XML Property List" to parseXmlDictOnly(bytes)
        }
    }

    private fun parseXmlPlist(bytes: ByteArray): PlistMetadata {
        return buildMetadata(parseXmlDictOnly(bytes), "XML Property List")
    }

    private fun parseXmlDictOnly(bytes: ByteArray): Map<String, Any?> {
        // Strip UTF-8 BOM if present and neutralize external DTD lines for offline safety
        val startOffset = if (
            bytes.size >= 3 &&
            bytes[0] == 0xEF.toByte() &&
            bytes[1] == 0xBB.toByte() &&
            bytes[2] == 0xBF.toByte()
        ) 3 else 0

        val rawXml = String(bytes, startOffset, bytes.size - startOffset, StandardCharsets.UTF_8)
        val sanitizedXml = rawXml
            .replace(Regex("<!DOCTYPE[^>]*>", setOf(RegexOption.IGNORE_CASE, RegexOption.DOT_MATCHES_ALL)), "")

        val factory = XmlPullParserFactory.newInstance().apply {
            isNamespaceAware = false
            isValidating = false
        }
        val parser = factory.newPullParser()
        parser.setInput(ByteArrayInputStream(sanitizedXml.toByteArray(StandardCharsets.UTF_8)), "UTF-8")

        var rootDict: Map<String, Any?> = emptyMap()
        var event = parser.eventType
        while (event != XmlPullParser.END_DOCUMENT) {
            if (event == XmlPullParser.START_TAG && parser.name == "dict") {
                rootDict = readXmlDict(parser)
                break
            }
            event = parser.next()
        }
        return rootDict
    }

    private fun readXmlDict(parser: XmlPullParser): Map<String, Any?> {
        val result = linkedMapOf<String, Any?>()
        var currentKey: String? = null
        var event = parser.next()
        while (event != XmlPullParser.END_DOCUMENT) {
            when (event) {
                XmlPullParser.START_TAG -> {
                    val tag = parser.name
                    if (tag == "key") {
                        currentKey = readTextContent(parser).trim()
                    } else {
                        val value = readXmlValue(parser, tag)
                        if (currentKey != null) {
                            result[currentKey] = value
                            currentKey = null
                        }
                    }
                }
                XmlPullParser.END_TAG -> {
                    if (parser.name == "dict") {
                        return result
                    }
                }
            }
            event = parser.next()
        }
        return result
    }

    private fun readXmlArray(parser: XmlPullParser): List<Any?> {
        val list = mutableListOf<Any?>()
        var event = parser.next()
        while (event != XmlPullParser.END_DOCUMENT) {
            when (event) {
                XmlPullParser.START_TAG -> {
                    list.add(readXmlValue(parser, parser.name))
                }
                XmlPullParser.END_TAG -> {
                    if (parser.name == "array") {
                        return list
                    }
                }
            }
            event = parser.next()
        }
        return list
    }

    private fun readXmlValue(parser: XmlPullParser, tag: String): Any? {
        return when (tag) {
            "string" -> readTextContent(parser)
            "integer" -> readTextContent(parser).trim().toLongOrNull()
            "real" -> readTextContent(parser).trim().toDoubleOrNull()
            "true" -> {
                skipToEndTag(parser, "true")
                true
            }
            "false" -> {
                skipToEndTag(parser, "false")
                false
            }
            "dict" -> readXmlDict(parser)
            "array" -> readXmlArray(parser)
            "data" -> readTextContent(parser).trim()
            "date" -> readTextContent(parser).trim()
            else -> readTextContent(parser)
        }
    }

    private fun readTextContent(parser: XmlPullParser): String {
        val sb = StringBuilder()
        var event = parser.next()
        while (event != XmlPullParser.END_DOCUMENT && event != XmlPullParser.END_TAG) {
            if (event == XmlPullParser.TEXT || event == XmlPullParser.CDSECT) {
                sb.append(parser.text.orEmpty())
            } else if (event == XmlPullParser.START_TAG) {
                // Skip unexpected nested elements cleanly
                skipSubtree(parser)
            }
            event = parser.next()
        }
        return sb.toString()
    }

    private fun skipToEndTag(parser: XmlPullParser, tagName: String) {
        var event = parser.next()
        while (event != XmlPullParser.END_DOCUMENT) {
            if (event == XmlPullParser.END_TAG && parser.name == tagName) return
            if (event == XmlPullParser.START_TAG) skipSubtree(parser)
            event = parser.next()
        }
    }

    private fun skipSubtree(parser: XmlPullParser) {
        var depth = 1
        while (depth > 0) {
            when (parser.next()) {
                XmlPullParser.START_TAG -> depth++
                XmlPullParser.END_TAG -> depth--
                XmlPullParser.END_DOCUMENT -> return
            }
        }
    }

    private fun parseBinaryPlist(bytes: ByteArray): PlistMetadata {
        if (bytes.size < 40) {
            return emptyError("bplist00", "Binary plist truncated (${bytes.size} bytes)")
        }
        val version = String(bytes, 6, 2, StandardCharsets.US_ASCII)
        val dict = parseBinaryDictOnly(bytes)
        return buildMetadata(dict, "Binary Property List (bplist$version)")
    }

    private fun parseBinaryDictOnly(bytes: ByteArray): Map<String, Any?> {
        if (bytes.size < 40) return emptyMap()
        val trailerStart = bytes.size - 32
        val trailer = ByteBuffer.wrap(bytes, trailerStart, 32).order(ByteOrder.BIG_ENDIAN)
        trailer.position(6)
        val offsetIntSize = trailer.get().toInt() and 0xFF
        val objectRefSize = trailer.get().toInt() and 0xFF
        val numObjects = trailer.long
        val topObject = trailer.long
        val offsetTableOffset = trailer.long

        if (offsetIntSize !in 1..8 || objectRefSize !in 1..8 || numObjects <= 0 || numObjects > 200_000) {
            return emptyMap()
        }
        val offsetTableEnd = offsetTableOffset + numObjects * offsetIntSize
        if (offsetTableOffset < 8 || offsetTableEnd > trailerStart) {
            return emptyMap()
        }

        val offsets = LongArray(numObjects.toInt()) { idx ->
            readUnsignedInt(bytes, (offsetTableOffset + idx * offsetIntSize).toInt(), offsetIntSize)
        }

        val visited = HashSet<Int>()
        val rootObj = readBinaryObject(
            bytes = bytes,
            offsets = offsets,
            index = topObject.toInt(),
            objectRefSize = objectRefSize,
            visited = visited
        )

        @Suppress("UNCHECKED_CAST")
        return rootObj as? Map<String, Any?> ?: emptyMap()
    }

    private fun readBinaryObject(
        bytes: ByteArray,
        offsets: LongArray,
        index: Int,
        objectRefSize: Int,
        visited: MutableSet<Int>
    ): Any? {
        if (index < 0 || index >= offsets.size) return null
        if (!visited.add(index)) return null
        try {
            val pos = offsets[index].toInt()
            if (pos < 8 || pos >= bytes.size - 32) return null
            val marker = bytes[pos].toInt() and 0xFF
            val typeNibble = (marker ushr 4) and 0x0F
            val infoNibble = marker and 0x0F

            return when (typeNibble) {
                0x0 -> when (infoNibble) {
                    0x0 -> null
                    0x8 -> false
                    0x9 -> true
                    else -> null
                }
                0x1 -> {
                    val byteCount = 1 shl infoNibble
                    if (byteCount > 8 || pos + 1 + byteCount > bytes.size) return null
                    readUnsignedInt(bytes, pos + 1, byteCount)
                }
                0x2 -> {
                    val byteCount = 1 shl infoNibble
                    if (byteCount == 4 && pos + 5 <= bytes.size) {
                        ByteBuffer.wrap(bytes, pos + 1, 4).order(ByteOrder.BIG_ENDIAN).float.toDouble()
                    } else if (byteCount == 8 && pos + 9 <= bytes.size) {
                        ByteBuffer.wrap(bytes, pos + 1, 8).order(ByteOrder.BIG_ENDIAN).double
                    } else null
                }
                0x4 -> {
                    val (len, _) = readSizeAndStart(bytes, pos, infoNibble)
                    "data[$len bytes]"
                }
                0x5 -> {
                    val (len, start) = readSizeAndStart(bytes, pos, infoNibble)
                    if (len < 0 || start + len > bytes.size) return null
                    String(bytes, start, len, StandardCharsets.US_ASCII)
                }
                0x6 -> {
                    val (charCount, start) = readSizeAndStart(bytes, pos, infoNibble)
                    val byteLen = charCount * 2
                    if (byteLen < 0 || start + byteLen > bytes.size) return null
                    String(bytes, start, byteLen, StandardCharsets.UTF_16BE)
                }
                0x7 -> { // UTF-8 string (bplist extended)
                    val (len, start) = readSizeAndStart(bytes, pos, infoNibble)
                    if (len < 0 || start + len > bytes.size) return null
                    String(bytes, start, len, StandardCharsets.UTF_8)
                }
                0xA -> {
                    val (count, start) = readSizeAndStart(bytes, pos, infoNibble)
                    val list = mutableListOf<Any?>()
                    for (i in 0 until count) {
                        val refPos = start + i * objectRefSize
                        if (refPos + objectRefSize > bytes.size) break
                        val refIdx = readUnsignedInt(bytes, refPos, objectRefSize).toInt()
                        list.add(readBinaryObject(bytes, offsets, refIdx, objectRefSize, visited))
                    }
                    list
                }
                0xD -> {
                    val (count, start) = readSizeAndStart(bytes, pos, infoNibble)
                    val map = linkedMapOf<String, Any?>()
                    val valStart = start + count * objectRefSize
                    for (i in 0 until count) {
                        val kPos = start + i * objectRefSize
                        val vPos = valStart + i * objectRefSize
                        if (vPos + objectRefSize > bytes.size) break
                        val keyRef = readUnsignedInt(bytes, kPos, objectRefSize).toInt()
                        val valRef = readUnsignedInt(bytes, vPos, objectRefSize).toInt()
                        val key = readBinaryObject(bytes, offsets, keyRef, objectRefSize, visited)?.toString()
                            ?: continue
                        map[key] = readBinaryObject(bytes, offsets, valRef, objectRefSize, visited)
                    }
                    map
                }
                else -> null
            }
        } finally {
            visited.remove(index)
        }
    }

    private fun readSizeAndStart(bytes: ByteArray, markerPos: Int, infoNibble: Int): Pair<Int, Int> {
        if (infoNibble != 0x0F) {
            return infoNibble to (markerPos + 1)
        }
        val intMarker = bytes[markerPos + 1].toInt() and 0xFF
        val intByteCount = 1 shl (intMarker and 0x0F)
        val size = readUnsignedInt(bytes, markerPos + 2, intByteCount).toInt()
        return size to (markerPos + 2 + intByteCount)
    }

    private fun readUnsignedInt(bytes: ByteArray, offset: Int, count: Int): Long {
        var value = 0L
        for (i in 0 until count) {
            value = (value shl 8) or (bytes[offset + i].toLong() and 0xFFL)
        }
        return value
    }

    private fun buildMetadata(map: Map<String, Any?>, format: String): PlistMetadata {
        val deviceFamilies = (map["UIDeviceFamily"] as? List<*>)
            ?.mapNotNull { (it as? Number)?.toInt() ?: it?.toString()?.toIntOrNull() }
            ?: emptyList()
        val requiredCaps = (map["UIRequiredDeviceCapabilities"] as? List<*>)
            ?.mapNotNull { it?.toString() }
            ?: emptyList()

        return PlistMetadata(
            bundleId = map["CFBundleIdentifier"]?.toString(),
            displayName = map["CFBundleDisplayName"]?.toString(),
            bundleName = map["CFBundleName"]?.toString(),
            executableName = map["CFBundleExecutable"]?.toString(),
            shortVersion = map["CFBundleShortVersionString"]?.toString(),
            buildVersion = map["CFBundleVersion"]?.toString(),
            minimumOsVersion = map["MinimumOSVersion"]?.toString(),
            deviceFamilies = deviceFamilies,
            requiredCapabilities = requiredCaps,
            formatDetected = format,
            rawKeyCount = map.size,
            parseError = if (map.isEmpty()) "No dictionary keys found in Info.plist" else null
        )
    }

    private fun emptyError(format: String, error: String) = PlistMetadata(
        bundleId = null,
        displayName = null,
        bundleName = null,
        executableName = null,
        shortVersion = null,
        buildVersion = null,
        minimumOsVersion = null,
        deviceFamilies = emptyList(),
        requiredCapabilities = emptyList(),
        formatDetected = format,
        rawKeyCount = 0,
        parseError = error
    )
}
