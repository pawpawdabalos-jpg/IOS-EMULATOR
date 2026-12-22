package com.example.data.local

import androidx.room.Entity
import androidx.room.PrimaryKey

@Entity(tableName = "installed_games")
data class InstalledGameEntity(
    @PrimaryKey val id: String,
    val title: String,
    val bundleId: String,
    val version: String,
    val executableName: String,
    val rootPath: String,
    val appBundlePath: String,
    val iconPath: String?,
    val architectures: String,
    val hasArm64: Boolean,
    val isValidMachO: Boolean,
    val isFairPlayEncrypted: Boolean,
    val cryptId: Int,
    val machOFormat: String,
    val minOsVersion: String,
    val executableSha256: String,
    val linkedDylibsJoined: String,
    val segmentsJoined: String,
    val installStatus: String,
    val dataStatus: String,
    val runtimeCompatibility: String,
    val graphicsCompatibility: String,
    val totalSizeBytes: Long,
    val installedAtEpochMs: Long,
    val lastLaunchAttemptMs: Long? = null,
    val lastLaunchResult: String? = null
)

@Entity(tableName = "game_data_packages")
data class GameDataPackageEntity(
    @PrimaryKey(autoGenerate = true) val id: Long = 0L,
    val gameId: String,
    val sourceName: String,
    val sourceType: String,
    val destinationFolder: String,
    val destinationPath: String,
    val fileCount: Int,
    val duplicatesSkipped: Int,
    val totalBytes: Long,
    val sha256Checksum: String,
    val warningNotes: String,
    val importedAtEpochMs: Long
)

@Entity(tableName = "diagnostic_logs")
data class DiagnosticLogEntity(
    @PrimaryKey(autoGenerate = true) val id: Long = 0L,
    val timestampEpochMs: Long,
    val level: String,
    val subsystem: String,
    val message: String,
    val detail: String = "",
    val gameId: String? = null
)

@Entity(tableName = "emulator_config")
data class EmulatorConfigEntity(
    @PrimaryKey val id: Int = 1,
    val cpuEngine: String = "ARM64 Interpreter (Safe)",
    val cpuThreadCount: Int = 4,
    val executionDiagnosticsEnabled: Boolean = true,
    val rendererBackend: String = "Vulkan (Metal Translation Layer)",
    val shaderCacheEnabled: Boolean = true,
    val resolutionScale: String = "720p (1280×720)",
    val frameSyncMode: String = "FIFO (VSync)",
    val memoryAllocationMb: Int = 2048,
    val audioBackend: String = "AAudio Low-Latency",
    val masterVolumePercent: Int = 85,
    val controllerPreset: String = "NBA 2K26 Basketball",
    val controlSensitivity: Float = 1.0f,
    val virtualOverlayOpacity: Float = 0.78f,
    val customButtonScale: Float = 1.0f,
    val networkMode: String = "OFFLINE"
)

@Entity(tableName = "ipsw_firmware")
data class IpswFirmwareEntity(
    @PrimaryKey val id: String,
    val fileName: String,
    val iosVersion: String,
    val buildVersion: String,
    val supportedDevicesJoined: String,
    val manifestFormat: String,
    val archiveSizeBytes: Long,
    val entryCount: Int,
    val kernelCacheName: String,
    val dmgImagesJoined: String,
    val hasAeaEncryptedDmg: Boolean,
    val hasBuildManifest: Boolean,
    val hasRestorePlist: Boolean,
    val hasDeviceTree: Boolean,
    val metadataDirPath: String,
    val compatibilityStatus: String,
    val importedAtEpochMs: Long
)
