package com.example.ui.theme

import android.app.Activity
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Shapes
import androidx.compose.material3.darkColorScheme
import androidx.compose.runtime.Composable
import androidx.compose.runtime.SideEffect
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalView
import androidx.compose.ui.unit.dp
import androidx.core.view.WindowCompat

private val Loko2kDarkColorScheme = darkColorScheme(
    primary = ElectricBlue,
    onPrimary = Color.White,
    primaryContainer = ElectricBlueContainer,
    onPrimaryContainer = ElectricBlueBright,
    secondary = RoyalViolet,
    onSecondary = ObsidianBg,
    secondaryContainer = RoyalVioletContainer,
    onSecondaryContainer = RoyalVioletBright,
    tertiary = CyanTelemetry,
    onTertiary = ObsidianBg,
    background = ObsidianBg,
    onBackground = TextPrimary,
    surface = SurfaceLevel1,
    onSurface = TextPrimary,
    surfaceVariant = SurfaceLevel2,
    onSurfaceVariant = TextSecondary,
    surfaceContainerLowest = ObsidianBg,
    surfaceContainerLow = SurfaceLevel1,
    surfaceContainer = SurfaceLevel2,
    surfaceContainerHigh = SurfaceLevel3,
    surfaceContainerHighest = SurfaceHighest,
    outline = OutlineSubtle,
    outlineVariant = OutlineStrong,
    error = StatusFail,
    onError = Color.White,
    errorContainer = StatusFailContainer,
    onErrorContainer = StatusFail
)

// Smooth iOS squircle-inspired corner radii
val Loko2kShapes = Shapes(
    extraSmall = RoundedCornerShape(8.dp),
    small = RoundedCornerShape(12.dp),
    medium = RoundedCornerShape(16.dp),
    large = RoundedCornerShape(20.dp),
    extraLarge = RoundedCornerShape(26.dp)
)

@Composable
fun Loko2kTheme(content: @Composable () -> Unit) {
    val view = LocalView.current
    if (!view.isInEditMode) {
        SideEffect {
            val window = (view.context as? Activity)?.window
            if (window != null) {
                WindowCompat.getInsetsController(window, view).apply {
                    isAppearanceLightStatusBars = false
                    isAppearanceLightNavigationBars = false
                }
            }
        }
    }

    MaterialTheme(
        colorScheme = Loko2kDarkColorScheme,
        typography = Loko2kTypography,
        shapes = Loko2kShapes,
        content = content
    )
}
