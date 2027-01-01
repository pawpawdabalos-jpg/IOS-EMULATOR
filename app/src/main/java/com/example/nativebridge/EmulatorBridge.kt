package com.example.nativebridge

/**
 * Genuine JNI integration bridge between the Kotlin Android frontend and the
 * native C/C++ ARM64 emulator engine (libloko2k_engine.so).
 *
 * Source files for libloko2k_engine.so live under app/src/main/cpp/.
 * If the native shared library is not compiled/packaged in the current APK build
 * (e.g., when Android NDK/CMake are absent in the build environment),
 * [isNativeLoaded] stays false and [loadError] exposes the exact UnsatisfiedLinkError.
 */
object EmulatorBridge {

    const val LIBRARY_NAME = "loko2k_engine"

    val isNativeLoaded: Boolean
    val loadError: String?

    init {
        var loaded = false
        var error: String? = null
        try {
            System.loadLibrary(LIBRARY_NAME)
            loaded = true
        } catch (e: UnsatisfiedLinkError) {
            loaded = false
            error = e.message ?: "UnsatisfiedLinkError: lib$LIBRARY_NAME.so not found in APK"
        } catch (e: SecurityException) {
            loaded = false
            error = e.message ?: "SecurityException loading lib$LIBRARY_NAME.so"
        }
        isNativeLoaded = loaded
        loadError = error
    }

    fun getEngineVersionSafe(): String {
        return if (isNativeLoaded) {
            try {
                nativeGetEngineVersion()
            } catch (e: Throwable) {
                "JNI Error: ${e.message}"
            }
        } else {
            "Not Bundled (Requires NDK r26+ Build)"
        }
    }

    fun probeVulkanSafe(): String {
        return if (isNativeLoaded) {
            try {
                nativeProbeVulkan()
            } catch (e: Throwable) {
                "Vulkan Probe JNI Error: ${e.message}"
            }
        } else {
            "Unavailable — native lib$LIBRARY_NAME.so not loaded"
        }
    }

    fun attemptNativeLaunch(
        appBundlePath: String,
        executableName: String,
        gameRootPath: String,
        cpuThreads: Int,
        memoryMb: Int,
        resolutionScale: String,
        audioEnabled: Boolean
    ): NativeLaunchOutcome {
        if (!isNativeLoaded) {
            return NativeLaunchOutcome(
                executed = false,
                exitCode = -100,
                statusLabel = "Native Engine Not Loaded",
                report = "lib$LIBRARY_NAME.so is not bundled in this APK build. " +
                    "Compile app/src/main/cpp/CMakeLists.txt with Android NDK (arm64-v8a) " +
                    "to enable native ARM64, Mach-O loader, Metal->Vulkan, and AAudio execution. " +
                    "Linker detail: $loadError"
            )
        }
        return try {
            val initRc = nativeInitializeEngine(cpuThreads, memoryMb, resolutionScale, audioEnabled)
            val initError = if (initRc != 0) nativeGetLastError() else null
            val loadRc = nativeLoadMachO("$appBundlePath/$executableName")
            val loadErrorMsg = if (loadRc != 0) nativeGetLastError() else null

            if (initRc != 0) {
                syncDisplayMetrics()
                val tracePreview = try {
                    nativeTraceEntry("$appBundlePath/$executableName", 2000000000)
                } catch (e: Throwable) {
                    "Trace error: ${e.message ?: e.javaClass.simpleName}"
                }
                val combined = buildString {
                    appendLine("Graphics Backend ($initRc): $initError")
                    if (loadRc != 0) {
                        appendLine("Mach-O / Runtime ($loadRc): $loadErrorMsg")
                    }
                    appendLine()
                    append(tracePreview)
                }
                return NativeLaunchOutcome(
                    executed = false,
                    exitCode = initRc,
                    statusLabel = if (initRc == -41) "Partial Runtime (-41) · Live Vulkan Trace" else "Execution Blocked ($initRc) · Entry Traced",
                    report = combined
                )
            }
            if (loadRc != 0) {
                return NativeLaunchOutcome(
                    executed = false,
                    exitCode = loadRc,
                    statusLabel = "Mach-O Load Failed ($loadRc)",
                    report = loadErrorMsg.orEmpty()
                )
            }
            val startRc = nativeStartExecution(gameRootPath)
            NativeLaunchOutcome(
                executed = startRc == 0,
                exitCode = startRc,
                statusLabel = if (startRc == 0) "Native Execution Started" else "Execution Halted ($startRc)",
                report = nativeGetLastError()
            )
        } catch (e: Throwable) {
            NativeLaunchOutcome(
                executed = false,
                exitCode = -199,
                statusLabel = "JNI Invocation Fault",
                report = e.message ?: e.javaClass.simpleName
            )
        }
    }

    fun sendInputSafe(buttonMask: Int, leftX: Float, leftY: Float, rightX: Float, rightY: Float) {
        if (isNativeLoaded) {
            try {
                nativeSendInput(buttonMask, leftX, leftY, rightX, rightY)
            } catch (_: Throwable) {
                // Ignored when engine session is idle
            }
        }
    }

    fun traceEntrySafe(executableFullPath: String, maxSteps: Int = 16): String {
        if (!isNativeLoaded) {
            return "Native lib$LIBRARY_NAME.so is not loaded in this APK build.\n" +
                "Rebuild via GitHub Actions (with NDK 27 + CMake 3.22.1) to run the real C++ segment mapper & ARM64 entry-point trace.\n" +
                "Linker detail: $loadError"
        }
        return try {
            syncDisplayMetrics()
            nativeTraceEntry(executableFullPath, maxSteps)
        } catch (e: Throwable) {
            "JNI trace error: ${e.message ?: e.javaClass.simpleName}"
        }
    }

    private fun syncDisplayMetrics() {
        try {
            val dm = android.content.res.Resources.getSystem().displayMetrics
            val scale = dm.density.coerceAtLeast(1f)
            val widthPt = maxOf(dm.widthPixels, dm.heightPixels) / scale
            val heightPt = minOf(dm.widthPixels, dm.heightPixels) / scale
            nativeSetDisplayMetrics(widthPt, heightPt, scale)
        } catch (_: Throwable) {
            // Leave native defaults untouched if system metrics unavailable
        }
    }

    fun shutdownSafe() {
        if (isNativeLoaded) {
            try {
                nativeShutdownEngine()
            } catch (_: Throwable) {
            }
        }
    }

    @Volatile
    var isSurfaceReady: Boolean = false
        private set

    @Volatile
    var surfaceWidth: Int = 0
        private set

    @Volatile
    var surfaceHeight: Int = 0
        private set

    @Volatile
    private var activeSurfaceOwner: String? = null

    fun attachSurfaceSafe(
        surface: android.view.Surface,
        ownerId: String = "default",
        width: Int = 0,
        height: Int = 0
    ): String {
        if (!isNativeLoaded) {
            isSurfaceReady = false
            surfaceWidth = 0
            surfaceHeight = 0
            return "Native engine not loaded"
        }
        return try {
            val res = nativeAttachSurface(surface)
            val ready = res.contains("READY")
            isSurfaceReady = ready
            surfaceWidth = if (ready) width else 0
            surfaceHeight = if (ready) height else 0
            activeSurfaceOwner = if (ready) ownerId else null
            res
        } catch (e: Throwable) {
            isSurfaceReady = false
            surfaceWidth = 0
            surfaceHeight = 0
            activeSurfaceOwner = null
            "Surface attach error: ${e.message ?: e.javaClass.simpleName}"
        }
    }

    fun detachSurfaceSafe(ownerId: String? = null) {
        if (ownerId != null && activeSurfaceOwner != null && activeSurfaceOwner != ownerId) {
            return
        }
        isSurfaceReady = false
        surfaceWidth = 0
        surfaceHeight = 0
        activeSurfaceOwner = null
        if (isNativeLoaded) {
            try {
                nativeDetachSurface()
            } catch (_: Throwable) {
            }
        }
    }

    // Native declarations implemented in app/src/main/cpp/src/emulator_bridge_jni.cpp
    external fun nativeGetEngineVersion(): String
    external fun nativeProbeVulkan(): String
    external fun nativeInitializeEngine(
        cpuThreads: Int,
        memoryMb: Int,
        resolutionScale: String,
        audioEnabled: Boolean
    ): Int
    external fun nativeLoadMachO(executablePath: String): Int
    external fun nativeStartExecution(gameRootPath: String): Int
    external fun nativePauseExecution(): Int
    external fun nativeShutdownEngine()
    external fun nativeSendInput(
        buttonMask: Int,
        leftX: Float,
        leftY: Float,
        rightX: Float,
        rightY: Float
    )
    external fun nativeGetLastError(): String
    external fun nativeSetDisplayMetrics(widthPt: Float, heightPt: Float, scale: Float)
    external fun nativeTraceEntry(executablePath: String, maxSteps: Int): String
    external fun nativeAttachSurface(surface: android.view.Surface): String
    external fun nativeDetachSurface()
}

data class NativeLaunchOutcome(
    val executed: Boolean,
    val exitCode: Int,
    val statusLabel: String,
    val report: String
)
