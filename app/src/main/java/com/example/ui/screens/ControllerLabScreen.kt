package com.example.ui.screens

import androidx.activity.compose.BackHandler
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.gestures.detectDragGestures
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.offset
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.Gamepad
import androidx.compose.material.icons.filled.SportsBasketball
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Slider
import androidx.compose.material3.SliderDefaults
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableFloatStateOf
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.alpha
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.platform.testTag
import androidx.compose.ui.unit.IntOffset
import androidx.compose.ui.unit.dp
import com.example.core.model.CheckStatus
import com.example.core.model.DeviceTelemetry
import com.example.data.local.EmulatorConfigEntity
import com.example.nativebridge.EmulatorBridge
import com.example.ui.components.StatusBadge
import com.example.ui.components.TelemetryCard
import com.example.ui.theme.CyanTelemetry
import com.example.ui.theme.ElectricBlue
import com.example.ui.theme.ElectricBlueBright
import com.example.ui.theme.ObsidianBg
import com.example.ui.theme.OutlineSubtle
import com.example.ui.theme.RoyalViolet
import com.example.ui.theme.RoyalVioletBright
import com.example.ui.theme.SurfaceLevel2
import com.example.ui.theme.SurfaceLevel3
import com.example.ui.theme.TextMuted
import com.example.ui.theme.TextPrimary
import com.example.ui.theme.TextSecondary
import kotlin.math.roundToInt

/**
 * Interactive NBA 2K26 basketball virtual controller layout and live input tester.
 * Dispatches real state changes into EmulatorBridge.sendInputSafe(...) when active.
 */
@Composable
fun ControllerLabScreen(
    config: EmulatorConfigEntity,
    telemetry: DeviceTelemetry?,
    onUpdateConfig: ((EmulatorConfigEntity) -> EmulatorConfigEntity) -> Unit,
    onBack: () -> Unit
) {
    BackHandler(onBack = onBack)

    var activeButtonLabel by remember { mutableStateOf("Idle") }
    var buttonMask by remember { mutableIntStateOf(0) }
    var stickX by remember { mutableFloatStateOf(0f) }
    var stickY by remember { mutableFloatStateOf(0f) }

    fun pressAction(bit: Int, label: String) {
        buttonMask = buttonMask xor (1 shl bit)
        activeButtonLabel = label
        EmulatorBridge.sendInputSafe(buttonMask, stickX, stickY, 0f, 0f)
    }

    Column(modifier = Modifier.fillMaxSize()) {
        OverlayTopBar(
            title = "Basketball Controller Lab",
            subtitle = "NBA 2K26 virtual overlay & Bluetooth gamepad monitor",
            onBack = onBack
        )

        LazyColumn(
            modifier = Modifier.fillMaxSize(),
            contentPadding = PaddingValues(16.dp),
            verticalArrangement = Arrangement.spacedBy(12.dp)
        ) {
            item {
                TelemetryCard {
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        verticalAlignment = Alignment.CenterVertically,
                        horizontalArrangement = Arrangement.spacedBy(10.dp)
                    ) {
                        Icon(Icons.Filled.Gamepad, contentDescription = null, tint = RoyalVioletBright)
                        Column(modifier = Modifier.weight(1f)) {
                            Text("External Controllers (Bluetooth / USB)", style = MaterialTheme.typography.titleSmall, color = TextPrimary)
                            Text(
                                telemetry?.connectedControllers?.takeIf { it.isNotEmpty() }?.joinToString()
                                    ?: "No external gamepad connected. Touchscreen layout active.",
                                style = MaterialTheme.typography.bodySmall,
                                color = TextSecondary
                            )
                        }
                        StatusBadge(
                            if (telemetry?.connectedControllers?.isNotEmpty() == true) CheckStatus.PASS else CheckStatus.PENDING,
                            "${telemetry?.connectedControllers?.size ?: 0} BT"
                        )
                    }
                }
            }

            // Interactive Basketball Virtual Controller Surface
            item {
                Surface(
                    modifier = Modifier
                        .fillMaxWidth()
                        .height(250.dp),
                    shape = RoundedCornerShape(18.dp),
                    color = ObsidianBg,
                    border = BorderStroke(1.dp, ElectricBlue.copy(alpha = 0.4f))
                ) {
                    Column(
                        modifier = Modifier
                            .fillMaxSize()
                            .padding(14.dp),
                        verticalArrangement = Arrangement.SpaceBetween
                    ) {
                        Row(
                            modifier = Modifier.fillMaxWidth(),
                            horizontalArrangement = Arrangement.SpaceBetween,
                            verticalAlignment = Alignment.CenterVertically
                        ) {
                            Row(
                                verticalAlignment = Alignment.CenterVertically,
                                horizontalArrangement = Arrangement.spacedBy(6.dp)
                            ) {
                                Icon(Icons.Filled.SportsBasketball, contentDescription = null, tint = RoyalVioletBright, modifier = Modifier.size(16.dp))
                                Text("NBA 2K26 Touch Layout", style = MaterialTheme.typography.labelMedium, color = TextSecondary)
                            }
                            Text(
                                "Input: $activeButtonLabel (0x${buttonMask.toString(16).uppercase()})",
                                style = MaterialTheme.typography.labelSmall,
                                color = CyanTelemetry
                            )
                        }

                        Row(
                            modifier = Modifier
                                .fillMaxWidth()
                                .alpha(config.virtualOverlayOpacity),
                            horizontalArrangement = Arrangement.SpaceBetween,
                            verticalAlignment = Alignment.CenterVertically
                        ) {
                            // Draggable Virtual Left Analog Stick
                            Column(horizontalAlignment = Alignment.CenterHorizontally) {
                                Box(
                                    modifier = Modifier
                                        .size((110 * config.customButtonScale).dp)
                                        .clip(CircleShape)
                                        .background(SurfaceLevel2)
                                        .pointerInput(config.controlSensitivity) {
                                            detectDragGestures(
                                                onDragEnd = {
                                                    stickX = 0f
                                                    stickY = 0f
                                                    EmulatorBridge.sendInputSafe(buttonMask, 0f, 0f, 0f, 0f)
                                                },
                                                onDragCancel = {
                                                    stickX = 0f
                                                    stickY = 0f
                                                }
                                            ) { change, dragAmount ->
                                                change.consume()
                                                stickX = (stickX + dragAmount.x / 60f * config.controlSensitivity).coerceIn(-1f, 1f)
                                                stickY = (stickY + dragAmount.y / 60f * config.controlSensitivity).coerceIn(-1f, 1f)
                                                activeButtonLabel = "Move (${"%.1f".format(stickX)}, ${"%.1f".format(stickY)})"
                                                EmulatorBridge.sendInputSafe(buttonMask, stickX, stickY, 0f, 0f)
                                            }
                                        },
                                    contentAlignment = Alignment.Center
                                ) {
                                    Box(
                                        modifier = Modifier
                                            .offset {
                                                IntOffset((stickX * 32).roundToInt(), (stickY * 32).roundToInt())
                                            }
                                            .size(48.dp)
                                            .clip(CircleShape)
                                            .background(ElectricBlue.copy(alpha = 0.65f))
                                    )
                                }
                                Spacer(Modifier.height(4.dp))
                                Text("L-STICK", style = MaterialTheme.typography.labelSmall, color = TextMuted)
                            }

                            // Basketball Action Buttons Cluster
                            Column(
                                horizontalAlignment = Alignment.CenterHorizontally,
                                verticalArrangement = Arrangement.spacedBy(8.dp)
                            ) {
                                Row(horizontalArrangement = Arrangement.spacedBy(10.dp)) {
                                    PadButton("SHOOT", RoyalViolet, (buttonMask and (1 shl 0)) != 0, "btn_shoot") {
                                        pressAction(0, "SHOOT / DUNK")
                                    }
                                    PadButton("TURBO", CyanTelemetry, (buttonMask and (1 shl 1)) != 0, "btn_turbo") {
                                        pressAction(1, "TURBO / SPRINT")
                                    }
                                }
                                Row(horizontalArrangement = Arrangement.spacedBy(10.dp)) {
                                    PadButton("PASS", ElectricBlueBright, (buttonMask and (1 shl 2)) != 0, "btn_pass") {
                                        pressAction(2, "PASS / SWITCH")
                                    }
                                    PadButton("BLOCK", Color(0xFFF59E0B), (buttonMask and (1 shl 3)) != 0, "btn_block") {
                                        pressAction(3, "BLOCK / STEAL")
                                    }
                                }
                            }
                        }

                        Text(
                            "Note: Input harness forwards to native EmulatorBridge.nativeSendInput() when libloko2k_engine.so is active.",
                            style = MaterialTheme.typography.labelSmall,
                            color = TextMuted
                        )
                    }
                }
            }

            // Sensitivity, Opacity, Scale Controls
            item {
                TelemetryCard {
                    Column(verticalArrangement = Arrangement.spacedBy(10.dp)) {
                        Text("Layout Calibration", style = MaterialTheme.typography.titleMedium, color = ElectricBlueBright)
                        LabeledSlider(
                            label = "Stick Sensitivity",
                            valueText = "${"%.2f".format(config.controlSensitivity)}×",
                            value = config.controlSensitivity,
                            range = 0.5f..2.0f,
                            onChange = { v -> onUpdateConfig { it.copy(controlSensitivity = v) } }
                        )
                        LabeledSlider(
                            label = "Overlay Opacity",
                            valueText = "${(config.virtualOverlayOpacity * 100).roundToInt()}%",
                            value = config.virtualOverlayOpacity,
                            range = 0.35f..1.0f,
                            onChange = { v -> onUpdateConfig { it.copy(virtualOverlayOpacity = v) } }
                        )
                        LabeledSlider(
                            label = "Stick / Button Scale",
                            valueText = "${"%.2f".format(config.customButtonScale)}×",
                            value = config.customButtonScale,
                            range = 0.8f..1.25f,
                            onChange = { v -> onUpdateConfig { it.copy(customButtonScale = v) } }
                        )
                    }
                }
            }
        }
    }
}

@Composable
private fun PadButton(
    label: String,
    accent: Color,
    active: Boolean,
    testTag: String,
    onClick: () -> Unit
) {
    Surface(
        modifier = Modifier
            .size(64.dp)
            .clip(CircleShape)
            .clickable(onClick = onClick)
            .testTag(testTag),
        shape = CircleShape,
        color = if (active) accent.copy(alpha = 0.5f) else SurfaceLevel3,
        border = BorderStroke(2.dp, accent.copy(alpha = if (active) 1f else 0.65f))
    ) {
        Box(contentAlignment = Alignment.Center) {
            Text(label, style = MaterialTheme.typography.labelSmall, color = TextPrimary)
        }
    }
}

@Composable
private fun LabeledSlider(
    label: String,
    valueText: String,
    value: Float,
    range: ClosedFloatingPointRange<Float>,
    onChange: (Float) -> Unit
) {
    Column {
        Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.SpaceBetween) {
            Text(label, style = MaterialTheme.typography.bodyMedium, color = TextPrimary)
            Text(valueText, style = MaterialTheme.typography.labelMedium, color = ElectricBlueBright)
        }
        Slider(
            value = value,
            onValueChange = onChange,
            valueRange = range,
            colors = SliderDefaults.colors(thumbColor = ElectricBlueBright, activeTrackColor = ElectricBlue)
        )
    }
}
