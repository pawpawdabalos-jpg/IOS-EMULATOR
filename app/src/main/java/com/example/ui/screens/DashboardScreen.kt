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
import androidx.compose.material.icons.filled.GridView
import androidx.compose.material.icons.filled.Info
import androidx.compose.material.icons.filled.InstallMobile
import androidx.compose.material.icons.filled.Memory
import androidx.compose.material.icons.filled.PlayArrow
import androidx.compose.material.icons.filled.SdStorage
import androidx.compose.material.icons.filled.Speed
import androidx.compose.material.icons.filled.Terminal
import androidx.compose.material.icons.filled.Tune
import androidx.compose.material.icons.filled.VideogameAsset
import androidx.compose.material.icons.filled.Wifi
import androidx.compose.material.icons.filled.WifiOff
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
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
import com.example.ui.components.DynamicStatusPill
import com.example.ui.components.GradientPrimaryButton
import com.example.ui.components.MetricTile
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
    } ?: games.firstOrNull()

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
        contentPadding = PaddingValues(horizontal = 16.dp, vertical = 12.dp),
        verticalArrangement = Arrangement.spacedBy(14.dp)
    ) {
        // iPhone-style Top Bar with Dynamic-Island Status Pill
        item {
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .padding(vertical = 2.dp),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(10.dp)
            ) {
                Surface(
                    shape = RoundedCornerShape(12.dp),
                    color = SurfaceLevel2,
                    border = BorderStroke(0.8.dp, OutlineStrong)
                ) {
                    Image(
                        painter = painterResource(id = R.drawable.ic_loko2k_fg),
                        contentDescription = "LOKO2K",
                        modifier = Modifier
                            .size(40.dp)
                            .clip(RoundedCornerShape(12.dp)),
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
                            style = MaterialTheme.typography.headlineMedium,
                            color = TextPrimary,
                            fontWeight = FontWeight.Bold,
                            letterSpacing = (-0.4).sp
                        )
                        TextPill(
                            text = "v${BuildConfig.VERSION_NAME}",
                            accent = CyanTelemetry
                        )
                    }
                    Text(
                        text = "iOS ARM64 Emulator",
                        style = MaterialTheme.typography.labelSmall,
                        color = TextMuted
                    )
                }
                DynamicStatusPill(
                    isLive = telemetry?.nativeLibraryLoaded == true,
                    label = if (telemetry?.nativeLibraryLoaded == true) "NDK Live" else "No NDK"
                )
            }
        }

        // SpringBoard-Inspired Glass Hero Card
        item {
            Surface(
                modifier = Modifier.fillMaxWidth(),
                shape = RoundedCornerShape(24.dp),
                color = SurfaceLevel1,
                border = BorderStroke(0.9.dp, OutlineStrong.copy(alpha = 0.85f))
            ) {
                Column(modifier = Modifier.fillMaxWidth()) {
                    Box(
                        modifier = Modifier
                            .fillMaxWidth()
                            .height(152.dp)
                    ) {
                        Image(
                            painter = painterResource(id = R.drawable.img_hero_banner_1798514325214),
                            contentDescription = "LOKO2K iOS emulation hardware backdrop",
                            modifier = Modifier
                                .fillMaxWidth()
                                .height(152.dp),
                            contentScale = ContentScale.Crop
                        )
                        Box(
                            modifier = Modifier
                                .fillMaxWidth()
                                .height(152.dp)
                                .background(
                                    Brush.verticalGradient(
                                        listOf(
                                            ObsidianBg.copy(alpha = 0.25f),
                                            Color(0xFF0A1424).copy(alpha = 0.72f),
                                            SurfaceLevel1.copy(alpha = 0.99f)
                                        )
                                    )
                                )
                        )
                        StatusBadge(
                            status = if (nbaInstalled != null) CheckStatus.WARN else CheckStatus.PENDING,
                            label = if (nbaInstalled != null) "Boot Lab" else "Standby",
                            modifier = Modifier
                                .align(Alignment.TopEnd)
                                .padding(14.dp)
                        )
                        Row(
                            modifier = Modifier
                                .align(Alignment.BottomStart)
                                .padding(horizontal = 16.dp, vertical = 14.dp),
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.spacedBy(14.dp)
                        ) {
                            Surface(
                                shape = RoundedCornerShape(18.dp),
                                color = Color(0xFF141418),
                                border = BorderStroke(1.dp, Color.White.copy(alpha = 0.18f)),
                                shadowElevation = 6.dp
                            ) {
                                Box(
                                    modifier = Modifier.size(60.dp),
                                    contentAlignment = Alignment.Center
                                ) {
                                    if (targetIcon != null) {
                                        Image(
                                            bitmap = targetIcon,
                                            contentDescription = "${nbaInstalled?.title ?: "Game"} icon",
                                            modifier = Modifier
                                                .size(60.dp)
                                                .clip(RoundedCornerShape(18.dp)),
                                            contentScale = ContentScale.Crop
                                        )
                                    } else {
                                        Icon(
                                            imageVector = Icons.Filled.VideogameAsset,
                                            contentDescription = null,
                                            tint = ElectricBlueBright,
                                            modifier = Modifier.size(28.dp)
                                        )
                                    }
                                }
                            }
                            Column(verticalArrangement = Arrangement.spacedBy(2.dp)) {
                                Text(
                                    text = if (nbaInstalled != null) "AUTO-SAVED IN LIBRARY" else "READY TO IMPORT",
                                    style = MaterialTheme.typography.labelSmall,
                                    color = CyanTelemetry,
                                    letterSpacing = 0.6.sp
                                )
                                Text(
                                    text = nbaInstalled?.title ?: "NBA 2K26 Arcade Edition",
                                    style = MaterialTheme.typography.headlineMedium,
                                    color = TextPrimary,
                                    maxLines = 1,
                                    overflow = TextOverflow.Ellipsis
                                )
                                if (nbaInstalled != null) {
                                    Text(
                                        text = "v${nbaInstalled.version} · ${StorageLayout.formatBytes(nbaInstalled.totalSizeBytes)}",
                                        style = MaterialTheme.typography.bodySmall,
                                        color = TextSecondary,
                                        maxLines = 1
                                    )
                                }
                            }
                        }
                    }

                    Column(
                        modifier = Modifier
                            .background(Brush.verticalGradient(listOf(SurfaceLevel1, SurfaceLevel2)))
                            .padding(horizontal = 16.dp, vertical = 14.dp),
                        verticalArrangement = Arrangement.spacedBy(12.dp)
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
                                color = ElectricBlueBright,
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis
                            )
                        }

                        Row(horizontalArrangement = Arrangement.spacedBy(10.dp)) {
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
                                    .clip(RoundedCornerShape(14.dp))
                                    .clickable {
                                        if (nbaInstalled != null) onOpenOverlay(OverlayScreen.GameDetail(nbaInstalled.id))
                                        else onOpenOverlay(OverlayScreen.InstallIpa)
                                    }
                                    .testTag(if (games.isNotEmpty()) "dashboard_install_ipa_button" else "dashboard_launch_button"),
                                color = SurfaceLevel3,
                                shape = RoundedCornerShape(14.dp),
                                border = BorderStroke(0.8.dp, OutlineStrong)
                            ) {
                                Row(
                                    horizontalArrangement = Arrangement.Center,
                                    verticalAlignment = Alignment.CenterVertically
                                ) {
                                    Icon(
                                        imageVector = if (nbaInstalled != null) Icons.Filled.Build else Icons.Filled.Info,
                                        contentDescription = null,
                                        tint = ElectricBlueBright,
                                        modifier = Modifier.size(16.dp)
                                    )
                                    Spacer(Modifier.width(6.dp))
                                    Text(
                                        text = if (nbaInstalled != null) "Inspect" else "Import",
                                        style = MaterialTheme.typography.labelLarge,
                                        color = TextPrimary,
                                        fontWeight = FontWeight.SemiBold,
                                        maxLines = 1
                                    )
                                }
                            }
                        }
                    }
                }
            }
        }

        // Control-Center 2x2 Frosted Telemetry Grid
        item {
            Column(verticalArrangement = Arrangement.spacedBy(10.dp)) {
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(10.dp)
                ) {
                    MetricTile(
                        label = "CPU / ABI",
                        value = if (telemetry?.isArm64Device == true) "ARM64" else (telemetry?.supportedAbis?.firstOrNull() ?: "—"),
                        subtext = telemetry?.let { "${it.cpuCoreCount} cores · Android ${it.androidVersion}" } ?: "—",
                        icon = Icons.Filled.Memory,
                        accent = ElectricBlueBright,
                        modifier = Modifier.weight(1f)
                    )
                    MetricTile(
                        label = "Graphics",
                        value = if (telemetry?.vulkanSupported == true) "Vulkan" else "Missing",
                        subtext = telemetry?.vulkanVersionString ?: "Probing…",
                        icon = Icons.Filled.Speed,
                        accent = if (telemetry?.vulkanSupported == true) StatusPass else StatusFail,
                        modifier = Modifier.weight(1f)
                    )
                }
                Row(
                    modifier = Modifier.fillMaxWidth(),
                    horizontalArrangement = Arrangement.spacedBy(10.dp)
                ) {
                    MetricTile(
                        label = "Storage Free",
                        value = telemetry?.let { StorageLayout.formatBytes(it.availableStorageBytes) } ?: "—",
                        subtext = "${games.size} saved app(s)",
                        icon = Icons.Filled.SdStorage,
                        accent = CyanTelemetry,
                        modifier = Modifier.weight(1f)
                    )
                    MetricTile(
                        label = "Memory Free",
                        value = telemetry?.let { StorageLayout.formatBytes(it.availableRamBytes) } ?: "—",
                        subtext = telemetry?.let { "of ${StorageLayout.formatBytes(it.totalRamBytes)}" } ?: "—",
                        icon = Icons.Filled.Memory,
                        accent = StatusWarn,
                        modifier = Modifier.weight(1f)
                    )
                }
            }
        }

        // Authentic iPhone Settings-Style Grouped Inset Section
        item {
            Text(
                text = "EMULATOR & TOOLS",
                style = MaterialTheme.typography.labelSmall,
                color = TextMuted,
                letterSpacing = 0.8.sp,
                modifier = Modifier.padding(start = 12.dp, top = 2.dp)
            )
        }

        item {
            Surface(
                modifier = Modifier.fillMaxWidth(),
                shape = RoundedCornerShape(20.dp),
                color = Color.Transparent,
                border = BorderStroke(0.8.dp, OutlineSubtle)
            ) {
                Column(
                    modifier = Modifier
                        .fillMaxWidth()
                        .background(SurfaceLevel2)
                ) {
                    ToolRowItem(
                        title = "Install IPA Archive",
                        subtitle = "Direct staging · auto-saved in library",
                        icon = Icons.Filled.InstallMobile,
                        iconTint = Color(0xFF0A84FF),
                        testTag = "tile_install_ipa",
                        onClick = { onOpenOverlay(OverlayScreen.InstallIpa) }
                    )
                    HorizontalDivider(thickness = 0.6.dp, color = OutlineSubtle, modifier = Modifier.padding(start = 58.dp))
                    ToolRowItem(
                        title = "App Library",
                        subtitle = "Auto-restored bundles & launch audits",
                        icon = Icons.Filled.GridView,
                        iconTint = Color(0xFF5856D6),
                        trailingText = "${games.size}",
                        testTag = "tile_installed_games",
                        onClick = { onNavigateTab(NavigationTab.LIBRARY) }
                    )
                    HorizontalDivider(thickness = 0.6.dp, color = OutlineSubtle, modifier = Modifier.padding(start = 58.dp))
                    ToolRowItem(
                        title = "Data Manager",
                        subtitle = "Fast ZIP import & inline SHA-256 check",
                        icon = Icons.Filled.FolderZip,
                        iconTint = Color(0xFF32ADE6),
                        testTag = "tile_data_manager",
                        onClick = { onNavigateTab(NavigationTab.DATA) }
                    )
                    HorizontalDivider(thickness = 0.6.dp, color = OutlineSubtle, modifier = Modifier.padding(start = 58.dp))
                    ToolRowItem(
                        title = "Diagnostic Logs",
                        subtitle = "Runtime traces, traps, and alerts",
                        icon = Icons.Filled.Terminal,
                        iconTint = Color(0xFF30D158),
                        trailingText = "$logCount",
                        testTag = "tile_emulator_logs",
                        onClick = { onNavigateTab(NavigationTab.LOGS) }
                    )
                    HorizontalDivider(thickness = 0.6.dp, color = OutlineSubtle, modifier = Modifier.padding(start = 58.dp))
                    val liveNet = telemetry?.networkStatus
                    val netSubtitle = when {
                        networkMode == NetworkMode.OFFLINE -> "Local only · network disabled"
                        networkMode == NetworkMode.WIFI_ONLY && liveNet?.isWifi == true -> "Wi-Fi connected"
                        networkMode == NetworkMode.WIFI_ONLY -> "Waiting for Wi-Fi"
                        liveNet?.isConnected == true -> "Allowed · ${liveNet.transportLabel}"
                        else -> "Allowed · disconnected"
                    }
                    ToolRowItem(
                        title = "Network & Wi-Fi",
                        subtitle = netSubtitle,
                        icon = if (networkMode == NetworkMode.OFFLINE) Icons.Filled.WifiOff else Icons.Filled.Wifi,
                        iconTint = if (networkMode == NetworkMode.OFFLINE) Color(0xFF636366) else Color(0xFF0A84FF),
                        trailingText = networkMode.shortLabel,
                        testTag = "tile_network_mode",
                        onClick = { onNavigateTab(NavigationTab.SETTINGS) }
                    )
                    HorizontalDivider(thickness = 0.6.dp, color = OutlineSubtle, modifier = Modifier.padding(start = 58.dp))
                    ToolRowItem(
                        title = "Graphics & CPU",
                        subtitle = "Threads, memory arena & cache",
                        icon = Icons.Filled.Tune,
                        iconTint = Color(0xFFFF9F0A),
                        testTag = "tile_graphics_cpu",
                        onClick = { onNavigateTab(NavigationTab.SETTINGS) }
                    )
                    HorizontalDivider(thickness = 0.6.dp, color = OutlineSubtle, modifier = Modifier.padding(start = 58.dp))
                    ToolRowItem(
                        title = "System Information",
                        subtitle = "Live hardware, Vulkan & JNI probe",
                        icon = Icons.Filled.Info,
                        iconTint = Color(0xFF64D2FF),
                        testTag = "tile_system_info",
                        onClick = { onOpenOverlay(OverlayScreen.SystemInfo) }
                    )
                    HorizontalDivider(thickness = 0.6.dp, color = OutlineSubtle, modifier = Modifier.padding(start = 58.dp))
                    ToolRowItem(
                        title = "Native Engine Status",
                        subtitle = "C++17 NDK modules & compatibility",
                        icon = Icons.Filled.Build,
                        iconTint = Color(0xFFFF453A),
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
                            "Native NDK compilation runs on GitHub Actions (main). C++17 source is in app/src/main/cpp/.",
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
