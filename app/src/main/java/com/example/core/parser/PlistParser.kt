package com.example.core.parser

import com.example.core.model.PlistMetadata
import org.w3c.dom.Element
import org.w3c.dom.Node
import java.io.ByteArrayInputStream
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.nio.charset.StandardCharsets
import javax.xml.parsers.DocumentBuilderFactory

/**
 * Pure Kotlin Apple Info.plist parser supporting both XML property lists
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
            emptyError("Unknown", "Failed to parse Info.plist: ${e.message ?: e.javaClass.simpleName}")
        }
    }

    private fun parseXmlPlist(bytes: ByteArray): PlistMetadata {
        val factory = DocumentBuilderFactory.newInstance().apply {
            // Harden XML parser against XXE
            setFeature("http://apache.org/xml/features/disallow-doctype-decl", false)
            setFeature("http://xml.org/sax/features/external-general-entities", false)
            setFeature("http://xml.org/sax/features/external-parameter-entities", false)
            isExpandEntityReferences = false
        }
        val builder = factory.newDocumentBuilder()
        // Ignore DTD lookup to stay completely offline
        builder.setEntityResolver { _, _ ->
            org.xml.sax.InputSource(java.io.StringReader(""))
        }
        val doc = builder.parse(ByteArrayInputStream(bytes))
        val root = doc.documentElement
        var dictNode: Element? = null
        val children = root.childNodes
        for (i in 0 until children.length) {
            val n = children.item(i)
            if (n.nodeType == Node.ELEMENT_NODE && n.nodeName == "dict") {
                dictNode = n as Element
                break
            }
        }
        val map = if (dictNode != null) readXmlDict(dictNode) else emptyMap()
        return buildMetadata(map, "XML Property List")
    }

    private fun readXmlDict(dictElement: Element): Map<String, Any?> {
        val result = linkedMapOf<String, Any?>()
        val nodes = dictElement.childNodes
        var currentKey: String? = null
        for (i in 0 until nodes.length) {
            val n = nodes.item(i)
            if (n.nodeType != Node.ELEMENT_NODE) continue
            val el = n as Element
            if (el.tagName == "key") {
                currentKey = el.textContent.trim()
            } else if (currentKey != null) {
                result[currentKey] = readXmlValue(el)
                currentKey = null
            }
        }
        return result
    }

    private fun readXmlValue(el: Element): Any? {
        return when (el.tagName) {
            "string" -> el.textContent
            "integer" -> el.textContent.trim().toLongOrNull()
            "real" -> el.textContent.trim().toDoubleOrNull()
            "true" -> true
            "false" -> false
            "dict" -> readXmlDict(el)
            "array" -> {
                val list = mutableListOf<Any?>()
                val kids = el.childNodes
                for (i in 0 until kids.length) {
                    val c = kids.item(i)
                    if (c.nodeType == Node.ELEMENT_NODE) {
                        list.add(readXmlValue(c as Element))
                    }
                }
                list
            }
            "data" -> el.textContent.trim()
            else -> el.textContent
        }
    }

    private fun parseBinaryPlist(bytes: ByteArray): PlistMetadata {
        if (bytes.size < 40) {
            return emptyError("bplist00", "Binary plist truncated (${bytes.size} bytes)")
        }
        val version = String(bytes, 6, 2, StandardCharsets.US_ASCII)
        val trailerStart = bytes.size - 32
        val trailer = ByteBuffer.wrap(bytes, trailerStart, 32).order(ByteOrder.BIG_ENDIAN)
        // First 6 bytes unused (5 pad + sortVersion)
        trailer.position(6)
        val offsetIntSize = trailer.get().toInt() and 0xFF
        val objectRefSize = trailer.get().toInt() and 0xFF
        val numObjects = trailer.long
        val topObject = trailer.long
        val offsetTableOffset = trailer.long

        if (offsetIntSize !in 1..8 || objectRefSize !in 1..8 || numObjects <= 0 || numObjects > 200_000) {
            return emptyError("bplist$version", "Unsupported or corrupt bplist trailer")
        }
        val offsetTableEnd = offsetTableOffset + numObjects * offsetIntSize
        if (offsetTableOffset < 8 || offsetTableEnd > trailerStart) {
            return emptyError("bplist$version", "bplist offset table out of bounds")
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
        val dict = rootObj as? Map<String, Any?> ?: emptyMap()
        return buildMetadata(dict, "Binary Property List (bplist$version)")
    }

    private fun readBinaryObject(
        bytes: ByteArray,
        offsets: LongArray,
        index: Int,
        objectRefSize: Int,
        visited: MutableSet<Int>
    ): Any? {
        if (index < 0 || index >= offsets.size) return null
        if (!visited.add(index)) return null // Prevent cyclic graphs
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
                0x1 -> { // Integer
                    val byteCount = 1 shl infoNibble
                    if (byteCount > 8 || pos + 1 + byteCount > bytes.size) return null
                    readUnsignedInt(bytes, pos + 1, byteCount)
                }
                0x2 -> { // Real
                    val byteCount = 1 shl infoNibble
                    if (byteCount == 4 && pos + 5 <= bytes.size) {
                        ByteBuffer.wrap(bytes, pos + 1, 4).order(ByteOrder.BIG_ENDIAN).float.toDouble()
                    } else if (byteCount == 8 && pos + 9 <= bytes.size) {
                        ByteBuffer.wrap(bytes, pos + 1, 8).order(ByteOrder.BIG_ENDIAN).double
                    } else null
                }
                0x4 -> { // Data (keep lightweight marker)
                    val (len, start) = readSizeAndStart(bytes, pos, infoNibble)
                    "data[$len bytes]"
                }
                0x5 -> { // ASCII String
                    val (len, start) = readSizeAndStart(bytes, pos, infoNibble)
                    if (len < 0 || start + len > bytes.size) return null
                    String(bytes, start, len, StandardCharsets.US_ASCII)
                }
                0x6 -> { // UTF-16BE String
                    val (charCount, start) = readSizeAndStart(bytes, pos, infoNibble)
                    val byteLen = charCount * 2
                    if (byteLen < 0 || start + byteLen > bytes.size) return null
                    String(bytes, start, byteLen, StandardCharsets.UTF_16BE)
                }
                0xA -> { // Array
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
                0xD -> { // Dict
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
