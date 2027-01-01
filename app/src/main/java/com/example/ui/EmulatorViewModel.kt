package com.example.ui

import android.net.Uri
import androidx.lifecycle.ViewModel
import androidx.lifecycle.ViewModelProvider
import androidx.lifecycle.viewModelScope
import com.example.core.installer.DataImportResult
import com.example.core.installer.IntegrityCheckResult
import com.example.core.installer.IpaInstallReport
import com.example.core.installer.IpswInspectionReport
import com.example.core.model.ArchiveEntryPreview
import com.example.core.model.DeviceTelemetry
import com.example.core.model.GameDataDestination
import com.example.core.model.LogLevel
import com.example.core.model.NavigationTab
import com.example.core.model.OverlayScreen
import com.example.core.model.PreflightCheckItem
import com.example.core.model.StorageBreakdown
import com.example.core.model.TransferProgress
import com.example.data.local.DiagnosticLogEntity
import com.example.data.local.EmulatorConfigEntity
import com.example.data.local.GameDataPackageEntity
import com.example.data.local.InstalledGameEntity
import com.example.data.local.IpswFirmwareEntity
import com.example.data.repository.EmulatorRepository
import com.example.nativebridge.NativeLaunchOutcome
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.SharingStarted
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.stateIn
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import java.io.File

data class InstallUiState(
    val isInstalling: Boolean = false,
    val progress: TransferProgress = TransferProgress(),
    val lastReport: IpaInstallReport? = null
)

data class IpswUiState(
    val isScanning: Boolean = false,
    val progress: TransferProgress = TransferProgress(),
    val lastReport: IpswInspectionReport? = null
)

data class DataManagerUiState(
    val selectedGameId: String? = null,
    val selectedDestination: GameDataDestination = GameDataDestination.DATA,
    val extractIfZip: Boolean = true,
    val skipDuplicates: Boolean = true,
    val isBusy: Boolean = false,
    val progress: TransferProgress = TransferProgress(),
    val pendingUri: Uri? = null,
    val previewFileName: String? = null,
    val previewEntries: List<ArchiveEntryPreview> = emptyList(),
    val lastImportResult: DataImportResult? = null,
    val lastIntegrityResult: IntegrityCheckResult? = null
)

data class LaunchSessionUiState(
    val isLaunching: Boolean = false,
    val game: InstalledGameEntity? = null,
    val preflightSteps: List<PreflightCheckItem> = emptyList(),
    val outcome: NativeLaunchOutcome? = null
)

class EmulatorViewModel(
    val repository: EmulatorRepository
) : ViewModel() {

    val installedGames: StateFlow<List<InstalledGameEntity>> = repository.installedGames
        .stateIn(viewModelScope, SharingStarted.WhileSubscribed(5000), emptyList())

    val dataPackages: StateFlow<List<GameDataPackageEntity>> = repository.dataPackages
        .stateIn(viewModelScope, SharingStarted.WhileSubscribed(5000), emptyList())

    val diagnosticLogs: StateFlow<List<DiagnosticLogEntity>> = repository.diagnosticLogs
        .stateIn(viewModelScope, SharingStarted.WhileSubscribed(5000), emptyList())

    val ipswFirmwares: StateFlow<List<IpswFirmwareEntity>> = repository.ipswFirmwares
        .stateIn(viewModelScope, SharingStarted.WhileSubscribed(5000), emptyList())

    val config: StateFlow<EmulatorConfigEntity> = repository.config
        .stateIn(viewModelScope, SharingStarted.WhileSubscribed(5000), EmulatorConfigEntity())

    private val _selectedTab = MutableStateFlow(NavigationTab.DASHBOARD)
    val selectedTab: StateFlow<NavigationTab> = _selectedTab.asStateFlow()

    private val _overlayStack = MutableStateFlow<List<OverlayScreen>>(emptyList())
    val overlayStack: StateFlow<List<OverlayScreen>> = _overlayStack.asStateFlow()

    private val _telemetry = MutableStateFlow<DeviceTelemetry?>(null)
    val telemetry: StateFlow<DeviceTelemetry?> = _telemetry.asStateFlow()

    private val _cacheBytes = MutableStateFlow(0L)
    val cacheBytes: StateFlow<Long> = _cacheBytes.asStateFlow()

    private val _installState = MutableStateFlow(InstallUiState())
    val installState: StateFlow<InstallUiState> = _installState.asStateFlow()

    private val _ipswState = MutableStateFlow(IpswUiState())
    val ipswState: StateFlow<IpswUiState> = _ipswState.asStateFlow()

    private val _dataState = MutableStateFlow(DataManagerUiState())
    val dataState: StateFlow<DataManagerUiState> = _dataState.asStateFlow()

    private val _launchState = MutableStateFlow(LaunchSessionUiState())
    val launchState: StateFlow<LaunchSessionUiState> = _launchState.asStateFlow()

    private val _selectedGameStorage = MutableStateFlow(StorageBreakdown())
    val selectedGameStorage: StateFlow<StorageBreakdown> = _selectedGameStorage.asStateFlow()

    private val _statusBanner = MutableStateFlow<String?>(null)
    val statusBanner: StateFlow<String?> = _statusBanner.asStateFlow()

    private val iconBackfillAttempted = HashSet<String>()

    init {
        viewModelScope.launch {
            repository.ensureDefaultConfig()
            val (restored, _) = repository.autoRestoreInstalledGamesFromDisk(forceRefresh = false)
            if (restored > 0) {
                _statusBanner.value = "Auto-restored $restored saved game(s) from storage"
            }
            refreshTelemetry()
            refreshCacheSize()
        }
        viewModelScope.launch {
            repository.installedGames.collect { games ->
                games.forEach { game ->
                    if (iconBackfillAttempted.add(game.id)) {
                        launch { backfillGameIconIfNeeded(game) }
                    }
                }
            }
        }
    }

    private suspend fun backfillGameIconIfNeeded(game: InstalledGameEntity) = withContext(Dispatchers.IO) {
        if (com.example.core.parser.IosIconExtractor.isReadableImage(game.iconPath)) return@withContext
        val fixedPath = com.example.core.parser.IosIconExtractor.extractBestIcon(
            File(game.appBundlePath),
            File(game.rootPath)
        ) ?: return@withContext
        repository.updateGameIconPath(game, fixedPath)
    }

    fun selectTab(tab: NavigationTab) {
        _selectedTab.value = tab
    }

    fun pushOverlay(screen: OverlayScreen) {
        _overlayStack.update { it + screen }
    }

    fun popOverlay() {
        _overlayStack.update { list ->
            if (list.isNotEmpty()) list.dropLast(1) else emptyList()
        }
    }

    fun clearBanner() {
        _statusBanner.value = null
    }

    fun refreshTelemetry() {
        viewModelScope.launch {
            _telemetry.value = repository.getDeviceTelemetry()
        }
    }

    fun refreshCacheSize() {
        viewModelScope.launch {
            _cacheBytes.value = repository.computeCacheBytes()
        }
    }

    fun clearAllCaches() {
        viewModelScope.launch {
            val cleared = repository.clearCaches()
            _cacheBytes.value = 0L
            _statusBanner.value = "Cleared cache (${com.example.core.storage.StorageLayout.formatBytes(cleared)})"
        }
    }

    fun clearLogs() {
        viewModelScope.launch {
            repository.clearLogs()
            _statusBanner.value = "Diagnostic logs cleared"
        }
    }

    fun rescanInstalledGames() {
        viewModelScope.launch {
            val (restored, verified) = repository.autoRestoreInstalledGamesFromDisk(forceRefresh = true)
            _statusBanner.value = when {
                restored > 0 -> "Restored $restored game(s) · $verified already saved"
                verified > 0 -> "All $verified saved game(s) verified on disk"
                else -> "No extracted .app bundles found in LOKO2K/games/"
            }
            refreshCacheSize()
        }
    }

    fun updateConfig(transform: (EmulatorConfigEntity) -> EmulatorConfigEntity) {
        viewModelScope.launch {
            repository.updateConfig(transform(config.value))
        }
    }

    fun startIpaInstall(uri: Uri) {
        if (_installState.value.isInstalling) return
        viewModelScope.launch {
            _installState.value = InstallUiState(
                isInstalling = true,
                progress = TransferProgress(stage = "Opening IPA stream", fraction = 0.01f)
            )
            val report = repository.installIpa(uri) { prog ->
                _installState.update { it.copy(progress = prog) }
            }
            _installState.value = InstallUiState(
                isInstalling = false,
                progress = TransferProgress(
                    stage = if (report.success) "Installation complete" else "Install failed",
                    fraction = if (report.success) 1f else null
                ),
                lastReport = report
            )
            refreshCacheSize()
        }
    }

    fun resetInstallReport() {
        _installState.value = InstallUiState()
    }

    fun startIpswImport(uri: Uri) {
        if (_ipswState.value.isScanning) return
        viewModelScope.launch {
            _ipswState.value = IpswUiState(
                isScanning = true,
                progress = TransferProgress(stage = "Opening IPSW archive stream", fraction = 0.01f)
            )
            val report = repository.importIpsw(uri) { prog ->
                _ipswState.update { it.copy(progress = prog) }
            }
            _ipswState.value = IpswUiState(
                isScanning = false,
                progress = TransferProgress(
                    stage = if (report.success) "Firmware scan complete" else "Scan failed",
                    fraction = if (report.success) 1f else null
                ),
                lastReport = report
            )
        }
    }

    fun resetIpswReport() {
        _ipswState.value = IpswUiState()
    }

    fun deleteIpswFirmware(fw: IpswFirmwareEntity) {
        viewModelScope.launch {
            repository.deleteIpswFirmware(fw)
            _statusBanner.value = "Removed iOS ${fw.iosVersion} firmware record"
        }
    }

    fun loadGameStorageBreakdown(game: InstalledGameEntity) {
        viewModelScope.launch {
            _selectedGameStorage.value = repository.computeGameStorage(game.rootPath)
        }
    }

    fun uninstallGame(game: InstalledGameEntity) {
        viewModelScope.launch {
            repository.uninstallGame(game)
            popOverlay()
            _statusBanner.value = "Uninstalled ${game.title}"
            refreshCacheSize()
        }
    }

    fun selectDataGame(gameId: String?) {
        _dataState.update { it.copy(selectedGameId = gameId, previewEntries = emptyList(), pendingUri = null) }
    }

    fun selectDataDestination(dest: GameDataDestination) {
        _dataState.update { it.copy(selectedDestination = dest) }
    }

    fun setExtractIfZip(enabled: Boolean) {
        _dataState.update { it.copy(extractIfZip = enabled) }
    }

    fun setSkipDuplicates(enabled: Boolean) {
        _dataState.update { it.copy(skipDuplicates = enabled) }
    }

    fun previewDataUri(uri: Uri, game: InstalledGameEntity) {
        viewModelScope.launch {
            _dataState.update {
                it.copy(
                    isBusy = true,
                    progress = TransferProgress(stage = "Inspecting data package", fraction = 0.02f),
                    lastImportResult = null
                )
            }
            val (name, entries) = repository.previewDataPackage(
                uri = uri,
                game = game,
                destination = _dataState.value.selectedDestination
            ) { prog ->
                _dataState.update { it.copy(progress = prog) }
            }
            _dataState.update {
                it.copy(
                    isBusy = false,
                    progress = TransferProgress(),
                    pendingUri = uri,
                    previewFileName = name,
                    previewEntries = entries
                )
            }
        }
    }

    fun cancelDataPreview() {
        _dataState.update { it.copy(pendingUri = null, previewFileName = null, previewEntries = emptyList()) }
    }

    fun commitDataImport(game: InstalledGameEntity) {
        val state = _dataState.value
        val uri = state.pendingUri ?: return
        viewModelScope.launch {
            _dataState.update {
                it.copy(
                    isBusy = true,
                    progress = TransferProgress(
                        stage = "Preparing import to ${state.selectedDestination.folderName}/",
                        fraction = 0.02f
                    )
                )
            }
            val result = repository.importDataPackage(
                uri = uri,
                game = game,
                destination = state.selectedDestination,
                extractIfZip = state.extractIfZip,
                skipDuplicates = state.skipDuplicates
            ) { prog ->
                _dataState.update { it.copy(progress = prog) }
            }
            _dataState.update {
                it.copy(
                    isBusy = false,
                    progress = TransferProgress(),
                    pendingUri = null,
                    previewFileName = null,
                    previewEntries = emptyList(),
                    lastImportResult = result
                )
            }
            refreshCacheSize()
            loadGameStorageBreakdown(game)
        }
    }

    fun verifyPackage(pkg: GameDataPackageEntity) {
        viewModelScope.launch {
            val result = repository.verifyPackageIntegrity(pkg)
            _dataState.update { it.copy(lastIntegrityResult = result) }
            repository.log(
                if (result.verifiedOk) LogLevel.INFO else LogLevel.WARN,
                "Integrity",
                "Verified ${pkg.sourceName}",
                result.message,
                pkg.gameId
            )
        }
    }

    fun openDataManagerForGame(gameId: String) {
        _dataState.update { it.copy(selectedGameId = gameId) }
        _overlayStack.value = emptyList()
        _selectedTab.value = NavigationTab.DATA
    }

    fun launchGame(game: InstalledGameEntity) {
        pushOverlay(OverlayScreen.LaunchDiagnostics(game.id))
        viewModelScope.launch {
            _launchState.value = LaunchSessionUiState(isLaunching = true, game = game)
            var waitedMs = 0
            while (com.example.nativebridge.EmulatorBridge.isNativeLoaded && waitedMs < 2500) {
                val ready = com.example.nativebridge.EmulatorBridge.isSurfaceReady
                val landscape = com.example.nativebridge.EmulatorBridge.surfaceWidth >
                    com.example.nativebridge.EmulatorBridge.surfaceHeight
                if (ready && (landscape || waitedMs >= 1000)) {
                    break
                }
                kotlinx.coroutines.delay(25)
                waitedMs += 25
            }
            val currentTelemetry = repository.getDeviceTelemetry()
            _telemetry.value = currentTelemetry
            val pkgCount = dataPackages.value.count { it.gameId == game.id }
            val outcome = repository.attemptLaunchGame(game)
            val updatedGame = game.copy(lastLaunchResult = outcome.statusLabel)
            val preflight = repository.getGamePreflightSteps(updatedGame, pkgCount, config.value, currentTelemetry)
            _launchState.value = LaunchSessionUiState(
                isLaunching = false,
                game = updatedGame,
                preflightSteps = preflight,
                outcome = outcome
            )
        }
    }

    fun getGamePreflightSteps(game: InstalledGameEntity): List<PreflightCheckItem> {
        val currentTelemetry = _telemetry.value ?: return emptyList()
        val pkgCount = dataPackages.value.count { it.gameId == game.id }
        return repository.getGamePreflightSteps(game, pkgCount, config.value, currentTelemetry)
    }

    fun getNbaTargetSteps(): List<PreflightCheckItem> {
        val currentTelemetry = _telemetry.value ?: return emptyList()
        return repository.getNbaTargetSteps(currentTelemetry)
    }

    class Factory(private val repository: EmulatorRepository) : ViewModelProvider.Factory {
        @Suppress("UNCHECKED_CAST")
        override fun <T : ViewModel> create(modelClass: Class<T>): T {
            return EmulatorViewModel(repository) as T
        }
    }
}
