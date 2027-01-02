#ifndef LOKO2K_SUBSYSTEMS_H
#define LOKO2K_SUBSYSTEMS_H

#include "loko2k_types.h"
#include <array>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace loko2k {

// A. Mach-O 64-bit & Fat Binary Loader
class MachOLoader {
public:
    MachOImage parseFile(const std::string& path);
    MapReport mapSegments(const MachOImage& image, uint8_t* guestMemoryBase, size_t guestMemorySize);
};

// B. ARM64 CPU Engine (Real A64 Interpreter Stepper)
struct NeonReg {
    uint64_t lo = 0;
    uint64_t hi = 0;
};

struct Arm64CpuState {
    std::array<uint64_t, 31> x{}; // X0 - X30
    std::array<NeonReg, 32> v{};  // V0 - V31 (S/D/Q FP & SIMD)
    uint64_t sp = 0;
    uint64_t pc = 0;
    uint64_t pstate = 0;
    uint64_t instructionsExecuted = 0;
    bool halted = false;
};

struct HleDispatchContext;

class Arm64Engine {
public:
    Arm64Engine() = default;
    ~Arm64Engine();

    EngineStatus initialize(size_t guestMemoryBytes, int32_t threadCount);
    void shutdown();
    EngineStatus loadEntry(uint64_t entryPc, uint64_t initialSp);
    void enterMethod(uint64_t methodPc, uint64_t x0, uint64_t x1, uint64_t x2, uint64_t x3);
    EngineStatus stepInstruction(std::string& outTrace, std::string& outError, bool wantTrace = true);
    uint32_t runFastSlice(
        uint32_t maxSteps,
        uint64_t* tailPc,
        uint32_t* tailInsn,
        size_t tailMask,
        size_t& tailIdx,
        size_t& tailCount,
        EngineStatus& outStatus,
        std::string& outError
    );
    void resumeFromShim(uint64_t returnValueX0);
    void resumeAt(uint64_t nextPc);
    void completeDataBindLoad(uint32_t destReg, uint64_t value);
    void setDoubleReg(uint32_t idx, double value);
    double getDoubleReg(uint32_t idx) const;
    std::string formatRegisterDump() const;
    uint8_t* memoryBase() const { return memoryBase_; }
    size_t memorySize() const { return memorySize_; }
    uint64_t lastTrapTarget() const { return lastTrapTarget_; }
    bool lastTrapIsDataBind() const { return lastTrapIsDataBind_; }
    uint32_t lastTrapDestReg() const { return lastTrapDestReg_; }
    uint64_t nullWriteCount() const { return nullWriteCount_; }
    uint64_t crc32AccelCalls() const { return crc32AccelCalls_; }
    uint64_t crc32AccelBytes() const { return crc32AccelBytes_; }
    uint64_t lzCopyAccelCalls() const { return lzCopyAccelCalls_; }
    uint64_t lzCopyAccelBytes() const { return lzCopyAccelBytes_; }
    uint64_t rans318fAccelCalls() const { return rans318fAccelCalls_; }
    uint64_t rans318fAccelBytes() const { return rans318fAccelBytes_; }
    uint64_t strEqAccelCalls() const { return strEqAccelCalls_; }
    uint64_t strCmpAccelCalls() const { return strCmpAccelCalls_; }
    uint64_t hotTidAccelCalls() const { return hotTidAccelCalls_; }
    void setCurrentMachThreadId(uint64_t tid) { currentMachTid_ = tid; }
    void setStackChkGuardBind(uint64_t ordinal, uint64_t ordinalMask, uint64_t canaryValue) {
        stackChkGuardEnabled_ = true;
        stackChkGuardOrdinal_ = ordinal;
        stackChkGuardOrdinalMask_ = ordinalMask;
        stackChkGuardVal_ = canaryValue;
    }
    uint64_t stackGuardFastCalls() const { return stackGuardFastCalls_; }
    void bindFastMutexContext(HleDispatchContext* ctx) { fastMutexCtx_ = ctx; }
    void setHotSymTags(const uint8_t* tags, size_t count, uint64_t ordinalMask) {
        hotSymTagsData_ = tags;
        hotSymTagsCount_ = count;
        hotSymOrdinalMask_ = ordinalMask;
    }
    void setInInitPhase(bool inInit) { inInitPhase_ = inInit; }
    uint64_t vcMtxLockFastCalls() const { return vcMtxLockFastCalls_; }
    uint64_t vcMtxUnlockFastCalls() const { return vcMtxUnlockFastCalls_; }
    uint64_t w18MtxFastCalls() const { return w18MtxFastCalls_; }
    uint64_t poolPopFastCalls() const { return poolPopFastCalls_; }
    uint64_t poolPushFastCalls() const { return poolPushFastCalls_; }
    uint64_t hotTlsFastCalls() const { return hotTlsFastCalls_; }
    uint64_t fastMemcpyCalls() const { return fastMemcpyCalls_; }
    uint64_t fastStrlenCalls() const { return fastStrlenCalls_; }
    uint64_t fastStrncmpCalls() const { return fastStrncmpCalls_; }
    uint64_t fastTlsGetSpecCalls() const { return fastTlsGetSpecCalls_; }
    uint64_t fastBzeroCalls() const { return fastBzeroCalls_; }
    uint64_t fastGtodCalls() const { return fastGtodCalls_; }
    uint64_t scan2d07Calls() const { return scan2d07Calls_; }
    uint64_t neonFastOps() const { return neonFastOps_; }
    uint64_t fallbackSteps() const { return fallbackSteps_; }
    std::string formatFallbackSummary() const;
    uint64_t firstNullWritePc() const { return firstNullWritePc_; }
    uint64_t firstNullWriteLr() const { return firstNullWriteLr_; }
    uint64_t firstNullWriteAddr() const { return firstNullWriteAddr_; }
    uint64_t firstNullWriteVal() const { return firstNullWriteVal_; }
    uint64_t firstNullWriteX0() const { return firstNullWriteX0_; }
    uint64_t firstNullWriteX19() const { return firstNullWriteX19_; }
    uint64_t firstNullWriteX20() const { return firstNullWriteX20_; }
    uint64_t firstNullWriteX21() const { return firstNullWriteX21_; }
    const std::array<uint64_t, 6>& firstNullWriteBt() const { return firstNullWriteBt_; }
    size_t firstNullWriteBtCount() const { return firstNullWriteBtCount_; }
    const Arm64CpuState& state() const { return state_; }
    void restoreState(const Arm64CpuState& s);

private:
    struct FallbackSample {
        uint64_t pc = 0;
        uint32_t insn = 0;
        uint64_t count = 0;
    };
    void recordNullWrite(uint64_t pc, uint64_t addr, uint64_t val);
    bool tryFastVcMutex(uint64_t pc, uint32_t insn, uint64_t x0, uint64_t x1, uint64_t lr, uint64_t& outX0, uint64_t& outNextPc);
    bool tryFastHotCrt(uint64_t pc, uint32_t insn, uint64_t x0, uint64_t x1, uint64_t x2, uint64_t lr, uint64_t& outX0, uint64_t& outNextPc);
    uint8_t* memoryBase_ = nullptr;
    size_t memorySize_ = 0;
    uint64_t lastTrapTarget_ = 0;
    bool lastTrapIsDataBind_ = false;
    bool lastTrapIsDataBind32_ = false;
    uint32_t lastTrapDestReg_ = 0;
    uint64_t nullWriteCount_ = 0;
    uint64_t crc32AccelCalls_ = 0;
    uint64_t crc32AccelBytes_ = 0;
    uint64_t lzCopyAccelCalls_ = 0;
    uint64_t lzCopyAccelBytes_ = 0;
    uint64_t rans318fAccelCalls_ = 0;
    uint64_t rans318fAccelBytes_ = 0;
    uint64_t strEqAccelCalls_ = 0;
    bool strEqSigChecked_ = false;
    bool strEqSigOk_ = false;
    uint64_t strCmpAccelCalls_ = 0;
    bool strCmpSigChecked_ = false;
    bool strCmpSigOk_ = false;
    uint64_t currentMachTid_ = 0x102ULL;
    uint64_t hotTidAccelCalls_ = 0;
    bool hotTidSigChecked_ = false;
    bool hotTidSigOk_ = false;
    bool stackChkGuardEnabled_ = false;
    uint64_t stackChkGuardOrdinal_ = 0;
    uint64_t stackChkGuardOrdinalMask_ = 0x00FFFFFFULL;
    uint64_t stackChkGuardVal_ = 0;
    uint64_t stackGuardFastCalls_ = 0;
    HleDispatchContext* fastMutexCtx_ = nullptr;
    bool inInitPhase_ = true;
    uint64_t vcMtxLockFastCalls_ = 0;
    uint64_t vcMtxUnlockFastCalls_ = 0;
    bool vcMtxLockSigChecked_ = false;
    bool vcMtxLockSigOk_ = false;
    bool vcMtxUnlockSigChecked_ = false;
    bool vcMtxUnlockSigOk_ = false;
    uint64_t w18MtxFastCalls_ = 0;
    bool w18MtxLockSigChecked_ = false;
    bool w18MtxLockSigOk_ = false;
    bool w18MtxUnlockSigChecked_ = false;
    bool w18MtxUnlockSigOk_ = false;
    uint64_t poolPopFastCalls_ = 0;
    bool poolPopSigChecked_ = false;
    bool poolPopSigOk_ = false;
    uint64_t poolPushFastCalls_ = 0;
    bool poolPushSigChecked_ = false;
    bool poolPushSigOk_ = false;
    const uint8_t* hotSymTagsData_ = nullptr;
    size_t hotSymTagsCount_ = 0;
    uint64_t hotSymOrdinalMask_ = 0x00FFFFFFULL;
    uint64_t hotTlsFastCalls_ = 0;
    bool hotTlsSigChecked_ = false;
    bool hotTlsSigOk_ = false;
    uint64_t fastMemcpyCalls_ = 0;
    bool fastMemcpySigChecked_ = false;
    bool fastMemcpySigOk_ = false;
    uint64_t fastStrlenCalls_ = 0;
    bool fastStrlenSigChecked_ = false;
    bool fastStrlenSigOk_ = false;
    uint64_t fastStrncmpCalls_ = 0;
    bool fastStrncmpSigChecked_ = false;
    bool fastStrncmpSigOk_ = false;
    uint64_t fastTlsGetSpecCalls_ = 0;
    bool fastTlsGetSpecSigChecked_ = false;
    bool fastTlsGetSpecSigOk_ = false;
    uint64_t fastBzeroCalls_ = 0;
    bool fastBzeroSigChecked_ = false;
    bool fastBzeroSigOk_ = false;
    uint64_t fastGtodCalls_ = 0;
    bool fastGtodSigChecked_ = false;
    bool fastGtodSigOk_ = false;
    uint64_t scan2d07Calls_ = 0;
    bool scan2d07SigChecked_ = false;
    bool scan2d07SigOk_ = false;
    uint64_t neonFastOps_ = 0;
    uint64_t fallbackSteps_ = 0;
    std::array<FallbackSample, 16> fallbackSamples_{};
    uint64_t firstNullWritePc_ = 0;
    uint64_t firstNullWriteLr_ = 0;
    uint64_t firstNullWriteAddr_ = 0;
    uint64_t firstNullWriteVal_ = 0;
    uint64_t firstNullWriteX0_ = 0;
    uint64_t firstNullWriteX19_ = 0;
    uint64_t firstNullWriteX20_ = 0;
    uint64_t firstNullWriteX21_ = 0;
    std::array<uint64_t, 6> firstNullWriteBt_{};
    size_t firstNullWriteBtCount_ = 0;
    int32_t threadCount_ = 1;
    Arm64CpuState state_{};
};

// C. iOS Runtime Compatibility Layer
class IosRuntime {
public:
    EngineStatus auditDylibs(const std::vector<std::string>& dylibs, std::vector<std::string>& missingOut);
    std::string buildMissingApiReport(const std::vector<std::string>& missingOut) const;
    // Clean-room HLE shim for foundational Obj-C lifecycle primitives during entry stepping.
    // Returns true if handled honestly with real state tracking.
    bool handleMinimalObjcShim(
        const std::string& symbolName,
        uint64_t argX0,
        uint64_t& outReturnX0,
        std::string& outNote
    );
    bool handleMinimalMsgSend(
        uint64_t receiverX0,
        const std::string& selector,
        const std::string& receiverDesc,
        uint64_t& outReturnX0,
        std::string& outNote
    );
    uint64_t createStringObject(const std::string& value);
    bool lookupStringObject(uint64_t handle, std::string& outValue) const;
    uint64_t createObjectInstance(const std::string& className, uint64_t guestClassPtr = 0);
    bool lookupObjectInstance(uint64_t handle, std::string& outClassName, uint64_t& outGuestClassPtr) const;
    void setDisplayMetrics(double widthPt, double heightPt, double scale);
    double displayWidthPt() const { return displayWidthPt_; }
    double displayHeightPt() const { return displayHeightPt_; }
    double displayScale() const { return displayScale_; }
    uint64_t getOrCreateMainScreen();
    void setWindowFrame(uint64_t windowHandle, double x, double y, double w, double h);
    bool getWindowFrame(uint64_t windowHandle, double& x, double& y, double& w, double& h) const;
    void setWindowRootVC(uint64_t windowHandle, uint64_t vcHandle);
    uint64_t getWindowRootVC(uint64_t windowHandle) const;
    void addWindowSubview(uint64_t windowHandle, uint64_t subviewHandle);
    void setWindowKeyAndVisible(uint64_t windowHandle, bool visible);
    void setViewBackgroundColor(uint64_t viewHandle, uint64_t colorHandle);
    uint64_t getViewBackgroundColor(uint64_t viewHandle) const;
    void setViewContentScaleFactor(uint64_t viewHandle, double scale);
    double getViewContentScaleFactor(uint64_t viewHandle) const;
    void setViewOpaque(uint64_t viewHandle, bool opaque);
    bool isViewOpaque(uint64_t viewHandle) const;
    void setAppBundlePaths(const std::string& executablePath);
    const std::string& appExecutablePath() const { return appExecutablePath_; }
    const std::string& appBundlePath() const { return appBundlePath_; }
    const std::string& appBundleDirName() const { return appBundleDirName_; }
    uint64_t getOrCreateSingleton(const std::string& className);
    uint64_t getOrCreateViewLayer(uint64_t viewHandle, const std::string& layerClassName = "CALayer");
    void setObjProp(uint64_t handle, const std::string& key, uint64_t value);
    bool getObjProp(uint64_t handle, const std::string& key, uint64_t& outValue) const;
    void setObjDoubleProp(uint64_t handle, const std::string& key, double value);
    bool getObjDoubleProp(uint64_t handle, const std::string& key, double& outValue) const;
    void setObjStrProp(uint64_t handle, const std::string& key, const std::string& value);
    bool getObjStrProp(uint64_t handle, const std::string& key, std::string& outValue) const;
    void clearObjProps(uint64_t handle);
    uint64_t objArenaWrapCount() const { return objArenaWrapCount_; }
    size_t objInstanceCount() const { return objectInstances_.size(); }
    void arrayAppend(uint64_t arrHandle, uint64_t item);
    void arrayClear(uint64_t arrHandle);
    void arrayInsert(uint64_t arrHandle, size_t idx, uint64_t item);
    void arrayReplace(uint64_t arrHandle, size_t idx, uint64_t item);
    void arrayRemoveAt(uint64_t arrHandle, size_t idx);
    void arrayRemoveObject(uint64_t arrHandle, uint64_t item);
    const std::vector<uint64_t>* arrayItems(uint64_t arrHandle) const;
    void dictSet(uint64_t dictHandle, const std::string& key, uint64_t val);
    bool dictGet(uint64_t dictHandle, const std::string& key, uint64_t& outVal) const;
    void dictRemove(uint64_t dictHandle, const std::string& key);
    void dictClear(uint64_t dictHandle);
    const std::unordered_map<std::string, uint64_t>* dictItems(uint64_t dictHandle) const;
    uint64_t getOrCreateHleClass(const std::string& className);
    bool lookupHleClass(uint64_t handle, std::string& outClassName) const;
    void setDisplayLinkCallback(uint64_t linkHandle, uint64_t target, uint64_t selPtr, const std::string& selName);
    uint64_t displayLinkHandle() const { return displayLinkHandle_; }
    uint64_t displayLinkTarget() const { return displayLinkTarget_; }
    uint64_t displayLinkSelectorPtr() const { return displayLinkSelectorPtr_; }
    const std::string& displayLinkSelectorName() const { return displayLinkSelectorName_; }
    void setDisplayLinkPaused(bool paused) { displayLinkPaused_ = paused; }
    bool isDisplayLinkPaused() const { return displayLinkPaused_; }
    void setDisplayLinkPreferredFps(uint64_t fps) { displayLinkPreferredFps_ = fps; }
    uint64_t displayLinkPreferredFps() const { return displayLinkPreferredFps_; }
    struct PendingThreadEntry {
        uint64_t threadHandle = 0;
        uint64_t target = 0;
        uint64_t selPtr = 0;
        std::string selName;
        uint64_t arg = 0;
        std::string name;
    };
    void enqueuePendingThread(const PendingThreadEntry& entry);
    bool popPendingThread(PendingThreadEntry& outEntry);
    void resetShimState();

private:
    struct SyntheticObject {
        std::string className;
        uint64_t guestClassPtr = 0;
    };
    struct WindowRecord {
        double x = 0.0;
        double y = 0.0;
        double w = 0.0;
        double h = 0.0;
        uint64_t rootViewController = 0;
        uint64_t backgroundColor = 0;
        double contentScaleFactor = 1.0;
        bool opaque = true;
        std::vector<uint64_t> subviews;
        bool keyAndVisible = false;
    };
    std::vector<uint64_t> autoreleasePoolStack_;
    uint64_t nextPoolToken_ = 0x100001ULL;
    std::unordered_map<uint64_t, std::string> stringObjects_;
    std::unordered_map<uint64_t, SyntheticObject> objectInstances_;
    std::unordered_map<uint64_t, WindowRecord> windows_;
    uint64_t mainScreenHandle_ = 0;
    double displayWidthPt_ = 0.0;
    double displayHeightPt_ = 0.0;
    double displayScale_ = 1.0;
    uint64_t nextObjectHandle_ = 0x1F800000ULL;
    uint64_t objArenaWrapCount_ = 0;
    std::array<uint64_t, 16> autoPoolRing_{};
    size_t autoPoolCursor_ = 0;
    std::array<uint64_t, 64> mtlCmdBufRing_{};
    size_t mtlCmdBufCursor_ = 0;
    std::array<uint64_t, 32> mtlRenderPassDescRing_{};
    size_t mtlRenderPassDescCursor_ = 0;
    std::string appExecutablePath_;
    std::string appBundlePath_;
    std::string appBundleDirName_;
    std::unordered_map<std::string, uint64_t> singletons_;
    std::unordered_map<uint64_t, uint64_t> viewLayers_;
    std::unordered_map<uint64_t, std::unordered_map<std::string, uint64_t>> objProps_;
    std::unordered_map<uint64_t, std::unordered_map<std::string, double>> objDoubleProps_;
    std::unordered_map<uint64_t, std::unordered_map<std::string, std::string>> objStrProps_;
    std::unordered_map<uint64_t, std::vector<uint64_t>> arrayStore_;
    std::unordered_map<uint64_t, std::unordered_map<std::string, uint64_t>> dictStore_;
    std::unordered_map<std::string, uint64_t> hleClassByName_;
    std::unordered_map<uint64_t, std::string> hleClassByHandle_;
    uint64_t displayLinkHandle_ = 0;
    uint64_t displayLinkTarget_ = 0;
    uint64_t displayLinkSelectorPtr_ = 0;
    std::string displayLinkSelectorName_;
    bool displayLinkPaused_ = false;
    uint64_t displayLinkPreferredFps_ = 60;
    std::vector<PendingThreadEntry> pendingThreads_;
};

struct GuestFreeBlock {
    uint64_t ptr = 0;
    uint64_t size = 0;
};

struct BigAllocCallerStat {
    uint64_t lr = 0;
    uint64_t size = 0;
    uint64_t count = 0;
    uint64_t oomCount = 0;
};

struct BigAllocInitStat {
    int initIdx = -1;
    uint64_t count = 0;
    uint64_t bytes = 0;
    uint64_t oomCount = 0;
};

struct CoopMutexState {
    uint64_t ownerTid = 0;
    uint32_t depth = 0;
};

struct Mtx3bEventRecord {
    const char* op = "";
    uint64_t tid = 0;
    uint64_t ownerTid = 0;
    uint32_t depth = 0;
    uint32_t held = 0;
    uint64_t lr = 0;
    uint64_t callerLr = 0;
};

struct RawBtSnapshot {
    uint64_t tid = 0;
    uint64_t lr = 0;
    std::array<uint64_t, 6> frames{};
    uint8_t count = 0;
    bool valid = false;
};

struct FastMutexCacheEntry {
    uint64_t addr = 0;
    CoopMutexState* state = nullptr;
    uint32_t epoch = 0;
};

struct SpawnedThreadRecord {
    uint64_t startFn = 0;
    uint64_t arg = 0;
    uint64_t initX1 = 0;
    uint64_t initX2 = 0;
    uint64_t guestEntry70 = 0;
    uint64_t stackSize38 = 0;
    uint64_t tidHandle = 0;
    uint64_t machTid = 0;
    uint64_t stackTop = 0;
    uint64_t stepsExecuted = 0;
    uint64_t lastPc = 0;
    uint64_t yieldCount = 0;
    uint64_t waitingOn = 0;
    uint64_t wakeCount = 0;
    int initIdx = -1;
    int state = 0; // 0=queued, 1=running, 2=finished, 3=trapped, 4=waiting
    std::string threadName;
    std::string trapReason;
};

class MetalVulkanBackend;

struct PendingMtlHandler {
    uint64_t cmdBuf = 0;
    uint64_t blockPtr = 0;
    uint64_t invokePtr = 0;
    uint64_t ownerTid = 0;
    bool isCompleted = false;
};

struct PendingGcdBlock {
    uint64_t queuePtr = 0;
    uint64_t blockPtr = 0;
    uint64_t invokePtr = 0;
    uint64_t arg1 = 0;
    bool isMainQueue = false;
    bool isFunc = false;
    const char* origin = "async";
};

struct NotificationObserverRecord {
    uint64_t observer = 0;
    uint64_t token = 0;
    uint64_t selPtr = 0;
    std::string selName;
    std::string name;
    uint64_t filterObject = 0;
    uint64_t blockPtr = 0;
    uint64_t invokePtr = 0;
    bool isBlock = false;
};

struct PendingNotifDispatch {
    uint64_t observer = 0;
    uint64_t selPtr = 0;
    std::string selName;
    std::string name;
    uint64_t notifHandle = 0;
    uint64_t blockPtr = 0;
    uint64_t invokePtr = 0;
    bool isBlock = false;
};

struct PendingTimerRecord {
    uint64_t handle = 0;
    uint64_t target = 0;
    uint64_t selPtr = 0;
    std::string selName;
    uint64_t userInfo = 0;
    double intervalSec = 0.0;
    uint64_t nextFireMainSteps = 0;
    uint32_t firedCount = 0;
    bool repeats = false;
    bool scheduled = false;
    bool armed = false;
    bool fireNow = false;
    bool valid = true;
};

constexpr uint64_t kMtlHandlerChainSentinel = 0xFFFFFFFFFFFFFFF0ULL;

struct HleDispatchContext {
    IosRuntime& runtime;
    Arm64Engine& cpu;
    const MachOImage& img;
    uint64_t& nextHeapAddr;
    uint64_t heapArenaEnd;
    uint64_t& nextCStringAddr;
    uint64_t cStringArenaEnd;
    std::vector<uint64_t>& callReturnStack;
    std::string& traceOut;
    size_t timeZoneLogCount = 0;
    size_t memcmpLogCount = 0;
    size_t allocLogCount = 0;
    size_t mtlCommitCount = 0;
    size_t mtlPresentCount = 0;
    size_t mtlNextDrawableNilCount = 0;
    size_t mtlHandlerCount = 0;
    MetalVulkanBackend* graphics = nullptr;
    size_t mtlNextDrawableOkCount = 0;
    size_t mtlVkPresentOkCount = 0;
    size_t mtlVkPresentFailCount = 0;
    size_t mtlRenderEncoderCount = 0;
    size_t mtlNewLibraryCount = 0;
    size_t mtlUniqLibraryCount = 0;
    uint64_t mtlUniqLibraryBytes = 0;
    size_t mtlNewFunctionCount = 0;
    size_t mtlNewPipelineCount = 0;
    size_t mtlDrawCallCount = 0;
    size_t mtlDrawIndexedCount = 0;
    uint64_t mtlTotalPrimsOrIndices = 0;
    size_t mtlBindVtxBufCount = 0;
    size_t mtlBindFragBufCount = 0;
    size_t mtlBindBufOffCount = 0;
    size_t mtlBindFragTexCount = 0;
    size_t mtlBindSampCount = 0;
    size_t mtlBlitCopyCount = 0;
    size_t mtlDrawLogCount = 0;
    size_t mtlPassDescLogCount = 0;
    size_t mtlDrawPeekCount = 0;
    size_t mtlTextureViewCount = 0;
    size_t mtlTextureAllocCount = 0;
    size_t mtlTextureUploadCount = 0;
    size_t mtlVkTexUploadOkCount = 0;
    size_t mtlVkTexUploadFailCount = 0;
    size_t mtlVkPsoOkCount = 0;
    size_t mtlVkPsoFailCount = 0;
    size_t mtlVkDrawOkCount = 0;
    size_t mtlVkDrawFailCount = 0;
    size_t mtlVkDrawPresentOkCount = 0;
    size_t mtlDrawSkipPrimCount = 0;
    size_t mtlDrawSkipNoPsoCount = 0;
    size_t mtlDrawSkipCountRangeCount = 0;
    size_t mtlDrawSkipNoVboCount = 0;
    size_t mtlDrawStripExpandedCount = 0;
    size_t mtlDrawSkipPrimHist[6] = {0, 0, 0, 0, 0, 0};
    size_t mtlVkShaderLoweredCount = 0;
    uint64_t mtlActiveTex0 = 0;
    uint64_t mtlActiveTex1 = 0;
    bool mtlLastHasViewport = false;
    float mtlLastVpX = 0.0f;
    float mtlLastVpY = 0.0f;
    float mtlLastVpW = 0.0f;
    float mtlLastVpH = 0.0f;
    float mtlDrawableW = 0.0f;
    float mtlDrawableH = 0.0f;
    bool mtlHasClearColor = false;
    float mtlClearR = 0.04f;
    float mtlClearG = 0.05f;
    float mtlClearB = 0.08f;
    float mtlClearA = 1.0f;
    size_t nsLogSuppressedCount = 0;
    size_t mtlHandlersInvoked = 0;
    size_t mtlHandlersDropped = 0;
    uint64_t cachedDrawableHandle = 0;
    uint64_t cachedDrawableTexHandle = 0;
    std::vector<PendingMtlHandler> mtlPendingHandlers;
    std::vector<PendingMtlHandler> mtlReadyHandlers;
    std::vector<PendingGcdBlock> gcdPendingBlocks;
    size_t gcdEnqueueCount = 0;
    size_t gcdSyncRunCount = 0;
    size_t gcdAsyncRunCount = 0;
    size_t gcdDropCount = 0;
    size_t gcdLogCount = 0;
    std::vector<NotificationObserverRecord> notifObservers;
    std::vector<PendingNotifDispatch> pendingNotifs;
    size_t notifPostCount = 0;
    size_t notifDispatchCount = 0;
    size_t notifDropCount = 0;
    size_t notifLogCount = 0;
    std::vector<PendingTimerRecord> timers;
    size_t timerScheduleCount = 0;
    size_t timerFireCount = 0;
    size_t timerDropCount = 0;
    size_t timerInvalidateCount = 0;
    std::unordered_map<std::string, size_t> mtlSelectorCounts;
    std::unordered_map<std::string, size_t> mtlCatchallCounts;
    std::unordered_map<std::string, size_t> objcSelCounts;
    std::vector<GuestFreeBlock> heapFreeList;
    size_t heapFreeCount = 0;
    size_t heapReusedCount = 0;
    uint64_t heapFreedBytes = 0;
    uint64_t heapReusedBytes = 0;
    uint64_t heapBigAllocCount = 0;
    uint64_t heapBigAllocBytes = 0;
    uint64_t heapMaxSingleAlloc = 0;
    uint64_t heapLastBigCallerLr = 0;
    size_t heapOomCount = 0;
    int currentInitIdx = -1;
    std::vector<BigAllocCallerStat> bigAllocByLr;
    std::vector<BigAllocInitStat> bigAllocByInit;
    std::vector<std::string> bigAllocSamples;
    size_t bigAllocInitSampleCount = 0;
    size_t bigAllocMainSampleCount = 0;
    uint64_t operatorDeleteFreeCount = 0;
    uint64_t cachedMainThread = 0;
    uint64_t currentMachThreadId = 0x102ULL;
    uint64_t currentPthreadHandle = 0;
    uint32_t currentHeldMutexCount = 0;
    uint64_t coopWaitMutexAddr = 0;
    uint64_t coopWaitCondAddr = 0;
    uint64_t coopCondRelockMutexAddr = 0;
    uint64_t coopWakeMutexAddr = 0;
    uint64_t coopSignalCondAddr = 0;
    bool coopSignalBroadcast = false;
    bool coopWaitIsTimed = false;
    bool coopYieldRequested = false;
    bool coopThreadExitRequested = false;
    size_t mutexContendCount = 0;
    size_t condSignalCount = 0;
    size_t condBroadcastCount = 0;
    size_t condWakeMatchCount = 0;
    size_t condWakeMissCount = 0;
    size_t mainCondWaitCount = 0;
    size_t mainCondTimedWaitCount = 0;
    size_t mainCondTimeoutCount = 0;
    size_t mainTimedWaitNoSigStreak = 0;
    uint64_t lastMainTimedWaitCond = 0;
    size_t cppStringResizeCount = 0;
    size_t cppStringAppendCount = 0;
    uint64_t lastMainCondAddr = 0;
    uint64_t lastMainCondMutexAddr = 0;
    std::vector<std::string> condSyncLog;
    std::array<Mtx3bEventRecord, 16> mtx3bRing{};
    size_t mtx3bRingHead = 0;
    size_t mtx3bRingCount = 0;
    RawBtSnapshot lastMainMtx3bBt{};
    RawBtSnapshot lastMainMtx3bUnlockBt{};
    RawBtSnapshot lastMainMtxD3Bt{};
    RawBtSnapshot lastMainMtx208Bt{};
    RawBtSnapshot lastWorkerMtx3bBt{};
    size_t mainMtx3bLockCount = 0;
    size_t mainMtx3bUnlockCount = 0;
    size_t mainMtxD3LockCount = 0;
    size_t mainMtxD3UnlockCount = 0;
    bool coopAnyMutexWaiter = false;
    uint32_t coopMutexEpoch = 1;
    std::array<FastMutexCacheEntry, 32> mutexCache{};
    uint64_t hotMutexFastCalls = 0;
    uint64_t hotMutexCacheHits = 0;
    uint64_t hotMutexSkipFlushCalls = 0;
    uint64_t hotMutexDiagCalls = 0;
    std::unordered_map<uint64_t, CoopMutexState> coopMutexes;
    std::array<uint64_t, 64> tlsSlots{};
    std::vector<SpawnedThreadRecord> spawnedThreads;

    inline CoopMutexState& getOrCreateCoopMutexFast(uint64_t mtx, bool& outCacheHit) {
        const size_t slot = static_cast<size_t>(((mtx >> 6) ^ (mtx >> 13)) & 31u);
        auto& ent = mutexCache[slot];
        if (__builtin_expect(ent.epoch == coopMutexEpoch && ent.addr == mtx && ent.state != nullptr, 1)) {
            outCacheHit = true;
            return *ent.state;
        }
        outCacheHit = false;
        CoopMutexState& st = coopMutexes[mtx];
        ent.addr = mtx;
        ent.state = &st;
        ent.epoch = coopMutexEpoch;
        return st;
    }

    inline CoopMutexState* findCoopMutexFast(uint64_t mtx, bool& outCacheHit) {
        const size_t slot = static_cast<size_t>(((mtx >> 6) ^ (mtx >> 13)) & 31u);
        auto& ent = mutexCache[slot];
        if (__builtin_expect(ent.epoch == coopMutexEpoch && ent.addr == mtx && ent.state != nullptr, 1)) {
            outCacheHit = true;
            return ent.state;
        }
        outCacheHit = false;
        auto it = coopMutexes.find(mtx);
        if (it == coopMutexes.end()) return nullptr;
        CoopMutexState* ptr = &it->second;
        ent.addr = mtx;
        ent.state = ptr;
        ent.epoch = coopMutexEpoch;
        return ptr;
    }
};

// Clean-room Foundation/UIKit/QuartzCore/C-runtime HLE dispatcher (objc_hle_shims.cpp)
bool tryHandleExtendedCFunction(HleDispatchContext& ctx, const std::string& symName, bool& outHalted);
bool tryHandleExtendedObjcMsgSend(
    HleDispatchContext& ctx,
    uint64_t rx,
    const std::string& rxDesc,
    const std::string& rxBindCls,
    const std::string& instCls,
    const std::string& selStr
);
bool isExtendedHleInstanceSelector(const std::string& clsName, const std::string& sel);
bool isExtendedHleClassSelector(const std::string& clsName, const std::string& sel);
bool tryHandleExtendedDataBind(HleDispatchContext& ctx, const std::string& symName, uint32_t destReg);
void resetGuestVfs();
std::string formatGuestVfsSummary();

// D. Metal to Vulkan Graphics Backend
struct VulkanDeviceInfo {
    bool ok = false;
    bool logicalDeviceCreated = false;
    bool commandPoolCreated = false;
    std::string deviceName;
    uint32_t vendorId = 0;
    uint32_t deviceId = 0;
    uint32_t apiMajor = 0;
    uint32_t apiMinor = 0;
    uint64_t deviceLocalMemBytes = 0;
    uint32_t maxImageDimension2D = 0;
    uint32_t maxBoundDescriptorSets = 0;
    uint32_t maxVertexInputAttributes = 0;
    uint32_t maxColorAttachments = 0;
    uint32_t graphicsQueueFamilyIndex = 0;
    bool hasGraphicsQueue = false;
    bool hasSurfaceExt = false;
    bool hasAndroidSurfaceExt = false;
    bool hasSwapchainExt = false;
    bool swapchainDeviceEnabled = false;
    bool spirvVertexModuleOk = false;
    bool spirvFragmentModuleOk = false;
    bool renderPassOk = false;
    bool gfxPipelineOk = false;
    uint32_t maxSampledImages = 0;
    bool samplerAnisotropy = false;
    bool astcLdr = false;
    bool logicOp = false;
    std::string error;
};

struct MetalLibrarySummary {
    bool valid = false;
    std::string path;
    std::string fileName;
    uint64_t fileSizeBytes = 0;
    uint16_t platform = 0;
    uint16_t versionMajor = 0;
    uint16_t versionMinor = 0;
    uint8_t fileType = 0;
    uint8_t osType = 0;
    uint64_t funcListOffset = 0;
    uint64_t funcListSize = 0;
    uint64_t bitcodeOffset = 0;
    uint64_t bitcodeSizeBytes = 0;
    uint32_t declaredFunctionCount = 0;
    uint32_t firstEntryLen = 0;
    bool hasAirBitcodeMagic = false;
    uint32_t functionCount = 0;
    uint32_t vertexCount = 0;
    uint32_t fragmentCount = 0;
    uint32_t kernelCount = 0;
    uint32_t otherCount = 0;
    std::vector<std::string> sampleFunctions;
    std::string error;
};

struct AirBitcodeSummary {
    bool wrapped = false;
    uint32_t wrapperVersion = 0;
    uint32_t wrapperOffset = 0;
    uint32_t wrapperSize = 0;
    uint32_t wrapperCpuType = 0;
    bool bcMagicOk = false;
    bool parsedOk = false;
    uint64_t totalBits = 0;
    uint64_t bitsConsumed = 0;
    uint32_t totalBlocks = 0;
    uint32_t totalAbbrevs = 0;
    uint32_t totalRecords = 0;
    uint32_t typeRecords = 0;
    uint32_t constRecords = 0;
    uint32_t globalVarRecords = 0;
    uint32_t funcDeclRecords = 0;
    uint32_t fnInstRecords = 0;
    uint32_t metadataRecords = 0;
    uint32_t metaStrBlobCount = 0;
    uint32_t metaStrBlobBytes = 0;
    std::string triple;
    std::string dataLayout;
    std::string blockHistogram;
    std::string fnTopOps;
    std::string strtabPeek;
    std::string vstSymbols;
    std::string metaStrPeek;
    std::string airStrings;
    std::string typesDump;
    std::string fnDeclsDump;
    std::string constDump;
    std::string mdDump;
    std::string fnBodyDump;
    std::string error;
};

struct AirSpirvCompileResult {
    bool parsedOk = false;
    bool compiledOk = false;
    bool bindingsProvisional = true;
    bool bodyLowered = false;
    std::string stage;
    std::string entryName;
    std::string error;
    uint32_t argCount = 0;
    uint32_t bbCount = 0;
    uint32_t instCount = 0;
    uint32_t intrinsicCount = 0;
    uint32_t mdStringCount = 0;
    uint32_t decodedInstCount = 0;
    uint32_t loweredInstCount = 0;
    std::string mdSample;
    std::string bindSummary;
    std::string decodedIrDump;
    std::vector<uint32_t> spirvWords;
};

MetalLibrarySummary inspectMetalLibraryFile(const std::string& filePath);
MetalLibrarySummary inspectMetalLibraryBuffer(const uint8_t* data, size_t size, const std::string& label);
AirBitcodeSummary inspectAirBitcodeBuffer(const uint8_t* data, size_t size);
AirSpirvCompileResult compileAirToSpirvDiagnostic(
    const uint8_t* bitcodeData,
    size_t bitcodeSize,
    const std::string& entryHint
);
std::vector<MetalLibrarySummary> scanBundleMetalLibraries(const std::string& bundleDir, size_t maxFiles = 8);
std::vector<uint32_t> buildSpirvPassThroughVertexModule();
std::vector<uint32_t> buildSpirvSolidColorFragmentModule();

struct MtlVertexAttrDesc {
    uint32_t location = 0;
    uint32_t mtlFormat = 0;
    uint32_t offset = 0;
    uint32_t bufferIndex = 0;
};

struct MtlVertexLayoutDesc {
    uint32_t bufferIndex = 0;
    uint32_t stride = 0;
    uint32_t stepFunction = 1;
    uint32_t stepRate = 0;
};

struct MtlPipelineCreateDesc {
    uint64_t psoHandle = 0;
    std::vector<uint32_t> vsSpirv;
    std::vector<uint32_t> fsSpirv;
    bool blendEnabled = false;
    uint32_t srcRgb = 1;
    uint32_t dstRgb = 0;
    uint32_t opRgb = 0;
    uint32_t srcA = 1;
    uint32_t dstA = 0;
    uint32_t opA = 0;
    uint32_t writeMask = 15;
    std::vector<MtlVertexAttrDesc> attrs;
    std::vector<MtlVertexLayoutDesc> layouts;
};

struct MtlDrawPacket {
    uint64_t psoHandle = 0;
    uint32_t primType = 3; // MTLPrimitiveTypeTriangle
    uint32_t vertexStart = 0;
    uint32_t vertexCount = 0;
    std::vector<uint8_t> vb20;
    std::vector<uint8_t> vb10;
    std::vector<uint8_t> vb11;
    std::vector<uint8_t> vb12;
    std::vector<uint8_t> vb13;
    std::vector<uint8_t> fb12;
    uint64_t tex0Handle = 0;
    uint64_t tex1Handle = 0;
    bool hasViewport = false;
    float vpX = 0.0f;
    float vpY = 0.0f;
    float vpW = 0.0f;
    float vpH = 0.0f;
    float logicalW = 2168.0f;
    float logicalH = 1080.0f;
};

struct VulkanSwapchainState {
    bool hasSurface = false;
    bool hasSwapchain = false;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t vkFormat = 0;
    uint32_t imageCount = 0;
    uint64_t presentCount = 0;
    uint64_t drawPresentCount = 0;
    uint64_t queuedDrawCount = 0;
    std::string status = "No ANativeWindow surface attached yet";
};

class MetalVulkanBackend {
public:
    static VulkanDeviceInfo probeDeviceInfo();
    std::string probeVulkan();
    EngineStatus initialize(const std::string& resolutionScale, std::string& outReport);
    bool attachNativeWindow(void* nativeWindow, std::string& outReport);
    void detachNativeWindow();
    bool presentClearFrame(float r, float g, float b, float a, std::string& outError);
    bool uploadTexture2D(
        uint64_t texHandle,
        uint32_t width,
        uint32_t height,
        uint32_t mtlFormat,
        uint32_t mipLevel,
        const uint8_t* pixels,
        size_t dataBytes,
        uint32_t bytesPerRow,
        std::string& outError
    );
    bool createTextureView(
        uint64_t viewHandle,
        uint64_t parentHandle,
        uint32_t mtlFormat,
        std::string& outError
    );
    bool createPipelineState(const MtlPipelineCreateDesc& desc, std::string& outError);
    void queueDrawCall(MtlDrawPacket&& pkt);
    bool hasQueuedDraws() const;
    bool presentFrameWithDraws(
        float clearR,
        float clearG,
        float clearB,
        float clearA,
        uint32_t& outDrawsExecuted,
        uint32_t& outDrawsFailed,
        std::string& outError,
        std::string* outDiag = nullptr
    );
    bool validateSpirvModule(const std::vector<uint32_t>& words, std::string& outError);
    VulkanSwapchainState swapchainState() const;
    void shutdown();

private:
    void detachNativeWindowUnlocked();

    mutable std::mutex mutex_;
    bool initialized_ = false;
    VulkanSwapchainState swapState_{};
    void* vkState_ = nullptr;
    std::vector<MtlDrawPacket> pendingDraws_;
    uint32_t drawExecLogged_ = 0u;
    uint32_t drawFailLogged_ = 0u;
    uint32_t drawPresentSeq_ = 0u;
    uint64_t lastLoggedPso_ = 0ULL;
    uint64_t lastLoggedTex0_ = 0ULL;
};

// E. AAudio Game Audio Engine
class AudioEngine {
public:
    EngineStatus initialize(int32_t sampleRateHz, std::string& outReport);
    void shutdown();

private:
    void* streamHandle_ = nullptr;
    bool initialized_ = false;
};

} // namespace loko2k

#endif // LOKO2K_SUBSYSTEMS_H
