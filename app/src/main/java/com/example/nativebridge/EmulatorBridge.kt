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
            if (initRc != 0) {
                return NativeLaunchOutcome(
                    executed = false,
                    exitCode = initRc,
                    statusLabel = "Engine Init Failed ($initRc)",
                    report = nativeGetLastError()
                )
            }
            val loadRc = nativeLoadMachO("$appBundlePath/$executableName")
            if (loadRc != 0) {
                return NativeLaunchOutcome(
                    executed = false,
                    exitCode = loadRc,
                    statusLabel = "Mach-O Load Failed ($loadRc)",
                    report = nativeGetLastError()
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
            nativeTraceEntry(executableFullPath, maxSteps)
        } catch (e: Throwable) {
            "JNI trace error: ${e.message ?: e.javaClass.simpleName}"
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
    external fun nativeTraceEntry(executablePath: String, maxSteps: Int): String
}

data class NativeLaunchOutcome(
    val executed: Boolean,
    val exitCode: Int,
    val statusLabel: String,
    val report: String
)
