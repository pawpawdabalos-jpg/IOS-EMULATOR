package com.example.ui.screens

import android.net.Uri
import androidx.activity.compose.BackHandler
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.DeleteOutline
import androidx.compose.material.icons.filled.Memory
import androidx.compose.material.icons.filled.SystemUpdate
import androidx.compose.material.icons.filled.Warning
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import com.example.core.model.CheckStatus
import com.example.core.storage.StorageLayout
import com.example.data.local.IpswFirmwareEntity
import com.example.ui.IpswUiState
import com.example.ui.components.GradientPrimaryButton
import com.example.ui.components.SectionHeader
import com.example.ui.components.StatusBadge
import com.example.ui.components.TelemetryCard
import com.example.ui.components.TextPill
import com.example.ui.theme.CyanTelemetry
import com.example.ui.theme.ElectricBlueBright
import com.example.ui.theme.OutlineSubtle
import com.example.ui.theme.RoyalVioletBright
import com.example.ui.theme.StatusBlocked
import com.example.ui.theme.StatusFail
import com.example.ui.theme.StatusWarn
import com.example.ui.theme.SurfaceLevel2
import com.example.ui.theme.SurfaceLevel3
import com.example.ui.theme.TextMuted
import com.example.ui.theme.TextPrimary
import com.example.ui.theme.TextSecondary

@Composable
fun IpswImportScreen(
    state: IpswUiState,
    firmwares: List<IpswFirmwareEntity>,
    onPickIpsw: (Uri) -> Unit,
    onReset: () -> Unit,
    onDeleteFirmware: (IpswFirmwareEntity) -> Unit,
    onBack: () -> Unit
) {
    BackHandler(onBack = onBack)

    val picker = rememberLauncherForActivityResult(
        contract = ActivityResultContracts.OpenDocument()
    ) { uri ->
        if (uri != null) onPickIpsw(uri)
    }

    Column(modifier = Modifier.fillMaxSize()) {
        OverlayTopBar(
            title = "iOS IPSW Firmware",
            subtitle = "Real streaming BuildManifest.plist & Restore.plist inspector",
            onBack = onBack
        )

        LazyColumn(
            modifier = Modifier.fillMaxSize(),
            contentPadding = PaddingValues(16.dp),
            verticalArrangement = Arrangement.spacedBy(12.dp)
        ) {
            // Honest capability notice
            item {
                TelemetryCard(borderColor = StatusWarn.copy(alpha = 0.45f)) {
                    Row(
                        verticalAlignment = Alignment.Top,
                        horizontalArrangement = Arrangement.spacedBy(10.dp)
                    ) {
                        Icon(
                            Icons.Filled.Warning,
                            contentDescription = null,
                            tint = StatusWarn,
                            modifier = Modifier.size(20.dp)
                        )
                        Column(verticalArrangement = Arrangement.spacedBy(3.dp)) {
                            Text(
                                "Streaming Inspector Only (Does Not Boot iOS)",
                                style = MaterialTheme.typography.titleSmall,
                                color = StatusWarn
                            )
                            Text(
                                "Reads BuildManifest.plist, Restore.plist, kernelcache, DeviceTree, and DMG/AEA status WITHOUT copying 7–10 GB RootFS images onto phone storage. Importing an IPSW cannot boot iOS or unlock NBA 2K26 on Android because iBoot/SEP, AEA decryption, and Apple silicon SoC emulation are unavailable.",
                                style = MaterialTheme.typography.bodySmall,
                                color = TextSecondary
                            )
                        }
                    }
                }
            }

            // Picker Card
            item {
                TelemetryCard(borderColor = CyanTelemetry.copy(alpha = 0.45f)) {
                    Column(verticalArrangement = Arrangement.spacedBy(10.dp)) {
                        Text(
                            "Import an Apple .ipsw Firmware File",
                            style = MaterialTheme.typography.titleMedium,
                            color = TextPrimary
                        )
                        Text(
                            "Uses Android Storage Access Framework (zero broad storage permissions). Extracts only small metadata manifests into LOKO2K/firmware/<version>/.",
                            style = MaterialTheme.typography.bodySmall,
                            color = TextSecondary
                        )
                        if (state.isScanning) {
                            Row(
                                verticalAlignment = Alignment.CenterVertically,
                                horizontalArrangement = Arrangement.spacedBy(12.dp)
                            ) {
                                CircularProgressIndicator(
                                    modifier = Modifier.size(22.dp),
                                    color = CyanTelemetry,
                                    strokeWidth = 2.dp
                                )
                                Text(
                                    state.progressMessage,
                                    style = MaterialTheme.typography.bodyMedium,
                                    color = CyanTelemetry
                                )
                            }
                        } else {
                            GradientPrimaryButton(
                                text = if (state.lastReport == null) "Select .ipsw Firmware" else "Inspect Another .ipsw",
                                icon = Icons.Filled.SystemUpdate,
                                onClick = {
                                    onReset()
                                    picker.launch(arrayOf("application/zip", "application/octet-stream", "*/*"))
                                },
                                modifier = Modifier.fillMaxWidth(),
                                testTag = "browse_ipsw_button"
                            )
                        }
                    }
                }
            }

            // Latest Inspection Report
            state.lastReport?.let { report ->
                item {
                    TelemetryCard(
                        borderColor = (if (!report.success) StatusFail else if (report.hasAeaEncryptedDmg) StatusBlocked else StatusWarn).copy(alpha = 0.55f)
                    ) {
                        Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
                            Row(
                                modifier = Modifier.fillMaxWidth(),
                                horizontalArrangement = Arrangement.SpaceBetween,
                                verticalAlignment = Alignment.CenterVertically
                            ) {
                                Text(
                                    "iOS ${report.iosVersion} (${report.buildVersion})",
                                    style = MaterialTheme.typography.titleLarge,
                                    color = TextPrimary,
                                    modifier = Modifier.weight(1f)
                                )
                                StatusBadge(
                                    status = if (!report.success) CheckStatus.FAIL else if (report.hasAeaEncryptedDmg) CheckStatus.BLOCKED else CheckStatus.WARN,
                                    label = if (!report.success) "FAILED" else if (report.hasAeaEncryptedDmg) "AEA LOCKED" else "REGISTERED"
                                )
                            }
                            Text(report.fileName, style = MaterialTheme.typography.labelSmall, color = CyanTelemetry)
                            Text(
                                "${StorageLayout.formatBytes(report.archiveSizeBytes)} archive • ${report.entryCount} entries • ${report.dmgImages.size} DMG image(s)",
                                style = MaterialTheme.typography.bodySmall,
                                color = TextSecondary
                            )
                            if (report.supportedDevices.isNotEmpty()) {
                                Text(
                                    "Devices: ${report.supportedDevices.take(8).joinToString()}${if (report.supportedDevices.size > 8) " (+${report.supportedDevices.size - 8})" else ""}",
                                    style = MaterialTheme.typography.labelSmall,
                                    color = TextMuted
                                )
                            }
                            report.kernelCacheName?.let {
                                Text("Kernel: $it", style = MaterialTheme.typography.labelSmall, color = RoyalVioletBright)
                            }
                            report.errorMessage?.let {
                                Text(it, style = MaterialTheme.typography.bodySmall, color = StatusFail)
                            }
                        }
                    }
                }

                items(report.steps, key = { it.index }) { step ->
                    Surface(
                        color = SurfaceLevel2,
                        shape = RoundedCornerShape(12.dp),
                        border = BorderStroke(1.dp, OutlineSubtle),
                        modifier = Modifier.fillMaxWidth()
                    ) {
                        Column(
                            modifier = Modifier.padding(12.dp),
                            verticalArrangement = Arrangement.spacedBy(4.dp)
                        ) {
                            Row(
                                modifier = Modifier.fillMaxWidth(),
                                horizontalArrangement = Arrangement.SpaceBetween,
                                verticalAlignment = Alignment.CenterVertically
                            ) {
                                Text(
                                    "Step ${step.index}: ${step.title}",
                                    style = MaterialTheme.typography.titleSmall,
                                    color = TextPrimary,
                                    modifier = Modifier.weight(1f)
                                )
                                StatusBadge(step.status)
                            }
                            Text(step.detail, style = MaterialTheme.typography.labelSmall, color = TextSecondary)
                        }
                    }
                }
            }

            // Saved IPSW Firmware Inventory
            item {
                SectionHeader(
                    title = "Registered Firmware",
                    subtitle = "${firmwares.size} IPSW manifest record(s)"
                )
            }

            if (firmwares.isEmpty()) {
                item {
                    TelemetryCard {
                        Row(
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.spacedBy(10.dp)
                        ) {
                            Icon(Icons.Filled.Memory, contentDescription = null, tint = TextMuted)
                            Text(
                                "No IPSW firmware imported yet. Select an .ipsw file above to inspect its iOS version, kernelcache, and DMG layout.",
                                style = MaterialTheme.typography.bodySmall,
                                color = TextSecondary
                            )
                        }
                    }
                }
            } else {
                items(firmwares, key = { it.id }) { fw ->
                    Surface(
                        color = SurfaceLevel2,
                        shape = RoundedCornerShape(14.dp),
                        border = BorderStroke(1.dp, OutlineSubtle),
                        modifier = Modifier.fillMaxWidth()
                    ) {
                        Column(
                            modifier = Modifier.padding(14.dp),
                            verticalArrangement = Arrangement.spacedBy(6.dp)
                        ) {
                            Row(
                                modifier = Modifier.fillMaxWidth(),
                                verticalAlignment = Alignment.CenterVertically,
                                horizontalArrangement = Arrangement.spacedBy(8.dp)
                            ) {
                                Column(modifier = Modifier.weight(1f)) {
                                    Text(
                                        "iOS ${fw.iosVersion} (${fw.buildVersion})",
                                        style = MaterialTheme.typography.titleMedium,
                                        color = TextPrimary
                                    )
                                    Text(
                                        fw.fileName,
                                        style = MaterialTheme.typography.labelSmall,
                                        color = ElectricBlueBright,
                                        maxLines = 1,
                                        overflow = TextOverflow.Ellipsis
                                    )
                                }
                                IconButton(
                                    onClick = { onDeleteFirmware(fw) },
                                    modifier = Modifier.testTag("delete_ipsw_${fw.id}")
                                ) {
                                    Icon(
                                        Icons.Filled.DeleteOutline,
                                        contentDescription = "Remove firmware record",
                                        tint = StatusFail
                                    )
                                }
                            }
                            Row(horizontalArrangement = Arrangement.spacedBy(6.dp)) {
                                StatusBadge(
                                    if (fw.hasAeaEncryptedDmg) CheckStatus.BLOCKED else CheckStatus.WARN,
                                    if (fw.hasAeaEncryptedDmg) "AEA ENCRYPTED" else "NOT BOOTABLE"
                                )
                                TextPill(StorageLayout.formatBytes(fw.archiveSizeBytes), accent = CyanTelemetry)
                                TextPill("${fw.entryCount} entries", accent = RoyalVioletBright)
                            }
                            if (fw.supportedDevicesJoined.isNotBlank()) {
                                Text(
                                    "Supported: ${fw.supportedDevicesJoined}",
                                    style = MaterialTheme.typography.labelSmall,
                                    color = TextMuted,
                                    maxLines = 2,
                                    overflow = TextOverflow.Ellipsis
                                )
                            }
                            if (fw.kernelCacheName.isNotBlank()) {
                                Surface(
                                    color = SurfaceLevel3,
                                    shape = RoundedCornerShape(8.dp),
                                    modifier = Modifier.fillMaxWidth()
                                ) {
                                    Text(
                                        "Kernel: ${fw.kernelCacheName}",
                                        style = MaterialTheme.typography.labelSmall,
                                        color = TextSecondary,
                                        modifier = Modifier.padding(horizontal = 8.dp, vertical = 6.dp)
                                    )
                                }
                            }
                        }
                    }
                }
            }

            item { Spacer(Modifier.height(12.dp)) }
        }
    }
}
