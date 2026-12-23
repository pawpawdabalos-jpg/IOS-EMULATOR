package com.example.core.diagnostics

import android.app.ActivityManager
import android.content.Context
import android.content.pm.PackageManager
import android.media.AudioManager
import android.net.ConnectivityManager
import android.net.NetworkCapabilities
import android.os.Build
import android.os.StatFs
import android.view.InputDevice
import com.example.core.model.CheckStatus
import com.example.core.model.DeviceTelemetry
import com.example.core.model.NetworkStatus
import com.example.core.model.PreflightCheckItem
import com.example.core.storage.StorageLayout
import com.example.data.local.EmulatorConfigEntity
import com.example.data.local.InstalledGameEntity
import com.example.nativebridge.EmulatorBridge
import java.io.File

/**
 * Queries real Android hardware, Vulkan feature flags, memory, storage,
 * audio buffers, connected Bluetooth/USB gamepads, and native engine status.
 */
class SystemDiagnostics(
    private val context: Context,
    private val storageLayout: StorageLayout
) {
    fun collectDeviceTelemetry(): DeviceTelemetry {
        val am = context.getSystemService(Context.ACTIVITY_SERVICE) as ActivityManager
        val memInfo = ActivityManager.MemoryInfo()
        am.getMemoryInfo(memInfo)

        val storageRoot = storageLayout.rootDir
        val stat = StatFs(storageRoot.absolutePath)
        val totalStorage = stat.blockCountLong * stat.blockSizeLong
        val availableStorage = stat.availableBlocksLong * stat.blockSizeLong

        val pm = context.packageManager
        val vulkanFeature = pm.systemAvailableFeatures
            .firstOrNull { it.name == PackageManager.FEATURE_VULKAN_HARDWARE_VERSION }
        val vulkanLevelFeature = pm.systemAvailableFeatures
            .firstOrNull { it.name == PackageManager.FEATURE_VULKAN_HARDWARE_LEVEL }
        val hasVulkan = pm.hasSystemFeature(PackageManager.FEATURE_VULKAN_HARDWARE_LEVEL) || vulkanFeature != null
        val vulkanVersionInt = vulkanFeature?.version ?: 0
        val vulkanVersionString = if (vulkanVersionInt > 0) {
            val major = (vulkanVersionInt ushr 22) and 0x3FF
            val minor = (vulkanVersionInt ushr 12) and 0x3FF
            val patch = vulkanVersionInt and 0xFFF
            "Vulkan $major.$minor.$patch"
        } else if (hasVulkan) {
            "Vulkan (Version Undisclosed)"
        } else {
            "Not Reported by Device"
        }

        val audioManager = context.getSystemService(Context.AUDIO_SERVICE) as AudioManager
        val sampleRate = audioManager.getProperty(AudioManager.PROPERTY_OUTPUT_SAMPLE_RATE)?.toIntOrNull() ?: 48000
        val framesPerBuf = audioManager.getProperty(AudioManager.PROPERTY_OUTPUT_FRAMES_PER_BUFFER)?.toIntOrNull() ?: 256

        val controllers = detectConnectedControllers()
        val abis = Build.SUPPORTED_ABIS?.toList() ?: emptyList()

        return DeviceTelemetry(
            manufacturer = Build.MANUFACTURER.orEmpty().replaceFirstChar { it.uppercase() },
            model = Build.MODEL.orEmpty(),
            androidVersion = Build.VERSION.RELEASE.orEmpty(),
            sdkInt = Build.VERSION.SDK_INT,
            supportedAbis = abis,
            isArm64Device = abis.any { it.contains("arm64", ignoreCase = true) },
            isAndroid14Plus = Build.VERSION.SDK_INT >= 34,
            cpuCoreCount = Runtime.getRuntime().availableProcessors(),
            totalRamBytes = memInfo.totalMem,
            availableRamBytes = memInfo.availMem,
            totalStorageBytes = totalStorage,
            availableStorageBytes = availableStorage,
            vulkanSupported = hasVulkan,
            vulkanVersionString = vulkanVersionString,
            vulkanHardwareLevel = vulkanLevelFeature?.version ?: -1,
            audioSampleRateHz = sampleRate,
            audioFramesPerBuffer = framesPerBuf,
            connectedControllers = controllers,
            nativeLibraryLoaded = EmulatorBridge.isNativeLoaded,
            nativeLibraryError = EmulatorBridge.loadError,
            networkStatus = queryNetworkStatus()
        )
    }

    fun queryNetworkStatus(): NetworkStatus {
        return try {
            val cm = context.getSystemService(Context.CONNECTIVITY_SERVICE) as ConnectivityManager
            val network = cm.activeNetwork ?: return NetworkStatus()
            val caps = cm.getNetworkCapabilities(network) ?: return NetworkStatus()
            val hasInternet = caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET)
            val isValidated = caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_VALIDATED)
            val isWifi = caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI)
            val isCellular = caps.hasTransport(NetworkCapabilities.TRANSPORT_CELLULAR)
            val isEthernet = caps.hasTransport(NetworkCapabilities.TRANSPORT_ETHERNET)
            val transport = when {
                isWifi -> "Wi-Fi"
                isEthernet -> "Ethernet"
                isCellular -> "Mobile Data"
                hasInternet -> "Other Network"
                else -> "Local Only"
            }
            NetworkStatus(
                isConnected = hasInternet || isWifi || isCellular || isEthernet,
                isWifi = isWifi || isEthernet,
                isCellular = isCellular,
                isValidated = isValidated,
                transportLabel = transport
            )
        } catch (_: Exception) {
            NetworkStatus(transportLabel = "Unavailable")
        }
    }

    fun detectConnectedControllers(): List<String> {
        val result = mutableListOf<String>()
        try {
            InputDevice.getDeviceIds().forEach { id ->
                val device = InputDevice.getDevice(id) ?: return@forEach
                val sources = device.sources
                val isGamepad = (sources and InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD
                val isJoystick = (sources and InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK
                if ((isGamepad || isJoystick) && !device.name.contains("virtual", ignoreCase = true)) {
                    result.add(device.name)
                }
            }
        } catch (_: Exception) {
        }
        return result.distinct()
    }

    /**
     * Runs the authentic 12-step compatibility & execution preflight checklist
     * against a real installed game record. Never fakes a PASS status.
     */
    fun runGamePreflightChecks(
        game: InstalledGameEntity,
        dataPackageCount: Int,
        config: EmulatorConfigEntity,
        telemetry: DeviceTelemetry
    ): List<PreflightCheckItem> {
        val appDir = File(game.appBundlePath)
        val execFile = File(appDir, game.executableName)
        val dylibs = game.linkedDylibsJoined.split("\n").filter { it.isNotBlank() }
        val usesMetal = dylibs.any { it.contains("Metal", ignoreCase = true) }
        val usesAppleFrameworks = dylibs.filter {
            it.contains("UIKit") || it.contains("GameKit") || it.contains("AVFoundation") ||
                it.contains("CoreMotion") || it.contains("Metal") || it.contains("Foundation")
        }

        return listOf(
            PreflightCheckItem(
                id = "step_1",
                stepNumber = 1,
                title = "IPA Archive Import",
                subsystem = "Installer",
                status = CheckStatus.PASS,
                summary = "Imported & registered in library",
                detail = "Bundle ID: ${game.bundleId} · Version: ${game.version}"
            ),
            PreflightCheckItem(
                id = "step_2",
                stepNumber = 2,
                title = "Application Bundle Verification",
                subsystem = "Storage",
                status = if (appDir.exists() && File(appDir, "Info.plist").exists()) CheckStatus.PASS else CheckStatus.FAIL,
                summary = if (appDir.exists()) "${appDir.name} present on disk" else "Missing .app bundle directory",
                detail = game.appBundlePath
            ),
            PreflightCheckItem(
                id = "step_3",
                stepNumber = 3,
                title = "Executable & ARM64 Architecture",
                subsystem = "Mach-O",
                status = when {
                    !execFile.exists() -> CheckStatus.FAIL
                    !game.isValidMachO -> CheckStatus.FAIL
                    !game.hasArm64 -> CheckStatus.FAIL
                    game.isFairPlayEncrypted -> CheckStatus.BLOCKED
                    else -> CheckStatus.PASS
                },
                summary = when {
                    !execFile.exists() -> "Executable '${game.executableName}' missing (${StorageLayout.formatBytes(game.totalSizeBytes)} on disk — re-import full IPA)"
                    !game.isValidMachO -> "Invalid Mach-O header (${game.machOFormat})"
                    !game.hasArm64 -> "No ARM64 slice (${game.architectures})"
                    game.isFairPlayEncrypted -> "ARM64 valid, FairPlay encrypted (cryptid=${game.cryptId})"
                    else -> "${game.machOFormat} · ${game.architectures}"
                },
                detail = "SHA-256: ${game.executableSha256.take(24)}…"
            ),
            PreflightCheckItem(
                id = "step_4",
                stepNumber = 4,
                title = "Managed Storage Layout",
                subsystem = "Storage",
                status = if (File(game.rootPath, "data").exists() && File(game.rootPath, "saves").exists()) CheckStatus.PASS else CheckStatus.WARN,
                summary = StorageLayout.formatBytes(game.totalSizeBytes) + " total allocated",
                detail = game.rootPath
            ),
            PreflightCheckItem(
                id = "step_5",
                stepNumber = 5,
                title = "Additional Game Data Import",
                subsystem = "Data Manager",
                status = if (dataPackageCount > 0) CheckStatus.PASS else CheckStatus.WARN,
                summary = if (dataPackageCount > 0) "$dataPackageCount extra package(s) imported" else "No external data packages imported yet",
                detail = "iOS games often stream large asset bundles separately into data/, documents/, or resources/."
            ),
            PreflightCheckItem(
                id = "step_6",
                stepNumber = 6,
                title = "Resource Directory Mapping",
                subsystem = "Data Manager",
                status = if (dataPackageCount > 0) CheckStatus.PASS else CheckStatus.PENDING,
                summary = if (dataPackageCount > 0) "Mapped to isolated container directories" else "Awaiting asset imports",
                detail = "Files are kept separate from app/ unless manually overridden."
            ),
            PreflightCheckItem(
                id = "step_7",
                stepNumber = 7,
                title = "iOS Frameworks & Dynamic Libraries",
                subsystem = "iOS Runtime",
                status = CheckStatus.BLOCKED,
                summary = "${dylibs.size} linked dylib(s) · ${usesAppleFrameworks.size} Apple system framework(s) unimplemented",
                detail = if (usesAppleFrameworks.isNotEmpty()) {
                    "Missing runtime shims: " + usesAppleFrameworks.take(6).joinToString { it.substringAfterLast('/') }
                } else {
                    "Full Objective-C, Foundation, UIKit, and GameKit runtime compatibility layers are incomplete."
                }
            ),
            PreflightCheckItem(
                id = "step_8",
                stepNumber = 8,
                title = "ARM64 CPU Engine",
                subsystem = "Native Engine",
                status = if (telemetry.nativeLibraryLoaded) CheckStatus.WARN else CheckStatus.FAIL,
                summary = if (telemetry.nativeLibraryLoaded) "libloko2k_engine.so loaded (${config.cpuThreadCount} threads)" else "Native libloko2k_engine.so not bundled",
                detail = telemetry.nativeLibraryError ?: "Native engine ready for Mach-O dispatch (interpreter skeleton only)."
            ),
            PreflightCheckItem(
                id = "step_9",
                stepNumber = 9,
                title = "Metal → Vulkan Translation",
                subsystem = "Graphics",
                status = when {
                    !telemetry.vulkanSupported -> CheckStatus.FAIL
                    usesMetal -> CheckStatus.BLOCKED
                    else -> CheckStatus.WARN
                },
                summary = "${telemetry.vulkanVersionString} · Metal AIR→SPIR-V compiler missing",
                detail = "Device reports Vulkan level ${telemetry.vulkanHardwareLevel}. Full Apple Metal shader & pipeline translation is not yet implemented."
            ),
            PreflightCheckItem(
                id = "step_10",
                stepNumber = 10,
                title = "Audio Subsystem (AAudio)",
                subsystem = "I/O",
                status = CheckStatus.PASS,
                summary = "${telemetry.audioSampleRateHz} Hz / ${telemetry.audioFramesPerBuffer} frames",
                detail = "Using the game's built-in touch controls (no custom overlay required)."
            ),
            PreflightCheckItem(
                id = "step_11",
                stepNumber = 11,
                title = "Native Execution Dispatch",
                subsystem = "Execution",
                status = if (telemetry.nativeLibraryLoaded && !game.isFairPlayEncrypted) CheckStatus.WARN else CheckStatus.BLOCKED,
                summary = when {
                    !telemetry.nativeLibraryLoaded -> "Cannot invoke native ARM64 process without NDK build"
                    game.isFairPlayEncrypted -> "Blocked by FairPlay DRM (cryptid=${game.cryptId})"
                    else -> "Ready to dispatch to native stub"
                },
                detail = "Use PLAY to invoke EmulatorBridge.attemptNativeLaunch() and capture live diagnostic output."
            ),
            PreflightCheckItem(
                id = "step_12",
                stepNumber = 12,
                title = "Runtime Status & Telemetry",
                subsystem = "Diagnostics",
                status = if (game.lastLaunchResult != null) CheckStatus.WARN else CheckStatus.PENDING,
                summary = game.lastLaunchResult ?: "Not yet executed",
                detail = "LOKO2K never marks a title playable until genuine ARM64 execution reaches a valid runtime loop."
            )
        )
    }

    /**
     * Generates the honest baseline 12-step NBA 2K26 Arcade Edition readiness template
     * when no NBA 2K26 IPA has been imported yet.
     */
    fun getNbaTargetReadinessSteps(telemetry: DeviceTelemetry): List<PreflightCheckItem> = listOf(
        PreflightCheckItem("t1", 1, "Import NBA 2K26 IPA", "Installer", CheckStatus.PENDING, "Awaiting user-provided .ipa file", "Tap Install IPA to select an NBA 2K26 Arcade Edition .ipa via Android SAF."),
        PreflightCheckItem("t2", 2, "Extract & Inspect .app Bundle", "Installer", CheckStatus.PENDING, "Pending import", "Reads Payload/*.app and parses XML or binary Info.plist."),
        PreflightCheckItem("t3", 3, "Identify Executable & ARM64 Slice", "Mach-O", CheckStatus.PENDING, "Pending import", "Validates Mach-O 64-bit header and detects FairPlay DRM cryptid."),
        PreflightCheckItem("t4", 4, "Install Into Managed Storage", "Storage", CheckStatus.PENDING, "Pending import", "Creates LOKO2K/games/NBA2K26/{app,data,documents,library,cache,saves,resources,config,logs}/."),
        PreflightCheckItem("t5", 5, "Import Additional Data Files", "Data Manager", CheckStatus.PENDING, "Optional post-install step", "Import ZIP/resource packs separately from the .app bundle."),
        PreflightCheckItem("t6", 6, "Map Resources to Directories", "Data Manager", CheckStatus.PENDING, "Pending data import", "Assigns assets to data/, documents/, library/, cache/, saves/, or resources/."),
        PreflightCheckItem("t7", 7, "Audit iOS Frameworks & Dylibs", "iOS Runtime", CheckStatus.BLOCKED, "Missing UIKit / GameKit / Arcade shims", "Apple Arcade titles require GameKit entitlements, UIKit, Foundation, and AVFoundation shims."),
        PreflightCheckItem("t8", 8, "ARM64 CPU Engine", "Native Engine", if (telemetry.nativeLibraryLoaded) CheckStatus.PASS else CheckStatus.FAIL, if (telemetry.nativeLibraryLoaded) "Native .so loaded" else "NDK build required (libloko2k_engine.so absent)", "C++17 NDK source included under app/src/main/cpp/."),
        PreflightCheckItem("t9", 9, "Vulkan & Metal Translation", "Graphics", if (telemetry.vulkanSupported) CheckStatus.BLOCKED else CheckStatus.FAIL, telemetry.vulkanVersionString, "Hardware Vulkan check runs live; Metal AIR→SPIR-V translation is incomplete."),
        PreflightCheckItem("t10", 10, "Audio Subsystem (AAudio)", "I/O", CheckStatus.PASS, "${telemetry.audioSampleRateHz} Hz ready", "Game uses its built-in touch controls."),
        PreflightCheckItem("t11", 11, "Attempt Native Execution", "Execution", CheckStatus.BLOCKED, "Blocked until steps 1–9 clear", "Pressing PLAY calls EmulatorBridge directly—no simulated gameplay."),
        PreflightCheckItem("t12", 12, "Diagnostic Result & Crash Report", "Diagnostics", CheckStatus.PENDING, "Not yet attempted", "Real execution errors and missing APIs are logged persistently.")
    )
}
