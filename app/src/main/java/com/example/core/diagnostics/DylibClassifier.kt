package com.example.core.diagnostics

import com.example.core.model.CheckStatus
import com.example.core.storage.StorageLayout
import com.example.data.local.InstalledGameEntity

data class ClassifiedDylib(
    val fullPath: String,
    val shortName: String,
    val category: String,
    val status: CheckStatus,
    val note: String
)

object DylibClassifier {

    fun classifyAll(dylibs: List<String>): List<ClassifiedDylib> = dylibs.map { path ->
        val name = path.substringAfterLast('/')
        when {
            path.contains("Metal", ignoreCase = true) ||
                path.contains("QuartzCore", ignoreCase = true) ||
                path.contains("CoreGraphics", ignoreCase = true) ||
                path.contains("OpenGL", ignoreCase = true) -> ClassifiedDylib(
                path, name, "Graphics / Metal", CheckStatus.BLOCKED,
                "Requires Metal AIR → SPIR-V & Vulkan pipeline translation"
            )
            path.contains("UIKit", ignoreCase = true) ||
                path.contains("SwiftUI", ignoreCase = true) ||
                path.contains("WebKit", ignoreCase = true) ||
                path.contains("CoreText", ignoreCase = true) -> ClassifiedDylib(
                path, name, "UI / Windowing", CheckStatus.BLOCKED,
                "Apple UI framework shim unimplemented"
            )
            path.contains("GameKit", ignoreCase = true) ||
                path.contains("GameController", ignoreCase = true) ||
                path.contains("StoreKit", ignoreCase = true) ||
                path.contains("CloudKit", ignoreCase = true) -> ClassifiedDylib(
                path, name, "GameKit / Arcade", CheckStatus.BLOCKED,
                "Apple Arcade / GameKit entitlement & API missing"
            )
            path.contains("AVFoundation", ignoreCase = true) ||
                path.contains("AudioToolbox", ignoreCase = true) ||
                path.contains("CoreAudio", ignoreCase = true) ||
                path.contains("CoreMedia", ignoreCase = true) ||
                path.contains("OpenAL", ignoreCase = true) -> ClassifiedDylib(
                path, name, "Audio / Media", CheckStatus.WARN,
                "AAudio output backend ready; Apple audio graph shim missing"
            )
            path.contains("Foundation", ignoreCase = true) ||
                path.contains("CoreFoundation", ignoreCase = true) ||
                path.contains("libobjc", ignoreCase = true) ||
                path.contains("CoreMotion", ignoreCase = true) ||
                path.contains("Security", ignoreCase = true) -> ClassifiedDylib(
                path, name, "Core / ObjC Runtime", CheckStatus.BLOCKED,
                "Requires objc_msgSend & Foundation class shims"
            )
            path.startsWith("@rpath/") || path.startsWith("@executable_path/") -> ClassifiedDylib(
                path, name, "Embedded (@rpath)", CheckStatus.WARN,
                "Bundled inside .app/Frameworks — needs dyld @rpath loader"
            )
            path.contains("libSystem", ignoreCase = true) ||
                path.contains("libc++", ignoreCase = true) ||
                path.contains("libz", ignoreCase = true) ||
                path.contains("libiconv", ignoreCase = true) ||
                path.contains("libsqlite", ignoreCase = true) -> ClassifiedDylib(
                path, name, "System / C++", CheckStatus.WARN,
                "Partially mappable to Android Bionic/libc++"
            )
            else -> ClassifiedDylib(
                path, name, "Other iOS Library", CheckStatus.BLOCKED,
                "Unmapped dynamic dependency"
            )
        }
    }

    fun buildExportReport(
        game: InstalledGameEntity,
        classified: List<ClassifiedDylib>,
        traceOutput: String?
    ): String = buildString {
        appendLine("LOKO2K Technical Compatibility Report")
        appendLine("=====================================")
        appendLine("Title: ${game.title}")
        appendLine("Bundle ID: ${game.bundleId}")
        appendLine("Version: ${game.version}")
        appendLine("Executable: ${game.executableName}")
        appendLine("Format: ${game.machOFormat}")
        appendLine("Architectures: ${game.architectures}")
        appendLine("Min iOS: ${game.minOsVersion}")
        appendLine("FairPlay DRM: ${if (game.isFairPlayEncrypted) "ENCRYPTED (cryptid=${game.cryptId})" else "Decrypted (cryptid=0)"}")
        appendLine("Segments: ${game.segmentsJoined}")
        appendLine("SHA-256: ${game.executableSha256}")
        appendLine("Total Size: ${StorageLayout.formatBytes(game.totalSizeBytes)}")
        appendLine("Install Status: ${game.installStatus}")
        appendLine()
        appendLine("Linked Dynamic Libraries (${classified.size}):")
        classified.groupBy { it.category }.forEach { (cat, list) ->
            appendLine("[$cat] (${list.size})")
            list.forEach { lib ->
                appendLine("  - [${lib.status}] ${lib.fullPath} — ${lib.note}")
            }
        }
        if (!traceOutput.isNullOrBlank()) {
            appendLine()
            appendLine(traceOutput)
        }
    }
}
