package com.example.ui

import androidx.compose.animation.AnimatedContent
import androidx.compose.animation.core.tween
import androidx.compose.animation.fadeIn
import androidx.compose.animation.fadeOut
import androidx.compose.animation.togetherWith
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.WindowInsets
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.navigationBars
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.safeDrawing
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.layout.windowInsetsPadding
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.FolderZip
import androidx.compose.material.icons.filled.GridView
import androidx.compose.material.icons.filled.Home
import androidx.compose.material.icons.filled.Settings
import androidx.compose.material.icons.filled.Terminal
import androidx.compose.material.icons.outlined.FolderZip
import androidx.compose.material.icons.outlined.GridView
import androidx.compose.material.icons.outlined.Home
import androidx.compose.material.icons.outlined.Settings
import androidx.compose.material.icons.outlined.Terminal
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.NavigationRail
import androidx.compose.material3.NavigationRailItem
import androidx.compose.material3.NavigationRailItemDefaults
import androidx.compose.material3.Scaffold
import androidx.compose.material3.SnackbarHost
import androidx.compose.material3.SnackbarHostState
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.VerticalDivider
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.remember
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Brush
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import com.example.core.model.NavigationTab
import com.example.core.model.NetworkMode
import com.example.core.model.OverlayScreen
import com.example.ui.screens.DashboardScreen
import com.example.ui.screens.DataManagerScreen
import com.example.ui.screens.FullscreenLaunchViewport
import com.example.ui.screens.GameDetailOverlayScreen
import com.example.ui.screens.InstallIpaOverlayScreen
import com.example.ui.screens.IpswImportScreen
import com.example.ui.screens.LaunchDiagnosticsOverlayScreen
import com.example.ui.screens.LibraryScreen
import com.example.ui.screens.LogsScreen
import com.example.ui.screens.NativeArchitectureOverlayScreen
import com.example.ui.screens.SettingsScreen
import com.example.ui.screens.SystemInfoOverlayScreen
import com.example.ui.theme.ElectricBlue
import com.example.ui.theme.ElectricBlueBright
import com.example.ui.theme.ObsidianBg
import com.example.ui.theme.OutlineStrong
import com.example.ui.theme.OutlineSubtle
import com.example.ui.theme.SurfaceLevel1
import com.example.ui.theme.TextMuted

@Composable
fun Loko2kRootApp(viewModel: EmulatorViewModel) {
    val games by viewModel.installedGames.collectAsStateWithLifecycle()
    val packages by viewModel.dataPackages.collectAsStateWithLifecycle()
    val logs by viewModel.diagnosticLogs.collectAsStateWithLifecycle()
    val config by viewModel.config.collectAsStateWithLifecycle()
    val selectedTab by viewModel.selectedTab.collectAsStateWithLifecycle()
    val overlayStack by viewModel.overlayStack.collectAsStateWithLifecycle()
    val telemetry by viewModel.telemetry.collectAsStateWithLifecycle()
    val cacheBytes by viewModel.cacheBytes.collectAsStateWithLifecycle()
    val installState by viewModel.installState.collectAsStateWithLifecycle()
    val ipswState by viewModel.ipswState.collectAsStateWithLifecycle()
    val ipswFirmwares by viewModel.ipswFirmwares.collectAsStateWithLifecycle()
    val dataState by viewModel.dataState.collectAsStateWithLifecycle()
    val launchState by viewModel.launchState.collectAsStateWithLifecycle()
    val gameStorage by viewModel.selectedGameStorage.collectAsStateWithLifecycle()
    val banner by viewModel.statusBanner.collectAsStateWithLifecycle()

    val snackbarHostState = remember { SnackbarHostState() }
    LaunchedEffect(banner) {
        banner?.let {
            snackbarHostState.showSnackbar(it)
            viewModel.clearBanner()
        }
    }

    val currentOverlay = overlayStack.lastOrNull()
    val nbaSteps = remember(telemetry) { viewModel.getNbaTargetSteps() }
    val activeNetworkMode = remember(config.networkMode) { NetworkMode.fromStored(config.networkMode) }
    val isFullscreenLaunch = currentOverlay is OverlayScreen.LaunchDiagnostics && launchState.isLaunching

    if (isFullscreenLaunch) {
        FullscreenLaunchViewport(
            gameTitle = launchState.game?.title ?: "LOKO2K",
            onClose = viewModel::popOverlay
        )
        return
    }

    BoxWithConstraints(modifier = Modifier.fillMaxSize()) {
        val useRail = maxWidth >= 600.dp

        Scaffold(
            containerColor = ObsidianBg,
            contentWindowInsets = WindowInsets.safeDrawing,
            snackbarHost = { SnackbarHost(snackbarHostState) },
            bottomBar = {
                if (!useRail && currentOverlay == null) {
                    IphoneFloatingDock(
                        selectedTab = selectedTab,
                        onSelectTab = viewModel::selectTab
                    )
                }
            }
        ) { innerPadding ->
            Row(
                modifier = Modifier
                    .fillMaxSize()
                    .padding(innerPadding)
            ) {
                if (useRail && currentOverlay == null) {
                    NavigationRail(containerColor = SurfaceLevel1) {
                        NavigationTab.entries.forEach { tab ->
                            val selected = tab == selectedTab
                            NavigationRailItem(
                                selected = selected,
                                onClick = { viewModel.selectTab(tab) },
                                icon = {
                                    Icon(
                                        imageVector = tabIcon(tab, selected),
                                        contentDescription = tab.label
                                    )
                                },
                                label = { Text(tab.label, maxLines = 1) },
                                colors = NavigationRailItemDefaults.colors(
                                    selectedIconColor = ElectricBlueBright,
                                    selectedTextColor = ElectricBlueBright,
                                    indicatorColor = ElectricBlue.copy(alpha = 0.20f),
                                    unselectedIconColor = TextMuted,
                                    unselectedTextColor = TextMuted
                                )
                            )
                        }
                    }
                    VerticalDivider(
                        thickness = 0.8.dp,
                        color = OutlineSubtle
                    )
                }

                Box(
                    modifier = Modifier.fillMaxSize(),
                    contentAlignment = Alignment.TopCenter
                ) {
                    val contentModifier = Modifier
                        .fillMaxSize()
                        .widthIn(max = 840.dp)

                    AnimatedContent(
                        targetState = currentOverlay,
                        transitionSpec = { fadeIn(tween(180)) togetherWith fadeOut(tween(140)) },
                        label = "overlay_transition"
                    ) { overlay ->
                        when (overlay) {
                            null -> {
                                when (selectedTab) {
                                    NavigationTab.DASHBOARD -> DashboardScreen(
                                        games = games,
                                        telemetry = telemetry,
                                        nbaSteps = nbaSteps,
                                        logCount = logs.size,
                                        networkMode = activeNetworkMode,
                                        onNavigateTab = viewModel::selectTab,
                                        onOpenOverlay = viewModel::pushOverlay,
                                        onLaunchGame = viewModel::launchGame,
                                        modifier = contentModifier
                                    )
                                    NavigationTab.LIBRARY -> LibraryScreen(
                                        games = games,
                                        onInstallClick = { viewModel.pushOverlay(OverlayScreen.InstallIpa) },
                                        onRescanClick = viewModel::rescanInstalledGames,
                                        onManageData = { game -> viewModel.openDataManagerForGame(game.id) },
                                        onOpenSettings = { game ->
                                            viewModel.loadGameStorageBreakdown(game)
                                            viewModel.pushOverlay(OverlayScreen.GameDetail(game.id))
                                        },
                                        onPlayGame = viewModel::launchGame,
                                        onUninstallGame = viewModel::uninstallGame,
                                        modifier = contentModifier
                                    )
                                    NavigationTab.DATA -> DataManagerScreen(
                                        games = games,
                                        packages = packages,
                                        state = dataState,
                                        onSelectGame = viewModel::selectDataGame,
                                        onSelectDestination = viewModel::selectDataDestination,
                                        onToggleExtractZip = viewModel::setExtractIfZip,
                                        onToggleSkipDuplicates = viewModel::setSkipDuplicates,
                                        onPreviewUri = viewModel::previewDataUri,
                                        onCommitImport = viewModel::commitDataImport,
                                        onCancelPreview = viewModel::cancelDataPreview,
                                        onVerifyPackage = viewModel::verifyPackage,
                                        onInstallIpaClick = { viewModel.pushOverlay(OverlayScreen.InstallIpa) },
                                        modifier = contentModifier
                                    )
                                    NavigationTab.LOGS -> LogsScreen(
                                        logs = logs,
                                        onClearLogs = viewModel::clearLogs,
                                        modifier = contentModifier
                                    )
                                    NavigationTab.SETTINGS -> SettingsScreen(
                                        config = config,
                                        networkStatus = telemetry?.networkStatus,
                                        cacheBytes = cacheBytes,
                                        storageRootPath = viewModel.repository.storageLayout.rootDir.absolutePath,
                                        onUpdateConfig = viewModel::updateConfig,
                                        onRefreshNetwork = viewModel::refreshTelemetry,
                                        onClearCaches = viewModel::clearAllCaches,
                                        onOpenOverlay = viewModel::pushOverlay,
                                        modifier = contentModifier
                                    )
                                }
                            }
                            OverlayScreen.InstallIpa -> Box(contentModifier) {
                                InstallIpaOverlayScreen(
                                    state = installState,
                                    onPickIpa = viewModel::startIpaInstall,
                                    onReset = viewModel::resetInstallReport,
                                    onOpenGameDetail = { id ->
                                        games.firstOrNull { it.id == id }?.let(viewModel::loadGameStorageBreakdown)
                                        viewModel.popOverlay()
                                        viewModel.pushOverlay(OverlayScreen.GameDetail(id))
                                    },
                                    onBack = viewModel::popOverlay
                                )
                            }
                            OverlayScreen.ImportIpsw -> Box(contentModifier) {
                                IpswImportScreen(
                                    state = ipswState,
                                    firmwares = ipswFirmwares,
                                    onPickIpsw = viewModel::startIpswImport,
                                    onReset = viewModel::resetIpswReport,
                                    onDeleteFirmware = viewModel::deleteIpswFirmware,
                                    onBack = viewModel::popOverlay
                                )
                            }
                            is OverlayScreen.GameDetail -> {
                                val target = games.firstOrNull { it.id == overlay.gameId }
                                if (target != null) {
                                    LaunchedEffect(target.id) {
                                        viewModel.loadGameStorageBreakdown(target)
                                    }
                                    val preflight = remember(target, telemetry, packages.size, config) {
                                        viewModel.getGamePreflightSteps(target)
                                    }
                                    Box(contentModifier) {
                                        GameDetailOverlayScreen(
                                            game = target,
                                            storage = gameStorage,
                                            preflightSteps = preflight,
                                            onManageData = { viewModel.openDataManagerForGame(target.id) },
                                            onPlay = { viewModel.launchGame(target) },
                                            onBack = viewModel::popOverlay
                                        )
                                    }
                                } else {
                                    LaunchedEffect(Unit) { viewModel.popOverlay() }
                                }
                            }
                            is OverlayScreen.LaunchDiagnostics -> Box(contentModifier) {
                                LaunchDiagnosticsOverlayScreen(
                                    state = launchState,
                                    onOpenNativeDocs = { viewModel.pushOverlay(OverlayScreen.NativeArchitectureDocs) },
                                    onRerunLaunch = { launchState.game?.let(viewModel::launchGame) },
                                    onBack = viewModel::popOverlay
                                )
                            }
                            OverlayScreen.SystemInfo -> Box(contentModifier) {
                                SystemInfoOverlayScreen(
                                    telemetry = telemetry,
                                    networkMode = activeNetworkMode,
                                    onRefresh = viewModel::refreshTelemetry,
                                    onBack = viewModel::popOverlay
                                )
                            }
                            OverlayScreen.NativeArchitectureDocs -> Box(contentModifier) {
                                NativeArchitectureOverlayScreen(onBack = viewModel::popOverlay)
                            }
                        }
                    }
                }
            }
        }
    }
}

/**
 * Floating iPhone-style frosted capsule Dock respecting Android navigation bar insets.
 */
@Composable
private fun IphoneFloatingDock(
    selectedTab: NavigationTab,
    onSelectTab: (NavigationTab) -> Unit
) {
    Box(
        modifier = Modifier
            .fillMaxWidth()
            .background(
                Brush.verticalGradient(
                    listOf(Color.Transparent, ObsidianBg.copy(alpha = 0.92f))
                )
            )
            .windowInsetsPadding(WindowInsets.navigationBars)
            .padding(horizontal = 14.dp, vertical = 10.dp),
        contentAlignment = Alignment.Center
    ) {
        Surface(
            modifier = Modifier
                .fillMaxWidth()
                .widthIn(max = 520.dp),
            shape = RoundedCornerShape(30.dp),
            color = Color(0xEB18181F),
            border = BorderStroke(0.9.dp, OutlineStrong.copy(alpha = 0.72f)),
            shadowElevation = 12.dp
        ) {
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .padding(horizontal = 6.dp, vertical = 5.dp),
                horizontalArrangement = Arrangement.SpaceEvenly,
                verticalAlignment = Alignment.CenterVertically
            ) {
                NavigationTab.entries.forEach { tab ->
                    val selected = tab == selectedTab
                    Box(
                        modifier = Modifier
                            .weight(1f)
                            .heightIn(min = 50.dp)
                            .clip(CircleShape)
                            .background(
                                if (selected) ElectricBlue.copy(alpha = 0.22f) else Color.Transparent
                            )
                            .clickable { onSelectTab(tab) }
                            .testTag("nav_${tab.name.lowercase()}"),
                        contentAlignment = Alignment.Center
                    ) {
                        Column(
                            horizontalAlignment = Alignment.CenterHorizontally,
                            verticalArrangement = Arrangement.spacedBy(2.dp),
                            modifier = Modifier.padding(horizontal = 4.dp, vertical = 4.dp)
                        ) {
                            Icon(
                                imageVector = tabIcon(tab, selected),
                                contentDescription = tab.label,
                                tint = if (selected) ElectricBlueBright else TextMuted,
                                modifier = Modifier.size(21.dp)
                            )
                            Text(
                                text = tab.label,
                                style = MaterialTheme.typography.labelSmall.copy(
                                    fontSize = 10.sp,
                                    letterSpacing = 0.sp
                                ),
                                color = if (selected) ElectricBlueBright else TextMuted,
                                fontWeight = if (selected) FontWeight.SemiBold else FontWeight.Medium,
                                maxLines = 1,
                                softWrap = false,
                                overflow = TextOverflow.Ellipsis
                            )
                        }
                    }
                }
            }
        }
    }
}

private fun tabIcon(tab: NavigationTab, selected: Boolean): ImageVector = when (tab) {
    NavigationTab.DASHBOARD -> if (selected) Icons.Filled.Home else Icons.Outlined.Home
    NavigationTab.LIBRARY -> if (selected) Icons.Filled.GridView else Icons.Outlined.GridView
    NavigationTab.DATA -> if (selected) Icons.Filled.FolderZip else Icons.Outlined.FolderZip
    NavigationTab.LOGS -> if (selected) Icons.Filled.Terminal else Icons.Outlined.Terminal
    NavigationTab.SETTINGS -> if (selected) Icons.Filled.Settings else Icons.Outlined.Settings
}
