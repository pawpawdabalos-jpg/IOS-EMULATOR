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
import androidx.compose.foundation.layout.fillMaxSize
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
import androidx.compose.material.icons.filled.Gamepad
import androidx.compose.material.icons.filled.GraphicEq
import androidx.compose.material.icons.filled.Info
import androidx.compose.material.icons.filled.InstallMobile
import androidx.compose.material.icons.filled.Layers
import androidx.compose.material.icons.filled.Memory
import androidx.compose.material.icons.filled.PlayArrow
import androidx.compose.material.icons.filled.SportsBasketball
import androidx.compose.material.icons.filled.Storage
import androidx.compose.material.icons.filled.Terminal
import androidx.compose.material.icons.filled.Tune
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Brush
import androidx.compose.ui.graphics.Color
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
import com.example.core.model.OverlayScreen
import com.example.core.model.PreflightCheckItem
import com.example.core.storage.StorageLayout
import com.example.data.local.InstalledGameEntity
import com.example.ui.components.GradientPrimaryButton
import com.example.ui.components.MetricTile
import com.example.ui.components.QuickActionTile
import com.example.ui.components.SectionHeader
import com.example.ui.components.StatusBadge
import com.example.ui.components.TelemetryCard
import com.example.ui.components.TextPill
import com.example.ui.theme.CyanTelemetry
import com.example.ui.theme.ElectricBlue
import com.example.ui.theme.ElectricBlueBright
import com.example.ui.theme.ObsidianBg
import com.example.ui.theme.OutlineSubtle
import com.example.ui.theme.RoyalViolet
import com.example.ui.theme.RoyalVioletBright
import com.example.ui.theme.StatusFail
import com.example.ui.theme.StatusPass
import com.example.ui.theme.StatusWarn
import com.example.ui.theme.SurfaceLevel2
import com.example.ui.theme.TextMuted
import com.example.ui.theme.TextPrimary
import com.example.ui.theme.TextSecondary

@Composable
fun DashboardScreen(
    games: List<InstalledGameEntity>,
    telemetry: DeviceTelemetry?,
    nbaSteps: List<PreflightCheckItem>,
    logCount: Int,
    onNavigateTab: (NavigationTab) -> Unit,
    onOpenOverlay: (OverlayScreen) -> Unit,
    onLaunchGame: (InstalledGameEntity) -> Unit,
    modifier: Modifier = Modifier
) {
    LazyColumn(
        modifier = modifier.fillMaxSize(),
        contentPadding = PaddingValues(horizontal = 16.dp, vertical = 14.dp),
        verticalArrangement = Arrangement.spacedBy(14.dp)
    ) {
        // Hero Banner
        item {
            Surface(
                modifier = Modifier.fillMaxWidth(),
                shape = RoundedCornerShape(20.dp),
                border = BorderStroke(1.dp, ElectricBlue.copy(alpha = 0.35f)),
                color = SurfaceLevel2
            ) {
                Box(modifier = Modifier.fillMaxWidth()) {
                    Image(
                        painter = painterResource(id = R.drawable.img_hero_dashboard),
                        contentDescription = "LOKO2K ARM64 emulator banner",
                        modifier = Modifier
                            .fillMaxWidth()
                            .height(216.dp),
                        contentScale = ContentScale.Crop
                    )
                    Box(
                        modifier = Modifier
                            .fillMaxWidth()
                            .height(216.dp)
                            .background(
                                Brush.verticalGradient(
                                    listOf(
                                        ObsidianBg.copy(alpha = 0.30f),
                                        ObsidianBg.copy(alpha = 0.78f),
                                        ObsidianBg.copy(alpha = 0.96f)
                                    )
                                )
                            )
                    )
                    Column(
                        modifier = Modifier
                            .fillMaxWidth()
                            .padding(18.dp),
                        verticalArrangement = Arrangement.spacedBy(8.dp)
                    ) {
                        Row(
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.spacedBy(8.dp)
                        ) {
                            Image(
                                painter = painterResource(id = R.drawable.ic_loko2k_fg),
                                contentDescription = "LOKO2K Logo",
                                modifier = Modifier
                                    .size(34.dp)
                                    .clip(RoundedCornerShape(8.dp)),
                                contentScale = ContentScale.Crop
                            )
                            TextPill(text = "ARM64 • VULKAN • NDK", accent = ElectricBlueBright)
                            Spacer(Modifier.weight(1f))
                            StatusBadge(
                                status = if (telemetry?.nativeLibraryLoaded == true) CheckStatus.PASS else CheckStatus.FAIL,
                                label = if (telemetry?.nativeLibraryLoaded == true) "NDK LIVE" else "NDK ABSENT"
                            )
                        }
                        Spacer(Modifier.height(10.dp))
                        Text(
                            text = "LOKO2K iOS EMULATOR",
                            style = MaterialTheme.typography.displaySmall,
                            color = TextPrimary
                        )
                        Text(
                            text = "Android ARM64 shell, genuine IPA/Mach-O inspector, isolated data manager, and native C++17 NDK engine architecture.",
                            style = MaterialTheme.typography.bodyMedium,
                            color = TextSecondary,
                            maxLines = 2,
                            overflow = TextOverflow.Ellipsis
                        )
                        Spacer(Modifier.height(4.dp))
                        Row(horizontalArrangement = Arrangement.spacedBy(10.dp)) {
                            GradientPrimaryButton(
                                text = "Install IPA",
                                icon = Icons.Filled.InstallMobile,
                                onClick = { onOpenOverlay(OverlayScreen.InstallIpa) },
                                modifier = Modifier.weight(1f),
                                testTag = "dashboard_install_ipa_button"
                            )
                            Surface(
                                modifier = Modifier
                                    .height(48.dp)
                                    .clip(RoundedCornerShape(12.dp))
                                    .clickable {
                                        val first = games.firstOrNull()
                                        if (first != null) onLaunchGame(first)
                                        else onOpenOverlay(OverlayScreen.NativeArchitectureDocs)
                                    }
                                    .testTag("dashboard_launch_button"),
                                color = ObsidianBg.copy(alpha = 0.72f),
                                shape = RoundedCornerShape(12.dp),
                                border = BorderStroke(1.dp, RoyalViolet.copy(alpha = 0.55f))
                            ) {
                                Row(
                                    modifier = Modifier.padding(horizontal = 14.dp),
                                    verticalAlignment = Alignment.CenterVertically,
                                    horizontalArrangement = Arrangement.spacedBy(6.dp)
                                ) {
                                    Icon(
                                        imageVector = if (games.isNotEmpty()) Icons.Filled.PlayArrow else Icons.Filled.Build,
                                        contentDescription = null,
                                        tint = RoyalVioletBright,
                                        modifier = Modifier.size(18.dp)
                                    )
                                    Text(
                                        text = if (games.isNotEmpty()) "Launch" else "Engine Docs",
                                        style = MaterialTheme.typography.labelLarge,
                                        color = TextPrimary,
                                        maxLines = 1,
                                        softWrap = false
                                    )
                                }
                            }
                        }
                    }
                }
            }
        }

        // Hardware Telemetry Strip (Real Android values)
        item {
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(10.dp)
            ) {
                MetricTile(
                    label = "ARCH / OS",
                    value = if (telemetry?.isArm64Device == true) "ARM64" else (telemetry?.supportedAbis?.firstOrNull() ?: "—"),
                    subtext = "Android ${telemetry?.androidVersion ?: "—"}",
                    icon = Icons.Filled.Memory,
                    accent = ElectricBlueBright,
                    modifier = Modifier.weight(1f)
                )
                MetricTile(
                    label = "GRAPHICS",
                    value = if (telemetry?.vulkanSupported == true) "Vulkan" else "Missing",
                    subtext = telemetry?.vulkanVersionString ?: "Probing…",
                    icon = Icons.Filled.Layers,
                    accent = if (telemetry?.vulkanSupported == true) RoyalVioletBright else StatusFail,
                    modifier = Modifier.weight(1f)
                )
            }
        }

        item {
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(10.dp)
            ) {
                MetricTile(
                    label = "FREE STORAGE",
                    value = telemetry?.let { StorageLayout.formatBytes(it.availableStorageBytes) } ?: "—",
                    subtext = "${games.size} installed title(s)",
                    icon = Icons.Filled.Storage,
                    accent = CyanTelemetry,
                    modifier = Modifier.weight(1f)
                )
                MetricTile(
                    label = "RAM AVAIL",
                    value = telemetry?.let { StorageLayout.formatBytes(it.availableRamBytes) } ?: "—",
                    subtext = telemetry?.let { "${it.cpuCoreCount} CPU cores" } ?: "—",
                    icon = Icons.Filled.GraphicEq,
                    accent = StatusPass,
                    modifier = Modifier.weight(1f)
                )
            }
        }

        // Primary Target: NBA 2K26 Arcade Edition Card
        item {
            val nbaInstalled = games.firstOrNull {
                it.title.contains("2K", ignoreCase = true) || it.bundleId.contains("2k", ignoreCase = true)
            }
            Surface(
                modifier = Modifier.fillMaxWidth(),
                shape = RoundedCornerShape(18.dp),
                color = SurfaceLevel2,
                border = BorderStroke(1.dp, RoyalViolet.copy(alpha = 0.4f))
            ) {
                Column(modifier = Modifier.fillMaxWidth()) {
                    Box(
                        modifier = Modifier
                            .fillMaxWidth()
                            .height(126.dp)
                    ) {
                        Image(
                            painter = painterResource(id = R.drawable.img_nba_target_banner),
                            contentDescription = "NBA 2K26 Arcade Edition target environment",
                            modifier = Modifier.fillMaxSize(),
                            contentScale = ContentScale.Crop
                        )
                        Box(
                            modifier = Modifier
                                .fillMaxSize()
                                .background(
                                    Brush.horizontalGradient(
                                        listOf(
                                            ObsidianBg.copy(alpha = 0.92f),
                                            ObsidianBg.copy(alpha = 0.55f),
                                            ObsidianBg.copy(alpha = 0.30f)
                                        )
                                    )
                                )
                        )
                        Column(
                            modifier = Modifier
                                .align(Alignment.CenterStart)
                                .padding(16.dp),
                            verticalArrangement = Arrangement.spacedBy(4.dp)
                        ) {
                            Row(
                                verticalAlignment = Alignment.CenterVertically,
                                horizontalArrangement = Arrangement.spacedBy(6.dp)
                            ) {
                                Icon(
                                    Icons.Filled.SportsBasketball,
                                    contentDescription = null,
                                    tint = RoyalVioletBright,
                                    modifier = Modifier.size(16.dp)
                                )
                                Text(
                                    "PRIMARY TARGET APPLICATION",
                                    style = MaterialTheme.typography.labelSmall,
                                    color = RoyalVioletBright
                                )
                            }
                            Text(
                                "NBA 2K26 Arcade Edition",
                                style = MaterialTheme.typography.headlineMedium,
                                color = TextPrimary
                            )
                            Text(
                                if (nbaInstalled != null) {
                                    "Imported: ${nbaInstalled.bundleId} • ${nbaInstalled.installStatus}"
                                } else {
                                    "Not imported • 12-step native verification pipeline ready"
                                },
                                style = MaterialTheme.typography.bodySmall,
                                color = TextSecondary
                            )
                        }
                    }

                    // Compact step status summary
                    Column(
                        modifier = Modifier.padding(14.dp),
                        verticalArrangement = Arrangement.spacedBy(8.dp)
                    ) {
                        val passed = nbaSteps.count { it.status == CheckStatus.PASS }
                        val blocked = nbaSteps.count { it.status == CheckStatus.BLOCKED || it.status == CheckStatus.FAIL }
                        val pending = nbaSteps.count { it.status == CheckStatus.PENDING }
                        Row(
                            modifier = Modifier.fillMaxWidth(),
                            horizontalArrangement = Arrangement.spacedBy(8.dp)
                        ) {
                            StatusBadge(CheckStatus.PASS, "$passed PASS")
                            StatusBadge(CheckStatus.BLOCKED, "$blocked BLOCK/FAIL")
                            StatusBadge(CheckStatus.PENDING, "$pending PENDING")
                        }
                        Text(
                            text = "Honest status: commercial iOS execution requires a compiled ARM64 NDK engine, decrypted Mach-O binary, Apple framework shims, and Metal→Vulkan AIR translation.",
                            style = MaterialTheme.typography.bodySmall,
                            color = TextMuted
                        )
                        Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                            Surface(
                                modifier = Modifier
                                    .weight(1f)
                                    .height(48.dp)
                                    .clip(RoundedCornerShape(10.dp))
                                    .clickable {
                                        if (nbaInstalled != null) onOpenOverlay(OverlayScreen.GameDetail(nbaInstalled.id))
                                        else onOpenOverlay(OverlayScreen.InstallIpa)
                                    },
                                color = ElectricBlue.copy(alpha = 0.16f),
                                shape = RoundedCornerShape(10.dp),
                                border = BorderStroke(1.dp, ElectricBlue.copy(alpha = 0.45f))
                            ) {
                                Box(contentAlignment = Alignment.Center) {
                                    Text(
                                        text = if (nbaInstalled != null) "View 12-Step Audit" else "Import IPA",
                                        style = MaterialTheme.typography.labelLarge,
                                        color = ElectricBlueBright,
                                        maxLines = 1
                                    )
                                }
                            }
                            Surface(
                                modifier = Modifier
                                    .weight(1f)
                                    .height(48.dp)
                                    .clip(RoundedCornerShape(10.dp))
                                    .clickable { onOpenOverlay(OverlayScreen.ControllerLab) },
                                color = RoyalViolet.copy(alpha = 0.16f),
                                shape = RoundedCornerShape(10.dp),
                                border = BorderStroke(1.dp, RoyalViolet.copy(alpha = 0.45f))
                            ) {
                                Box(contentAlignment = Alignment.Center) {
                                    Text(
                                        text = "2K Controls",
                                        style = MaterialTheme.typography.labelLarge,
                                        color = RoyalVioletBright,
                                        maxLines = 1
                                    )
                                }
                            }
                        }
                    }
                }
            }
        }

        // Control Deck Grid (all requested dashboard modules)
        item {
            SectionHeader(
                title = "Emulator Modules",
                subtitle = "Real file management, binary auditing & hardware diagnostics"
            )
        }

        item {
            Column(verticalArrangement = Arrangement.spacedBy(10.dp)) {
                Row(horizontalArrangement = Arrangement.spacedBy(10.dp)) {
                    QuickActionTile(
                        title = "Installed Games",
                        subtitle = "${games.size} registered",
                        icon = Icons.Filled.SportsBasketball,
                        accent = ElectricBlueBright,
                        testTag = "tile_installed_games",
                        onClick = { onNavigateTab(NavigationTab.LIBRARY) },
                        modifier = Modifier.weight(1f)
                    )
                    QuickActionTile(
                        title = "Install IPA",
                        subtitle = "Extract & audit",
                        icon = Icons.Filled.InstallMobile,
                        accent = RoyalVioletBright,
                        testTag = "tile_install_ipa",
                        onClick = { onOpenOverlay(OverlayScreen.InstallIpa) },
                        modifier = Modifier.weight(1f)
                    )
                }
                Row(horizontalArrangement = Arrangement.spacedBy(10.dp)) {
                    QuickActionTile(
                        title = "Data Manager",
                        subtitle = "ZIP / resources",
                        icon = Icons.Filled.FolderZip,
                        accent = CyanTelemetry,
                        testTag = "tile_data_manager",
                        onClick = { onNavigateTab(NavigationTab.DATA) },
                        modifier = Modifier.weight(1f)
                    )
                    QuickActionTile(
                        title = "Graphics & CPU",
                        subtitle = "Vulkan / threads",
                        icon = Icons.Filled.Tune,
                        accent = ElectricBlue,
                        testTag = "tile_graphics_cpu",
                        onClick = { onNavigateTab(NavigationTab.SETTINGS) },
                        modifier = Modifier.weight(1f)
                    )
                }
                Row(horizontalArrangement = Arrangement.spacedBy(10.dp)) {
                    QuickActionTile(
                        title = "Emulator Logs",
                        subtitle = "$logCount events",
                        icon = Icons.Filled.Terminal,
                        accent = StatusWarn,
                        testTag = "tile_emulator_logs",
                        onClick = { onNavigateTab(NavigationTab.LOGS) },
                        modifier = Modifier.weight(1f)
                    )
                    QuickActionTile(
                        title = "System Info",
                        subtitle = "Hardware & JNI",
                        icon = Icons.Filled.Info,
                        accent = StatusPass,
                        testTag = "tile_system_info",
                        onClick = { onOpenOverlay(OverlayScreen.SystemInfo) },
                        modifier = Modifier.weight(1f)
                    )
                }
                Row(horizontalArrangement = Arrangement.spacedBy(10.dp)) {
                    QuickActionTile(
                        title = "Controller Lab",
                        subtitle = "2K layout & BT",
                        icon = Icons.Filled.Gamepad,
                        accent = RoyalVioletBright,
                        testTag = "tile_controller_lab",
                        onClick = { onOpenOverlay(OverlayScreen.ControllerLab) },
                        modifier = Modifier.weight(1f)
                    )
                    QuickActionTile(
                        title = "Native Engine",
                        subtitle = "C++17 NDK docs",
                        icon = Icons.Filled.Build,
                        accent = Color(0xFFF472B6),
                        testTag = "tile_native_engine",
                        onClick = { onOpenOverlay(OverlayScreen.NativeArchitectureDocs) },
                        modifier = Modifier.weight(1f)
                    )
                }
                Row(horizontalArrangement = Arrangement.spacedBy(10.dp)) {
                    QuickActionTile(
                        title = "Import IPSW",
                        subtitle = "iOS firmware scan",
                        icon = Icons.Filled.Layers,
                        accent = CyanTelemetry,
                        testTag = "tile_import_ipsw",
                        onClick = { onOpenOverlay(OverlayScreen.ImportIpsw) },
                        modifier = Modifier.fillMaxWidth()
                    )
                }
            }
        }

        // Native Bridge Honest Notice Card
        if (telemetry?.nativeLibraryLoaded == false) {
            item {
                TelemetryCard(borderColor = StatusWarn.copy(alpha = 0.45f)) {
                    Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
                        Row(
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.spacedBy(8.dp)
                        ) {
                            Icon(Icons.Filled.Build, contentDescription = null, tint = StatusWarn, modifier = Modifier.size(18.dp))
                            Text(
                                "Native Library Status: libloko2k_engine.so Not Bundled",
                                style = MaterialTheme.typography.titleSmall,
                                color = StatusWarn
                            )
                        }
                        Text(
                            text = "This build environment does not provide Android NDK/CMake. Full C++17 source code for Mach-O loading, ARM64 CPU, iOS runtime auditing, Metal→Vulkan probe, AAudio, and JNI lives in app/src/main/cpp/.",
                            style = MaterialTheme.typography.bodySmall,
                            color = TextSecondary
                        )
                    }
                }
            }
        }

        item { Spacer(Modifier.height(12.dp)) }
    }
}
