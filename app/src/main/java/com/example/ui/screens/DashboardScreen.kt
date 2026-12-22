package com.example.ui.screens

import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.Image
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.Build
import androidx.compose.material.icons.filled.FolderZip
import androidx.compose.material.icons.filled.Info
import androidx.compose.material.icons.filled.InstallMobile
import androidx.compose.material.icons.filled.Layers
import androidx.compose.material.icons.filled.PlayArrow
import androidx.compose.material.icons.filled.SportsBasketball
import androidx.compose.material.icons.filled.Terminal
import androidx.compose.material.icons.filled.Tune
import androidx.compose.material.icons.filled.Wifi
import androidx.compose.material.icons.filled.WifiOff
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.VerticalDivider
import androidx.compose.runtime.Composable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Brush
import androidx.compose.ui.graphics.ColorFilter
import androidx.compose.ui.graphics.ColorMatrix
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.res.painterResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import com.example.R
import com.example.core.model.CheckStatus
import com.example.core.model.DeviceTelemetry
import com.example.core.model.NavigationTab
import com.example.core.model.NetworkMode
import com.example.core.model.OverlayScreen
import com.example.core.model.PreflightCheckItem
import com.example.core.storage.StorageLayout
import com.example.data.local.InstalledGameEntity
import com.example.ui.components.GradientPrimaryButton
import com.example.ui.components.SegmentedReadinessBar
import com.example.ui.components.StatusBadge
import com.example.ui.components.TelemetryCard
import com.example.ui.components.ToolRowItem
import com.example.ui.theme.CyanTelemetry
import com.example.ui.theme.ElectricBlueBright
import com.example.ui.theme.ObsidianBg
import com.example.ui.theme.OutlineStrong
import com.example.ui.theme.OutlineSubtle
import com.example.ui.theme.StatusFail
import com.example.ui.theme.StatusPass
import com.example.ui.theme.StatusWarn
import com.example.ui.theme.SurfaceLevel2
import com.example.ui.theme.SurfaceLevel3
import com.example.ui.theme.TextMuted
import com.example.ui.theme.TextPrimary
import com.example.ui.theme.TextSecondary

@Composable
fun DashboardScreen(
    games: List<InstalledGameEntity>,
    telemetry: DeviceTelemetry?,
    nbaSteps: List<PreflightCheckItem>,
    logCount: Int,
    networkMode: NetworkMode = NetworkMode.OFFLINE,
    onNavigateTab: (NavigationTab) -> Unit,
    onOpenOverlay: (OverlayScreen) -> Unit,
    onLaunchGame: (InstalledGameEntity) -> Unit,
    modifier: Modifier = Modifier
) {
    val nbaInstalled = games.firstOrNull {
        it.title.contains("2K", ignoreCase = true) || it.bundleId.contains("2k", ignoreCase = true)
    }
    val mutedBannerFilter = ColorFilter.colorMatrix(
        ColorMatrix().apply { setToSaturation(0.25f) }
    )

    LazyColumn(
        modifier = modifier,
        contentPadding = PaddingValues(horizontal = 16.dp, vertical = 14.dp),
        verticalArrangement = Arrangement.spacedBy(14.dp)
    ) {
        // Clean Handheld Console Header Bar
        item {
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .padding(vertical = 2.dp),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(10.dp)
            ) {
                Image(
                    painter = painterResource(id = R.drawable.ic_loko2k_fg),
                    contentDescription = "LOKO2K",
                    modifier = Modifier
                        .size(34.dp)
                        .clip(RoundedCornerShape(7.dp)),
                    contentScale = ContentScale.Crop
                )
                Column(modifier = Modifier.weight(1f)) {
                    Text(
                        text = "LOKO2K",
                        style = MaterialTheme.typography.headlineMedium,
                        color = TextPrimary,
                        fontWeight = FontWeight.Bold
                    )
                    Text(
                        text = "iOS ARM64 Runtime Workbench",
                        style = MaterialTheme.typography.bodySmall,
                        color = TextMuted
                    )
                }
                StatusBadge(
                    status = if (telemetry?.nativeLibraryLoaded == true) CheckStatus.PASS else CheckStatus.FAIL,
                    label = if (telemetry?.nativeLibraryLoaded == true) "NDK LIVE" else "NO NDK"
                )
            }
        }

        // Primary Target Card (matte editorial card + 12-segment readiness bar)
        item {
            Surface(
                modifier = Modifier.fillMaxWidth(),
                shape = RoundedCornerShape(10.dp),
                color = SurfaceLevel2,
                border = BorderStroke(1.dp, OutlineStrong)
            ) {
                Column(modifier = Modifier.fillMaxWidth()) {
                    Box(
                        modifier = Modifier
                            .fillMaxWidth()
                            .height(112.dp)
                    ) {
                        Image(
                            painter = painterResource(id = R.drawable.img_nba_target_banner),
                            contentDescription = "Target environment",
                            modifier = Modifier.fillMaxWidth().height(112.dp),
                            contentScale = ContentScale.Crop,
                            colorFilter = mutedBannerFilter
                        )
                        Box(
                            modifier = Modifier
                                .fillMaxWidth()
                                .height(112.dp)
                                .background(
                                    Brush.verticalGradient(
                                        listOf(
                                            ObsidianBg.copy(alpha = 0.25f),
                                            SurfaceLevel2.copy(alpha = 0.94f)
                                        )
                                    )
                                )
                        )
                        val targetIcon = androidx.compose.runtime.remember(nbaInstalled?.iconPath) {
                            nbaInstalled?.iconPath?.let { path ->
                                try {
                                    android.graphics.BitmapFactory.decodeFile(path)?.asImageBitmap()
                                } catch (_: Exception) {
                                    null
                                }
                            }
                        }
                        Row(
                            modifier = Modifier
                                .align(Alignment.BottomStart)
                                .padding(horizontal = 14.dp, vertical = 12.dp),
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.spacedBy(12.dp)
                        ) {
                            if (targetIcon != null) {
                                Image(
                                    bitmap = targetIcon,
                                    contentDescription = "${nbaInstalled?.title ?: "Game"} icon",
                                    modifier = Modifier
                                        .size(48.dp)
                                        .clip(RoundedCornerShape(10.dp)),
                                    contentScale = ContentScale.Crop
                                )
                            }
                            Column(verticalArrangement = Arrangement.spacedBy(2.dp)) {
                                Text(
                                    text = if (nbaInstalled != null) "INSTALLED TARGET" else "PRIMARY TARGET",
                                    style = MaterialTheme.typography.labelSmall,
                                    color = ElectricBlueBright
                                )
                                Text(
                                    text = nbaInstalled?.title ?: "NBA 2K26 Arcade Edition",
                                    style = MaterialTheme.typography.headlineMedium,
                                    color = TextPrimary,
                                    maxLines = 1,
                                    overflow = TextOverflow.Ellipsis
                                )
                            }
                        }
                    }

                    Column(
                        modifier = Modifier.padding(14.dp),
                        verticalArrangement = Arrangement.spacedBy(10.dp)
                    ) {
                        val passed = nbaSteps.count { it.status == CheckStatus.PASS }
                        val blocked = nbaSteps.count { it.status == CheckStatus.BLOCKED || it.status == CheckStatus.FAIL }
                        val pending = nbaSteps.count { it.status == CheckStatus.PENDING }

                        if (nbaSteps.isNotEmpty()) {
                            SegmentedReadinessBar(steps = nbaSteps)
                        }
                        Row(
                            modifier = Modifier.fillMaxWidth(),
                            horizontalArrangement = Arrangement.SpaceBetween,
                            verticalAlignment = Alignment.CenterVertically
                        ) {
                            Text(
                                text = "$passed pass · $blocked blocked · $pending pending",
                                style = MaterialTheme.typography.labelSmall,
                                color = TextSecondary
                            )
                            Text(
                                text = nbaInstalled?.installStatus ?: "Not imported",
                                style = MaterialTheme.typography.labelSmall,
                                color = TextMuted,
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis
                            )
                        }

                        Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                            GradientPrimaryButton(
                                text = if (games.isNotEmpty()) "Launch" else "Install IPA",
                                icon = if (games.isNotEmpty()) Icons.Filled.PlayArrow else Icons.Filled.InstallMobile,
                                onClick = {
                                    val first = games.firstOrNull()
                                    if (first != null) onLaunchGame(first)
                                    else onOpenOverlay(OverlayScreen.InstallIpa)
                                },
                                modifier = Modifier.weight(1f),
                                testTag = if (games.isNotEmpty()) "dashboard_launch_button" else "dashboard_install_ipa_button"
                            )
                            Surface(
                                modifier = Modifier
                                    .weight(0.85f)
                                    .height(48.dp)
                                    .clip(RoundedCornerShape(8.dp))
                                    .clickable {
                                        if (nbaInstalled != null) onOpenOverlay(OverlayScreen.GameDetail(nbaInstalled.id))
                                        else onOpenOverlay(OverlayScreen.InstallIpa)
                                    }
                                    .testTag(if (games.isNotEmpty()) "dashboard_install_ipa_button" else "dashboard_launch_button"),
                                color = SurfaceLevel3,
                                shape = RoundedCornerShape(8.dp),
                                border = BorderStroke(1.dp, OutlineStrong)
                            ) {
                                Row(
                                    horizontalArrangement = Arrangement.Center,
                                    verticalAlignment = Alignment.CenterVertically
                                ) {
                                    Icon(
                                        imageVector = if (nbaInstalled != null) Icons.Filled.Build else Icons.Filled.Info,
                                        contentDescription = null,
                                        tint = TextSecondary,
                                        modifier = Modifier.size(16.dp)
                                    )
                                    Spacer(Modifier.width(6.dp))
                                    Text(
                                        text = if (nbaInstalled != null) "Inspect" else "Import",
                                        style = MaterialTheme.typography.labelLarge,
                                        color = TextPrimary,
                                        maxLines = 1
                                    )
                                }
                            }
                        }
                    }
                }
            }
        }

        // Unified Hardware Telemetry Spec Grid (1 crisp bordered panel, no floating rainbow tiles)
        item {
            Surface(
                modifier = Modifier.fillMaxWidth(),
                shape = RoundedCornerShape(10.dp),
                color = SurfaceLevel2,
                border = BorderStroke(1.dp, OutlineSubtle)
            ) {
                Column(modifier = Modifier.fillMaxWidth()) {
                    Row(modifier = Modifier.fillMaxWidth()) {
                        SpecCell(
                            label = "CPU / ABI",
                            value = if (telemetry?.isArm64Device == true) "ARM64" else (telemetry?.supportedAbis?.firstOrNull() ?: "—"),
                            detail = telemetry?.let { "${it.cpuCoreCount} cores · Android ${it.androidVersion}" } ?: "—",
                            valueColor = TextPrimary,
                            modifier = Modifier.weight(1f)
                        )
                        VerticalDivider(modifier = Modifier.height(68.dp), thickness = 1.dp, color = OutlineSubtle)
                        SpecCell(
                            label = "GRAPHICS",
                            value = if (telemetry?.vulkanSupported == true) "Vulkan" else "Missing",
                            detail = telemetry?.vulkanVersionString ?: "Probing…",
                            valueColor = if (telemetry?.vulkanSupported == true) StatusPass else StatusFail,
                            modifier = Modifier.weight(1f)
                        )
                    }
                    HorizontalDivider(thickness = 1.dp, color = OutlineSubtle)
                    Row(modifier = Modifier.fillMaxWidth()) {
                        SpecCell(
                            label = "STORAGE FREE",
                            value = telemetry?.let { StorageLayout.formatBytes(it.availableStorageBytes) } ?: "—",
                            detail = "${games.size} installed game(s)",
                            valueColor = TextPrimary,
                            modifier = Modifier.weight(1f)
                        )
                        VerticalDivider(modifier = Modifier.height(68.dp), thickness = 1.dp, color = OutlineSubtle)
                        SpecCell(
                            label = "MEMORY FREE",
                            value = telemetry?.let { StorageLayout.formatBytes(it.availableRamBytes) } ?: "—",
                            detail = telemetry?.let { "of ${StorageLayout.formatBytes(it.totalRamBytes)}" } ?: "—",
                            valueColor = TextPrimary,
                            modifier = Modifier.weight(1f)
                        )
                    }
                }
            }
        }

        // Grouped Console Menu (clean Dolphin/PPSSPP-style list with hairline dividers)
        item {
            Text(
                text = "SYSTEM & TOOLS",
                style = MaterialTheme.typography.labelSmall,
                color = TextMuted,
                modifier = Modifier.padding(start = 2.dp, top = 2.dp)
            )
        }

        item {
            Surface(
                modifier = Modifier.fillMaxWidth(),
                shape = RoundedCornerShape(10.dp),
                color = SurfaceLevel2,
                border = BorderStroke(1.dp, OutlineSubtle)
            ) {
                Column(modifier = Modifier.fillMaxWidth()) {
                    ToolRowItem(
                        title = "Install IPA Archive",
                        subtitle = "Extract Payload/*.app and audit Mach-O",
                        icon = Icons.Filled.InstallMobile,
                        iconTint = ElectricBlueBright,
                        testTag = "tile_install_ipa",
                        onClick = { onOpenOverlay(OverlayScreen.InstallIpa) }
                    )
                    HorizontalDivider(thickness = 1.dp, color = OutlineSubtle, modifier = Modifier.padding(start = 60.dp))
                    ToolRowItem(
                        title = "Installed Games",
                        subtitle = "Manage bundles, audits, and launch tests",
                        icon = Icons.Filled.SportsBasketball,
                        trailingText = "${games.size}",
                        testTag = "tile_installed_games",
                        onClick = { onNavigateTab(NavigationTab.LIBRARY) }
                    )
                    HorizontalDivider(thickness = 1.dp, color = OutlineSubtle, modifier = Modifier.padding(start = 60.dp))
                    ToolRowItem(
                        title = "Data Manager",
                        subtitle = "Import ZIP packs and game resources",
                        icon = Icons.Filled.FolderZip,
                        testTag = "tile_data_manager",
                        onClick = { onNavigateTab(NavigationTab.DATA) }
                    )
                    HorizontalDivider(thickness = 1.dp, color = OutlineSubtle, modifier = Modifier.padding(start = 60.dp))
                    ToolRowItem(
                        title = "IPSW Firmware Inspector",
                        subtitle = "Stream BuildManifest.plist without extracting DMGs",
                        icon = Icons.Filled.Layers,
                        iconTint = CyanTelemetry,
                        testTag = "tile_import_ipsw",
                        onClick = { onOpenOverlay(OverlayScreen.ImportIpsw) }
                    )
                    HorizontalDivider(thickness = 1.dp, color = OutlineSubtle, modifier = Modifier.padding(start = 60.dp))
                    ToolRowItem(
                        title = "Emulator Logs",
                        subtitle = "Runtime traces, traps, and diagnostics",
                        icon = Icons.Filled.Terminal,
                        trailingText = "$logCount",
                        testTag = "tile_emulator_logs",
                        onClick = { onNavigateTab(NavigationTab.LOGS) }
                    )
                    HorizontalDivider(thickness = 1.dp, color = OutlineSubtle, modifier = Modifier.padding(start = 60.dp))
                    val liveNet = telemetry?.networkStatus
                    val netSubtitle = when {
                        networkMode == NetworkMode.OFFLINE -> "Strict local mode · network disabled"
                        networkMode == NetworkMode.WIFI_ONLY && liveNet?.isWifi == true -> "Wi-Fi connected (${liveNet.transportLabel})"
                        networkMode == NetworkMode.WIFI_ONLY -> "Waiting for Android Wi-Fi"
                        liveNet?.isConnected == true -> "Allowed · ${liveNet.transportLabel} active"
                        else -> "Allowed · no active connection"
                    }
                    ToolRowItem(
                        title = "Network / Wi-Fi Mode",
                        subtitle = netSubtitle,
                        icon = if (networkMode == NetworkMode.OFFLINE) Icons.Filled.WifiOff else Icons.Filled.Wifi,
                        iconTint = if (networkMode == NetworkMode.OFFLINE) TextMuted else CyanTelemetry,
                        trailingText = networkMode.shortLabel,
                        testTag = "tile_network_mode",
                        onClick = { onNavigateTab(NavigationTab.SETTINGS) }
                    )
                    HorizontalDivider(thickness = 1.dp, color = OutlineSubtle, modifier = Modifier.padding(start = 60.dp))
                    ToolRowItem(
                        title = "Graphics & CPU Settings",
                        subtitle = "Threads, memory arena, renderer, cache",
                        icon = Icons.Filled.Tune,
                        testTag = "tile_graphics_cpu",
                        onClick = { onNavigateTab(NavigationTab.SETTINGS) }
                    )
                    HorizontalDivider(thickness = 1.dp, color = OutlineSubtle, modifier = Modifier.padding(start = 60.dp))
                    ToolRowItem(
                        title = "System Information",
                        subtitle = "Live hardware, Vulkan, and JNI probe",
                        icon = Icons.Filled.Info,
                        testTag = "tile_system_info",
                        onClick = { onOpenOverlay(OverlayScreen.SystemInfo) }
                    )
                    HorizontalDivider(thickness = 1.dp, color = OutlineSubtle, modifier = Modifier.padding(start = 60.dp))
                    ToolRowItem(
                        title = "Native Engine Architecture",
                        subtitle = "C++17 NDK modules & compatibility status",
                        icon = Icons.Filled.Build,
                        testTag = "tile_native_engine",
                        onClick = { onOpenOverlay(OverlayScreen.NativeArchitectureDocs) }
                    )
                }
            }
        }

        if (telemetry?.nativeLibraryLoaded == false) {
            item {
                TelemetryCard(borderColor = StatusWarn.copy(alpha = 0.45f)) {
                    Column(verticalArrangement = Arrangement.spacedBy(4.dp)) {
                        Text(
                            "libloko2k_engine.so not bundled",
                            style = MaterialTheme.typography.titleSmall,
                            color = StatusWarn
                        )
                        Text(
                            "NDK/CMake compilation runs outside this container. C++17 source lives in app/src/main/cpp/.",
                            style = MaterialTheme.typography.bodySmall,
                            color = TextSecondary
                        )
                    }
                }
            }
        }

        item { Spacer(Modifier.height(10.dp)) }
    }
}

@Composable
private fun SpecCell(
    label: String,
    value: String,
    detail: String,
    valueColor: androidx.compose.ui.graphics.Color,
    modifier: Modifier = Modifier
) {
    Column(
        modifier = modifier.padding(horizontal = 14.dp, vertical = 10.dp),
        verticalArrangement = Arrangement.spacedBy(2.dp)
    ) {
        Text(
            text = label,
            style = MaterialTheme.typography.labelSmall,
            color = TextMuted,
            maxLines = 1
        )
        Text(
            text = value,
            style = MaterialTheme.typography.titleMedium,
            color = valueColor,
            maxLines = 1,
            overflow = TextOverflow.Ellipsis
        )
        Text(
            text = detail,
            style = MaterialTheme.typography.labelSmall,
            color = TextSecondary,
            maxLines = 1,
            overflow = TextOverflow.Ellipsis
        )
    }
}
