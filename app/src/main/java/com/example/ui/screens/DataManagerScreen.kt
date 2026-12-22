package com.example.ui.screens

import android.net.Uri
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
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
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.CheckCircle
import androidx.compose.material.icons.filled.FolderOpen
import androidx.compose.material.icons.filled.FolderZip
import androidx.compose.material.icons.filled.VerifiedUser
import androidx.compose.material.icons.filled.Warning
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Switch
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import com.example.core.model.CheckStatus
import com.example.core.model.GameDataDestination
import com.example.core.storage.StorageLayout
import com.example.data.local.GameDataPackageEntity
import com.example.data.local.InstalledGameEntity
import com.example.ui.DataManagerUiState
import com.example.ui.components.EmptyLibraryCard
import com.example.ui.components.GradientPrimaryButton
import com.example.ui.components.SecondaryActionButton
import com.example.ui.components.SectionHeader
import com.example.ui.components.StatusBadge
import com.example.ui.components.TelemetryCard
import com.example.ui.components.TextPill
import com.example.ui.theme.CyanTelemetry
import com.example.ui.theme.ElectricBlue
import com.example.ui.theme.ElectricBlueBright
import com.example.ui.theme.OutlineSubtle
import com.example.ui.theme.RoyalViolet
import com.example.ui.theme.StatusFail
import com.example.ui.theme.StatusPass
import com.example.ui.theme.StatusWarn
import com.example.ui.theme.SurfaceLevel2
import com.example.ui.theme.SurfaceLevel3
import com.example.ui.theme.TextMuted
import com.example.ui.theme.TextPrimary
import com.example.ui.theme.TextSecondary

@Composable
fun DataManagerScreen(
    games: List<InstalledGameEntity>,
    packages: List<GameDataPackageEntity>,
    state: DataManagerUiState,
    onSelectGame: (String) -> Unit,
    onSelectDestination: (GameDataDestination) -> Unit,
    onToggleExtractZip: (Boolean) -> Unit,
    onToggleSkipDuplicates: (Boolean) -> Unit,
    onPreviewUri: (Uri, InstalledGameEntity) -> Unit,
    onCommitImport: (InstalledGameEntity) -> Unit,
    onCancelPreview: () -> Unit,
    onVerifyPackage: (GameDataPackageEntity) -> Unit,
    onInstallIpaClick: () -> Unit,
    modifier: Modifier = Modifier
) {
    val activeGame = games.firstOrNull { it.id == state.selectedGameId } ?: games.firstOrNull()

    val filePicker = rememberLauncherForActivityResult(
        contract = ActivityResultContracts.OpenDocument()
    ) { uri ->
        if (uri != null && activeGame != null) {
            onPreviewUri(uri, activeGame)
        }
    }

    LazyColumn(
        modifier = modifier.fillMaxSize(),
        contentPadding = PaddingValues(horizontal = 16.dp, vertical = 14.dp),
        verticalArrangement = Arrangement.spacedBy(14.dp)
    ) {
        item {
            SectionHeader(
                title = "Game Data Manager",
                subtitle = "Import ZIP archives, resource packs, and assets outside the .app bundle"
            )
        }

        // Honest OBB / iOS notice
        item {
            TelemetryCard(borderColor = StatusWarn.copy(alpha = 0.4f)) {
                Row(
                    verticalAlignment = Alignment.Top,
                    horizontalArrangement = Arrangement.spacedBy(10.dp)
                ) {
                    Icon(Icons.Filled.Warning, contentDescription = null, tint = StatusWarn, modifier = Modifier.size(20.dp))
                    Column(verticalArrangement = Arrangement.spacedBy(3.dp)) {
                        Text("Android OBB ≠ iOS Game Data", style = MaterialTheme.typography.titleSmall, color = StatusWarn)
                        Text(
                            "Files are never forced into Payload/*.app automatically. Map resources into data/, documents/, library/, cache/, saves/, or resources/. Imported .obb files are flagged as raw Android packages.",
                            style = MaterialTheme.typography.bodySmall,
                            color = TextSecondary
                        )
                    }
                }
            }
        }

        if (activeGame == null) {
            item {
                EmptyLibraryCard(onInstallClick = onInstallIpaClick)
            }
        } else {
            // Game Selector
            item {
                Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                    Text("1. Target Game", style = MaterialTheme.typography.titleSmall, color = TextPrimary)
                    Row(
                        modifier = Modifier
                            .fillMaxWidth()
                            .horizontalScroll(rememberScrollState()),
                        horizontalArrangement = Arrangement.spacedBy(8.dp)
                    ) {
                        games.forEach { game ->
                            val selected = game.id == activeGame.id
                            Surface(
                                modifier = Modifier
                                    .height(48.dp)
                                    .clip(RoundedCornerShape(12.dp))
                                    .clickable { onSelectGame(game.id) },
                                color = if (selected) ElectricBlue.copy(alpha = 0.22f) else SurfaceLevel2,
                                shape = RoundedCornerShape(12.dp),
                                border = BorderStroke(1.dp, if (selected) ElectricBlueBright else OutlineSubtle)
                            ) {
                                Box(modifier = Modifier.padding(horizontal = 14.dp), contentAlignment = Alignment.Center) {
                                    Text(
                                        game.title,
                                        style = MaterialTheme.typography.labelLarge,
                                        color = if (selected) ElectricBlueBright else TextSecondary,
                                        maxLines = 1
                                    )
                                }
                            }
                        }
                    }
                }
            }

            // Destination Directory Selector
            item {
                Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                    Text("2. Installation Destination", style = MaterialTheme.typography.titleSmall, color = TextPrimary)
                    Row(
                        modifier = Modifier
                            .fillMaxWidth()
                            .horizontalScroll(rememberScrollState()),
                        horizontalArrangement = Arrangement.spacedBy(8.dp)
                    ) {
                        GameDataDestination.entries.forEach { dest ->
                            val selected = dest == state.selectedDestination
                            Surface(
                                modifier = Modifier
                                    .height(48.dp)
                                    .clip(RoundedCornerShape(12.dp))
                                    .clickable { onSelectDestination(dest) },
                                color = if (selected) RoyalViolet.copy(alpha = 0.24f) else SurfaceLevel2,
                                shape = RoundedCornerShape(12.dp),
                                border = BorderStroke(1.dp, if (selected) RoyalViolet else OutlineSubtle)
                            ) {
                                Box(modifier = Modifier.padding(horizontal = 14.dp), contentAlignment = Alignment.Center) {
                                    Text(
                                        "${dest.folderName}/",
                                        style = MaterialTheme.typography.labelMedium,
                                        color = if (selected) TextPrimary else TextSecondary
                                    )
                                }
                            }
                        }
                    }
                    Text(
                        text = state.selectedDestination.description,
                        style = MaterialTheme.typography.bodySmall,
                        color = TextMuted
                    )
                }
            }

            // Import Options
            item {
                TelemetryCard {
                    Column(verticalArrangement = Arrangement.spacedBy(10.dp)) {
                        Row(
                            modifier = Modifier.fillMaxWidth(),
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.SpaceBetween
                        ) {
                            Column(modifier = Modifier.weight(1f)) {
                                Text("Extract ZIP Archives", style = MaterialTheme.typography.titleSmall, color = TextPrimary)
                                Text("Unpack ZIP contents safely with Zip Slip protection", style = MaterialTheme.typography.bodySmall, color = TextMuted)
                            }
                            Switch(checked = state.extractIfZip, onCheckedChange = onToggleExtractZip)
                        }
                        Row(
                            modifier = Modifier.fillMaxWidth(),
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.SpaceBetween
                        ) {
                            Column(modifier = Modifier.weight(1f)) {
                                Text("Skip Duplicate Files", style = MaterialTheme.typography.titleSmall, color = TextPrimary)
                                Text("Preserve existing files with matching relative path", style = MaterialTheme.typography.bodySmall, color = TextMuted)
                            }
                            Switch(checked = state.skipDuplicates, onCheckedChange = onToggleSkipDuplicates)
                        }
                        GradientPrimaryButton(
                            text = if (state.isBusy) "Inspecting..." else "Select Data File (ZIP / OBB / Resource)",
                            icon = Icons.Filled.FolderOpen,
                            onClick = { filePicker.launch(arrayOf("*/*")) },
                            enabled = !state.isBusy,
                            modifier = Modifier.fillMaxWidth(),
                            testTag = "select_data_file_button"
                        )
                    }
                }
            }

            // Preview card before committing copy/extract
            if (state.isBusy) {
                item {
                    TelemetryCard {
                        Row(
                            verticalAlignment = Alignment.CenterVertically,
                            horizontalArrangement = Arrangement.spacedBy(12.dp)
                        ) {
                            CircularProgressIndicator(modifier = Modifier.size(22.dp), color = ElectricBlueBright, strokeWidth = 2.dp)
                            Text("Processing archive stream...", style = MaterialTheme.typography.bodyMedium, color = TextPrimary)
                        }
                    }
                }
            } else if (state.pendingUri != null) {
                item {
                    TelemetryCard(borderColor = CyanTelemetry.copy(alpha = 0.5f)) {
                        Column(verticalArrangement = Arrangement.spacedBy(10.dp)) {
                            Text("Preview: ${state.previewFileName ?: "package"}", style = MaterialTheme.typography.titleMedium, color = CyanTelemetry)
                            Text(
                                "Target: LOKO2K/games/${activeGame.rootPath.substringAfterLast('/')}/${state.selectedDestination.folderName}/",
                                style = MaterialTheme.typography.labelSmall,
                                color = TextMuted
                            )
                            val dupCount = state.previewEntries.count { it.isDuplicate }
                            if (dupCount > 0) {
                                TextPill("$dupCount duplicate path(s) detected", accent = StatusWarn)
                            }
                            Surface(
                                color = SurfaceLevel3,
                                shape = RoundedCornerShape(10.dp),
                                modifier = Modifier.fillMaxWidth()
                            ) {
                                Column(
                                    modifier = Modifier.padding(10.dp),
                                    verticalArrangement = Arrangement.spacedBy(4.dp)
                                ) {
                                    state.previewEntries.take(12).forEach { entry ->
                                        Text(
                                            text = "${if (entry.isDirectory) "📁" else "📄"} ${entry.path}${if (entry.isDuplicate) " [DUP]" else ""}",
                                            style = MaterialTheme.typography.labelSmall,
                                            color = if (entry.isDuplicate) StatusWarn else TextSecondary,
                                            maxLines = 1,
                                            overflow = TextOverflow.Ellipsis
                                        )
                                    }
                                    if (state.previewEntries.size > 12) {
                                        Text(
                                            "… and ${state.previewEntries.size - 12} more entries",
                                            style = MaterialTheme.typography.labelSmall,
                                            color = TextMuted
                                        )
                                    }
                                }
                            }
                            Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                                SecondaryActionButton(
                                    text = "Cancel",
                                    icon = Icons.Filled.FolderZip,
                                    onClick = onCancelPreview,
                                    modifier = Modifier.weight(1f)
                                )
                                GradientPrimaryButton(
                                    text = "Import Now",
                                    icon = Icons.Filled.CheckCircle,
                                    onClick = { onCommitImport(activeGame) },
                                    modifier = Modifier.weight(1f),
                                    testTag = "commit_data_import_button"
                                )
                            }
                        }
                    }
                }
            }

            // Last Import Result
            state.lastImportResult?.let { res ->
                item {
                    TelemetryCard(borderColor = (if (res.success) StatusPass else StatusFail).copy(alpha = 0.5f)) {
                        Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
                            Row(
                                verticalAlignment = Alignment.CenterVertically,
                                horizontalArrangement = Arrangement.spacedBy(8.dp)
                            ) {
                                StatusBadge(if (res.success) CheckStatus.PASS else CheckStatus.FAIL, if (res.success) "IMPORTED" else "FAILED")
                                Text(res.sourceName, style = MaterialTheme.typography.titleSmall, color = TextPrimary, maxLines = 1, overflow = TextOverflow.Ellipsis)
                            }
                            Text(
                                if (res.success) {
                                    "${res.filesCopied} copied, ${res.duplicatesSkipped} skipped • ${StorageLayout.formatBytes(res.totalBytesCopied)}"
                                } else {
                                    res.errorMessage ?: "Import error"
                                },
                                style = MaterialTheme.typography.bodySmall,
                                color = TextSecondary
                            )
                            if (res.sha256Checksum.isNotBlank()) {
                                Text("SHA-256: ${res.sha256Checksum.take(28)}…", style = MaterialTheme.typography.labelSmall, color = TextMuted)
                            }
                            res.warnings.forEach { w ->
                                Text("⚠ $w", style = MaterialTheme.typography.bodySmall, color = StatusWarn)
                            }
                        }
                    }
                }
            }

            // Last Integrity Result
            state.lastIntegrityResult?.let { check ->
                item {
                    TelemetryCard(borderColor = (if (check.verifiedOk) StatusPass else StatusWarn).copy(alpha = 0.45f)) {
                        Column(verticalArrangement = Arrangement.spacedBy(4.dp)) {
                            Text("Integrity Check: ${check.packageName}", style = MaterialTheme.typography.titleSmall, color = TextPrimary)
                            Text(check.message, style = MaterialTheme.typography.bodySmall, color = if (check.verifiedOk) StatusPass else StatusWarn)
                        }
                    }
                }
            }

            // Existing imported packages list
            val gamePkgs = packages.filter { it.gameId == activeGame.id }
            item {
                SectionHeader(
                    title = "Imported Packages",
                    subtitle = "${gamePkgs.size} record(s) for ${activeGame.title}"
                )
            }
            if (gamePkgs.isEmpty()) {
                item {
                    TelemetryCard {
                        Text(
                            "No additional data packages imported for ${activeGame.title} yet.",
                            style = MaterialTheme.typography.bodySmall,
                            color = TextMuted
                        )
                    }
                }
            } else {
                items(gamePkgs, key = { it.id }) { pkg ->
                    TelemetryCard {
                        Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
                            Row(
                                modifier = Modifier.fillMaxWidth(),
                                horizontalArrangement = Arrangement.SpaceBetween,
                                verticalAlignment = Alignment.CenterVertically
                            ) {
                                Text(pkg.sourceName, style = MaterialTheme.typography.titleSmall, color = TextPrimary, maxLines = 1, overflow = TextOverflow.Ellipsis, modifier = Modifier.weight(1f))
                                TextPill("${pkg.destinationFolder}/", accent = CyanTelemetry)
                            }
                            Text(
                                "${pkg.sourceType} • ${pkg.fileCount} file(s) • ${StorageLayout.formatBytes(pkg.totalBytes)} • ${pkg.duplicatesSkipped} skipped",
                                style = MaterialTheme.typography.bodySmall,
                                color = TextSecondary
                            )
                            if (pkg.warningNotes.isNotBlank()) {
                                Text("⚠ ${pkg.warningNotes}", style = MaterialTheme.typography.bodySmall, color = StatusWarn)
                            }
                            SecondaryActionButton(
                                text = "Verify Integrity",
                                icon = Icons.Filled.VerifiedUser,
                                onClick = { onVerifyPackage(pkg) },
                                modifier = Modifier.fillMaxWidth()
                            )
                        }
                    }
                }
            }
        }

        item { Spacer(Modifier.height(12.dp)) }
    }
}
