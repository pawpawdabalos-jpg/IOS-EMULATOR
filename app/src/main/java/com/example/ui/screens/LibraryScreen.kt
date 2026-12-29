package com.example.ui.screens

import android.graphics.BitmapFactory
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
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.Add
import androidx.compose.material.icons.filled.DeleteOutline
import androidx.compose.material.icons.filled.FolderZip
import androidx.compose.material.icons.filled.PlayArrow
import androidx.compose.material.icons.filled.Refresh
import androidx.compose.material.icons.filled.SportsBasketball
import androidx.compose.material.icons.filled.Tune
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Brush
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import com.example.core.model.CheckStatus
import com.example.core.storage.StorageLayout
import com.example.data.local.InstalledGameEntity
import com.example.ui.components.EmptyLibraryCard
import com.example.ui.components.GradientPrimaryButton
import com.example.ui.components.SectionHeader
import com.example.ui.components.StatusBadge
import com.example.ui.components.TextPill
import com.example.ui.theme.CyanTelemetry
import com.example.ui.theme.ElectricBlueBright
import com.example.ui.theme.OutlineStrong
import com.example.ui.theme.OutlineSubtle
import com.example.ui.theme.StatusFail
import com.example.ui.theme.SurfaceLevel1
import com.example.ui.theme.SurfaceLevel2
import com.example.ui.theme.SurfaceLevel3
import com.example.ui.theme.TextMuted
import com.example.ui.theme.TextPrimary
import com.example.ui.theme.TextSecondary

@Composable
fun LibraryScreen(
    games: List<InstalledGameEntity>,
    onInstallClick: () -> Unit,
    onRescanClick: () -> Unit,
    onManageData: (InstalledGameEntity) -> Unit,
    onOpenSettings: (InstalledGameEntity) -> Unit,
    onPlayGame: (InstalledGameEntity) -> Unit,
    onUninstallGame: (InstalledGameEntity) -> Unit,
    modifier: Modifier = Modifier
) {
    var pendingDelete by remember { mutableStateOf<InstalledGameEntity?>(null) }

    LazyColumn(
        modifier = modifier.fillMaxSize(),
        contentPadding = PaddingValues(horizontal = 16.dp, vertical = 14.dp),
        verticalArrangement = Arrangement.spacedBy(14.dp)
    ) {
        item {
            SectionHeader(
                title = "App Library",
                subtitle = "${games.size} auto-saved iOS app(s)",
                trailing = {
                    Row(
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(6.dp)
                    ) {
                        IconButton(
                            onClick = onRescanClick,
                            modifier = Modifier.testTag("library_rescan_button")
                        ) {
                            Icon(
                                imageVector = Icons.Filled.Refresh,
                                contentDescription = "Rescan saved games",
                                tint = ElectricBlueBright
                            )
                        }
                        GradientPrimaryButton(
                            text = "Install",
                            icon = Icons.Filled.Add,
                            onClick = onInstallClick,
                            testTag = "library_install_button"
                        )
                    }
                }
            )
        }

        if (games.isEmpty()) {
            item {
                EmptyLibraryCard(onInstallClick = onInstallClick)
            }
        } else {
            items(games, key = { it.id }) { game ->
                GameLibraryCard(
                    game = game,
                    onManageData = { onManageData(game) },
                    onSettings = { onOpenSettings(game) },
                    onPlay = { onPlayGame(game) },
                    onUninstall = { pendingDelete = game }
                )
            }
        }

        item { Spacer(Modifier.height(12.dp)) }
    }

    pendingDelete?.let { target ->
        AlertDialog(
            onDismissRequest = { pendingDelete = null },
            containerColor = SurfaceLevel2,
            shape = RoundedCornerShape(22.dp),
            title = { Text("Uninstall ${target.title}?", color = TextPrimary) },
            text = {
                Text(
                    "This deletes the extracted .app bundle and all managed directories (data, documents, library, saves, cache, logs) inside LOKO2K storage.",
                    color = TextSecondary
                )
            },
            confirmButton = {
                TextButton(
                    onClick = {
                        onUninstallGame(target)
                        pendingDelete = null
                    }
                ) {
                    Text("Uninstall", color = StatusFail)
                }
            },
            dismissButton = {
                TextButton(onClick = { pendingDelete = null }) {
                    Text("Cancel", color = TextSecondary)
                }
            }
        )
    }
}

@Composable
private fun GameLibraryCard(
    game: InstalledGameEntity,
    onManageData: () -> Unit,
    onSettings: () -> Unit,
    onPlay: () -> Unit,
    onUninstall: () -> Unit
) {
    val iconBitmap = remember(game.iconPath) {
        game.iconPath?.let { path ->
            try {
                BitmapFactory.decodeFile(path)?.asImageBitmap()
            } catch (_: Exception) {
                null
            }
        }
    }

    val statusKind = when {
        !game.isValidMachO || !game.hasArm64 -> CheckStatus.FAIL
        game.isFairPlayEncrypted -> CheckStatus.BLOCKED
        else -> CheckStatus.WARN
    }

    Surface(
        modifier = Modifier
            .fillMaxWidth()
            .clickable(onClick = onSettings)
            .testTag("game_card_${game.id}"),
        color = Color.Transparent,
        shape = RoundedCornerShape(22.dp),
        border = BorderStroke(0.9.dp, OutlineStrong.copy(alpha = 0.8f))
    ) {
        Column(
            modifier = Modifier
                .background(Brush.verticalGradient(listOf(SurfaceLevel2, SurfaceLevel1)))
                .padding(16.dp),
            verticalArrangement = Arrangement.spacedBy(12.dp)
        ) {
            Row(
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(12.dp)
            ) {
                Surface(
                    modifier = Modifier.size(60.dp),
                    shape = RoundedCornerShape(16.dp),
                    color = SurfaceLevel3,
                    border = BorderStroke(0.9.dp, Color.White.copy(alpha = 0.14f))
                ) {
                    Box(contentAlignment = Alignment.Center) {
                        if (iconBitmap != null) {
                            Image(
                                bitmap = iconBitmap,
                                contentDescription = "${game.title} icon",
                                modifier = Modifier.fillMaxSize(),
                                contentScale = ContentScale.Crop
                            )
                        } else {
                            Icon(
                                imageVector = Icons.Filled.SportsBasketball,
                                contentDescription = "${game.title} icon",
                                tint = ElectricBlueBright,
                                modifier = Modifier.size(28.dp)
                            )
                        }
                    }
                }
                Column(modifier = Modifier.weight(1f), verticalArrangement = Arrangement.spacedBy(2.dp)) {
                    Text(
                        text = game.title,
                        style = MaterialTheme.typography.titleLarge,
                        color = TextPrimary,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis
                    )
                    Text(
                        text = game.bundleId,
                        style = MaterialTheme.typography.labelSmall,
                        color = CyanTelemetry,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis
                    )
                    Text(
                        text = "v${game.version} · ${StorageLayout.formatBytes(game.totalSizeBytes)} · iOS ${game.minOsVersion}+",
                        style = MaterialTheme.typography.bodySmall,
                        color = TextMuted,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis
                    )
                }
                IconButton(
                    onClick = onUninstall,
                    modifier = Modifier.testTag("uninstall_btn_${game.id}")
                ) {
                    Icon(
                        imageVector = Icons.Filled.DeleteOutline,
                        contentDescription = "Uninstall ${game.title}",
                        tint = TextMuted
                    )
                }
            }

            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(6.dp)
            ) {
                StatusBadge(status = statusKind, label = game.installStatus)
                TextPill(text = game.architectures.ifBlank { "No Arch" }, accent = CyanTelemetry)
            }

            Surface(
                color = SurfaceLevel3.copy(alpha = 0.65f),
                shape = RoundedCornerShape(14.dp),
                border = BorderStroke(0.8.dp, OutlineSubtle),
                modifier = Modifier.fillMaxWidth()
            ) {
                Column(
                    modifier = Modifier.padding(12.dp),
                    verticalArrangement = Arrangement.spacedBy(5.dp)
                ) {
                    StatusLine("Data", game.dataStatus)
                    StatusLine("Runtime", game.runtimeCompatibility)
                    StatusLine("Graphics", game.graphicsCompatibility)
                    if (game.lastLaunchResult != null) {
                        StatusLine("Last Run", game.lastLaunchResult)
                    }
                }
            }

            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.spacedBy(8.dp)
            ) {
                Surface(
                    modifier = Modifier
                        .weight(1f)
                        .height(48.dp)
                        .clip(RoundedCornerShape(14.dp))
                        .clickable(onClick = onManageData)
                        .testTag("manage_data_btn_${game.id}"),
                    color = SurfaceLevel3,
                    shape = RoundedCornerShape(14.dp),
                    border = BorderStroke(0.8.dp, OutlineStrong)
                ) {
                    Row(
                        horizontalArrangement = Arrangement.Center,
                        verticalAlignment = Alignment.CenterVertically
                    ) {
                        Icon(Icons.Filled.FolderZip, contentDescription = null, tint = ElectricBlueBright, modifier = Modifier.size(16.dp))
                        Spacer(Modifier.width(5.dp))
                        Text("Data", style = MaterialTheme.typography.labelLarge, color = TextPrimary, fontWeight = FontWeight.SemiBold, maxLines = 1)
                    }
                }
                Surface(
                    modifier = Modifier
                        .weight(1f)
                        .height(48.dp)
                        .clip(RoundedCornerShape(14.dp))
                        .clickable(onClick = onSettings)
                        .testTag("settings_btn_${game.id}"),
                    color = SurfaceLevel3,
                    shape = RoundedCornerShape(14.dp),
                    border = BorderStroke(0.8.dp, OutlineStrong)
                ) {
                    Row(
                        horizontalArrangement = Arrangement.Center,
                        verticalAlignment = Alignment.CenterVertically
                    ) {
                        Icon(Icons.Filled.Tune, contentDescription = null, tint = ElectricBlueBright, modifier = Modifier.size(16.dp))
                        Spacer(Modifier.width(5.dp))
                        Text("Audit", style = MaterialTheme.typography.labelLarge, color = TextPrimary, fontWeight = FontWeight.SemiBold, maxLines = 1)
                    }
                }
                GradientPrimaryButton(
                    text = "Launch",
                    icon = Icons.Filled.PlayArrow,
                    onClick = onPlay,
                    modifier = Modifier.weight(1.1f),
                    testTag = "play_btn_${game.id}"
                )
            }
        }
    }
}

@Composable
private fun StatusLine(label: String, value: String) {
    Row(
        modifier = Modifier.fillMaxWidth(),
        horizontalArrangement = Arrangement.SpaceBetween
    ) {
        Text(label, style = MaterialTheme.typography.labelSmall, color = TextMuted)
        Text(
            text = value,
            style = MaterialTheme.typography.labelSmall,
            color = TextSecondary,
            maxLines = 1,
            overflow = TextOverflow.Ellipsis
        )
    }
}
