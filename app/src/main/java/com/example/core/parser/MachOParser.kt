package com.example.core.parser

import com.example.core.model.MachOLoadInfo
import java.io.File
import java.io.RandomAccessFile
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.security.MessageDigest

/**
 * Real Mach-O 64-bit and Universal Fat Binary parser.
 * Inspects architecture slices, load commands, segments, linked dylibs,
 * code signature presence, and FairPlay encryption status (LC_ENCRYPTION_INFO_64).
 */
object MachOParser {

    private const val MH_MAGIC_64: Int = 0xFEEDFACF.toInt()
    private const val MH_CIGAM_64: Int = 0xCFFAEDFE.toInt()
    private const val MH_MAGIC_32: Int = 0xFEEDFACE.toInt()
    private const val MH_CIGAM_32: Int = 0xCEFAEDFE.toInt()
    private const val FAT_MAGIC: Int = 0xCAFEBABE.toInt()
    private const val FAT_CIGAM: Int = 0xBEBAFECA.toInt()
    private const val FAT_MAGIC_64: Int = 0xCAFEBABF.toInt()

    private const val CPU_TYPE_ARM = 12
    private const val CPU_TYPE_ARM64 = 0x0100000C
    private const val CPU_TYPE_X86_64 = 0x01000007

    private const val LC_SEGMENT_64 = 0x19
    private const val LC_LOAD_DYLIB = 0x0C
    private const val LC_LOAD_WEAK_DYLIB = 0x80000018.toInt()
    private const val LC_REEXPORT_DYLIB = 0x8000001F.toInt()
    private const val LC_RPATH = 0x8000001C.toInt()
    private const val LC_UUID = 0x1B
    private const val LC_CODE_SIGNATURE = 0x1D
    private const val LC_ENCRYPTION_INFO_64 = 0x2C
    private const val LC_MAIN = 0x80000028.toInt()
    private const val LC_VERSION_MIN_IPHONEOS = 0x25
    private const val LC_BUILD_VERSION = 0x32

    fun inspectExecutable(file: File): MachOLoadInfo {
        if (!file.exists() || !file.isFile) {
            return invalid("Executable file not found at ${file.name}")
        }
        val fileSize = file.length()
        if (fileSize < 32L) {
            return invalid("File too small to be a Mach-O binary ($fileSize bytes)", fileSize)
        }

        val sha256 = computeSha256(file)

        return try {
            RandomAccessFile(file, "r").use { raf ->
                val magicBe = raf.readInt()
                when (magicBe) {
                    FAT_MAGIC, FAT_MAGIC_64 -> parseFatBinary(raf, fileSize, sha256, magicBe == FAT_MAGIC_64)
                    MH_MAGIC_64 -> parseSingleMachO64(raf, 0L, ByteOrder.BIG_ENDIAN, fileSize, sha256, false, listOf("ARM64"))
                    MH_CIGAM_64 -> parseSingleMachO64(raf, 0L, ByteOrder.LITTLE_ENDIAN, fileSize, sha256, false, emptyList())
                    MH_MAGIC_32, MH_CIGAM_32 -> MachOLoadInfo(
                        isValidMachO = true,
                        isFatBinary = false,
                        fileFormatLabel = "Mach-O 32-bit (Unsupported)",
                        architectures = listOf("32-bit"),
                        hasArm64 = false,
                        cpuSubtypeLabel = "32-bit slice",
                        isFairPlayEncrypted = false,
                        cryptId = 0,
                        entryPointOffset = null,
                        uuid = null,
                        minOsVersion = null,
                        linkedDylibs = emptyList(),
                        rpaths = emptyList(),
                        segmentNames = emptyList(),
                        hasCodeSignature = false,
                        sha256 = sha256,
                        fileSizeBytes = fileSize,
                        parseError = "32-bit Mach-O binaries are incompatible with ARM64 execution."
                    )
                    else -> {
                        val hexMagic = "%08X".format(magicBe)
                        MachOLoadInfo(
                            isValidMachO = false,
                            isFatBinary = false,
                            fileFormatLabel = "Non-Mach-O (0x$hexMagic)",
                            architectures = emptyList(),
                            hasArm64 = false,
                            cpuSubtypeLabel = "Unknown",
                            isFairPlayEncrypted = false,
                            cryptId = 0,
                            entryPointOffset = null,
                            uuid = null,
                            minOsVersion = null,
                            linkedDylibs = emptyList(),
                            rpaths = emptyList(),
                            segmentNames = emptyList(),
                            hasCodeSignature = false,
                            sha256 = sha256,
                            fileSizeBytes = fileSize,
                            parseError = "Invalid Mach-O magic 0x$hexMagic. Expected MH_MAGIC_64 (0xFEEDFACF) or FAT_MAGIC (0xCAFEBABE)."
                        )
                    }
                }
            }
        } catch (e: Exception) {
            invalid("Mach-O parse error: ${e.message ?: e.javaClass.simpleName}", fileSize, sha256)
        }
    }

    private fun parseFatBinary(
        raf: RandomAccessFile,
        fileSize: Long,
        sha256: String,
        isFat64: Boolean
    ): MachOLoadInfo {
        val nfatArch = raf.readInt().coerceIn(0, 16)
        val archNames = mutableListOf<String>()
        var arm64Offset: Long? = null

        for (i in 0 until nfatArch) {
            val cpuType = raf.readInt()
            raf.readInt() // cpuSubtype
            val sliceOffset = if (isFat64) raf.readLong() else (raf.readInt().toLong() and 0xFFFFFFFFL)
            if (isFat64) {
                raf.readLong() // size
                raf.readInt()  // align
                raf.readInt()  // reserved
            } else {
                raf.readInt()  // size
                raf.readInt()  // align
            }
            val name = cpuTypeName(cpuType)
            archNames.add(name)
            if (cpuType == CPU_TYPE_ARM64 && arm64Offset == null) {
                arm64Offset = sliceOffset
            }
        }

        if (arm64Offset == null || arm64Offset + 32L > fileSize) {
            return MachOLoadInfo(
                isValidMachO = true,
                isFatBinary = true,
                fileFormatLabel = "Universal Fat Binary",
                architectures = archNames,
                hasArm64 = false,
                cpuSubtypeLabel = "No ARM64 slice",
                isFairPlayEncrypted = false,
                cryptId = 0,
                entryPointOffset = null,
                uuid = null,
                minOsVersion = null,
                linkedDylibs = emptyList(),
                rpaths = emptyList(),
                segmentNames = emptyList(),
                hasCodeSignature = false,
                sha256 = sha256,
                fileSizeBytes = fileSize,
                parseError = "Universal binary does not contain an ARM64 slice (found: ${archNames.joinToString()})."
            )
        }

        raf.seek(arm64Offset)
        val sliceMagic = raf.readInt()
        val order = if (sliceMagic == MH_CIGAM_64) ByteOrder.LITTLE_ENDIAN else ByteOrder.BIG_ENDIAN
        return parseSingleMachO64(raf, arm64Offset, order, fileSize, sha256, true, archNames)
    }

    private fun parseSingleMachO64(
        raf: RandomAccessFile,
        sliceStart: Long,
        order: ByteOrder,
        fileSize: Long,
        sha256: String,
        isFat: Boolean,
        fatArchs: List<String>
    ): MachOLoadInfo {
        raf.seek(sliceStart)
        val headerBytes = ByteArray(32)
        raf.readFully(headerBytes)
        val hb = ByteBuffer.wrap(headerBytes).order(order)
        hb.int // magic
        val cpuType = hb.int
        val cpuSubtype = hb.int
        hb.int // fileType
        val ncmds = hb.int.coerceIn(0, 4096)
        val sizeOfCmds = hb.int.coerceIn(0, 16 * 1024 * 1024)
        hb.int // flags
        hb.int // reserved

        val archName = cpuTypeName(cpuType)
        val archList = if (fatArchs.isNotEmpty()) fatArchs else listOf(archName)
        val subtypeLabel = when (cpuSubtype and 0xFF) {
            0 -> "$archName (ALL)"
            1 -> "$archName (v8)"
            2 -> "ARM64e (PAC)"
            else -> "$archName (subtype 0x${cpuSubtype.toString(16)})"
        }

        val maxReadable = (fileSize - (sliceStart + 32L)).coerceAtLeast(0L)
        val cmdBytesLen = sizeOfCmds.toLong().coerceAtMost(maxReadable).toInt()
        val cmdBytes = ByteArray(cmdBytesLen)
        if (cmdBytesLen > 0) {
            raf.seek(sliceStart + 32L)
            raf.readFully(cmdBytes)
        }

        val segments = mutableListOf<String>()
        val dylibs = mutableListOf<String>()
        val rpaths = mutableListOf<String>()
        var entryOff: Long? = null
        var uuidStr: String? = null
        var minOs: String? = null
        var cryptId = 0
        var hasCodeSig = false

        var cursor = 0
        for (i in 0 until ncmds) {
            if (cursor + 8 > cmdBytes.size) break
            val cb = ByteBuffer.wrap(cmdBytes, cursor, cmdBytes.size - cursor).order(order)
            val cmd = cb.int
            val cmdSize = cb.int
            if (cmdSize < 8 || cursor + cmdSize > cmdBytes.size) break

            when (cmd) {
                LC_SEGMENT_64 -> {
                    if (cmdSize >= 24) {
                        val name = readCString(cmdBytes, cursor + 8, 16)
                        if (name.isNotBlank()) segments.add(name)
                    }
                }
                LC_LOAD_DYLIB, LC_LOAD_WEAK_DYLIB, LC_REEXPORT_DYLIB -> {
                    if (cmdSize >= 24) {
                        val strOffset = ByteBuffer.wrap(cmdBytes, cursor + 8, 4).order(order).int
                        if (strOffset in 24 until cmdSize) {
                            val dylibPath = readCString(cmdBytes, cursor + strOffset, cmdSize - strOffset)
                            if (dylibPath.isNotBlank()) dylibs.add(dylibPath)
                        }
                    }
                }
                LC_RPATH -> {
                    if (cmdSize >= 12) {
                        val strOffset = ByteBuffer.wrap(cmdBytes, cursor + 8, 4).order(order).int
                        if (strOffset in 12 until cmdSize) {
                            val rpath = readCString(cmdBytes, cursor + strOffset, cmdSize - strOffset)
                            if (rpath.isNotBlank()) rpaths.add(rpath)
                        }
                    }
                }
                LC_MAIN -> {
                    if (cmdSize >= 16) {
                        entryOff = ByteBuffer.wrap(cmdBytes, cursor + 8, 8).order(order).long
                    }
                }
                LC_UUID -> {
                    if (cmdSize >= 24) {
                        val u = cmdBytes.copyOfRange(cursor + 8, cursor + 24)
                        uuidStr = "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X".format(
                            u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7],
                            u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]
                        )
                    }
                }
                LC_CODE_SIGNATURE -> hasCodeSig = true
                LC_ENCRYPTION_INFO_64 -> {
                    if (cmdSize >= 20) {
                        cryptId = ByteBuffer.wrap(cmdBytes, cursor + 16, 4).order(order).int
                    }
                }
                LC_VERSION_MIN_IPHONEOS -> {
                    if (cmdSize >= 12) {
                        val v = ByteBuffer.wrap(cmdBytes, cursor + 8, 4).order(order).int
                        minOs = "${(v ushr 16) and 0xFFFF}.${(v ushr 8) and 0xFF}.${v and 0xFF}"
                    }
                }
                LC_BUILD_VERSION -> {
                    if (cmdSize >= 16) {
                        val v = ByteBuffer.wrap(cmdBytes, cursor + 12, 4).order(order).int
                        minOs = "${(v ushr 16) and 0xFFFF}.${(v ushr 8) and 0xFF}.${v and 0xFF}"
                    }
                }
            }
            cursor += cmdSize
        }

        val isArm64 = cpuType == CPU_TYPE_ARM64
        return MachOLoadInfo(
            isValidMachO = true,
            isFatBinary = isFat,
            fileFormatLabel = if (isFat) "Universal Mach-O (64-bit)" else "Mach-O 64-bit",
            architectures = archList,
            hasArm64 = isArm64,
            cpuSubtypeLabel = subtypeLabel,
            isFairPlayEncrypted = cryptId != 0,
            cryptId = cryptId,
            entryPointOffset = entryOff,
            uuid = uuidStr,
            minOsVersion = minOs,
            linkedDylibs = dylibs.distinct(),
            rpaths = rpaths.distinct(),
            segmentNames = segments.distinct(),
            hasCodeSignature = hasCodeSig,
            sha256 = sha256,
            fileSizeBytes = fileSize,
            parseError = if (!isArm64) "Executable architecture is $archName; ARM64 is required." else null
        )
    }

    private fun cpuTypeName(cpuType: Int): String = when (cpuType) {
        CPU_TYPE_ARM64 -> "ARM64"
        CPU_TYPE_ARM -> "ARMv7"
        CPU_TYPE_X86_64 -> "x86_64"
        else -> "CPU(0x${cpuType.toString(16)})"
    }

    private fun readCString(bytes: ByteArray, offset: Int, maxLen: Int): String {
        val end = (offset + maxLen).coerceAtMost(bytes.size)
        var i = offset
        while (i < end && bytes[i] != 0.toByte()) i++
        return String(bytes, offset, (i - offset).coerceAtLeast(0), Charsets.UTF_8)
    }

    fun computeSha256(file: File): String {
        val md = MessageDigest.getInstance("SHA-256")
        file.inputStream().use { input ->
            val buf = ByteArray(16 * 1024)
            while (true) {
                val read = input.read(buf)
                if (read <= 0) break
                md.update(buf, 0, read)
            }
        }
        return md.digest().joinToString("") { "%02x".format(it) }
    }

    private fun invalid(error: String, fileSize: Long = 0L, sha256: String = "") = MachOLoadInfo(
        isValidMachO = false,
        isFatBinary = false,
        fileFormatLabel = "Invalid Binary",
        architectures = emptyList(),
        hasArm64 = false,
        cpuSubtypeLabel = "Unknown",
        isFairPlayEncrypted = false,
        cryptId = 0,
        entryPointOffset = null,
        uuid = null,
        minOsVersion = null,
        linkedDylibs = emptyList(),
        rpaths = emptyList(),
        segmentNames = emptyList(),
        hasCodeSignature = false,
        sha256 = sha256,
        fileSizeBytes = fileSize,
        parseError = error
    )
}
