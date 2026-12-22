#include "loko2k_subsystems.h"
#include <jni.h>
#include <android/log.h>
#include <mutex>
#include <string>
#include <vector>

#define LOG_TAG "LOKO2K_Native"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

namespace {
std::mutex gMutex;
loko2k::Arm64Engine gCpu;
loko2k::MachOLoader gLoader;
loko2k::IosRuntime gRuntime;
loko2k::MetalVulkanBackend gGraphics;
loko2k::AudioEngine gAudio;
loko2k::MachOImage gLoadedImage;
loko2k::InputState gInput;
std::string gLastError;
bool gInitialized = false;

std::string jstringToStd(JNIEnv* env, jstring js) {
    if (!js) return "";
    const char* chars = env->GetStringUTFChars(js, nullptr);
    std::string out = chars ? chars : "";
    if (chars) env->ReleaseStringUTFChars(js, chars);
    return out;
}
} // namespace

extern "C" {

JNIEXPORT jstring JNICALL
Java_com_example_nativebridge_EmulatorBridge_nativeGetEngineVersion(JNIEnv* env, jobject) {
    return env->NewStringUTF("LOKO2K Native Engine 0.1.0-alpha (arm64-v8a / C++17)");
}

JNIEXPORT jstring JNICALL
Java_com_example_nativebridge_EmulatorBridge_nativeProbeVulkan(JNIEnv* env, jobject) {
    std::lock_guard<std::mutex> lock(gMutex);
    const std::string res = gGraphics.probeVulkan();
    return env->NewStringUTF(res.c_str());
}

JNIEXPORT jint JNICALL
Java_com_example_nativebridge_EmulatorBridge_nativeInitializeEngine(
    JNIEnv* env,
    jobject,
    jint cpuThreads,
    jint memoryMb,
    jstring resolutionScale,
    jboolean audioEnabled
) {
    std::lock_guard<std::mutex> lock(gMutex);
    const size_t guestBytes = static_cast<size_t>(memoryMb > 0 ? memoryMb : 1024) * 1024ULL * 1024ULL;
    auto cpuRc = gCpu.initialize(guestBytes, cpuThreads);
    if (cpuRc != loko2k::EngineStatus::Ok) {
        gLastError = "Failed to allocate guest ARM64 memory arena (" + std::to_string(memoryMb) + " MB).";
        LOGE("%s", gLastError.c_str());
        return static_cast<jint>(cpuRc);
    }

    if (audioEnabled) {
        std::string audioMsg;
        auto audioRc = gAudio.initialize(48000, audioMsg);
        if (audioRc != loko2k::EngineStatus::Ok) {
            LOGI("Audio init warning: %s", audioMsg.c_str());
        }
    }

    std::string gfxMsg;
    auto gfxRc = gGraphics.initialize(jstringToStd(env, resolutionScale), gfxMsg);
    if (gfxRc != loko2k::EngineStatus::Ok) {
        gLastError = gfxMsg;
        LOGE("%s", gLastError.c_str());
        // Still allow returning explicit status so frontend shows real missing backend
        return static_cast<jint>(gfxRc);
    }

    gInitialized = true;
    gLastError.clear();
    return static_cast<jint>(loko2k::EngineStatus::Ok);
}

JNIEXPORT jint JNICALL
Java_com_example_nativebridge_EmulatorBridge_nativeLoadMachO(
    JNIEnv* env,
    jobject,
    jstring executablePath
) {
    std::lock_guard<std::mutex> lock(gMutex);
    const std::string path = jstringToStd(env, executablePath);
    gLoadedImage = gLoader.parseFile(path);
    if (!gLoadedImage.valid) {
        gLastError = gLoadedImage.error;
        return static_cast<jint>(loko2k::EngineStatus::InvalidMachO);
    }
    if (!gLoadedImage.hasArm64) {
        gLastError = gLoadedImage.error;
        return static_cast<jint>(loko2k::EngineStatus::UnsupportedArchitecture);
    }
    if (gLoadedImage.isEncrypted) {
        gLastError = "Mach-O binary is FairPlay encrypted (cryptid=" + std::to_string(gLoadedImage.cryptId) + ").";
        return static_cast<jint>(loko2k::EngineStatus::FairPlayEncrypted);
    }

    std::vector<std::string> missingDylibs;
    auto rtRc = gRuntime.auditDylibs(gLoadedImage.linkedDylibs, missingDylibs);
    if (rtRc != loko2k::EngineStatus::Ok) {
        gLastError = gRuntime.buildMissingApiReport(missingDylibs);
        return static_cast<jint>(rtRc);
    }

    return static_cast<jint>(loko2k::EngineStatus::Ok);
}

JNIEXPORT jint JNICALL
Java_com_example_nativebridge_EmulatorBridge_nativeStartExecution(
    JNIEnv*,
    jobject,
    jstring
) {
    std::lock_guard<std::mutex> lock(gMutex);
    if (!gInitialized || !gLoadedImage.valid) {
        if (gLastError.empty()) gLastError = "Engine or Mach-O image not initialized.";
        return static_cast<jint>(loko2k::EngineStatus::NotInitialized);
    }
    const loko2k::MapReport mapRc = gLoader.mapSegments(gLoadedImage, gCpu.memoryBase(), gCpu.memorySize());
    if (mapRc.status != loko2k::EngineStatus::Ok) {
        gLastError = "Segment mapping failed: " + mapRc.summary;
        return static_cast<jint>(mapRc.status);
    }
    gLastError = "Segments mapped (" + std::to_string(mapRc.segmentsMapped) + " segs, " +
                 std::to_string(mapRc.totalMappedBytes / (1024 * 1024)) +
                 " MB). Dyld chained fixups, Obj-C runtime, and iOS framework shims are not yet implemented.";
    return static_cast<jint>(loko2k::EngineStatus::LifecycleFault);
}

JNIEXPORT jint JNICALL
Java_com_example_nativebridge_EmulatorBridge_nativePauseExecution(JNIEnv*, jobject) {
    return 0;
}

JNIEXPORT void JNICALL
Java_com_example_nativebridge_EmulatorBridge_nativeShutdownEngine(JNIEnv*, jobject) {
    std::lock_guard<std::mutex> lock(gMutex);
    gGraphics.shutdown();
    gAudio.shutdown();
    gCpu.shutdown();
    gLoadedImage = {};
    gInitialized = false;
}

JNIEXPORT void JNICALL
Java_com_example_nativebridge_EmulatorBridge_nativeSendInput(
    JNIEnv*,
    jobject,
    jint buttonMask,
    jfloat leftX,
    jfloat leftY,
    jfloat rightX,
    jfloat rightY
) {
    std::lock_guard<std::mutex> lock(gMutex);
    gInput.buttonMask = static_cast<uint32_t>(buttonMask);
    gInput.leftX = leftX;
    gInput.leftY = leftY;
    gInput.rightX = rightX;
    gInput.rightY = rightY;
}

JNIEXPORT jstring JNICALL
Java_com_example_nativebridge_EmulatorBridge_nativeGetLastError(JNIEnv* env, jobject) {
    std::lock_guard<std::mutex> lock(gMutex);
    return env->NewStringUTF(gLastError.c_str());
}

JNIEXPORT jstring JNICALL
Java_com_example_nativebridge_EmulatorBridge_nativeTraceEntry(
    JNIEnv* env,
    jobject,
    jstring executablePath,
    jint maxSteps
) {
    std::lock_guard<std::mutex> lock(gMutex);
    std::string out;
    const std::string path = jstringToStd(env, executablePath);
    loko2k::MachOImage img = gLoader.parseFile(path);
    if (!img.valid || !img.hasArm64) {
        out = "Mach-O load failed: " + img.error;
        return env->NewStringUTF(out.c_str());
    }
    if (img.isEncrypted) {
        out = "Blocked: FairPlay encrypted binary (cryptid=" + std::to_string(img.cryptId) + ").";
        return env->NewStringUTF(out.c_str());
    }

    const size_t arenaBytes = 512ULL * 1024ULL * 1024ULL; // 512 MB trace arena
    if (gCpu.initialize(arenaBytes, 1) != loko2k::EngineStatus::Ok) {
        out = "Failed to allocate 512 MB ARM64 trace arena via mmap().";
        return env->NewStringUTF(out.c_str());
    }

    const auto mapRep = gLoader.mapSegments(img, gCpu.memoryBase(), gCpu.memorySize());
    out += "=== LOKO2K Native Segment Map & ARM64 Entry Trace ===\n";
    out += "Segments mapped: " + std::to_string(mapRep.segmentsMapped) + " (" + std::to_string(mapRep.totalMappedBytes / (1024 * 1024)) + " MB)\n";
    out += mapRep.summary + "\n";
    out += "Symbols (LC_SYMTAB): " + std::to_string(img.symtabCount) +
           " | ChainedFixups: " + (img.hasChainedFixups ? "YES" : "NO") +
           " (imports=" + std::to_string(img.chainedImportCount) + ")\n";
    if (!img.chainedImportSample.empty()) {
        out += "Sample imports: ";
        for (size_t i = 0; i < img.chainedImportSample.size(); ++i) {
            if (i > 0) out += ", ";
            out += img.chainedImportSample[i];
        }
        out += "\n";
    }

    std::vector<std::string> missing;
    gRuntime.auditDylibs(img.linkedDylibs, missing);
    out += "Missing iOS system dylibs: " + std::to_string(missing.size()) + "\n";

    if (mapRep.status != loko2k::EngineStatus::Ok || mapRep.entryGuestOffset == 0) {
        out += "Entry point offset unavailable or mapping failed; cannot step instructions.\n";
        gCpu.shutdown();
        return env->NewStringUTF(out.c_str());
    }

    gCpu.loadEntry(mapRep.entryGuestOffset, arenaBytes - 0x1000);
    const int limit = maxSteps > 0 && maxSteps <= 64 ? maxSteps : 16;
    out += "--- Executing real A64 instructions at LC_MAIN ---\n";
    std::string traceLine;
    std::string stepErr;
    for (int i = 0; i < limit; ++i) {
        auto rc = gCpu.stepInstruction(traceLine, stepErr);
        out += "  " + traceLine + "\n";
        if (rc != loko2k::EngineStatus::Ok) {
            out += "TRAP: " + stepErr + "\n";
            break;
        }
    }
    out += "--- Registers ---\n" + gCpu.formatRegisterDump() + "\n";
    gCpu.shutdown();
    return env->NewStringUTF(out.c_str());
}

} // extern "C"
