package com.example.ui.screens

import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.clickable
import androidx.compose.foundation.horizontalScroll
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
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.Build
import androidx.compose.material.icons.filled.CleaningServices
import androidx.compose.material.icons.filled.Gamepad
import androidx.compose.material.icons.filled.Info
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Slider
import androidx.compose.material3.SliderDefaults
import androidx.compose.material3.Surface
import androidx.compose.material3.Switch
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.unit.dp
import com.example.core.model.OverlayScreen
import com.example.core.storage.StorageLayout
import com.example.data.local.EmulatorConfigEntity
import com.example.ui.components.SecondaryActionButton
import com.example.ui.components.SectionHeader
import com.example.ui.components.TelemetryCard
import com.example.ui.theme.ElectricBlue
import com.example.ui.theme.ElectricBlueBright
import com.example.ui.theme.OutlineSubtle
import com.example.ui.theme.RoyalViolet
import com.example.ui.theme.RoyalVioletBright
import com.example.ui.theme.SurfaceLevel2
import com.example.ui.theme.TextMuted
import com.example.ui.theme.TextPrimary
import com.example.ui.theme.TextSecondary
import kotlin.math.roundToInt

@Composable
fun SettingsScreen(
    config: EmulatorConfigEntity,
    cacheBytes: Long,
    storageRootPath: String,
    onUpdateConfig: ((EmulatorConfigEntity) -> EmulatorConfigEntity) -> Unit,
    onClearCaches: () -> Unit,
    onOpenOverlay: (OverlayScreen) -> Unit,
    modifier: Modifier = Modifier
) {
    LazyColumn(
        modifier = modifier.fillMaxSize(),
        contentPadding = PaddingValues(horizontal = 16.dp, vertical = 14.dp),
        verticalArrangement = Arrangement.spacedBy(14.dp)
    ) {
        item {
            SectionHeader(
                title = "Emulator Settings",
                subtitle = "Persisted locally via Room and passed to EmulatorBridge on launch"
            )
        }

        // CPU Configuration
        item {
            TelemetryCard {
                Column(verticalArrangement = Arrangement.spacedBy(10.dp)) {
                    Text("CPU — ARM64 Engine", style = MaterialTheme.typography.titleMedium, color = ElectricBlueBright)
                    ChoiceRow(
                        label = "Execution Core",
                        options = listOf("ARM64 Interpreter (Safe)", "A64 Fast-Decode (Dev)", "Dynarmic JIT (Planned)"),
                        selected = config.cpuEngine,
                        onSelect = { v -> onUpdateConfig { it.copy(cpuEngine = v) } }
                    )
                    Column {
                        Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.SpaceBetween) {
                            Text("Worker Threads", style = MaterialTheme.typography.bodyMedium, color = TextPrimary)
                            Text("${config.cpuThreadCount} threads", style = MaterialTheme.typography.labelMedium, color = ElectricBlueBright)
                        }
                        Slider(
                            value = config.cpuThreadCount.toFloat(),
                            onValueChange = { v -> onUpdateConfig { it.copy(cpuThreadCount = v.roundToInt()) } },
                            valueRange = 1f..8f,
                            steps = 6,
                            colors = SliderDefaults.colors(thumbColor = ElectricBlueBright, activeTrackColor = ElectricBlue)
                        )
                    }
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.SpaceBetween
                    ) {
                        Column(Modifier.weight(1f)) {
                            Text("Execution Diagnostics", style = MaterialTheme.typography.bodyMedium, color = TextPrimary)
                            Text("Capture instruction traps and missing API logs", style = MaterialTheme.typography.bodySmall, color = TextMuted)
                        }
                        Switch(
                            checked = config.executionDiagnosticsEnabled,
                            onCheckedChange = { checked -> onUpdateConfig { it.copy(executionDiagnosticsEnabled = checked) } }
                        )
                    }
                }
            }
        }

        // GPU / Graphics Configuration
        item {
            TelemetryCard {
                Column(verticalArrangement = Arrangement.spacedBy(10.dp)) {
                    Text("GPU — Metal to Vulkan", style = MaterialTheme.typography.titleMedium, color = RoyalVioletBright)
                    ChoiceRow(
                        label = "Renderer Backend",
                        options = listOf("Vulkan (Metal Translation Layer)", "Vulkan Diagnostic Probe Only"),
                        selected = config.rendererBackend,
                        onSelect = { v -> onUpdateConfig { it.copy(rendererBackend = v) } }
                    )
                    ChoiceRow(
                        label = "Resolution Scale",
                        options = listOf("540p (960×540)", "720p (1280×720)", "1080p (1920×1080)"),
                        selected = config.resolutionScale,
                        onSelect = { v -> onUpdateConfig { it.copy(resolutionScale = v) } }
                    )
                    ChoiceRow(
                        label = "Frame Synchronization",
                        options = listOf("FIFO (VSync)", "Mailbox (Low Latency)", "Immediate"),
                        selected = config.frameSyncMode,
                        onSelect = { v -> onUpdateConfig { it.copy(frameSyncMode = v) } }
                    )
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.SpaceBetween
                    ) {
                        Column(Modifier.weight(1f)) {
                            Text("Shader Cache", style = MaterialTheme.typography.bodyMedium, color = TextPrimary)
                            Text("Persist compiled SPIR-V pipelines in shader_cache/", style = MaterialTheme.typography.bodySmall, color = TextMuted)
                        }
                        Switch(
                            checked = config.shaderCacheEnabled,
                            onCheckedChange = { checked -> onUpdateConfig { it.copy(shaderCacheEnabled = checked) } }
                        )
                    }
                }
            }
        }

        // Memory & Audio
        item {
            TelemetryCard {
                Column(verticalArrangement = Arrangement.spacedBy(10.dp)) {
                    Text("Memory & Audio", style = MaterialTheme.typography.titleMedium, color = ElectricBlueBright)
                    Column {
                        Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.SpaceBetween) {
                            Text("Guest Memory Arena", style = MaterialTheme.typography.bodyMedium, color = TextPrimary)
                            Text("${config.memoryAllocationMb} MB", style = MaterialTheme.typography.labelMedium, color = ElectricBlueBright)
                        }
                        Slider(
                            value = config.memoryAllocationMb.toFloat(),
                            onValueChange = { v -> onUpdateConfig { it.copy(memoryAllocationMb = (v / 256f).roundToInt() * 256) } },
                            valueRange = 512f..6144f,
                            colors = SliderDefaults.colors(thumbColor = ElectricBlueBright, activeTrackColor = ElectricBlue)
                        )
                    }
                    Column {
                        Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.SpaceBetween) {
                            Text("Master Volume (AAudio)", style = MaterialTheme.typography.bodyMedium, color = TextPrimary)
                            Text("${config.masterVolumePercent}%", style = MaterialTheme.typography.labelMedium, color = RoyalVioletBright)
                        }
                        Slider(
                            value = config.masterVolumePercent.toFloat(),
                            onValueChange = { v -> onUpdateConfig { it.copy(masterVolumePercent = v.roundToInt()) } },
                            valueRange = 0f..100f,
                            colors = SliderDefaults.colors(thumbColor = RoyalVioletBright, activeTrackColor = RoyalViolet)
                        )
                    }
                }
            }
        }

        // Storage Manager
        item {
            TelemetryCard {
                Column(verticalArrangement = Arrangement.spacedBy(10.dp)) {
                    Text("Storage Manager", style = MaterialTheme.typography.titleMedium, color = TextPrimary)
                    Text("Managed root (scoped, zero broad permissions):", style = MaterialTheme.typography.bodySmall, color = TextMuted)
                    Text(storageRootPath, style = MaterialTheme.typography.labelSmall, color = TextSecondary)
                    Text(
                        "Current cache usage: ${StorageLayout.formatBytes(cacheBytes)}",
                        style = MaterialTheme.typography.bodyMedium,
                        color = ElectricBlueBright
                    )
                    SecondaryActionButton(
                        text = "Clear Shader & Game Caches",
                        icon = Icons.Filled.CleaningServices,
                        onClick = onClearCaches,
                        modifier = Modifier.fillMaxWidth(),
                        testTag = "clear_cache_button"
                    )
                }
            }
        }

        // Shortcuts to Controller Lab, System Info, Native Engine Docs
        item {
            Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                SecondaryActionButton(
                    text = "Basketball Controller Layout & Input Lab",
                    icon = Icons.Filled.Gamepad,
                    onClick = { onOpenOverlay(OverlayScreen.ControllerLab) },
                    modifier = Modifier.fillMaxWidth()
                )
                SecondaryActionButton(
                    text = "System Information & Hardware Probe",
                    icon = Icons.Filled.Info,
                    onClick = { onOpenOverlay(OverlayScreen.SystemInfo) },
                    modifier = Modifier.fillMaxWidth()
                )
                SecondaryActionButton(
                    text = "Native C++17 NDK Architecture & Build Guide",
                    icon = Icons.Filled.Build,
                    onClick = { onOpenOverlay(OverlayScreen.NativeArchitectureDocs) },
                    modifier = Modifier.fillMaxWidth()
                )
                SecondaryActionButton(
                    text = "Import iOS IPSW Firmware (Manifest Inspector)",
                    icon = Icons.Filled.Info,
                    onClick = { onOpenOverlay(OverlayScreen.ImportIpsw) },
                    modifier = Modifier.fillMaxWidth()
                )
            }
        }

        item { Spacer(Modifier.height(12.dp)) }
    }
}

@Composable
private fun ChoiceRow(
    label: String,
    options: List<String>,
    selected: String,
    onSelect: (String) -> Unit
) {
    Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
        Text(label, style = MaterialTheme.typography.bodySmall, color = TextMuted)
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .horizontalScroll(rememberScrollState()),
            horizontalArrangement = Arrangement.spacedBy(8.dp)
        ) {
            options.forEach { opt ->
                val isSelected = opt == selected
                Surface(
                    modifier = Modifier
                        .height(48.dp)
                        .clip(RoundedCornerShape(10.dp))
                        .clickable { onSelect(opt) },
                    color = if (isSelected) ElectricBlue.copy(alpha = 0.22f) else SurfaceLevel2,
                    shape = RoundedCornerShape(10.dp),
                    border = BorderStroke(1.dp, if (isSelected) ElectricBlueBright else OutlineSubtle)
                ) {
                    Box(modifier = Modifier.padding(horizontal = 12.dp), contentAlignment = Alignment.Center) {
                        Text(
                            opt,
                            style = MaterialTheme.typography.labelLarge,
                            color = if (isSelected) ElectricBlueBright else TextSecondary,
                            maxLines = 1
                        )
                    }
                }
            }
        }
    }
}
