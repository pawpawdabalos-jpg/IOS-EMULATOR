#include "loko2k_subsystems.h"
#include <jni.h>
#include <android/log.h>
#include <android/native_window_jni.h>
#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <exception>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/utsname.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

#ifdef LOKO2K_HAS_ZLIB
#include <zlib.h>
#endif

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

const char* chainedPointerFormatName(uint32_t fmt) {
    switch (fmt) {
        case 1: return "ARM64E";
        case 2: return "PTR_64";
        case 3: return "PTR_32";
        case 4: return "PTR_32_CACHE";
        case 5: return "PTR_32_FIRMWARE";
        case 6: return "PTR_64_OFFSET";
        case 7: return "ARM64E_OFFSET";
        case 8: return "ARM64E_KERNEL";
        case 9: return "ARM64E_USERLAND";
        case 12: return "ARM64E_USERLAND24";
        default: return "UNKNOWN";
    }
}

std::string resolveDylibLabel(const loko2k::MachOImage& img, int32_t libOrd) {
    if (libOrd > 0 && static_cast<size_t>(libOrd) <= img.linkedDylibs.size()) {
        return img.linkedDylibs[static_cast<size_t>(libOrd - 1)];
    }
    if (libOrd == -1) return "RT_SELF";
    if (libOrd == -2) return "MAIN_EXECUTABLE";
    if (libOrd == -3) return "FLAT_LOOKUP";
    return "lib#" + std::to_string(libOrd);
}

std::string readGuestCString(const uint8_t* mem, size_t memSize, uint64_t addr, size_t maxLen = 128) {
    if (!mem || addr == 0 || addr >= memSize) return "";
    const size_t avail = memSize - static_cast<size_t>(addr);
    const size_t cap = avail < maxLen ? avail : maxLen;
    const char* p = reinterpret_cast<const char*>(mem + addr);
    const size_t len = strnlen(p, cap);
    // Reject non-printable junk pointers
    for (size_t i = 0; i < len; ++i) {
        const unsigned char c = static_cast<unsigned char>(p[i]);
        if (c < 0x20 || c > 0x7E) return "";
    }
    return std::string(p, len);
}

std::string describeChainedBind(const loko2k::MachOImage& img, uint64_t ptr) {
    const uint32_t ord =
        (img.chainedPointerFormat == 1 || img.chainedPointerFormat == 7 || img.chainedPointerFormat == 9)
            ? static_cast<uint32_t>(ptr & 0xFFFFULL)
            : static_cast<uint32_t>(ptr & 0x00FFFFFFULL);
    if (ord < img.chainedImports.size()) {
        const auto& sym = img.chainedImports[ord];
        return sym.name + " (" + resolveDylibLabel(img, sym.libOrdinal) + ")";
    }
    return "chained_bind_ordinal_" + std::to_string(ord);
}

bool resolveChainedImportName(const loko2k::MachOImage& img, uint64_t ptr, std::string& outName) {
    if ((ptr & (1ULL << 63)) == 0) return false;
    const uint32_t ord =
        (img.chainedPointerFormat == 1 || img.chainedPointerFormat == 7 || img.chainedPointerFormat == 9)
            ? static_cast<uint32_t>(ptr & 0xFFFFULL)
            : static_cast<uint32_t>(ptr & 0x00FFFFFFULL);
    if (ord >= img.chainedImports.size()) return false;
    outName = img.chainedImports[ord].name;
    return !outName.empty();
}

std::string stripObjcClassPrefix(const std::string& symName) {
    constexpr const char* kCls = "_OBJC_CLASS_$_";
    constexpr const char* kMeta = "_OBJC_METACLASS_$_";
    if (symName.rfind(kCls, 0) == 0) return symName.substr(std::strlen(kCls));
    if (symName.rfind(kMeta, 0) == 0) return symName.substr(std::strlen(kMeta));
    return symName;
}

std::string readGuestClassName(const uint8_t* mem, size_t memSize, uint64_t clsPtr) {
    if (!mem || clsPtr == 0 || (clsPtr & (1ULL << 63)) != 0 || clsPtr + 40 > memSize) return "";
    uint64_t bits = 0;
    std::memcpy(&bits, mem + clsPtr + 32, 8);
    const uint64_t roPtr = bits & 0x00007FFFFFFFFFF8ULL;
    if (roPtr == 0 || roPtr + 32 > memSize) return "";
    uint64_t namePtr = 0;
    std::memcpy(&namePtr, mem + roPtr + 24, 8);
    return readGuestCString(mem, memSize, namePtr, 96);
}

void dumpObjcClassMethods(
    const uint8_t* mem,
    size_t memSize,
    uint64_t clsPtr,
    std::ostringstream& out
) {
    if (!mem || clsPtr == 0 || (clsPtr & (1ULL << 63)) != 0 || clsPtr + 40 > memSize) return;
    uint64_t bits = 0;
    std::memcpy(&bits, mem + clsPtr + 32, 8);
    const uint64_t roPtr = bits & 0x00007FFFFFFFFFF8ULL;
    if (roPtr == 0 || roPtr + 40 > memSize) return;
    uint64_t baseMethods = 0;
    std::memcpy(&baseMethods, mem + roPtr + 32, 8);
    if (baseMethods == 0 || baseMethods + 8 > memSize) return;

    uint32_t entsizeAndFlags = 0;
    uint32_t count = 0;
    std::memcpy(&entsizeAndFlags, mem + baseMethods, 4);
    std::memcpy(&count, mem + baseMethods + 4, 4);
    const bool isSmall = (entsizeAndFlags & 0x80000000u) != 0;
    const uint32_t entsize = entsizeAndFlags & 0xFFFCu;
    if (count == 0 || count > 512u || entsize < (isSmall ? 12u : 24u)) return;

    const std::string clsName = readGuestClassName(mem, memSize, clsPtr);
    out << "CLASS METHODS (" << clsName << ", count=" << count << (isSmall ? ", small-rel" : ", abs") << "):\n";
    const uint32_t showMax = count < 20u ? count : 20u;
    for (uint32_t i = 0; i < showMax; ++i) {
        const uint64_t entryAddr = baseMethods + 8ULL + static_cast<uint64_t>(i) * entsize;
        if (entryAddr + entsize > memSize) break;
        std::string methodName;
        uint64_t imp = 0;
        if (isSmall) {
            int32_t relName = 0;
            int32_t relImp = 0;
            std::memcpy(&relName, mem + entryAddr, 4);
            std::memcpy(&relImp, mem + entryAddr + 8, 4);
            const uint64_t selRefAddr = static_cast<uint64_t>(static_cast<int64_t>(entryAddr) + relName);
            imp = static_cast<uint64_t>(static_cast<int64_t>(entryAddr + 8ULL) + relImp);
            if (selRefAddr <= memSize && memSize - selRefAddr >= 8) {
                uint64_t namePtr = 0;
                std::memcpy(&namePtr, mem + selRefAddr, 8);
                methodName = readGuestCString(mem, memSize, namePtr, 96);
            }
        } else {
            uint64_t namePtr = 0;
            std::memcpy(&namePtr, mem + entryAddr, 8);
            std::memcpy(&imp, mem + entryAddr + 16, 8);
            methodName = readGuestCString(mem, memSize, namePtr, 96);
        }
        out << "  - " << (methodName.empty() ? "<unnamed>" : methodName)
            << " @ IMP=0x" << std::hex << imp << std::dec << "\n";
    }
}

uint64_t findObjcClassMethodImp(
    const uint8_t* mem,
    size_t memSize,
    uint64_t clsPtr,
    const std::string& targetSelector
) {
    if (!mem || clsPtr == 0 || (clsPtr & (1ULL << 63)) != 0 || clsPtr + 40 > memSize) return 0;
    uint64_t bits = 0;
    std::memcpy(&bits, mem + clsPtr + 32, 8);
    const uint64_t roPtr = bits & 0x00007FFFFFFFFFF8ULL;
    if (roPtr == 0 || roPtr + 40 > memSize) return 0;
    uint64_t baseMethods = 0;
    std::memcpy(&baseMethods, mem + roPtr + 32, 8);
    if (baseMethods == 0 || baseMethods + 8 > memSize) return 0;

    uint32_t entsizeAndFlags = 0;
    uint32_t count = 0;
    std::memcpy(&entsizeAndFlags, mem + baseMethods, 4);
    std::memcpy(&count, mem + baseMethods + 4, 4);
    const bool isSmall = (entsizeAndFlags & 0x80000000u) != 0;
    const uint32_t entsize = entsizeAndFlags & 0xFFFCu;
    if (count == 0 || count > 512u || entsize < (isSmall ? 12u : 24u)) return 0;

    for (uint32_t i = 0; i < count; ++i) {
        const uint64_t entryAddr = baseMethods + 8ULL + static_cast<uint64_t>(i) * entsize;
        if (entryAddr + entsize > memSize) break;
        std::string methodName;
        uint64_t imp = 0;
        if (isSmall) {
            int32_t relName = 0;
            int32_t relImp = 0;
            std::memcpy(&relName, mem + entryAddr, 4);
            std::memcpy(&relImp, mem + entryAddr + 8, 4);
            const uint64_t selRefAddr = static_cast<uint64_t>(static_cast<int64_t>(entryAddr) + relName);
            imp = static_cast<uint64_t>(static_cast<int64_t>(entryAddr + 8ULL) + relImp);
            if (selRefAddr <= memSize && memSize - selRefAddr >= 8) {
                uint64_t namePtr = 0;
                std::memcpy(&namePtr, mem + selRefAddr, 8);
                methodName = readGuestCString(mem, memSize, namePtr, 128);
            }
        } else {
            uint64_t namePtr = 0;
            std::memcpy(&namePtr, mem + entryAddr, 8);
            std::memcpy(&imp, mem + entryAddr + 16, 8);
            methodName = readGuestCString(mem, memSize, namePtr, 128);
        }
        if (methodName == targetSelector) return imp;
    }
    return 0;
}

uint64_t findObjcHierarchyMethodImp(
    const uint8_t* mem,
    size_t memSize,
    uint64_t clsPtr,
    const std::string& targetSelector
) {
    uint64_t cur = clsPtr;
    for (int depth = 0; depth < 6 && cur != 0; ++depth) {
        if ((cur & (1ULL << 63)) != 0 || cur + 16 > memSize) break;
        const uint64_t imp = findObjcClassMethodImp(mem, memSize, cur, targetSelector);
        if (imp != 0) return imp;
        uint64_t superCls = 0;
        std::memcpy(&superCls, mem + cur + 8, 8);
        if (superCls == cur) break;
        cur = superCls;
    }
    return 0;
}

bool isHleInstanceSelectorImplemented(
    const std::string& clsName,
    bool isStringObj,
    const std::string& sel
) {
    if (sel == "class" || sel == "self" || sel == "retain" ||
        sel == "release" || sel == "autorelease" || sel == "respondsToSelector:") {
        return true;
    }
    if (isStringObj || clsName == "NSString") {
        return sel == "UTF8String" || sel == "cStringUsingEncoding:" ||
            sel == "fileSystemRepresentation" ||
            sel == "getCString:maxLength:encoding:" ||
            sel == "getFileSystemRepresentation:maxLength:" ||
            sel == "length" || sel == "lengthOfBytesUsingEncoding:" ||
            sel == "isEqualToString:" || sel == "isEqual:" ||
            sel == "hasPrefix:" || sel == "hasSuffix:" || sel == "containsString:" ||
            sel == "copy" || sel == "mutableCopy" || sel == "description" ||
            sel == "lowercaseString" || sel == "uppercaseString" ||
            sel == "stringByAppendingPathComponent:" ||
            sel == "stringByAppendingPathExtension:" ||
            sel == "stringByAppendingString:" ||
            sel == "stringByDeletingLastPathComponent" ||
            sel == "stringByDeletingPathExtension" ||
            sel == "lastPathComponent" || sel == "pathExtension" ||
            sel == "stringByStandardizingPath" ||
            sel == "stringByResolvingSymlinksInPath" ||
            sel == "characterAtIndex:" ||
            sel == "substringFromIndex:" || sel == "substringToIndex:" ||
            sel == "substringWithRange:";
    }
    if (clsName == "UIScreen") {
        return sel == "bounds" || sel == "nativeBounds" ||
            sel == "scale" || sel == "nativeScale";
    }
    if (clsName == "UIWindow") {
        if (sel == "init" || sel == "initWithFrame:" || sel == "bounds" || sel == "frame" ||
            sel == "setRootViewController:" || sel == "rootViewController" ||
            sel == "addSubview:" || sel == "makeKeyAndVisible") {
            return true;
        }
    }
    if (clsName == "UIWindow" || clsName == "UIView" || clsName == "VCBoot_GlView" ||
        clsName == "VCBoot_MoviePlayerView") {
        return sel == "init" || sel == "initWithFrame:" || sel == "bounds" || sel == "frame" ||
            sel == "setBackgroundColor:" || sel == "backgroundColor" ||
            sel == "setOpaque:" || sel == "isOpaque" ||
            sel == "setContentScaleFactor:" || sel == "contentScaleFactor" ||
            sel == "setMultipleTouchEnabled:" || sel == "setUserInteractionEnabled:" ||
            sel == "setExclusiveTouch:" || sel == "setClearsContextBeforeDrawing:" ||
            sel == "setClipsToBounds:" || sel == "setHidden:" ||
            sel == "setAlpha:" || sel == "setTag:" ||
            sel == "setAutoresizingMask:" || sel == "setTranslatesAutoresizingMaskIntoConstraints:" ||
            sel == "setNeedsLayout" || sel == "setNeedsDisplay" ||
            loko2k::isExtendedHleInstanceSelector(clsName, sel);
    }
    return loko2k::isExtendedHleInstanceSelector(clsName, sel);
}

bool isHleClassSelectorImplemented(const std::string& clsName, const std::string& sel) {
    if (sel == "class" || sel == "self" || sel == "retain" ||
        sel == "release" || sel == "autorelease" ||
        sel == "respondsToSelector:" || sel == "instancesRespondToSelector:" ||
        sel == "alloc" || sel == "allocWithZone:") {
        return true;
    }
    if (clsName == "UIScreen") return sel == "mainScreen";
    if (clsName == "UIColor") {
        return sel == "clearColor" || sel == "blackColor" || sel == "whiteColor";
    }
    if (clsName == "NSString") {
        if (sel == "stringWithCString:encoding:" || sel == "stringWithUTF8String:" ||
            sel == "stringWithString:" || sel == "string") {
            return true;
        }
    }
    return loko2k::isExtendedHleClassSelector(clsName, sel);
}

std::string describeObjcReceiver(
    const loko2k::MachOImage& img,
    const uint8_t* mem,
    size_t memSize,
    uint64_t x0
) {
    if (x0 == 0) return "nil (0x0)";
    std::string strVal;
    if (gRuntime.lookupStringObject(x0, strVal)) {
        return "NSString(\"" + strVal + "\")";
    }
    std::string instCls;
    uint64_t instClsPtr = 0;
    if (gRuntime.lookupObjectInstance(x0, instCls, instClsPtr)) {
        return "Instance(" + instCls + ")";
    }
    std::string hleCls;
    if (gRuntime.lookupHleClass(x0, hleCls)) {
        return "Class(" + hleCls + ")";
    }
    if ((x0 & (1ULL << 63)) != 0) return describeChainedBind(img, x0);
    if (!mem || x0 + 40 > memSize) return "<out-of-bounds>";

    // Check if [x0] is an isa pointing to a chained bind metaclass/class or CFConstantString
    uint64_t isa = 0;
    std::memcpy(&isa, mem + x0, 8);
    if ((isa & (1ULL << 63)) != 0) {
        const std::string bindDesc = describeChainedBind(img, isa);
        if (bindDesc.find("CFConstantStringClassReference") != std::string::npos) {
            uint64_t cStrPtr = 0;
            uint64_t len = 0;
            std::memcpy(&cStrPtr, mem + x0 + 16, 8);
            std::memcpy(&len, mem + x0 + 24, 8);
            if (len <= 256) {
                const std::string lit = readGuestCString(mem, memSize, cStrPtr, 128);
                if (!lit.empty()) return "@\"" + lit + "\"";
            }
        }
        return "class/obj isa -> " + bindDesc;
    }

    // Try reading Obj-C2 arm64 class_t->bits (+32) -> class_ro_t->name (+24)
    std::string clsName = readGuestClassName(mem, memSize, x0);
    if (!clsName.empty()) return "Class(" + clsName + ")";

    // Fallback: try dereferencing isa as class_t
    if (isa != 0 && isa <= memSize && memSize - isa >= 40) {
        std::string isaClsName = readGuestClassName(mem, memSize, isa);
        if (!isaClsName.empty()) return "Instance/Metaclass(" + isaClsName + ")";
    }
    return "<unresolved objc_object>";
}

bool readAnyStringObject(
    const loko2k::MachOImage& img,
    const uint8_t* mem,
    size_t memSize,
    uint64_t handle,
    std::string& outVal
) {
    if (handle == 0) return false;
    if (gRuntime.lookupStringObject(handle, outVal)) return true;
    if (!mem || (handle & (1ULL << 63)) != 0 || handle + 32 > memSize) return false;
    uint64_t isa = 0;
    std::memcpy(&isa, mem + handle, 8);
    if ((isa & (1ULL << 63)) == 0) return false;
    const std::string bindDesc = describeChainedBind(img, isa);
    if (bindDesc.find("CFConstantStringClassReference") == std::string::npos) return false;
    uint64_t cStrPtr = 0;
    uint64_t len = 0;
    std::memcpy(&cStrPtr, mem + handle + 16, 8);
    std::memcpy(&len, mem + handle + 24, 8);
    if (len > 4096 || cStrPtr == 0 || cStrPtr >= memSize) return false;
    if (len == 0) {
        outVal.clear();
        return true;
    }
    const std::string lit = readGuestCString(mem, memSize, cStrPtr, static_cast<size_t>(len) + 1u);
    if (!lit.empty()) {
        outVal = lit;
        return true;
    }
    return false;
}

std::string resolveClassNameForAlloc(
    const loko2k::MachOImage& img,
    const uint8_t* mem,
    size_t memSize,
    uint64_t clsPtr,
    uint64_t& outGuestClsPtr
) {
    outGuestClsPtr = 0;
    if (clsPtr == 0) return "";
    std::string bindSym;
    if (resolveChainedImportName(img, clsPtr, bindSym)) {
        return stripObjcClassPrefix(bindSym);
    }
    std::string guestCls = readGuestClassName(mem, memSize, clsPtr);
    if (!guestCls.empty()) {
        outGuestClsPtr = clsPtr;
        return guestCls;
    }
    return "";
}

std::string describeGuestOffset(
    const loko2k::MachOImage& img,
    uint64_t baseVm,
    uint64_t addr,
    uint64_t heapEnd = 0x78000000ULL,
    uint64_t cStrStart = 0x7E700000ULL,
    uint64_t cStrEnd = 0x7E7FFF00ULL,
    uint64_t arenaSize = 0x80000000ULL
) {
    if (addr == 0) return "NULL";
    for (const auto& sec : img.sections) {
        if (sec.addr >= baseVm && sec.size > 0) {
            const uint64_t start = sec.addr - baseVm;
            if (addr >= start && addr - start < sec.size) {
                return sec.segName + "." + sec.sectName;
            }
        }
    }
    for (const auto& seg : img.segments) {
        if (seg.name != "__PAGEZERO" && seg.vmAddr >= baseVm && seg.vmSize > 0) {
            const uint64_t start = seg.vmAddr - baseVm;
            if (addr >= start && addr - start < seg.vmSize) {
                return seg.name;
            }
        }
    }
    if (addr >= 0x1F800000ULL && addr < 0x1F900000ULL) return "hleObjcObj";
    if (addr >= 0x1F900000ULL && addr < 0x1FA00000ULL) return "hleFilePtr";
    if (addr >= 0x1FA00000ULL && addr < 0x20000000ULL) return "hleObjcObj";
    if (addr >= 0x20000000ULL && addr < heapEnd) return "guestHeap";
    if (addr >= cStrStart && addr < cStrEnd) return "guestCString";
    const uint64_t stackStart = arenaSize > 0x01000000ULL ? (arenaSize - 0x01000000ULL) : 0x3F000000ULL;
    if (addr >= stackStart && addr < arenaSize) return "guestStack";
    return "other";
}
} // namespace

extern "C" {

JNIEXPORT jstring JNICALL
Java_com_example_nativebridge_EmulatorBridge_nativeGetEngineVersion(JNIEnv* env, jobject) {
    return env->NewStringUTF("LOKO2K Native Engine 1.1-r98 (coop-rr-v97 / arm64-v8a / C++17)");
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
        gCpu.shutdown();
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

JNIEXPORT void JNICALL
Java_com_example_nativebridge_EmulatorBridge_nativeSetDisplayMetrics(
    JNIEnv*,
    jobject,
    jfloat widthPt,
    jfloat heightPt,
    jfloat scale
) {
    std::lock_guard<std::mutex> lock(gMutex);
    gRuntime.setDisplayMetrics(static_cast<double>(widthPt), static_cast<double>(heightPt), static_cast<double>(scale));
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
    try {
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

    size_t arenaBytes = 2ULL * 1024ULL * 1024ULL * 1024ULL; // 2 GB demand-paged trace arena
    if (gCpu.initialize(arenaBytes, 1) != loko2k::EngineStatus::Ok) {
        arenaBytes = 1024ULL * 1024ULL * 1024ULL; // Fallback to 1 GB arena
        if (gCpu.initialize(arenaBytes, 1) != loko2k::EngineStatus::Ok) {
            out = "Failed to allocate ARM64 trace arena via mmap().";
            return env->NewStringUTF(out.c_str());
        }
    }

    const auto mapRep = gLoader.mapSegments(img, gCpu.memoryBase(), gCpu.memorySize());
    out += "=== LOKO2K Native Segment Map & ARM64 Entry Trace ===\n";
    out += "EngineRev: coop-rr-v97 | scan2d07-fast=ON | m208-fast=ON | bzero-gtod-fast=ON | hotpc-mask=ON | hotcrt-fast=ON | hottls-fast=ON | poolpush-fast=ON | w18-mtxfast=ON | poolpop-fast=ON | mtl-fastmsg=ON | hot31b-xray=ON | hot-msgsend=ON | hot-clkns=ON | hot-objcrel=ON | page-map=ON | mtx-lr=ON | vcmtx-noinline=ON | stackguard-fast=ON | vcmtx-fast=ON | mtxcache-fast=ON | hottid-fast=ON | strcmp-fast=ON | streq-fast=ON | hot-memstr=ON | memcmp-xray=ON | pre-transform-id=ON | budget=2000M | clock_nsec=ON | lsl32-fix=ON | nullhdr-guard=4K-all | objarena-fix=ON | init1.5M=ON | barrier=ON | nextprime=ON | worker-cap=4M/16M | vcview-gl=ON | dl-pump=350 | init-nullw=ON | dl-quiet=ON | mtx-retry=ON | mtx-abba=ON | rpass-desc=ON | shader-hunt=ON | vfs-readlog=ON | mtl-diag=ON | zip-multi=ON | vk-surf=ON | vk-drawable=ON | m27-peek=ON | launch-surf=ON | no-ipsw=ON | mtl-hdl=ON | mtl-xray=ON | ui-order=ON | dl-coop=ON | full-xray=ON | fp-bt=ON | dl-repeat=ON | pwrite-cfg=ON | hot-dump=ON | main-vs-wk=ON | cfg-log=ON | q34640=ON | nw-idx=ON | dl-stat=ON | pre-yield=ON | appstate=ON | mtx-init-fix=ON | main-cond-relock=ON | m3b698-log=ON | stale-yield=ON | m3b-ring=ON | m3b-bt=ON | d3-bt=ON | obj3b650-dump=ON | r28-callers=ON | r29-mtxfix=ON | vbit-fix=ON | str-resize=ON | timedwait-etimedout=ON | str-append=ON | str-append-log=ON | appstate-store-xref=ON | proto-diag=ON | appstate-xref-wide=ON | str21a-trap2=ON | r35-dumps=ON | bl2b58dc=ON | alt-str-layout=ON | inc-head=ON | ldurs-unsc=ON | str-pushback=ON | vcmtx-brkreset=ON | r38-98b0diag=ON | sincos-stret=ON | r39-c66d=ON | sshll=ON | r40-c66d0b8=ON | math-batch=ON | r41-b4d=ON | ldr32-bind=ON | r42-rt7=ON | r43-glv=ON | gcd-q=ON | r44-d804=ON | usra-sli=ON | vararg-dict=ON | notif-disp=ON | r46-bt=ON | addp=ON | mv-view=ON | uqadd=ON | present-vc=ON | tbl-tbx=ON | del-ext=ON | gfx-mtx=ON | av-player=ON | saddw=ON | inst-class=ON | ushl=ON | vcasync-32m=ON | av-end=ON | dl100=ON | nstimer=ON | io-launch=ON | bhr-48m=ON | b1000=ON | dl350=ON | r55-bt=ON | crc32-fast=ON | crc32-x1=ON | cache-peek=ON | fast-ldrh-csel=ON | cache-mtlb=ON | lzcopy-fast=ON | hle-fast=ON | samp16=ON | symvec=ON | gtod-fast=ON | neon-fast=ON | fb-hist=ON | ls-idx-fast=ON | ldur-fast=ON | ls-reg-fast=ON | addsub-ext-fast=ON | b1300=ON | rans318f-fast=ON | ldrsw-fmov-shv=ON | osatomic=ON | nop-blr-ccmp-movi=ON | wcap-240m=ON | clz-ldrsb-fast=ON | dispatch-data=ON | bfm-rbit-fast=ON | mtlb-dump=ON | mtl-pipe-desc=ON | rev-ldar-fmul-fast=ON | air-bc-parse=ON | desc-quiet=ON | udiv-smaddl-ucvtf-fast=ON | air-ir-dump=ON | addv-fcvt-fast=ON | md-blob-dump=ON | air-spirv-diag=ON | fp-reg-ld1r-fmulx-smulh-fast=ON | c35-vbr6=ON | strtab-defer=ON | fmov-fcmp-fast=ON | air-bind-spv=ON | mtl-diag-enc=ON | fma-umulh-ldaxr-fast=ON | air-ir-dec=ON | draw-xray=ON | fmaxnm-fcsel-fneg-fast=ON | spv-lower=ON | vk-draw-real=ON | astc-upload=ON | vbo-exact=ON | vp-fit=ON | draw-exec=ON | br-fast=ON | draw-skip=ON | draw-chg=ON | vfmt-fix=ON | tri-strip=ON | sdf-dot=ON | pso-attr=ON | sdf-vp=ON | sdf-uv14=ON | sdf-mix=ON | rth-240m=ON | brk-log=ON | b2000=ON | wcap-640m=ON | wq-64k=ON | mvy-64k=ON | wtot-75=ON | aud-16m=ON | obj-ring=ON | rpd-ring=ON | dtv-cache=ON | trap-cls=ON\n";
    out += "Segments mapped: " + std::to_string(mapRep.segmentsMapped) + " (" + std::to_string(mapRep.totalMappedBytes / (1024 * 1024)) + " MB)\n";
    out += mapRep.summary + "\n";
    out += "Symbols (LC_SYMTAB): " + std::to_string(img.symtabCount) +
           " | ChainedFixups: " + (img.hasChainedFixups ? "YES" : "NO") +
           " (imports=" + std::to_string(img.chainedImportCount) +
           ", fmt=" + chainedPointerFormatName(img.chainedPointerFormat) +
           "/" + std::to_string(img.chainedPointerFormat) + ")\n";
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
    if (!img.initSections.empty()) {
        out += "InitSections: ";
        for (size_t si = 0; si < img.initSections.size(); ++si) {
            const auto& isec = img.initSections[si];
            if (si > 0) out += ", ";
            const uint64_t elemSz = isec.isOffsets32 ? 4ULL : 8ULL;
            out += isec.segName + "." + isec.sectName +
                   "(" + std::to_string(isec.size / elemSz) +
                   (isec.isOffsets32 ? ",off32)" : ",ptr64)");
        }
        out += "\n";
    }

    if (mapRep.status != loko2k::EngineStatus::Ok || mapRep.entryGuestOffset == 0) {
        out += "Entry point offset unavailable or mapping failed; cannot step instructions.\n";
        gCpu.shutdown();
        return env->NewStringUTF(out.c_str());
    }

    gRuntime.resetShimState();
    loko2k::resetGuestVfs();
    gRuntime.setAppBundlePaths(path);
    {
        const auto vk = loko2k::MetalVulkanBackend::probeDeviceInfo();
        out += "=== Metal / Vulkan Real Readiness Audit ===\n";
        if (vk.ok) {
            out += "Vulkan GPU: " + vk.deviceName +
                   " | API " + std::to_string(vk.apiMajor) + "." + std::to_string(vk.apiMinor) +
                   " | VRAM " + std::to_string(vk.deviceLocalMemBytes / (1024ULL * 1024ULL)) + " MB\n";
            out += "Vulkan Queue/Device: gfxFamily=" + std::to_string(vk.graphicsQueueFamilyIndex) +
                   " | VkDevice=" + (vk.logicalDeviceCreated ? "OK" : "FAIL") +
                   " | CmdPool=" + (vk.commandPoolCreated ? "OK" : "FAIL") +
                   (vk.error.empty() ? "" : " (" + vk.error + ")") + "\n";
            out += "Vulkan Swapchain/SPIR-V: surface=" + std::string(vk.hasSurfaceExt ? "YES" : "NO") +
                   " | androidSurf=" + (vk.hasAndroidSurfaceExt ? "YES" : "NO") +
                   " | swapchainExt=" + (vk.hasSwapchainExt ? "YES" : "NO") +
                   " | devSwap=" + (vk.swapchainDeviceEnabled ? "ON" : "OFF") +
                   " | SPIRV_VS=" + (vk.spirvVertexModuleOk ? "OK" : "FAIL") +
                   " | SPIRV_FS=" + (vk.spirvFragmentModuleOk ? "OK" : "FAIL") +
                   " | RP=" + (vk.renderPassOk ? "OK" : "FAIL") +
                   " | PIPE=" + (vk.gfxPipelineOk ? "OK" : "FAIL") + "\n";
            out += "Vulkan Limits: maxTex=" + std::to_string(vk.maxImageDimension2D) +
                   " | colorAtt=" + std::to_string(vk.maxColorAttachments) +
                   " | vtxAttr=" + std::to_string(vk.maxVertexInputAttributes) +
                   " | descSets=" + std::to_string(vk.maxBoundDescriptorSets) +
                   " | ASTC=" + (vk.astcLdr ? "YES" : "NO") +
                   " | aniso=" + (vk.samplerAnisotropy ? "YES" : "NO") + "\n";
        } else {
            out += "Vulkan GPU: physical device probe failed.\n";
        }
        {
            const auto sw = gGraphics.swapchainState();
            out += "Vulkan Live Surface: " + sw.status +
                   " (surface=" + std::string(sw.hasSurface ? "YES" : "NO") +
                   ", swapchain=" + std::string(sw.hasSwapchain ? "YES" : "NO") +
                   ", presents=" + std::to_string(sw.presentCount) + ")\n";
        }
        const auto libs = loko2k::scanBundleMetalLibraries(gRuntime.appBundlePath(), 8);
        if (libs.empty()) {
            out += "Metal Libraries (.metallib): none found within bundle depth<=7 or game parent dir (" + gRuntime.appBundlePath() + ")\n";
            // List top-level bundle files and peek largest archive (e.g. 0A) for header & embedded MTLB/AIR
            DIR* bdir = ::opendir(gRuntime.appBundlePath().c_str());
            if (bdir) {
                struct EntryInfo { std::string name; std::string path; uint64_t size; bool isDir; };
                std::vector<EntryInfo> entries;
                while (struct dirent* de = ::readdir(bdir)) {
                    const std::string name = de->d_name;
                    if (name == "." || name == "..") continue;
                    const std::string full = gRuntime.appBundlePath() + "/" + name;
                    struct stat st{};
                    if (::stat(full.c_str(), &st) == 0) {
                        entries.push_back({name, full, static_cast<uint64_t>(st.st_size), S_ISDIR(st.st_mode)});
                    }
                }
                ::closedir(bdir);
                std::sort(entries.begin(), entries.end(), [](const EntryInfo& a, const EntryInfo& b) {
                    return a.size > b.size;
                });
                if (!entries.empty()) {
                    std::ostringstream bl;
                    bl << "Bundle All Entries (" << entries.size() << "): ";
                    for (size_t i = 0; i < entries.size(); ++i) {
                        if (i > 0) bl << ", ";
                        bl << entries[i].name;
                        if (entries[i].isDir) {
                            bl << "/";
                        } else if (entries[i].size >= 1024ULL * 1024ULL) {
                            bl << "(" << (entries[i].size / (1024ULL * 1024ULL)) << "MB)";
                        } else if (entries[i].size >= 1024ULL) {
                            bl << "(" << (entries[i].size / 1024ULL) << "KB)";
                        } else {
                            bl << "(" << entries[i].size << "B)";
                        }
                    }
                    bl << "\n";
                    for (const auto& e : entries) {
                        if (!e.isDir && e.size >= 1024ULL * 1024ULL) {
                            FILE* fp = std::fopen(e.path.c_str(), "rb");
                            if (fp) {
                                uint8_t hdr[64]{};
                                const size_t hn = std::fread(hdr, 1, sizeof(hdr), fp);
                                bl << "Archive Peek " << e.name << " (" << (e.size / (1024ULL * 1024ULL)) << "MB) hdr:";
                                for (size_t j = 0; j < std::min<size_t>(24u, hn); ++j) {
                                    bl << " " << std::hex << std::setw(2) << std::setfill('0') << static_cast<unsigned>(hdr[j]);
                                }
                                bl << std::setfill(' ') << std::dec << " | ascii=\"";
                                for (size_t j = 0; j < std::min<size_t>(16u, hn); ++j) {
                                    const uint8_t c = hdr[j];
                                    bl << ((c >= 32 && c < 127) ? static_cast<char>(c) : '.');
                                }
                                bl << "\"\n";
                                // Tail 64-byte footer peek (custom archives often store TOC/index at EOF)
                                uint8_t ftr[64]{};
                                size_t fn = 0;
                                if (e.size >= 64ULL) {
                                    ::fseeko(fp, -64, SEEK_END);
                                    fn = std::fread(ftr, 1, sizeof(ftr), fp);
                                    bl << "Archive Tail " << e.name << " (-64B):";
                                    for (size_t j = 0; j < std::min<size_t>(24u, fn); ++j) {
                                        bl << " " << std::hex << std::setw(2) << std::setfill('0') << static_cast<unsigned>(ftr[j]);
                                    }
                                    bl << std::setfill(' ') << std::dec << " | ascii=\"";
                                    for (size_t j = 0; j < std::min<size_t>(16u, fn); ++j) {
                                        const uint8_t c = ftr[j];
                                        bl << ((c >= 32 && c < 127) ? static_cast<char>(c) : '.');
                                    }
                                    bl << "\"\n";
                                }
                                // Scan 32MB prefix + 16 evenly-spaced 1MB windows + 16MB tail (<=64MB total)
                                constexpr size_t kPrefixCap = 32u * 1024u * 1024u;
                                constexpr size_t kTailCap = 16u * 1024u * 1024u;
                                constexpr size_t kSampleWin = 1u * 1024u * 1024u;
                                constexpr size_t kSampleCount = 16u;
                                constexpr size_t kChunk = 256u * 1024u;
                                std::vector<uint8_t> buf(kChunk + 32u);
                                uint64_t totalScanned = 0;
                                uint64_t rawMtlbHits = 0;
                                uint64_t mtlbHits = 0;
                                uint64_t firstMtlbOff = 0;
                                uint64_t bcHits = 0;
                                uint64_t firstBcOff = 0;
                                uint64_t zipHits = 0;
                                uint64_t zstdHits = 0;
                                uint64_t lz4Hits = 0;
                                uint64_t gzipHits = 0;
                                uint64_t bplistHits = 0;
                                uint64_t riffHits = 0;
                                uint64_t bkhdHits = 0;
                                uint64_t firstContainerOff = 0;
                                const char* firstContainerTag = "";
                                auto scanRange = [&](uint64_t startOff, uint64_t len) {
                                    if (startOff >= e.size || len == 0) return;
                                    const uint64_t clampedLen = std::min<uint64_t>(len, e.size - startOff);
                                    if (::fseeko(fp, static_cast<off_t>(startOff), SEEK_SET) != 0) return;
                                    size_t carry = 0;
                                    uint64_t done = 0;
                                    while (done < clampedLen) {
                                        const size_t want = static_cast<size_t>(std::min<uint64_t>(kChunk, clampedLen - done));
                                        const size_t got = std::fread(buf.data() + carry, 1, want, fp);
                                        if (got == 0) break;
                                        const size_t total = carry + got;
                                        const uint64_t baseOff = startOff + done - static_cast<uint64_t>(carry);
                                        for (size_t p = 0; p + 24u <= total; ++p) {
                                            const uint8_t b0 = buf[p];
                                            if (b0 == 'M' && buf[p + 1] == 'T' && buf[p + 2] == 'L' && buf[p + 3] == 'B') {
                                                rawMtlbHits++;
                                                uint16_t verMaj = 0;
                                                uint64_t mSize = 0;
                                                std::memcpy(&verMaj, buf.data() + p + 6, 2);
                                                std::memcpy(&mSize, buf.data() + p + 16, 8);
                                                const uint16_t majMasked = static_cast<uint16_t>(verMaj & 0x7FFFu);
                                                if (majMasked >= 1u && majMasked <= 4u && mSize >= 64ULL && mSize <= e.size) {
                                                    if (mtlbHits == 0) firstMtlbOff = baseOff + p;
                                                    mtlbHits++;
                                                }
                                            } else if ((b0 == 0xDE && buf[p + 1] == 0xC0 && buf[p + 2] == 0x17 && buf[p + 3] == 0x0B) ||
                                                       (b0 == 'B' && buf[p + 1] == 'C' && buf[p + 2] == 0xC0 && buf[p + 3] == 0xDE)) {
                                                if (bcHits == 0) firstBcOff = baseOff + p;
                                                bcHits++;
                                            } else if (b0 == 'P' && buf[p + 1] == 'K' && buf[p + 2] == 0x03 && buf[p + 3] == 0x04) {
                                                if (zipHits == 0 && firstContainerOff == 0) { firstContainerOff = baseOff + p; firstContainerTag = "PK"; }
                                                zipHits++;
                                            } else if (b0 == 0x28 && buf[p + 1] == 0xB5 && buf[p + 2] == 0x2F && buf[p + 3] == 0xFD) {
                                                if (zstdHits == 0 && firstContainerOff == 0) { firstContainerOff = baseOff + p; firstContainerTag = "zstd"; }
                                                zstdHits++;
                                            } else if (b0 == 0x04 && buf[p + 1] == 0x22 && buf[p + 2] == 0x4D && buf[p + 3] == 0x18) {
                                                if (lz4Hits == 0 && firstContainerOff == 0) { firstContainerOff = baseOff + p; firstContainerTag = "lz4"; }
                                                lz4Hits++;
                                            } else if (b0 == 0x1F && buf[p + 1] == 0x8B && buf[p + 2] == 0x08 && buf[p + 3] == 0x00) {
                                                gzipHits++;
                                            } else if (b0 == 'b' && buf[p + 1] == 'p' && buf[p + 2] == 'l' && buf[p + 3] == 'i' &&
                                                       buf[p + 4] == 's' && buf[p + 5] == 't' && buf[p + 6] == '0' && buf[p + 7] == '0') {
                                                bplistHits++;
                                            } else if (b0 == 'R' && buf[p + 1] == 'I' && buf[p + 2] == 'F' && buf[p + 3] == 'F') {
                                                riffHits++;
                                            } else if (b0 == 'B' && buf[p + 1] == 'K' && buf[p + 2] == 'H' && buf[p + 3] == 'D') {
                                                bkhdHits++;
                                            }
                                        }
                                        done += got;
                                        totalScanned += got;
                                        if (total >= 24u) {
                                            carry = 24u;
                                            std::memmove(buf.data(), buf.data() + total - carry, carry);
                                        } else {
                                            carry = total;
                                        }
                                    }
                                };
                                scanRange(0ULL, kPrefixCap);
                                if (e.size > kPrefixCap + kTailCap) {
                                    const uint64_t midStart = kPrefixCap;
                                    const uint64_t midSpan = e.size - kPrefixCap - kTailCap;
                                    const uint64_t stride = midSpan / kSampleCount;
                                    for (size_t wi = 0; wi < kSampleCount; ++wi) {
                                        const uint64_t off = midStart + stride * static_cast<uint64_t>(wi);
                                        scanRange(off, kSampleWin);
                                    }
                                    scanRange(e.size - kTailCap, kTailCap);
                                } else if (e.size > kPrefixCap) {
                                    scanRange(kPrefixCap, e.size - kPrefixCap);
                                }
                                std::fclose(fp);
                                bl << "  Deep scan " << e.name << " (" << (totalScanned / (1024ULL * 1024ULL))
                                   << "MB/" << (e.size / (1024ULL * 1024ULL)) << "MB): validMTLB=" << mtlbHits
                                   << " rawMTLB=" << rawMtlbHits;
                                if (mtlbHits > 0) bl << " (first@0x" << std::hex << firstMtlbOff << std::dec << ")";
                                bl << " | bcWrap=" << bcHits;
                                if (bcHits > 0) bl << " (first@0x" << std::hex << firstBcOff << std::dec << ")";
                                bl << " | zip=" << zipHits << " zstd=" << zstdHits << " lz4=" << lz4Hits
                                   << " gz=" << gzipHits << " bplist=" << bplistHits
                                   << " riff=" << riffHits << " bkhd=" << bkhdHits;
                                if (firstContainerOff > 0) {
                                    bl << " (1st=" << firstContainerTag << "@0x" << std::hex << firstContainerOff << std::dec << ")";
                                }
                                bl << "\n";
                                // Fast PK\x03\x04 Local File Header walker for 2K 0A archive (to locate real Metal shaders)
                                if (firstContainerOff > 0 && std::strcmp(firstContainerTag, "PK") == 0) {
                                    FILE* zfp = std::fopen(e.path.c_str(), "rb");
                                    if (zfp) {
                                        const auto walkStart = std::chrono::steady_clock::now();
                                        uint64_t entriesOk = 0;
                                        uint64_t totalCompBytes = 0;
                                        uint64_t totalUncompBytes = 0;
                                        uint64_t mtlbDecompHits = 0;
                                        uint64_t bcDecompHits = 0;
                                        uint64_t metalSrcHits = 0;
                                        bool hitTimeCap = false;
                                        std::unordered_map<std::string, uint64_t> extCounts;
                                        struct ShaderHit {
                                            std::string name;
                                            uint64_t dataOff;
                                            uint16_t method;
                                            uint32_t compSz;
                                            uint32_t uncompSz;
                                        };
                                        std::vector<ShaderHit> shaderHits;

                                        auto toLowerStr = [](std::string s) {
                                            for (char& ch : s) {
                                                ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                                            }
                                            return s;
                                        };
                                        auto readU16 = [](const uint8_t* p) -> uint16_t {
                                            return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
                                        };
                                        auto readU32 = [](const uint8_t* p) -> uint32_t {
                                            return static_cast<uint32_t>(p[0]) |
                                                   (static_cast<uint32_t>(p[1]) << 8) |
                                                   (static_cast<uint32_t>(p[2]) << 16) |
                                                   (static_cast<uint32_t>(p[3]) << 24);
                                        };
                                        auto isPrintableName = [](const std::string& nm) -> bool {
                                            if (nm.empty() || nm.size() > 260u) return false;
                                            for (unsigned char c : nm) {
                                                if (c < 32u || c > 126u) return false;
                                            }
                                            return true;
                                        };
                                        auto isShaderLike = [](const std::string& low) -> bool {
                                            static const char* kTokens[] = {
                                                "metallib", ".metal", "shader", "mtlb", "spirv", ".spv",
                                                ".air", ".fx", ".shd", ".glsl", "pipeline", "program",
                                                "vertex", "fragment", "compute", ".vs", ".ps", ".fs", ".cs"
                                            };
                                            for (const char* tok : kTokens) {
                                                if (low.find(tok) != std::string::npos) return true;
                                            }
                                            return false;
                                        };
                                        auto peekEntryHead = [&](const ShaderHit& sh, std::string& outTag) -> bool {
                                            outTag.clear();
                                            if (sh.dataOff >= e.size || sh.compSz == 0) return false;
                                            if (::fseeko(zfp, static_cast<off_t>(sh.dataOff), SEEK_SET) != 0) return false;
                                            uint8_t outBuf[64]{};
                                            size_t gotOut = 0;
                                            if (sh.method == 0u) {
                                                const size_t want = static_cast<size_t>(std::min<uint32_t>(sh.compSz, sizeof(outBuf)));
                                                gotOut = std::fread(outBuf, 1, want, zfp);
                                            } else if (sh.method == 8u) {
#ifdef LOKO2K_HAS_ZLIB
                                                const size_t inWant = static_cast<size_t>(std::min<uint32_t>(sh.compSz, 4096u));
                                                std::vector<uint8_t> inBuf(inWant);
                                                const size_t inGot = std::fread(inBuf.data(), 1, inWant, zfp);
                                                if (inGot > 0) {
                                                    z_stream zs{};
                                                    if (inflateInit2(&zs, -MAX_WBITS) == Z_OK) {
                                                        zs.next_in = inBuf.data();
                                                        zs.avail_in = static_cast<uInt>(inGot);
                                                        zs.next_out = outBuf;
                                                        zs.avail_out = static_cast<uInt>(sizeof(outBuf));
                                                        const int ir = inflate(&zs, Z_SYNC_FLUSH);
                                                        if (ir == Z_OK || ir == Z_STREAM_END || zs.total_out > 0) {
                                                            gotOut = static_cast<size_t>(zs.total_out);
                                                        }
                                                        inflateEnd(&zs);
                                                    }
                                                }
#else
                                                return false;
#endif
                                            } else {
                                                return false;
                                            }
                                            if (gotOut == 0) return false;
                                            if (gotOut >= 4 && std::memcmp(outBuf, "MTLB", 4) == 0) {
                                                mtlbDecompHits++;
                                                outTag = "MTLB!";
                                            } else if (gotOut >= 4 &&
                                                       ((outBuf[0] == 0xDE && outBuf[1] == 0xC0 && outBuf[2] == 0x17 && outBuf[3] == 0x0B) ||
                                                        (outBuf[0] == 'B' && outBuf[1] == 'C' && outBuf[2] == 0xC0 && outBuf[3] == 0xDE))) {
                                                bcDecompHits++;
                                                outTag = "AIR_BC!";
                                            } else if (gotOut >= 8 && std::memcmp(outBuf, "#include", 8) == 0) {
                                                metalSrcHits++;
                                                outTag = "SRC!";
                                            }
                                            std::ostringstream hs;
                                            hs << outTag;
                                            if (!outTag.empty()) hs << " ";
                                            const size_t hShow = std::min<size_t>(12u, gotOut);
                                            for (size_t hi = 0; hi < hShow; ++hi) {
                                                if (hi > 0) hs << " ";
                                                hs << std::hex << std::setw(2) << std::setfill('0') << static_cast<unsigned>(outBuf[hi]);
                                            }
                                            hs << std::setfill(' ') << std::dec << " \"";
                                            for (size_t hi = 0; hi < std::min<size_t>(16u, gotOut); ++hi) {
                                                const uint8_t c = outBuf[hi];
                                                hs << ((c >= 32 && c < 127) ? static_cast<char>(c) : '.');
                                            }
                                            hs << "\"";
                                            outTag = hs.str();
                                            return true;
                                        };

                                        // Multi-region scan across full 1590MB 0A (prefix + 20 mid windows + tail)
                                        std::unordered_map<uint16_t, uint64_t> methodCounts;
                                        std::vector<uint8_t> winBuf(4u * 1024u * 1024u);
                                        std::string firstM32Peek;
                                        std::string firstM27ShaderPeek;
                                        std::string firstM0Peek;
                                        std::string firstM8Info;
                                        ShaderHit firstM8Hit{};
                                        std::string firstGapPeek;
                                        uint64_t totalWinBytes = 0;
                                        auto readHexPreview = [&](uint64_t off, size_t nBytes) -> std::string {
                                            if (off >= e.size || nBytes == 0) return "";
                                            const size_t want = static_cast<size_t>(std::min<uint64_t>(nBytes, e.size - off));
                                            std::vector<uint8_t> tmp(want);
                                            if (::fseeko(zfp, static_cast<off_t>(off), SEEK_SET) != 0) return "";
                                            const size_t got = std::fread(tmp.data(), 1, want, zfp);
                                            if (got == 0) return "";
                                            std::ostringstream hs;
                                            for (size_t hi = 0; hi < got; ++hi) {
                                                if (hi > 0) hs << " ";
                                                hs << std::hex << std::setw(2) << std::setfill('0') << static_cast<unsigned>(tmp[hi]);
                                            }
                                            hs << std::setfill(' ') << std::dec << " \"";
                                            for (size_t hi = 0; hi < std::min<size_t>(16u, got); ++hi) {
                                                const uint8_t c = tmp[hi];
                                                hs << ((c >= 32 && c < 127) ? static_cast<char>(c) : '.');
                                            }
                                            hs << "\"";
                                            return hs.str();
                                        };
                                        auto scanPkWindow = [&](uint64_t startOff, uint64_t len) {
                                            if (startOff >= e.size || len == 0) return;
                                            const uint64_t endOff = std::min<uint64_t>(e.size, startOff + len);
                                            uint64_t cur = startOff;
                                            while (cur + 30ULL < endOff) {
                                                const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                                    std::chrono::steady_clock::now() - walkStart).count();
                                                if (elapsedMs >= 1200) {
                                                    hitTimeCap = true;
                                                    return;
                                                }
                                                const size_t want = static_cast<size_t>(std::min<uint64_t>(winBuf.size(), endOff - cur));
                                                if (::fseeko(zfp, static_cast<off_t>(cur), SEEK_SET) != 0) break;
                                                const size_t got = std::fread(winBuf.data(), 1, want, zfp);
                                                if (got < 30u) break;
                                                totalWinBytes += got;
                                                for (size_t sp = 0; sp + 30u <= got; ++sp) {
                                                    if (winBuf[sp] != 'P' || winBuf[sp + 1] != 'K' ||
                                                        winBuf[sp + 2] != 0x03 || winBuf[sp + 3] != 0x04) {
                                                        continue;
                                                    }
                                                    const uint16_t method = readU16(winBuf.data() + sp + 8);
                                                    const uint32_t compSz = readU32(winBuf.data() + sp + 18);
                                                    const uint32_t uncompSz = readU32(winBuf.data() + sp + 22);
                                                    const uint16_t nameLen = readU16(winBuf.data() + sp + 26);
                                                    const uint16_t extraLen = readU16(winBuf.data() + sp + 28);
                                                    if (method > 99u || nameLen == 0u || nameLen > 260u ||
                                                        static_cast<uint64_t>(compSz) > e.size ||
                                                        sp + 30u + nameLen > got) {
                                                        continue;
                                                    }
                                                    std::string name(reinterpret_cast<const char*>(winBuf.data() + sp + 30u), nameLen);
                                                    if (!isPrintableName(name)) continue;
                                                    const uint64_t entryOff = cur + sp;
                                                    const uint64_t dataOff = entryOff + 30ULL + nameLen + extraLen;
                                                    entriesOk++;
                                                    methodCounts[method]++;
                                                    totalCompBytes += compSz;
                                                    totalUncompBytes += uncompSz;

                                                    if (entriesOk == 1ULL && firstGapPeek.empty()) {
                                                        firstGapPeek = "after#0@0x" + ([&]() {
                                                            std::ostringstream os;
                                                            os << std::hex << (dataOff + compSz);
                                                            return os.str();
                                                        })() + ": " + readHexPreview(dataOff + compSz, 16u);
                                                    }
                                                    if (method == 32u && firstM32Peek.empty()) {
                                                        firstM32Peek = name + " raw=" + readHexPreview(dataOff, 24u);
                                                    }
                                                    if (method == 0u && firstM0Peek.empty() && compSz >= 8u) {
                                                        firstM0Peek = name + " raw=" + readHexPreview(dataOff, 24u);
                                                    }
                                                    if (method == 8u && firstM8Hit.name.empty() && compSz >= 8u) {
                                                        firstM8Hit = {name, dataOff, method, compSz, uncompSz};
                                                    }

                                                    const std::string low = toLowerStr(name);
                                                    if (method == 27u && firstM27ShaderPeek.empty() && low.find(".shader") != std::string::npos) {
                                                        firstM27ShaderPeek = name + " raw=" + readHexPreview(dataOff, 32u);
                                                    }
                                                    const size_t dotPos = low.find_last_of('.');
                                                    const size_t slashPos = low.find_last_of('/');
                                                    const bool hasExt = (dotPos != std::string::npos &&
                                                                         (slashPos == std::string::npos || dotPos > slashPos) &&
                                                                         dotPos + 1 < low.size() && low.size() - dotPos <= 16u);
                                                    const std::string ext = hasExt ? low.substr(dotPos) : "(none)";
                                                    extCounts[ext]++;
                                                    if (shaderHits.size() < 24u && isShaderLike(low)) {
                                                        shaderHits.push_back({name, dataOff, method, compSz, uncompSz});
                                                    }
                                                    // Restore file pos only if readHexPreview moved it (safe via next loop fseeko)
                                                    sp += 29u + nameLen;
                                                }
                                                if (got <= 320u) break;
                                                cur += static_cast<uint64_t>(got - 320u);
                                            }
                                        };

                                        // Window 0: prefix 20MB from first PK; 20 evenly spaced 4MB windows; tail 16MB
                                        scanPkWindow(firstContainerOff, 20ULL * 1024ULL * 1024ULL);
                                        if (!hitTimeCap && e.size > 40ULL * 1024ULL * 1024ULL) {
                                            const uint64_t midStart = firstContainerOff + 20ULL * 1024ULL * 1024ULL;
                                            const uint64_t tailStart = e.size - 16ULL * 1024ULL * 1024ULL;
                                            if (tailStart > midStart) {
                                                const uint64_t kMidWins = 20ULL;
                                                const uint64_t stride = (tailStart - midStart) / kMidWins;
                                                for (uint64_t wi = 0; wi < kMidWins && !hitTimeCap; ++wi) {
                                                    scanPkWindow(midStart + stride * wi, 4ULL * 1024ULL * 1024ULL);
                                                }
                                            }
                                            if (!hitTimeCap) scanPkWindow(tailStart, 16ULL * 1024ULL * 1024ULL);
                                        }

                                        std::vector<std::string> peeks;
                                        for (size_t si = 0; si < shaderHits.size() && peeks.size() < 6u; ++si) {
                                            std::string tag;
                                            if (peekEntryHead(shaderHits[si], tag)) {
                                                peeks.push_back(shaderHits[si].name + ": " + tag);
                                            }
                                        }
                                        if (!firstM8Hit.name.empty()) {
                                            std::string tag;
                                            if (peekEntryHead(firstM8Hit, tag)) {
                                                firstM8Info = firstM8Hit.name + " -> " + tag;
                                            }
                                        }
                                        std::fclose(zfp);

                                        std::vector<std::pair<std::string, uint64_t>> extVec(extCounts.begin(), extCounts.end());
                                        std::sort(extVec.begin(), extVec.end(), [](const auto& a, const auto& b) {
                                            return a.second > b.second;
                                        });
                                        std::vector<std::pair<uint16_t, uint64_t>> mVec(methodCounts.begin(), methodCounts.end());
                                        std::sort(mVec.begin(), mVec.end(), [](const auto& a, const auto& b) {
                                            return a.second > b.second;
                                        });
                                        const auto walkMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                            std::chrono::steady_clock::now() - walkStart).count();
                                        bl << "  0A ZIP multi-scan: entries=" << entriesOk
                                           << " (scanned=" << (totalWinBytes / (1024ULL * 1024ULL)) << "MB/"
                                           << (e.size / (1024ULL * 1024ULL)) << "MB, " << walkMs << "ms"
                                           << (hitTimeCap ? ", TIME_CAP" : "")
                                           << ", comp=" << (totalCompBytes / (1024ULL * 1024ULL)) << "MB"
                                           << ", uncomp=" << (totalUncompBytes / (1024ULL * 1024ULL)) << "MB)\n";
                                        bl << "  0A ZIP methods:";
                                        for (const auto& mv : mVec) {
                                            bl << " m" << mv.first << "=" << mv.second;
                                        }
                                        bl << "\n";
                                        bl << "  0A ZIP exts (" << extVec.size() << " uniq):";
                                        for (size_t ei = 0; ei < extVec.size() && ei < 18u; ++ei) {
                                            bl << " " << extVec[ei].first << "=" << extVec[ei].second;
                                        }
                                        bl << "\n";
                                        if (!firstM32Peek.empty()) {
                                            bl << "  0A m=32 peek: " << firstM32Peek << "\n";
                                        }
                                        if (!firstM27ShaderPeek.empty()) {
                                            bl << "  0A m=27 .shader peek: " << firstM27ShaderPeek << "\n";
                                        }
                                        if (!firstM0Peek.empty()) {
                                            bl << "  0A m=0 store peek: " << firstM0Peek << "\n";
                                        }
                                        if (!firstM8Info.empty()) {
                                            bl << "  0A m=8 inflate peek: " << firstM8Info << "\n";
                                        }
                                        if (!firstGapPeek.empty()) {
                                            bl << "  0A gap peek: " << firstGapPeek << "\n";
                                        }
                                        bl << "  0A ZIP shaderMatches=" << shaderHits.size()
                                           << " (MTLB=" << mtlbDecompHits << " AIR_BC=" << bcDecompHits
                                           << " SRC=" << metalSrcHits
#ifdef LOKO2K_HAS_ZLIB
                                           << " zlib=ON"
#else
                                           << " zlib=OFF"
#endif
                                           << ")\n";
                                        for (size_t pi = 0; pi < shaderHits.size() && pi < 16u; ++pi) {
                                            const auto& sh = shaderHits[pi];
                                            bl << "    * " << sh.name << " @0x" << std::hex << sh.dataOff << std::dec
                                               << " m=" << sh.method << " c=" << sh.compSz << " u=" << sh.uncompSz << "\n";
                                        }
                                        for (const auto& pk : peeks) {
                                            bl << "    > " << pk << "\n";
                                        }
                                    }
                                }
                            }
                            break;
                        }
                    }
                    // Scan mapped Mach-O binary segments for embedded MTLB / bitcode / shader strings
                    if (gCpu.memoryBase() != nullptr && !img.segments.empty()) {
                        const uint8_t* mBase = gCpu.memoryBase();
                        const size_t mSize = gCpu.memorySize();
                        uint64_t binRawMtlb = 0;
                        uint64_t binValidMtlb = 0;
                        uint64_t binFirstMtlb = 0;
                        uint64_t binBcHits = 0;
                        uint64_t binMetallibStr = 0;
                        uint64_t binAirStr = 0;
                        for (const auto& seg : img.segments) {
                            if (seg.vmAddr >= mSize || seg.fileSize == 0) continue;
                            const uint64_t segLen = std::min<uint64_t>(seg.fileSize, mSize - seg.vmAddr);
                            if (segLen < 24ULL) continue;
                            const uint8_t* sp = mBase + seg.vmAddr;
                            for (uint64_t p = 0; p + 24ULL <= segLen; ++p) {
                                const uint8_t b0 = sp[p];
                                if (b0 == 'M' && sp[p + 1] == 'T' && sp[p + 2] == 'L' && sp[p + 3] == 'B') {
                                    binRawMtlb++;
                                    uint16_t verMaj = 0;
                                    uint64_t szField = 0;
                                    std::memcpy(&verMaj, sp + p + 6, 2);
                                    std::memcpy(&szField, sp + p + 16, 8);
                                    const uint16_t majMasked = static_cast<uint16_t>(verMaj & 0x7FFFu);
                                    if (majMasked >= 1u && majMasked <= 4u && szField >= 64ULL && szField <= segLen) {
                                        if (binValidMtlb == 0) binFirstMtlb = seg.vmAddr + p;
                                        binValidMtlb++;
                                    }
                                } else if ((b0 == 0xDE && sp[p + 1] == 0xC0 && sp[p + 2] == 0x17 && sp[p + 3] == 0x0B) ||
                                           (b0 == 'B' && sp[p + 1] == 'C' && sp[p + 2] == 0xC0 && sp[p + 3] == 0xDE)) {
                                    binBcHits++;
                                } else if (b0 == 'm' && p + 8ULL <= segLen &&
                                           std::memcmp(sp + p, "metallib", 8) == 0) {
                                    binMetallibStr++;
                                } else if (b0 == 'a' && p + 5ULL <= segLen &&
                                           std::memcmp(sp + p, "air64", 5) == 0) {
                                    binAirStr++;
                                }
                            }
                        }
                        bl << "  Mach-O shader scan: validMTLB=" << binValidMtlb
                           << " rawMTLB=" << binRawMtlb;
                        if (binValidMtlb > 0) bl << " (first@0x" << std::hex << binFirstMtlb << std::dec << ")";
                        bl << " | bcWrap=" << binBcHits
                           << " | \"metallib\"=" << binMetallibStr
                           << " | \"air64\"=" << binAirStr << "\n";
                    }
                    out += bl.str();
                }
            }
        } else {
            out += "Metal Libraries (.metallib): " + std::to_string(libs.size()) + " found\n";
            for (const auto& lib : libs) {
                if (lib.valid) {
                    out += "  - " + lib.fileName + " (" + std::to_string(lib.fileSizeBytes / 1024ULL) +
                           " KB) MTLB v" + std::to_string(lib.versionMajor) + "." + std::to_string(lib.versionMinor) +
                           " | funcs=" + std::to_string(lib.functionCount) +
                           " (V=" + std::to_string(lib.vertexCount) +
                           " F=" + std::to_string(lib.fragmentCount) +
                           " K=" + std::to_string(lib.kernelCount) +
                           " O=" + std::to_string(lib.otherCount) + ")" +
                           " | bitcode=" + std::to_string(lib.bitcodeSizeBytes / 1024ULL) + " KB" +
                           " (AIR=" + (lib.hasAirBitcodeMagic ? "YES" : "NO") + ")\n";
                    if (!lib.sampleFunctions.empty()) {
                        std::string sfn;
                        for (size_t si = 0; si < lib.sampleFunctions.size() && si < 6; ++si) {
                            if (si > 0) sfn += ", ";
                            sfn += lib.sampleFunctions[si];
                        }
                        out += "    samples: " + sfn + "\n";
                    }
                } else {
                    out += "  - " + lib.fileName + " (" + std::to_string(lib.fileSizeBytes / 1024ULL) +
                           " KB) invalid: " + lib.error + "\n";
                }
            }
        }
    }
    uint64_t lastInspectedClassPtr = 0;
    const bool is2GbArena = arenaBytes >= (2ULL * 1024ULL * 1024ULL * 1024ULL);
    uint64_t nextHeapAddr = 0x20000000ULL;
    const uint64_t heapArenaEnd = is2GbArena ? 0x78000000ULL : 0x3E000000ULL; // 1408 MB or 480 MB real guest heap
    uint64_t nextCStringAddr = is2GbArena ? 0x7E700000ULL : 0x3E700000ULL;
    const uint64_t cStringArenaEnd = is2GbArena ? 0x7E7FFF00ULL : 0x3E7FFF00ULL;
    bool enteredAppDelegate = false;
    uint64_t appDelegateHandle = 0;
    uint64_t appDelegateClassPtr = 0;
    std::string appDelegateClassName;
    uint64_t glViewClsPtr = 0;
    uint64_t movieViewClsPtr = 0;
    uint64_t movieVcClsPtr = 0;
    uint64_t uiAppHandle = 0;
    int lifecycleStage = 0; // 0=rootVC viewDidLoad, 1=spawned NSThreads, 2=viewWillAppear, 3=viewDidAppear, 4=didBecomeActive, 5=displayLinkTicks, 6=done
    int spawnedThreadCount = 0;
    constexpr int kMaxSpawnedThreads = 2;
    int displayLinkTickCount = 0;
    constexpr int kMaxDisplayLinkTicks = 350;
    bool vcmainLoopActive = false;
    size_t mtxContendLogCount = 0;
    size_t mainMtxSwitchCount = 0;
    size_t mainMtxBreakCount = 0;
    size_t mainMtxAbbaCount = 0;
    size_t workerMtxAbbaCount = 0;
    size_t nilMsgSendCount = 0;
    size_t stackGuardLogCount = 0;
    size_t bzeroCount = 0;
    size_t memsetCount = 0;
    size_t memcpyCount = 0;
    size_t strlenCount = 0;
    size_t strcmpCount = 0;
    uint64_t memcmpEqCount = 0;
    uint64_t lastMemcmpLr = 0;
    uint64_t lastMemcmpP1 = 0;
    uint64_t lastMemcmpP2 = 0;
    uint64_t lastMemcmpLen = 0;
    int lastMemcmpRes = 0;
    struct MemcmpSample {
        uint64_t lr = 0;
        uint64_t p1 = 0;
        uint64_t p2 = 0;
        uint64_t len = 0;
        int res = 0;
        char s1[33]{};
        char s2[33]{};
    };
    std::array<MemcmpSample, 8> memcmpSamples{};
    size_t memcmpSampleCount = 0;
    uint64_t lastSampleMemcmpP2 = 0;
    uint64_t lastSampleMemcmpLr = 0;
    auto copyPrintableSample = [](char dst[33], const uint8_t* src, size_t n) {
        const size_t k = std::min<size_t>(n, 32u);
        for (size_t i = 0; i < k; ++i) {
            const uint8_t ch = src[i];
            dst[i] = (ch >= 0x20u && ch <= 0x7Eu) ? static_cast<char>(ch) : '.';
        }
        dst[k] = '\0';
    };
    size_t autopoolPushCount = 0;
    size_t autopoolPopCount = 0;
    size_t objcRetainLogCount = 0;
    size_t objcReleaseLogCount = 0;
    size_t nsAutoPoolAllocCount = 0;
    size_t mtlDescAllocLogCount = 0;
    size_t pthreadCreateCount = 0;
    uint64_t firstPthreadFn = 0;
    size_t pthreadWaitCount = 0;
    size_t sleepYieldCount = 0;
    size_t timeQueryCount = 0;
    uint64_t lastSyncedFastGtod = 0ULL;
    std::vector<uint64_t> mainSymCounts(img.chainedImports.size(), 0ULL);
    std::unordered_map<uint64_t, uint32_t> pageSamples;
    pageSamples.reserve(512);
    std::unordered_map<uint64_t, uint32_t> hot6cSamples;
    std::array<uint32_t, 64> hot31bBuckets{};
    std::array<uint32_t, 64> hot35eBuckets{};
    std::array<uint32_t, 64> hot16kBuckets{};
    std::array<uint32_t, 64> hot360Buckets{};
    std::array<uint32_t, 64> hot3cBuckets{};
    std::array<uint32_t, 64> hot128Buckets{};
    std::array<uint32_t, 64> hot318fBuckets{};
    std::array<uint32_t, 64> hot3190Buckets{};
    std::array<uint32_t, 64> hot15kBuckets{};
    std::array<uint32_t, 64> hot347Buckets{};
    uint64_t stubBzeroPc = 0ULL;
    uint64_t stubGtodPc = 0ULL;
    uint64_t stubClkNsPc = 0ULL;
    uint64_t stubMsgSendPc = 0ULL;
    struct MtxMissLrEntry {
        uint64_t lr = 0;
        uint64_t sampleMtx = 0;
        uint32_t count = 0;
    };
    std::array<MtxMissLrEntry, 24> mtxMissLrTable{};
    size_t mtxMissLrUsed = 0;
    uint32_t pageSampleTick = 0;
    size_t pageSampleTotal = 0;
    size_t pageSampleOverflow = 0;
    std::vector<uint64_t> callReturnStack;
    loko2k::HleDispatchContext hleCtx{
        gRuntime, gCpu, img, nextHeapAddr, heapArenaEnd,
        nextCStringAddr, cStringArenaEnd, callReturnStack, out
    };
    hleCtx.graphics = &gGraphics;
    auto tryDispatchRootVcSelector = [&](const char* selName, uint64_t arg2) -> bool {
        uint64_t keyWin = 0;
        if (uiAppHandle == 0 || !gRuntime.getObjProp(uiAppHandle, "keyWindow", keyWin) || keyWin == 0) {
            return false;
        }
        const uint64_t rootVc = gRuntime.getWindowRootVC(keyWin);
        if (rootVc == 0) return false;
        std::string vcCls;
        uint64_t vcClsPtr = 0;
        if (!gRuntime.lookupObjectInstance(rootVc, vcCls, vcClsPtr) || vcClsPtr == 0) {
            return false;
        }
        const uint64_t imp = findObjcHierarchyMethodImp(gCpu.memoryBase(), gCpu.memorySize(), vcClsPtr, selName);
        if (imp != 0 && imp + 4 <= gCpu.memorySize()) {
            std::ostringstream lc;
            lc << "=== UIKit -> dispatching -[" << vcCls << " " << selName
               << "] @ IMP=0x" << std::hex << imp << std::dec << " ===\n";
            out += lc.str();
            gCpu.enterMethod(imp, rootVc, 0, arg2, 0);
            return true;
        }
        out += "  -> UIKit -[" + vcCls + " " + selName + "] has no guest override; skipping.\n";
        return false;
    };
    auto tryAdvanceAppLifecycle = [&]() -> bool {
        if (!enteredAppDelegate) return false;
        while (lifecycleStage < 6) {
            if (lifecycleStage == 0) {
                lifecycleStage = 1;
                if (tryDispatchRootVcSelector("viewDidLoad", 0)) return true;
                continue;
            }
            if (lifecycleStage == 1) {
                lifecycleStage = 2;
                if (tryDispatchRootVcSelector("viewWillAppear:", 0)) return true;
                continue;
            }
            if (lifecycleStage == 2) {
                lifecycleStage = 3;
                if (tryDispatchRootVcSelector("viewDidAppear:", 0)) return true;
                continue;
            }
            if (lifecycleStage == 3) {
                lifecycleStage = 4;
                const uint64_t activeImp = (appDelegateClassPtr != 0)
                    ? findObjcHierarchyMethodImp(gCpu.memoryBase(), gCpu.memorySize(), appDelegateClassPtr, "applicationDidBecomeActive:")
                    : 0;
                if (activeImp != 0 && activeImp + 4 <= gCpu.memorySize()) {
                    std::ostringstream lc;
                    lc << "=== UIApplicationMain -> dispatching -[" << appDelegateClassName
                       << " applicationDidBecomeActive:] @ IMP=0x" << std::hex << activeImp << std::dec << " ===\n";
                    out += lc.str();
                    gCpu.enterMethod(activeImp, appDelegateHandle, 0, uiAppHandle, 0);
                    return true;
                }
                continue;
            }
            if (lifecycleStage == 4) {
                loko2k::IosRuntime::PendingThreadEntry pe{};
                if (spawnedThreadCount < kMaxSpawnedThreads && gRuntime.popPendingThread(pe)) {
                    std::string tgtCls;
                    uint64_t tgtClsPtr = 0;
                    if (gRuntime.lookupObjectInstance(pe.target, tgtCls, tgtClsPtr) && tgtClsPtr != 0) {
                        const uint64_t imp = findObjcHierarchyMethodImp(gCpu.memoryBase(), gCpu.memorySize(), tgtClsPtr, pe.selName);
                        if (imp != 0 && imp + 4 <= gCpu.memorySize()) {
                            spawnedThreadCount++;
                            std::ostringstream lc;
                            lc << "=== NSThread #" << spawnedThreadCount
                               << (pe.name.empty() ? "" : " (\"" + pe.name + "\")")
                               << " -> dispatching -[" << tgtCls << " " << pe.selName
                               << "] @ IMP=0x" << std::hex << imp << std::dec << " ===\n";
                            out += lc.str();
                            if (pe.selName == "vcmainLoop") {
                                vcmainLoopActive = true;
                            }
                            gCpu.enterMethod(imp, pe.target, pe.selPtr, pe.arg, 0);
                            return true;
                        }
                        out += "  -> NSThread -[" + tgtCls + " " + pe.selName + "] IMP not found on guest class; skipping.\n";
                    } else {
                        std::ostringstream lc;
                        lc << "  -> NSThread target=0x" << std::hex << pe.target
                           << " (\"" << pe.selName << "\") not a tracked guest instance; skipping.\n";
                        out += lc.str();
                    }
                    continue;
                }
                lifecycleStage = 5;
                continue;
            }
            if (lifecycleStage == 5) {
                const uint64_t dlTarget = gRuntime.displayLinkTarget();
                const std::string& dlSel = gRuntime.displayLinkSelectorName();
                if (dlTarget != 0 && !dlSel.empty() && !gRuntime.isDisplayLinkPaused() && displayLinkTickCount < kMaxDisplayLinkTicks) {
                    std::string tgtCls;
                    uint64_t tgtClsPtr = 0;
                    if (gRuntime.lookupObjectInstance(dlTarget, tgtCls, tgtClsPtr) && tgtClsPtr != 0) {
                        const uint64_t tickImp = findObjcHierarchyMethodImp(gCpu.memoryBase(), gCpu.memorySize(), tgtClsPtr, dlSel);
                        if (tickImp != 0 && tickImp + 4 <= gCpu.memorySize()) {
                            displayLinkTickCount++;
                            if (displayLinkTickCount >= kMaxDisplayLinkTicks) {
                                lifecycleStage = 6;
                            }
                            if (displayLinkTickCount <= 5 || displayLinkTickCount == 10 ||
                                displayLinkTickCount == 20 || displayLinkTickCount == 30 ||
                                displayLinkTickCount == 45 || displayLinkTickCount == kMaxDisplayLinkTicks) {
                                std::ostringstream lc;
                                lc << "=== CADisplayLink tick #" << displayLinkTickCount
                                   << " -> dispatching -[" << tgtCls << " " << dlSel
                                   << "] @ IMP=0x" << std::hex << tickImp << std::dec
                                   << " (fps=" << gRuntime.displayLinkPreferredFps() << ") ===\n";
                                out += lc.str();
                            }
                            gCpu.enterMethod(tickImp, dlTarget, gRuntime.displayLinkSelectorPtr(), gRuntime.displayLinkHandle(), 0);
                            return true;
                        } else {
                            out += "  -> CADisplayLink registered (\"-[" + tgtCls + " " + dlSel + "]\") but IMP not found on guest class.\n";
                        }
                    }
                } else if (displayLinkTickCount == 0 && dlTarget != 0 && !dlSel.empty() && gRuntime.isDisplayLinkPaused()) {
                    out += "  -> CADisplayLink registered (\"" + dlSel + "\") but currently paused.\n";
                } else if (displayLinkTickCount == 0 && dlTarget == 0 && !dlSel.empty()) {
                    out += "  -> CADisplayLink registered (\"" + dlSel + "\") with target=nil (0x0) — cannot dispatch tick.\n";
                }
                lifecycleStage = 6;
                return false;
            }
        }
        return false;
    };
    constexpr size_t kTailRingCap = 64u;
    std::array<uint64_t, kTailRingCap> tailPcRing{};
    std::array<uint32_t, kTailRingCap> tailInsnRing{};
    size_t tailWriteIdx = 0;
    size_t tailCount = 0;
    size_t suppressedPcLines = 0;
    const int limit = maxSteps > 0 && maxSteps <= 2000000000 ? maxSteps : 4096;

    // Run real C++ static constructors (__init_offsets / __mod_init_func) before LC_MAIN
    bool inInitPhase = !mapRep.initFuncOffsets.empty();
    size_t initIdx = 0;
    size_t initOkCount = 0;
    size_t initTrapCount = 0;
    size_t initTimeoutCount = 0;
    int initStepsUsed = 0;
    int initLoopIter = 0;
    int mainStepsExecuted = 0;
    int mainNonStepIter = 0;
    bool hitStepBudget = false;
    int curInitSteps = 0;
    int mainHeadLogged = 0;
    constexpr int kMaxInitTotalSteps = 60000000;
    constexpr int kMaxInitLoopIter = kMaxInitTotalSteps + 100000;
    constexpr int kMaxStepsPerInit = 1500000;
    constexpr int kMaxStepsInit0 = 2000000; // Root pool bootstrapper (init[0]) initializes ~8,000+ slab entries
    constexpr int64_t kMaxInitElapsedMs = 4000LL;
    auto maxStepsForInit = [&](size_t idx) -> int {
        return (idx == 0u) ? kMaxStepsInit0 : kMaxStepsPerInit;
    };
    constexpr size_t kMaxInitTrapLogs = 30u;
    constexpr size_t kMaxInitTimeoutLogs = 20u;
    auto appendInitTrapDetails = [&](std::ostringstream& s) {
        const auto& ist = gCpu.state();
        s << " LR=0x" << std::hex << ist.x[30]
          << " X0=0x" << ist.x[0]
          << " X1=0x" << ist.x[1]
          << " X21=0x" << ist.x[21];
        uint64_t fp = ist.x[29];
        const uint8_t* memBase = gCpu.memoryBase();
        const size_t memSize = gCpu.memorySize();
        bool wroteBt = false;
        for (int frame = 0; frame < 4 && memBase && fp >= 0x1000ULL && (fp & 0x7ULL) == 0ULL &&
             fp <= memSize && memSize - fp >= 16u; ++frame) {
            uint64_t nextFp = 0;
            uint64_t retLr = 0;
            std::memcpy(&nextFp, memBase + fp, 8);
            std::memcpy(&retLr, memBase + fp + 8, 8);
            if (retLr == 0ULL) break;
            if (!wroteBt) {
                s << " bt=";
                wroteBt = true;
            } else {
                s << "<-";
            }
            s << "0x" << retLr;
            if (nextFp <= fp) break;
            fp = nextFp;
        }
        s << std::dec;
    };
    uint64_t lastBzeroDst = 0;
    uint64_t lastBzeroLen = 0;
    uint64_t init0FinalPc = 0;
    uint64_t init0FinalLr = 0;
    bool init0TimedOut = false;
    int firstNullWriteInitIdx = -2;
    auto nowMonotonicMs = []() -> int64_t {
        struct timespec ts{};
        clock_gettime(CLOCK_MONOTONIC, &ts);
        return static_cast<int64_t>(ts.tv_sec) * 1000LL + static_cast<int64_t>(ts.tv_nsec) / 1000000LL;
    };
    const int64_t traceStartMs = nowMonotonicMs();
    int64_t mainStartMs = traceStartMs;
    gCpu.loadEntry(mapRep.entryGuestOffset, arenaBytes - 0x1000);
    const loko2k::Arm64CpuState initBaseState = gCpu.state();
    size_t initLogMark = out.size();

    // Cooperative ARM64 multi-thread scheduler state (isolated stacks + TLS + mach TIDs + mutex/condvar sync)
    struct CoopThread {
        loko2k::Arm64CpuState cpu{};
        std::vector<uint64_t> callStack;
        std::array<uint64_t, 64> tls{};
        uint64_t machTid = 0;
        uint64_t pthreadHandle = 0;
        uint32_t heldMutexCount = 0;
        uint64_t waitMutexAddr = 0;
        uint64_t waitCondAddr = 0;
        uint64_t relockMutexAddr = 0;
        bool waitIsTimed = false;
        size_t spawnIdx = 0;
        int state = 0; // 0=runnable, 2=finished, 3=trapped, 4=waiting
    };
    const uint64_t workerStackBase = is2GbArena ? 0x79000000ULL : 0x3E800000ULL;
    const uint64_t workerStackStride = is2GbArena ? 0x80000ULL : 0x40000ULL; // 512 KB / 256 KB
    const size_t maxCoopWorkers = is2GbArena ? 28u : 14u;
    std::vector<CoopThread> coopWorkers;
    CoopThread mainSaved{};
    int activeCoopIdx = -1; // -1 = main thread, >=0 = coopWorkers[activeCoopIdx]
    size_t nextCoopPick = 0;
    size_t workersRunSinceMain = 0;
    int workerStepsTotal = 0;
    int curWorkerQuantumUsed = 0;
    int stepsSinceMainYield = 0;
    int stepsSinceTimedWake = 0;
    size_t timeQueriesAtLastYield = 0;
    size_t workerTrapLogs = 0;
    constexpr int kWorkerQuantumSteps = 64000;
    constexpr int kMainYieldIntervalSteps = 64000;
    constexpr int kTimedWakeIntervalSteps = 2000000;
    constexpr size_t kMainYieldTimeQueries = 128u;
    const int kWorkerTotalCap = (limit / 4) * 3;
    constexpr uint64_t kPerWorkerSpinCap = 4000000ULL;
    constexpr uint64_t kActiveWorkerSpinCap = 16000000ULL;
    bool dlCoopSpawned = false;
    int dlCoopWorkerIdx = -1;
    int nextDlTickMainSteps = 0;
    uint64_t dlTickImpCached = 0;
    uint64_t dlTargetCached = 0;
    bool gcdCoopSpawned = false;
    int gcdCoopWorkerIdx = -1;
    std::vector<uint64_t> firedAvEndItems;
    uint64_t mainMachTidCalls = 0;
    uint64_t wkMachTidCalls = 0;
    uint64_t mainGetTimeCalls = 0;
    uint64_t wkGetTimeCalls = 0;
    uint64_t mainBcastCalls = 0;
    uint64_t wkBcastCalls = 0;
    uint64_t mainMsgSendCalls = 0;
    uint64_t wkMsgSendCalls = 0;
    auto workerSpinCapFor = [&](const loko2k::SpawnedThreadRecord& rec) -> uint64_t {
        if (rec.threadName == "VCGlobalAsyncThread" ||
            rec.threadName == "BootHelperRender") {
            return 640000000ULL;
        }
        if (rec.threadName.rfind("BkgJob", 0) == 0) {
            return 240000000ULL;
        }
        if (rec.threadName.find("Render") != std::string::npos) {
            return 480000000ULL;
        }
        if (rec.threadName == "VCAUDIO3") {
            return 16000000ULL;
        }
        if (rec.threadName == "GCDMainQ" || rec.threadName == "GCDQueue" ||
            rec.wakeCount >= 64ULL) {
            return kActiveWorkerSpinCap;
        }
        return kPerWorkerSpinCap;
    };

    auto releaseMutexesOwnedBy = [&](uint64_t tid) {
        if (tid == 0) return;
        std::vector<uint64_t> freed;
        for (auto& kv : hleCtx.coopMutexes) {
            if (kv.second.ownerTid == tid && kv.second.depth > 0) {
                kv.second.ownerTid = 0;
                kv.second.depth = 0;
                freed.push_back(kv.first);
            }
        }
        for (uint64_t m : freed) {
            for (auto& w : coopWorkers) {
                if (w.state == 4 && w.waitMutexAddr == m) {
                    w.waitMutexAddr = 0;
                    w.state = 0;
                    auto& rec = hleCtx.spawnedThreads[w.spawnIdx];
                    rec.state = 0;
                    rec.waitingOn = 0;
                    rec.wakeCount++;
                }
            }
            if (mainSaved.waitMutexAddr == m) mainSaved.waitMutexAddr = 0;
        }
    };

    auto decOwnerHeldMutexCount = [&](uint64_t ownerTid, uint32_t depth) {
        if (ownerTid == 0 || depth == 0) return;
        if (ownerTid == hleCtx.currentMachThreadId) {
            hleCtx.currentHeldMutexCount = (hleCtx.currentHeldMutexCount >= depth)
                ? (hleCtx.currentHeldMutexCount - depth) : 0u;
        }
        if (ownerTid == 0x102ULL) {
            if (activeCoopIdx >= 0) {
                mainSaved.heldMutexCount = (mainSaved.heldMutexCount >= depth)
                    ? (mainSaved.heldMutexCount - depth) : 0u;
            }
            return;
        }
        for (auto& cw : coopWorkers) {
            if (cw.machTid == ownerTid) {
                cw.heldMutexCount = (cw.heldMutexCount >= depth)
                    ? (cw.heldMutexCount - depth) : 0u;
                break;
            }
        }
    };

    auto resetBrokenVCMutex = [&](uint64_t mtxAddr, uint64_t brokenOwner) {
        if (mtxAddr < 0x1000ULL || brokenOwner == 0) return;
        uint8_t* mBase = gCpu.memoryBase();
        const size_t mSize = gCpu.memorySize();
        if (!mBase || mtxAddr + 0x4CULL > mSize) return;
        uint32_t vcOwner = 0, vcDepth = 0, vcRec = 0;
        std::memcpy(&vcOwner, mBase + mtxAddr + 0x40ULL, 4);
        std::memcpy(&vcDepth, mBase + mtxAddr + 0x44ULL, 4);
        std::memcpy(&vcRec,   mBase + mtxAddr + 0x48ULL, 4);
        if (vcRec == 1u && static_cast<uint64_t>(vcOwner) == brokenOwner && vcDepth > 0u) {
            const uint32_t negOne = 0xFFFFFFFFu;
            const uint32_t zero = 0u;
            std::memcpy(mBase + mtxAddr + 0x40ULL, &negOne, 4);
            std::memcpy(mBase + mtxAddr + 0x44ULL, &zero, 4);
        }
    };

    auto wakeWaitersOnMutex = [&](uint64_t m) {
        if (m == 0) return;
        for (auto& cw : coopWorkers) {
            if (cw.state == 4 && cw.waitMutexAddr == m) {
                cw.waitMutexAddr = 0;
                cw.state = 0;
                auto& rec = hleCtx.spawnedThreads[cw.spawnIdx];
                rec.state = 0;
                rec.waitingOn = 0;
                rec.wakeCount++;
            }
        }
        if (mainSaved.waitMutexAddr == m) mainSaved.waitMutexAddr = 0;
    };

    auto flushCoopSyncEvents = [&]() {
        if (hleCtx.coopWakeMutexAddr != 0) {
            const uint64_t m = hleCtx.coopWakeMutexAddr;
            hleCtx.coopWakeMutexAddr = 0;
            bool anyStillWaiting = false;
            for (auto& w : coopWorkers) {
                if (w.state == 4 && w.waitMutexAddr == m) {
                    w.waitMutexAddr = 0;
                    w.state = 0;
                    auto& rec = hleCtx.spawnedThreads[w.spawnIdx];
                    rec.state = 0;
                    rec.waitingOn = 0;
                    rec.wakeCount++;
                } else if (w.state == 4 && w.waitMutexAddr != 0) {
                    anyStillWaiting = true;
                }
            }
            if (mainSaved.waitMutexAddr == m) mainSaved.waitMutexAddr = 0;
            if (mainSaved.waitMutexAddr != 0) anyStillWaiting = true;
            hleCtx.coopAnyMutexWaiter = anyStillWaiting;
        }
        if (hleCtx.coopSignalCondAddr != 0) {
            const uint64_t c = hleCtx.coopSignalCondAddr;
            const bool broadcast = hleCtx.coopSignalBroadcast;
            hleCtx.coopSignalCondAddr = 0;
            hleCtx.coopSignalBroadcast = false;
            size_t woke = 0;
            for (auto& w : coopWorkers) {
                if (w.state == 4 && w.waitCondAddr == c) {
                    w.waitCondAddr = 0;
                    w.waitIsTimed = false;
                    w.state = 0;
                    auto& rec = hleCtx.spawnedThreads[w.spawnIdx];
                    rec.state = 0;
                    rec.waitingOn = 0;
                    rec.wakeCount++;
                    woke++;
                    if (!broadcast) break;
                }
            }
            if (woke > 0) {
                hleCtx.condWakeMatchCount += woke;
            } else {
                hleCtx.condWakeMissCount++;
            }
            if (hleCtx.condSyncLog.size() < 24u) {
                std::ostringstream cs;
                cs << "  -> flush " << (broadcast ? "BCAST" : "SIG")
                   << " cond=0x" << std::hex << c << std::dec
                   << " woke=" << woke;
                hleCtx.condSyncLog.push_back(cs.str());
            }
        }
    };

    auto wakeTimedCondWaiters = [&]() {
        for (auto& w : coopWorkers) {
            if (w.state == 4 && w.waitCondAddr != 0 && w.waitIsTimed) {
                w.waitCondAddr = 0;
                w.waitIsTimed = false;
                w.state = 0;
                auto& rec = hleCtx.spawnedThreads[w.spawnIdx];
                rec.state = 0;
                rec.waitingOn = 0;
                rec.wakeCount++;
            }
        }
    };

    auto materializeCoopWorkers = [&]() {
        while (coopWorkers.size() < hleCtx.spawnedThreads.size() && coopWorkers.size() < maxCoopWorkers) {
            const size_t sidx = coopWorkers.size();
            auto& rec = hleCtx.spawnedThreads[sidx];
            if (rec.startFn == 0 || rec.startFn + 4ULL > gCpu.memorySize()) {
                rec.state = 3;
                rec.trapReason = "invalid startFn";
                CoopThread dead{};
                dead.spawnIdx = sidx;
                dead.state = 3;
                coopWorkers.push_back(std::move(dead));
                continue;
            }
            const uint64_t stackTop = workerStackBase + static_cast<uint64_t>(sidx + 1u) * workerStackStride - 0x1000ULL;
            if (stackTop + 0x100ULL > gCpu.memorySize()) break;
            rec.stackTop = stackTop;
            if (rec.machTid == 0) rec.machTid = 0x103ULL + static_cast<uint64_t>(sidx);
            CoopThread ct{};
            ct.cpu = initBaseState;
            ct.cpu.sp = stackTop;
            ct.cpu.pc = rec.startFn;
            ct.cpu.x[0] = rec.arg;
            ct.cpu.x[1] = rec.initX1;
            ct.cpu.x[2] = rec.initX2;
            ct.cpu.x[3] = 0;
            ct.cpu.x[29] = 0;
            ct.cpu.x[30] = 0; // return sentinel
            ct.cpu.halted = false;
            ct.machTid = rec.machTid;
            ct.pthreadHandle = rec.tidHandle;
            ct.spawnIdx = sidx;
            ct.state = 0;
            coopWorkers.push_back(std::move(ct));
        }
    };

    auto saveCurrentCoopThread = [&]() {
        if (activeCoopIdx < 0) {
            mainSaved.cpu = gCpu.state();
            mainSaved.callStack = callReturnStack;
            mainSaved.tls = hleCtx.tlsSlots;
            mainSaved.machTid = hleCtx.currentMachThreadId;
            mainSaved.pthreadHandle = hleCtx.currentPthreadHandle;
            mainSaved.heldMutexCount = hleCtx.currentHeldMutexCount;
            if (hleCtx.coopCondRelockMutexAddr != 0) {
                mainSaved.relockMutexAddr = hleCtx.coopCondRelockMutexAddr;
                hleCtx.coopCondRelockMutexAddr = 0;
            }
        } else {
            auto& w = coopWorkers[static_cast<size_t>(activeCoopIdx)];
            w.cpu = gCpu.state();
            w.callStack = callReturnStack;
            w.tls = hleCtx.tlsSlots;
            w.heldMutexCount = hleCtx.currentHeldMutexCount;
            auto& rec = hleCtx.spawnedThreads[w.spawnIdx];
            rec.lastPc = w.cpu.pc;
            if (hleCtx.coopWaitCondAddr != 0) {
                w.waitCondAddr = hleCtx.coopWaitCondAddr;
                w.waitIsTimed = hleCtx.coopWaitIsTimed;
                w.relockMutexAddr = hleCtx.coopCondRelockMutexAddr;
                w.waitMutexAddr = 0;
                w.state = 4;
                rec.state = 4;
                rec.waitingOn = w.waitCondAddr;
                hleCtx.coopWaitCondAddr = 0;
                hleCtx.coopWaitIsTimed = false;
                hleCtx.coopCondRelockMutexAddr = 0;
            } else if (hleCtx.coopWaitMutexAddr != 0) {
                w.waitMutexAddr = hleCtx.coopWaitMutexAddr;
                w.waitCondAddr = 0;
                w.state = 4;
                rec.state = 4;
                rec.waitingOn = w.waitMutexAddr;
                hleCtx.coopAnyMutexWaiter = true;
                hleCtx.coopWaitMutexAddr = 0;
            }
        }
    };

    auto restoreMainCoopThread = [&]() {
        activeCoopIdx = -1;
        gCpu.restoreState(mainSaved.cpu);
        callReturnStack = mainSaved.callStack;
        hleCtx.tlsSlots = mainSaved.tls;
        hleCtx.currentMachThreadId = 0x102ULL;
        gCpu.setCurrentMachThreadId(0x102ULL);
        hleCtx.currentPthreadHandle = mainSaved.pthreadHandle;
        hleCtx.currentHeldMutexCount = mainSaved.heldMutexCount;
        hleCtx.coopYieldRequested = false;
        hleCtx.coopThreadExitRequested = false;
        hleCtx.coopWaitCondAddr = 0;
        hleCtx.coopWaitMutexAddr = 0;
        hleCtx.coopCondRelockMutexAddr = 0;
        hleCtx.coopWaitIsTimed = false;
        if (mainSaved.relockMutexAddr != 0) {
            auto& ms = hleCtx.coopMutexes[mainSaved.relockMutexAddr];
            if (ms.ownerTid == 0 || ms.ownerTid == 0x102ULL) {
                ms.ownerTid = 0x102ULL;
                ms.depth++;
                hleCtx.currentHeldMutexCount++;
                mainSaved.relockMutexAddr = 0;
            }
        }
        stepsSinceMainYield = 0;
        timeQueriesAtLastYield = timeQueryCount;
        workersRunSinceMain = 0;
    };

    auto trySwitchToNextWorker = [&](uint64_t preferTid = 0, bool allowWrapToStart = true) -> bool {
        if (inInitPhase || workerStepsTotal >= kWorkerTotalCap) return false;
        if (!dlCoopSpawned && vcmainLoopActive && !gRuntime.isDisplayLinkPaused() &&
            gRuntime.displayLinkTarget() != 0 && !gRuntime.displayLinkSelectorName().empty()) {
            const uint64_t dlTarget = gRuntime.displayLinkTarget();
            const std::string& dlSel = gRuntime.displayLinkSelectorName();
            std::string tgtCls;
            uint64_t tgtClsPtr = 0;
            if (gRuntime.lookupObjectInstance(dlTarget, tgtCls, tgtClsPtr) && tgtClsPtr != 0) {
                const uint64_t tickImp = findObjcHierarchyMethodImp(gCpu.memoryBase(), gCpu.memorySize(), tgtClsPtr, dlSel);
                if (tickImp != 0 && tickImp + 4 <= gCpu.memorySize()) {
                    dlCoopSpawned = true;
                    dlTickImpCached = tickImp;
                    dlTargetCached = dlTarget;
                    displayLinkTickCount++;
                    nextDlTickMainSteps = mainStepsExecuted + 2500000;
                    loko2k::SpawnedThreadRecord dlRec{};
                    dlRec.startFn = tickImp;
                    dlRec.arg = dlTarget;
                    dlRec.initX1 = gRuntime.displayLinkSelectorPtr();
                    dlRec.initX2 = gRuntime.displayLinkHandle();
                    dlRec.threadName = "CADisplayLink";
                    dlRec.state = 0;
                    hleCtx.spawnedThreads.push_back(dlRec);
                    std::ostringstream dlc;
                    dlc << "=== CADisplayLink coop tick #1 -> spawning -[" << tgtCls << " " << dlSel
                        << "] @ IMP=0x" << std::hex << tickImp << std::dec << " ===\n";
                    out += dlc.str();
                }
            }
        }
        bool gcdJustArmed = false;
        auto popNextGcdBlock = [&](loko2k::PendingGcdBlock& outBlk) -> bool {
            if (hleCtx.gcdPendingBlocks.empty()) return false;
            size_t pickIdx = 0;
            for (size_t gi = 0; gi < hleCtx.gcdPendingBlocks.size(); ++gi) {
                if (hleCtx.gcdPendingBlocks[gi].isMainQueue) {
                    pickIdx = gi;
                    break;
                }
            }
            outBlk = hleCtx.gcdPendingBlocks[pickIdx];
            hleCtx.gcdPendingBlocks.erase(
                hleCtx.gcdPendingBlocks.begin() + static_cast<long>(pickIdx));
            return true;
        };
        auto popNextPendingNotif = [&](uint64_t& outPc, uint64_t& outX0, uint64_t& outX1,
                                       uint64_t& outX2, std::string& outDesc) -> bool {
            while (!hleCtx.pendingNotifs.empty()) {
                const loko2k::PendingNotifDispatch pn = hleCtx.pendingNotifs.front();
                hleCtx.pendingNotifs.erase(hleCtx.pendingNotifs.begin());
                if (pn.isBlock) {
                    if (pn.invokePtr >= 0x1000ULL && (pn.invokePtr & 3ULL) == 0ULL &&
                        pn.invokePtr + 4ULL <= gCpu.memorySize()) {
                        outPc = pn.invokePtr;
                        outX0 = pn.blockPtr;
                        outX1 = pn.notifHandle;
                        outX2 = 0;
                        std::ostringstream ns;
                        ns << "\"" << pn.name << "\" -> block inv=0x" << std::hex << pn.invokePtr;
                        outDesc = ns.str();
                        hleCtx.notifDispatchCount++;
                        return true;
                    }
                    hleCtx.notifDropCount++;
                    continue;
                }
                std::string obsCls;
                uint64_t obsClsPtr = 0;
                if (!gRuntime.lookupObjectInstance(pn.observer, obsCls, obsClsPtr) || obsClsPtr == 0) {
                    if (pn.observer >= 0x1000ULL && (pn.observer & (1ULL << 63)) == 0ULL &&
                        pn.observer + 8ULL <= gCpu.memorySize()) {
                        uint64_t isa = 0;
                        std::memcpy(&isa, gCpu.memoryBase() + pn.observer, 8);
                        obsClsPtr = isa & 0x00007FFFFFFFFFF8ULL;
                    }
                }
                const uint64_t imp = (obsClsPtr != 0)
                    ? findObjcHierarchyMethodImp(gCpu.memoryBase(), gCpu.memorySize(), obsClsPtr, pn.selName)
                    : 0ULL;
                if (imp >= 0x1000ULL && (imp & 3ULL) == 0ULL && imp + 4ULL <= gCpu.memorySize()) {
                    outPc = imp;
                    outX0 = pn.observer;
                    outX1 = pn.selPtr;
                    outX2 = pn.notifHandle;
                    std::ostringstream ns;
                    ns << "\"" << pn.name << "\" -> -[" << (obsCls.empty() ? "obj" : obsCls)
                       << " " << pn.selName << "] @ IMP=0x" << std::hex << imp;
                    outDesc = ns.str();
                    hleCtx.notifDispatchCount++;
                    return true;
                }
                hleCtx.notifDropCount++;
                if (hleCtx.notifDropCount <= 16u) {
                    std::ostringstream ns;
                    ns << "=== NSNotification skip \"" << pn.name << "\" -> -["
                       << (obsCls.empty() ? "obj" : obsCls) << " " << pn.selName
                       << "] (IMP not found, obs=0x" << std::hex << pn.observer
                       << " cls=0x" << obsClsPtr << std::dec << ") ===\n";
                    out += ns.str();
                }
            }
            return false;
        };
        auto popNextDueTimer = [&](uint64_t& outPc, uint64_t& outX0, uint64_t& outX1,
                                   uint64_t& outX2, std::string& outDesc) -> bool {
            for (auto& tr : hleCtx.timers) {
                if (!tr.valid || !tr.scheduled) continue;
                if (!tr.armed) {
                    const double iv = tr.intervalSec > 0.0 ? tr.intervalSec : 0.016;
                    uint64_t delay = static_cast<uint64_t>(iv * 4000000.0);
                    if (delay < 100000ULL) delay = 100000ULL;
                    if (delay > 2500000ULL) delay = 2500000ULL;
                    tr.nextFireMainSteps = mainStepsExecuted + delay;
                    tr.armed = true;
                }
                if (!tr.fireNow && mainStepsExecuted < tr.nextFireMainSteps) continue;
                tr.fireNow = false;
                if (tr.repeats && tr.firedCount < 9u) {
                    const double iv = tr.intervalSec > 0.0 ? tr.intervalSec : 0.016;
                    uint64_t delay = static_cast<uint64_t>(iv * 4000000.0);
                    if (delay < 500000ULL) delay = 500000ULL;
                    if (delay > 4000000ULL) delay = 4000000ULL;
                    tr.nextFireMainSteps = mainStepsExecuted + delay;
                } else {
                    tr.valid = false;
                }
                tr.firedCount++;
                std::string tgtCls;
                uint64_t tgtClsPtr = 0;
                if (!gRuntime.lookupObjectInstance(tr.target, tgtCls, tgtClsPtr) || tgtClsPtr == 0) {
                    if (tr.target >= 0x1000ULL && (tr.target & (1ULL << 63)) == 0ULL &&
                        tr.target + 8ULL <= gCpu.memorySize()) {
                        uint64_t isa = 0;
                        std::memcpy(&isa, gCpu.memoryBase() + tr.target, 8);
                        tgtClsPtr = isa & 0x00007FFFFFFFFFF8ULL;
                    }
                }
                const uint64_t imp = (tgtClsPtr != 0)
                    ? findObjcHierarchyMethodImp(gCpu.memoryBase(), gCpu.memorySize(), tgtClsPtr, tr.selName)
                    : 0ULL;
                if (imp >= 0x1000ULL && (imp & 3ULL) == 0ULL && imp + 4ULL <= gCpu.memorySize()) {
                    outPc = imp;
                    outX0 = tr.target;
                    outX1 = tr.selPtr;
                    outX2 = tr.handle;
                    std::ostringstream ts;
                    ts << "-[" << (tgtCls.empty() ? "obj" : tgtCls) << " " << tr.selName
                       << "] @ IMP=0x" << std::hex << imp
                       << " (iv=" << std::dec << tr.intervalSec
                       << "s, fire#" << tr.firedCount
                       << ", rep=" << (tr.repeats ? 1 : 0) << ")";
                    outDesc = ts.str();
                    hleCtx.timerFireCount++;
                    return true;
                }
                tr.valid = false;
                hleCtx.timerDropCount++;
                if (hleCtx.timerDropCount <= 12u) {
                    std::ostringstream ts;
                    ts << "=== NSTimer skip -[" << (tgtCls.empty() ? "obj" : tgtCls)
                       << " " << tr.selName << "] (IMP not found, tgt=0x"
                       << std::hex << tr.target << " cls=0x" << tgtClsPtr << std::dec << ") ===\n";
                    out += ts.str();
                }
            }
            return false;
        };
        if (!gcdCoopSpawned && !hleCtx.gcdPendingBlocks.empty() &&
            hleCtx.spawnedThreads.size() < maxCoopWorkers) {
            loko2k::PendingGcdBlock blk{};
            if (popNextGcdBlock(blk)) {
                gcdCoopSpawned = true;
                gcdJustArmed = true;
                hleCtx.gcdAsyncRunCount++;
                loko2k::SpawnedThreadRecord gr{};
                gr.startFn = blk.invokePtr;
                gr.arg = blk.blockPtr;
                gr.initX1 = blk.arg1;
                gr.threadName = blk.isMainQueue ? "GCDMainQ" : "GCDQueue";
                gr.state = 0;
                hleCtx.spawnedThreads.push_back(gr);
                std::ostringstream gc;
                gc << "=== GCD coop spawn (" << blk.origin << ", "
                   << (blk.isMainQueue ? "MAIN" : "BG") << ") -> inv=0x"
                   << std::hex << blk.invokePtr << " blk=0x" << blk.blockPtr
                   << std::dec << " ===\n";
                out += gc.str();
            }
        } else if (!gcdCoopSpawned && !hleCtx.pendingNotifs.empty() &&
                   hleCtx.spawnedThreads.size() < maxCoopWorkers) {
            uint64_t nPc = 0, nX0 = 0, nX1 = 0, nX2 = 0;
            std::string nDesc;
            if (popNextPendingNotif(nPc, nX0, nX1, nX2, nDesc)) {
                gcdCoopSpawned = true;
                gcdJustArmed = true;
                loko2k::SpawnedThreadRecord gr{};
                gr.startFn = nPc;
                gr.arg = nX0;
                gr.initX1 = nX1;
                gr.initX2 = nX2;
                gr.threadName = "GCDMainQ";
                gr.state = 0;
                hleCtx.spawnedThreads.push_back(gr);
                out += "=== NSNotification spawn #" + std::to_string(hleCtx.notifDispatchCount) +
                       " " + nDesc + " ===\n";
            }
        } else if (!gcdCoopSpawned && !hleCtx.timers.empty() &&
                   hleCtx.spawnedThreads.size() < maxCoopWorkers) {
            uint64_t tPc = 0, tX0 = 0, tX1 = 0, tX2 = 0;
            std::string tDesc;
            if (popNextDueTimer(tPc, tX0, tX1, tX2, tDesc)) {
                gcdCoopSpawned = true;
                gcdJustArmed = true;
                loko2k::SpawnedThreadRecord gr{};
                gr.startFn = tPc;
                gr.arg = tX0;
                gr.initX1 = tX1;
                gr.initX2 = tX2;
                gr.threadName = "GCDMainQ";
                gr.state = 0;
                hleCtx.spawnedThreads.push_back(gr);
                out += "=== NSTimer spawn #" + std::to_string(hleCtx.timerFireCount) +
                       " " + tDesc + " ===\n";
            }
        }
        flushCoopSyncEvents();
        materializeCoopWorkers();
        if (dlCoopSpawned && dlCoopWorkerIdx < 0) {
            for (size_t di = 0; di < coopWorkers.size(); ++di) {
                if (hleCtx.spawnedThreads[coopWorkers[di].spawnIdx].threadName == "CADisplayLink") {
                    dlCoopWorkerIdx = static_cast<int>(di);
                    break;
                }
            }
        }
        if (gcdCoopSpawned && gcdCoopWorkerIdx < 0) {
            for (size_t gi = 0; gi < coopWorkers.size(); ++gi) {
                const auto& gname = hleCtx.spawnedThreads[coopWorkers[gi].spawnIdx].threadName;
                if (gname == "GCDMainQ" || gname == "GCDQueue") {
                    gcdCoopWorkerIdx = static_cast<int>(gi);
                    break;
                }
            }
        }
        if (dlCoopWorkerIdx >= 0 && displayLinkTickCount < kMaxDisplayLinkTicks &&
            mainStepsExecuted >= nextDlTickMainSteps && !gRuntime.isDisplayLinkPaused() &&
            dlTickImpCached != 0 && static_cast<size_t>(dlCoopWorkerIdx) < coopWorkers.size()) {
            auto& dw = coopWorkers[static_cast<size_t>(dlCoopWorkerIdx)];
            auto& drec = hleCtx.spawnedThreads[dw.spawnIdx];
            if (dw.state == 2 && drec.stackTop != 0 && drec.stepsExecuted < workerSpinCapFor(drec)) {
                dw.cpu = initBaseState;
                dw.cpu.sp = drec.stackTop;
                dw.cpu.pc = dlTickImpCached;
                dw.cpu.x[0] = dlTargetCached;
                dw.cpu.x[1] = gRuntime.displayLinkSelectorPtr();
                dw.cpu.x[2] = gRuntime.displayLinkHandle();
                dw.cpu.x[3] = 0;
                dw.cpu.x[29] = 0;
                dw.cpu.x[30] = 0;
                dw.cpu.halted = false;
                dw.callStack.clear();
                dw.waitCondAddr = 0;
                dw.waitMutexAddr = 0;
                dw.relockMutexAddr = 0;
                dw.waitIsTimed = false;
                dw.state = 0;
                drec.state = 0;
                drec.waitingOn = 0;
                drec.lastPc = dlTickImpCached;
                displayLinkTickCount++;
                nextDlTickMainSteps = mainStepsExecuted + 2500000;
                if (displayLinkTickCount == 2 || displayLinkTickCount == 5 ||
                    displayLinkTickCount == 10 || displayLinkTickCount == 30 ||
                    displayLinkTickCount == 60 || displayLinkTickCount == 75 ||
                    displayLinkTickCount == 90 || displayLinkTickCount == 120 ||
                    displayLinkTickCount == kMaxDisplayLinkTicks) {
                    std::ostringstream dlr;
                    dlr << "=== CADisplayLink coop tick #" << displayLinkTickCount
                        << " re-armed (mainSteps=" << mainStepsExecuted << ") ===\n";
                    out += dlr.str();
                }
            }
        }
        if (gcdCoopWorkerIdx >= 0 && hleCtx.gcdPendingBlocks.empty() &&
            hleCtx.pendingNotifs.empty() && displayLinkTickCount >= 5 &&
            static_cast<size_t>(gcdCoopWorkerIdx) < coopWorkers.size() &&
            coopWorkers[static_cast<size_t>(gcdCoopWorkerIdx)].state == 2) {
            uint64_t targetItem = 0;
            for (const auto& rec : hleCtx.notifObservers) {
                if (rec.name == "AVPlayerItemDidPlayToEndTimeNotification" &&
                    rec.filterObject != 0 &&
                    std::find(firedAvEndItems.begin(), firedAvEndItems.end(),
                              rec.filterObject) == firedAvEndItems.end()) {
                    targetItem = rec.filterObject;
                    break;
                }
            }
            if (targetItem != 0) {
                const uint64_t notifObj = gRuntime.createObjectInstance("NSNotification", 0);
                gRuntime.setObjStrProp(notifObj, "name", "AVPlayerItemDidPlayToEndTimeNotification");
                gRuntime.setObjProp(notifObj, "object", targetItem);
                size_t enqueued = 0;
                for (const auto& rec : hleCtx.notifObservers) {
                    if (rec.name == "AVPlayerItemDidPlayToEndTimeNotification" &&
                        (rec.filterObject == 0 || rec.filterObject == targetItem)) {
                        if (movieVcClsPtr == 0 && rec.observer != 0) {
                            std::string tmpCls;
                            uint64_t tmpPtr = 0;
                            if (gRuntime.lookupObjectInstance(rec.observer, tmpCls, tmpPtr) && tmpPtr != 0) {
                                movieVcClsPtr = tmpPtr;
                            }
                        }
                        loko2k::PendingNotifDispatch pn;
                        pn.observer = rec.observer;
                        pn.selPtr = rec.selPtr;
                        pn.selName = rec.selName;
                        pn.name = rec.name;
                        pn.notifHandle = notifObj;
                        pn.blockPtr = rec.blockPtr;
                        pn.invokePtr = rec.invokePtr;
                        pn.isBlock = rec.isBlock;
                        hleCtx.pendingNotifs.push_back(pn);
                        enqueued++;
                    }
                }
                firedAvEndItems.push_back(targetItem);
                hleCtx.notifPostCount++;
                std::ostringstream avs;
                avs << "=== AVPlayer HLE: auto-posting AVPlayerItemDidPlayToEndTimeNotification"
                    << " (video decode unimplemented) item=0x" << std::hex << targetItem
                    << std::dec << " matches=" << enqueued << " ===\n";
                out += avs.str();
            }
        }
        if (gcdCoopWorkerIdx >= 0 &&
            (!hleCtx.gcdPendingBlocks.empty() || !hleCtx.pendingNotifs.empty() || !hleCtx.timers.empty()) &&
            static_cast<size_t>(gcdCoopWorkerIdx) < coopWorkers.size()) {
            auto& gw = coopWorkers[static_cast<size_t>(gcdCoopWorkerIdx)];
            auto& grec = hleCtx.spawnedThreads[gw.spawnIdx];
            if (gw.state == 2 && grec.stackTop != 0 &&
                grec.stepsExecuted < workerSpinCapFor(grec)) {
                loko2k::PendingGcdBlock blk{};
                if (!hleCtx.gcdPendingBlocks.empty() && popNextGcdBlock(blk)) {
                    gw.cpu = initBaseState;
                    gw.cpu.sp = grec.stackTop;
                    gw.cpu.pc = blk.invokePtr;
                    gw.cpu.x[0] = blk.blockPtr;
                    gw.cpu.x[1] = blk.arg1;
                    gw.cpu.x[2] = 0;
                    gw.cpu.x[3] = 0;
                    gw.cpu.x[29] = 0;
                    gw.cpu.x[30] = 0;
                    gw.cpu.halted = false;
                    gw.callStack.clear();
                    gw.waitCondAddr = 0;
                    gw.waitMutexAddr = 0;
                    gw.relockMutexAddr = 0;
                    gw.waitIsTimed = false;
                    gw.state = 0;
                    grec.startFn = blk.invokePtr;
                    grec.arg = blk.blockPtr;
                    grec.initX1 = blk.arg1;
                    grec.threadName = blk.isMainQueue ? "GCDMainQ" : "GCDQueue";
                    grec.state = 0;
                    grec.waitingOn = 0;
                    grec.lastPc = blk.invokePtr;
                    hleCtx.gcdAsyncRunCount++;
                    gcdJustArmed = true;
                    if (hleCtx.gcdAsyncRunCount <= 12u || blk.invokePtr == 0xd804ULL) {
                        std::ostringstream grl;
                        grl << "=== GCD coop run #" << hleCtx.gcdAsyncRunCount
                            << " (" << blk.origin << ", " << (blk.isMainQueue ? "MAIN" : "BG")
                            << ") inv=0x" << std::hex << blk.invokePtr
                            << " blk=0x" << blk.blockPtr << std::dec << " ===\n";
                        out += grl.str();
                    }
                } else if (!hleCtx.pendingNotifs.empty()) {
                    uint64_t nPc = 0, nX0 = 0, nX1 = 0, nX2 = 0;
                    std::string nDesc;
                    if (popNextPendingNotif(nPc, nX0, nX1, nX2, nDesc)) {
                        gw.cpu = initBaseState;
                        gw.cpu.sp = grec.stackTop;
                        gw.cpu.pc = nPc;
                        gw.cpu.x[0] = nX0;
                        gw.cpu.x[1] = nX1;
                        gw.cpu.x[2] = nX2;
                        gw.cpu.x[3] = 0;
                        gw.cpu.x[29] = 0;
                        gw.cpu.x[30] = 0;
                        gw.cpu.halted = false;
                        gw.callStack.clear();
                        gw.waitCondAddr = 0;
                        gw.waitMutexAddr = 0;
                        gw.relockMutexAddr = 0;
                        gw.waitIsTimed = false;
                        gw.state = 0;
                        grec.startFn = nPc;
                        grec.arg = nX0;
                        grec.initX1 = nX1;
                        grec.initX2 = nX2;
                        grec.threadName = "GCDMainQ";
                        grec.state = 0;
                        grec.waitingOn = 0;
                        grec.lastPc = nPc;
                        gcdJustArmed = true;
                        if (hleCtx.notifDispatchCount <= 24u) {
                            out += "=== NSNotification dispatch #" +
                                   std::to_string(hleCtx.notifDispatchCount) + " " + nDesc + " ===\n";
                        }
                    }
                } else if (!hleCtx.timers.empty()) {
                    uint64_t tPc = 0, tX0 = 0, tX1 = 0, tX2 = 0;
                    std::string tDesc;
                    if (popNextDueTimer(tPc, tX0, tX1, tX2, tDesc)) {
                        gw.cpu = initBaseState;
                        gw.cpu.sp = grec.stackTop;
                        gw.cpu.pc = tPc;
                        gw.cpu.x[0] = tX0;
                        gw.cpu.x[1] = tX1;
                        gw.cpu.x[2] = tX2;
                        gw.cpu.x[3] = 0;
                        gw.cpu.x[29] = 0;
                        gw.cpu.x[30] = 0;
                        gw.cpu.halted = false;
                        gw.callStack.clear();
                        gw.waitCondAddr = 0;
                        gw.waitMutexAddr = 0;
                        gw.relockMutexAddr = 0;
                        gw.waitIsTimed = false;
                        gw.state = 0;
                        grec.startFn = tPc;
                        grec.arg = tX0;
                        grec.initX1 = tX1;
                        grec.initX2 = tX2;
                        grec.threadName = "GCDMainQ";
                        grec.state = 0;
                        grec.waitingOn = 0;
                        grec.lastPc = tPc;
                        gcdJustArmed = true;
                        if (hleCtx.timerFireCount <= 24u) {
                            out += "=== NSTimer dispatch #" +
                                   std::to_string(hleCtx.timerFireCount) + " " + tDesc + " ===\n";
                        }
                    }
                }
            }
        }
        if (coopWorkers.empty()) return false;
        const size_t n = coopWorkers.size();
        auto tryPickIdx = [&](size_t idx) -> bool {
            auto& w = coopWorkers[idx];
            if (w.state != 0) return false;
            const auto& wRec = hleCtx.spawnedThreads[w.spawnIdx];
            if (wRec.stepsExecuted >= workerSpinCapFor(wRec)) return false;
            if (w.relockMutexAddr != 0) {
                auto& ms = hleCtx.coopMutexes[w.relockMutexAddr];
                if (ms.ownerTid != 0 && ms.ownerTid != w.machTid) {
                    w.waitMutexAddr = w.relockMutexAddr;
                    w.state = 4;
                    hleCtx.coopAnyMutexWaiter = true;
                    auto& rec = hleCtx.spawnedThreads[w.spawnIdx];
                    rec.state = 4;
                    rec.waitingOn = w.waitMutexAddr;
                    return false;
                }
                ms.ownerTid = w.machTid;
                ms.depth++;
                w.heldMutexCount++;
                w.relockMutexAddr = 0;
            }
            nextCoopPick = idx + 1u;
            workersRunSinceMain++;
            saveCurrentCoopThread();
            activeCoopIdx = static_cast<int>(idx);
            curWorkerQuantumUsed = 0;
            gCpu.restoreState(w.cpu);
            callReturnStack = w.callStack;
            hleCtx.tlsSlots = w.tls;
            hleCtx.currentMachThreadId = w.machTid;
            gCpu.setCurrentMachThreadId(w.machTid);
            hleCtx.currentPthreadHandle = w.pthreadHandle;
            hleCtx.currentHeldMutexCount = w.heldMutexCount;
            hleCtx.coopYieldRequested = false;
            hleCtx.coopThreadExitRequested = false;
            auto& rec = hleCtx.spawnedThreads[w.spawnIdx];
            rec.state = 1;
            rec.waitingOn = 0;
            rec.yieldCount++;
            return true;
        };
        if (gcdJustArmed && gcdCoopWorkerIdx >= 0 &&
            static_cast<size_t>(gcdCoopWorkerIdx) < n &&
            tryPickIdx(static_cast<size_t>(gcdCoopWorkerIdx))) {
            return true;
        }
        if (preferTid != 0 && preferTid != hleCtx.currentMachThreadId) {
            uint64_t walkTid = preferTid;
            for (int hop = 0; hop < 8 && walkTid != 0 && walkTid != hleCtx.currentMachThreadId; ++hop) {
                bool found = false;
                for (size_t idx = 0; idx < n; ++idx) {
                    auto& pw = coopWorkers[idx];
                    if (pw.machTid != walkTid) continue;
                    found = true;
                    if (pw.state == 4 && pw.waitCondAddr == 0 && pw.waitMutexAddr != 0) {
                        auto mit = hleCtx.coopMutexes.find(pw.waitMutexAddr);
                        const uint64_t wOwner = (mit != hleCtx.coopMutexes.end()) ? mit->second.ownerTid : 0;
                        if (wOwner == 0) {
                            pw.state = 0;
                            pw.waitMutexAddr = 0;
                        } else {
                            // Follow lock chain instead of ping-ponging into a blocked worker.
                            walkTid = wOwner;
                            break;
                        }
                    }
                    if (tryPickIdx(idx)) return true;
                    walkTid = 0;
                    break;
                }
                if (!found) break;
            }
        }
        if (!allowWrapToStart && workersRunSinceMain >= n) {
            nextCoopPick = 0;
            return false;
        }
        if (nextCoopPick >= n) {
            nextCoopPick = 0;
            if (!allowWrapToStart) return false;
        }
        for (size_t idx = nextCoopPick; idx < n; ++idx) {
            if (tryPickIdx(idx)) return true;
        }
        if (!allowWrapToStart) {
            nextCoopPick = 0;
            return false;
        }
        for (size_t idx = 0; idx < nextCoopPick && idx < n; ++idx) {
            if (tryPickIdx(idx)) return true;
        }
        nextCoopPick = 0;
        return false;
    };

    auto finishActiveWorker = [&](int newState, const std::string& reason) {
        if (activeCoopIdx < 0) return;
        auto& w = coopWorkers[static_cast<size_t>(activeCoopIdx)];
        w.state = newState;
        w.waitCondAddr = 0;
        w.waitMutexAddr = 0;
        w.relockMutexAddr = 0;
        w.heldMutexCount = 0;
        releaseMutexesOwnedBy(w.machTid);
        auto& rec = hleCtx.spawnedThreads[w.spawnIdx];
        rec.state = newState;
        rec.waitingOn = 0;
        rec.lastPc = gCpu.state().pc;
        if (!reason.empty()) rec.trapReason = reason;
        if (newState == 3 && workerTrapLogs < 8u) {
            workerTrapLogs++;
            const auto& wst = gCpu.state();
            std::ostringstream wt;
            wt << "  ! worker #" << w.spawnIdx;
            if (!rec.threadName.empty()) wt << " (" << rec.threadName << ")";
            wt << " trapped at PC=0x" << std::hex << rec.lastPc
               << " LR=0x" << wst.x[30]
               << " X16=0x" << wst.x[16]
               << " X0=0x" << wst.x[0]
               << " X1=0x" << wst.x[1]
               << " X2=0x" << wst.x[2] << std::dec
               << " (" << reason << ")";
            std::string trapCls;
            uint64_t trapGuestCls = 0;
            if (gRuntime.lookupObjectInstance(wst.x[0], trapCls, trapGuestCls) && !trapCls.empty()) {
                wt << " cls=" << trapCls;
            }
            if (rec.lastPc >= 0x28ULL && rec.lastPc + 4ULL <= gCpu.memorySize()) {
                wt << " [code-0x28:";
                for (int off = -0x28; off <= 0; off += 4) {
                    uint32_t insn = 0;
                    std::memcpy(&insn, gCpu.memoryBase() + rec.lastPc + off, 4);
                    wt << " " << std::hex << std::setw(8) << std::setfill('0') << insn;
                }
                wt << std::setfill(' ') << std::dec << "]";
            } else if (rec.lastPc >= 8ULL && rec.lastPc + 4ULL <= gCpu.memorySize()) {
                wt << " [stub:";
                for (int off = -8; off <= 0; off += 4) {
                    uint32_t insn = 0;
                    std::memcpy(&insn, gCpu.memoryBase() + rec.lastPc + off, 4);
                    wt << " " << std::hex << std::setw(8) << std::setfill('0') << insn;
                }
                wt << std::setfill(' ') << std::dec << "]";
            }
            if (reason.find("OOB") != std::string::npos) {
                uint64_t hdr0 = 0;
                uint32_t hdr18 = 0;
                if (gCpu.memorySize() >= 0x20ULL) {
                    std::memcpy(&hdr0, gCpu.memoryBase(), 8);
                    std::memcpy(&hdr18, gCpu.memoryBase() + 0x18ULL, 4);
                }
                wt << " [regs: X8=0x" << std::hex << wst.x[8]
                   << " X9=0x" << wst.x[9]
                   << " X10=0x" << wst.x[10]
                   << " X11=0x" << wst.x[11]
                   << " X19=0x" << wst.x[19]
                   << " X20=0x" << wst.x[20]
                   << " X21=0x" << wst.x[21]
                   << " X22=0x" << wst.x[22]
                   << " X23=0x" << wst.x[23]
                   << " X24=0x" << wst.x[24]
                   << " hdr0=0x" << hdr0
                   << " hdr18=0x" << hdr18;
                uint64_t fpWalk = wst.x[29];
                if (fpWalk != 0 && fpWalk + 16ULL <= gCpu.memorySize()) {
                    wt << " bt=";
                    for (int depth = 0; depth < 6 && fpWalk >= 0x1000ULL && fpWalk + 16ULL <= gCpu.memorySize() && (fpWalk & 7ULL) == 0; ++depth) {
                        uint64_t nextFp = 0, retLr = 0;
                        std::memcpy(&nextFp, gCpu.memoryBase() + fpWalk, 8);
                        std::memcpy(&retLr, gCpu.memoryBase() + fpWalk + 8, 8);
                        if (depth > 0) wt << "<-";
                        wt << "0x" << retLr;
                        if (nextFp <= fpWalk || nextFp == 0) break;
                        fpWalk = nextFp;
                    }
                }
                wt << std::dec << "]";
                if ((wst.x[8] >> 32) == 0x0100000cULL) {
                    wt << " [hint: NULL-ptr read of Mach-O header @ 0x0]";
                }
                if (gCpu.nullWriteCount() > 0) {
                    wt << " [nullW: cnt=" << gCpu.nullWriteCount()
                       << " firstPC=0x" << std::hex << gCpu.firstNullWritePc()
                       << " LR=0x" << gCpu.firstNullWriteLr()
                       << " addr=0x" << gCpu.firstNullWriteAddr()
                       << " val=0x" << gCpu.firstNullWriteVal()
                       << std::dec << "]";
                }
            }
            wt << "\n";
            out += wt.str();
        }
        restoreMainCoopThread();
    };

    int lastWorkerTryTick = 0;
    int postTickTimedWakeCount = 0;
    auto tryContinueMainOrWorkers = [&]() -> bool {
        if (!enteredAppDelegate) return false;
        if (vcmainLoopActive) {
            vcmainLoopActive = false;
            std::ostringstream vl;
            vl << "=== NSThread #1 (vcmainLoop) returned cleanly (mainSteps="
               << mainStepsExecuted
               << " | workers=" << hleCtx.spawnedThreads.size()
               << " | lastX0=0x" << std::hex << gCpu.state().x[0]
               << " lastLR=0x" << gCpu.state().x[30];
            const uint64_t vx16 = gCpu.state().x[16];
            if ((vx16 & (1ULL << 63)) != 0) {
                const uint32_t vord = static_cast<uint32_t>(vx16 & 0x00FFFFFFULL);
                const std::string vsym = (vord < img.chainedImports.size())
                    ? img.chainedImports[vord].name : ("ord#" + std::to_string(vord));
                vl << " lastX16=" << vsym;
            }
            if (tailCount > 0) {
                const size_t showN = std::min<size_t>(10u, tailCount);
                vl << " tail=";
                for (size_t i = 0; i < showN; ++i) {
                    const size_t idx = (tailWriteIdx + kTailRingCap - showN + i) & (kTailRingCap - 1u);
                    if (i > 0) vl << ",";
                    vl << "0x" << tailPcRing[idx];
                }
            }
            vl << std::dec << " ===\n";
            out += vl.str();
        }
        // Interleave spawned workers cooperatively between CADisplayLink ticks.
        if (displayLinkTickCount >= 1 && lastWorkerTryTick != displayLinkTickCount) {
            lastWorkerTryTick = displayLinkTickCount;
            wakeTimedCondWaiters();
            if (workerStepsTotal < kWorkerTotalCap && trySwitchToNextWorker(0, true)) {
                mainNonStepIter = 0;
                return true;
            }
        }
        if (tryAdvanceAppLifecycle()) {
            mainNonStepIter = 0;
            return true;
        }
        // Tick cap reached (lifecycleStage == 6): keep pumping remaining runnable workers.
        if (workerStepsTotal < kWorkerTotalCap) {
            if (trySwitchToNextWorker(0, true)) {
                mainNonStepIter = 0;
                return true;
            }
            if (postTickTimedWakeCount < 8) {
                bool hasTimedWaiter = false;
                for (const auto& w : coopWorkers) {
                    if (w.state == 4 && w.waitCondAddr != 0 && w.waitIsTimed) {
                        hasTimedWaiter = true;
                        break;
                    }
                }
                if (hasTimedWaiter) {
                    postTickTimedWakeCount++;
                    wakeTimedCondWaiters();
                    if (trySwitchToNextWorker(0, true)) {
                        mainNonStepIter = 0;
                        return true;
                    }
                }
            }
        }
        return false;
    };

    auto logInit0Ok = [&]() {
        const uint64_t heapUsedMB = (nextHeapAddr > 0x20000000ULL)
            ? ((nextHeapAddr - 0x20000000ULL) / (1024ULL * 1024ULL)) : 0ULL;
        std::ostringstream ok0;
        ok0 << "  OK initFunc[0] @ 0x" << std::hex
            << (mapRep.initFuncOffsets.empty() ? 0ULL : mapRep.initFuncOffsets[0]) << std::dec
            << " completed in " << curInitSteps << " steps"
            << " (bzero=" << bzeroCount
            << ", lastBzero=0x" << std::hex << lastBzeroDst << std::dec
            << "+" << lastBzeroLen
            << ", heap=" << heapUsedMB << "MB)\n";
        out += ok0.str();
    };

    auto beginNextInitOrMain = [&]() {
        callReturnStack.clear();
        const int64_t elapsedInitMs = nowMonotonicMs() - traceStartMs;
        if (initIdx >= mapRep.initFuncOffsets.size() || initStepsUsed >= kMaxInitTotalSteps ||
            elapsedInitMs >= kMaxInitElapsedMs) {
            const size_t skipped = (initIdx < mapRep.initFuncOffsets.size())
                ? (mapRep.initFuncOffsets.size() - initIdx) : 0u;
            const int64_t initEndMs = nowMonotonicMs();
            const int64_t initElapsedMs = std::max<int64_t>(0LL, initEndMs - traceStartMs);
            const uint64_t heapUsedMB = (nextHeapAddr > 0x20000000ULL)
                ? ((nextHeapAddr - 0x20000000ULL) / (1024ULL * 1024ULL)) : 0ULL;
            const uint64_t heapCapMB = (heapArenaEnd > 0x20000000ULL)
                ? ((heapArenaEnd - 0x20000000ULL) / (1024ULL * 1024ULL)) : 0ULL;
            out += "=== C++ static constructors complete: total=" +
                   std::to_string(mapRep.initFuncOffsets.size()) +
                   " | ok=" + std::to_string(initOkCount) +
                   " | trapped=" + std::to_string(initTrapCount) +
                   " | timedOut=" + std::to_string(initTimeoutCount) +
                   " | skipped=" + std::to_string(skipped) +
                   " | steps=" + std::to_string(initStepsUsed) +
                   " | initMs=" + std::to_string(initElapsedMs) +
                   " | heap=" + std::to_string(heapUsedMB) + "/" + std::to_string(heapCapMB) + "MB ===\n";
            {
                std::ostringstream hds;
                hds << "  -> Init heap stats: frees=" << hleCtx.heapFreeCount
                    << " (" << (hleCtx.heapFreedBytes / (1024ULL * 1024ULL)) << "MB)"
                    << " reused=" << hleCtx.heapReusedCount
                    << " (" << (hleCtx.heapReusedBytes / (1024ULL * 1024ULL)) << "MB)"
                    << " big>=1MB=" << hleCtx.heapBigAllocCount
                    << " (" << (hleCtx.heapBigAllocBytes / (1024ULL * 1024ULL)) << "MB)"
                    << " max=" << (hleCtx.heapMaxSingleAlloc / (1024ULL * 1024ULL)) << "MB"
                    << " lastBigLR=0x" << std::hex << hleCtx.heapLastBigCallerLr << std::dec
                    << " oom=" << hleCtx.heapOomCount << "\n";
                out += hds.str();
            }
            inInitPhase = false;
            hleCtx.currentInitIdx = -1;
            hleCtx.coopMutexes.clear();
            hleCtx.coopMutexes.reserve(256u);
            hleCtx.coopMutexEpoch++;
            hleCtx.coopAnyMutexWaiter = false;
            hleCtx.currentHeldMutexCount = 0;
            hleCtx.coopWaitMutexAddr = 0;
            hleCtx.coopWaitCondAddr = 0;
            hleCtx.coopCondRelockMutexAddr = 0;
            hleCtx.coopWakeMutexAddr = 0;
            hleCtx.coopSignalCondAddr = 0;
            hleCtx.condWakeMatchCount = 0;
            hleCtx.condWakeMissCount = 0;
            hleCtx.mainCondWaitCount = 0;
            hleCtx.mainCondTimedWaitCount = 0;
            hleCtx.mainCondTimeoutCount = 0;
            hleCtx.mainTimedWaitNoSigStreak = 0;
            hleCtx.lastMainTimedWaitCond = 0;
            hleCtx.lastMainCondAddr = 0;
            hleCtx.lastMainCondMutexAddr = 0;
            hleCtx.condSyncLog.clear();
            hleCtx.mtx3bRingHead = 0;
            hleCtx.mtx3bRingCount = 0;
            hleCtx.lastMainMtx3bBt = {};
            hleCtx.lastMainMtx3bUnlockBt = {};
            hleCtx.lastMainMtxD3Bt = {};
            hleCtx.lastMainMtx208Bt = {};
            hleCtx.lastWorkerMtx3bBt = {};
            hleCtx.mainMtx3bLockCount = 0;
            hleCtx.mainMtx3bUnlockCount = 0;
            hleCtx.mainMtxD3LockCount = 0;
            hleCtx.mainMtxD3UnlockCount = 0;
            hleCtx.hotMutexFastCalls = 0;
            hleCtx.hotMutexCacheHits = 0;
            hleCtx.hotMutexSkipFlushCalls = 0;
            hleCtx.hotMutexDiagCalls = 0;
            mainStartMs = initEndMs;
            if (gCpu.nullWriteCount() > 0) {
                std::ostringstream inw;
                inw << "  -> InitPhase nullW guard: blocked=" << gCpu.nullWriteCount()
                    << " initIdx=" << firstNullWriteInitIdx
                    << " firstPC=0x" << std::hex << gCpu.firstNullWritePc()
                    << " LR=0x" << gCpu.firstNullWriteLr()
                    << " addr=0x" << gCpu.firstNullWriteAddr()
                    << " val=0x" << gCpu.firstNullWriteVal()
                    << " X0=0x" << gCpu.firstNullWriteX0()
                    << " X19=0x" << gCpu.firstNullWriteX19()
                    << " X20=0x" << gCpu.firstNullWriteX20()
                    << " X21=0x" << gCpu.firstNullWriteX21();
                if (gCpu.firstNullWriteBtCount() > 0) {
                    const auto& nwBt = gCpu.firstNullWriteBt();
                    inw << " bt=";
                    for (size_t i = 0; i < gCpu.firstNullWriteBtCount(); ++i) {
                        if (i > 0) inw << "<-";
                        inw << "0x" << nwBt[i];
                    }
                }
                inw << std::dec << "\n";
                out += inw.str();
            }
            gCpu.loadEntry(mapRep.entryGuestOffset, arenaBytes - 0x1000);
            gCpu.setInInitPhase(false);
            out += "--- Executing real A64 instructions at LC_MAIN ---\n";
            return;
        }
        curInitSteps = 0;
        hleCtx.currentInitIdx = static_cast<int>(initIdx);
        hleCtx.coopMutexes.clear();
        hleCtx.coopMutexEpoch++;
        hleCtx.coopAnyMutexWaiter = false;
        hleCtx.currentHeldMutexCount = 0;
        initLogMark = out.size();
        gCpu.restoreState(initBaseState);
        gCpu.enterMethod(mapRep.initFuncOffsets[initIdx], 0, 0, 0, 0);
    };

    if (inInitPhase) {
        out += "=== Running C++ static constructors (" + std::to_string(mapRep.initFuncOffsets.size()) + ") ===\n";
        curInitSteps = 0;
        hleCtx.currentInitIdx = 0;
        initLogMark = out.size();
        gCpu.restoreState(initBaseState);
        gCpu.enterMethod(mapRep.initFuncOffsets[0], 0, 0, 0, 0);
    } else {
        hleCtx.currentInitIdx = -1;
        out += "--- Executing real A64 instructions at LC_MAIN ---\n";
    }

    std::string traceLine;
    std::string stepErr;
    auto formatWorkerBindTrapReason = [&](uint64_t tgt, uint32_t ordinal, const std::string& fallback) -> std::string {
        std::ostringstream rs;
        if (ordinal < img.chainedImports.size()) {
            const auto& sym = img.chainedImports[ordinal];
            rs << (sym.name.empty() ? "<unnamed>" : sym.name)
               << " [dylib=" << resolveDylibLabel(img, sym.libOrdinal)
               << ", ord=0x" << std::hex << ordinal << std::dec
               << (sym.weakImport ? ", weak" : "") << "]";
            if (sym.name == "_objc_msgSend" || sym.name == "_objc_msgSendSuper" || sym.name == "_objc_msgSendSuper2") {
                const std::string sel = readGuestCString(gCpu.memoryBase(), gCpu.memorySize(), gCpu.state().x[1], 64);
                if (!sel.empty()) rs << " sel=\"" << sel << "\"";
            }
        } else {
            rs << "ord=0x" << std::hex << ordinal << std::dec
               << " out_of_range(" << img.chainedImports.size() << ")";
        }
        rs << " tgt=0x" << std::hex << tgt << std::dec;
        if (fallback.find("deref chained bind") != std::string::npos) {
            rs << " (" << fallback << ")";
        }
        return rs.str();
    };
    auto formatTrapDiagnostics = [&]() -> std::string {
        std::ostringstream td;
        const auto& st = gCpu.state();
        const uint64_t x0 = st.x[0];
        const uint64_t x16 = st.x[16];
        td << "TRAP CONTEXT:\n";
        td << "  X0=0x" << std::hex << x0 << std::dec
           << " [" << describeGuestOffset(img, mapRep.mappedBaseVm, x0, heapArenaEnd, is2GbArena ? 0x7E700000ULL : 0x3E700000ULL, cStringArenaEnd, arenaBytes) << "]";
        if (x0 != 0 && x0 + 8u <= gCpu.memorySize() && (x0 & (1ULL << 63)) == 0) {
            uint64_t q0 = 0;
            std::memcpy(&q0, gCpu.memoryBase() + x0, 8);
            td << " *(X0)=0x" << std::hex << q0 << std::dec
               << " [" << describeGuestOffset(img, mapRep.mappedBaseVm, q0, heapArenaEnd, is2GbArena ? 0x7E700000ULL : 0x3E700000ULL, cStringArenaEnd, arenaBytes) << "]";
        }
        td << "\n";
        if ((x16 & (1ULL << 63)) != 0) {
            std::string sym16;
            if (resolveChainedImportName(img, x16, sym16)) {
                td << "  Last X16 bind: " << sym16 << "\n";
            }
        }
        if (stepErr.find("feedfa") != std::string::npos) {
            td << "  HINT: 0x100000cfeedfacf is MH_MAGIC_64+CPU_TYPE_ARM64 at guest offset 0x0 (likely a prior NULL pointer dereference).\n";
        }
        return td.str();
    };

    // O(1) hot-import dispatch tags (eliminates ~12M+ string comparisons & allocs per run).
    enum HotSymTag : uint8_t {
        kHotNone = 0,
        kHotPthreadSelf = 1,
        kHotPthreadMachTid = 2,
        kHotPthreadMutexLock = 3,
        kHotPthreadMutexUnlock = 4,
        kHotPthreadGetSpecific = 5,
        kHotMachThreadSelf = 6,
        kHotGettimeofday = 7,
        kHotMemcmp = 8,
        kHotStrlen = 9,
        kHotStrcmp = 10,
        kHotStrncmp = 11,
        kHotMemcpy = 12,
        kHotMemset = 13,
        kHotBzero = 14,
        kHotClockGettimeNsecNp = 15,
        kHotObjcRelease = 16,
        kHotObjcMsgSend = 17,
    };
    std::vector<uint8_t> hotSymTags(img.chainedImports.size(), kHotNone);
    for (size_t i = 0; i < img.chainedImports.size(); ++i) {
        const std::string& nm = img.chainedImports[i].name;
        if (nm.size() < 6u) continue;
        const char c1 = nm[1];
        if (c1 == 'p') {
            if (nm == "_pthread_self") hotSymTags[i] = kHotPthreadSelf;
            else if (nm == "_pthread_mach_thread_np") hotSymTags[i] = kHotPthreadMachTid;
            else if (nm == "_pthread_mutex_lock") hotSymTags[i] = kHotPthreadMutexLock;
            else if (nm == "_pthread_mutex_unlock") hotSymTags[i] = kHotPthreadMutexUnlock;
            else if (nm == "_pthread_getspecific") hotSymTags[i] = kHotPthreadGetSpecific;
        } else if (c1 == 'm') {
            if (nm == "_memcmp") hotSymTags[i] = kHotMemcmp;
            else if (nm == "_memcpy" || nm == "_memmove") hotSymTags[i] = kHotMemcpy;
            else if (nm == "_memset") hotSymTags[i] = kHotMemset;
            else if (nm == "_mach_thread_self") hotSymTags[i] = kHotMachThreadSelf;
        } else if (c1 == 's') {
            if (nm == "_strlen") hotSymTags[i] = kHotStrlen;
            else if (nm == "_strcmp") hotSymTags[i] = kHotStrcmp;
            else if (nm == "_strncmp") hotSymTags[i] = kHotStrncmp;
        } else if (c1 == 'b' && nm == "_bzero") {
            hotSymTags[i] = kHotBzero;
        } else if (c1 == 'g' && nm == "_gettimeofday") {
            hotSymTags[i] = kHotGettimeofday;
        } else if (c1 == 'c' && nm == "_clock_gettime_nsec_np") {
            hotSymTags[i] = kHotClockGettimeNsecNp;
        } else if (c1 == 'o') {
            if (nm == "_objc_msgSend") hotSymTags[i] = kHotObjcMsgSend;
            else if (nm == "_objc_release") hotSymTags[i] = kHotObjcRelease;
        } else if ((img.chainedPointerFormat == 6u || img.chainedPointerFormat == 2u) &&
                   nm == "___stack_chk_guard") {
            gCpu.setStackChkGuardBind(static_cast<uint64_t>(i), 0x00FFFFFFULL, 0x00004C4F4B4F3200ULL);
        }
    }
    const uint64_t hotOrdMask =
        (img.chainedPointerFormat == 1 || img.chainedPointerFormat == 7 || img.chainedPointerFormat == 9)
            ? 0xFFFFULL
            : 0x00FFFFFFULL;
    gCpu.bindFastMutexContext(&hleCtx);
    gCpu.setHotSymTags(hotSymTags.data(), hotSymTags.size(), hotOrdMask);
    gCpu.setInInitPhase(inInitPhase);

    while (true) {
        if (inInitPhase) {
            if (++initLoopIter > kMaxInitLoopIter) {
                initIdx = mapRep.initFuncOffsets.size();
                beginNextInitOrMain();
                continue;
            }
        } else if (mainStepsExecuted + workerStepsTotal >= limit) {
            hitStepBudget = true;
            break;
        }
        if (inInitPhase && curInitSteps >= maxStepsForInit(initIdx)) {
            initTimeoutCount++;
            if (initIdx == 0u) {
                init0TimedOut = true;
                init0FinalPc = gCpu.state().pc;
                init0FinalLr = gCpu.state().x[30];
            }
            if (initTimeoutCount <= kMaxInitTimeoutLogs) {
                std::ostringstream itl;
                itl << "  ! initFunc[" << initIdx << "] @ 0x" << std::hex
                    << mapRep.initFuncOffsets[initIdx] << std::dec
                    << " timed out (" << curInitSteps << " steps) at PC=0x"
                    << std::hex << gCpu.state().pc
                    << " LR=0x" << gCpu.state().x[30]
                    << " X0=0x" << gCpu.state().x[0] << std::dec;
                if (initIdx == 0u) {
                    itl << " [bzero=" << bzeroCount
                        << " lastBzero=0x" << std::hex << lastBzeroDst << std::dec
                        << "+" << lastBzeroLen << "]";
                }
                itl << "\n";
                out += itl.str();
            }
            initIdx++;
            beginNextInitOrMain();
            continue;
        }
        if (gCpu.state().halted) {
            if (!callReturnStack.empty()) {
                const uint64_t resumePc = callReturnStack.back();
                callReturnStack.pop_back();
                if (resumePc == 0) {
                    if (inInitPhase) {
                        if (initLogMark >= 16384u && out.size() > initLogMark) out.resize(initLogMark);
                        if (initIdx == 0u) logInit0Ok();
                        initOkCount++;
                        initIdx++;
                        beginNextInitOrMain();
                        continue;
                    }
                    if (activeCoopIdx >= 0) {
                        finishActiveWorker(2, "returned");
                        continue;
                    }
                    if (++mainNonStepIter > 100000) {
                        out += "  -> Stop reason: LIFECYCLE_LOOP_GUARD\n";
                        break;
                    }
                    if (tryContinueMainOrWorkers()) continue;
                    out += "  -> Method returned cleanly to sentinel LR=0.\n";
                    break;
                }
                if (!inInitPhase && activeCoopIdx < 0 && displayLinkTickCount < 3) {
                    std::ostringstream rt;
                    rt << "  <- returned (tail-shim) to PC=0x" << std::hex << resumePc
                       << std::dec << " (depth=" << callReturnStack.size() << ")\n";
                    out += rt.str();
                }
                gCpu.resumeAt(resumePc);
            } else {
                if (inInitPhase) {
                    if (initLogMark >= 16384u && out.size() > initLogMark) out.resize(initLogMark);
                    if (initIdx == 0u) logInit0Ok();
                    initOkCount++;
                    initIdx++;
                    beginNextInitOrMain();
                    continue;
                }
                if (activeCoopIdx >= 0) {
                    finishActiveWorker(2, "returned");
                    continue;
                }
                if (++mainNonStepIter > 100000) {
                    out += "  -> Stop reason: LIFECYCLE_LOOP_GUARD\n";
                    break;
                }
                if (tryContinueMainOrWorkers()) continue;
                out += "  -> Method returned cleanly to sentinel LR=0.\n";
                break;
            }
        }
        const bool wantTrace = (!inInitPhase && mainHeadLogged < 220);
        loko2k::EngineStatus rc = loko2k::EngineStatus::Ok;
        if (wantTrace) {
            rc = gCpu.stepInstruction(traceLine, stepErr, true);
            mainStepsExecuted++;
            mainNonStepIter = 0;
            out += "  " + traceLine + "\n";
            mainHeadLogged++;
        } else if (inInitPhase) {
            const int remInit = std::max(1, maxStepsForInit(initIdx) - curInitSteps);
            const uint32_t sliceCap = static_cast<uint32_t>(std::min(4096, remInit));
            const uint32_t done = gCpu.runFastSlice(
                sliceCap, nullptr, nullptr, kTailRingCap - 1u, tailWriteIdx, tailCount, rc, stepErr
            );
            initStepsUsed += static_cast<int>(done);
            curInitSteps += static_cast<int>(done);
            if (firstNullWriteInitIdx == -2 && gCpu.nullWriteCount() > 0) {
                firstNullWriteInitIdx = static_cast<int>(initIdx);
            }
            if (done > 1u) initLoopIter += static_cast<int>(done - 1u);
        } else if (activeCoopIdx >= 0) {
            const auto& wRec = hleCtx.spawnedThreads[coopWorkers[static_cast<size_t>(activeCoopIdx)].spawnIdx];
            const uint64_t wUsed = wRec.stepsExecuted;
            const uint64_t wCap = workerSpinCapFor(wRec);
            const uint64_t wRem = (wUsed >= wCap) ? 1ULL : (wCap - wUsed);
            const int remPerWorker = static_cast<int>(std::min<uint64_t>(4096ULL, wRem));
            const int remWorker = std::max(1, std::min(kWorkerQuantumSteps - curWorkerQuantumUsed,
                                                       std::min(kWorkerTotalCap - workerStepsTotal,
                                                                std::min(remPerWorker,
                                                                         limit - (mainStepsExecuted + workerStepsTotal)))));
            const uint32_t sliceCap = static_cast<uint32_t>(std::min(4096, remWorker));
            const uint32_t done = gCpu.runFastSlice(
                sliceCap, nullptr, nullptr, kTailRingCap - 1u, tailWriteIdx, tailCount, rc, stepErr
            );
            const uint64_t curFastGtod = gCpu.fastGtodCalls();
            if (curFastGtod > lastSyncedFastGtod) {
                const uint64_t gtodDelta = curFastGtod - lastSyncedFastGtod;
                lastSyncedFastGtod = curFastGtod;
                timeQueryCount += static_cast<size_t>(gtodDelta);
                wkGetTimeCalls += gtodDelta;
            }
            workerStepsTotal += static_cast<int>(done);
            curWorkerQuantumUsed += static_cast<int>(done);
            auto& w = coopWorkers[static_cast<size_t>(activeCoopIdx)];
            auto& rec = hleCtx.spawnedThreads[w.spawnIdx];
            rec.stepsExecuted += done;
            rec.lastPc = gCpu.state().pc;
        } else {
            if (mainSaved.relockMutexAddr != 0) {
                auto& ms = hleCtx.coopMutexes[mainSaved.relockMutexAddr];
                if (ms.ownerTid == 0 || ms.ownerTid == 0x102ULL) {
                    ms.ownerTid = 0x102ULL;
                    ms.depth++;
                    hleCtx.currentHeldMutexCount++;
                    mainSaved.relockMutexAddr = 0;
                } else if (trySwitchToNextWorker(ms.ownerTid, false)) {
                    continue;
                } else {
                    // Owner worker is unavailable/capped; reclaim mutex cleanly and keep heldMutexCount in sync.
                    resetBrokenVCMutex(hleCtx.coopCondRelockMutexAddr, ms.ownerTid);
                    decOwnerHeldMutexCount(ms.ownerTid, ms.depth);
                    ms.ownerTid = 0x102ULL;
                    ms.depth = 1;
                    hleCtx.currentHeldMutexCount++;
                    mainSaved.relockMutexAddr = 0;
                }
            }
            if (stepsSinceTimedWake >= kTimedWakeIntervalSteps) {
                stepsSinceTimedWake = 0;
                wakeTimedCondWaiters();
            }
            const bool mainStaleHold = (hleCtx.currentHeldMutexCount > 0 && stepsSinceMainYield >= 2000000);
            if (mainHeadLogged >= 220 && workerStepsTotal < kWorkerTotalCap &&
                !gCpu.state().halted &&
                (hleCtx.coopYieldRequested || mainStaleHold ||
                 (hleCtx.currentHeldMutexCount == 0 &&
                  (stepsSinceMainYield >= kMainYieldIntervalSteps ||
                   (timeQueryCount - timeQueriesAtLastYield) >= kMainYieldTimeQueries)))) {
                hleCtx.coopYieldRequested = false;
                if (trySwitchToNextWorker()) {
                    continue;
                }
                stepsSinceMainYield = 0;
                timeQueriesAtLastYield = timeQueryCount;
            }
            const int remMain = std::max(1, limit - (mainStepsExecuted + workerStepsTotal));
            const uint32_t sliceCap = static_cast<uint32_t>(std::min(4096, remMain));
            if ((pageSampleTick++ & 15u) == 0u) {
                const uint64_t curPcSample = gCpu.state().pc;
                const uint64_t samplePage = curPcSample & ~0xFFFULL;
                pageSampleTotal++;
                auto pit = pageSamples.find(samplePage);
                if (pit != pageSamples.end()) {
                    pit->second++;
                } else if (pageSamples.size() < 4096u) {
                    pageSamples.emplace(samplePage, 1u);
                } else {
                    pageSampleOverflow++;
                }
                if (samplePage == 0x31b000ULL) {
                    hot31bBuckets[(curPcSample & 0xFFFULL) >> 6]++;
                } else if (samplePage == 0x35e000ULL) {
                    hot35eBuckets[(curPcSample & 0xFFFULL) >> 6]++;
                } else if (samplePage == 0x16000ULL) {
                    hot16kBuckets[(curPcSample & 0xFFFULL) >> 6]++;
                } else if (samplePage == 0x360000ULL) {
                    hot360Buckets[(curPcSample & 0xFFFULL) >> 6]++;
                } else if (samplePage == 0x3c000ULL) {
                    hot3cBuckets[(curPcSample & 0xFFFULL) >> 6]++;
                } else if (samplePage == 0x128000ULL) {
                    hot128Buckets[(curPcSample & 0xFFFULL) >> 6]++;
                } else if (samplePage == 0x318f000ULL) {
                    hot318fBuckets[(curPcSample & 0xFFFULL) >> 6]++;
                } else if (samplePage == 0x3190000ULL) {
                    hot3190Buckets[(curPcSample & 0xFFFULL) >> 6]++;
                } else if (samplePage == 0x15000ULL) {
                    hot15kBuckets[(curPcSample & 0xFFFULL) >> 6]++;
                } else if (samplePage == 0x347000ULL) {
                    hot347Buckets[(curPcSample & 0xFFFULL) >> 6]++;
                } else if (curPcSample >= 0x6c000ULL && curPcSample < 0x6f000ULL) {
                    hot6cSamples[curPcSample & ~0x3FULL]++;
                }
            }
            const uint32_t done = gCpu.runFastSlice(
                sliceCap, tailPcRing.data(), tailInsnRing.data(),
                kTailRingCap - 1u, tailWriteIdx, tailCount, rc, stepErr
            );
            const uint64_t curFastGtod = gCpu.fastGtodCalls();
            if (curFastGtod > lastSyncedFastGtod) {
                const uint64_t gtodDelta = curFastGtod - lastSyncedFastGtod;
                lastSyncedFastGtod = curFastGtod;
                timeQueryCount += static_cast<size_t>(gtodDelta);
                mainGetTimeCalls += gtodDelta;
            }
            mainStepsExecuted += static_cast<int>(done);
            stepsSinceMainYield += static_cast<int>(done);
            stepsSinceTimedWake += static_cast<int>(done);
            suppressedPcLines += done;
            if (done > 0u) mainNonStepIter = 0;
        }
        if (rc == loko2k::EngineStatus::Ok && !gCpu.state().halted && !inInitPhase) {
            flushCoopSyncEvents();
            if (stepsSinceTimedWake >= kTimedWakeIntervalSteps) {
                stepsSinceTimedWake = 0;
                wakeTimedCondWaiters();
            }
            if (activeCoopIdx >= 0) {
                if (hleCtx.coopThreadExitRequested) {
                    finishActiveWorker(2, "pthread_exit");
                    continue;
                }
                const auto& activeRec = hleCtx.spawnedThreads[coopWorkers[static_cast<size_t>(activeCoopIdx)].spawnIdx];
                const uint64_t activeUsed = activeRec.stepsExecuted;
                if (hleCtx.coopYieldRequested ||
                    activeUsed >= workerSpinCapFor(activeRec) ||
                    curWorkerQuantumUsed >= kWorkerQuantumSteps * 2 ||
                    workerStepsTotal >= kWorkerTotalCap ||
                    (hleCtx.currentHeldMutexCount == 0 &&
                     curWorkerQuantumUsed >= kWorkerQuantumSteps)) {
                    hleCtx.coopYieldRequested = false;
                    saveCurrentCoopThread();
                    if (!trySwitchToNextWorker(0, false)) {
                        restoreMainCoopThread();
                    }
                    continue;
                }
            } else if (mainHeadLogged >= 220 && workerStepsTotal < kWorkerTotalCap &&
                       (hleCtx.coopYieldRequested ||
                        (hleCtx.currentHeldMutexCount > 0 && stepsSinceMainYield >= 2000000) ||
                        (hleCtx.currentHeldMutexCount == 0 &&
                         (stepsSinceMainYield >= kMainYieldIntervalSteps ||
                          (timeQueryCount - timeQueriesAtLastYield) >= kMainYieldTimeQueries)))) {
                hleCtx.coopYieldRequested = false;
                if (!trySwitchToNextWorker()) {
                    stepsSinceMainYield = 0;
                    timeQueriesAtLastYield = timeQueryCount;
                }
            }
        }
        if (rc == loko2k::EngineStatus::Ok && gCpu.state().halted) {
            if (!callReturnStack.empty()) {
                const uint64_t resumePc = callReturnStack.back();
                callReturnStack.pop_back();
                if (resumePc == loko2k::kMtlHandlerChainSentinel) {
                    size_t foundIdx = hleCtx.mtlReadyHandlers.size();
                    for (size_t hi = 0; hi < hleCtx.mtlReadyHandlers.size(); ++hi) {
                        if (hleCtx.mtlReadyHandlers[hi].ownerTid == hleCtx.currentMachThreadId) {
                            foundIdx = hi;
                            break;
                        }
                    }
                    if (foundIdx < hleCtx.mtlReadyHandlers.size()) {
                        const auto nextH = hleCtx.mtlReadyHandlers[foundIdx];
                        hleCtx.mtlReadyHandlers.erase(
                            hleCtx.mtlReadyHandlers.begin() + static_cast<long>(foundIdx));
                        callReturnStack.push_back(loko2k::kMtlHandlerChainSentinel);
                        hleCtx.mtlHandlersInvoked++;
                        gCpu.enterMethod(nextH.invokePtr, nextH.blockPtr, nextH.cmdBuf, 0, 0);
                        continue;
                    }
                    if (!callReturnStack.empty()) {
                        const uint64_t realCaller = callReturnStack.back();
                        callReturnStack.pop_back();
                        if (realCaller == 0) {
                            if (activeCoopIdx >= 0) {
                                finishActiveWorker(2, "returned");
                                continue;
                            }
                            if (tryContinueMainOrWorkers()) continue;
                            out += "  -> Method returned cleanly to sentinel LR=0.\n";
                            break;
                        }
                        gCpu.resumeAt(realCaller);
                        continue;
                    }
                    if (activeCoopIdx >= 0) {
                        finishActiveWorker(2, "returned");
                        continue;
                    }
                    if (tryContinueMainOrWorkers()) continue;
                    break;
                }
                if (resumePc == 0) {
                    if (inInitPhase) {
                        if (initLogMark >= 16384u && out.size() > initLogMark) out.resize(initLogMark);
                        if (initIdx == 0u) logInit0Ok();
                        initOkCount++;
                        initIdx++;
                        beginNextInitOrMain();
                        continue;
                    }
                    if (activeCoopIdx >= 0) {
                        finishActiveWorker(2, "returned");
                        continue;
                    }
                    if (tryContinueMainOrWorkers()) continue;
                    out += "  -> Method returned cleanly to sentinel LR=0.\n";
                    break;
                }
                if (!inInitPhase && activeCoopIdx < 0 && displayLinkTickCount < 3) {
                    std::ostringstream rt;
                    rt << "  <- returned to PC=0x" << std::hex << resumePc
                       << std::dec << " (depth=" << callReturnStack.size() << ")\n";
                    out += rt.str();
                }
                gCpu.resumeAt(resumePc);
                continue;
            }
            if (inInitPhase) {
                if (initLogMark >= 16384u && out.size() > initLogMark) out.resize(initLogMark);
                if (initIdx == 0u) logInit0Ok();
                initOkCount++;
                initIdx++;
                beginNextInitOrMain();
                continue;
            }
            if (activeCoopIdx >= 0) {
                finishActiveWorker(2, "returned");
                continue;
            }
            if (tryContinueMainOrWorkers()) continue;
            out += "  -> Method returned cleanly to sentinel LR=0.\n";
            break;
        }
        if (rc != loko2k::EngineStatus::Ok) {
            if (rc == loko2k::EngineStatus::MissingRuntimeApi) {
                const uint64_t tgt = gCpu.lastTrapTarget();
                if ((tgt & (1ULL << 63)) != 0) {
                    const uint32_t ordinal =
                        (img.chainedPointerFormat == 1 || img.chainedPointerFormat == 7 || img.chainedPointerFormat == 9)
                            ? static_cast<uint32_t>(tgt & 0xFFFFULL)
                            : static_cast<uint32_t>(tgt & 0x00FFFFFFULL);
                    const uint32_t nextStride = static_cast<uint32_t>((tgt >> 51) & 0xFFFu);
                    if (ordinal < img.chainedImports.size()) {
                        const auto& sym = img.chainedImports[ordinal];
                        if (!gCpu.lastTrapIsDataBind() && stepErr.size() > 18u &&
                            stepErr[0] != 'B' &&
                            stepErr.find("deref chained bind") != std::string::npos) {
                            if (inInitPhase) {
                                initTrapCount++;
                                if (initTrapCount <= kMaxInitTrapLogs) {
                                    std::string symInfo;
                                    if (!sym.name.empty()) {
                                        symInfo = " sym=" + sym.name +
                                                  " lib=" + std::to_string(sym.libOrdinal) +
                                                  (sym.weakImport ? "(weak)" : "");
                                    }
                                    std::ostringstream itl;
                                    itl << "  ! initFunc[" << initIdx << "] @ 0x" << std::hex
                                        << mapRep.initFuncOffsets[initIdx] << " trapped at PC=0x"
                                        << gCpu.state().pc << std::dec << symInfo << " (" << stepErr << ")";
                                    appendInitTrapDetails(itl);
                                    if (initTrapCount == 1 && gCpu.memoryBase() &&
                                        0x21a02360ULL + 24ULL <= gCpu.memorySize()) {
                                        const uint8_t* p = gCpu.memoryBase() + 0x21a02360ULL;
                                        uint64_t q0 = 0, q1 = 0, q2 = 0;
                                        std::memcpy(&q0, p + 0, 8);
                                        std::memcpy(&q1, p + 8, 8);
                                        std::memcpy(&q2, p + 16, 8);
                                        itl << " | s21a02360(alt)=[data=0x" << std::hex << q0 << ",len=" << std::dec << q1 << ",cap=0x" << std::hex << q2 << std::dec << "]";
                                        auto appendAscii = [&](const char* lbl, uint64_t ptr) {
                                            if (ptr >= 0x1000ULL && ptr + 48ULL <= gCpu.memorySize()) {
                                                itl << " " << lbl << "=\"";
                                                for (size_t i = 0; i < 48u; ++i) {
                                                    const uint8_t ch = gCpu.memoryBase()[ptr + i];
                                                    if (ch == 0) break;
                                                    itl << ((ch >= 0x20 && ch <= 0x7E) ? static_cast<char>(ch) : '.');
                                                }
                                                itl << "\"";
                                            }
                                        };
                                        appendAscii("alt_data", q0);
                                    }
                                    itl << "\n";
                                    out += itl.str();
                                }
                                initIdx++;
                                beginNextInitOrMain();
                                continue;
                            }
                            if (!inInitPhase && activeCoopIdx >= 0) {
                                finishActiveWorker(3, formatWorkerBindTrapReason(tgt, ordinal, stepErr));
                                continue;
                            }
                            out += "TRAP: " + stepErr + "\n";
                            out += formatTrapDiagnostics();
                            std::ostringstream bd;
                            bd << "CHAINED BIND DECODE:\n"
                               << "  Pointer : 0x" << std::hex << tgt << std::dec
                               << " (bind=1, next=" << nextStride
                               << ", ordinal=" << ordinal << " / 0x" << std::hex << ordinal << std::dec << ")\n"
                               << "  Symbol  : " << (sym.name.empty() ? "<unnamed>" : sym.name) << "\n"
                               << "  Dylib   : " << resolveDylibLabel(img, sym.libOrdinal)
                               << " (lib#" << sym.libOrdinal << ", weak=" << (sym.weakImport ? "YES" : "NO") << ")\n";
                            out += bd.str();
                            break;
                        }
                        if (gCpu.lastTrapIsDataBind()) {
                            if (sym.name == "___stack_chk_guard") {
                                constexpr uint64_t kStackCanary = 0x00004C4F4B4F3200ULL;
                                if (stackGuardLogCount < 3) {
                                    std::ostringstream sn;
                                    sn << "HLE GOT data bind ___stack_chk_guard -> X"
                                       << gCpu.lastTrapDestReg() << "=0x" << std::hex << kStackCanary;
                                    out += "  -> " + sn.str() + "\n";
                                } else if (stackGuardLogCount == 3) {
                                    out += "  -> (further ___stack_chk_guard binds suppressed)\n";
                                }
                                stackGuardLogCount++;
                                gCpu.completeDataBindLoad(gCpu.lastTrapDestReg(), kStackCanary);
                                continue;
                            }
                            if (sym.name == "_kCFAllocatorDefault") {
                                std::ostringstream sn;
                                sn << "HLE GOT data bind _kCFAllocatorDefault -> X"
                                   << gCpu.lastTrapDestReg() << "=0x0 (NULL)";
                                out += "  -> " + sn.str() + "\n";
                                gCpu.completeDataBindLoad(gCpu.lastTrapDestReg(), 0);
                                continue;
                            }
                            if (loko2k::tryHandleExtendedDataBind(hleCtx, sym.name, gCpu.lastTrapDestReg())) {
                                continue;
                            }
                        }
                        // O(1) fast-path for hottest imports (pthread/mutex/time/objc_msgSend/objc_release).
                        bool isHotObjcMsgSend = false;
                        if (__builtin_expect(!gCpu.lastTrapIsDataBind(), 1)) {
                            const uint8_t hotTag = hotSymTags[ordinal];
                            if (hotTag != kHotNone) {
                                auto captureStubPcOnce = [&](uint64_t& dst, uint32_t expectedOrdinal) {
                                    if (__builtin_expect(dst != 0ULL || inInitPhase || tailCount < 3u, 1)) return;
                                    const uint8_t* const mbS = gCpu.memoryBase();
                                    const size_t mszS = gCpu.memorySize();
                                    if (!mbS) return;
                                    for (size_t back = 1u; back <= 4u && back <= tailCount; ++back) {
                                        const size_t idx = (tailWriteIdx - back) & (kTailRingCap - 1u);
                                        const uint64_t cand = tailPcRing[idx];
                                        const uint32_t w0 = tailInsnRing[idx];
                                        if ((w0 & 0x9F00001Fu) == 0x90000010u && cand + 12ULL <= mszS) {
                                            uint32_t w1 = 0u, w2 = 0u;
                                            std::memcpy(&w1, mbS + cand + 4ULL, 4);
                                            std::memcpy(&w2, mbS + cand + 8ULL, 4);
                                            if ((w1 & 0xFFC003FFu) == 0xF9400210u && w2 == 0xD61F0200u) {
                                                const uint64_t immlo = static_cast<uint64_t>((w0 >> 29) & 0x3u);
                                                const uint64_t immhi = static_cast<uint64_t>((w0 >> 5) & 0x7FFFFu);
                                                const int64_t imm = (static_cast<int64_t>((immhi << 2) | immlo) << 43) >> 31;
                                                const uint64_t page = (cand & ~0xFFFULL) + static_cast<uint64_t>(imm);
                                                const uint64_t gotOff = static_cast<uint64_t>((w1 >> 10) & 0xFFFu) * 8ULL;
                                                const uint64_t gotAddr = page + gotOff;
                                                if (gotAddr <= mszS && mszS - gotAddr >= 8ULL) {
                                                    uint64_t slotVal = 0ULL;
                                                    std::memcpy(&slotVal, mbS + gotAddr, 8);
                                                    if ((slotVal & (1ULL << 63)) != 0ULL &&
                                                        (slotVal & hotOrdMask) == expectedOrdinal) {
                                                        dst = cand;
                                                        return;
                                                    }
                                                }
                                            }
                                        }
                                    }
                                };
                                if (hotTag == kHotObjcMsgSend) {
                                    captureStubPcOnce(stubMsgSendPc, ordinal);
                                    if (!inInitPhase) {
                                        mainSymCounts[ordinal]++;
                                        if (activeCoopIdx < 0) mainMsgSendCalls++; else wkMsgSendCalls++;
                                    }
                                    isHotObjcMsgSend = true;
                                } else if (hotTag == kHotClockGettimeNsecNp) {
                                    captureStubPcOnce(stubClkNsPc, ordinal);
                                    if (!inInitPhase) {
                                        mainSymCounts[ordinal]++;
                                        timeQueryCount++;
                                        if (activeCoopIdx < 0) mainGetTimeCalls++; else wkGetTimeCalls++;
                                    }
                                    clockid_t clk = CLOCK_MONOTONIC;
                                    switch (gCpu.state().x[0]) {
                                        case 0: clk = CLOCK_REALTIME; break;
                                        case 4:
                                        case 10:
#ifdef CLOCK_MONOTONIC_RAW
                                            clk = CLOCK_MONOTONIC_RAW;
#else
                                            clk = CLOCK_MONOTONIC;
#endif
                                            break;
                                        case 12:
#ifdef CLOCK_PROCESS_CPUTIME_ID
                                            clk = CLOCK_PROCESS_CPUTIME_ID;
#else
                                            clk = CLOCK_MONOTONIC;
#endif
                                            break;
                                        case 16:
#ifdef CLOCK_THREAD_CPUTIME_ID
                                            clk = CLOCK_THREAD_CPUTIME_ID;
#else
                                            clk = CLOCK_MONOTONIC;
#endif
                                            break;
                                        default: clk = CLOCK_MONOTONIC; break;
                                    }
                                    struct timespec ts{};
                                    const int clkRc = ::clock_gettime(clk, &ts);
                                    const uint64_t ns = (clkRc == 0)
                                        ? (static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec))
                                        : 0ULL;
                                    gCpu.resumeFromShim(ns);
                                    continue;
                                } else if (hotTag == kHotObjcRelease) {
                                    if (!inInitPhase) mainSymCounts[ordinal]++;
                                    if (__builtin_expect(objcReleaseLogCount < 12u, 0)) {
                                        out += "  -> HLE shim _objc_release() (no-op in trace arena)\n";
                                    } else if (__builtin_expect(objcReleaseLogCount == 12u, 0)) {
                                        out += "  -> (further _objc_release logs suppressed)\n";
                                    }
                                    objcReleaseLogCount++;
                                    gCpu.resumeFromShim(0);
                                    continue;
                                } else if (hotTag == kHotPthreadMachTid) {
                                    if (!inInitPhase) {
                                        mainSymCounts[ordinal]++;
                                        if (activeCoopIdx < 0) mainMachTidCalls++; else wkMachTidCalls++;
                                    }
                                    gCpu.resumeFromShim(hleCtx.currentMachThreadId);
                                    continue;
                                }
                                if (hotTag == kHotPthreadSelf) {
                                    if (!inInitPhase) mainSymCounts[ordinal]++;
                                    uint64_t pt = hleCtx.currentPthreadHandle;
                                    if (pt == 0) {
                                        if (hleCtx.cachedMainThread == 0) {
                                            hleCtx.cachedMainThread = hleCtx.runtime.getOrCreateSingleton("NSThread");
                                        }
                                        pt = hleCtx.cachedMainThread;
                                    }
                                    gCpu.resumeFromShim(pt);
                                    continue;
                                }
                                if (hotTag == kHotMachThreadSelf) {
                                    if (!inInitPhase) mainSymCounts[ordinal]++;
                                    gCpu.resumeFromShim(hleCtx.currentMachThreadId);
                                    continue;
                                }
                                if (hotTag == kHotGettimeofday) {
                                    captureStubPcOnce(stubGtodPc, ordinal);
                                    if (!inInitPhase) {
                                        mainSymCounts[ordinal]++;
                                        timeQueryCount++;
                                        if (activeCoopIdx < 0) mainGetTimeCalls++; else wkGetTimeCalls++;
                                    }
                                    struct timeval tv{};
                                    ::gettimeofday(&tv, nullptr);
                                    const uint64_t tvPtr = gCpu.state().x[0];
                                    if (tvPtr != 0 && tvPtr <= gCpu.memorySize() &&
                                        gCpu.memorySize() - tvPtr >= 16u) {
                                        const int64_t sec = static_cast<int64_t>(tv.tv_sec);
                                        const int32_t usec = static_cast<int32_t>(tv.tv_usec);
                                        const int32_t pad = 0;
                                        uint8_t* dst = gCpu.memoryBase() + tvPtr;
                                        std::memcpy(dst, &sec, 8);
                                        std::memcpy(dst + 8, &usec, 4);
                                        std::memcpy(dst + 12, &pad, 4);
                                    }
                                    gCpu.resumeFromShim(0);
                                    continue;
                                }
                                if (hotTag == kHotPthreadGetSpecific) {
                                    const uint64_t slot = gCpu.state().x[0];
                                    if (slot < hleCtx.tlsSlots.size()) {
                                        if (!inInitPhase) mainSymCounts[ordinal]++;
                                        gCpu.resumeFromShim(hleCtx.tlsSlots[static_cast<size_t>(slot)]);
                                        continue;
                                    }
                                } else if (!inInitPhase && (hotTag == kHotPthreadMutexLock || hotTag == kHotPthreadMutexUnlock)) {
                                    const uint64_t mtx = gCpu.state().x[0];
                                    if (mtx != 0) {
                                        const uint64_t missLr = gCpu.state().x[30];
                                        bool foundMissLr = false;
                                        for (size_t mi = 0; mi < mtxMissLrUsed; ++mi) {
                                            if (mtxMissLrTable[mi].lr == missLr) {
                                                mtxMissLrTable[mi].count++;
                                                foundMissLr = true;
                                                break;
                                            }
                                        }
                                        if (!foundMissLr && mtxMissLrUsed < mtxMissLrTable.size()) {
                                            mtxMissLrTable[mtxMissLrUsed++] = MtxMissLrEntry{missLr, mtx, 1u};
                                        }
                                        const uint8_t* const mb = gCpu.memoryBase();
                                        const size_t msz = gCpu.memorySize();
                                        auto captureDiagBt = [&](loko2k::RawBtSnapshot& dst) {
                                            const auto& cst = gCpu.state();
                                            dst.tid = hleCtx.currentMachThreadId;
                                            dst.lr = cst.x[30];
                                            dst.count = 0;
                                            dst.valid = true;
                                            uint64_t fp = cst.x[29];
                                            for (int f = 0; f < 6; ++f) {
                                                if (!mb || fp < 0x1000ULL || (fp & 7ULL) != 0ULL || fp + 16ULL > msz) break;
                                                uint64_t nextFp = 0, retLr = 0;
                                                std::memcpy(&nextFp, mb + fp, 8);
                                                std::memcpy(&retLr, mb + fp + 8ULL, 8);
                                                if (retLr == 0ULL) break;
                                                dst.frames[dst.count++] = retLr;
                                                if (nextFp <= fp) break;
                                                fp = nextFp;
                                            }
                                        };
                                        auto recordDiag3b = [&](const char* op, uint64_t ownerTid, uint32_t depth) {
                                            const auto& cst = gCpu.state();
                                            uint64_t callerLr = 0;
                                            const uint64_t fp = cst.x[29];
                                            if (mb && fp >= 0x1000ULL && (fp & 7ULL) == 0ULL && fp + 16ULL <= msz) {
                                                std::memcpy(&callerLr, mb + fp + 8ULL, 8);
                                            }
                                            const size_t slot = hleCtx.mtx3bRingHead;
                                            hleCtx.mtx3bRing[slot] = loko2k::Mtx3bEventRecord{
                                                op, hleCtx.currentMachThreadId, ownerTid, depth,
                                                hleCtx.currentHeldMutexCount, cst.x[30], callerLr
                                            };
                                            hleCtx.mtx3bRingHead = (slot + 1u) & 15u;
                                            if (hleCtx.mtx3bRingCount < 16u) hleCtx.mtx3bRingCount++;
                                        };
                                        if (hotTag == kHotPthreadMutexLock) {
                                            bool cacheHit = false;
                                            auto& ms = hleCtx.getOrCreateCoopMutexFast(mtx, cacheHit);
                                            if (ms.ownerTid == 0 || ms.ownerTid == hleCtx.currentMachThreadId) {
                                                ms.ownerTid = hleCtx.currentMachThreadId;
                                                ms.depth++;
                                                hleCtx.currentHeldMutexCount++;
                                                hleCtx.hotMutexFastCalls++;
                                                if (cacheHit) hleCtx.hotMutexCacheHits++;
                                                if (__builtin_expect(mtx == 0x2003b698ULL || mtx == 0xd3778f0ULL || mtx == 0x20800c08ULL, 0)) {
                                                    hleCtx.hotMutexDiagCalls++;
                                                    if (mtx == 0x2003b698ULL) {
                                                        recordDiag3b("LOCK", ms.ownerTid, ms.depth);
                                                        if (hleCtx.currentMachThreadId == 0x102ULL) {
                                                            hleCtx.mainMtx3bLockCount++;
                                                            captureDiagBt(hleCtx.lastMainMtx3bBt);
                                                        }
                                                    } else if (hleCtx.currentMachThreadId == 0x102ULL) {
                                                        if (mtx == 0xd3778f0ULL) {
                                                            hleCtx.mainMtxD3LockCount++;
                                                            captureDiagBt(hleCtx.lastMainMtxD3Bt);
                                                        } else {
                                                            captureDiagBt(hleCtx.lastMainMtx208Bt);
                                                        }
                                                    }
                                                }
                                                mainSymCounts[ordinal]++;
                                                gCpu.resumeFromShim(0);
                                                continue;
                                            }
                                        } else {
                                            bool cacheHit = false;
                                            loko2k::CoopMutexState* msp = hleCtx.findCoopMutexFast(mtx, cacheHit);
                                            if (msp != nullptr &&
                                                msp->ownerTid == hleCtx.currentMachThreadId &&
                                                msp->depth > 0) {
                                                msp->depth--;
                                                if (hleCtx.currentHeldMutexCount > 0) hleCtx.currentHeldMutexCount--;
                                                const uint32_t newDepth = msp->depth;
                                                if (newDepth == 0) {
                                                    msp->ownerTid = 0;
                                                    if (__builtin_expect(hleCtx.coopAnyMutexWaiter, 0)) {
                                                        hleCtx.coopWakeMutexAddr = mtx;
                                                        flushCoopSyncEvents();
                                                    } else {
                                                        hleCtx.hotMutexSkipFlushCalls++;
                                                    }
                                                }
                                                hleCtx.hotMutexFastCalls++;
                                                if (cacheHit) hleCtx.hotMutexCacheHits++;
                                                if (__builtin_expect(mtx == 0x2003b698ULL || mtx == 0xd3778f0ULL, 0)) {
                                                    hleCtx.hotMutexDiagCalls++;
                                                    if (mtx == 0x2003b698ULL) {
                                                        recordDiag3b("UNLOCK", msp->ownerTid, newDepth);
                                                        if (hleCtx.currentMachThreadId == 0x102ULL) {
                                                            hleCtx.mainMtx3bUnlockCount++;
                                                            captureDiagBt(hleCtx.lastMainMtx3bUnlockBt);
                                                        }
                                                    } else if (hleCtx.currentMachThreadId == 0x102ULL) {
                                                        hleCtx.mainMtxD3UnlockCount++;
                                                    }
                                                }
                                                mainSymCounts[ordinal]++;
                                                gCpu.resumeFromShim(0);
                                                continue;
                                            }
                                            if (mtx != 0x2003b698ULL) {
                                                hleCtx.hotMutexFastCalls++;
                                                if (cacheHit) hleCtx.hotMutexCacheHits++;
                                                mainSymCounts[ordinal]++;
                                                gCpu.resumeFromShim(0);
                                                continue;
                                            }
                                        }
                                    } else {
                                        mainSymCounts[ordinal]++;
                                        gCpu.resumeFromShim(0);
                                        continue;
                                    }
                                }
                                if (hotTag >= kHotMemcmp && hotTag <= kHotBzero) {
                                    const size_t msz = gCpu.memorySize();
                                    uint8_t* const mb = gCpu.memoryBase();
                                    if (hotTag == kHotMemcmp) {
                                        const uint64_t p1 = gCpu.state().x[0];
                                        const uint64_t p2 = gCpu.state().x[1];
                                        const size_t n = static_cast<size_t>(gCpu.state().x[2]);
                                        if (n == 0u) {
                                            if (!inInitPhase) mainSymCounts[ordinal]++;
                                            hleCtx.memcmpLogCount++;
                                            memcmpEqCount++;
                                            gCpu.resumeFromShim(0);
                                            continue;
                                        }
                                        if (p1 != 0 && p2 != 0 && n <= 0x100000u &&
                                            p1 <= msz && msz - static_cast<size_t>(p1) >= n &&
                                            p2 <= msz && msz - static_cast<size_t>(p2) >= n) {
                                            const int cmp = std::memcmp(mb + p1, mb + p2, n);
                                            if (!inInitPhase) mainSymCounts[ordinal]++;
                                            if (cmp == 0) memcmpEqCount++;
                                            const uint64_t clr = gCpu.state().x[30];
                                            lastMemcmpLr = clr;
                                            lastMemcmpP1 = p1;
                                            lastMemcmpP2 = p2;
                                            lastMemcmpLen = n;
                                            lastMemcmpRes = cmp;
                                            if (__builtin_expect(hleCtx.memcmpLogCount < 12u, 0)) {
                                                hleCtx.traceOut += "  -> HLE _memcmp() -> " + std::to_string(cmp) + "\n";
                                            } else if (__builtin_expect(hleCtx.memcmpLogCount == 12u, 0)) {
                                                hleCtx.traceOut += "  -> (further _memcmp logs suppressed)\n";
                                            }
                                            hleCtx.memcmpLogCount++;
                                            if (__builtin_expect(memcmpSampleCount < memcmpSamples.size() &&
                                                mainStepsExecuted >= 900000000 &&
                                                (p2 != lastSampleMemcmpP2 || clr != lastSampleMemcmpLr), 0)) {
                                                auto& sm = memcmpSamples[memcmpSampleCount++];
                                                sm.lr = clr;
                                                sm.p1 = p1;
                                                sm.p2 = p2;
                                                sm.len = n;
                                                sm.res = cmp;
                                                copyPrintableSample(sm.s1, mb + p1, n);
                                                copyPrintableSample(sm.s2, mb + p2, n);
                                                lastSampleMemcmpP2 = p2;
                                                lastSampleMemcmpLr = clr;
                                            }
                                            gCpu.resumeFromShim(static_cast<uint64_t>(static_cast<int64_t>(cmp)));
                                            continue;
                                        }
                                    } else if (hotTag == kHotStrlen) {
                                        const uint64_t s = gCpu.state().x[0];
                                        if (s != 0 && s < msz) {
                                            const size_t avail = msz - static_cast<size_t>(s);
                                            const size_t maxCap = avail < 65536u ? avail : 65536u;
                                            const size_t len = strnlen(reinterpret_cast<const char*>(mb + s), maxCap);
                                            if (!inInitPhase) mainSymCounts[ordinal]++;
                                            if (__builtin_expect(strlenCount < 16u, 0)) {
                                                std::ostringstream sn;
                                                sn << "HLE _strlen(0x" << std::hex << s << ") -> " << std::dec << len;
                                                out += "  -> " + sn.str() + "\n";
                                            }
                                            strlenCount++;
                                            gCpu.resumeFromShim(len);
                                            continue;
                                        }
                                    } else if (hotTag == kHotStrcmp || hotTag == kHotStrncmp) {
                                        const uint64_t s1 = gCpu.state().x[0];
                                        const uint64_t s2 = gCpu.state().x[1];
                                        const size_t n = (hotTag == kHotStrncmp) ? static_cast<size_t>(gCpu.state().x[2]) : 65536u;
                                        if (s1 != 0 && s2 != 0 && s1 < msz && s2 < msz) {
                                            const size_t avail1 = msz - static_cast<size_t>(s1);
                                            const size_t avail2 = msz - static_cast<size_t>(s2);
                                            const size_t cap = std::min(n, std::min(avail1, avail2));
                                            const int cmp = strncmp(
                                                reinterpret_cast<const char*>(mb + s1),
                                                reinterpret_cast<const char*>(mb + s2),
                                                cap
                                            );
                                            if (!inInitPhase) mainSymCounts[ordinal]++;
                                            if (__builtin_expect(strcmpCount < 16u, 0)) {
                                                std::ostringstream sn;
                                                sn << "HLE " << sym.name << "() -> " << cmp;
                                                out += "  -> " + sn.str() + "\n";
                                            }
                                            strcmpCount++;
                                            gCpu.resumeFromShim(static_cast<uint64_t>(static_cast<int64_t>(cmp)));
                                            continue;
                                        }
                                    } else if (hotTag == kHotMemcpy) {
                                        const uint64_t dst = gCpu.state().x[0];
                                        const uint64_t src = gCpu.state().x[1];
                                        const uint64_t len = gCpu.state().x[2];
                                        if (dst != 0 && src != 0 && len <= 0x04000000ULL &&
                                            dst <= msz && msz - dst >= len &&
                                            src <= msz && msz - src >= len) {
                                            std::memmove(mb + dst, mb + src, static_cast<size_t>(len));
                                            if (!inInitPhase) mainSymCounts[ordinal]++;
                                            if (__builtin_expect(memcpyCount < 16u, 0)) {
                                                std::ostringstream sn;
                                                sn << "HLE " << sym.name << "(0x" << std::hex << dst
                                                   << ", 0x" << src << ", " << std::dec << len << ")";
                                                out += "  -> " + sn.str() + "\n";
                                            } else if (__builtin_expect(memcpyCount == 16u, 0)) {
                                                out += "  -> (further _memcpy/_memmove calls suppressed)\n";
                                            }
                                            memcpyCount++;
                                            gCpu.resumeFromShim(dst);
                                            continue;
                                        }
                                    } else if (hotTag == kHotMemset) {
                                        const uint64_t dst = gCpu.state().x[0];
                                        const int val = static_cast<int>(gCpu.state().x[1] & 0xFFu);
                                        const uint64_t len = gCpu.state().x[2];
                                        if (dst != 0 && len <= 0x04000000ULL &&
                                            dst <= msz && msz - dst >= len) {
                                            std::memset(mb + dst, val, static_cast<size_t>(len));
                                            if (!inInitPhase) mainSymCounts[ordinal]++;
                                            if (__builtin_expect(memsetCount < 16u, 0)) {
                                                std::ostringstream sn;
                                                sn << "HLE _memset(0x" << std::hex << dst << ", 0x" << val
                                                   << ", " << std::dec << len << ")";
                                                out += "  -> " + sn.str() + "\n";
                                            } else if (__builtin_expect(memsetCount == 16u, 0)) {
                                                out += "  -> (further _memset calls suppressed)\n";
                                            }
                                            memsetCount++;
                                            gCpu.resumeFromShim(dst);
                                            continue;
                                        }
                                    } else if (hotTag == kHotBzero) {
                                        captureStubPcOnce(stubBzeroPc, ordinal);
                                        const uint64_t dst = gCpu.state().x[0];
                                        const uint64_t len = gCpu.state().x[1];
                                        if (len == 0) {
                                            if (!inInitPhase) mainSymCounts[ordinal]++;
                                            gCpu.resumeFromShim(0);
                                            continue;
                                        }
                                        if (dst != 0 && len <= 0x04000000ULL &&
                                            dst <= msz && msz - dst >= len) {
                                            std::memset(mb + dst, 0, static_cast<size_t>(len));
                                            if (!inInitPhase) mainSymCounts[ordinal]++;
                                            if (__builtin_expect(bzeroCount < 16u, 0)) {
                                                std::ostringstream sn;
                                                sn << "HLE _bzero(0x" << std::hex << dst << ", " << std::dec << len << ")";
                                                out += "  -> " + sn.str() + "\n";
                                            } else if (__builtin_expect(bzeroCount == 16u, 0)) {
                                                out += "  -> (further _bzero calls suppressed)\n";
                                            }
                                            lastBzeroDst = dst;
                                            lastBzeroLen = len;
                                            bzeroCount++;
                                            gCpu.resumeFromShim(0);
                                            continue;
                                        }
                                    }
                                }
                            }
                        }
                        uint64_t shimRet = 0;
                        std::string shimNote;
                        if (!isHotObjcMsgSend) {
                        // Clean-room C runtime memory & string primitives operating on real guest RAM
                        if (sym.name == "_bzero") {
                            const uint64_t dst = gCpu.state().x[0];
                            const uint64_t len = gCpu.state().x[1];
                            if (len == 0) {
                                gCpu.resumeFromShim(0);
                                continue;
                            }
                            if (dst != 0 && len <= 0x04000000ULL &&
                                dst <= gCpu.memorySize() && gCpu.memorySize() - dst >= len) {
                                std::memset(gCpu.memoryBase() + dst, 0, static_cast<size_t>(len));
                                if (bzeroCount < 16u) {
                                    std::ostringstream sn;
                                    sn << "HLE _bzero(0x" << std::hex << dst << ", " << std::dec << len << ")";
                                    out += "  -> " + sn.str() + "\n";
                                } else if (bzeroCount == 16u) {
                                    out += "  -> (further _bzero calls suppressed)\n";
                                }
                                lastBzeroDst = dst;
                                lastBzeroLen = len;
                                bzeroCount++;
                                gCpu.resumeFromShim(0);
                                continue;
                            }
                        }
                        if (sym.name == "__ZNSt3__112__next_primeEm") {
                            uint64_t n = gCpu.state().x[0];
                            if (n <= 2ULL) {
                                n = 2ULL;
                            } else {
                                if ((n & 1ULL) == 0ULL) n++;
                                while (n < 0xFFFFFFFFFFFFFFC5ULL) {
                                    bool isPrime = true;
                                    for (uint64_t d = 3ULL; d <= n / d; d += 2ULL) {
                                        if ((n % d) == 0ULL) {
                                            isPrime = false;
                                            break;
                                        }
                                    }
                                    if (isPrime) break;
                                    n += 2ULL;
                                }
                            }
                            gCpu.resumeFromShim(n);
                            continue;
                        }
                        if (sym.name == "_memset") {
                            const uint64_t dst = gCpu.state().x[0];
                            const int val = static_cast<int>(gCpu.state().x[1] & 0xFFu);
                            const uint64_t len = gCpu.state().x[2];
                            if (dst != 0 && len <= 0x04000000ULL &&
                                dst <= gCpu.memorySize() && gCpu.memorySize() - dst >= len) {
                                std::memset(gCpu.memoryBase() + dst, val, static_cast<size_t>(len));
                                if (memsetCount < 16u) {
                                    std::ostringstream sn;
                                    sn << "HLE _memset(0x" << std::hex << dst << ", 0x" << val
                                       << ", " << std::dec << len << ")";
                                    out += "  -> " + sn.str() + "\n";
                                } else if (memsetCount == 16u) {
                                    out += "  -> (further _memset calls suppressed)\n";
                                }
                                memsetCount++;
                                gCpu.resumeFromShim(dst);
                                continue;
                            }
                        }
                        if (sym.name == "_memcpy" || sym.name == "_memmove") {
                            const uint64_t dst = gCpu.state().x[0];
                            const uint64_t src = gCpu.state().x[1];
                            const uint64_t len = gCpu.state().x[2];
                            if (dst != 0 && src != 0 && len <= 0x04000000ULL &&
                                dst <= gCpu.memorySize() && gCpu.memorySize() - dst >= len &&
                                src <= gCpu.memorySize() && gCpu.memorySize() - src >= len) {
                                std::memmove(gCpu.memoryBase() + dst, gCpu.memoryBase() + src, static_cast<size_t>(len));
                                if (memcpyCount < 16u) {
                                    std::ostringstream sn;
                                    sn << "HLE " << sym.name << "(0x" << std::hex << dst
                                       << ", 0x" << src << ", " << std::dec << len << ")";
                                    out += "  -> " + sn.str() + "\n";
                                } else if (memcpyCount == 16u) {
                                    out += "  -> (further _memcpy/_memmove calls suppressed)\n";
                                }
                                memcpyCount++;
                                gCpu.resumeFromShim(dst);
                                continue;
                            }
                        }
                        if (sym.name == "_strlen") {
                            const uint64_t s = gCpu.state().x[0];
                            if (s != 0 && s < gCpu.memorySize()) {
                                const size_t avail = gCpu.memorySize() - static_cast<size_t>(s);
                                const size_t maxCap = avail < 65536u ? avail : 65536u;
                                const size_t len = strnlen(reinterpret_cast<const char*>(gCpu.memoryBase() + s), maxCap);
                                if (strlenCount < 16u) {
                                    std::ostringstream sn;
                                    sn << "HLE _strlen(0x" << std::hex << s << ") -> " << std::dec << len;
                                    out += "  -> " + sn.str() + "\n";
                                }
                                strlenCount++;
                                gCpu.resumeFromShim(len);
                                continue;
                            }
                        }
                        if (sym.name == "_strcmp" || sym.name == "_strncmp") {
                            const uint64_t s1 = gCpu.state().x[0];
                            const uint64_t s2 = gCpu.state().x[1];
                            const size_t n = (sym.name == "_strncmp") ? static_cast<size_t>(gCpu.state().x[2]) : 65536u;
                            if (s1 != 0 && s2 != 0 && s1 < gCpu.memorySize() && s2 < gCpu.memorySize()) {
                                const size_t avail1 = gCpu.memorySize() - static_cast<size_t>(s1);
                                const size_t avail2 = gCpu.memorySize() - static_cast<size_t>(s2);
                                const size_t cap = std::min(n, std::min(avail1, avail2));
                                const int cmp = strncmp(
                                    reinterpret_cast<const char*>(gCpu.memoryBase() + s1),
                                    reinterpret_cast<const char*>(gCpu.memoryBase() + s2),
                                    cap
                                );
                                if (strcmpCount < 16u) {
                                    std::ostringstream sn;
                                    sn << "HLE " << sym.name << "() -> " << cmp;
                                    out += "  -> " + sn.str() + "\n";
                                }
                                strcmpCount++;
                                gCpu.resumeFromShim(static_cast<uint64_t>(static_cast<int64_t>(cmp)));
                                continue;
                            }
                        }
                        if (sym.name == "_uname") {
                            const uint64_t bufPtr = gCpu.state().x[0];
                            // Darwin struct utsname ABI: 5 fields x 256 bytes = 1280 bytes
                            constexpr size_t kDarwinField = 256u;
                            constexpr size_t kDarwinUtsnameSize = 5u * kDarwinField;
                            if (bufPtr != 0 && bufPtr <= gCpu.memorySize() &&
                                gCpu.memorySize() - bufPtr >= kDarwinUtsnameSize) {
                                uint8_t* dst = gCpu.memoryBase() + bufPtr;
                                std::memset(dst, 0, kDarwinUtsnameSize);
                                struct utsname host{};
                                const bool hasHost = (::uname(&host) == 0);
                                const char* node = (hasHost && host.nodename[0] != '\0') ? host.nodename : "loko2k-android";
                                const char* rel = (hasHost && host.release[0] != '\0') ? host.release : "0.0.0";
                                const char* mach = "arm64";
                                auto writeField = [&](size_t idx, const char* val) {
                                    std::strncpy(reinterpret_cast<char*>(dst + idx * kDarwinField), val, kDarwinField - 1);
                                };
                                writeField(0, "Darwin");
                                writeField(1, node);
                                writeField(2, rel);
                                writeField(3, "LOKO2K clean-room Darwin ABI on Android");
                                writeField(4, mach);
                                std::ostringstream sn;
                                sn << "HLE _uname(0x" << std::hex << bufPtr
                                   << ") -> Darwin/" << mach << " (node=" << node << ", rel=" << rel << ")";
                                out += "  -> " + sn.str() + "\n";
                                gCpu.resumeFromShim(0);
                                continue;
                            }
                        }
                        if (sym.name == "_strnlen") {
                            const uint64_t s = gCpu.state().x[0];
                            const uint64_t maxLen = gCpu.state().x[1];
                            if (s != 0 && s < gCpu.memorySize()) {
                                const size_t avail = gCpu.memorySize() - static_cast<size_t>(s);
                                const size_t cap = std::min(static_cast<size_t>(maxLen), std::min(avail, static_cast<size_t>(65536u)));
                                const size_t len = strnlen(reinterpret_cast<const char*>(gCpu.memoryBase() + s), cap);
                                std::ostringstream sn;
                                sn << "HLE _strnlen(0x" << std::hex << s << ", " << std::dec << maxLen << ") -> " << len;
                                out += "  -> " + sn.str() + "\n";
                                gCpu.resumeFromShim(len);
                                continue;
                            }
                        }
                        if (sym.name == "_strstr") {
                            const uint64_t hay = gCpu.state().x[0];
                            const uint64_t ndl = gCpu.state().x[1];
                            if (hay != 0 && ndl != 0 && hay < gCpu.memorySize() && ndl < gCpu.memorySize()) {
                                const char* hPtr = reinterpret_cast<const char*>(gCpu.memoryBase() + hay);
                                const char* nPtr = reinterpret_cast<const char*>(gCpu.memoryBase() + ndl);
                                const size_t hAvail = std::min(gCpu.memorySize() - static_cast<size_t>(hay), static_cast<size_t>(65536u));
                                const size_t nAvail = std::min(gCpu.memorySize() - static_cast<size_t>(ndl), static_cast<size_t>(4096u));
                                const std::string hStr(hPtr, strnlen(hPtr, hAvail));
                                const std::string nStr(nPtr, strnlen(nPtr, nAvail));
                                const size_t pos = hStr.find(nStr);
                                const uint64_t ret = (pos == std::string::npos) ? 0ULL : (hay + static_cast<uint64_t>(pos));
                                std::ostringstream sn;
                                sn << "HLE _strstr(\"" << hStr.substr(0, 32) << "\", \"" << nStr.substr(0, 32)
                                   << "\") -> 0x" << std::hex << ret;
                                out += "  -> " + sn.str() + "\n";
                                gCpu.resumeFromShim(ret);
                                continue;
                            }
                        }
                        if (sym.name == "_strchr") {
                            const uint64_t s = gCpu.state().x[0];
                            const int ch = static_cast<int>(gCpu.state().x[1] & 0xFFu);
                            if (s != 0 && s < gCpu.memorySize()) {
                                const char* sPtr = reinterpret_cast<const char*>(gCpu.memoryBase() + s);
                                const size_t avail = std::min(gCpu.memorySize() - static_cast<size_t>(s), static_cast<size_t>(65536u));
                                const size_t len = strnlen(sPtr, avail);
                                uint64_t ret = 0;
                                if (ch == 0) {
                                    ret = s + static_cast<uint64_t>(len);
                                } else {
                                    const void* found = std::memchr(sPtr, ch, len);
                                    if (found != nullptr) {
                                        ret = s + static_cast<uint64_t>(static_cast<const char*>(found) - sPtr);
                                    }
                                }
                                std::ostringstream sn;
                                sn << "HLE _strchr(0x" << std::hex << s << ", 0x" << ch << ") -> 0x" << ret;
                                out += "  -> " + sn.str() + "\n";
                                gCpu.resumeFromShim(ret);
                                continue;
                            }
                        }
                        if (sym.name == "_getpid" || sym.name == "_getuid" || sym.name == "_geteuid") {
                            const uint64_t val =
                                (sym.name == "_getpid") ? static_cast<uint64_t>(::getpid())
                                : (sym.name == "_getuid") ? static_cast<uint64_t>(::getuid())
                                : static_cast<uint64_t>(::geteuid());
                            std::ostringstream sn;
                            sn << "HLE " << sym.name << "() -> " << std::dec << val;
                            out += "  -> " + sn.str() + "\n";
                            gCpu.resumeFromShim(val);
                            continue;
                        }
                        if (!inInitPhase) {
                            mainSymCounts[ordinal]++;
                            const bool isMainThr = (activeCoopIdx < 0);
                            if (sym.name == "_pthread_mach_thread_np") {
                                if (isMainThr) mainMachTidCalls++; else wkMachTidCalls++;
                            } else if (sym.name == "_pthread_cond_broadcast") {
                                if (isMainThr) mainBcastCalls++; else wkBcastCalls++;
                            } else if (sym.name == "_objc_msgSend") {
                                if (isMainThr) mainMsgSendCalls++; else wkMsgSendCalls++;
                            }
                            if (sym.name == "_pthread_create") {
                                pthreadCreateCount++;
                                if (firstPthreadFn == 0) firstPthreadFn = gCpu.state().x[2];
                            }
                            else if (sym.name == "_pthread_cond_wait" || sym.name == "_pthread_cond_timedwait" || sym.name == "_pthread_join") pthreadWaitCount++;
                            else if (sym.name == "_usleep" || sym.name == "_sleep" || sym.name == "_nanosleep" || sym.name == "_sched_yield") sleepYieldCount++;
                            else if (sym.name == "_mach_absolute_time" || sym.name == "_clock_gettime" || sym.name == "_clock_gettime_nsec_np" || sym.name == "_gettimeofday") {
                                timeQueryCount++;
                                if (isMainThr) mainGetTimeCalls++; else wkGetTimeCalls++;
                            }
                        }
                        bool extCHalted = false;
                        if (loko2k::tryHandleExtendedCFunction(hleCtx, sym.name, extCHalted)) {
                            if (extCHalted) {
                                if (!inInitPhase && activeCoopIdx >= 0) {
                                    finishActiveWorker(2, "pthread_exit");
                                    continue;
                                }
                                break;
                            }
                            if (!inInitPhase) {
                                flushCoopSyncEvents();
                                if (activeCoopIdx >= 0 && hleCtx.coopThreadExitRequested) {
                                    finishActiveWorker(2, "pthread_exit");
                                    continue;
                                }
                                if (activeCoopIdx >= 0 && hleCtx.coopYieldRequested) {
                                    hleCtx.coopYieldRequested = false;
                                    uint64_t preferTid = 0;
                                    const uint64_t mtx = hleCtx.coopWaitMutexAddr;
                                    if (mtx != 0) {
                                        auto it = hleCtx.coopMutexes.find(mtx);
                                        if (it != hleCtx.coopMutexes.end()) preferTid = it->second.ownerTid;
                                        bool abba = false;
                                        uint64_t walkTid = preferTid;
                                        for (int hop = 0; hop < 8 && walkTid != 0; ++hop) {
                                            if (walkTid == hleCtx.currentMachThreadId) { abba = true; break; }
                                            uint64_t nextTid = 0;
                                            for (const auto& pw : coopWorkers) {
                                                if (pw.machTid == walkTid && pw.state == 4 && pw.waitCondAddr == 0 && pw.waitMutexAddr != 0) {
                                                    auto wit = hleCtx.coopMutexes.find(pw.waitMutexAddr);
                                                    if (wit != hleCtx.coopMutexes.end()) nextTid = wit->second.ownerTid;
                                                    break;
                                                }
                                            }
                                            walkTid = nextTid;
                                        }
                                        if (abba) {
                                            workerMtxAbbaCount++;
                                            hleCtx.coopWaitMutexAddr = 0;
                                            if (it != hleCtx.coopMutexes.end()) {
                                                resetBrokenVCMutex(mtx, it->second.ownerTid);
                                                decOwnerHeldMutexCount(it->second.ownerTid, it->second.depth);
                                                it->second.ownerTid = 0;
                                                it->second.depth = 0;
                                                wakeWaitersOnMutex(mtx);
                                            }
                                            if (mtxContendLogCount < 6u) {
                                                mtxContendLogCount++;
                                                std::ostringstream mc;
                                                mc << "  -> HLE mtx AB-BA break (worker): mtx=0x" << std::hex << mtx
                                                   << " owner=0x" << preferTid
                                                   << " self=0x" << hleCtx.currentMachThreadId
                                                   << std::dec << "\n";
                                                out += mc.str();
                                            }
                                            continue;
                                        }
                                    }
                                    saveCurrentCoopThread();
                                    if (!trySwitchToNextWorker(preferTid, false)) {
                                        restoreMainCoopThread();
                                    }
                                    continue;
                                }
                                if (activeCoopIdx < 0 && hleCtx.coopYieldRequested) {
                                    hleCtx.coopYieldRequested = false;
                                    if (hleCtx.coopWaitMutexAddr != 0) {
                                        const uint64_t mtx = hleCtx.coopWaitMutexAddr;
                                        hleCtx.coopWaitMutexAddr = 0;
                                        uint64_t ownerTid = 0;
                                        auto it = hleCtx.coopMutexes.find(mtx);
                                        if (it != hleCtx.coopMutexes.end()) ownerTid = it->second.ownerTid;
                                        const uint64_t mainPc = gCpu.state().pc;
                                        const uint64_t mainLr = gCpu.state().x[30];
                                        bool abba = false;
                                        uint64_t walkTid = ownerTid;
                                        for (int hop = 0; hop < 8 && walkTid != 0; ++hop) {
                                            if (walkTid == hleCtx.currentMachThreadId) { abba = true; break; }
                                            uint64_t nextTid = 0;
                                            for (const auto& pw : coopWorkers) {
                                                if (pw.machTid == walkTid && pw.state == 4 && pw.waitCondAddr == 0 && pw.waitMutexAddr != 0) {
                                                    auto wit = hleCtx.coopMutexes.find(pw.waitMutexAddr);
                                                    if (wit != hleCtx.coopMutexes.end()) nextTid = wit->second.ownerTid;
                                                    break;
                                                }
                                            }
                                            walkTid = nextTid;
                                        }
                                        const bool switched = abba ? false : trySwitchToNextWorker(ownerTid);
                                        if (abba) mainMtxAbbaCount++;
                                        else if (switched) mainMtxSwitchCount++;
                                        else mainMtxBreakCount++;
                                        if (mtxContendLogCount < 8u || (!switched && mainMtxBreakCount <= 4u)) {
                                            mtxContendLogCount++;
                                            int ownerSt = -99;
                                            for (const auto& pw : coopWorkers) {
                                                if (pw.machTid == ownerTid) { ownerSt = pw.state; break; }
                                            }
                                            std::ostringstream mc;
                                            mc << "  -> HLE mtx contend (main): mtx=0x" << std::hex << mtx
                                               << " owner=0x" << ownerTid
                                               << " pc=0x" << mainPc
                                               << " lr=0x" << mainLr << std::dec
                                               << " ownerSt=" << ownerSt
                                               << " action=" << (abba ? "abba-break" : (switched ? "switch" : "break"))
                                               << (vcmainLoopActive ? " [vcmainLoop]" : "") << "\n";
                                            out += mc.str();
                                        }
                                        if (!switched) {
                                            // AB-BA cycle or owner unavailable; break deadlock cleanly and keep heldMutexCount in sync.
                                            if (it != hleCtx.coopMutexes.end()) {
                                                resetBrokenVCMutex(mtx, it->second.ownerTid);
                                                decOwnerHeldMutexCount(it->second.ownerTid, it->second.depth);
                                                it->second.ownerTid = 0;
                                                it->second.depth = 0;
                                                wakeWaitersOnMutex(mtx);
                                            }
                                            stepsSinceMainYield = 0;
                                            timeQueriesAtLastYield = timeQueryCount;
                                        }
                                        continue;
                                    }
                                    if (mainHeadLogged >= 220 && workerStepsTotal < kWorkerTotalCap) {
                                        if (!trySwitchToNextWorker()) {
                                            if (hleCtx.coopCondRelockMutexAddr != 0) {
                                                auto& ms = hleCtx.coopMutexes[hleCtx.coopCondRelockMutexAddr];
                                                if (ms.ownerTid == 0 || ms.ownerTid == 0x102ULL) {
                                                    ms.ownerTid = 0x102ULL;
                                                    ms.depth++;
                                                    hleCtx.currentHeldMutexCount++;
                                                } else {
                                                    mainSaved.relockMutexAddr = hleCtx.coopCondRelockMutexAddr;
                                                }
                                                hleCtx.coopCondRelockMutexAddr = 0;
                                            }
                                            stepsSinceMainYield = 0;
                                            timeQueriesAtLastYield = timeQueryCount;
                                        }
                                    } else if (hleCtx.coopCondRelockMutexAddr != 0) {
                                        auto& ms = hleCtx.coopMutexes[hleCtx.coopCondRelockMutexAddr];
                                        ms.ownerTid = 0x102ULL;
                                        ms.depth++;
                                        hleCtx.currentHeldMutexCount++;
                                        hleCtx.coopCondRelockMutexAddr = 0;
                                    }
                                    continue;
                                }
                            }
                            continue;
                        }
                        if (gRuntime.handleMinimalObjcShim(sym.name, gCpu.state().x[0], shimRet, shimNote)) {
                            if (sym.name == "_objc_autoreleasePoolPush") {
                                autopoolPushCount++;
                                if (autopoolPushCount <= 16u) {
                                    out += "  -> " + shimNote + "\n";
                                } else if (autopoolPushCount == 17u) {
                                    out += "  -> (further _objc_autoreleasePoolPush logs suppressed)\n";
                                }
                            } else if (sym.name == "_objc_autoreleasePoolPop") {
                                autopoolPopCount++;
                                if (autopoolPopCount <= 16u) {
                                    out += "  -> " + shimNote + "\n";
                                } else if (autopoolPopCount == 17u) {
                                    out += "  -> (further _objc_autoreleasePoolPop logs suppressed)\n";
                                }
                            } else if (sym.name == "_objc_release") {
                                objcReleaseLogCount++;
                                if (objcReleaseLogCount <= 12u) {
                                    out += "  -> " + shimNote + "\n";
                                } else if (objcReleaseLogCount == 13u) {
                                    out += "  -> (further _objc_release logs suppressed)\n";
                                }
                            } else if (sym.name.rfind("_objc_retain", 0) == 0 ||
                                       sym.name.rfind("_objc_autorelease", 0) == 0 ||
                                       sym.name.rfind("_objc_claimAutoreleased", 0) == 0 ||
                                       sym.name.rfind("_objc_unsafeClaim", 0) == 0) {
                                objcRetainLogCount++;
                                if (objcRetainLogCount <= 12u) {
                                    out += "  -> " + shimNote + "\n";
                                } else if (objcRetainLogCount == 13u) {
                                    out += "  -> (further _objc_retain/_objc_autorelease logs suppressed)\n";
                                }
                            } else {
                                out += "  -> " + shimNote + "\n";
                            }
                            gCpu.resumeFromShim(shimRet);
                            continue;
                        }
                        if (sym.name == "_objc_alloc" ||
                            sym.name == "_objc_allocWithZone" ||
                            sym.name == "_objc_alloc_init" ||
                            sym.name == "_objc_opt_new") {
                            const uint64_t clsPtr = gCpu.state().x[0];
                            uint64_t guestClsPtr = 0;
                            const std::string clsName = resolveClassNameForAlloc(
                                img, gCpu.memoryBase(), gCpu.memorySize(), clsPtr, guestClsPtr
                            );
                            if (!clsName.empty()) {
                                const bool wantsInit = (sym.name == "_objc_alloc_init" || sym.name == "_objc_opt_new");
                                const bool guestOverridesInit = wantsInit && guestClsPtr != 0 &&
                                    findObjcClassMethodImp(gCpu.memoryBase(), gCpu.memorySize(), guestClsPtr, "init") != 0;
                                if (!guestOverridesInit) {
                                    const uint64_t instHandle = gRuntime.createObjectInstance(clsName, guestClsPtr);
                                    const bool isPool = (clsName == "NSAutoreleasePool");
                                    const bool isMtlDesc = (clsName.rfind("MTL", 0) == 0 &&
                                                            clsName.find("Descriptor") != std::string::npos);
                                    if (isPool) nsAutoPoolAllocCount++;
                                    if (isMtlDesc) mtlDescAllocLogCount++;
                                    if (isPool) {
                                        if (nsAutoPoolAllocCount <= 8u) {
                                            std::ostringstream an;
                                            an << "HLE " << sym.name << "(" << clsName << ") -> Instance(" << clsName
                                               << ") handle=0x" << std::hex << instHandle;
                                            out += "  -> " + an.str() + "\n";
                                        } else if (nsAutoPoolAllocCount == 9u) {
                                            out += "  -> (further NSAutoreleasePool alloc/init logs suppressed)\n";
                                        }
                                    } else if (isMtlDesc) {
                                        if (mtlDescAllocLogCount <= 6u) {
                                            std::ostringstream an;
                                            an << "HLE " << sym.name << "(" << clsName << ") -> Instance(" << clsName
                                               << ") handle=0x" << std::hex << instHandle;
                                            out += "  -> " + an.str() + "\n";
                                        } else if (mtlDescAllocLogCount == 7u) {
                                            out += "  -> (further MTL*Descriptor alloc/init logs suppressed)\n";
                                        }
                                    } else {
                                        std::ostringstream an;
                                        an << "HLE " << sym.name << "(" << clsName << ") -> Instance(" << clsName
                                           << ") handle=0x" << std::hex << instHandle;
                                        out += "  -> " + an.str() + "\n";
                                    }
                                    gCpu.resumeFromShim(instHandle);
                                    continue;
                                }
                            }
                        }
                        if (sym.name == "_objc_storeStrong") {
                            const uint64_t loc = gCpu.state().x[0];
                            const uint64_t val = gCpu.state().x[1];
                            if (loc != 0 && loc <= gCpu.memorySize() && gCpu.memorySize() - loc >= 8) {
                                std::memcpy(gCpu.memoryBase() + loc, &val, 8);
                                std::ostringstream sn;
                                sn << "HLE _objc_storeStrong(*0x" << std::hex << loc << " = 0x" << val
                                   << " [" << describeObjcReceiver(img, gCpu.memoryBase(), gCpu.memorySize(), val) << "])";
                                out += "  -> " + sn.str() + "\n";
                                gCpu.resumeFromShim(0);
                                continue;
                            }
                        }
                        if (sym.name == "_objc_setProperty" ||
                            sym.name == "_objc_setProperty_atomic" ||
                            sym.name == "_objc_setProperty_nonatomic" ||
                            sym.name == "_objc_setProperty_nonatomic_copy" ||
                            sym.name == "_objc_setProperty_atomic_copy") {
                            const uint64_t selfPtr = gCpu.state().x[0];
                            const uint64_t newVal = gCpu.state().x[2];
                            const int64_t off = static_cast<int64_t>(gCpu.state().x[3]);
                            if (selfPtr != 0 && off >= 0 && off < 0x100000 &&
                                selfPtr <= gCpu.memorySize() &&
                                gCpu.memorySize() - selfPtr >= static_cast<uint64_t>(off) + 8ULL) {
                                const uint64_t addr = selfPtr + static_cast<uint64_t>(off);
                                std::memcpy(gCpu.memoryBase() + addr, &newVal, 8);
                                std::ostringstream pn;
                                pn << "HLE " << sym.name << "(*(0x" << std::hex << selfPtr
                                   << " + 0x" << off << ") = 0x" << newVal
                                   << " [" << describeObjcReceiver(img, gCpu.memoryBase(), gCpu.memorySize(), newVal) << "])";
                                out += "  -> " + pn.str() + "\n";
                                gCpu.resumeFromShim(0);
                                continue;
                            }
                        }
                        if (sym.name == "_objc_getProperty") {
                            const uint64_t selfPtr = gCpu.state().x[0];
                            const int64_t off = static_cast<int64_t>(gCpu.state().x[2]);
                            if (selfPtr != 0 && off >= 0 && off < 0x100000 &&
                                selfPtr <= gCpu.memorySize() &&
                                gCpu.memorySize() - selfPtr >= static_cast<uint64_t>(off) + 8ULL) {
                                const uint64_t addr = selfPtr + static_cast<uint64_t>(off);
                                uint64_t val = 0;
                                std::memcpy(&val, gCpu.memoryBase() + addr, 8);
                                if (displayLinkTickCount < 3) {
                                    std::ostringstream pn;
                                    pn << "HLE _objc_getProperty(*(0x" << std::hex << selfPtr
                                       << " + 0x" << off << ")) -> 0x" << val
                                       << " [" << describeObjcReceiver(img, gCpu.memoryBase(), gCpu.memorySize(), val) << "]";
                                    out += "  -> " + pn.str() + "\n";
                                }
                                gCpu.resumeFromShim(val);
                                continue;
                            }
                        }
                        if (sym.name == "_objc_copyStruct") {
                            const uint64_t dst = gCpu.state().x[0];
                            const uint64_t src = gCpu.state().x[1];
                            const uint64_t sz = gCpu.state().x[2];
                            if (dst != 0 && src != 0 && sz > 0 && sz <= 1024 &&
                                dst <= gCpu.memorySize() && gCpu.memorySize() - dst >= sz &&
                                src <= gCpu.memorySize() && gCpu.memorySize() - src >= sz) {
                                std::memmove(gCpu.memoryBase() + dst, gCpu.memoryBase() + src, static_cast<size_t>(sz));
                                std::ostringstream pn;
                                pn << "HLE _objc_copyStruct(dst=0x" << std::hex << dst
                                   << ", src=0x" << src << ", size=" << std::dec << sz << ")";
                                out += "  -> " + pn.str() + "\n";
                                gCpu.resumeFromShim(0);
                                continue;
                            }
                        }
                        if (sym.name == "_objc_initWeak") {
                            const uint64_t loc = gCpu.state().x[0];
                            const uint64_t val = gCpu.state().x[1];
                            if (loc != 0 && loc + 8 <= gCpu.memorySize()) {
                                std::memcpy(gCpu.memoryBase() + loc, &val, 8);
                                std::ostringstream sn;
                                sn << "HLE _objc_initWeak(*0x" << std::hex << loc << " = 0x" << val << ")";
                                out += "  -> " + sn.str() + "\n";
                                gCpu.resumeFromShim(val);
                                continue;
                            }
                        }
                        if (sym.name == "_objc_loadWeakRetained") {
                            const uint64_t loc = gCpu.state().x[0];
                            if (loc != 0 && loc + 8 <= gCpu.memorySize()) {
                                uint64_t val = 0;
                                std::memcpy(&val, gCpu.memoryBase() + loc, 8);
                                std::ostringstream sn;
                                sn << "HLE _objc_loadWeakRetained(*0x" << std::hex << loc << ") -> 0x" << val;
                                out += "  -> " + sn.str() + "\n";
                                gCpu.resumeFromShim(val);
                                continue;
                            }
                        }
                        if (sym.name == "_objc_destroyWeak") {
                            const uint64_t loc = gCpu.state().x[0];
                            if (loc != 0 && loc + 8 <= gCpu.memorySize()) {
                                const uint64_t zero = 0;
                                std::memcpy(gCpu.memoryBase() + loc, &zero, 8);
                                std::ostringstream sn;
                                sn << "HLE _objc_destroyWeak(*0x" << std::hex << loc << ")";
                                out += "  -> " + sn.str() + "\n";
                                gCpu.resumeFromShim(0);
                                continue;
                            }
                        }
                        if (sym.name == "_objc_opt_class") {
                            const uint64_t obj = gCpu.state().x[0];
                            if (obj == 0) {
                                out += "  -> HLE _objc_opt_class(nil) -> nil\n";
                                gCpu.resumeFromShim(0);
                                continue;
                            }
                            std::string instCls;
                            uint64_t instClsPtr = 0;
                            if (gRuntime.lookupObjectInstance(obj, instCls, instClsPtr) && instClsPtr != 0) {
                                std::ostringstream sn;
                                sn << "HLE _objc_opt_class(" << instCls << ") -> Class(" << instCls
                                   << ") @ 0x" << std::hex << instClsPtr;
                                out += "  -> " + sn.str() + "\n";
                                gCpu.resumeFromShim(instClsPtr);
                                continue;
                            }
                            if (!readGuestClassName(gCpu.memoryBase(), gCpu.memorySize(), obj).empty()) {
                                std::ostringstream sn;
                                sn << "HLE _objc_opt_class(Class) -> 0x" << std::hex << obj;
                                out += "  -> " + sn.str() + "\n";
                                gCpu.resumeFromShim(obj);
                                continue;
                            }
                        }
                        if (sym.name == "_NSStringFromClass") {
                            const uint64_t clsPtr = gCpu.state().x[0];
                            const std::string clsName = readGuestClassName(gCpu.memoryBase(), gCpu.memorySize(), clsPtr);
                            if (!clsName.empty()) {
                                lastInspectedClassPtr = clsPtr;
                                const uint64_t strHandle = gRuntime.createStringObject(clsName);
                                std::ostringstream sn;
                                sn << "HLE _NSStringFromClass(" << clsName << ") -> NSString handle=0x"
                                   << std::hex << strHandle;
                                out += "  -> " + sn.str() + "\n";
                                gCpu.resumeFromShim(strHandle);
                                continue;
                            }
                        }
                        if (sym.name == "_objc_opt_self" || sym.name == "_objc_retainBlock") {
                            gCpu.resumeFromShim(gCpu.state().x[0]);
                            continue;
                        }
                        if (sym.name == "_objc_enumerationMutation") {
                            gCpu.resumeFromShim(0);
                            continue;
                        }
                        if (sym.name == "_objc_opt_isKindOfClass") {
                            const uint64_t obj = gCpu.state().x[0];
                            const uint64_t targetCls = gCpu.state().x[1];
                            uint64_t res = 0;
                            if (obj != 0 && targetCls != 0) {
                                std::string instCls;
                                uint64_t instClsPtr = 0;
                                if (gRuntime.lookupObjectInstance(obj, instCls, instClsPtr)) {
                                    uint64_t cur = instClsPtr;
                                    for (int d = 0; d < 8 && cur != 0; ++d) {
                                        if (cur == targetCls) { res = 1ULL; break; }
                                        if ((cur & (1ULL << 63)) != 0 || cur + 16 > gCpu.memorySize()) break;
                                        uint64_t superCls = 0;
                                        std::memcpy(&superCls, gCpu.memoryBase() + cur + 8, 8);
                                        if (superCls == cur) break;
                                        cur = superCls;
                                    }
                                    if (res == 0) {
                                        std::string tgtSym;
                                        const std::string tgtName = resolveChainedImportName(img, targetCls, tgtSym)
                                            ? stripObjcClassPrefix(tgtSym)
                                            : readGuestClassName(gCpu.memoryBase(), gCpu.memorySize(), targetCls);
                                        if (!tgtName.empty() && tgtName == instCls) res = 1ULL;
                                    }
                                }
                            }
                            std::ostringstream kn;
                            kn << "HLE _objc_opt_isKindOfClass() -> " << (res ? "YES" : "NO");
                            out += "  -> " + kn.str() + "\n";
                            gCpu.resumeFromShim(res);
                            continue;
                        }
                        if (sym.name == "_objc_opt_respondsToSelector") {
                            const uint64_t obj = gCpu.state().x[0];
                            const std::string querySel =
                                readGuestCString(gCpu.memoryBase(), gCpu.memorySize(), gCpu.state().x[1], 128);
                            bool hasResp = false;
                            if (obj != 0 && !querySel.empty()) {
                                std::string sVal;
                                std::string instCls;
                                uint64_t instClsPtr = 0;
                                if (readAnyStringObject(img, gCpu.memoryBase(), gCpu.memorySize(), obj, sVal)) {
                                    hasResp = isHleInstanceSelectorImplemented("NSString", true, querySel);
                                } else if (gRuntime.lookupObjectInstance(obj, instCls, instClsPtr)) {
                                    hasResp = (instClsPtr != 0 &&
                                        findObjcHierarchyMethodImp(gCpu.memoryBase(), gCpu.memorySize(), instClsPtr, querySel) != 0) ||
                                        isHleInstanceSelectorImplemented(instCls, false, querySel);
                                } else {
                                    std::string bindSym;
                                    const std::string bindCls =
                                        resolveChainedImportName(img, obj, bindSym) ? stripObjcClassPrefix(bindSym) : "";
                                    if (!bindCls.empty()) {
                                        hasResp = isHleClassSelectorImplemented(bindCls, querySel);
                                    }
                                }
                            }
                            out += "  -> HLE _objc_opt_respondsToSelector(\"" + querySel + "\") -> " +
                                   (hasResp ? "YES" : "NO") + "\n";
                            gCpu.resumeFromShim(hasResp ? 1ULL : 0ULL);
                            continue;
                        }
                        } // if (!isHotObjcMsgSend)
                        if (isHotObjcMsgSend ||
                            sym.name == "_objc_msgSend" ||
                            sym.name == "_objc_msgSendSuper" ||
                            sym.name == "_objc_msgSendSuper2") {
                            const uint64_t rx = gCpu.state().x[0];
                            const uint64_t sel = gCpu.state().x[1];
                            const std::string selStr = readGuestCString(gCpu.memoryBase(), gCpu.memorySize(), sel, 128);
                            if (!inInitPhase && !selStr.empty()) {
                                auto oit = hleCtx.objcSelCounts.find(selStr);
                                if (oit != hleCtx.objcSelCounts.end()) {
                                    oit->second++;
                                } else if (hleCtx.objcSelCounts.size() < 128u) {
                                    hleCtx.objcSelCounts.emplace(selStr, 1u);
                                }
                            }
                            const bool isSuper = !isHotObjcMsgSend &&
                                (sym.name == "_objc_msgSendSuper" || sym.name == "_objc_msgSendSuper2");
                            if (!isSuper && rx == 0) {
                                // Real libobjc.A.dylib ARM64 ABI: messaging nil is a no-op returning 0 / 0.0
                                nilMsgSendCount++;
                                if (nilMsgSendCount <= 25) {
                                    out += "  -> HLE objc_msgSend([nil " +
                                           (selStr.empty() ? "<sel>" : selStr) + "]) -> 0 (Obj-C nil no-op)\n";
                                }
                                gCpu.resumeFromShim(0);
                                gCpu.setDoubleReg(0, 0.0);
                                gCpu.setDoubleReg(1, 0.0);
                                gCpu.setDoubleReg(2, 0.0);
                                gCpu.setDoubleReg(3, 0.0);
                                continue;
                            }
                            if (isSuper && rx != 0 && rx <= gCpu.memorySize() && gCpu.memorySize() - rx >= 16) {
                                uint64_t realRx = 0;
                                std::memcpy(&realRx, gCpu.memoryBase() + rx, 8);
                                if (realRx == 0) {
                                    nilMsgSendCount++;
                                    gCpu.resumeFromShim(0);
                                    gCpu.setDoubleReg(0, 0.0);
                                    gCpu.setDoubleReg(1, 0.0);
                                    gCpu.setDoubleReg(2, 0.0);
                                    gCpu.setDoubleReg(3, 0.0);
                                    continue;
                                }
                                const std::string realDesc = describeObjcReceiver(img, gCpu.memoryBase(), gCpu.memorySize(), realRx);
                                if (selStr == "initWithFrame:") {
                                    const double x = gCpu.getDoubleReg(0);
                                    const double y = gCpu.getDoubleReg(1);
                                    const double w = gCpu.getDoubleReg(2);
                                    const double h = gCpu.getDoubleReg(3);
                                    gRuntime.setWindowFrame(realRx, x, y, w, h);
                                    std::ostringstream sn;
                                    sn << "HLE " << sym.name << "([super(" << realDesc << ") initWithFrame:{{"
                                       << x << ", " << y << "}, {" << w << ", " << h << "}}]) -> 0x" << std::hex << realRx;
                                    out += "  -> " + sn.str() + "\n";
                                    gCpu.resumeFromShim(realRx);
                                    continue;
                                }
                                if (selStr == "init" || selStr == "self" ||
                                    selStr == "initWithNibName:bundle:" ||
                                    selStr == "initWithCoder:" ||
                                    selStr == "initWithStyle:" ||
                                    selStr == "initWithContentRect:" ||
                                    selStr == "initWithActivityIndicatorStyle:") {
                                    std::ostringstream sn;
                                    sn << "HLE " << sym.name << "([super(" << realDesc << ") " << selStr
                                       << "]) -> 0x" << std::hex << realRx;
                                    out += "  -> " + sn.str() + "\n";
                                    gCpu.resumeFromShim(realRx);
                                    continue;
                                }
                                if (selStr == "viewDidLoad" || selStr == "viewWillAppear:" ||
                                    selStr == "viewDidAppear:" || selStr == "viewWillDisappear:" ||
                                    selStr == "viewDidDisappear:" || selStr == "viewWillLayoutSubviews" ||
                                    selStr == "viewDidLayoutSubviews" || selStr == "didReceiveMemoryWarning" ||
                                    selStr == "layoutSubviews" || selStr == "awakeFromNib" ||
                                    selStr == "dealloc" || selStr == "didMoveToWindow" ||
                                    selStr == "didMoveToSuperview" || selStr == "setNeedsLayout" ||
                                    selStr == "setNeedsDisplay" || selStr == "loadView" ||
                                    selStr == "touchesBegan:withEvent:" || selStr == "touchesMoved:withEvent:" ||
                                    selStr == "touchesEnded:withEvent:" || selStr == "touchesCancelled:withEvent:" ||
                                    selStr == "setNeedsStatusBarAppearanceUpdate" ||
                                    selStr == "setNeedsUpdateOfHomeIndicatorAutoHidden" ||
                                    selStr == "setNeedsUpdateOfScreenEdgesDeferringSystemGestures") {
                                    out += "  -> HLE " + sym.name + "([super(" + realDesc + ") " + selStr + "]) -> 0\n";
                                    gCpu.resumeFromShim(0);
                                    continue;
                                }
                                if (selStr == "setFrame:" || selStr == "setBounds:") {
                                    gRuntime.setWindowFrame(
                                        realRx,
                                        gCpu.getDoubleReg(0),
                                        gCpu.getDoubleReg(1),
                                        gCpu.getDoubleReg(2),
                                        gCpu.getDoubleReg(3)
                                    );
                                    out += "  -> HLE " + sym.name + "([super(" + realDesc + ") " + selStr + "])\n";
                                    gCpu.resumeFromShim(0);
                                    continue;
                                }
                            }
                            std::string cachedInstCls;
                            uint64_t cachedInstClsPtr = 0;
                            const bool cachedHasInst = gRuntime.lookupObjectInstance(rx, cachedInstCls, cachedInstClsPtr);
                            const bool isSilentHotSel =
                                (selStr == "objectAtIndexedSubscript:" || selStr == "colorAttachments" ||
                                 selStr == "depthAttachment" || selStr == "stencilAttachment" ||
                                 selStr == "setTexture:" || selStr == "commandBuffer" ||
                                 selStr == "commit" || selStr == "presentDrawable:afterMinimumDuration:");
                            static const std::string kEmptyRxDesc;
                            if (cachedHasInst && cachedInstClsPtr == 0 && isSilentHotSel &&
                                cachedInstCls.rfind("MTL", 0) == 0) {
                                if (loko2k::tryHandleExtendedObjcMsgSend(
                                        hleCtx, rx, kEmptyRxDesc, kEmptyRxDesc, cachedInstCls, selStr)) {
                                    continue;
                                }
                            }
                            bool rxDescComputed = false;
                            std::string rxDescCache;
                            auto getRxDesc = [&]() -> const std::string& {
                                if (!rxDescComputed) {
                                    rxDescCache = describeObjcReceiver(img, gCpu.memoryBase(), gCpu.memorySize(), rx);
                                    rxDescComputed = true;
                                }
                                return rxDescCache;
                            };
                            if (selStr == "class" || selStr == "self" || selStr == "retain" ||
                                selStr == "autorelease" || selStr == "release") {
                                if (gRuntime.handleMinimalMsgSend(rx, selStr, getRxDesc(), shimRet, shimNote)) {
                                    if (!readGuestClassName(gCpu.memoryBase(), gCpu.memorySize(), rx).empty()) {
                                        lastInspectedClassPtr = rx;
                                    }
                                    out += "  -> " + shimNote + "\n";
                                    gCpu.resumeFromShim(shimRet);
                                    continue;
                                }
                            }
                            if (selStr == "respondsToSelector:" || selStr == "instancesRespondToSelector:") {
                                const uint64_t querySelPtr = gCpu.state().x[2];
                                const std::string querySel =
                                    readGuestCString(gCpu.memoryBase(), gCpu.memorySize(), querySelPtr, 128);
                                std::string sVal;
                                std::string instCls;
                                uint64_t instClsPtr = 0;
                                bool hasResp = false;
                                std::string reason = "missing";
                                if (querySel.empty()) {
                                    reason = "empty_sel";
                                } else if (selStr == "respondsToSelector:" && gRuntime.lookupStringObject(rx, sVal)) {
                                    hasResp = isHleInstanceSelectorImplemented("NSString", true, querySel);
                                    reason = hasResp ? "HLE_NSString" : "missing";
                                } else if (selStr == "respondsToSelector:" &&
                                           gRuntime.lookupObjectInstance(rx, instCls, instClsPtr)) {
                                    if (instClsPtr != 0 &&
                                        findObjcHierarchyMethodImp(gCpu.memoryBase(), gCpu.memorySize(), instClsPtr, querySel) != 0) {
                                        hasResp = true;
                                        reason = "guest_method";
                                    } else if (isHleInstanceSelectorImplemented(instCls, false, querySel)) {
                                        hasResp = true;
                                        reason = "HLE_" + instCls;
                                    }
                                } else {
                                    std::string bindSym;
                                    std::string bindCls =
                                        resolveChainedImportName(img, rx, bindSym) ? stripObjcClassPrefix(bindSym) : "";
                                    if (bindCls.empty()) gRuntime.lookupHleClass(rx, bindCls);
                                    const std::string directCls =
                                        readGuestClassName(gCpu.memoryBase(), gCpu.memorySize(), rx);
                                    if (!directCls.empty()) {
                                        if (selStr == "instancesRespondToSelector:") {
                                            if (findObjcHierarchyMethodImp(gCpu.memoryBase(), gCpu.memorySize(), rx, querySel) != 0) {
                                                hasResp = true;
                                                reason = "guest_inst_method";
                                            } else if (isHleInstanceSelectorImplemented(directCls, false, querySel)) {
                                                hasResp = true;
                                                reason = "HLE_inst_" + directCls;
                                            }
                                        } else {
                                            uint64_t metaCls = 0;
                                            if (rx + 8 <= gCpu.memorySize()) {
                                                std::memcpy(&metaCls, gCpu.memoryBase() + rx, 8);
                                            }
                                            if (metaCls != 0 &&
                                                findObjcHierarchyMethodImp(gCpu.memoryBase(), gCpu.memorySize(), metaCls, querySel) != 0) {
                                                hasResp = true;
                                                reason = "guest_cls_method";
                                            } else if (isHleClassSelectorImplemented(directCls, querySel)) {
                                                hasResp = true;
                                                reason = "HLE_cls_" + directCls;
                                            }
                                        }
                                    } else if (!bindCls.empty()) {
                                        if (selStr == "instancesRespondToSelector:") {
                                            hasResp = isHleInstanceSelectorImplemented(bindCls, bindCls == "NSString", querySel);
                                            reason = hasResp ? ("HLE_inst_" + bindCls) : "missing";
                                        } else {
                                            hasResp = isHleClassSelectorImplemented(bindCls, querySel);
                                            reason = hasResp ? ("HLE_cls_" + bindCls) : "missing";
                                        }
                                    } else {
                                        reason = "unknown_rx";
                                    }
                                }
                                std::ostringstream rn;
                                rn << "HLE objc_msgSend([" << getRxDesc() << " " << selStr
                                   << "\"" << (querySel.empty() ? "<unreadable>" : querySel)
                                   << "\"]) -> " << (hasResp ? "YES" : "NO")
                                   << " (" << reason << ")";
                                out += "  -> " + rn.str() + "\n";
                                gCpu.resumeFromShim(hasResp ? 1ULL : 0ULL);
                                continue;
                            }
                            if (selStr == "alloc" || selStr == "allocWithZone:") {
                                uint64_t guestClsPtr = 0;
                                const std::string clsName = resolveClassNameForAlloc(
                                    img, gCpu.memoryBase(), gCpu.memorySize(), rx, guestClsPtr
                                );
                                if (!clsName.empty()) {
                                    const uint64_t instHandle = gRuntime.createObjectInstance(clsName, guestClsPtr);
                                    std::ostringstream an;
                                    an << "HLE objc_msgSend([" << getRxDesc() << " " << selStr
                                       << "]) -> Instance(" << clsName << ") handle=0x" << std::hex << instHandle;
                                    out += "  -> " + an.str() + "\n";
                                    gCpu.resumeFromShim(instHandle);
                                    continue;
                                }
                            }
                            if (selStr == "init") {
                                if (cachedHasInst) {
                                    const bool hasCustomInit = (cachedInstClsPtr != 0) &&
                                        (findObjcClassMethodImp(gCpu.memoryBase(), gCpu.memorySize(), cachedInstClsPtr, "init") != 0);
                                    if (!hasCustomInit) {
                                        const bool isMtlDesc = (cachedInstCls.rfind("MTL", 0) == 0 &&
                                                                cachedInstCls.find("Descriptor") != std::string::npos);
                                        if ((cachedInstCls != "NSAutoreleasePool" || nsAutoPoolAllocCount <= 8u) &&
                                            (!isMtlDesc || mtlDescAllocLogCount <= 6u)) {
                                            std::ostringstream in;
                                            in << "HLE objc_msgSend([" << getRxDesc() << " init]) -> 0x" << std::hex << rx;
                                            out += "  -> " + in.str() + "\n";
                                        }
                                        gCpu.resumeFromShim(rx);
                                        continue;
                                    }
                                }
                            }
                            // Clean-room UIKit: UIScreen (backed by real Android DisplayMetrics)
                            std::string rxBindSym;
                            std::string rxBindCls =
                                resolveChainedImportName(img, rx, rxBindSym) ? stripObjcClassPrefix(rxBindSym) : "";
                            if (rxBindCls.empty()) gRuntime.lookupHleClass(rx, rxBindCls);
                            if (rxBindCls == "UIScreen" && selStr == "mainScreen") {
                                const uint64_t scrHandle = gRuntime.getOrCreateMainScreen();
                                std::ostringstream sn;
                                sn << "HLE objc_msgSend([UIScreen mainScreen]) -> Instance(UIScreen) handle=0x"
                                   << std::hex << scrHandle;
                                out += "  -> " + sn.str() + "\n";
                                gCpu.resumeFromShim(scrHandle);
                                continue;
                            }
                            if (rxBindCls == "UIColor" &&
                                (selStr == "clearColor" || selStr == "blackColor" || selStr == "whiteColor")) {
                                const uint64_t colHandle = gRuntime.createObjectInstance("UIColor", 0);
                                std::ostringstream cn;
                                cn << "HLE objc_msgSend([UIColor " << selStr << "]) -> Instance(UIColor) handle=0x"
                                   << std::hex << colHandle;
                                out += "  -> " + cn.str() + "\n";
                                gCpu.resumeFromShim(colHandle);
                                continue;
                            }
                            if (rxBindCls == "NSString") {
                                if (selStr == "stringWithCString:encoding:" || selStr == "stringWithUTF8String:") {
                                    const uint64_t cPtr = gCpu.state().x[2];
                                    const std::string val = readGuestCString(gCpu.memoryBase(), gCpu.memorySize(), cPtr, 4096);
                                    const uint64_t strHandle = gRuntime.createStringObject(val);
                                    std::ostringstream sn;
                                    sn << "HLE objc_msgSend([NSString " << selStr << " \"" << val
                                       << "\"]) -> NSString handle=0x" << std::hex << strHandle;
                                    out += "  -> " + sn.str() + "\n";
                                    gCpu.resumeFromShim(strHandle);
                                    continue;
                                }
                                if (selStr == "stringWithString:") {
                                    std::string val;
                                    readAnyStringObject(img, gCpu.memoryBase(), gCpu.memorySize(), gCpu.state().x[2], val);
                                    const uint64_t strHandle = gRuntime.createStringObject(val);
                                    std::ostringstream sn;
                                    sn << "HLE objc_msgSend([NSString stringWithString:\"" << val
                                       << "\"]) -> NSString handle=0x" << std::hex << strHandle;
                                    out += "  -> " + sn.str() + "\n";
                                    gCpu.resumeFromShim(strHandle);
                                    continue;
                                }
                                if (selStr == "string") {
                                    const uint64_t strHandle = gRuntime.createStringObject("");
                                    out += "  -> HLE objc_msgSend([NSString string]) -> \"\"\n";
                                    gCpu.resumeFromShim(strHandle);
                                    continue;
                                }
                            }
                            {
                                std::string sVal;
                                if (readAnyStringObject(img, gCpu.memoryBase(), gCpu.memorySize(), rx, sVal)) {
                                    if (selStr == "UTF8String" || selStr == "cStringUsingEncoding:" ||
                                        selStr == "fileSystemRepresentation") {
                                        const size_t need = sVal.size() + 1u;
                                        const uint64_t step = (static_cast<uint64_t>(need) + 15ULL) & ~15ULL;
                                        if (nextCStringAddr <= cStringArenaEnd &&
                                            cStringArenaEnd - nextCStringAddr >= step &&
                                            nextCStringAddr <= gCpu.memorySize() &&
                                            gCpu.memorySize() - nextCStringAddr >= need) {
                                            const uint64_t outPtr = nextCStringAddr;
                                            std::memcpy(gCpu.memoryBase() + outPtr, sVal.c_str(), need);
                                            nextCStringAddr += step;
                                            std::ostringstream sn;
                                            sn << "HLE objc_msgSend([NSString(\"" << sVal << "\") " << selStr
                                               << "]) -> 0x" << std::hex << outPtr;
                                            out += "  -> " + sn.str() + "\n";
                                            gCpu.resumeFromShim(outPtr);
                                            continue;
                                        }
                                    }
                                    if (selStr == "getCString:maxLength:encoding:" ||
                                        selStr == "getFileSystemRepresentation:maxLength:") {
                                        const uint64_t dst = gCpu.state().x[2];
                                        const uint64_t maxLen = gCpu.state().x[3];
                                        const size_t need = sVal.size() + 1u;
                                        const size_t memSz = gCpu.memorySize();
                                        const bool ok = (dst != 0 && maxLen >= need &&
                                            dst <= memSz && (memSz - dst) >= need);
                                        if (ok) {
                                            std::memcpy(gCpu.memoryBase() + dst, sVal.c_str(), need);
                                        }
                                        out += "  -> HLE [NSString(\"" + sVal + "\") " + selStr +
                                            "] -> " + (ok ? "YES" : "NO") + "\n";
                                        gCpu.resumeFromShim(ok ? 1ULL : 0ULL);
                                        continue;
                                    }
                                    if (selStr == "stringByAppendingPathComponent:") {
                                        std::string comp;
                                        readAnyStringObject(img, gCpu.memoryBase(), gCpu.memorySize(), gCpu.state().x[2], comp);
                                        std::string joined = sVal;
                                        if (!joined.empty() && joined.back() != '/' && !comp.empty() && comp.front() != '/') {
                                            joined.push_back('/');
                                        } else if (!joined.empty() && joined.back() == '/' && !comp.empty() && comp.front() == '/') {
                                            comp.erase(0, 1);
                                        }
                                        joined += comp;
                                        const uint64_t retH = gRuntime.createStringObject(joined);
                                        out += "  -> HLE [NSString stringByAppendingPathComponent:\"" + comp +
                                            "\"] -> \"" + joined + "\"\n";
                                        gCpu.resumeFromShim(retH);
                                        continue;
                                    }
                                    if (selStr == "stringByAppendingPathExtension:") {
                                        std::string ext;
                                        readAnyStringObject(img, gCpu.memoryBase(), gCpu.memorySize(), gCpu.state().x[2], ext);
                                        const std::string joined = ext.empty() ? sVal : (sVal + "." + ext);
                                        gCpu.resumeFromShim(gRuntime.createStringObject(joined));
                                        continue;
                                    }
                                    if (selStr == "stringByAppendingString:") {
                                        std::string suffix;
                                        readAnyStringObject(img, gCpu.memoryBase(), gCpu.memorySize(), gCpu.state().x[2], suffix);
                                        gCpu.resumeFromShim(gRuntime.createStringObject(sVal + suffix));
                                        continue;
                                    }
                                    if (selStr == "stringByDeletingLastPathComponent") {
                                        std::string t = sVal;
                                        while (t.size() > 1 && t.back() == '/') t.pop_back();
                                        const size_t sl = t.find_last_of('/');
                                        const std::string parent = (sl == std::string::npos) ? "" : (sl == 0 ? "/" : t.substr(0, sl));
                                        gCpu.resumeFromShim(gRuntime.createStringObject(parent));
                                        continue;
                                    }
                                    if (selStr == "stringByDeletingPathExtension") {
                                        std::string t = sVal;
                                        while (t.size() > 1 && t.back() == '/') t.pop_back();
                                        const size_t sl = t.find_last_of('/');
                                        const size_t dot = t.find_last_of('.');
                                        const size_t baseStart = (sl == std::string::npos) ? 0 : (sl + 1);
                                        const std::string stem = (dot != std::string::npos && dot > baseStart)
                                            ? t.substr(0, dot) : t;
                                        gCpu.resumeFromShim(gRuntime.createStringObject(stem));
                                        continue;
                                    }
                                    if (selStr == "lastPathComponent") {
                                        std::string t = sVal;
                                        while (t.size() > 1 && t.back() == '/') t.pop_back();
                                        const size_t sl = t.find_last_of('/');
                                        gCpu.resumeFromShim(gRuntime.createStringObject(
                                            sl != std::string::npos ? t.substr(sl + 1) : t));
                                        continue;
                                    }
                                    if (selStr == "pathExtension") {
                                        std::string t = sVal;
                                        while (t.size() > 1 && t.back() == '/') t.pop_back();
                                        const size_t sl = t.find_last_of('/');
                                        const size_t dot = t.find_last_of('.');
                                        const std::string ext = (dot != std::string::npos &&
                                            (sl == std::string::npos || dot > sl)) ? t.substr(dot + 1) : "";
                                        gCpu.resumeFromShim(gRuntime.createStringObject(ext));
                                        continue;
                                    }
                                    if (selStr == "stringByStandardizingPath" ||
                                        selStr == "stringByResolvingSymlinksInPath") {
                                        gCpu.resumeFromShim(rx);
                                        continue;
                                    }
                                    if (selStr == "characterAtIndex:") {
                                        const uint64_t idx = gCpu.state().x[2];
                                        const uint64_t ch = (idx < sVal.size())
                                            ? static_cast<unsigned char>(sVal[static_cast<size_t>(idx)])
                                            : 0ULL;
                                        gCpu.resumeFromShim(ch);
                                        continue;
                                    }
                                    if (selStr == "substringFromIndex:") {
                                        const uint64_t idx = gCpu.state().x[2];
                                        const std::string sub = (idx < sVal.size()) ? sVal.substr(static_cast<size_t>(idx)) : "";
                                        gCpu.resumeFromShim(gRuntime.createStringObject(sub));
                                        continue;
                                    }
                                    if (selStr == "substringToIndex:") {
                                        const uint64_t idx = gCpu.state().x[2];
                                        const size_t n = (idx < sVal.size()) ? static_cast<size_t>(idx) : sVal.size();
                                        gCpu.resumeFromShim(gRuntime.createStringObject(sVal.substr(0, n)));
                                        continue;
                                    }
                                    if (selStr == "substringWithRange:") {
                                        const uint64_t loc = gCpu.state().x[2];
                                        const uint64_t len = gCpu.state().x[3];
                                        std::string sub;
                                        if (loc < sVal.size()) {
                                            const size_t avail = sVal.size() - static_cast<size_t>(loc);
                                            const size_t take = (len < avail) ? static_cast<size_t>(len) : avail;
                                            sub = sVal.substr(static_cast<size_t>(loc), take);
                                        }
                                        gCpu.resumeFromShim(gRuntime.createStringObject(sub));
                                        continue;
                                    }
                                    if (selStr == "length" || selStr == "lengthOfBytesUsingEncoding:") {
                                        std::ostringstream sn;
                                        sn << "HLE objc_msgSend([NSString(\"" << sVal << "\") " << selStr
                                           << "]) -> " << std::dec << sVal.size();
                                        out += "  -> " + sn.str() + "\n";
                                        gCpu.resumeFromShim(sVal.size());
                                        continue;
                                    }
                                    if (selStr == "isEqualToString:" || selStr == "isEqual:") {
                                        std::string other;
                                        const bool hasOther = readAnyStringObject(img, gCpu.memoryBase(), gCpu.memorySize(), gCpu.state().x[2], other);
                                        const bool eq = hasOther && (sVal == other);
                                        std::ostringstream sn;
                                        sn << "HLE objc_msgSend([NSString(\"" << sVal << "\") " << selStr
                                           << " \"" << other << "\"]) -> " << (eq ? "YES" : "NO");
                                        out += "  -> " + sn.str() + "\n";
                                        gCpu.resumeFromShim(eq ? 1ULL : 0ULL);
                                        continue;
                                    }
                                    if (selStr == "hasPrefix:") {
                                        std::string pfx;
                                        const bool has = readAnyStringObject(img, gCpu.memoryBase(), gCpu.memorySize(), gCpu.state().x[2], pfx);
                                        const bool match = has && (sVal.rfind(pfx, 0) == 0);
                                        std::ostringstream sn;
                                        sn << "HLE objc_msgSend([NSString(\"" << sVal << "\") hasPrefix:\""
                                           << pfx << "\"]) -> " << (match ? "YES" : "NO");
                                        out += "  -> " + sn.str() + "\n";
                                        gCpu.resumeFromShim(match ? 1ULL : 0ULL);
                                        continue;
                                    }
                                    if (selStr == "hasSuffix:") {
                                        std::string sfx;
                                        const bool has = readAnyStringObject(img, gCpu.memoryBase(), gCpu.memorySize(), gCpu.state().x[2], sfx);
                                        const bool match = has && sVal.size() >= sfx.size() &&
                                            sVal.compare(sVal.size() - sfx.size(), sfx.size(), sfx) == 0;
                                        std::ostringstream sn;
                                        sn << "HLE objc_msgSend([NSString(\"" << sVal << "\") hasSuffix:\""
                                           << sfx << "\"]) -> " << (match ? "YES" : "NO");
                                        out += "  -> " + sn.str() + "\n";
                                        gCpu.resumeFromShim(match ? 1ULL : 0ULL);
                                        continue;
                                    }
                                    if (selStr == "containsString:") {
                                        std::string sub;
                                        const bool has = readAnyStringObject(img, gCpu.memoryBase(), gCpu.memorySize(), gCpu.state().x[2], sub);
                                        const bool match = has && (sVal.find(sub) != std::string::npos);
                                        std::ostringstream sn;
                                        sn << "HLE objc_msgSend([NSString(\"" << sVal << "\") containsString:\""
                                           << sub << "\"]) -> " << (match ? "YES" : "NO");
                                        out += "  -> " + sn.str() + "\n";
                                        gCpu.resumeFromShim(match ? 1ULL : 0ULL);
                                        continue;
                                    }
                                    if (selStr == "copy" || selStr == "mutableCopy" || selStr == "description" || selStr == "lowercaseString" || selStr == "uppercaseString") {
                                        std::string outStr = sVal;
                                        if (selStr == "lowercaseString") {
                                            std::transform(outStr.begin(), outStr.end(), outStr.begin(), [](unsigned char c) { return static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c); });
                                        } else if (selStr == "uppercaseString") {
                                            std::transform(outStr.begin(), outStr.end(), outStr.begin(), [](unsigned char c) { return static_cast<char>(c >= 'a' && c <= 'z' ? c - 32 : c); });
                                        }
                                        const uint64_t retH = (selStr == "lowercaseString" || selStr == "uppercaseString")
                                            ? gRuntime.createStringObject(outStr)
                                            : rx;
                                        std::ostringstream sn;
                                        sn << "HLE objc_msgSend([NSString(\"" << sVal << "\") " << selStr
                                           << "]) -> 0x" << std::hex << retH;
                                        out += "  -> " + sn.str() + "\n";
                                        gCpu.resumeFromShim(retH);
                                        continue;
                                    }
                                }
                            }
                            {
                                if (cachedHasInst) {
                                    const std::string& instCls = cachedInstCls;
                                    const uint64_t instClsPtr = cachedInstClsPtr;
                                    if (instCls == "UIScreen") {
                                        if ((selStr == "bounds" || selStr == "nativeBounds") &&
                                            gRuntime.displayWidthPt() > 0.0 && gRuntime.displayHeightPt() > 0.0) {
                                            const double mult = (selStr == "nativeBounds") ? gRuntime.displayScale() : 1.0;
                                            const double w = gRuntime.displayWidthPt() * mult;
                                            const double h = gRuntime.displayHeightPt() * mult;
                                            gCpu.resumeFromShim(0);
                                            gCpu.setDoubleReg(0, 0.0);
                                            gCpu.setDoubleReg(1, 0.0);
                                            gCpu.setDoubleReg(2, w);
                                            gCpu.setDoubleReg(3, h);
                                            std::ostringstream bn;
                                            bn << "HLE objc_msgSend([" << getRxDesc() << " " << selStr
                                               << "]) -> CGRect{{0, 0}, {" << w << ", " << h << "}} (D0..D3)";
                                            out += "  -> " + bn.str() + "\n";
                                            continue;
                                        }
                                        if ((selStr == "scale" || selStr == "nativeScale") &&
                                            gRuntime.displayScale() > 0.0) {
                                            const double sc = gRuntime.displayScale();
                                            gCpu.resumeFromShim(0);
                                            gCpu.setDoubleReg(0, sc);
                                            std::ostringstream scNote;
                                            scNote << "HLE objc_msgSend([" << getRxDesc() << " " << selStr
                                                   << "]) -> " << sc << " (D0)";
                                            out += "  -> " + scNote.str() + "\n";
                                            continue;
                                        }
                                    } else if (instCls == "UIWindow") {
                                        if (selStr == "initWithFrame:") {
                                            const double x = gCpu.getDoubleReg(0);
                                            const double y = gCpu.getDoubleReg(1);
                                            const double w = gCpu.getDoubleReg(2);
                                            const double h = gCpu.getDoubleReg(3);
                                            gRuntime.setWindowFrame(rx, x, y, w, h);
                                            std::ostringstream wn;
                                            wn << "HLE objc_msgSend([" << getRxDesc() << " initWithFrame:{{"
                                               << x << ", " << y << "}, {" << w << ", " << h
                                               << "}}]) -> 0x" << std::hex << rx;
                                            out += "  -> " + wn.str() + "\n";
                                            gCpu.resumeFromShim(rx);
                                            continue;
                                        }
                                        if (selStr == "bounds" || selStr == "frame") {
                                            double x = 0.0, y = 0.0, w = 0.0, h = 0.0;
                                            if (gRuntime.getWindowFrame(rx, x, y, w, h)) {
                                                const double outX = (selStr == "bounds") ? 0.0 : x;
                                                const double outY = (selStr == "bounds") ? 0.0 : y;
                                                gCpu.resumeFromShim(0);
                                                gCpu.setDoubleReg(0, outX);
                                                gCpu.setDoubleReg(1, outY);
                                                gCpu.setDoubleReg(2, w);
                                                gCpu.setDoubleReg(3, h);
                                                std::ostringstream bn;
                                                bn << "HLE objc_msgSend([" << getRxDesc() << " " << selStr
                                                   << "]) -> CGRect{{" << outX << ", " << outY
                                                   << "}, {" << w << ", " << h << "}} (D0..D3)";
                                                out += "  -> " + bn.str() + "\n";
                                                continue;
                                            }
                                        }
                                        if (selStr == "setRootViewController:") {
                                            const uint64_t vc = gCpu.state().x[2];
                                            gRuntime.setWindowRootVC(rx, vc);
                                            std::ostringstream wn;
                                            wn << "HLE objc_msgSend([" << getRxDesc() << " setRootViewController:"
                                               << describeObjcReceiver(img, gCpu.memoryBase(), gCpu.memorySize(), vc) << "])";
                                            out += "  -> " + wn.str() + "\n";
                                            gCpu.resumeFromShim(0);
                                            continue;
                                        }
                                        if (selStr == "rootViewController") {
                                            const uint64_t vc = gRuntime.getWindowRootVC(rx);
                                            std::ostringstream wn;
                                            wn << "HLE objc_msgSend([" << getRxDesc() << " rootViewController]) -> 0x" << std::hex << vc;
                                            out += "  -> " + wn.str() + "\n";
                                            gCpu.resumeFromShim(vc);
                                            continue;
                                        }
                                        if (selStr == "addSubview:") {
                                            const uint64_t sub = gCpu.state().x[2];
                                            gRuntime.addWindowSubview(rx, sub);
                                            std::ostringstream wn;
                                            wn << "HLE objc_msgSend([" << getRxDesc() << " addSubview:"
                                               << describeObjcReceiver(img, gCpu.memoryBase(), gCpu.memorySize(), sub) << "])";
                                            out += "  -> " + wn.str() + "\n";
                                            gCpu.resumeFromShim(0);
                                            continue;
                                        }
                                        if (selStr == "makeKeyAndVisible") {
                                            gRuntime.setWindowKeyAndVisible(rx, true);
                                            const uint64_t appSingleton = gRuntime.getOrCreateSingleton("UIApplication");
                                            gRuntime.setObjProp(appSingleton, "keyWindow", rx);
                                            out += "  -> HLE objc_msgSend([" + getRxDesc() + " makeKeyAndVisible]) (state tracked)\n";
                                            gCpu.resumeFromShim(0);
                                            continue;
                                        }
                                    }
                                    if (instCls == "UIWindow" || instCls == "UIView" || instCls == "VCBoot_GlView" ||
                                        instCls == "VCBoot_MoviePlayerView") {
                                        if (instCls == "VCBoot_GlView" && glViewClsPtr == 0 && instClsPtr != 0) {
                                            glViewClsPtr = instClsPtr;
                                        } else if (instCls == "VCBoot_MoviePlayerView" && movieViewClsPtr == 0 && instClsPtr != 0) {
                                            movieViewClsPtr = instClsPtr;
                                        }
                                        const bool isGuest = (instClsPtr != 0) &&
                                            (findObjcClassMethodImp(gCpu.memoryBase(), gCpu.memorySize(), instClsPtr, selStr) != 0);
                                        if (!isGuest) {
                                            if (selStr == "setBackgroundColor:") {
                                                const uint64_t col = gCpu.state().x[2];
                                                gRuntime.setViewBackgroundColor(rx, col);
                                                std::ostringstream vn;
                                                vn << "HLE objc_msgSend([" << getRxDesc() << " setBackgroundColor:"
                                                   << describeObjcReceiver(img, gCpu.memoryBase(), gCpu.memorySize(), col) << "])";
                                                out += "  -> " + vn.str() + "\n";
                                                gCpu.resumeFromShim(0);
                                                continue;
                                            }
                                            if (selStr == "backgroundColor") {
                                                const uint64_t col = gRuntime.getViewBackgroundColor(rx);
                                                std::ostringstream vn;
                                                vn << "HLE objc_msgSend([" << getRxDesc() << " backgroundColor]) -> 0x" << std::hex << col;
                                                out += "  -> " + vn.str() + "\n";
                                                gCpu.resumeFromShim(col);
                                                continue;
                                            }
                                            if (selStr == "setOpaque:") {
                                                const bool op = (gCpu.state().x[2] & 0xFFu) != 0;
                                                gRuntime.setViewOpaque(rx, op);
                                                out += "  -> HLE objc_msgSend([" + getRxDesc() + " setOpaque:" + (op ? "YES" : "NO") + "])\n";
                                                gCpu.resumeFromShim(0);
                                                continue;
                                            }
                                            if (selStr == "isOpaque") {
                                                const bool op = gRuntime.isViewOpaque(rx);
                                                out += "  -> HLE objc_msgSend([" + getRxDesc() + " isOpaque]) -> " + (op ? "YES" : "NO") + "\n";
                                                gCpu.resumeFromShim(op ? 1ULL : 0ULL);
                                                continue;
                                            }
                                            if (selStr == "setContentScaleFactor:") {
                                                const double sf = gCpu.getDoubleReg(0);
                                                gRuntime.setViewContentScaleFactor(rx, sf);
                                                std::ostringstream vn;
                                                vn << "HLE objc_msgSend([" << getRxDesc() << " setContentScaleFactor:" << sf << "])";
                                                out += "  -> " + vn.str() + "\n";
                                                gCpu.resumeFromShim(0);
                                                continue;
                                            }
                                            if (selStr == "contentScaleFactor") {
                                                const double sf = gRuntime.getViewContentScaleFactor(rx);
                                                gCpu.resumeFromShim(0);
                                                gCpu.setDoubleReg(0, sf);
                                                std::ostringstream vn;
                                                vn << "HLE objc_msgSend([" << getRxDesc() << " contentScaleFactor]) -> " << sf << " (D0)";
                                                out += "  -> " + vn.str() + "\n";
                                                continue;
                                            }
                                            if (selStr == "setMultipleTouchEnabled:" ||
                                                selStr == "setUserInteractionEnabled:" ||
                                                selStr == "setExclusiveTouch:" ||
                                                selStr == "setClearsContextBeforeDrawing:" ||
                                                selStr == "setClipsToBounds:" ||
                                                selStr == "setHidden:" ||
                                                selStr == "setAlpha:" ||
                                                selStr == "setTag:" ||
                                                selStr == "setAutoresizingMask:" ||
                                                selStr == "setTranslatesAutoresizingMaskIntoConstraints:" ||
                                                selStr == "setNeedsLayout" ||
                                                selStr == "setNeedsDisplay") {
                                                out += "  -> HLE objc_msgSend([" + getRxDesc() + " " + selStr + "]) (UIView property tracked)\n";
                                                gCpu.resumeFromShim(0);
                                                continue;
                                            }
                                        }
                                    }
                                    if (instCls != "UIWindow" && (selStr == "bounds" || selStr == "frame")) {
                                        const bool isGuest = (instClsPtr != 0) &&
                                            (findObjcClassMethodImp(gCpu.memoryBase(), gCpu.memorySize(), instClsPtr, selStr) != 0);
                                        double x = 0.0, y = 0.0, w = 0.0, h = 0.0;
                                        if (!isGuest && gRuntime.getWindowFrame(rx, x, y, w, h)) {
                                            const double outX = (selStr == "bounds") ? 0.0 : x;
                                            const double outY = (selStr == "bounds") ? 0.0 : y;
                                            gCpu.resumeFromShim(0);
                                            gCpu.setDoubleReg(0, outX);
                                            gCpu.setDoubleReg(1, outY);
                                            gCpu.setDoubleReg(2, w);
                                            gCpu.setDoubleReg(3, h);
                                            std::ostringstream bn;
                                            bn << "HLE objc_msgSend([" << getRxDesc() << " " << selStr
                                               << "]) -> CGRect{{" << outX << ", " << outY
                                               << "}, {" << w << ", " << h << "}} (D0..D3)";
                                            out += "  -> " + bn.str() + "\n";
                                            continue;
                                        }
                                    }
                                }
                            }
                            // Clean-room extended Foundation / UIKit / QuartzCore HLE shims
                            if (!selStr.empty()) {
                                const bool guestOverrides = cachedHasInst && cachedInstClsPtr != 0 &&
                                    findObjcHierarchyMethodImp(gCpu.memoryBase(), gCpu.memorySize(), cachedInstClsPtr, selStr) != 0;
                                if (!guestOverrides &&
                                    loko2k::tryHandleExtendedObjcMsgSend(
                                        hleCtx, rx, isSilentHotSel ? kEmptyRxDesc : getRxDesc(),
                                        rxBindCls, cachedHasInst ? cachedInstCls : "", selStr)) {
                                    continue;
                                }
                            }
                            // Dispatch directly into real compiled ARM64 method on guest Obj-C instances/classes
                            if (!selStr.empty() && callReturnStack.size() < 24) {
                                if (cachedHasInst && cachedInstClsPtr != 0) {
                                    const std::string& instCls = cachedInstCls;
                                    const uint64_t guestClsPtr = cachedInstClsPtr;
                                    const uint64_t methodImp = findObjcHierarchyMethodImp(
                                        gCpu.memoryBase(), gCpu.memorySize(), guestClsPtr, selStr
                                    );
                                    if (methodImp != 0 && methodImp + 4 <= gCpu.memorySize()) {
                                        const bool isTailCall = (gCpu.state().x[30] == 0);
                                        if (!isTailCall) {
                                            callReturnStack.push_back(gCpu.state().x[30]);
                                        }
                                        if (displayLinkTickCount < 3) {
                                            std::ostringstream dn;
                                            dn << "-> dispatching -[" << instCls << " " << selStr
                                               << "] @ IMP=0x" << std::hex << methodImp
                                               << std::dec << (isTailCall ? " (tail-call, " : " (")
                                               << "depth=" << callReturnStack.size() << ")";
                                            out += "  " + dn.str() + "\n";
                                        }
                                        gCpu.enterMethod(
                                            methodImp,
                                            rx,
                                            sel,
                                            gCpu.state().x[2],
                                            gCpu.state().x[3]
                                        );
                                        continue;
                                    }
                                }
                                // Dispatch real compiled guest class method (+[Class selector]) via metaclass isa
                                const std::string directClsName = readGuestClassName(gCpu.memoryBase(), gCpu.memorySize(), rx);
                                if (!directClsName.empty() && rx + 8 <= gCpu.memorySize()) {
                                    uint64_t metaCls = 0;
                                    std::memcpy(&metaCls, gCpu.memoryBase() + rx, 8);
                                    const uint64_t clsMethodImp = findObjcClassMethodImp(
                                        gCpu.memoryBase(), gCpu.memorySize(), metaCls, selStr
                                    );
                                    if (clsMethodImp != 0 && clsMethodImp + 4 <= gCpu.memorySize()) {
                                        const bool isTailCall = (gCpu.state().x[30] == 0);
                                        if (!isTailCall) {
                                            callReturnStack.push_back(gCpu.state().x[30]);
                                        }
                                        if (displayLinkTickCount < 3) {
                                            std::ostringstream dn;
                                            dn << "-> dispatching +[" << directClsName << " " << selStr
                                               << "] @ IMP=0x" << std::hex << clsMethodImp
                                               << std::dec << (isTailCall ? " (tail-call, " : " (")
                                               << "depth=" << callReturnStack.size() << ")";
                                            out += "  " + dn.str() + "\n";
                                        }
                                        gCpu.enterMethod(
                                            clsMethodImp,
                                            rx,
                                            sel,
                                            gCpu.state().x[2],
                                            gCpu.state().x[3]
                                        );
                                        continue;
                                    }
                                }
                            }
                        }
                        if (sym.name == "_UIApplicationMain" && !enteredAppDelegate && lastInspectedClassPtr != 0) {
                            const std::string delName = readGuestClassName(gCpu.memoryBase(), gCpu.memorySize(), lastInspectedClassPtr);
                            const uint64_t launchImp = findObjcClassMethodImp(
                                gCpu.memoryBase(),
                                gCpu.memorySize(),
                                lastInspectedClassPtr,
                                "application:didFinishLaunchingWithOptions:"
                            );
                            if (launchImp != 0 && launchImp + 4 <= gCpu.memorySize()) {
                                enteredAppDelegate = true;
                                uiAppHandle = gRuntime.getOrCreateSingleton("UIApplication");
                                appDelegateHandle = gRuntime.createObjectInstance(delName, lastInspectedClassPtr);
                                gRuntime.setObjProp(uiAppHandle, "delegate", appDelegateHandle);
                                appDelegateClassPtr = lastInspectedClassPtr;
                                appDelegateClassName = delName;
                                std::ostringstream ui;
                                ui << "=== UIApplicationMain -> dispatching -[" << delName
                                   << " application:didFinishLaunchingWithOptions:] @ IMP=0x"
                                   << std::hex << launchImp << std::dec << " ===\n";
                                ui << "  self (X0)=0x" << std::hex << appDelegateHandle
                                   << " | app (X2)=0x" << uiAppHandle << " | options (X3)=nil" << std::dec << "\n";
                                out += ui.str();
                                gCpu.enterMethod(launchImp, appDelegateHandle, 0, uiAppHandle, 0);
                                continue;
                            }
                        }
                    }
                    if (inInitPhase) {
                        initTrapCount++;
                        if (initTrapCount <= kMaxInitTrapLogs) {
                            std::string symInfo;
                            if (ordinal < img.chainedImports.size() && !img.chainedImports[ordinal].name.empty()) {
                                symInfo = " sym=" + img.chainedImports[ordinal].name;
                            }
                            std::ostringstream itl;
                            itl << "  ! initFunc[" << initIdx << "] @ 0x" << std::hex
                                << mapRep.initFuncOffsets[initIdx] << " trapped at PC=0x"
                                << gCpu.state().pc << std::dec << symInfo << " (" << stepErr << ")";
                            appendInitTrapDetails(itl);
                            if (initTrapCount == 1 && gCpu.memoryBase() &&
                                0x21a02360ULL + 24ULL <= gCpu.memorySize()) {
                                const uint8_t* p = gCpu.memoryBase() + 0x21a02360ULL;
                                uint64_t q0 = 0, q1 = 0, q2 = 0;
                                std::memcpy(&q0, p + 0, 8);
                                std::memcpy(&q1, p + 8, 8);
                                std::memcpy(&q2, p + 16, 8);
                                itl << " | s21a02360(alt)=[data=0x" << std::hex << q0 << ",len=" << std::dec << q1 << ",cap=0x" << std::hex << q2 << std::dec << "]";
                                auto appendAscii2 = [&](const char* lbl, uint64_t ptr) {
                                    if (ptr >= 0x1000ULL && ptr + 48ULL <= gCpu.memorySize()) {
                                        itl << " " << lbl << "=\"";
                                        for (size_t i = 0; i < 48u; ++i) {
                                            const uint8_t ch = gCpu.memoryBase()[ptr + i];
                                            if (ch == 0) break;
                                            itl << ((ch >= 0x20 && ch <= 0x7E) ? static_cast<char>(ch) : '.');
                                        }
                                        itl << "\"";
                                    }
                                };
                                appendAscii2("alt_data", q0);
                                itl << " x0=0x" << std::hex << gCpu.state().x[0]
                                    << " x19=0x" << gCpu.state().x[19]
                                    << " x20=0x" << gCpu.state().x[20] << std::dec;
                            }
                            itl << "\n";
                            out += itl.str();
                        }
                        initIdx++;
                        beginNextInitOrMain();
                        continue;
                    }
                    if (!inInitPhase && activeCoopIdx >= 0) {
                        finishActiveWorker(3, formatWorkerBindTrapReason(tgt, ordinal, stepErr));
                        continue;
                    }
                    out += "TRAP: " + stepErr + "\n";
                    out += formatTrapDiagnostics();
                    std::ostringstream bd;
                    bd << "CHAINED BIND DECODE:\n"
                       << "  Pointer : 0x" << std::hex << tgt << std::dec
                       << " (bind=1, next=" << nextStride
                       << ", ordinal=" << ordinal << " / 0x" << std::hex << ordinal << std::dec << ")\n";
                    if (ordinal < img.chainedImports.size()) {
                        const auto& sym = img.chainedImports[ordinal];
                        bd << "  Symbol  : " << (sym.name.empty() ? "<unnamed>" : sym.name) << "\n"
                           << "  Dylib   : " << resolveDylibLabel(img, sym.libOrdinal)
                           << " (lib#" << sym.libOrdinal << ", weak=" << (sym.weakImport ? "YES" : "NO") << ")\n";
                        if (sym.name == "_objc_msgSend" ||
                            sym.name == "_objc_msgSendSuper" ||
                            sym.name == "_objc_msgSendSuper2") {
                            const uint64_t rx = gCpu.state().x[0];
                            const uint64_t sel = gCpu.state().x[1];
                            const std::string selStr = readGuestCString(gCpu.memoryBase(), gCpu.memorySize(), sel, 128);
                            const std::string rxDesc = describeObjcReceiver(img, gCpu.memoryBase(), gCpu.memorySize(), rx);
                            std::string superNote;
                            if ((sym.name == "_objc_msgSendSuper" || sym.name == "_objc_msgSendSuper2") &&
                                rx != 0 && rx <= gCpu.memorySize() && gCpu.memorySize() - rx >= 16) {
                                uint64_t realRx = 0;
                                std::memcpy(&realRx, gCpu.memoryBase() + rx, 8);
                                std::ostringstream sn;
                                sn << "  Super.self   : 0x" << std::hex << realRx << " -> "
                                   << describeObjcReceiver(img, gCpu.memoryBase(), gCpu.memorySize(), realRx) << "\n";
                                superNote = sn.str();
                            }
                            bd << "OBJC_MSGSEND DECODE:\n"
                               << "  Receiver (X0): 0x" << std::hex << rx << " -> " << rxDesc << "\n"
                               << superNote
                               << "  Selector (X1): 0x" << sel << " -> \""
                               << (selStr.empty() ? "<unreadable>" : selStr) << "\"\n"
                               << "  Arg (X2)     : 0x" << gCpu.state().x[2] << " -> "
                               << describeObjcReceiver(img, gCpu.memoryBase(), gCpu.memorySize(), gCpu.state().x[2]) << "\n"
                               << "  Arg (X3)     : 0x" << gCpu.state().x[3] << " -> "
                               << describeObjcReceiver(img, gCpu.memoryBase(), gCpu.memorySize(), gCpu.state().x[3]) << "\n"
                               << "  Arg (X4)     : 0x" << gCpu.state().x[4] << std::dec << "\n";
                        } else if (sym.name == "_UIApplicationMain") {
                            bd << "UIAPPLICATIONMAIN DECODE:\n"
                               << "  argc (X0)     : " << gCpu.state().x[0] << "\n"
                               << "  principal (X2): " << describeObjcReceiver(img, gCpu.memoryBase(), gCpu.memorySize(), gCpu.state().x[2]) << "\n"
                               << "  delegate  (X3): " << describeObjcReceiver(img, gCpu.memoryBase(), gCpu.memorySize(), gCpu.state().x[3]) << "\n";
                            if (lastInspectedClassPtr != 0) {
                                dumpObjcClassMethods(gCpu.memoryBase(), gCpu.memorySize(), lastInspectedClassPtr, bd);
                            }
                        }
                    } else {
                        bd << "  Symbol  : ordinal out of range (" << img.chainedImports.size() << " loaded)\n";
                    }
                    out += bd.str();
                    break;
                }
            }
            if (inInitPhase) {
                initTrapCount++;
                if (initTrapCount <= kMaxInitTrapLogs) {
                    std::ostringstream itl;
                    itl << "  ! initFunc[" << initIdx << "] @ 0x" << std::hex
                        << mapRep.initFuncOffsets[initIdx] << " trapped at PC=0x"
                        << gCpu.state().pc << std::dec << " (" << stepErr << ")";
                    appendInitTrapDetails(itl);
                    itl << "\n";
                    out += itl.str();
                }
                initIdx++;
                beginNextInitOrMain();
                continue;
            }
            if (!inInitPhase && activeCoopIdx >= 0) {
                finishActiveWorker(3, stepErr);
                continue;
            }
            out += "TRAP: " + stepErr + "\n";
            out += formatTrapDiagnostics();
            break;
        }
    }
    gCpu.bindFastMutexContext(nullptr);
    gCpu.setHotSymTags(nullptr, 0, 0x00FFFFFFULL);
    if (activeCoopIdx >= 0) {
        saveCurrentCoopThread();
        restoreMainCoopThread();
    }
    const int64_t traceEndMs = nowMonotonicMs();
    const int64_t totalElapsedMs = std::max<int64_t>(1LL, traceEndMs - traceStartMs);
    const int64_t mainElapsedMs = std::max<int64_t>(1LL, traceEndMs - mainStartMs);
    const int64_t mainStepsPerSec = (static_cast<int64_t>(mainStepsExecuted) * 1000LL) / mainElapsedMs;
    const int64_t totalStepsPerSec = (static_cast<int64_t>(mainStepsExecuted + workerStepsTotal) * 1000LL) / mainElapsedMs;
    const uint64_t finalHeapUsedMB = (nextHeapAddr > 0x20000000ULL)
        ? ((nextHeapAddr - 0x20000000ULL) / (1024ULL * 1024ULL)) : 0ULL;
    const uint64_t finalHeapCapMB = (heapArenaEnd > 0x20000000ULL)
        ? ((heapArenaEnd - 0x20000000ULL) / (1024ULL * 1024ULL)) : 0ULL;
    if (hitStepBudget) {
        out += "  -> Stop reason: STEP_BUDGET_REACHED (no trap; initSteps=" +
               std::to_string(initStepsUsed) + ", mainSteps=" +
               std::to_string(mainStepsExecuted) + ", workerSteps=" +
               std::to_string(workerStepsTotal) + ", budget=" +
               std::to_string(limit) + ", elapsed=" +
               std::to_string(totalElapsedMs) + "ms, totalSpeed=" +
               std::to_string(totalStepsPerSec) + " steps/s, mainSpeed=" +
               std::to_string(mainStepsPerSec) + " steps/s, heap=" +
               std::to_string(finalHeapUsedMB) + "/" + std::to_string(finalHeapCapMB) + "MB)\n";
    } else {
        out += "  -> Exec timing: total=" + std::to_string(totalElapsedMs) +
               "ms, main=" + std::to_string(mainElapsedMs) +
               "ms, totalSpeed=" + std::to_string(totalStepsPerSec) +
               " steps/s, mainSpeed=" + std::to_string(mainStepsPerSec) +
               " steps/s (initSteps=" + std::to_string(initStepsUsed) +
               ", mainSteps=" + std::to_string(mainStepsExecuted) +
               ", workerSteps=" + std::to_string(workerStepsTotal) +
               ", heap=" + std::to_string(finalHeapUsedMB) + "/" + std::to_string(finalHeapCapMB) + "MB)\n";
    }
    if (bzeroCount > 16u || memsetCount > 16u || memcpyCount > 16u || strlenCount > 16u || strcmpCount > 16u) {
        out += "  -> HLE memory/string totals: _bzero=" + std::to_string(bzeroCount) +
               " _memset=" + std::to_string(memsetCount) +
               " _memcpy/_memmove=" + std::to_string(memcpyCount) +
               " _strlen=" + std::to_string(strlenCount) +
               " _strcmp/_strncmp=" + std::to_string(strcmpCount) + "\n";
    }
    if (autopoolPushCount > 0 || autopoolPopCount > 0 || hleCtx.timeZoneLogCount > 0 ||
        hleCtx.memcmpLogCount > 0 || hleCtx.allocLogCount > 0 || pthreadCreateCount > 0 ||
        pthreadWaitCount > 0 || sleepYieldCount > 0 || timeQueryCount > 0) {
        out += "  -> HLE runtime/sync totals: autopoolPush=" + std::to_string(autopoolPushCount) +
               " autopoolPop=" + std::to_string(autopoolPopCount) +
               " NSTimeZone=" + std::to_string(hleCtx.timeZoneLogCount) +
               " _memcmp=" + std::to_string(hleCtx.memcmpLogCount) +
               " allocs=" + std::to_string(hleCtx.allocLogCount) +
               " pthread_create=" + std::to_string(pthreadCreateCount) +
               " wait/join=" + std::to_string(pthreadWaitCount) +
               " mtxContend=" + std::to_string(hleCtx.mutexContendCount) +
               " (mSw=" + std::to_string(mainMtxSwitchCount) +
               ",mBrk=" + std::to_string(mainMtxBreakCount) +
               ",mAbba=" + std::to_string(mainMtxAbbaCount) +
               ",wAbba=" + std::to_string(workerMtxAbbaCount) + ")" +
               " condSig=" + std::to_string(hleCtx.condSignalCount) +
               " condBcast=" + std::to_string(hleCtx.condBroadcastCount) +
               " condWake=" + std::to_string(hleCtx.condWakeMatchCount) + "/" +
               std::to_string(hleCtx.condWakeMissCount) +
               " mainCondWait=" + std::to_string(hleCtx.mainCondWaitCount) +
               " (timed=" + std::to_string(hleCtx.mainCondTimedWaitCount) +
               ",etimedout=" + std::to_string(hleCtx.mainCondTimeoutCount) + ")" +
               " strResize=" + std::to_string(hleCtx.cppStringResizeCount) +
               " strAppend=" + std::to_string(hleCtx.cppStringAppendCount) +
               " sleep/yield=" + std::to_string(sleepYieldCount) +
               " timeQueries=" + std::to_string(timeQueryCount) + "\n";
    }
    if (hleCtx.heapFreeCount > 0 || hleCtx.heapBigAllocCount > 0 || hleCtx.heapOomCount > 0) {
        std::ostringstream hfs;
        hfs << "  -> HLE heap stats: frees=" << hleCtx.heapFreeCount
            << " (" << (hleCtx.heapFreedBytes / (1024ULL * 1024ULL)) << "MB)"
            << " delFree=" << hleCtx.operatorDeleteFreeCount
            << " reused=" << hleCtx.heapReusedCount
            << " (" << (hleCtx.heapReusedBytes / (1024ULL * 1024ULL)) << "MB)"
            << " big>=1MB=" << hleCtx.heapBigAllocCount
            << " (" << (hleCtx.heapBigAllocBytes / (1024ULL * 1024ULL)) << "MB)"
            << " max=" << (hleCtx.heapMaxSingleAlloc / (1024ULL * 1024ULL)) << "MB"
            << " lastBigLR=0x" << std::hex << hleCtx.heapLastBigCallerLr << std::dec
            << " oom=" << hleCtx.heapOomCount << "\n";
        out += hfs.str();
    }
    if (hleCtx.mtlNextDrawableNilCount > 0 || hleCtx.mtlNextDrawableOkCount > 0 ||
        hleCtx.mtlCommitCount > 0 || hleCtx.mtlPresentCount > 0 ||
        hleCtx.mtlVkPresentOkCount > 0 || hleCtx.mtlHandlerCount > 0 ||
        hleCtx.mtlRenderEncoderCount > 0 || hleCtx.mtlNewLibraryCount > 0 ||
        hleCtx.mtlNewPipelineCount > 0 || hleCtx.mtlTextureViewCount > 0 ||
        nsAutoPoolAllocCount > 0 || objcRetainLogCount > 0 || objcReleaseLogCount > 0 ||
        displayLinkTickCount > 0) {
        out += "  -> HLE Metal/ARC totals: dlTicks=" + std::to_string(displayLinkTickCount) +
               " drawableOk=" + std::to_string(hleCtx.mtlNextDrawableOkCount) +
               " nextDrawableNil=" + std::to_string(hleCtx.mtlNextDrawableNilCount) +
               " vkPresentOk=" + std::to_string(hleCtx.mtlVkPresentOkCount) +
               " vkPresentFail=" + std::to_string(hleCtx.mtlVkPresentFailCount) +
               " mtlCommit=" + std::to_string(hleCtx.mtlCommitCount) +
               " mtlPresent=" + std::to_string(hleCtx.mtlPresentCount) +
               " rEnc=" + std::to_string(hleCtx.mtlRenderEncoderCount) +
               " newLib=" + std::to_string(hleCtx.mtlNewLibraryCount) +
               " uniqLib=" + std::to_string(hleCtx.mtlUniqLibraryCount) +
               "(" + std::to_string(hleCtx.mtlUniqLibraryBytes) + "B)" +
               " newFn=" + std::to_string(hleCtx.mtlNewFunctionCount) +
               " newPSO=" + std::to_string(hleCtx.mtlNewPipelineCount) +
               " draws=" + std::to_string(hleCtx.mtlDrawCallCount) +
               " drawIdx=" + std::to_string(hleCtx.mtlDrawIndexedCount) +
               "(" + std::to_string(hleCtx.mtlTotalPrimsOrIndices) + ")" +
               " vBuf=" + std::to_string(hleCtx.mtlBindVtxBufCount) +
               " fBuf=" + std::to_string(hleCtx.mtlBindFragBufCount) +
               " bufOff=" + std::to_string(hleCtx.mtlBindBufOffCount) +
               " fTex=" + std::to_string(hleCtx.mtlBindFragTexCount) +
               " fSamp=" + std::to_string(hleCtx.mtlBindSampCount) +
               " blit=" + std::to_string(hleCtx.mtlBlitCopyCount) +
               " texView=" + std::to_string(hleCtx.mtlTextureViewCount) +
               " texAlloc=" + std::to_string(hleCtx.mtlTextureAllocCount) +
               " texUpload=" + std::to_string(hleCtx.mtlTextureUploadCount) +
               " vkLow=" + std::to_string(hleCtx.mtlVkShaderLoweredCount) +
               " vkPsoOk=" + std::to_string(hleCtx.mtlVkPsoOkCount) +
               " vkPsoFail=" + std::to_string(hleCtx.mtlVkPsoFailCount) +
               " vkTexOk=" + std::to_string(hleCtx.mtlVkTexUploadOkCount) +
               " vkTexFail=" + std::to_string(hleCtx.mtlVkTexUploadFailCount) +
               " vkDrawOk=" + std::to_string(hleCtx.mtlVkDrawOkCount) +
               " vkDrawFail=" + std::to_string(hleCtx.mtlVkDrawFailCount) +
               " vkDrawPres=" + std::to_string(hleCtx.mtlVkDrawPresentOkCount) +
               " drawSkip=(prim=" + std::to_string(hleCtx.mtlDrawSkipPrimCount) +
               ",noPso=" + std::to_string(hleCtx.mtlDrawSkipNoPsoCount) +
               ",cnt=" + std::to_string(hleCtx.mtlDrawSkipCountRangeCount) +
               ",vbo=" + std::to_string(hleCtx.mtlDrawSkipNoVboCount) + ")" +
               " stripExp=" + std::to_string(hleCtx.mtlDrawStripExpandedCount) +
               " skipPrimH=[" + std::to_string(hleCtx.mtlDrawSkipPrimHist[0]) + "," +
               std::to_string(hleCtx.mtlDrawSkipPrimHist[1]) + "," +
               std::to_string(hleCtx.mtlDrawSkipPrimHist[2]) + "," +
               std::to_string(hleCtx.mtlDrawSkipPrimHist[3]) + "," +
               std::to_string(hleCtx.mtlDrawSkipPrimHist[4]) + "," +
               std::to_string(hleCtx.mtlDrawSkipPrimHist[5]) + "]" +
               " nsLogSupp=" + std::to_string(hleCtx.nsLogSuppressedCount) +
               " mtlHandlers=" + std::to_string(hleCtx.mtlHandlerCount) +
               " hdlRun=" + std::to_string(hleCtx.mtlHandlersInvoked) +
               " hdlDrop=" + std::to_string(hleCtx.mtlHandlersDropped) +
               " nsAutoPool=" + std::to_string(nsAutoPoolAllocCount) +
               " objcRetain=" + std::to_string(objcRetainLogCount) +
               " objcRelease=" + std::to_string(objcReleaseLogCount) +
               " objN=" + std::to_string(gRuntime.objInstanceCount()) +
               " objWrap=" + std::to_string(gRuntime.objArenaWrapCount()) + "\n";
        if (gCpu.crc32AccelCalls() > 0 || gCpu.lzCopyAccelCalls() > 0 ||
            gCpu.rans318fAccelCalls() > 0 || gCpu.strEqAccelCalls() > 0 ||
            gCpu.strCmpAccelCalls() > 0 || gCpu.hotTidAccelCalls() > 0 ||
            gCpu.stackGuardFastCalls() > 0 || gCpu.vcMtxLockFastCalls() > 0 ||
            gCpu.vcMtxUnlockFastCalls() > 0 ||
            gCpu.neonFastOps() > 0 || gCpu.fallbackSteps() > 0) {
            out += "  -> HLE fast-loop: crc32Calls=" + std::to_string(gCpu.crc32AccelCalls()) +
                   " crc32Bytes=" + std::to_string(gCpu.crc32AccelBytes()) +
                   " lzCopyCalls=" + std::to_string(gCpu.lzCopyAccelCalls()) +
                   " lzCopyBytes=" + std::to_string(gCpu.lzCopyAccelBytes()) +
                   " ransCalls=" + std::to_string(gCpu.rans318fAccelCalls()) +
                   " ransBytes=" + std::to_string(gCpu.rans318fAccelBytes()) +
                   " strEqCalls=" + std::to_string(gCpu.strEqAccelCalls()) +
                   " strCmpCalls=" + std::to_string(gCpu.strCmpAccelCalls()) +
                   " hotTidCalls=" + std::to_string(gCpu.hotTidAccelCalls()) +
                   " stackGuardFast=" + std::to_string(gCpu.stackGuardFastCalls()) +
                   " vcMtxL=" + std::to_string(gCpu.vcMtxLockFastCalls()) +
                   " vcMtxU=" + std::to_string(gCpu.vcMtxUnlockFastCalls()) +
                   " w18Mtx=" + std::to_string(gCpu.w18MtxFastCalls()) +
                   " poolPop=" + std::to_string(gCpu.poolPopFastCalls()) +
                   " poolPush=" + std::to_string(gCpu.poolPushFastCalls()) +
                   " hotTls=" + std::to_string(gCpu.hotTlsFastCalls()) +
                   " fastMemcpy=" + std::to_string(gCpu.fastMemcpyCalls()) +
                   " fastStrlen=" + std::to_string(gCpu.fastStrlenCalls()) +
                   " fastStrncmp=" + std::to_string(gCpu.fastStrncmpCalls()) +
                   " fastTlsSpec=" + std::to_string(gCpu.fastTlsGetSpecCalls()) +
                   " fastBzero=" + std::to_string(gCpu.fastBzeroCalls()) +
                   " fastGtod=" + std::to_string(gCpu.fastGtodCalls()) +
                   " scan2d07=" + std::to_string(gCpu.scan2d07Calls()) +
                   " mtxFast=" + std::to_string(hleCtx.hotMutexFastCalls) +
                   " mtxCache=" + std::to_string(hleCtx.hotMutexCacheHits) +
                   " mtxSkipFlush=" + std::to_string(hleCtx.hotMutexSkipFlushCalls) +
                   " mtxDiag=" + std::to_string(hleCtx.hotMutexDiagCalls) +
                   " neonFastOps=" + std::to_string(gCpu.neonFastOps()) +
                   " fallbackSteps=" + std::to_string(gCpu.fallbackSteps()) + "\n";
            const std::string fbSum = gCpu.formatFallbackSummary();
            if (!fbSum.empty()) {
                out += "  -> Fallback top: " + fbSum + "\n";
            }
        }
        if (!hleCtx.mtlSelectorCounts.empty()) {
            std::vector<std::pair<std::string, size_t>> sorted(
                hleCtx.mtlSelectorCounts.begin(), hleCtx.mtlSelectorCounts.end());
            std::sort(sorted.begin(), sorted.end(),
                [](const auto& a, const auto& b) { return a.second > b.second; });
            std::ostringstream ms;
            ms << "  -> Metal selector X-ray (" << sorted.size() << " uniq):";
            const size_t showN = std::min<size_t>(64u, sorted.size());
            for (size_t i = 0; i < showN; ++i) {
                ms << " " << sorted[i].first << "=" << sorted[i].second;
            }
            ms << "\n";
            out += ms.str();
        }
        if (!hleCtx.objcSelCounts.empty()) {
            std::vector<std::pair<std::string, size_t>> sorted(
                hleCtx.objcSelCounts.begin(), hleCtx.objcSelCounts.end());
            std::sort(sorted.begin(), sorted.end(),
                [](const auto& a, const auto& b) { return a.second > b.second; });
            std::ostringstream os;
            os << "  -> ObjC selector X-ray (" << sorted.size() << " uniq):";
            const size_t showN = std::min<size_t>(24u, sorted.size());
            for (size_t i = 0; i < showN; ++i) {
                os << " " << sorted[i].first << "=" << sorted[i].second;
            }
            os << "\n";
            out += os.str();
        }
        if (!hleCtx.mtlCatchallCounts.empty()) {
            std::vector<std::pair<std::string, size_t>> sorted(
                hleCtx.mtlCatchallCounts.begin(), hleCtx.mtlCatchallCounts.end());
            std::sort(sorted.begin(), sorted.end(),
                [](const auto& a, const auto& b) { return a.second > b.second; });
            std::ostringstream cs;
            cs << "  -> Metal catchall misses (" << sorted.size() << " uniq):";
            const size_t showN = std::min<size_t>(16u, sorted.size());
            for (size_t i = 0; i < showN; ++i) {
                cs << " " << sorted[i].first << "=" << sorted[i].second;
            }
            cs << "\n";
            out += cs.str();
        }
    }
    if (gCpu.nullWriteCount() > 0) {
        uint64_t hdr0 = 0;
        uint32_t hdr18 = 0;
        if (gCpu.memorySize() >= 0x20ULL) {
            std::memcpy(&hdr0, gCpu.memoryBase(), 8);
            std::memcpy(&hdr18, gCpu.memoryBase() + 0x18ULL, 4);
        }
        std::ostringstream nws;
        nws << "  -> Mach-O hdr nullW guard: blocked=" << gCpu.nullWriteCount()
            << " firstPC=0x" << std::hex << gCpu.firstNullWritePc()
            << " LR=0x" << gCpu.firstNullWriteLr()
            << " addr=0x" << gCpu.firstNullWriteAddr()
            << " val=0x" << gCpu.firstNullWriteVal()
            << " X0=0x" << gCpu.firstNullWriteX0()
            << " X19=0x" << gCpu.firstNullWriteX19()
            << " X20=0x" << gCpu.firstNullWriteX20()
            << " X21=0x" << gCpu.firstNullWriteX21()
            << " hdr0=0x" << hdr0
            << " hdr18=0x" << hdr18;
        if (gCpu.firstNullWriteBtCount() > 0) {
            const auto& nwBt = gCpu.firstNullWriteBt();
            nws << " bt=";
            for (size_t i = 0; i < gCpu.firstNullWriteBtCount(); ++i) {
                if (i > 0) nws << "<-";
                nws << "0x" << nwBt[i];
            }
        }
        const uint64_t nwPc = gCpu.firstNullWritePc();
        if (nwPc >= 0x18ULL && nwPc + 0x0CULL <= gCpu.memorySize()) {
            nws << " [pc-0x18:";
            for (int off = -0x18; off <= 0x08; off += 4) {
                uint32_t insn = 0;
                std::memcpy(&insn, gCpu.memoryBase() + nwPc + off, 4);
                nws << " " << std::setw(8) << std::setfill('0') << insn;
            }
            nws << std::setfill(' ') << "]";
        }
        const uint64_t nwLr = gCpu.firstNullWriteLr();
        if (nwLr >= 0x10ULL && nwLr + 0x08ULL <= gCpu.memorySize()) {
            nws << " [lr-0x10:";
            for (int off = -0x10; off <= 0x04; off += 4) {
                uint32_t insn = 0;
                std::memcpy(&insn, gCpu.memoryBase() + nwLr + off, 4);
                nws << " " << std::setw(8) << std::setfill('0') << insn;
            }
            nws << std::setfill(' ') << "]";
        }
        nws << std::dec << "\n";
        out += nws.str();
    }
    if (initTrapCount > 0 && gCpu.memoryBase()) {
        auto dumpWindow = [&](const char* label, uint64_t startPc, size_t count) {
            if (startPc + count * 4u > gCpu.memorySize()) return;
            std::ostringstream ds;
            ds << "  -> InitTrap code " << label << " @ 0x" << std::hex << startPc << ":";
            for (size_t i = 0; i < count; ++i) {
                uint32_t insn = 0;
                std::memcpy(&insn, gCpu.memoryBase() + startPc + i * 4u, 4);
                ds << " " << std::setw(8) << std::setfill('0') << insn;
            }
            ds << std::setfill(' ') << std::dec << "\n";
            out += ds.str();
        };
        dumpWindow("0x2ec8bf4", 0x2ec8bf4ULL, 16u);
        dumpWindow("0x11448", 0x11448ULL, 12u);
        dumpWindow("0x5f084", 0x5f084ULL, 12u);
        dumpWindow("0x707cc", 0x707ccULL, 12u);
        auto dumpGlobalU64 = [&](const char* label, uint64_t addr) {
            if (addr + 8u > gCpu.memorySize()) return;
            uint64_t val = 0;
            std::memcpy(&val, gCpu.memoryBase() + addr, 8);
            std::ostringstream gs;
            gs << "  -> InitTrap global " << label << "@0x" << std::hex << addr
               << " = 0x" << val << std::dec << "\n";
            out += gs.str();
        };
        auto dumpAscii = [&](const char* label, uint64_t addr) {
            if (addr + 4u > gCpu.memorySize()) return;
            std::string s;
            const size_t maxLen = std::min<size_t>(80u, gCpu.memorySize() - static_cast<size_t>(addr));
            for (size_t i = 0; i < maxLen; ++i) {
                const uint8_t c = gCpu.memoryBase()[addr + i];
                if (c == 0) break;
                s.push_back((c >= 32 && c < 127) ? static_cast<char>(c) : '.');
            }
            std::ostringstream ss;
            ss << "  -> InitTrap str " << label << "@0x" << std::hex << addr << std::dec
               << " = \"" << s << "\"\n";
            out += ss.str();
        };
        dumpGlobalU64("g_2ec8bb4_ptr", 0xe1f3950ULL);
        dumpGlobalU64("g_2ec8bb4_obj", 0xe1f3958ULL);
        dumpAscii("0xae62bda", 0xae62bdaULL);
        dumpAscii("0xace058a", 0xace058aULL);
        if (0x21a02360ULL + 24ULL <= gCpu.memorySize()) {
            const uint8_t* p = gCpu.memoryBase() + 0x21a02360ULL;
            uint64_t q0 = 0, q1 = 0, q2 = 0;
            std::memcpy(&q0, p + 0, 8);
            std::memcpy(&q1, p + 8, 8);
            std::memcpy(&q2, p + 16, 8);
            std::ostringstream ps;
            ps << "  -> InitTrap str21a02360(end): [0x" << std::hex << q0 << ",0x" << q1 << ",0x" << q2 << std::dec << "]\n";
            out += ps.str();
            if (q2 >= 0x1000ULL && q2 + 48ULL <= gCpu.memorySize()) dumpAscii("str21a02360_def", q2);
            if (q0 >= 0x1000ULL && q0 + 48ULL <= gCpu.memorySize()) dumpAscii("str21a02360_alt", q0);
        }
    }
    if (hleCtx.heapBigAllocCount > 0) {
        std::ostringstream bs;
        if (!hleCtx.bigAllocByLr.empty()) {
            auto lrStats = hleCtx.bigAllocByLr;
            std::sort(lrStats.begin(), lrStats.end(), [](const loko2k::BigAllocCallerStat& a, const loko2k::BigAllocCallerStat& b) {
                return a.count > b.count;
            });
            bs << "--- Big allocs (>=1MB) by caller LR ---\n";
            const size_t n = std::min<size_t>(8u, lrStats.size());
            for (size_t i = 0; i < n; ++i) {
                bs << "  LR=0x" << std::hex << lrStats[i].lr
                   << " sz=0x" << lrStats[i].size << std::dec
                   << " calls=" << lrStats[i].count
                   << " oom=" << lrStats[i].oomCount << "\n";
            }
        }
        if (!hleCtx.bigAllocByInit.empty()) {
            auto initStats = hleCtx.bigAllocByInit;
            std::sort(initStats.begin(), initStats.end(), [](const loko2k::BigAllocInitStat& a, const loko2k::BigAllocInitStat& b) {
                return a.count > b.count;
            });
            bs << "--- Big allocs (>=1MB) by phase/initFunc ---\n";
            const size_t n = std::min<size_t>(8u, initStats.size());
            for (size_t i = 0; i < n; ++i) {
                if (initStats[i].initIdx < 0) {
                    bs << "  LC_MAIN";
                } else {
                    const size_t idx = static_cast<size_t>(initStats[i].initIdx);
                    bs << "  init[" << idx << "]";
                    if (idx < mapRep.initFuncOffsets.size()) {
                        bs << "@0x" << std::hex << mapRep.initFuncOffsets[idx] << std::dec;
                    }
                }
                bs << ": calls=" << initStats[i].count
                   << " (" << (initStats[i].bytes / (1024ULL * 1024ULL)) << "MB)"
                   << " oom=" << initStats[i].oomCount << "\n";
            }
        }
        if (!hleCtx.bigAllocSamples.empty()) {
            bs << "--- Big alloc samples ---\n";
            for (const auto& s : hleCtx.bigAllocSamples) {
                bs << "  " << s << "\n";
            }
        }
        if (hleCtx.heapBigAllocCount >= 16ULL && hleCtx.heapLastBigCallerLr >= 0x90ULL &&
            hleCtx.heapLastBigCallerLr + 0x44ULL <= gCpu.memorySize()) {
            const uint64_t dumpStart = (hleCtx.heapLastBigCallerLr - 0x90ULL) & ~3ULL;
            const uint64_t dumpEnd = (hleCtx.heapLastBigCallerLr + 0x40ULL) & ~3ULL;
            const uint8_t* mem = gCpu.memoryBase();
            bs << "--- Code dump around lastBigLR=0x" << std::hex << hleCtx.heapLastBigCallerLr << " ---\n";
            for (uint64_t a = dumpStart; a <= dumpEnd && a + 4ULL <= gCpu.memorySize(); a += 16ULL) {
                bs << "  0x" << a << ":";
                for (uint64_t off = 0; off < 16ULL && a + off <= dumpEnd && a + off + 4ULL <= gCpu.memorySize(); off += 4ULL) {
                    uint32_t w = 0;
                    std::memcpy(&w, mem + a + off, 4);
                    bs << " " << std::setw(8) << std::setfill('0') << w;
                }
                bs << std::setfill(' ') << "\n";
            }
            bs << std::dec;
        }
        out += bs.str();
    }
    if (init0TimedOut && init0FinalPc >= 0x40ULL && init0FinalPc + 0x84ULL <= gCpu.memorySize()) {
        const uint64_t dumpStart = (init0FinalPc - 0x40ULL) & ~3ULL;
        const uint64_t dumpEnd = (init0FinalPc + 0x80ULL) & ~3ULL;
        const uint8_t* mem = gCpu.memoryBase();
        std::ostringstream d0;
        d0 << "--- Code dump around init[0] PC=0x" << std::hex << init0FinalPc
           << " (LR=0x" << init0FinalLr << ") ---\n";
        for (uint64_t a = dumpStart; a <= dumpEnd && a + 4ULL <= gCpu.memorySize(); a += 16ULL) {
            d0 << "  0x" << a << ":";
            for (uint64_t off = 0; off < 16ULL && a + off <= dumpEnd && a + off + 4ULL <= gCpu.memorySize(); off += 4ULL) {
                uint32_t w = 0;
                std::memcpy(&w, mem + a + off, 4);
                d0 << " " << std::setw(8) << std::setfill('0') << w;
            }
            d0 << std::setfill(' ') << "\n";
        }
        d0 << std::dec;
        out += d0.str();
    }
    if (pageSampleTotal > 0) {
        std::vector<std::pair<uint64_t, uint32_t>> activePages(pageSamples.begin(), pageSamples.end());
        std::sort(activePages.begin(), activePages.end(), [](const auto& a, const auto& b) {
            return a.second > b.second;
        });
        const size_t showN = std::min<size_t>(12u, activePages.size());
        std::ostringstream hs;
        hs << "--- Top hot 4KB code pages (" << pageSampleTotal << " samples, "
           << activePages.size() << " uniq";
        if (pageSampleOverflow > 0) hs << ", " << pageSampleOverflow << " unbucketed";
        hs << ") ---\n";
        for (size_t k = 0; k < showN; ++k) {
            const double pct = (100.0 * static_cast<double>(activePages[k].second)) / static_cast<double>(pageSampleTotal);
            hs << "  0x" << std::hex << activePages[k].first << std::dec
               << ": " << activePages[k].second << " (" << std::fixed << std::setprecision(1) << pct << "%)\n";
        }
        out += hs.str();
        auto printPageBuckets = [&](const char* label, uint64_t pageBase, const std::array<uint32_t, 64>& buckets) {
            std::vector<std::pair<uint64_t, uint32_t>> active;
            for (size_t bi = 0; bi < buckets.size(); ++bi) {
                if (buckets[bi] > 0) {
                    active.emplace_back(pageBase + (static_cast<uint64_t>(bi) << 6), buckets[bi]);
                }
            }
            if (active.empty()) return;
            std::sort(active.begin(), active.end(), [](const auto& a, const auto& b) {
                return a.second > b.second;
            });
            std::ostringstream bs;
            bs << "  " << label << " (64B buckets):";
            const size_t showB = std::min<size_t>(8u, active.size());
            for (size_t k = 0; k < showB; ++k) {
                bs << " 0x" << std::hex << active[k].first << "=" << std::dec << active[k].second;
            }
            bs << "\n";
            out += bs.str();
        };
        printPageBuckets("Hot 0x31b", 0x31b000ULL, hot31bBuckets);
        printPageBuckets("Hot 0x35e", 0x35e000ULL, hot35eBuckets);
        printPageBuckets("Hot 0x16", 0x16000ULL, hot16kBuckets);
        printPageBuckets("Hot 0x360", 0x360000ULL, hot360Buckets);
        printPageBuckets("Hot 0x3c", 0x3c000ULL, hot3cBuckets);
        printPageBuckets("Hot 0x128", 0x128000ULL, hot128Buckets);
        printPageBuckets("Hot 0x318f", 0x318f000ULL, hot318fBuckets);
        printPageBuckets("Hot 0x3190", 0x3190000ULL, hot3190Buckets);
        printPageBuckets("Hot 0x15", 0x15000ULL, hot15kBuckets);
        printPageBuckets("Hot 0x347", 0x347000ULL, hot347Buckets);
        if (!hot6cSamples.empty()) {
            std::vector<std::pair<uint64_t, uint32_t>> h6c(hot6cSamples.begin(), hot6cSamples.end());
            std::sort(h6c.begin(), h6c.end(), [](const auto& a, const auto& b) {
                return a.second > b.second;
            });
            std::ostringstream h6s;
            h6s << "  Hot 0x6c-0x6f (64B buckets):";
            const size_t show6 = std::min<size_t>(8u, h6c.size());
            for (size_t k = 0; k < show6; ++k) {
                h6s << " 0x" << std::hex << h6c[k].first << "=" << std::dec << h6c[k].second;
            }
            h6s << "\n";
            out += h6s.str();
        }
    }
    std::vector<std::pair<uint32_t, uint64_t>> symVec;
    for (size_t i = 0; i < mainSymCounts.size(); ++i) {
        if (mainSymCounts[i] > 0) {
            symVec.emplace_back(static_cast<uint32_t>(i), mainSymCounts[i]);
        }
    }
    if (!symVec.empty()) {
        std::sort(symVec.begin(), symVec.end(), [](const auto& a, const auto& b) {
            return a.second > b.second;
        });
        std::ostringstream ss;
        ss << "--- Top HLE imports (LC_MAIN) ---\n";
        const size_t n = std::min<size_t>(12u, symVec.size());
        for (size_t i = 0; i < n; ++i) {
            const uint32_t ord = symVec[i].first;
            const std::string sname = (ord < img.chainedImports.size() && !img.chainedImports[ord].name.empty())
                ? img.chainedImports[ord].name : ("ord#" + std::to_string(ord));
            ss << "  " << sname << ": " << symVec[i].second << "\n";
        }
        const uint64_t lx16 = gCpu.state().x[16];
        if ((lx16 & 0xFFFF000000000000ULL) == 0x8010000000000000ULL) {
            const uint32_t ord = static_cast<uint32_t>(lx16 & 0xFFFFFFULL);
            const std::string sname = (ord < img.chainedImports.size() && !img.chainedImports[ord].name.empty())
                ? img.chainedImports[ord].name : ("ord#" + std::to_string(ord));
            ss << "  Last X16: " << sname << " (0x" << std::hex << lx16 << std::dec << ")\n";
        }
        ss << "  Split(main/wk): machTid=" << mainMachTidCalls << "/" << wkMachTidCalls
           << " getTime=" << mainGetTimeCalls << "/" << wkGetTimeCalls
           << " bcast=" << mainBcastCalls << "/" << wkBcastCalls
           << " msgSend=" << mainMsgSendCalls << "/" << wkMsgSendCalls << "\n";
        if (stubBzeroPc != 0ULL || stubGtodPc != 0ULL || stubClkNsPc != 0ULL || stubMsgSendPc != 0ULL) {
            ss << "  HotStubs: bzero=0x" << std::hex << stubBzeroPc
               << " gtod=0x" << stubGtodPc
               << " clkNs=0x" << stubClkNsPc
               << " msgSend=0x" << stubMsgSendPc << std::dec << "\n";
        }
        if (mtxMissLrUsed > 0) {
            std::vector<MtxMissLrEntry> mlr(mtxMissLrTable.begin(), mtxMissLrTable.begin() + mtxMissLrUsed);
            std::sort(mlr.begin(), mlr.end(), [](const auto& a, const auto& b) {
                return a.count > b.count;
            });
            ss << "  MtxMissLR:";
            const size_t showM = std::min<size_t>(8u, mlr.size());
            for (size_t i = 0; i < showM; ++i) {
                ss << " 0x" << std::hex << mlr[i].lr << "=" << std::dec << mlr[i].count
                   << "(m=0x" << std::hex << mlr[i].sampleMtx << std::dec << ")";
            }
            ss << "\n";
        }
        out += ss.str();
    }
    if (!hleCtx.spawnedThreads.empty()) {
        std::ostringstream ps;
        ps << "--- Spawned pthread workers (" << hleCtx.spawnedThreads.size()
           << ", totalWorkerSteps=" << workerStepsTotal << ") ---\n";
        const size_t showT = std::min<size_t>(24u, hleCtx.spawnedThreads.size());
        for (size_t i = 0; i < showT; ++i) {
            const auto& rec = hleCtx.spawnedThreads[i];
            const char* stName = (rec.state == 2) ? "DONE"
                : (rec.state == 3 ? "TRAP"
                : (rec.state == 4 ? "WAIT"
                : (rec.stepsExecuted >= workerSpinCapFor(rec) ? "CAP"
                : (rec.state == 1 ? "RUN" : "QUEUE"))));
            ps << "  #" << i << " [" << stName << "] ";
            if (!rec.threadName.empty()) ps << "\"" << rec.threadName << "\" ";
            ps << "steps=" << rec.stepsExecuted << " y=" << rec.yieldCount
               << " wk=" << rec.wakeCount
               << " pc=0x" << std::hex << rec.lastPc
               << " fn=0x" << rec.startFn
               << " arg=0x" << rec.arg;
            if (rec.waitingOn != 0) ps << " on=0x" << rec.waitingOn;
            ps << std::dec;
            if (!rec.trapReason.empty()) ps << " (" << rec.trapReason << ")";
            ps << "\n";
        }
        out += ps.str();
    }
    if (!hleCtx.condSyncLog.empty() || hleCtx.lastMainCondAddr != 0) {
        std::ostringstream cs;
        cs << "--- Condvar sync trace (" << hleCtx.condSyncLog.size() << " samples";
        if (hleCtx.lastMainCondAddr != 0) {
            cs << ", lastMainCond=0x" << std::hex << hleCtx.lastMainCondAddr
               << " mtx=0x" << hleCtx.lastMainCondMutexAddr << std::dec;
        }
        cs << ") ---\n";
        for (const auto& line : hleCtx.condSyncLog) {
            cs << "  " << line << "\n";
        }
        out += cs.str();
    }
    if (hitStepBudget) {
        const uint8_t* mem = gCpu.memoryBase();
        const size_t msz = gCpu.memorySize();
        auto dumpRange = [&](const char* label, uint64_t startAddr, uint64_t endAddr) {
            if (startAddr < 4ULL || endAddr <= startAddr || endAddr + 4ULL > msz) return;
            std::ostringstream cd;
            cd << "--- " << label << " (0x" << std::hex << startAddr << "..0x" << endAddr << ") ---\n";
            for (uint64_t a = startAddr; a <= endAddr && a + 4ULL <= msz; a += 16ULL) {
                cd << "  0x" << a << ":";
                for (uint64_t off = 0; off < 16ULL && a + off <= endAddr && a + off + 4ULL <= msz; off += 4ULL) {
                    uint32_t w = 0;
                    std::memcpy(&w, mem + a + off, 4);
                    cd << " " << std::setw(8) << std::setfill('0') << w;
                }
                cd << std::setfill(' ') << "\n";
            }
            out += cd.str();
        };
        const uint64_t stopPc = gCpu.state().pc & ~3ULL;
        if (stopPc >= 0x20ULL) dumpRange("Spin PC dump", stopPc - 0x20ULL, stopPc + 0x30ULL);
        if (firstPthreadFn >= 0x4ULL) dumpRange("pthread worker entry", firstPthreadFn & ~3ULL, (firstPthreadFn & ~3ULL) + 0x40ULL);
        dumpRange("Main wait helper", 0x1282f0ULL, 0x128380ULL);
        dumpRange("Main caller 0x24dc40", 0x24dc40ULL, 0x24dcb0ULL);
        dumpRange("DebugMsg spin 0x15a50", 0x15a50ULL, 0x15a90ULL);
        dumpRange("InitNullW PC 0x24d2b0", 0x24d2b0ULL, 0x24d310ULL);
        dumpRange("SubCtor 0x24d270", 0x24d270ULL, 0x24d2b4ULL);
        dumpRange("VCMutexLock 0x15b3c", 0x15b3cULL, 0x15bc0ULL);
        dumpRange("VCMutexUnlock 0x15a90", 0x15a90ULL, 0x15ae0ULL);
        dumpRange("MainLoop mid 0x2b6290", 0x2b6290ULL, 0x2b62d4ULL);
        dumpRange("InitNullW LR 0x2b9490", 0x2b9490ULL, 0x2b94e0ULL);
        dumpRange("JobMgr ctor 0x24da34", 0x24da34ULL, 0x24dab0ULL);
        dumpRange("PumpJobs entry 0x2b5dd0", 0x2b5dd0ULL, 0x2b5e20ULL);
        dumpRange("MainLoop head 0x2b5ea0", 0x2b5ea0ULL, 0x2b5f20ULL);
        dumpRange("MainLoop tail 0x2b62d0", 0x2b62d0ULL, 0x2b6340ULL);
        dumpRange("MainCaller 0x2eef210", 0x2eef210ULL, 0x2eef2a0ULL);
        dumpRange("Caller 0x2eef380", 0x2eef380ULL, 0x2eef410ULL);
        dumpRange("Caller 0x2ecb060", 0x2ecb060ULL, 0x2ecb0e0ULL);
        dumpRange("CondWaitHelper 0x16000", 0x16000ULL, 0x16050ULL);
        dumpRange("CondWaitHelper tail 0x16048", 0x16048ULL, 0x160e0ULL);
        dumpRange("Caller 0x71ca0", 0x71ca0ULL, 0x71d40ULL);
        dumpRange("MainCaller head 0x2eef1c0", 0x2eef1c0ULL, 0x2eef214ULL);
        dumpRange("Caller 0x2d8f820", 0x2d8f820ULL, 0x2d8f870ULL);
        dumpRange("Caller 0x18ed40", 0x18ed40ULL, 0x18ed90ULL);
        dumpRange("JobMgr ctor body 0x24d310", 0x24d310ULL, 0x24d370ULL);
        dumpRange("Init28 PC 0x6def0", 0x6def0ULL, 0x6df40ULL);
        dumpRange("Init28 LR 0x6eab0", 0x6eab0ULL, 0x6eb00ULL);
        dumpRange("Init53 PC 0x27500", 0x27500ULL, 0x27550ULL);
        dumpRange("Init53 LR 0x25960", 0x25960ULL, 0x259b0ULL);
        dumpRange("Caller 0x3d280", 0x3d280ULL, 0x3d2c0ULL);
        dumpRange("Caller 0x25440", 0x25440ULL, 0x25490ULL);
        dumpRange("D3Lock 0xe8acb0", 0xe8acb0ULL, 0xe8ad30ULL);
        dumpRange("D3Caller 0x2ecae40", 0x2ecae40ULL, 0x2ecaec0ULL);
        dumpRange("Trap6a3c4 0x6a380", 0x6a380ULL, 0x6a3e0ULL);
        dumpRange("Trap6a3c4 LR 0x184a40", 0x184a40ULL, 0x184a90ULL);
        dumpRange("Trap6a3c4 C2 0x1850b0", 0x1850b0ULL, 0x185120ULL);
        dumpRange("NullW304c 0x304c830", 0x304c830ULL, 0x304c890ULL);
        dumpRange("Init53 4M 0x3c910", 0x3c910ULL, 0x3c960ULL);
        dumpRange("Render 0x1eab90", 0x1eab90ULL, 0x1eac00ULL);
        dumpRange("Render 0x247cb0", 0x247cb0ULL, 0x247d00ULL);
        dumpRange("Render 0x2b5000", 0x2b5000ULL, 0x2b5060ULL);
        dumpRange("Trap6a3c4 entry 0x6a350", 0x6a350ULL, 0x6a388ULL);
        dumpRange("Trap6a3c4 pro 0x184a00", 0x184a00ULL, 0x184a44ULL);
        dumpRange("Trap6a3c4 alloc 0x2ec94c0", 0x2ec94c0ULL, 0x2ec9510ULL);
        dumpRange("NullW 0x3043dd0", 0x3043dd0ULL, 0x3043e10ULL);
        dumpRange("Mtx208 clr 0x46400", 0x46400ULL, 0x46450ULL);
        dumpRange("CondWaitHelper ret 0x160e0", 0x160e0ULL, 0x16150ULL);
        dumpRange("Render outer 0x2b4ed0", 0x2b4ed0ULL, 0x2b4f40ULL);
        dumpRange("Render next 0x238640", 0x238640ULL, 0x2386a0ULL);
        dumpRange("DbgMsg cap 0x16300", 0x16300ULL, 0x16350ULL);
        dumpRange("Render body 0x2b4f30", 0x2b4f30ULL, 0x2b4f90ULL);
        dumpRange("MainLoop body 0x2b5f30", 0x2b5f30ULL, 0x2b5f70ULL);
        dumpRange("WaitExit 0x2eef290", 0x2eef290ULL, 0x2eef2d0ULL);
        dumpRange("AppState 98b0 clr 0x2b72b8", 0x2b72b8ULL, 0x2b73b0ULL);
        dumpRange("AppState 8d88 chk 0x2b5c90", 0x2b5c90ULL, 0x2b5ce0ULL);
        dumpRange("AppState 8d88 ref 0x2b3950", 0x2b3950ULL, 0x2b39a0ULL);
        dumpRange("DbgMsg 0x47240", 0x47240ULL, 0x472a0ULL);
        dumpRange("Init1295 0x33b6e30", 0x33b6e30ULL, 0x33b6e80ULL);
        dumpRange("ProtoFail 0x3371640", 0x3371640ULL, 0x33716c0ULL);
        dumpRange("ProtoAdd 0x3399aa0", 0x3399aa0ULL, 0x3399b60ULL);
        dumpRange("ProtoThrow 0x33f2490", 0x33f2490ULL, 0x33f2530ULL);
        dumpRange("ProtoCaller 0x33f29f0", 0x33f29f0ULL, 0x33f2a70ULL);
        dumpRange("PumpJobs mid 0x2b5e20", 0x2b5e20ULL, 0x2b5ea8ULL);
        dumpRange("AppState wake 0x2b49a4", 0x2b49a4ULL, 0x2b4a10ULL);
        dumpRange("AppState 8d88 pre 0x2b5c50", 0x2b5c50ULL, 0x2b5c94ULL);
        dumpRange("AppState 98b0 pre 0x2b7270", 0x2b7270ULL, 0x2b72bcULL);
        dumpRange("StrResize caller 0x3416e60", 0x3416e60ULL, 0x3416ee0ULL);
        dumpRange("AppState 8d88 incHead 0x2b5840", 0x2b5840ULL, 0x2b58a4ULL);
        dumpRange("AppState 8d88 inc 0x2b58a0", 0x2b58a0ULL, 0x2b5910ULL);
        dumpRange("AppState 8d88 decCaller 0x19fe40", 0x19fe40ULL, 0x19fe90ULL);
        dumpRange("AppState 8d88 chk 0x2b53b0", 0x2b53b0ULL, 0x2b5410ULL);
        dumpRange("AppState 8d88 chk 0x2b75d0", 0x2b75d0ULL, 0x2b7630ULL);
        dumpRange("AppState 98b0 entry 0x2b7200", 0x2b7200ULL, 0x2b7274ULL);
        dumpRange("AppState 8d88 entry 0x2b57e0", 0x2b57e0ULL, 0x2b5844ULL);
        dumpRange("MainCaller sub 0x2b6450", 0x2b6450ULL, 0x2b64a0ULL);
        dumpRange("Render wait 0x247908", 0x247908ULL, 0x247968ULL);
        dumpRange("RenderThread q 0x23ed00", 0x23ed00ULL, 0x23ed9cULL);
        dumpRange("c66d0b8 writer 0x2b4ce0", 0x2b4ce0ULL, 0x2b4e84ULL);
        dumpRange("RenderThread dispatch 0x247980", 0x247980ULL, 0x2479e0ULL);
        dumpRange("RenderThread op7 0x249d10", 0x249d10ULL, 0x249d90ULL);
        dumpRange("VCBoot_GlView 0xd7c0", 0xd7c0ULL, 0xd8a0ULL);
        dumpRange("VCBoot_GlView layoutSubviews 0xdc7c", 0xdc7cULL, 0xdd20ULL);
        dumpRange("VCBoot_GlView startAnimation 0xe3ec", 0xe3ecULL, 0xe450ULL);
        dumpRange("VCBoot_GlView setDrawableSize 0xe500", 0xe500ULL, 0xe560ULL);
        dumpRange("GCD sync 0xd90c", 0xd90cULL, 0xd980ULL);
        dumpRange("VCGlobalAsync 0x315a520", 0x315a520ULL, 0x315a590ULL);
        dumpRange("MainBT 0x784e0", 0x784e0ULL, 0x785b0ULL);
        dumpRange("MainBT 0x2995f0", 0x2995f0ULL, 0x299650ULL);
        dumpRange("MainBT 0x31cc550", 0x31cc550ULL, 0x31cc5c0ULL);
        dumpRange("MainBT 0x26de300", 0x26de300ULL, 0x26de370ULL);
        dumpRange("MainBT 0x18af10", 0x18af10ULL, 0x18afd4ULL);
        dumpRange("PlayBundleMovie 0xd244", 0xd244ULL, 0xd2a8ULL);
        dumpRange("PlayMovieHelper 0xcfb0", 0xcfb0ULL, 0xd060ULL);
        dumpRange("PlayMovieHelper tail 0xd060", 0xd060ULL, 0xd150ULL);
        dumpRange("MoviePlayerView init 0xe84c", 0xe84cULL, 0xe8e0ULL);
        dumpRange("MoviePlayerView startDL 0xe8e0", 0xe8e0ULL, 0xe940ULL);
        dumpRange("VCGlobalAsync postADDP 0x315a560", 0x315a560ULL, 0x315a5c0ULL);
        dumpRange("VCGlobalAsync UQADD 0x315ea70", 0x315ea70ULL, 0x315eae0ULL);
        dumpRange("MoviePlayBlock 0xd158", 0xd158ULL, 0xd1a0ULL);
        dumpRange("MovieHelper 0xeb50", 0xeb50ULL, 0xec60ULL);
        dumpRange("VCGlobalAsync 0x315eb00", 0x315eb00ULL, 0x315eb70ULL);
        dumpRange("VCGlobalAsync 0x315eb60", 0x315eb60ULL, 0x315ec10ULL);
        dumpRange("VCGlobalAsync 0x315a5c0", 0x315a5c0ULL, 0x315a660ULL);
        dumpRange("MovieLoadBlock 0xf054", 0xf054ULL, 0xf150ULL);
        dumpRange("0x2b73a0 caller", 0x2b73a0ULL, 0x2b7468ULL);
        dumpRange("playerItemDidReachEnd 0xefc8", 0xefc8ULL, 0xf010ULL);
        dumpRange("MovieVC stopPlay 0xec10", 0xec10ULL, 0xec50ULL);
        dumpRange("MainSleep 0x24dce0", 0x24dce0ULL, 0x24dd40ULL);
        dumpRange("updateMoviePlayer 0xd1b8", 0xd1b8ULL, 0xd244ULL);
        dumpRange("MainBT 0x31cc5b8", 0x31cc5b8ULL, 0x31cc630ULL);
        dumpRange("MainBT 0x31cb820", 0x31cb820ULL, 0x31cb8b0ULL);
        dumpRange("MainBT 0x2ecb140", 0x2ecb140ULL, 0x2ecb1d0ULL);
        dumpRange("BootHelperRender 0x264240", 0x264240ULL, 0x2642c0ULL);
        dumpRange("Worker18 0x30c5330", 0x30c5330ULL, 0x30c5390ULL);
        dumpRange("Worker19 0x304cd50", 0x304cd50ULL, 0x304cdb0ULL);
        dumpRange("VCAUDIO3 0x182ee0", 0x182ee0ULL, 0x182f40ULL);
        dumpRange("CRC32 fn 0x31cb0", 0x31cb0ULL, 0x31d30ULL);
        dumpRange("MainBT 0x1a81070", 0x1a81070ULL, 0x1a810c0ULL);
        dumpRange("MainBT 0x1a82990", 0x1a82990ULL, 0x1a829f0ULL);
        dumpRange("MainBT 0x31a0660", 0x31a0660ULL, 0x31a06b0ULL);
        dumpRange("MainBT 0x31a1610", 0x31a1610ULL, 0x31a1670ULL);
        dumpRange("MainBT 0x131e20", 0x131e20ULL, 0x131e80ULL);
        dumpRange("MainBT 0x2aeb60", 0x2aeb60ULL, 0x2aebc0ULL);
        dumpRange("MainBT 0x2c0ec0", 0x2c0ec0ULL, 0x2c0f20ULL);
        dumpRange("MainBT 0x2c0890", 0x2c0890ULL, 0x2c08f0ULL);
        dumpRange("MainBT 0x1e70b0", 0x1e70b0ULL, 0x1e7110ULL);
        dumpRange("MainBT 0x2c4e40", 0x2c4e40ULL, 0x2c4ea0ULL);
        dumpRange("MainBT 0x295870", 0x295870ULL, 0x2958d0ULL);
        dumpRange("Hot318f head 0x318f3e8", 0x318f3e8ULL, 0x318f4d0ULL);
        dumpRange("Hot318f mid 0x318f4d0", 0x318f4d0ULL, 0x318f5c0ULL);
        dumpRange("Hot318f tail 0x318f5c0", 0x318f5c0ULL, 0x318f6b0ULL);
        dumpRange("Hot318f matchA 0x318f6b0", 0x318f6b0ULL, 0x318f7a0ULL);
        dumpRange("Hot318f matchB 0x318f7a0", 0x318f7a0ULL, 0x318f850ULL);
        dumpRange("Hot3190 0x3190c60", 0x3190c60ULL, 0x3190cf0ULL);
        dumpRange("Hot31b head 0x31b2c0", 0x31b2c0ULL, 0x31b3a0ULL);
        dumpRange("Hot31b mid 0x31b3a0", 0x31b3a0ULL, 0x31b480ULL);
        dumpRange("Hot31b tail 0x31b480", 0x31b480ULL, 0x31b530ULL);
        dumpRange("Worker18 head 0x30c5280", 0x30c5280ULL, 0x30c5334ULL);
        dumpRange("PoolMtxTramp 0x3602a0", 0x3602a0ULL, 0x3602d8ULL);
        dumpRange("PoolVecPush 0x31b620", 0x31b620ULL, 0x31b670ULL);
        dumpRange("Hot35e540", 0x35e540ULL, 0x35e630ULL);
        dumpRange("Hot16df0", 0x16df0ULL, 0x16e70ULL);
        dumpRange("Hot3607f0", 0x3607f0ULL, 0x360850ULL);
        dumpRange("Hot360d30", 0x360d30ULL, 0x360d80ULL);
        dumpRange("Hot16dc0", 0x16dc0ULL, 0x16e00ULL);
        dumpRange("Hot35e740", 0x35e740ULL, 0x35e810ULL);
        dumpRange("Hot35e940", 0x35e940ULL, 0x35ea40ULL);
        dumpRange("MainLoop350060", 0x350060ULL, 0x350120ULL);
        dumpRange("Hot35e500", 0x35e500ULL, 0x35e548ULL);
        dumpRange("Hot35e710", 0x35e710ULL, 0x35e748ULL);
        dumpRange("Hot35ea40", 0x35ea40ULL, 0x35ea68ULL);
        auto dumpTopBucket = [&](const char* label, uint64_t pageBase, const std::array<uint32_t, 64>& buckets) {
            size_t bestIdx = 0u;
            uint32_t bestCnt = 0u;
            for (size_t bi = 0u; bi < buckets.size(); ++bi) {
                if (buckets[bi] > bestCnt) {
                    bestCnt = buckets[bi];
                    bestIdx = bi;
                }
            }
            if (bestCnt > 0u) {
                const uint64_t s = pageBase + (static_cast<uint64_t>(bestIdx) << 6);
                const uint64_t dStart = (s >= pageBase + 0x20ULL) ? (s - 0x20ULL) : pageBase;
                dumpRange(label, dStart, dStart + 0x80ULL);
            }
        };
        dumpTopBucket("Hot3cTop", 0x3c000ULL, hot3cBuckets);
        dumpTopBucket("Hot128Top", 0x128000ULL, hot128Buckets);
        dumpTopBucket("Hot318fTop", 0x318f000ULL, hot318fBuckets);
        dumpTopBucket("Hot3190Top", 0x3190000ULL, hot3190Buckets);
        dumpTopBucket("Hot15Top", 0x15000ULL, hot15kBuckets);
        dumpTopBucket("Hot347Top", 0x347000ULL, hot347Buckets);
        auto dumpObjcClassMethods = [&](const char* label, uint64_t clsPtr) {
            if (clsPtr == 0 || (clsPtr & (1ULL << 63)) != 0 || clsPtr + 40ULL > msz) return;
            uint64_t gBits = 0, gBaseMethods = 0;
            std::memcpy(&gBits, mem + clsPtr + 32ULL, 8);
            const uint64_t gRo = gBits & 0x00007FFFFFFFFFF8ULL;
            if (gRo == 0 || gRo + 40ULL > msz) return;
            std::memcpy(&gBaseMethods, mem + gRo + 32ULL, 8);
            if (gBaseMethods == 0 || gBaseMethods + 8ULL > msz) return;
            uint32_t ef = 0, cnt = 0;
            std::memcpy(&ef, mem + gBaseMethods, 4);
            std::memcpy(&cnt, mem + gBaseMethods + 4ULL, 4);
            const bool isSmall = (ef & 0x80000000u) != 0;
            const uint32_t es = ef & 0xFFFCu;
            if (cnt == 0 || cnt > 256u || es < (isSmall ? 12u : 24u)) return;
            std::ostringstream gms;
            gms << "--- " << label << " methods (" << cnt << ", cls=0x" << std::hex << clsPtr << ") ---\n";
            for (uint32_t mi = 0; mi < cnt; ++mi) {
                const uint64_t ea = gBaseMethods + 8ULL + static_cast<uint64_t>(mi) * es;
                if (ea + es > msz) break;
                std::string mname;
                uint64_t mimp = 0;
                if (isSmall) {
                    int32_t rn = 0, ri = 0;
                    std::memcpy(&rn, mem + ea, 4);
                    std::memcpy(&ri, mem + ea + 8ULL, 4);
                    const uint64_t sra = static_cast<uint64_t>(static_cast<int64_t>(ea) + rn);
                    mimp = static_cast<uint64_t>(static_cast<int64_t>(ea + 8ULL) + ri);
                    if (sra + 8ULL <= msz) {
                        uint64_t np = 0;
                        std::memcpy(&np, mem + sra, 8);
                        mname = readGuestCString(mem, msz, np, 96);
                    }
                } else {
                    uint64_t np = 0;
                    std::memcpy(&np, mem + ea, 8);
                    std::memcpy(&mimp, mem + ea + 16ULL, 8);
                    mname = readGuestCString(mem, msz, np, 96);
                }
                gms << "  " << mname << "=0x" << std::hex << mimp;
                if ((mi & 3u) == 3u || mi + 1u == cnt) gms << "\n";
            }
            gms << std::dec;
            out += gms.str();
        };
        dumpObjcClassMethods("VCBoot_GlView", glViewClsPtr);
        dumpObjcClassMethods("VCBoot_MoviePlayerView", movieViewClsPtr);
        dumpObjcClassMethods("VCBoot_MoviePlayerViewController", movieVcClsPtr);
        {
            uint64_t scanEnd = 0x04000000ULL;
            for (const auto& seg : img.segments) {
                if (seg.name == "__TEXT" && seg.vmSize > 0) {
                    scanEnd = std::min<uint64_t>(seg.vmSize, 0x0B000000ULL);
                    break;
                }
            }
            if (scanEnd > msz) scanEnd = msz;
            struct XrefTarget { const char* name; int hits; std::string lines; };
            XrefTarget mov8d88  = {"+0x8d88 MOVZ(all)", 0, ""};
            XrefTarget mov98b0  = {"+0x98b0 MOVZ(all)", 0, ""};
            XrefTarget add8d88  = {"+0x8000+0xd88", 0, ""};
            XrefTarget add98b0  = {"+0x9000+0x8b0", 0, ""};
            XrefTarget bl5c90   = {"BL 0x2b5c80..98", 0, ""};
            XrefTarget bl72b8   = {"BL 0x2b7280..c0", 0, ""};
            XrefTarget bl2b58dc = {"BL 0x2b58b0..dc", 0, ""};
            XrefTarget xC66d0b8 = {"ADRP 0xc66d000+0xb8", 0, ""};
            XrefTarget xC66d0bc = {"ADRP 0xc66d000+0xb0/b4/bc", 0, ""};
            XrefTarget bl7200   = {"BL 0x2b7180..204", 0, ""};
            XrefTarget bl4ce0   = {"BL 0x2b4c80..d10", 0, ""};
            XrefTarget bl4d30   = {"BL 0x2b4d2c..d74", 0, ""};
            XrefTarget bl4d78   = {"BL 0x2b4d78..d94", 0, ""};
            XrefTarget b4d30    = {"B 0x2b4d28..d74", 0, ""};
            XrefTarget b72b8    = {"B 0x2b72b0..c8", 0, ""};
            XrefTarget p4d30    = {"ADRP 0x2b4000+0xd30", 0, ""};
            XrefTarget blGlv    = {"BL 0xd7c0..d868", 0, ""};
            XrefTarget pD804    = {"ADRP 0xd000+0x804", 0, ""};
            auto addHit = [&](XrefTarget& t, uint64_t a, uint32_t w, int limit) {
                if (t.hits >= limit) return;
                uint32_t p1 = 0, n1 = 0, n2 = 0, n3 = 0, n4 = 0;
                std::memcpy(&p1, mem + a - 4ULL, 4);
                std::memcpy(&n1, mem + a + 4ULL, 4);
                std::memcpy(&n2, mem + a + 8ULL, 4);
                std::memcpy(&n3, mem + a + 12ULL, 4);
                std::memcpy(&n4, mem + a + 16ULL, 4);
                std::ostringstream xs;
                xs << "  0x" << std::hex << a
                   << ": [" << std::setw(8) << std::setfill('0') << p1
                   << " *" << std::setw(8) << std::setfill('0') << w
                   << " " << std::setw(8) << std::setfill('0') << n1
                   << " " << std::setw(8) << std::setfill('0') << n2
                   << " " << std::setw(8) << std::setfill('0') << n3
                   << " " << std::setw(8) << std::setfill('0') << n4 << "]\n";
                t.lines += xs.str();
                t.hits++;
            };
            for (uint64_t a = 0x1000ULL; a + 20ULL <= scanEnd; a += 4ULL) {
                uint32_t w = 0;
                std::memcpy(&w, mem + a, 4);
                // 1. MOVZ Wd/Xd, #0x8d88 or #0x98b0
                if ((w & 0xFFE00000u) == 0x52800000u || (w & 0xFFE00000u) == 0xD2800000u) {
                    const uint32_t imm = (w >> 5) & 0xFFFFu;
                    if (imm == 0x8d88u) addHit(mov8d88, a, w, 16);
                    else if (imm == 0x98b0u) addHit(mov98b0, a, w, 16);
                }
                // 2. ADD Xd, Xn, #8/#9, LSL #12 followed by #0xd88/#0x8b0
                if ((w & 0xFFC00000u) == 0x91400000u) {
                    const uint32_t pageImm = (w >> 10) & 0xFFFu;
                    const uint32_t rd = w & 31u;
                    if (pageImm == 8u || pageImm == 9u) {
                        for (int k = 1; k <= 4; ++k) {
                            uint32_t nw = 0;
                            std::memcpy(&nw, mem + a + static_cast<uint64_t>(k) * 4ULL, 4);
                            if (((nw >> 5) & 31u) != rd) continue;
                            const uint32_t lo = (nw >> 10) & 0xFFFu;
                            if (pageImm == 8u &&
                                (((nw & 0xFFC00000u) == 0x91000000u && lo == 0xd88u) ||
                                 ((nw & 0xBF800000u) == 0xB9000000u && lo == 0x362u))) {
                                addHit(add8d88, a, w, 8);
                                break;
                            }
                            if (pageImm == 9u &&
                                (((nw & 0xFFC00000u) == 0x91000000u && lo == 0x8b0u) ||
                                 ((nw & 0xBF800000u) == 0x39000000u && lo == 0x8b0u))) {
                                addHit(add98b0, a, w, 8);
                                break;
                            }
                        }
                    }
                }
                // 3. BL targeting 0x2b5c80..98 or 0x2b7280..c0
                if ((w & 0xFC000000u) == 0x94000000u) {
                    int64_t imm26 = static_cast<int64_t>(w & 0x03FFFFFFu);
                    if (imm26 & 0x02000000LL) imm26 |= ~0x03FFFFFFLL;
                    const uint64_t tgt = static_cast<uint64_t>(static_cast<int64_t>(a) + (imm26 << 2));
                    if (tgt >= 0x2b5c80ULL && tgt <= 0x2b5c98ULL) addHit(bl5c90, a, w, 8);
                    else if (tgt >= 0x2b7280ULL && tgt <= 0x2b72c0ULL) addHit(bl72b8, a, w, 8);
                    else if (tgt >= 0x2b58b0ULL && tgt <= 0x2b58dcULL) addHit(bl2b58dc, a, w, 12);
                    else if (tgt >= 0x2b7180ULL && tgt <= 0x2b7204ULL) addHit(bl7200, a, w, 12);
                    else if (tgt >= 0x2b4c80ULL && tgt <= 0x2b4d10ULL) addHit(bl4ce0, a, w, 12);
                    else if (tgt >= 0x2b4d2cULL && tgt <= 0x2b4d74ULL) addHit(bl4d30, a, w, 12);
                    else if (tgt >= 0x2b4d78ULL && tgt <= 0x2b4d94ULL) addHit(bl4d78, a, w, 12);
                    else if (tgt >= 0xd7c0ULL && tgt <= 0xd868ULL) addHit(blGlv, a, w, 12);
                }
                // 3b. Unconditional B (tail-call) targeting 0x2b4d28..d74 or 0x2b72b0..c8
                if ((w & 0xFC000000u) == 0x14000000u) {
                    int64_t imm26 = static_cast<int64_t>(w & 0x03FFFFFFu);
                    if (imm26 & 0x02000000LL) imm26 |= ~0x03FFFFFFLL;
                    const uint64_t tgt = static_cast<uint64_t>(static_cast<int64_t>(a) + (imm26 << 2));
                    if (tgt >= 0x2b4d28ULL && tgt <= 0x2b4d74ULL) addHit(b4d30, a, w, 12);
                    else if (tgt >= 0x2b72b0ULL && tgt <= 0x2b72c8ULL) addHit(b72b8, a, w, 12);
                }
                // 4. ADRP Rd, 0xc66d000 followed by LDR/STR W at #0xb0/#0xb4/#0xb8/#0xbc
                if ((w & 0x9F000000u) == 0x90000000u) {
                    const uint32_t immlo = (w >> 29) & 3u;
                    const uint32_t immhi = (w >> 5) & 0x7FFFFu;
                    int64_t imm = static_cast<int64_t>((immhi << 2) | immlo);
                    if (imm & 0x100000LL) imm |= ~0x1FFFFFLL;
                    const uint64_t page = static_cast<uint64_t>(static_cast<int64_t>(a & ~0xFFFULL) + (imm << 12));
                    if (page == 0xc66d000ULL) {
                        const uint32_t rd = w & 31u;
                        for (int k = 1; k <= 5; ++k) {
                            uint32_t nw = 0;
                            std::memcpy(&nw, mem + a + static_cast<uint64_t>(k) * 4ULL, 4);
                            if (((nw >> 5) & 31u) != rd) continue;
                            const uint32_t lo = (nw >> 10) & 0xFFFu;
                            const bool isLdrStrW = ((nw & 0xBFC00000u) == 0xB9000000u) || ((nw & 0xBFC00000u) == 0xB9400000u);
                            const bool isAddImm = (nw & 0xFFC00000u) == 0x91000000u;
                            if ((isLdrStrW && lo == 0x2Eu) || (isAddImm && lo == 0xB8u)) {
                                addHit(xC66d0b8, a, w, 16);
                                break;
                            }
                            if ((isLdrStrW && (lo == 0x2Cu || lo == 0x2Du || lo == 0x2Fu)) ||
                                (isAddImm && (lo == 0xB0u || lo == 0xB4u || lo == 0xBCu))) {
                                addHit(xC66d0bc, a, w, 16);
                                break;
                            }
                        }
                    } else if (page == 0x2b4000ULL) {
                        const uint32_t rd = w & 31u;
                        for (int k = 1; k <= 4; ++k) {
                            uint32_t nw = 0;
                            std::memcpy(&nw, mem + a + static_cast<uint64_t>(k) * 4ULL, 4);
                            if (((nw >> 5) & 31u) != rd) continue;
                            if ((nw & 0xFFC00000u) == 0x91000000u && ((nw >> 10) & 0xFFFu) == 0xD30u) {
                                addHit(p4d30, a, w, 12);
                                break;
                            }
                        }
                    } else if (page == 0xd000ULL) {
                        const uint32_t rd = w & 31u;
                        for (int k = 1; k <= 4; ++k) {
                            uint32_t nw = 0;
                            std::memcpy(&nw, mem + a + static_cast<uint64_t>(k) * 4ULL, 4);
                            if (((nw >> 5) & 31u) != rd) continue;
                            if ((nw & 0xFFC00000u) == 0x91000000u && ((nw >> 10) & 0xFFFu) == 0x804u) {
                                addHit(pD804, a, w, 12);
                                break;
                            }
                        }
                    }
                }
            }
            out += "--- AppState wide xrefs & callers (full __TEXT) ---\n";
            const XrefTarget* allTargets[18] = {&mov8d88, &mov98b0, &add8d88, &add98b0, &bl5c90, &bl72b8, &bl2b58dc, &xC66d0b8, &xC66d0bc, &bl7200, &bl4ce0, &bl4d30, &bl4d78, &b4d30, &b72b8, &p4d30, &blGlv, &pD804};
            for (const auto* t : allTargets) {
                out += "  " + std::string(t->name) + " (" + std::to_string(t->hits) + " hits):\n" + t->lines;
            }
        }
        auto dumpQwords = [&](const char* label, uint64_t addr, uint64_t len) {
            if (addr < 0x1000ULL || addr + len > msz) return;
            std::ostringstream qd;
            qd << "--- RAM @ 0x" << std::hex << addr << " (" << label << ", " << std::dec << len << "B) ---\n" << std::hex;
            for (uint64_t off = 0; off < len; off += 32ULL) {
                qd << "  +0x" << std::setw(2) << std::setfill('0') << off << ":";
                for (uint64_t j = 0; j < 32ULL && off + j + 8ULL <= len; j += 8ULL) {
                    uint64_t qv = 0;
                    std::memcpy(&qv, mem + addr + off + j, 8);
                    qd << " " << std::setw(16) << std::setfill('0') << qv;
                }
                qd << std::setfill(' ') << "\n";
            }
            qd << std::dec;
            out += qd.str();
        };
        dumpQwords("g_JobMgr pre-0x40", 0x20034600ULL, 64ULL);
        dumpQwords("g_JobMgr head", 0x20034640ULL, 128ULL);
        dumpQwords("g_JobMgr tail", 0x200346a0ULL, 192ULL);
        dumpQwords("mtx 0x20800bc0", 0x20800bc0ULL, 128ULL);
        dumpQwords("obj 0x2003b650", 0x2003b650ULL, 96ULL);
        dumpQwords("mtx 0x2003b698", 0x2003b698ULL, 96ULL);
        dumpQwords("mtx 0xd3778f0", 0xd3778f0ULL, 96ULL);
        dumpQwords("g_Registry @0xc5abab0", 0xc5abab0ULL, 32ULL);
        if (0x2003b650ULL + 8ULL <= msz) {
            uint64_t vtbl3b = 0;
            std::memcpy(&vtbl3b, mem + 0x2003b650ULL, 8);
            if (vtbl3b >= 0x1000ULL && vtbl3b + 0x80ULL <= msz) {
                dumpQwords("obj 0x2003b650 vtbl", vtbl3b, 128ULL);
                uint64_t fn70 = 0;
                std::memcpy(&fn70, mem + vtbl3b + 0x70ULL, 8);
                std::ostringstream vfs;
                vfs << "  -> 0x2003b650 vtbl=0x" << std::hex << vtbl3b
                    << " fn[+0x70]=0x" << fn70 << std::dec << "\n";
                out += vfs.str();
                const uint64_t fn70Aligned = fn70 & ~3ULL;
                if (fn70Aligned >= 0x1000ULL && fn70Aligned + 0x80ULL <= msz) {
                    dumpRange("obj3b650 vtbl[0x70]", fn70Aligned, fn70Aligned + 0x70ULL);
                }
            }
        }
        if (hleCtx.mtx3bRingCount > 0 || hleCtx.mainMtx3bLockCount > 0 || hleCtx.mainMtxD3LockCount > 0) {
            auto formatRawBt = [](const loko2k::RawBtSnapshot& snap) -> std::string {
                std::ostringstream bs;
                bs << "tid=0x" << std::hex << snap.tid << " LR=0x" << snap.lr;
                for (uint8_t i = 0; i < snap.count; ++i) {
                    bs << " <- 0x" << snap.frames[i];
                }
                return bs.str();
            };
            std::ostringstream m3r;
            m3r << "--- Mutex 0x2003b698 LC_MAIN ring (last " << hleCtx.mtx3bRingCount
                << ", main3b L=" << hleCtx.mainMtx3bLockCount << "/U=" << hleCtx.mainMtx3bUnlockCount
                << ", mainD3 L=" << hleCtx.mainMtxD3LockCount << "/U=" << hleCtx.mainMtxD3UnlockCount << ") ---\n";
            const size_t startSlot = (hleCtx.mtx3bRingCount < 16u) ? 0u : hleCtx.mtx3bRingHead;
            for (size_t i = 0; i < hleCtx.mtx3bRingCount; ++i) {
                const auto& ev = hleCtx.mtx3bRing[(startSlot + i) & 15u];
                m3r << "  " << ev.op << " tid=0x" << std::hex << ev.tid
                    << " own=0x" << ev.ownerTid
                    << std::dec << " d=" << ev.depth
                    << " held=" << ev.held
                    << " lr=0x" << std::hex << ev.lr
                    << " clr=0x" << ev.callerLr << std::dec << "\n";
            }
            if (hleCtx.lastMainMtx3bBt.valid) m3r << "  -> lastMainLOCK(0x2003b698): " << formatRawBt(hleCtx.lastMainMtx3bBt) << "\n";
            if (hleCtx.lastMainMtx3bUnlockBt.valid) m3r << "  -> lastMainUNLOCK(0x2003b698): " << formatRawBt(hleCtx.lastMainMtx3bUnlockBt) << "\n";
            if (hleCtx.lastMainMtxD3Bt.valid) m3r << "  -> lastMainLOCK(0xd3778f0): " << formatRawBt(hleCtx.lastMainMtxD3Bt) << "\n";
            if (hleCtx.lastMainMtx208Bt.valid) m3r << "  -> lastMainLOCK(0x20800c08): " << formatRawBt(hleCtx.lastMainMtx208Bt) << "\n";
            if (hleCtx.lastWorkerMtx3bBt.valid) m3r << "  -> lastWorkerCONTEND(0x2003b698): " << formatRawBt(hleCtx.lastWorkerMtx3bBt) << "\n";
            out += m3r.str();
        }
        {
            uint64_t appStatePtr = 0;
            uint64_t jobMgrPtr = 0;
            if (0xbf5b5d8ULL + 8ULL <= msz) {
                std::memcpy(&appStatePtr, mem + 0xbf5b5d0ULL, 8);
                std::memcpy(&jobMgrPtr, mem + 0xbf5b5d8ULL, 8);
            }
            std::ostringstream aps;
            aps << "  -> Globals: g_AppState(*(0xbf5b5d0))=0x" << std::hex << appStatePtr
                << " g_JobMgr(*(0xbf5b5d8))=0x" << jobMgrPtr;
            if (appStatePtr >= 0x1000ULL && appStatePtr + 0x98b4ULL <= msz) {
                uint32_t f8d88 = 0, f8d98 = 0;
                uint8_t f9478 = 0, f98b0 = 0;
                std::memcpy(&f8d88, mem + appStatePtr + 0x8d88ULL, 4);
                std::memcpy(&f8d98, mem + appStatePtr + 0x8d98ULL, 4);
                f9478 = mem[appStatePtr + 0x9478ULL];
                f98b0 = mem[appStatePtr + 0x98b0ULL];
                aps << " | +0x8d88=" << std::dec << f8d88
                    << " +0x8d98(mainTid)=0x" << std::hex << f8d98
                    << " +0x9478=" << std::dec << static_cast<unsigned>(f9478)
                    << " +0x98b0(waitFlag)=" << static_cast<unsigned>(f98b0);
            }
            aps << "\n";
            out += aps.str();
            if (appStatePtr >= 0x1000ULL && appStatePtr + 0x98e0ULL <= msz) {
                dumpQwords("AppState+0x8d80", appStatePtr + 0x8d80ULL, 32ULL);
                dumpQwords("AppState+0x9880", appStatePtr + 0x9880ULL, 96ULL);
                uint32_t gd0b0 = 0, gd0b4 = 0, gd0b8 = 0, gd0bc = 0;
                uint32_t a94d0 = 0, a94d4 = 0, a9550 = 0;
                uint64_t a9558 = 0;
                if (0xc66d0c0ULL <= msz) {
                    std::memcpy(&gd0b0, mem + 0xc66d0b0ULL, 4);
                    std::memcpy(&gd0b4, mem + 0xc66d0b4ULL, 4);
                    std::memcpy(&gd0b8, mem + 0xc66d0b8ULL, 4);
                    std::memcpy(&gd0bc, mem + 0xc66d0bcULL, 4);
                }
                std::memcpy(&a94d0, mem + appStatePtr + 0x94d0ULL, 4);
                std::memcpy(&a94d4, mem + appStatePtr + 0x94d4ULL, 4);
                std::memcpy(&a9550, mem + appStatePtr + 0x9550ULL, 4);
                std::memcpy(&a9558, mem + appStatePtr + 0x9558ULL, 8);
                std::ostringstream pre;
                pre << "  -> 98b0 preconditions: c66d0b0=" << std::dec << gd0b0
                    << " c66d0b4=" << gd0b4
                    << " c66d0b8=" << gd0b8
                    << " c66d0bc=" << gd0bc
                    << " | app+94d0=" << a94d0
                    << " app+94d4=" << a94d4
                    << " app+9550=" << a9550
                    << " app+9558=0x" << std::hex << a9558 << "\n";
                out += pre.str();
            }
        }
        {
            const auto& msRef = (activeCoopIdx >= 0) ? mainSaved.cpu : gCpu.state();
            auto readF32 = [&](size_t idx) -> float {
                const uint32_t bits = static_cast<uint32_t>(msRef.v[idx].lo & 0xFFFFFFFFULL);
                float fv = 0.0f;
                std::memcpy(&fv, &bits, 4);
                return fv;
            };
            std::ostringstream mrs;
            mrs << "  -> Main loop regs: X19=0x" << std::hex << msRef.x[19]
                << " X20=0x" << msRef.x[20]
                << " X21=0x" << msRef.x[21]
                << " X22=0x" << msRef.x[22]
                << " X23=0x" << msRef.x[23] << std::dec
                << std::fixed << std::setprecision(4)
                << " S8=" << readF32(8)
                << " S9=" << readF32(9)
                << " S10=" << readF32(10) << "\n";
            const int dlState = (dlCoopWorkerIdx >= 0 && static_cast<size_t>(dlCoopWorkerIdx) < coopWorkers.size())
                ? coopWorkers[static_cast<size_t>(dlCoopWorkerIdx)].state : -1;
            const uint64_t dlSteps = (dlCoopWorkerIdx >= 0 && static_cast<size_t>(dlCoopWorkerIdx) < coopWorkers.size())
                ? hleCtx.spawnedThreads[coopWorkers[static_cast<size_t>(dlCoopWorkerIdx)].spawnIdx].stepsExecuted : 0ULL;
            const uint32_t mainHeld = (activeCoopIdx >= 0) ? mainSaved.heldMutexCount : hleCtx.currentHeldMutexCount;
            mrs << "  -> CADisplayLink state: idx=" << dlCoopWorkerIdx
                << " state=" << dlState
                << " dlSteps=" << dlSteps
                << " paused=" << (gRuntime.isDisplayLinkPaused() ? 1 : 0)
                << " nextTickMain=" << nextDlTickMainSteps
                << " mainSteps=" << mainStepsExecuted
                << " wkSteps=" << workerStepsTotal << "/" << kWorkerTotalCap
                << " mainHeldMtx=" << mainHeld
                << " sinceYield=" << stepsSinceMainYield
                << " tqDelta=" << (timeQueryCount - timeQueriesAtLastYield);
            int shownMtx = 0;
            for (const auto& kv : hleCtx.coopMutexes) {
                if (kv.second.ownerTid == 0x102ULL && kv.second.depth > 0) {
                    if (shownMtx == 0) mrs << " owned=";
                    else mrs << ",";
                    mrs << "0x" << std::hex << kv.first << "(d" << std::dec << kv.second.depth;
                    if (gCpu.memoryBase() && kv.first + 0x4CULL <= gCpu.memorySize()) {
                        uint32_t vcOwn = 0u, vcDep = 0u;
                        std::memcpy(&vcOwn, gCpu.memoryBase() + kv.first + 0x40ULL, 4u);
                        std::memcpy(&vcDep, gCpu.memoryBase() + kv.first + 0x44ULL, 4u);
                        mrs << ",vc=0x" << std::hex << vcOwn << "/d" << std::dec << vcDep;
                    }
                    mrs << ")";
                    if (++shownMtx >= 4) break;
                }
            }
            mrs << "\n";
            const int gState = (gcdCoopWorkerIdx >= 0 && static_cast<size_t>(gcdCoopWorkerIdx) < coopWorkers.size())
                ? coopWorkers[static_cast<size_t>(gcdCoopWorkerIdx)].state : -1;
            const uint64_t gSteps = (gcdCoopWorkerIdx >= 0 && static_cast<size_t>(gcdCoopWorkerIdx) < coopWorkers.size())
                ? hleCtx.spawnedThreads[coopWorkers[static_cast<size_t>(gcdCoopWorkerIdx)].spawnIdx].stepsExecuted : 0ULL;
            mrs << "  -> GCD state: enq=" << hleCtx.gcdEnqueueCount
                << " sync=" << hleCtx.gcdSyncRunCount
                << " asyncRun=" << hleCtx.gcdAsyncRunCount
                << " drop=" << hleCtx.gcdDropCount
                << " pending=" << hleCtx.gcdPendingBlocks.size()
                << " workerIdx=" << gcdCoopWorkerIdx
                << " state=" << gState
                << " steps=" << gSteps << "\n";
            mrs << "  -> NSNotification state: observers=" << hleCtx.notifObservers.size()
                << " posted=" << hleCtx.notifPostCount
                << " dispatched=" << hleCtx.notifDispatchCount
                << " dropped=" << hleCtx.notifDropCount
                << " pending=" << hleCtx.pendingNotifs.size() << "\n";
            size_t activeTimers = 0;
            for (const auto& tr : hleCtx.timers) {
                if (tr.valid && tr.scheduled) activeTimers++;
            }
            mrs << "  -> NSTimer state: sched=" << hleCtx.timerScheduleCount
                << " fired=" << hleCtx.timerFireCount
                << " inval=" << hleCtx.timerInvalidateCount
                << " dropped=" << hleCtx.timerDropCount
                << " active=" << activeTimers << "\n";
            out += mrs.str();
        }
        for (size_t wi = 0; wi < coopWorkers.size(); ++wi) {
            const auto& wr = hleCtx.spawnedThreads[coopWorkers[wi].spawnIdx];
            if (wr.threadName == "RenderThread") {
                const uint64_t rPc = wr.lastPc & ~3ULL;
                if (rPc >= 0x20ULL) dumpRange("RenderThread stop PC", rPc - 0x20ULL, rPc + 0x40ULL);
                std::ostringstream rbt;
                rbt << "  -> RenderThread FP backtrace: LR=0x" << std::hex << coopWorkers[wi].cpu.x[30];
                uint64_t rfp = coopWorkers[wi].cpu.x[29];
                for (int rf = 0; rf < 8; ++rf) {
                    if (rfp < 0x1000ULL || rfp + 16ULL > msz || (rfp & 7ULL) != 0ULL) break;
                    uint64_t nfp = 0, rlr = 0;
                    std::memcpy(&nfp, mem + rfp, 8);
                    std::memcpy(&rlr, mem + rfp + 8ULL, 8);
                    if (rlr == 0ULL) break;
                    rbt << " <- 0x" << rlr;
                    if (nfp <= rfp) break;
                    rfp = nfp;
                }
                rbt << std::dec << "\n";
                const uint64_t rtX20 = coopWorkers[wi].cpu.x[20];
                const uint64_t rtX25 = coopWorkers[wi].cpu.x[25];
                rbt << "  -> RenderThread regs: X20=0x" << std::hex << rtX20
                    << " X22=0x" << coopWorkers[wi].cpu.x[22]
                    << " X23=0x" << coopWorkers[wi].cpu.x[23]
                    << " W24=" << std::dec << (coopWorkers[wi].cpu.x[24] & 0xFFFFFFFFULL)
                    << " X25=0x" << std::hex << rtX25
                    << " W28=" << std::dec << (coopWorkers[wi].cpu.x[28] & 0xFFFFFFFFULL);
                if (rtX20 >= 0x1000ULL && rtX20 + 16ULL <= msz) {
                    uint32_t cSize = 0;
                    uint8_t cOp = mem[rtX20 + 4ULL];
                    std::memcpy(&cSize, mem + rtX20, 4);
                    rbt << " | cmdSize=" << cSize << " cmdOp=" << static_cast<unsigned>(cOp) << " bytes=";
                    for (uint64_t b = 0; b < 16ULL; ++b) {
                        rbt << std::hex << std::setw(2) << std::setfill('0') << static_cast<unsigned>(mem[rtX20 + b]);
                        if (b + 1ULL < 16ULL) rbt << " ";
                    }
                    rbt << std::setfill(' ') << std::dec;
                }
                rbt << "\n";
                if (rtX20 >= 0x1020ULL && rtX20 + 0x20ULL <= msz) {
                    dumpQwords("RenderThread cmdBuf near X20", (rtX20 - 0x10ULL) & ~7ULL, 64ULL);
                }
                if (rtX25 >= 0x1000ULL && rtX25 + 0x60ULL <= msz) {
                    dumpQwords("RenderThread jmptbl @X25", rtX25, 96ULL);
                }
                out += rbt.str();
                break;
            }
        }
        for (size_t wi = 0; wi < coopWorkers.size(); ++wi) {
            const auto& wr = hleCtx.spawnedThreads[coopWorkers[wi].spawnIdx];
            if (wr.stepsExecuted < workerSpinCapFor(wr) &&
                wr.threadName != "BootHelperRender") continue;
            if (wr.threadName == "VCDEBUGMESSAGE_GLOBAL::VCDEBUGMESSAGE_GLOBAL") continue;
            std::ostringstream cbt;
            cbt << "  -> Worker #" << coopWorkers[wi].spawnIdx << " \"" << wr.threadName
                << "\" pc=0x" << std::hex << wr.lastPc
                << " LR=0x" << coopWorkers[wi].cpu.x[30];
            uint64_t wfp = coopWorkers[wi].cpu.x[29];
            for (int wf = 0; wf < 6; ++wf) {
                if (wfp < 0x1000ULL || wfp + 16ULL > msz || (wfp & 7ULL) != 0ULL) break;
                uint64_t nfp = 0, wlr = 0;
                std::memcpy(&nfp, mem + wfp, 8);
                std::memcpy(&wlr, mem + wfp + 8ULL, 8);
                if (wlr == 0ULL) break;
                cbt << " <- 0x" << wlr;
                if (nfp <= wfp) break;
                wfp = nfp;
            }
            cbt << " | X0=0x" << coopWorkers[wi].cpu.x[0]
                << " X19=0x" << coopWorkers[wi].cpu.x[19]
                << " X20=0x" << coopWorkers[wi].cpu.x[20]
                << std::dec << "\n";
            out += cbt.str();
        }
    }
    if (nilMsgSendCount > 25) {
        out += "  -> (" + std::to_string(nilMsgSendCount - 25) + " additional objc_msgSend(nil) no-ops suppressed)\n";
    }
    if (suppressedPcLines > 0 && tailCount > 0) {
        out += "--- Recent tail instructions (" + std::to_string(tailCount) +
               " of " + std::to_string(suppressedPcLines) + " post-head steps) ---\n";
        const size_t startIdx = (tailCount < kTailRingCap) ? 0u : tailWriteIdx;
        std::ostringstream ts;
        for (size_t k = 0; k < tailCount; ++k) {
            const size_t slot = (startIdx + k) % kTailRingCap;
            ts << "  PC=0x" << std::hex << tailPcRing[slot]
               << " [0x" << std::setw(8) << std::setfill('0') << tailInsnRing[slot]
               << std::dec << "]\n";
        }
        out += ts.str();
    }
    {
        const std::string vfsSummary = loko2k::formatGuestVfsSummary();
        if (!vfsSummary.empty()) out += "  -> " + vfsSummary + "\n";
        loko2k::resetGuestVfs();
    }
    {
        const uint64_t walkFpStart = (activeCoopIdx >= 0) ? mainSaved.cpu.x[29] : gCpu.state().x[29];
        const uint64_t walkLrStart = (activeCoopIdx >= 0) ? mainSaved.cpu.x[30] : gCpu.state().x[30];
        std::ostringstream bt;
        bt << "  -> Main FP backtrace: LR=0x" << std::hex << walkLrStart;
        uint64_t fp = walkFpStart;
        const size_t memSz = gCpu.memorySize();
        for (int frame = 0; frame < 8; ++frame) {
            if (fp < 0x1000ULL || fp + 16ULL > memSz || (fp & 7ULL) != 0ULL) break;
            uint64_t nextFp = 0;
            uint64_t retLr = 0;
            std::memcpy(&nextFp, gCpu.memoryBase() + fp, 8);
            std::memcpy(&retLr, gCpu.memoryBase() + fp + 8ULL, 8);
            if (retLr == 0ULL) break;
            bt << " <- 0x" << retLr;
            if (nextFp <= fp) break;
            fp = nextFp;
        }
        bt << std::dec << "\n";
        out += bt.str();
    }
    if (hitStepBudget && (lastMemcmpLr != 0 || memcmpSampleCount > 0)) {
        const uint8_t* mem = gCpu.memoryBase();
        const size_t msz = gCpu.memorySize();
        auto dumpMemcmpRange = [&](const char* label, uint64_t startAddr, uint64_t endAddr) {
            if (startAddr < 4ULL || endAddr <= startAddr || endAddr + 4ULL > msz) return;
            std::ostringstream cd;
            cd << "--- " << label << " (0x" << std::hex << startAddr << "..0x" << endAddr << ") ---\n";
            for (uint64_t a = startAddr; a <= endAddr && a + 4ULL <= msz; a += 16ULL) {
                cd << "  0x" << a << ":";
                for (uint64_t off = 0; off < 16ULL && a + off <= endAddr && a + off + 4ULL <= msz; off += 4ULL) {
                    uint32_t w = 0;
                    std::memcpy(&w, mem + a + off, 4);
                    cd << " " << std::setw(8) << std::setfill('0') << w;
                }
                cd << std::setfill(' ') << "\n";
            }
            out += cd.str();
        };
        std::ostringstream ms;
        ms << "--- _memcmp xray (eq=" << memcmpEqCount << "/" << hleCtx.memcmpLogCount
           << ", lastLR=0x" << std::hex << lastMemcmpLr
           << " p1=0x" << lastMemcmpP1 << " p2=0x" << lastMemcmpP2
           << " n=0x" << lastMemcmpLen << std::dec << " cmp=" << lastMemcmpRes << ") ---\n";
        if (lastMemcmpLen > 0 && lastMemcmpP1 != 0 && lastMemcmpP2 != 0 &&
            lastMemcmpP1 <= msz && msz - static_cast<size_t>(lastMemcmpP1) >= lastMemcmpLen &&
            lastMemcmpP2 <= msz && msz - static_cast<size_t>(lastMemcmpP2) >= lastMemcmpLen) {
            char a1[33]{}, a2[33]{};
            copyPrintableSample(a1, mem + lastMemcmpP1, static_cast<size_t>(lastMemcmpLen));
            copyPrintableSample(a2, mem + lastMemcmpP2, static_cast<size_t>(lastMemcmpLen));
            ms << "  last s1=\"" << a1 << "\" s2=\"" << a2 << "\"\n";
        }
        for (size_t si = 0; si < memcmpSampleCount; ++si) {
            const auto& sm = memcmpSamples[si];
            ms << "  sample#" << si << " LR=0x" << std::hex << sm.lr
               << " n=0x" << sm.len << std::dec << " cmp=" << sm.res
               << " s1=\"" << sm.s1 << "\" s2=\"" << sm.s2 << "\"\n";
        }
        out += ms.str();
        dumpMemcmpRange("MainStr 0x35f9a0", 0x35f9a0ULL, 0x35fa20ULL);
        dumpMemcmpRange("MainStr 0x35f5b0", 0x35f5b0ULL, 0x35f610ULL);
        dumpMemcmpRange("MainStr 0x3103e0", 0x3103e0ULL, 0x310420ULL);
        dumpMemcmpRange("MainStr 0x355f00", 0x355f00ULL, 0x355f70ULL);
        dumpMemcmpRange("HotTid 0x16754", 0x16754ULL, 0x16784ULL);
        dumpMemcmpRange("BootRender 0x16b00", 0x16b00ULL, 0x16b40ULL);
        dumpMemcmpRange("BootRenderClr 0x2eca720", 0x2eca720ULL, 0x2eca780ULL);
        dumpMemcmpRange("MainScan 0x2d07b0", 0x2d07b0ULL, 0x2d0840ULL);
        dumpMemcmpRange("BootRenderLoop 0x2eca3e0", 0x2eca3e0ULL, 0x2eca460ULL);
        dumpMemcmpRange("BootRenderSleep 0x16ad0", 0x16ad0ULL, 0x16b04ULL);
        dumpMemcmpRange("Hot6d680 0x6d670", 0x6d670ULL, 0x6d6d0ULL);
        dumpMemcmpRange("Hot6d880 0x6d870", 0x6d870ULL, 0x6d910ULL);
        dumpMemcmpRange("Hot6de00 0x6dde0", 0x6dde0ULL, 0x6de60ULL);
        dumpMemcmpRange("Hot6e3c0 0x6e3b0", 0x6e3b0ULL, 0x6e440ULL);
        dumpMemcmpRange("Hot6cbc0 0x6cbb0", 0x6cbb0ULL, 0x6cce0ULL);
        dumpMemcmpRange("Main322ec0 0x322ec0", 0x322ec0ULL, 0x322f80ULL);
    }
    out += "--- Registers ---\n" + gCpu.formatRegisterDump() + "\n";
    gCpu.shutdown();
    constexpr size_t kMaxTraceBytes = 380000u;
    if (out.size() > kMaxTraceBytes) {
        const std::string head = out.substr(0, 120000u);
        const std::string tail = out.substr(out.size() - 220000u);
        out = head + "\n... [middle trace truncated to keep report responsive] ...\n" + tail;
    }
    return env->NewStringUTF(out.c_str());
    } catch (const std::exception& e) {
        loko2k::resetGuestVfs();
        gCpu.shutdown();
        const std::string err = "Native trace caught exception: " + std::string(e.what());
        LOGE("%s", err.c_str());
        return env->NewStringUTF(err.c_str());
    } catch (...) {
        loko2k::resetGuestVfs();
        gCpu.shutdown();
        LOGE("Native trace caught unknown C++ exception.");
        return env->NewStringUTF("Native trace caught unknown C++ exception.");
    }
}

JNIEXPORT jstring JNICALL
Java_com_example_nativebridge_EmulatorBridge_nativeAttachSurface(
    JNIEnv* env, jobject, jobject surface
) {
    // Do NOT hold gMutex here: nativeTraceEntry holds gMutex for seconds,
    // and SurfaceHolder callbacks run on the Android UI thread (would ANR).
    // MetalVulkanBackend guards swapchain state with its own mutex_.
    if (surface == nullptr) {
        gGraphics.detachNativeWindow();
        return env->NewStringUTF("Surface detached (null)");
    }
    ANativeWindow* win = ANativeWindow_fromSurface(env, surface);
    if (win == nullptr) {
        return env->NewStringUTF("ANativeWindow_fromSurface returned null");
    }
    std::string report;
    const bool ok = gGraphics.attachNativeWindow(win, report);
    if (ok) {
        std::string presentErr;
        gGraphics.presentClearFrame(0.08f, 0.08f, 0.10f, 1.0f, presentErr);
        if (!presentErr.empty()) {
            report += " (initial clear err: " + presentErr + ")";
        }
    }
    ANativeWindow_release(win);
    return env->NewStringUTF(report.c_str());
}

JNIEXPORT void JNICALL
Java_com_example_nativebridge_EmulatorBridge_nativeDetachSurface(JNIEnv*, jobject) {
    gGraphics.detachNativeWindow();
}

} // extern "C"
