package com.example.ui.screens

import androidx.activity.compose.BackHandler
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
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
import android.app.Activity
import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.content.ContextWrapper
import android.content.pm.ActivityInfo
import android.os.Build
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.WindowManager
import android.widget.Toast
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.filled.ArrowBack
import androidx.compose.material.icons.filled.Build
import androidx.compose.material.icons.filled.Close
import androidx.compose.material.icons.filled.ContentCopy
import androidx.compose.material.icons.filled.FolderZip
import androidx.compose.material.icons.filled.InstallMobile
import androidx.compose.material.icons.filled.PlayArrow
import androidx.compose.material.icons.filled.Refresh
import androidx.compose.material.icons.filled.Share
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalView
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.unit.dp
import androidx.compose.ui.viewinterop.AndroidView
import androidx.core.view.WindowCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.WindowInsetsControllerCompat
import kotlinx.coroutines.launch
import com.example.BuildConfig
import com.example.core.model.CheckStatus
import com.example.core.model.DeviceTelemetry
import com.example.core.model.PreflightCheckItem
import com.example.core.model.StorageBreakdown
import com.example.core.storage.StorageLayout
import com.example.data.local.InstalledGameEntity
import com.example.nativebridge.EmulatorBridge
import com.example.ui.InstallUiState
import com.example.ui.LaunchSessionUiState
import com.example.ui.components.GradientPrimaryButton
import com.example.ui.components.SecondaryActionButton
import com.example.ui.components.StatusBadge
import com.example.ui.components.TelemetryCard
import com.example.ui.components.TextPill
import com.example.ui.components.TransferProgressPanel
import com.example.ui.theme.CyanTelemetry
import com.example.ui.theme.ElectricBlue
import com.example.ui.theme.ElectricBlueBright
import com.example.ui.theme.OutlineSubtle
import com.example.ui.theme.RoyalVioletBright
import com.example.ui.theme.SurfaceHighest
import com.example.ui.theme.SurfaceLevel1
import com.example.ui.theme.StatusBlocked
import com.example.ui.theme.StatusFail
import com.example.ui.theme.StatusPass
import com.example.ui.theme.StatusWarn
import com.example.ui.theme.SurfaceLevel2
import com.example.ui.theme.SurfaceLevel3
import com.example.ui.theme.TextMuted
import com.example.ui.theme.TextPrimary
import com.example.ui.theme.TextSecondary

@Composable
fun OverlayTopBar(
    title: String,
    subtitle: String? = null,
    onBack: () -> Unit,
    trailing: (@Composable () -> Unit)? = null
) {
    Column(modifier = Modifier.fillMaxWidth()) {
        Surface(
            color = SurfaceLevel1,
            modifier = Modifier.fillMaxWidth()
        ) {
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .padding(horizontal = 8.dp, vertical = 10.dp),
                verticalAlignment = Alignment.CenterVertically
            ) {
                IconButton(onClick = onBack, modifier = Modifier.testTag("overlay_back_button")) {
                    Icon(
                        Icons.AutoMirrored.Filled.ArrowBack,
                        contentDescription = "Back",
                        tint = TextPrimary
                    )
                }
                Column(modifier = Modifier.weight(1f)) {
                    Text(title, style = MaterialTheme.typography.titleLarge, color = TextPrimary)
                    if (!subtitle.isNullOrBlank()) {
                        Text(subtitle, style = MaterialTheme.typography.bodySmall, color = TextSecondary)
                    }
                }
                trailing?.invoke()
            }
        }
        HorizontalDivider(thickness = 0.7.dp, color = OutlineSubtle)
    }
}

@Composable
fun InstallIpaOverlayScreen(
    state: InstallUiState,
    onPickIpa: (android.net.Uri) -> Unit,
    onReset: () -> Unit,
    onOpenGameDetail: (String) -> Unit,
    onBack: () -> Unit
) {
    BackHandler(onBack = onBack)

    val picker = rememberLauncherForActivityResult(
        contract = ActivityResultContracts.OpenDocument()
    ) { uri ->
        if (uri != null) onPickIpa(uri)
    }

    Column(modifier = Modifier.fillMaxSize()) {
        OverlayTopBar(
            title = "Install IPA",
            subtitle = "Real ZIP validation, Payload/*.app extraction & Mach-O audit",
            onBack = onBack
        )

        LazyColumn(
            modifier = Modifier.fillMaxSize(),
            contentPadding = PaddingValues(16.dp),
            verticalArrangement = Arrangement.spacedBy(12.dp)
        ) {
            item {
                TelemetryCard(borderColor = ElectricBlueBright.copy(alpha = 0.4f)) {
                    Column(verticalArrangement = Arrangement.spacedBy(10.dp)) {
                        Text("Select an iOS .ipa Archive", style = MaterialTheme.typography.titleMedium, color = TextPrimary)
                        Text(
                            "Uses Android Storage Access Framework (zero broad storage permissions). Extracts Payload/*.app into LOKO2K/games/<id>/app/, parses XML or binary Info.plist, and inspects the Mach-O 64-bit executable for ARM64 slice, linked frameworks, and FairPlay encryption.",
                            style = MaterialTheme.typography.bodySmall,
                            color = TextSecondary
                        )
                        if (state.isInstalling) {
                            TransferProgressPanel(
                                progress = state.progress,
                                accent = ElectricBlue
                            )
                        } else {
                            GradientPrimaryButton(
                                text = if (state.lastReport == null) "Browse for .ipa File" else "Install Another .ipa",
                                icon = Icons.Filled.InstallMobile,
                                onClick = {
                                    onReset()
                                    picker.launch(arrayOf("application/octet-stream", "application/zip", "application/x-ios-app", "*/*"))
                                },
                                modifier = Modifier.fillMaxWidth(),
                                testTag = "browse_ipa_button"
                            )
                        }
                    }
                }
            }

            state.lastReport?.let { report ->
                item {
                    TelemetryCard(
                        borderColor = (if (report.success) StatusWarn else StatusFail).copy(alpha = 0.5f)
                    ) {
                        Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
                            Row(
                                modifier = Modifier.fillMaxWidth(),
                                horizontalArrangement = Arrangement.SpaceBetween,
                                verticalAlignment = Alignment.CenterVertically
                            ) {
                                Text(report.displayTitle, style = MaterialTheme.typography.titleLarge, color = TextPrimary, modifier = Modifier.weight(1f))
                                StatusBadge(
                                    status = if (!report.success) CheckStatus.FAIL else if (report.machOInfo?.isFairPlayEncrypted == true) CheckStatus.BLOCKED else CheckStatus.WARN,
                                    label = report.installStatusLabel
                                )
                            }
                            if (report.bundleId.isNotBlank()) {
                                Text("Bundle: ${report.bundleId} • v${report.version}", style = MaterialTheme.typography.labelSmall, color = ElectricBlueBright)
                                Text("Executable: ${report.executableName}", style = MaterialTheme.typography.labelSmall, color = TextSecondary)
                            }
                            report.errorMessage?.let { err ->
                                Text(err, style = MaterialTheme.typography.bodySmall, color = StatusFail)
                            }
                            if (report.success && report.gameId != null) {
                                Spacer(Modifier.height(4.dp))
                                SecondaryActionButton(
                                    text = "Inspect Game & 12-Step Audit",
                                    icon = Icons.Filled.Build,
                                    onClick = { onOpenGameDetail(report.gameId) },
                                    modifier = Modifier.fillMaxWidth()
                                )
                            }
                        }
                    }
                }

                items(report.steps, key = { it.index }) { step ->
                    Surface(
                        color = SurfaceLevel2,
                        shape = RoundedCornerShape(8.dp),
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
        }
    }
}

@Composable
fun GameDetailOverlayScreen(
    game: InstalledGameEntity,
    storage: StorageBreakdown,
    preflightSteps: List<PreflightCheckItem>,
    onManageData: () -> Unit,
    onPlay: () -> Unit,
    onBack: () -> Unit
) {
    BackHandler(onBack = onBack)
    val context = androidx.compose.ui.platform.LocalContext.current
    val scope = androidx.compose.runtime.rememberCoroutineScope()
    val dylibs = androidx.compose.runtime.remember(game.linkedDylibsJoined) {
        game.linkedDylibsJoined.split("\n").filter { it.isNotBlank() }
    }
    val classified = androidx.compose.runtime.remember(dylibs) {
        com.example.core.diagnostics.DylibClassifier.classifyAll(dylibs)
    }
    val groupedByCategory = androidx.compose.runtime.remember(classified) {
        classified.groupBy { it.category }
    }
    var traceResult by androidx.compose.runtime.remember { androidx.compose.runtime.mutableStateOf<String?>(null) }
    var isTracing by androidx.compose.runtime.remember { androidx.compose.runtime.mutableStateOf(false) }

    Column(modifier = Modifier.fillMaxSize()) {
        OverlayTopBar(
            title = game.title,
            subtitle = game.bundleId,
            onBack = onBack
        )

        LazyColumn(
            modifier = Modifier.fillMaxSize(),
            contentPadding = PaddingValues(16.dp),
            verticalArrangement = Arrangement.spacedBy(12.dp)
        ) {
            item {
                Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                    SecondaryActionButton(
                        text = "Manage Data",
                        icon = Icons.Filled.FolderZip,
                        onClick = onManageData,
                        modifier = Modifier.weight(1f)
                    )
                    GradientPrimaryButton(
                        text = "Attempt PLAY",
                        icon = Icons.Filled.PlayArrow,
                        onClick = onPlay,
                        modifier = Modifier.weight(1f),
                        testTag = "detail_play_button"
                    )
                }
            }

            // Real Native Segment Map & ARM64 Entry Trace + Export Report
            item {
                TelemetryCard(borderColor = CyanTelemetry.copy(alpha = 0.45f)) {
                    Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                        Text("Step-by-Step Reverse Engineering Lab", style = MaterialTheme.typography.titleMedium, color = CyanTelemetry)
                        Text(
                            "Maps real Mach-O LC_SEGMENT_64 sections into guest mmap() memory and steps genuine A64 instructions starting at LC_MAIN. Attach the live Vulkan 1.1 surface below so CAMetalLayer returns a real VkSwapchainKHR CAMetalDrawable.",
                            style = MaterialTheme.typography.bodySmall,
                            color = TextSecondary
                        )
                        LiveVulkanViewportCard(ownerId = "game_detail")
                        Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                            GradientPrimaryButton(
                                text = if (isTracing) "Tracing…" else "Trace Entry",
                                icon = Icons.Filled.Build,
                                enabled = !isTracing,
                                onClick = {
                                    isTracing = true
                                    scope.launch {
                                        val res = kotlinx.coroutines.withContext(kotlinx.coroutines.Dispatchers.IO) {
                                            EmulatorBridge.traceEntrySafe(
                                                "${game.appBundlePath}/${game.executableName}",
                                                128
                                            )
                                        }
                                        traceResult = res
                                        isTracing = false
                                    }
                                },
                                modifier = Modifier.weight(1f),
                                testTag = "trace_entry_button"
                            )
                            SecondaryActionButton(
                                text = "Export Log",
                                icon = Icons.Filled.Refresh,
                                onClick = {
                                    val reportText = com.example.core.diagnostics.DylibClassifier
                                        .buildExportReport(game, classified, traceResult)
                                    val sendIntent = android.content.Intent(android.content.Intent.ACTION_SEND).apply {
                                        type = "text/plain"
                                        putExtra(android.content.Intent.EXTRA_SUBJECT, "LOKO2K Audit: ${game.title}")
                                        putExtra(android.content.Intent.EXTRA_TEXT, reportText)
                                    }
                                    context.startActivity(
                                        android.content.Intent.createChooser(sendIntent, "Share Technical Report")
                                    )
                                },
                                modifier = Modifier.weight(1f),
                                testTag = "export_report_button"
                            )
                        }
                        if (isTracing) {
                            LinearProgressIndicator(
                                modifier = Modifier
                                    .fillMaxWidth()
                                    .height(6.dp),
                                color = ElectricBlue,
                                trackColor = SurfaceHighest
                            )
                        }
                        traceResult?.let { trace ->
                            Surface(
                                color = SurfaceLevel3,
                                shape = RoundedCornerShape(10.dp),
                                modifier = Modifier.fillMaxWidth()
                            ) {
                                Text(
                                    text = trace,
                                    style = MaterialTheme.typography.labelSmall,
                                    color = TextPrimary,
                                    modifier = Modifier.padding(10.dp)
                                )
                            }
                        }
                    }
                }
            }

            item {
                TelemetryCard {
                    Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
                        Text("Mach-O Binary Inspection", style = MaterialTheme.typography.titleMedium, color = ElectricBlueBright)
                        KvRow("Format", game.machOFormat)
                        KvRow("Executable", game.executableName)
                        KvRow("Architectures", game.architectures)
                        KvRow("Min iOS", game.minOsVersion)
                        KvRow("FairPlay DRM", if (game.isFairPlayEncrypted) "ENCRYPTED (cryptid=${game.cryptId})" else "Unencrypted (cryptid=0)")
                        KvRow("Segments", game.segmentsJoined.ifBlank { "None parsed" })
                        KvRow("SHA-256", game.executableSha256.take(28) + if (game.executableSha256.length > 28) "…" else "")
                    }
                }
            }

            item {
                TelemetryCard {
                    Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
                        Text("Directory Storage Breakdown", style = MaterialTheme.typography.titleMedium, color = CyanTelemetry)
                        KvRow("app/ (Bundle)", StorageLayout.formatBytes(storage.appBytes))
                        KvRow("data/", StorageLayout.formatBytes(storage.dataBytes))
                        KvRow("documents/", StorageLayout.formatBytes(storage.documentsBytes))
                        KvRow("library/", StorageLayout.formatBytes(storage.libraryBytes))
                        KvRow("cache/", StorageLayout.formatBytes(storage.cacheBytes))
                        KvRow("saves/", StorageLayout.formatBytes(storage.savesBytes))
                        KvRow("resources/", StorageLayout.formatBytes(storage.resourcesBytes))
                        KvRow("config/ & logs/", StorageLayout.formatBytes(storage.configBytes + storage.logsBytes))
                        KvRow("Total", StorageLayout.formatBytes(storage.totalBytes))
                    }
                }
            }

            item {
                Text("12-Step Compatibility & Launch Audit", style = MaterialTheme.typography.titleLarge, color = TextPrimary)
            }

            items(preflightSteps, key = { it.id }) { item ->
                Surface(
                    color = SurfaceLevel2,
                    shape = RoundedCornerShape(12.dp),
                    border = BorderStroke(1.dp, OutlineSubtle),
                    modifier = Modifier.fillMaxWidth()
                ) {
                    Column(modifier = Modifier.padding(12.dp), verticalArrangement = Arrangement.spacedBy(4.dp)) {
                        Row(
                            modifier = Modifier.fillMaxWidth(),
                            horizontalArrangement = Arrangement.SpaceBetween,
                            verticalAlignment = Alignment.CenterVertically
                        ) {
                            Text("${item.stepNumber}. ${item.title}", style = MaterialTheme.typography.titleSmall, color = TextPrimary, modifier = Modifier.weight(1f))
                            StatusBadge(item.status)
                        }
                        Text(item.summary, style = MaterialTheme.typography.bodySmall, color = TextSecondary)
                        Text(item.detail, style = MaterialTheme.typography.labelSmall, color = TextMuted)
                    }
                }
            }

            if (classified.isNotEmpty()) {
                item {
                    TelemetryCard {
                        Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
                            Text("Framework Gap Breakdown (${classified.size} dylibs)", style = MaterialTheme.typography.titleMedium, color = RoyalVioletBright)
                            groupedByCategory.forEach { (cat, list) ->
                                Row(
                                    modifier = Modifier.fillMaxWidth(),
                                    horizontalArrangement = Arrangement.SpaceBetween,
                                    verticalAlignment = Alignment.CenterVertically
                                ) {
                                    Text(cat, style = MaterialTheme.typography.bodySmall, color = TextPrimary)
                                    TextPill("${list.size} lib(s)", accent = if (list.first().status == CheckStatus.BLOCKED) StatusBlocked else StatusWarn)
                                }
                            }
                        }
                    }
                }

                item {
                    TelemetryCard {
                        Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                            Text("Linked Dynamic Libraries (${classified.size})", style = MaterialTheme.typography.titleMedium, color = RoyalVioletBright)
                            classified.forEach { lib ->
                                Column(verticalArrangement = Arrangement.spacedBy(2.dp)) {
                                    Row(
                                        modifier = Modifier.fillMaxWidth(),
                                        horizontalArrangement = Arrangement.SpaceBetween,
                                        verticalAlignment = Alignment.CenterVertically
                                    ) {
                                        Text(lib.shortName, style = MaterialTheme.typography.labelMedium, color = ElectricBlueBright, modifier = Modifier.weight(1f))
                                        StatusBadge(lib.status, lib.category.substringBefore(" /"))
                                    }
                                    Text(lib.note, style = MaterialTheme.typography.labelSmall, color = TextMuted)
                                }
                            }
                        }
                    }
                }
            }
        }
    }
}

@Composable
fun LaunchDiagnosticsOverlayScreen(
    state: LaunchSessionUiState,
    onOpenNativeDocs: () -> Unit,
    onRerunLaunch: (() -> Unit)? = null,
    onBack: () -> Unit
) {
    BackHandler(onBack = onBack)
    val context = androidx.compose.ui.platform.LocalContext.current

    Column(modifier = Modifier.fillMaxSize()) {
        OverlayTopBar(
            title = "Execution Diagnostics",
            subtitle = state.game?.title ?: "Native Launch Session",
            onBack = onBack,
            trailing = {
                state.outcome?.let { outcome ->
                    Row(verticalAlignment = Alignment.CenterVertically) {
                        IconButton(
                            onClick = {
                                val clipboard = context.getSystemService(Context.CLIPBOARD_SERVICE) as ClipboardManager
                                val clip = ClipData.newPlainText(
                                    "LOKO2K Trace: ${state.game?.title ?: "Game"}",
                                    outcome.report
                                )
                                clipboard.setPrimaryClip(clip)
                                Toast.makeText(context, "Execution report copied", Toast.LENGTH_SHORT).show()
                            },
                            modifier = Modifier.testTag("copy_diagnostics_button")
                        ) {
                            Icon(
                                imageVector = Icons.Filled.ContentCopy,
                                contentDescription = "Copy trace report",
                                tint = CyanTelemetry
                            )
                        }
                        IconButton(
                            onClick = {
                                val sendIntent = android.content.Intent(android.content.Intent.ACTION_SEND).apply {
                                    type = "text/plain"
                                    putExtra(android.content.Intent.EXTRA_SUBJECT, "LOKO2K Trace: ${state.game?.title ?: "Game"}")
                                    putExtra(android.content.Intent.EXTRA_TEXT, outcome.report)
                                }
                                context.startActivity(
                                    android.content.Intent.createChooser(sendIntent, "Share Execution Trace")
                                )
                            },
                            modifier = Modifier.testTag("share_diagnostics_button")
                        ) {
                            Icon(
                                imageVector = Icons.Filled.Share,
                                contentDescription = "Share trace report",
                                tint = ElectricBlueBright
                            )
                        }
                    }
                }
            }
        )

        LazyColumn(
            modifier = Modifier.fillMaxSize(),
            contentPadding = PaddingValues(16.dp),
            verticalArrangement = Arrangement.spacedBy(12.dp)
        ) {
            item {
                LiveVulkanViewportCard(ownerId = "launch_diag")
            }

            if (state.isLaunching) {
                item {
                    TelemetryCard {
                        Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                            Text("Running preflight audit & invoking EmulatorBridge JNI…", style = MaterialTheme.typography.titleSmall, color = TextPrimary)
                            LinearProgressIndicator(
                                modifier = Modifier
                                    .fillMaxWidth()
                                    .height(6.dp),
                                color = ElectricBlue,
                                trackColor = SurfaceHighest
                            )
                        }
                    }
                }
            }

            state.outcome?.let { outcome ->
                item {
                    val tracedRealEntry = outcome.report.contains("Executed=")
                    val cardAccent = when {
                        outcome.executed -> StatusPass
                        tracedRealEntry -> StatusWarn
                        else -> StatusFail
                    }
                    TelemetryCard(
                        borderColor = cardAccent.copy(alpha = 0.6f)
                    ) {
                        Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                            Row(
                                modifier = Modifier.fillMaxWidth(),
                                horizontalArrangement = Arrangement.SpaceBetween,
                                verticalAlignment = Alignment.CenterVertically
                            ) {
                                Text(outcome.statusLabel, style = MaterialTheme.typography.titleLarge, color = cardAccent, modifier = Modifier.weight(1f))
                                Row(horizontalArrangement = Arrangement.spacedBy(6.dp)) {
                                    TextPill("v${BuildConfig.VERSION_NAME}", accent = CyanTelemetry)
                                    TextPill("exit=${outcome.exitCode}", accent = cardAccent)
                                }
                            }
                            if (tracedRealEntry && !outcome.executed) {
                                Text(
                                    "Live Vulkan 1.1 UI/2D draw pipeline is active on real ARM64 code. Full 3D shaders and remaining iOS framework shims are still in progress.",
                                    style = MaterialTheme.typography.labelSmall,
                                    color = CyanTelemetry
                                )
                            }
                            androidx.compose.foundation.text.selection.SelectionContainer {
                                Text(outcome.report, style = MaterialTheme.typography.bodySmall, color = TextSecondary)
                            }
                            if (onRerunLaunch != null && !state.isLaunching) {
                                SecondaryActionButton(
                                    text = "Re-Run with Live Surface",
                                    icon = Icons.Filled.Refresh,
                                    onClick = onRerunLaunch,
                                    modifier = Modifier.fillMaxWidth(),
                                    testTag = "rerun_live_surface_button"
                                )
                            }
                            if (!outcome.executed) {
                                SecondaryActionButton(
                                    text = "View Native Engine Build Guide",
                                    icon = Icons.Filled.Build,
                                    onClick = onOpenNativeDocs,
                                    modifier = Modifier.fillMaxWidth()
                                )
                            }
                        }
                    }
                }
            }

            items(state.preflightSteps, key = { it.id }) { step ->
                Surface(
                    color = SurfaceLevel2,
                    shape = RoundedCornerShape(8.dp),
                    border = BorderStroke(1.dp, OutlineSubtle),
                    modifier = Modifier.fillMaxWidth()
                ) {
                    Column(modifier = Modifier.padding(12.dp), verticalArrangement = Arrangement.spacedBy(3.dp)) {
                        Row(
                            modifier = Modifier.fillMaxWidth(),
                            horizontalArrangement = Arrangement.SpaceBetween,
                            verticalAlignment = Alignment.CenterVertically
                        ) {
                            Text("${step.stepNumber}. ${step.title}", style = MaterialTheme.typography.titleSmall, color = TextPrimary, modifier = Modifier.weight(1f))
                            StatusBadge(step.status)
                        }
                        Text(step.summary, style = MaterialTheme.typography.bodySmall, color = TextSecondary)
                    }
                }
            }
        }
    }
}

@Composable
fun SystemInfoOverlayScreen(
    telemetry: DeviceTelemetry?,
    networkMode: com.example.core.model.NetworkMode = com.example.core.model.NetworkMode.OFFLINE,
    onRefresh: () -> Unit,
    onBack: () -> Unit
) {
    BackHandler(onBack = onBack)

    Column(modifier = Modifier.fillMaxSize()) {
        OverlayTopBar(
            title = "System Information",
            subtitle = "Live Android hardware & Vulkan probe",
            onBack = onBack,
            trailing = {
                IconButton(onClick = onRefresh) {
                    Icon(Icons.Filled.Refresh, contentDescription = "Refresh telemetry", tint = ElectricBlueBright)
                }
            }
        )

        LazyColumn(
            modifier = Modifier.fillMaxSize(),
            contentPadding = PaddingValues(16.dp),
            verticalArrangement = Arrangement.spacedBy(12.dp)
        ) {
            if (telemetry != null) {
                item {
                    TelemetryCard {
                        Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
                            Text("Host Device", style = MaterialTheme.typography.titleMedium, color = ElectricBlueBright)
                            KvRow("Device", "${telemetry.manufacturer} ${telemetry.model}")
                            KvRow("Android", "${telemetry.androidVersion} (API ${telemetry.sdkInt})")
                            KvRow("Android 14+ Target", if (telemetry.isAndroid14Plus) "YES" else "NO (API < 34)")
                            KvRow("ABIs", telemetry.supportedAbis.joinToString())
                            KvRow("CPU Cores", "${telemetry.cpuCoreCount}")
                            KvRow("RAM", "${StorageLayout.formatBytes(telemetry.availableRamBytes)} free / ${StorageLayout.formatBytes(telemetry.totalRamBytes)}")
                            KvRow("Storage", "${StorageLayout.formatBytes(telemetry.availableStorageBytes)} free / ${StorageLayout.formatBytes(telemetry.totalStorageBytes)}")
                        }
                    }
                }
                item {
                    TelemetryCard {
                        Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
                            Text("Graphics & Audio", style = MaterialTheme.typography.titleMedium, color = RoyalVioletBright)
                            KvRow("Vulkan Supported", if (telemetry.vulkanSupported) "YES" else "NO")
                            KvRow("Vulkan Version", telemetry.vulkanVersionString)
                            KvRow("Vulkan Level", "${telemetry.vulkanHardwareLevel}")
                            KvRow("Audio Sample Rate", "${telemetry.audioSampleRateHz} Hz")
                            KvRow("Audio Buffer", "${telemetry.audioFramesPerBuffer} frames")
                            KvRow("Controllers", if (telemetry.connectedControllers.isEmpty()) "None detected" else telemetry.connectedControllers.joinToString())
                        }
                    }
                }
                item {
                    val net = telemetry.networkStatus
                    TelemetryCard {
                        Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
                            Text("Network & Wi-Fi", style = MaterialTheme.typography.titleMedium, color = CyanTelemetry)
                            KvRow("Emulator Policy", networkMode.label)
                            KvRow("Android Transport", net?.transportLabel ?: "Unknown")
                            KvRow("Internet Validated", if (net?.isValidated == true) "YES" else "NO")
                            Text(
                                "Wi-Fi mode only reflects real Android connectivity; Apple Arcade, GameKit, and iCloud servers are not spoofed.",
                                style = MaterialTheme.typography.labelSmall,
                                color = TextMuted
                            )
                        }
                    }
                }
                item {
                    TelemetryCard(borderColor = (if (telemetry.nativeLibraryLoaded) StatusPass else StatusWarn).copy(alpha = 0.5f)) {
                        Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
                            Text("JNI Native Bridge", style = MaterialTheme.typography.titleMedium, color = if (telemetry.nativeLibraryLoaded) StatusPass else StatusWarn)
                            KvRow("Library", "lib${EmulatorBridge.LIBRARY_NAME}.so")
                            KvRow("Loaded", if (telemetry.nativeLibraryLoaded) "YES" else "NO")
                            KvRow("Version", EmulatorBridge.getEngineVersionSafe())
                            KvRow("Native Vulkan Probe", EmulatorBridge.probeVulkanSafe())
                            telemetry.nativeLibraryError?.let { err ->
                                Text(err, style = MaterialTheme.typography.labelSmall, color = TextMuted)
                            }
                        }
                    }
                }
            }
        }
    }
}

@Composable
fun NativeArchitectureOverlayScreen(
    onBack: () -> Unit
) {
    BackHandler(onBack = onBack)

    val modules = listOf(
        Triple("CMakeLists.txt", "PASS", "C++17 build script targeting arm64-v8a with Vulkan & AAudio linking."),
        Triple("macho_loader.cpp", "WARN", "Real Mach-O 64-bit / Fat header, LC_SEGMENT_64 mapper, LC_SYMTAB, LC_DYLD_CHAINED_FIXUPS import reader, and FairPlay cryptid audit. Rebase/bind patching pending."),
        Triple("arm64_engine.cpp", "WARN", "mmap() guest arena, X0-X30/SP/PSTATE state, A64 interpreter (NOP/HINT/RET/BR/BLR/B/BL/ADR/ADRP/MOV/MOVZ/MOVN/MOVK/ADD/SUB/ADDS/SUBS/CBZ/CBNZ/STP/LDP/LDR/STR/SVC) with honest trap-on-unimplemented."),
        Triple("ios_runtime.cpp", "BLOCKED", "Audits /System/Library & /usr/lib dependencies; Objective-C, Foundation, UIKit, and GameKit shims unimplemented."),
        Triple("metal_vulkan_backend.cpp", "BLOCKED", "Vulkan loader version probe; Metal AIR→SPIR-V translator and MTLCommandQueue/pipeline layer missing."),
        Triple("audio_engine.cpp", "PASS", "Real AAudio low-latency stereo PCM float stream open/close lifecycle."),
        Triple("emulator_bridge_jni.cpp", "PASS", "Real JNI exports mapped to com.example.nativebridge.EmulatorBridge.")
    )

    Column(modifier = Modifier.fillMaxSize()) {
        OverlayTopBar(
            title = "Native Engine Architecture",
            subtitle = "app/src/main/cpp/ C++17 NDK modules & gaps",
            onBack = onBack
        )

        LazyColumn(
            modifier = Modifier.fillMaxSize(),
            contentPadding = PaddingValues(16.dp),
            verticalArrangement = Arrangement.spacedBy(12.dp)
        ) {
            item {
                TelemetryCard(borderColor = StatusBlocked.copy(alpha = 0.45f)) {
                    Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
                        Text("Why Isn't libloko2k_engine.so Precompiled Here?", style = MaterialTheme.typography.titleMedium, color = StatusBlocked)
                        Text(
                            "This build environment does not have Android NDK or CMake installed. Rather than faking emulation in Kotlin or JS, LOKO2K ships the complete modular C++17 source under app/src/main/cpp/ and exact local integration steps in BUILD_NATIVE_ENGINE.md.",
                            style = MaterialTheme.typography.bodySmall,
                            color = TextSecondary
                        )
                    }
                }
            }

            items(modules) { (file, st, desc) ->
                val status = when (st) {
                    "PASS" -> CheckStatus.PASS
                    "WARN" -> CheckStatus.WARN
                    else -> CheckStatus.BLOCKED
                }
                Surface(
                    color = SurfaceLevel2,
                    shape = RoundedCornerShape(8.dp),
                    border = BorderStroke(1.dp, OutlineSubtle),
                    modifier = Modifier.fillMaxWidth()
                ) {
                    Column(modifier = Modifier.padding(12.dp), verticalArrangement = Arrangement.spacedBy(4.dp)) {
                        Row(
                            modifier = Modifier.fillMaxWidth(),
                            horizontalArrangement = Arrangement.SpaceBetween,
                            verticalAlignment = Alignment.CenterVertically
                        ) {
                            Text(file, style = MaterialTheme.typography.labelMedium, color = ElectricBlueBright)
                            StatusBadge(status, if (st == "PASS") "READY" else if (st == "WARN") "PARTIAL" else "GAP")
                        }
                        Text(desc, style = MaterialTheme.typography.bodySmall, color = TextSecondary)
                    }
                }
            }

            item {
                TelemetryCard {
                    Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
                        Text("Required for Commercial NBA 2K26 Arcade", style = MaterialTheme.typography.titleMedium, color = StatusWarn)
                        Text("1. Decrypted ARM64 Mach-O (FairPlay cryptid=0)", style = MaterialTheme.typography.bodySmall, color = TextSecondary)
                        Text("2. Full A64 / NEON / FP16 JIT engine (e.g., Dynarmic)", style = MaterialTheme.typography.bodySmall, color = TextSecondary)
                        Text("3. Complete dyld rebase/bind linker + objc_msgSend runtime", style = MaterialTheme.typography.bodySmall, color = TextSecondary)
                        Text("4. Clean-room Foundation, UIKit, AVFoundation & GameKit shims", style = MaterialTheme.typography.bodySmall, color = TextSecondary)
                        Text("5. Metal AIR → SPIR-V shader translator & CAMetalLayer swapchain", style = MaterialTheme.typography.bodySmall, color = TextSecondary)
                    }
                }
            }
        }
    }
}

@Composable
private fun LiveVulkanViewportCard(
    ownerId: String,
    modifier: Modifier = Modifier
) {
    var surfaceStatus by androidx.compose.runtime.remember {
        androidx.compose.runtime.mutableStateOf("Waiting for ANativeWindow surface…")
    }
    var surfaceReady by androidx.compose.runtime.remember {
        androidx.compose.runtime.mutableStateOf(false)
    }

    DisposableEffect(ownerId) {
        onDispose {
            EmulatorBridge.detachSurfaceSafe(ownerId)
        }
    }

    Surface(
        color = SurfaceLevel3,
        shape = RoundedCornerShape(10.dp),
        border = BorderStroke(
            1.dp,
            if (surfaceReady) StatusPass.copy(alpha = 0.55f) else OutlineSubtle
        ),
        modifier = modifier.fillMaxWidth()
    ) {
        Column(
            modifier = Modifier.padding(8.dp),
            verticalArrangement = Arrangement.spacedBy(6.dp)
        ) {
            Row(
                modifier = Modifier.fillMaxWidth(),
                horizontalArrangement = Arrangement.SpaceBetween,
                verticalAlignment = Alignment.CenterVertically
            ) {
                Text(
                    text = "Live Vulkan 1.1 Viewport",
                    style = MaterialTheme.typography.labelMedium,
                    color = if (surfaceReady) StatusPass else StatusWarn
                )
                Text(
                    text = if (surfaceReady) "SWAPCHAIN ON" else "DETACHED",
                    style = MaterialTheme.typography.labelSmall,
                    color = if (surfaceReady) StatusPass else TextMuted
                )
            }
            AndroidView(
                factory = { ctx ->
                    SurfaceView(ctx).apply {
                        holder.addCallback(object : SurfaceHolder.Callback {
                            override fun surfaceCreated(holder: SurfaceHolder) {
                                surfaceStatus = "Surface created; binding VkSwapchainKHR…"
                            }

                            override fun surfaceChanged(
                                holder: SurfaceHolder,
                                format: Int,
                                width: Int,
                                height: Int
                            ) {
                                val res = EmulatorBridge.attachSurfaceSafe(holder.surface, ownerId, width, height)
                                surfaceStatus = res
                                surfaceReady = res.contains("READY")
                            }

                            override fun surfaceDestroyed(holder: SurfaceHolder) {
                                EmulatorBridge.detachSurfaceSafe(ownerId)
                                surfaceReady = false
                                surfaceStatus = "Surface detached"
                            }
                        })
                    }
                },
                modifier = Modifier
                    .fillMaxWidth()
                    .height(140.dp)
                    .clip(RoundedCornerShape(8.dp))
                    .testTag("vulkan_surface_view")
            )
            Text(
                text = if (surfaceReady) "$surfaceStatus · live Vulkan 1.1 draw pipeline" else surfaceStatus,
                style = MaterialTheme.typography.labelSmall,
                color = TextSecondary,
                modifier = Modifier.testTag("vulkan_surface_status")
            )
        }
    }
}

@Composable
fun FullscreenLaunchViewport(
    gameTitle: String,
    onClose: () -> Unit
) {
    BackHandler(onBack = onClose)

    val context = LocalContext.current
    val view = LocalView.current
    var surfaceReady by androidx.compose.runtime.remember {
        androidx.compose.runtime.mutableStateOf(false)
    }

    DisposableEffect(Unit) {
        val activity = context.findActivity()
        val window = activity?.window
        val prevOrientation = activity?.requestedOrientation ?: ActivityInfo.SCREEN_ORIENTATION_UNSPECIFIED
        val prevCutoutMode = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P && window != null) {
            window.attributes.layoutInDisplayCutoutMode
        } else {
            0
        }

        activity?.requestedOrientation = ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE
        if (window != null) {
            window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
                val attrs = window.attributes
                attrs.layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES
                window.attributes = attrs
            }
            val controller = WindowCompat.getInsetsController(window, view)
            controller.systemBarsBehavior = WindowInsetsControllerCompat.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
            controller.hide(WindowInsetsCompat.Type.systemBars())
        }

        onDispose {
            EmulatorBridge.detachSurfaceSafe("launch_fullscreen")
            if (window != null) {
                window.clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
                    val attrs = window.attributes
                    attrs.layoutInDisplayCutoutMode = prevCutoutMode
                    window.attributes = attrs
                }
                WindowCompat.getInsetsController(window, view).show(WindowInsetsCompat.Type.systemBars())
            }
            activity?.requestedOrientation = prevOrientation
        }
    }

    Box(
        modifier = Modifier
            .fillMaxSize()
            .background(Color.Black)
            .testTag("fullscreen_launch_container")
    ) {
        AndroidView(
            factory = { ctx ->
                SurfaceView(ctx).apply {
                    holder.addCallback(object : SurfaceHolder.Callback {
                        override fun surfaceCreated(holder: SurfaceHolder) = Unit

                        override fun surfaceChanged(
                            holder: SurfaceHolder,
                            format: Int,
                            width: Int,
                            height: Int
                        ) {
                            val res = EmulatorBridge.attachSurfaceSafe(
                                surface = holder.surface,
                                ownerId = "launch_fullscreen",
                                width = width,
                                height = height
                            )
                            surfaceReady = res.contains("READY")
                        }

                        override fun surfaceDestroyed(holder: SurfaceHolder) {
                            EmulatorBridge.detachSurfaceSafe("launch_fullscreen")
                            surfaceReady = false
                        }
                    })
                }
            },
            modifier = Modifier
                .fillMaxSize()
                .testTag("fullscreen_vulkan_surface")
        )

        Surface(
            color = Color(0x880B0C10),
            shape = CircleShape,
            border = BorderStroke(0.8.dp, Color.White.copy(alpha = 0.16f)),
            modifier = Modifier
                .align(Alignment.BottomStart)
                .padding(horizontal = 20.dp, vertical = 14.dp)
        ) {
            Row(
                modifier = Modifier.padding(horizontal = 12.dp, vertical = 6.dp),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(8.dp)
            ) {
                CircularProgressIndicator(
                    modifier = Modifier.size(12.dp),
                    strokeWidth = 1.8.dp,
                    color = if (surfaceReady) StatusPass else CyanTelemetry
                )
                Text(
                    text = if (surfaceReady) "$gameTitle • LIVE" else "Preparing landscape viewport…",
                    style = MaterialTheme.typography.labelSmall,
                    color = Color.White.copy(alpha = 0.85f)
                )
            }
        }

        Surface(
            color = Color(0x7A0B0C10),
            shape = CircleShape,
            border = BorderStroke(0.8.dp, Color.White.copy(alpha = 0.18f)),
            modifier = Modifier
                .align(Alignment.TopEnd)
                .padding(horizontal = 16.dp, vertical = 12.dp)
        ) {
            IconButton(
                onClick = onClose,
                modifier = Modifier.testTag("exit_fullscreen_launch_button")
            ) {
                Icon(
                    imageVector = Icons.Filled.Close,
                    contentDescription = "Exit fullscreen launch",
                    tint = Color.White.copy(alpha = 0.88f),
                    modifier = Modifier.size(20.dp)
                )
            }
        }
    }
}

private tailrec fun Context.findActivity(): Activity? = when (this) {
    is Activity -> this
    is ContextWrapper -> baseContext.findActivity()
    else -> null
}

@Composable
private fun KvRow(label: String, value: String) {
    Row(
        modifier = Modifier.fillMaxWidth(),
        horizontalArrangement = Arrangement.SpaceBetween
    ) {
        Text(label, style = MaterialTheme.typography.bodySmall, color = TextMuted)
        Spacer(Modifier.size(12.dp))
        Text(value, style = MaterialTheme.typography.labelSmall, color = TextPrimary)
    }
}
