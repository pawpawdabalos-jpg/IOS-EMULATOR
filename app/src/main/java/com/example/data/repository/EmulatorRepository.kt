package com.example.data.repository

import android.net.Uri
import com.example.core.diagnostics.SystemDiagnostics
import com.example.core.installer.DataImportResult
import com.example.core.installer.GameDataManager
import com.example.core.installer.IpaInstallReport
import com.example.core.installer.IpaInstaller
import com.example.core.installer.IpswInspectionReport
import com.example.core.installer.IpswInspector
import com.example.core.model.ArchiveEntryPreview
import com.example.core.model.CheckStatus
import com.example.core.model.DeviceTelemetry
import com.example.core.model.GameDataDestination
import com.example.core.model.LogLevel
import com.example.core.model.PreflightCheckItem
import com.example.core.model.StorageBreakdown
import com.example.core.model.TransferProgress
import com.example.core.storage.StorageLayout
import com.example.data.local.DiagnosticLogEntity
import com.example.data.local.EmulatorConfigEntity
import com.example.data.local.GameDataPackageEntity
import com.example.data.local.InstalledGameEntity
import com.example.data.local.IpswFirmwareEntity
import com.example.data.local.Loko2kDatabase
import com.example.nativebridge.EmulatorBridge
import com.example.nativebridge.NativeLaunchOutcome
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.map
import kotlinx.coroutines.withContext
import java.io.File

/**
 * Single source of truth connecting Room persistence, genuine IPA/data installers,
 * real hardware diagnostics, and the JNI EmulatorBridge.
 */
class EmulatorRepository(
    private val db: Loko2kDatabase,
    val storageLayout: StorageLayout,
    private val ipaInstaller: IpaInstaller,
    private val ipswInspector: IpswInspector,
    private val dataManager: GameDataManager,
    private val diagnostics: SystemDiagnostics
) {
    val installedGames: Flow<List<InstalledGameEntity>> = db.installedGameDao().observeAll()
    val dataPackages: Flow<List<GameDataPackageEntity>> = db.gameDataPackageDao().observeAll()
    val diagnosticLogs: Flow<List<DiagnosticLogEntity>> = db.diagnosticLogDao().observeRecent()
    val ipswFirmwares: Flow<List<IpswFirmwareEntity>> = db.ipswFirmwareDao().observeAll()
    val config: Flow<EmulatorConfigEntity> = db.emulatorConfigDao().observeConfig()
        .map { it ?: EmulatorConfigEntity() }

    fun observeGame(id: String): Flow<InstalledGameEntity?> = db.installedGameDao().observeById(id)
    fun observeDataPackagesForGame(gameId: String): Flow<List<GameDataPackageEntity>> =
        db.gameDataPackageDao().observeForGame(gameId)
    fun observeLogsForGame(gameId: String): Flow<List<DiagnosticLogEntity>> =
        db.diagnosticLogDao().observeForGame(gameId)

    suspend fun ensureDefaultConfig() {
        if (db.emulatorConfigDao().getConfig() == null) {
            db.emulatorConfigDao().upsert(EmulatorConfigEntity())
            log(
                LogLevel.INFO,
                "System",
                "LOKO2K iOS Emulator initialized",
                "Storage root: ${storageLayout.rootDir.absolutePath}"
            )
            if (!EmulatorBridge.isNativeLoaded) {
                log(
                    LogLevel.WARN,
                    "NativeBridge",
                    "Native engine library libloko2k_engine.so not loaded",
                    EmulatorBridge.loadError ?: "Compile app/src/main/cpp/ with Android NDK (arm64-v8a)."
                )
            }
        }
    }

    suspend fun updateConfig(newConfig: EmulatorConfigEntity) {
        db.emulatorConfigDao().upsert(newConfig)
        log(
            LogLevel.INFO,
            "Config",
            "Updated emulator configuration",
            "CPU threads=${newConfig.cpuThreadCount}, RAM=${newConfig.memoryAllocationMb}MB, Res=${newConfig.resolutionScale}, Net=${newConfig.networkMode}"
        )
    }

    suspend fun log(
        level: LogLevel,
        subsystem: String,
        message: String,
        detail: String = "",
        gameId: String? = null
    ) {
        db.diagnosticLogDao().insert(
            DiagnosticLogEntity(
                timestampEpochMs = System.currentTimeMillis(),
                level = level.name,
                subsystem = subsystem,
                message = message,
                detail = detail,
                gameId = gameId
            )
        )
    }

    suspend fun clearLogs() {
        db.diagnosticLogDao().clearAll()
    }

    suspend fun getDeviceTelemetry(): DeviceTelemetry = withContext(Dispatchers.IO) {
        diagnostics.collectDeviceTelemetry()
    }

    fun getNbaTargetSteps(telemetry: DeviceTelemetry): List<PreflightCheckItem> =
        diagnostics.getNbaTargetReadinessSteps(telemetry)

    fun getGamePreflightSteps(
        game: InstalledGameEntity,
        dataPackageCount: Int,
        cfg: EmulatorConfigEntity,
        telemetry: DeviceTelemetry
    ): List<PreflightCheckItem> = diagnostics.runGamePreflightChecks(game, dataPackageCount, cfg, telemetry)

    suspend fun computeGameStorage(rootPath: String): StorageBreakdown = withContext(Dispatchers.IO) {
        storageLayout.computeStorageBreakdown(rootPath)
    }

    suspend fun computeCacheBytes(): Long = withContext(Dispatchers.IO) {
        storageLayout.computeTotalCacheBytes()
    }

    suspend fun clearCaches(): Long = withContext(Dispatchers.IO) {
        val cleared = storageLayout.clearAllCaches()
        log(LogLevel.INFO, "Storage", "Cleared shader and game caches", "Reclaimed ${StorageLayout.formatBytes(cleared)}")
        cleared
    }

    suspend fun installIpa(uri: Uri, onProgress: (TransferProgress) -> Unit): IpaInstallReport {
        val report = ipaInstaller.installFromUri(uri, onProgress)
        if (report.success && report.gameId != null && report.rootPath != null && report.appBundlePath != null) {
            val machO = report.machOInfo
            val entity = InstalledGameEntity(
                id = report.gameId,
                title = report.displayTitle,
                bundleId = report.bundleId,
                version = report.version,
                executableName = report.executableName,
                rootPath = report.rootPath,
                appBundlePath = report.appBundlePath,
                iconPath = report.iconPath,
                architectures = machO?.architectures?.joinToString(", ").orEmpty().ifBlank { "Unknown" },
                hasArm64 = machO?.hasArm64 == true,
                isValidMachO = machO?.isValidMachO == true,
                isFairPlayEncrypted = machO?.isFairPlayEncrypted == true,
                cryptId = machO?.cryptId ?: 0,
                machOFormat = machO?.fileFormatLabel ?: "Unknown",
                minOsVersion = machO?.minOsVersion ?: report.plistMetadata?.minimumOsVersion ?: "Unknown",
                executableSha256 = machO?.sha256.orEmpty(),
                linkedDylibsJoined = machO?.linkedDylibs?.joinToString("\n").orEmpty(),
                segmentsJoined = machO?.segmentNames?.joinToString(", ").orEmpty(),
                installStatus = report.installStatusLabel,
                dataStatus = "No extra data imported",
                runtimeCompatibility = report.runtimeCompatibilityStatus,
                graphicsCompatibility = report.graphicsCompatibilityStatus,
                totalSizeBytes = report.installedSizeBytes,
                installedAtEpochMs = System.currentTimeMillis()
            )
            db.installedGameDao().upsert(entity)
            report.steps.forEach { step ->
                val lvl = when (step.status) {
                    CheckStatus.FAIL -> LogLevel.ERROR
                    CheckStatus.WARN, CheckStatus.BLOCKED -> LogLevel.WARN
                    else -> LogLevel.INFO
                }
                log(lvl, "IPA Installer", "Step ${step.index}: ${step.title}", step.detail, report.gameId)
            }
        } else {
            log(LogLevel.ERROR, "IPA Installer", "IPA install failed for ${report.displayTitle}", report.errorMessage ?: "Unknown error")
        }
        return report
    }

    suspend fun importIpsw(uri: Uri, onProgress: (TransferProgress) -> Unit): IpswInspectionReport {
        val report = ipswInspector.inspectAndRegister(uri, onProgress)
        if (report.success && report.firmwareId != null) {
            db.ipswFirmwareDao().upsert(
                IpswFirmwareEntity(
                    id = report.firmwareId,
                    fileName = report.fileName,
                    iosVersion = report.iosVersion,
                    buildVersion = report.buildVersion,
                    supportedDevicesJoined = report.supportedDevices.joinToString(", "),
                    manifestFormat = report.manifestFormat,
                    archiveSizeBytes = report.archiveSizeBytes,
                    entryCount = report.entryCount,
                    kernelCacheName = report.kernelCacheName.orEmpty(),
                    dmgImagesJoined = report.dmgImages.joinToString("\n"),
                    hasAeaEncryptedDmg = report.hasAeaEncryptedDmg,
                    hasBuildManifest = report.hasBuildManifest,
                    hasRestorePlist = report.hasRestorePlist,
                    hasDeviceTree = report.hasDeviceTree,
                    metadataDirPath = report.metadataDirPath.orEmpty(),
                    compatibilityStatus = report.compatibilityStatus,
                    importedAtEpochMs = System.currentTimeMillis()
                )
            )
            log(
                if (report.hasAeaEncryptedDmg) LogLevel.WARN else LogLevel.INFO,
                "IPSW Inspector",
                "Registered iOS ${report.iosVersion} (${report.buildVersion}) — ${report.fileName}",
                report.compatibilityStatus
            )
        } else {
            log(LogLevel.ERROR, "IPSW Inspector", "IPSW scan failed for ${report.fileName}", report.errorMessage ?: "Unknown error")
        }
        return report
    }

    suspend fun deleteIpswFirmware(fw: IpswFirmwareEntity) = withContext(Dispatchers.IO) {
        if (fw.metadataDirPath.isNotBlank()) {
            val dir = java.io.File(fw.metadataDirPath)
            val fwRoot = java.io.File(storageLayout.rootDir, "firmware")
            if (dir.exists() && dir.canonicalPath.startsWith(fwRoot.canonicalPath)) {
                dir.deleteRecursively()
            }
        }
        db.ipswFirmwareDao().deleteById(fw.id)
        log(LogLevel.INFO, "IPSW Inspector", "Removed firmware record iOS ${fw.iosVersion} (${fw.buildVersion})", fw.fileName)
    }

    suspend fun previewDataPackage(
        uri: Uri,
        game: InstalledGameEntity,
        destination: GameDataDestination,
        onProgress: (TransferProgress) -> Unit = {}
    ): Pair<String, List<ArchiveEntryPreview>> =
        dataManager.previewArchive(uri, game.rootPath, destination, onProgress)

    suspend fun importDataPackage(
        uri: Uri,
        game: InstalledGameEntity,
        destination: GameDataDestination,
        extractIfZip: Boolean,
        skipDuplicates: Boolean,
        onProgress: (TransferProgress) -> Unit = {}
    ): DataImportResult {
        val result = dataManager.importDataFile(uri, game.rootPath, destination, extractIfZip, skipDuplicates, onProgress)
        if (result.success) {
            db.gameDataPackageDao().insert(
                GameDataPackageEntity(
                    gameId = game.id,
                    sourceName = result.sourceName,
                    sourceType = result.sourceType,
                    destinationFolder = destination.folderName,
                    destinationPath = result.destinationPath,
                    fileCount = result.filesCopied,
                    duplicatesSkipped = result.duplicatesSkipped,
                    totalBytes = result.totalBytesCopied,
                    sha256Checksum = result.sha256Checksum,
                    warningNotes = result.warnings.joinToString(" | "),
                    importedAtEpochMs = System.currentTimeMillis()
                )
            )
            val newSize = withContext(Dispatchers.IO) { storageLayout.dirSize(java.io.File(game.rootPath)) }
            db.installedGameDao().update(
                game.copy(
                    dataStatus = "Data Imported (${destination.folderName}/)",
                    totalSizeBytes = newSize
                )
            )
            log(
                if (result.warnings.isEmpty()) LogLevel.INFO else LogLevel.WARN,
                "Data Manager",
                "Imported ${result.sourceName} → ${destination.folderName}/",
                "${result.filesCopied} copied, ${result.duplicatesSkipped} skipped (${StorageLayout.formatBytes(result.totalBytesCopied)})",
                game.id
            )
            result.warnings.forEach { warn ->
                log(LogLevel.WARN, "Data Manager", "Compatibility notice", warn, game.id)
            }
        } else {
            log(LogLevel.ERROR, "Data Manager", "Data import failed: ${result.sourceName}", result.errorMessage ?: "", game.id)
        }
        return result
    }

    suspend fun verifyPackageIntegrity(pkg: GameDataPackageEntity) =
        dataManager.verifyDirectoryIntegrity(pkg.sourceName, pkg.destinationPath)

    suspend fun uninstallGame(game: InstalledGameEntity) = withContext(Dispatchers.IO) {
        storageLayout.deleteGameDirectory(game.rootPath)
        db.gameDataPackageDao().deleteForGame(game.id)
        db.installedGameDao().deleteById(game.id)
        log(LogLevel.INFO, "Library", "Uninstalled ${game.title}", "Removed ${game.rootPath}", game.id)
    }

    suspend fun updateGameIconPath(game: InstalledGameEntity, iconPath: String) = withContext(Dispatchers.IO) {
        db.installedGameDao().update(game.copy(iconPath = iconPath))
    }

    /**
     * Genuine execution attempt invoking EmulatorBridge.attemptNativeLaunch().
     * Never simulates a playable game or emits fake success messages.
     */
    suspend fun attemptLaunchGame(game: InstalledGameEntity): NativeLaunchOutcome {
        val cfg = db.emulatorConfigDao().getConfig() ?: EmulatorConfigEntity()
        log(
            LogLevel.INFO,
            "Execution",
            "Launch requested for ${game.title} (${game.bundleId})",
            "Executable: ${game.executableName} · Threads=${cfg.cpuThreadCount} · RAM=${cfg.memoryAllocationMb}MB · Net=${cfg.networkMode}",
            game.id
        )

        var effectiveGame = game
        val execFileOnDisk = File(game.appBundlePath, game.executableName)
        if (!game.isValidMachO && execFileOnDisk.exists() && execFileOnDisk.length() > 0L) {
            val reAudit = com.example.core.parser.MachOParser.inspectExecutable(execFileOnDisk)
            if (reAudit.isValidMachO) {
                effectiveGame = game.copy(
                    isValidMachO = true,
                    hasArm64 = reAudit.hasArm64,
                    isFairPlayEncrypted = reAudit.isFairPlayEncrypted,
                    cryptId = reAudit.cryptId,
                    machOFormat = reAudit.fileFormatLabel,
                    architectures = reAudit.architectures.joinToString(", "),
                    linkedDylibsJoined = reAudit.linkedDylibs.joinToString("\n"),
                    executableSha256 = reAudit.sha256,
                    totalSizeBytes = storageLayout.dirSize(File(game.rootPath))
                )
                db.installedGameDao().update(effectiveGame)
            }
        }

        val outcome = when {
            !effectiveGame.isValidMachO -> NativeLaunchOutcome(
                executed = false,
                exitCode = -10,
                statusLabel = "Invalid Mach-O Binary",
                report = if (!execFileOnDisk.exists()) {
                    "Executable '${effectiveGame.executableName}' is missing inside ${effectiveGame.appBundlePath} " +
                        "(bundle on disk is only ${StorageLayout.formatBytes(effectiveGame.totalSizeBytes)}). " +
                        "Please re-import the full IPA and wait until installation reaches 100%."
                } else {
                    "Executable '${effectiveGame.executableName}' failed Mach-O 64-bit header validation (${effectiveGame.machOFormat})."
                }
            )
            !effectiveGame.hasArm64 -> NativeLaunchOutcome(
                executed = false,
                exitCode = -11,
                statusLabel = "Architecture Unsupported",
                report = "Found architectures [${effectiveGame.architectures}]. ARM64 slice is required for LOKO2K execution."
            )
            effectiveGame.isFairPlayEncrypted -> NativeLaunchOutcome(
                executed = false,
                exitCode = -12,
                statusLabel = "Blocked: FairPlay DRM",
                report = "Mach-O load command LC_ENCRYPTION_INFO_64 reports cryptid=${effectiveGame.cryptId}. Encrypted App Store/Arcade binaries cannot be executed by an emulator without decryption."
            )
            else -> EmulatorBridge.attemptNativeLaunch(
                appBundlePath = effectiveGame.appBundlePath,
                executableName = effectiveGame.executableName,
                gameRootPath = effectiveGame.rootPath,
                cpuThreads = cfg.cpuThreadCount,
                memoryMb = cfg.memoryAllocationMb,
                resolutionScale = cfg.resolutionScale,
                audioEnabled = cfg.masterVolumePercent > 0
            )
        }

        val updated = effectiveGame.copy(
            lastLaunchAttemptMs = System.currentTimeMillis(),
            lastLaunchResult = outcome.statusLabel,
            installStatus = if (outcome.executed) "Running (Native)" else effectiveGame.installStatus
        )
        db.installedGameDao().update(updated)
        log(
            if (outcome.executed) LogLevel.INFO else LogLevel.ERROR,
            "Execution",
            "Launch result: ${outcome.statusLabel} (code ${outcome.exitCode})",
            outcome.report,
            game.id
        )
        return outcome
    }
}
