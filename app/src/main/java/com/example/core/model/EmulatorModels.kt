package com.example.core.model

enum class CheckStatus {
    PASS,
    WARN,
    FAIL,
    BLOCKED,
    PENDING
}

enum class LogLevel {
    INFO,
    DEBUG,
    WARN,
    ERROR
}

enum class GameDataDestination(
    val folderName: String,
    val label: String,
    val description: String
) {
    DATA("data", "Data", "Primary application container data"),
    DOCUMENTS("documents", "Documents", "User documents and downloaded content"),
    LIBRARY("library", "Library", "Application support, preferences, caches"),
    CACHE("cache", "Cache", "Temporary streamed assets and shaders"),
    SAVES("saves", "Saves", "Game save files and profile snapshots"),
    RESOURCES("resources", "Resources", "Extra resource packs and asset archives"),
    APP_BUNDLE("app", "App Bundle", "Manual override into .app bundle (use cautiously)")
}

enum class NavigationTab(val label: String) {
    DASHBOARD("Dashboard"),
    LIBRARY("Library"),
    DATA("Data"),
    LOGS("Logs"),
    SETTINGS("Settings")
}

enum class NetworkMode(
    val label: String,
    val shortLabel: String,
    val description: String
) {
    OFFLINE("Offline Only", "OFFLINE", "Strict local mode. Emulated network access stays disabled."),
    WIFI_ONLY("Wi-Fi Only", "WI-FI", "Allows emulated network checks only when Android is on Wi-Fi."),
    ALLOW_ONLINE("Wi-Fi + Data", "ONLINE", "Allows Wi-Fi or mobile data. Apple Arcade, GameKit, and iCloud remain unsupported.");

    companion object {
        fun fromStored(value: String?): NetworkMode =
            entries.firstOrNull { it.name.equals(value, ignoreCase = true) } ?: OFFLINE
    }
}

data class NetworkStatus(
    val isConnected: Boolean = false,
    val isWifi: Boolean = false,
    val isCellular: Boolean = false,
    val isValidated: Boolean = false,
    val transportLabel: String = "Disconnected"
)

sealed interface OverlayScreen {
    data object InstallIpa : OverlayScreen
    data object ImportIpsw : OverlayScreen
    data class GameDetail(val gameId: String) : OverlayScreen
    data class LaunchDiagnostics(val gameId: String) : OverlayScreen
    data object SystemInfo : OverlayScreen
    data object NativeArchitectureDocs : OverlayScreen
}

data class MachOLoadInfo(
    val isValidMachO: Boolean,
    val isFatBinary: Boolean,
    val fileFormatLabel: String,
    val architectures: List<String>,
    val hasArm64: Boolean,
    val cpuSubtypeLabel: String,
    val isFairPlayEncrypted: Boolean,
    val cryptId: Int,
    val entryPointOffset: Long?,
    val uuid: String?,
    val minOsVersion: String?,
    val linkedDylibs: List<String>,
    val rpaths: List<String>,
    val segmentNames: List<String>,
    val hasCodeSignature: Boolean,
    val sha256: String,
    val fileSizeBytes: Long,
    val parseError: String? = null
)

data class PlistMetadata(
    val bundleId: String?,
    val displayName: String?,
    val bundleName: String?,
    val executableName: String?,
    val shortVersion: String?,
    val buildVersion: String?,
    val minimumOsVersion: String?,
    val deviceFamilies: List<Int>,
    val requiredCapabilities: List<String>,
    val formatDetected: String,
    val rawKeyCount: Int,
    val parseError: String? = null
)

data class InstallStepResult(
    val index: Int,
    val title: String,
    val status: CheckStatus,
    val detail: String
)

data class ArchiveEntryPreview(
    val path: String,
    val sizeBytes: Long,
    val isDirectory: Boolean,
    val isDuplicate: Boolean = false
)

data class TransferProgress(
    val stage: String = "",
    val fraction: Float? = null,
    val bytesProcessed: Long = 0L,
    val totalBytes: Long = 0L,
    val itemsProcessed: Int = 0,
    val currentFile: String = ""
)

data class DeviceTelemetry(
    val manufacturer: String,
    val model: String,
    val androidVersion: String,
    val sdkInt: Int,
    val supportedAbis: List<String>,
    val isArm64Device: Boolean,
    val isAndroid14Plus: Boolean,
    val cpuCoreCount: Int,
    val totalRamBytes: Long,
    val availableRamBytes: Long,
    val totalStorageBytes: Long,
    val availableStorageBytes: Long,
    val vulkanSupported: Boolean,
    val vulkanVersionString: String,
    val vulkanHardwareLevel: Int,
    val audioSampleRateHz: Int,
    val audioFramesPerBuffer: Int,
    val connectedControllers: List<String>,
    val nativeLibraryLoaded: Boolean,
    val nativeLibraryError: String?,
    val networkStatus: NetworkStatus? = null
)

data class PreflightCheckItem(
    val id: String,
    val stepNumber: Int,
    val title: String,
    val subsystem: String,
    val status: CheckStatus,
    val summary: String,
    val detail: String
)

data class StorageBreakdown(
    val appBytes: Long = 0L,
    val dataBytes: Long = 0L,
    val documentsBytes: Long = 0L,
    val libraryBytes: Long = 0L,
    val cacheBytes: Long = 0L,
    val savesBytes: Long = 0L,
    val resourcesBytes: Long = 0L,
    val configBytes: Long = 0L,
    val logsBytes: Long = 0L
) {
    val totalBytes: Long
        get() = appBytes + dataBytes + documentsBytes + libraryBytes +
            cacheBytes + savesBytes + resourcesBytes + configBytes + logsBytes
}
