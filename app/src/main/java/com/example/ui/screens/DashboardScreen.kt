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
import androidx.compose.runtime.remember
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Brush
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.res.painterResource
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.example.BuildConfig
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
import com.example.ui.components.TextPill
import com.example.ui.components.ToolRowItem
import com.example.ui.theme.CyanTelemetry
import com.example.ui.theme.ElectricBlue
import com.example.ui.theme.ElectricBlueBright
import com.example.ui.theme.ObsidianBg
import com.example.ui.theme.OutlineStrong
import com.example.ui.theme.OutlineSubtle
import com.example.ui.theme.StatusFail
import com.example.ui.theme.StatusPass
import com.example.ui.theme.StatusWarn
import com.example.ui.theme.SurfaceLevel1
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
    val targetIcon = remember(nbaInstalled?.iconPath) {
        nbaInstalled?.iconPath?.let { path ->
            try {
                android.graphics.BitmapFactory.decodeFile(path)?.asImageBitmap()
            } catch (_: Exception) {
                null
            }
        }
    }

    LazyColumn(
        modifier = modifier,
        contentPadding = PaddingValues(horizontal = 16.dp, vertical = 14.dp),
        verticalArrangement = Arrangement.spacedBy(14.dp)
    ) {
        // Badass Console Rig Header Bar
        item {
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .padding(vertical = 2.dp),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(11.dp)
            ) {
                Surface(
                    shape = RoundedCornerShape(9.dp),
                    color = SurfaceLevel2,
                    border = BorderStroke(1.dp, ElectricBlue.copy(alpha = 0.65f))
                ) {
                    Image(
                        painter = painterResource(id = R.drawable.ic_loko2k_fg),
                        contentDescription = "LOKO2K",
                        modifier = Modifier
                            .size(40.dp)
                            .clip(RoundedCornerShape(9.dp)),
                        contentScale = ContentScale.Crop
                    )
                }
                Column(modifier = Modifier.weight(1f)) {
                    Row(
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(7.dp)
                    ) {
                        Text(
                            text = "LOKO2K",
                            style = MaterialTheme.typography.headlineLarge,
                            color = TextPrimary,
                            fontWeight = FontWeight.Bold,
                            letterSpacing = 1.2.sp
                        )
                        TextPill(
                            text = "v${BuildConfig.VERSION_NAME}",
                            accent = CyanTelemetry
                        )
                    }
                    Text(
                        text = "ARM64 · METAL → VULKAN RIG",
                        style = MaterialTheme.typography.labelSmall,
                        color = TextMuted,
                        letterSpacing = 0.8.sp
                    )
                }
                StatusBadge(
                    status = if (telemetry?.nativeLibraryLoaded == true) CheckStatus.PASS else CheckStatus.FAIL,
                    label = if (telemetry?.nativeLibraryLoaded == true) "NDK LIVE" else "NO NDK"
                )
            }
        }

        // Hero Silicon Target Card
        item {
            Surface(
                modifier = Modifier.fillMaxWidth(),
                shape = RoundedCornerShape(12.dp),
                color = SurfaceLevel1,
                border = BorderStroke(1.dp, OutlineStrong)
            ) {
                Column(modifier = Modifier.fillMaxWidth()) {
                    // Glowing amber-to-cyan top edge accent strip
                    Box(
                        modifier = Modifier
                            .fillMaxWidth()
                            .height(2.5.dp)
                            .background(
                                Brush.horizontalGradient(
                                    listOf(ElectricBlue, ElectricBlueBright, CyanTelemetry)
                                )
                            )
                    )
                    Box(
                        modifier = Modifier
                            .fillMaxWidth()
                            .height(148.dp)
                    ) {
                        Image(
                            painter = painterResource(id = R.drawable.img_hero_banner_1798514325214),
                            contentDescription = "LOKO2K silicon hardware engine visual",
                            modifier = Modifier
                                .fillMaxWidth()
                                .height(148.dp),
                            contentScale = ContentScale.Crop
                        )
                        Box(
                            modifier = Modifier
                                .fillMaxWidth()
                                .height(148.dp)
                                .background(
                                    Brush.verticalGradient(
                                        listOf(
                                            ObsidianBg.copy(alpha = 0.18f),
                                            ObsidianBg.copy(alpha = 0.65f),
                                            SurfaceLevel1.copy(alpha = 0.98f)
                                        )
                                    )
                                )
                        )
                        // Top-right honest status badge overlay
                        StatusBadge(
                            status = if (nbaInstalled != null) CheckStatus.WARN else CheckStatus.PENDING,
                            label = if (nbaInstalled != null) "BOOT LAB" else "STANDBY",
                            modifier = Modifier
                                .align(Alignment.TopEnd)
                                .padding(12.dp)
                        )
                        Row(
                            modifier = Modifier
                                .align(Alignment.BottomStart)
                                .padding(horizontal = 14.dp, vertical = 12.dp),
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.spacedBy(12.dp)
                        ) {
                            if (targetIcon != null) {
                                Surface(
                                    shape = RoundedCornerShape(12.dp),
                                    border = BorderStroke(1.5.dp, ElectricBlueBright.copy(alpha = 0.7f)),
                                    color = ObsidianBg
                                ) {
                                    Image(
                                        bitmap = targetIcon,
                                        contentDescription = "${nbaInstalled?.title ?: "Game"} icon",
                                        modifier = Modifier
                                            .size(52.dp)
                                            .clip(RoundedCornerShape(12.dp)),
                                        contentScale = ContentScale.Crop
                                    )
                                }
                            }
                            Column(verticalArrangement = Arrangement.spacedBy(2.dp)) {
                                Text(
                                    text = if (nbaInstalled != null) "ACTIVE TARGET // ARM64" else "PRIMARY TARGET",
                                    style = MaterialTheme.typography.labelSmall,
                                    color = ElectricBlueBright,
                                    letterSpacing = 1.0.sp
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
                        modifier = Modifier
                            .background(Brush.verticalGradient(listOf(SurfaceLevel1, SurfaceLevel2)))
                            .padding(14.dp),
                        verticalArrangement = Arrangement.spacedBy(11.dp)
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
                                text = "$passed PASS · $blocked BLOCKED · $pending PENDING",
                                style = MaterialTheme.typography.labelSmall,
                                color = TextSecondary
                            )
                            Text(
                                text = (nbaInstalled?.installStatus ?: "Not imported").uppercase(),
                                style = MaterialTheme.typography.labelSmall,
                                color = CyanTelemetry,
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
                                modifier = Modifier.weight(1.1f),
                                testTag = if (games.isNotEmpty()) "dashboard_launch_button" else "dashboard_install_ipa_button"
                            )
                            Surface(
                                modifier = Modifier
                                    .weight(0.9f)
                                    .height(48.dp)
                                    .clip(RoundedCornerShape(8.dp))
                                    .clickable {
                                        if (nbaInstalled != null) onOpenOverlay(OverlayScreen.GameDetail(nbaInstalled.id))
                                        else onOpenOverlay(OverlayScreen.InstallIpa)
                                    }
                                    .testTag(if (games.isNotEmpty()) "dashboard_install_ipa_button" else "dashboard_launch_button"),
                                color = SurfaceLevel3,
                                shape = RoundedCornerShape(8.dp),
                                border = BorderStroke(1.dp, CyanTelemetry.copy(alpha = 0.45f))
                            ) {
                                Row(
                                    horizontalArrangement = Arrangement.Center,
                                    verticalAlignment = Alignment.CenterVertically
                                ) {
                                    Icon(
                                        imageVector = if (nbaInstalled != null) Icons.Filled.Build else Icons.Filled.Info,
                                        contentDescription = null,
                                        tint = CyanTelemetry,
                                        modifier = Modifier.size(16.dp)
                                    )
                                    Spacer(Modifier.width(6.dp))
                                    Text(
                                        text = if (nbaInstalled != null) "INSPECT" else "IMPORT",
                                        style = MaterialTheme.typography.labelLarge,
                                        color = TextPrimary,
                                        letterSpacing = 0.6.sp,
                                        maxLines = 1
                                    )
                                }
                            }
                        }
                    }
                }
            }
        }

        // Unified Hardware Telemetry Spec Matrix
        item {
            Surface(
                modifier = Modifier.fillMaxWidth(),
                shape = RoundedCornerShape(10.dp),
                color = Color.Transparent,
                border = BorderStroke(1.dp, OutlineStrong)
            ) {
                Column(
                    modifier = Modifier
                        .fillMaxWidth()
                        .background(Brush.linearGradient(listOf(SurfaceLevel2, SurfaceLevel1)))
                ) {
                    Row(modifier = Modifier.fillMaxWidth()) {
                        SpecCell(
                            label = "CPU / ABI",
                            value = if (telemetry?.isArm64Device == true) "ARM64" else (telemetry?.supportedAbis?.firstOrNull() ?: "—"),
                            detail = telemetry?.let { "${it.cpuCoreCount} cores · Android ${it.androidVersion}" } ?: "—",
                            labelColor = ElectricBlueBright,
                            valueColor = TextPrimary,
                            modifier = Modifier.weight(1f)
                        )
                        VerticalDivider(modifier = Modifier.height(72.dp), thickness = 1.dp, color = OutlineSubtle)
                        SpecCell(
                            label = "GRAPHICS",
                            value = if (telemetry?.vulkanSupported == true) "VULKAN" else "MISSING",
                            detail = telemetry?.vulkanVersionString ?: "Probing…",
                            labelColor = CyanTelemetry,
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
                            labelColor = CyanTelemetry,
                            valueColor = TextPrimary,
                            modifier = Modifier.weight(1f)
                        )
                        VerticalDivider(modifier = Modifier.height(72.dp), thickness = 1.dp, color = OutlineSubtle)
                        SpecCell(
                            label = "MEMORY FREE",
                            value = telemetry?.let { StorageLayout.formatBytes(it.availableRamBytes) } ?: "—",
                            detail = telemetry?.let { "of ${StorageLayout.formatBytes(it.totalRamBytes)}" } ?: "—",
                            labelColor = ElectricBlueBright,
                            valueColor = TextPrimary,
                            modifier = Modifier.weight(1f)
                        )
                    }
                }
            }
        }

        // Command Rack Header
        item {
            Row(
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(8.dp),
                modifier = Modifier.padding(start = 2.dp, top = 2.dp)
            ) {
                Box(
                    modifier = Modifier
                        .size(width = 14.dp, height = 2.dp)
                        .background(ElectricBlueBright)
                )
                Text(
                    text = "SYSTEM & COMMAND RACK",
                    style = MaterialTheme.typography.labelSmall,
                    color = TextSecondary,
                    letterSpacing = 1.1.sp
                )
            }
        }

        item {
            Surface(
                modifier = Modifier.fillMaxWidth(),
                shape = RoundedCornerShape(10.dp),
                color = Color.Transparent,
                border = BorderStroke(1.dp, OutlineSubtle)
            ) {
                Column(
                    modifier = Modifier
                        .fillMaxWidth()
                        .background(Brush.verticalGradient(listOf(SurfaceLevel2, SurfaceLevel1)))
                ) {
                    ToolRowItem(
                        title = "Install IPA Archive",
                        subtitle = "Fast direct staging · O(1) commit & Mach-O audit",
                        icon = Icons.Filled.InstallMobile,
                        iconTint = ElectricBlueBright,
                        testTag = "tile_install_ipa",
                        onClick = { onOpenOverlay(OverlayScreen.InstallIpa) }
                    )
                    HorizontalDivider(thickness = 1.dp, color = OutlineSubtle, modifier = Modifier.padding(start = 62.dp))
                    ToolRowItem(
                        title = "Installed Games",
                        subtitle = "Manage bundles, audits, and launch tests",
                        icon = Icons.Filled.SportsBasketball,
                        iconTint = ElectricBlue,
                        trailingText = "${games.size}",
                        testTag = "tile_installed_games",
                        onClick = { onNavigateTab(NavigationTab.LIBRARY) }
                    )
                    HorizontalDivider(thickness = 1.dp, color = OutlineSubtle, modifier = Modifier.padding(start = 62.dp))
                    ToolRowItem(
                        title = "Data Manager",
                        subtitle = "High-speed ZIP import & inline SHA-256 verify",
                        icon = Icons.Filled.FolderZip,
                        iconTint = CyanTelemetry,
                        testTag = "tile_data_manager",
                        onClick = { onNavigateTab(NavigationTab.DATA) }
                    )
                    HorizontalDivider(thickness = 1.dp, color = OutlineSubtle, modifier = Modifier.padding(start = 62.dp))
                    ToolRowItem(
                        title = "Emulator Logs",
                        subtitle = "Runtime traces, traps, and diagnostics",
                        icon = Icons.Filled.Terminal,
                        iconTint = StatusPass,
                        trailingText = "$logCount",
                        testTag = "tile_emulator_logs",
                        onClick = { onNavigateTab(NavigationTab.LOGS) }
                    )
                    HorizontalDivider(thickness = 1.dp, color = OutlineSubtle, modifier = Modifier.padding(start = 62.dp))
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
                    HorizontalDivider(thickness = 1.dp, color = OutlineSubtle, modifier = Modifier.padding(start = 62.dp))
                    ToolRowItem(
                        title = "Graphics & CPU Settings",
                        subtitle = "Threads, memory arena, renderer, cache",
                        icon = Icons.Filled.Tune,
                        iconTint = ElectricBlueBright,
                        testTag = "tile_graphics_cpu",
                        onClick = { onNavigateTab(NavigationTab.SETTINGS) }
                    )
                    HorizontalDivider(thickness = 1.dp, color = OutlineSubtle, modifier = Modifier.padding(start = 62.dp))
                    ToolRowItem(
                        title = "System Information",
                        subtitle = "Live hardware, Vulkan, and JNI probe",
                        icon = Icons.Filled.Info,
                        iconTint = CyanTelemetry,
                        testTag = "tile_system_info",
                        onClick = { onOpenOverlay(OverlayScreen.SystemInfo) }
                    )
                    HorizontalDivider(thickness = 1.dp, color = OutlineSubtle, modifier = Modifier.padding(start = 62.dp))
                    ToolRowItem(
                        title = "Native Engine Architecture",
                        subtitle = "C++17 NDK modules & compatibility status",
                        icon = Icons.Filled.Build,
                        iconTint = StatusWarn,
                        testTag = "tile_native_engine",
                        onClick = { onOpenOverlay(OverlayScreen.NativeArchitectureDocs) }
                    )
                }
            }
        }

        if (telemetry?.nativeLibraryLoaded == false) {
            item {
                TelemetryCard(borderColor = StatusWarn.copy(alpha = 0.55f)) {
                    Column(verticalArrangement = Arrangement.spacedBy(4.dp)) {
                        Text(
                            "libloko2k_engine.so not bundled",
                            style = MaterialTheme.typography.titleSmall,
                            color = StatusWarn
                        )
                        Text(
                            "NDK/CMake compilation runs outside this container (GitHub Actions main). C++17 source lives in app/src/main/cpp/.",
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
    labelColor: Color,
    valueColor: Color,
    modifier: Modifier = Modifier
) {
    Column(
        modifier = modifier.padding(horizontal = 14.dp, vertical = 12.dp),
        verticalArrangement = Arrangement.spacedBy(2.dp)
    ) {
        Text(
            text = label,
            style = MaterialTheme.typography.labelSmall,
            color = labelColor,
            letterSpacing = 0.7.sp,
            maxLines = 1
        )
        Text(
            text = value,
            style = MaterialTheme.typography.titleLarge,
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
