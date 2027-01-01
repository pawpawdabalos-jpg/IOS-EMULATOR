#include "loko2k_subsystems.h"
#include <algorithm>
#include <cstddef>
#include <sstream>

namespace loko2k {

EngineStatus IosRuntime::auditDylibs(
    const std::vector<std::string>& dylibs,
    std::vector<std::string>& missingOut
) {
    missingOut.clear();
    // Currently no Apple proprietary frameworks are reimplemented natively.
    // Every linked iOS system library is reported honestly as missing.
    for (const auto& dylib : dylibs) {
        if (dylib.rfind("/System/Library/", 0) == 0 ||
            dylib.rfind("/usr/lib/", 0) == 0) {
            missingOut.push_back(dylib);
        }
    }
    return missingOut.empty() ? EngineStatus::Ok : EngineStatus::MissingDynamicLibrary;
}

std::string IosRuntime::buildMissingApiReport(const std::vector<std::string>& missingOut) const {
    if (missingOut.empty()) {
        return "No unresolved /System/Library/ or /usr/lib/ dependencies detected.";
    }
    std::ostringstream oss;
    oss << "Missing iOS runtime frameworks/libraries (" << missingOut.size() << "): ";
    const size_t limit = missingOut.size() < 8 ? missingOut.size() : 8;
    for (size_t i = 0; i < limit; ++i) {
        if (i > 0) oss << ", ";
        oss << missingOut[i];
    }
    if (missingOut.size() > limit) {
        oss << " (+ " << (missingOut.size() - limit) << " more)";
    }
    oss << ". Requires Objective-C runtime (objc_msgSend), Foundation, UIKit, Metal, AVFoundation, and GameKit/Arcade shims.";
    return oss.str();
}

void IosRuntime::resetShimState() {
    autoreleasePoolStack_.clear();
    nextPoolToken_ = 0x100001ULL;
    stringObjects_.clear();
    objectInstances_.clear();
    windows_.clear();
    mainScreenHandle_ = 0;
    nextObjectHandle_ = 0x1F800000ULL;
    objArenaWrapCount_ = 0;
    autoPoolRing_.fill(0);
    autoPoolCursor_ = 0;
    mtlCmdBufRing_.fill(0);
    mtlCmdBufCursor_ = 0;
    mtlRenderPassDescRing_.fill(0);
    mtlRenderPassDescCursor_ = 0;
    singletons_.clear();
    viewLayers_.clear();
    objProps_.clear();
    objDoubleProps_.clear();
    objStrProps_.clear();
    arrayStore_.clear();
    dictStore_.clear();
    hleClassByName_.clear();
    hleClassByHandle_.clear();
    displayLinkHandle_ = 0;
    displayLinkTarget_ = 0;
    displayLinkSelectorPtr_ = 0;
    displayLinkSelectorName_.clear();
    displayLinkPaused_ = false;
    displayLinkPreferredFps_ = 60;
    pendingThreads_.clear();
}

static uint64_t advanceObjHandleArena(uint64_t& cursor, uint64_t stride, uint64_t& wrapCount) {
    // Layout: [0x1F800000..0x1F900000) Obj-C primary, [0x1F900000..0x1FA00000) kGuestFileBase,
    //         [0x1FA00000..0x1FFE0000) Obj-C overflow, [0x20000000..) guestHeap.
    constexpr uint64_t kFileStart = 0x1F900000ULL;
    constexpr uint64_t kOverflowStart = 0x1FA00000ULL;
    constexpr uint64_t kObjArenaEnd = 0x1FFE0000ULL;
    if ((cursor < kFileStart && cursor + stride > kFileStart) ||
        (cursor >= kFileStart && cursor < kOverflowStart)) {
        cursor = kOverflowStart;
    }
    if (cursor + stride > kObjArenaEnd) {
        cursor = kOverflowStart;
        wrapCount++;
    }
    const uint64_t handle = cursor;
    cursor += stride;
    return handle;
}

uint64_t IosRuntime::createStringObject(const std::string& value) {
    const uint64_t handle = advanceObjHandleArena(nextObjectHandle_, 0x10ULL, objArenaWrapCount_);
    stringObjects_[handle] = value;
    return handle;
}

bool IosRuntime::lookupStringObject(uint64_t handle, std::string& outValue) const {
    auto it = stringObjects_.find(handle);
    if (it == stringObjects_.end()) return false;
    outValue = it->second;
    return true;
}

uint64_t IosRuntime::createObjectInstance(const std::string& className, uint64_t guestClassPtr) {
    if (className == "NSAutoreleasePool" && guestClassPtr == 0) {
        const size_t slot = autoPoolCursor_ & (autoPoolRing_.size() - 1u);
        autoPoolCursor_++;
        if (autoPoolRing_[slot] == 0) {
            autoPoolRing_[slot] = advanceObjHandleArena(nextObjectHandle_, 0x40ULL, objArenaWrapCount_);
            objectInstances_[autoPoolRing_[slot]] = SyntheticObject{className, 0};
        }
        return autoPoolRing_[slot];
    }
    if (className == "MTLCommandBuffer" && guestClassPtr == 0) {
        const size_t slot = mtlCmdBufCursor_ & (mtlCmdBufRing_.size() - 1u);
        mtlCmdBufCursor_++;
        if (mtlCmdBufRing_[slot] == 0) {
            mtlCmdBufRing_[slot] = advanceObjHandleArena(nextObjectHandle_, 0x100ULL, objArenaWrapCount_);
            objectInstances_[mtlCmdBufRing_[slot]] = SyntheticObject{className, 0};
        } else {
            objectInstances_[mtlCmdBufRing_[slot]] = SyntheticObject{className, 0};
            clearObjProps(mtlCmdBufRing_[slot]);
        }
        return mtlCmdBufRing_[slot];
    }
    if (className == "MTLRenderPassDescriptor" && guestClassPtr == 0) {
        const size_t slot = mtlRenderPassDescCursor_ & (mtlRenderPassDescRing_.size() - 1u);
        mtlRenderPassDescCursor_++;
        if (mtlRenderPassDescRing_[slot] == 0) {
            mtlRenderPassDescRing_[slot] = advanceObjHandleArena(nextObjectHandle_, 0x100ULL, objArenaWrapCount_);
            objectInstances_[mtlRenderPassDescRing_[slot]] = SyntheticObject{className, 0};
        } else {
            const uint64_t rp = mtlRenderPassDescRing_[slot];
            objectInstances_[rp] = SyntheticObject{className, 0};
            // Preserve nested attachment array/object links while clearing stale pass state.
            uint64_t colArr = 0, dAtt = 0, sAtt = 0;
            if (getObjProp(rp, "colorAttachments", colArr) && colArr != 0ULL) {
                for (int ci = 0; ci < 8; ++ci) {
                    uint64_t att = 0;
                    if (getObjProp(colArr, "c" + std::to_string(ci), att) && att != 0ULL) {
                        clearObjProps(att);
                    }
                }
            }
            if (getObjProp(rp, "depthAttachment", dAtt) && dAtt != 0ULL) clearObjProps(dAtt);
            if (getObjProp(rp, "stencilAttachment", sAtt) && sAtt != 0ULL) clearObjProps(sAtt);
        }
        return mtlRenderPassDescRing_[slot];
    }
    const uint64_t handle = advanceObjHandleArena(nextObjectHandle_, 0x100ULL, objArenaWrapCount_);
    objectInstances_[handle] = SyntheticObject{className, guestClassPtr};
    return handle;
}

bool IosRuntime::lookupObjectInstance(uint64_t handle, std::string& outClassName, uint64_t& outGuestClassPtr) const {
    auto it = objectInstances_.find(handle);
    if (it == objectInstances_.end()) return false;
    outClassName = it->second.className;
    outGuestClassPtr = it->second.guestClassPtr;
    return true;
}

void IosRuntime::setDisplayMetrics(double widthPt, double heightPt, double scale) {
    if (widthPt > 0.0) displayWidthPt_ = widthPt;
    if (heightPt > 0.0) displayHeightPt_ = heightPt;
    if (scale > 0.0) displayScale_ = scale;
}

uint64_t IosRuntime::getOrCreateMainScreen() {
    if (mainScreenHandle_ == 0) {
        mainScreenHandle_ = createObjectInstance("UIScreen", 0);
    }
    return mainScreenHandle_;
}

void IosRuntime::setWindowFrame(uint64_t windowHandle, double x, double y, double w, double h) {
    auto& win = windows_[windowHandle];
    win.x = x;
    win.y = y;
    win.w = w;
    win.h = h;
}

bool IosRuntime::getWindowFrame(uint64_t windowHandle, double& x, double& y, double& w, double& h) const {
    auto it = windows_.find(windowHandle);
    if (it == windows_.end()) return false;
    x = it->second.x;
    y = it->second.y;
    w = it->second.w;
    h = it->second.h;
    return true;
}

void IosRuntime::setWindowRootVC(uint64_t windowHandle, uint64_t vcHandle) {
    windows_[windowHandle].rootViewController = vcHandle;
}

uint64_t IosRuntime::getWindowRootVC(uint64_t windowHandle) const {
    auto it = windows_.find(windowHandle);
    return (it == windows_.end()) ? 0 : it->second.rootViewController;
}

void IosRuntime::addWindowSubview(uint64_t windowHandle, uint64_t subviewHandle) {
    windows_[windowHandle].subviews.push_back(subviewHandle);
}

void IosRuntime::setWindowKeyAndVisible(uint64_t windowHandle, bool visible) {
    windows_[windowHandle].keyAndVisible = visible;
}

void IosRuntime::setViewBackgroundColor(uint64_t viewHandle, uint64_t colorHandle) {
    windows_[viewHandle].backgroundColor = colorHandle;
}

uint64_t IosRuntime::getViewBackgroundColor(uint64_t viewHandle) const {
    auto it = windows_.find(viewHandle);
    return (it == windows_.end()) ? 0 : it->second.backgroundColor;
}

void IosRuntime::setViewContentScaleFactor(uint64_t viewHandle, double scale) {
    windows_[viewHandle].contentScaleFactor = scale;
}

double IosRuntime::getViewContentScaleFactor(uint64_t viewHandle) const {
    auto it = windows_.find(viewHandle);
    return (it == windows_.end()) ? 1.0 : it->second.contentScaleFactor;
}

void IosRuntime::setViewOpaque(uint64_t viewHandle, bool opaque) {
    windows_[viewHandle].opaque = opaque;
}

bool IosRuntime::isViewOpaque(uint64_t viewHandle) const {
    auto it = windows_.find(viewHandle);
    return (it == windows_.end()) ? true : it->second.opaque;
}

void IosRuntime::setAppBundlePaths(const std::string& executablePath) {
    appExecutablePath_ = executablePath;
    const size_t slash = executablePath.find_last_of('/');
    if (slash != std::string::npos && slash > 0) {
        appBundlePath_ = executablePath.substr(0, slash);
        const size_t parentSlash = appBundlePath_.find_last_of('/');
        appBundleDirName_ = (parentSlash != std::string::npos)
            ? appBundlePath_.substr(parentSlash + 1)
            : appBundlePath_;
    } else {
        appBundlePath_.clear();
        appBundleDirName_.clear();
    }
}

uint64_t IosRuntime::getOrCreateSingleton(const std::string& className) {
    auto it = singletons_.find(className);
    if (it != singletons_.end()) return it->second;
    const uint64_t handle = createObjectInstance(className, 0);
    singletons_[className] = handle;
    return handle;
}

uint64_t IosRuntime::getOrCreateViewLayer(uint64_t viewHandle, const std::string& layerClassName) {
    auto it = viewLayers_.find(viewHandle);
    if (it != viewLayers_.end()) return it->second;
    const uint64_t layerHandle = createObjectInstance(layerClassName, 0);
    viewLayers_[viewHandle] = layerHandle;
    return layerHandle;
}

void IosRuntime::setObjProp(uint64_t handle, const std::string& key, uint64_t value) {
    objProps_[handle][key] = value;
}

bool IosRuntime::getObjProp(uint64_t handle, const std::string& key, uint64_t& outValue) const {
    auto oIt = objProps_.find(handle);
    if (oIt == objProps_.end()) return false;
    auto kIt = oIt->second.find(key);
    if (kIt == oIt->second.end()) return false;
    outValue = kIt->second;
    return true;
}

void IosRuntime::setObjDoubleProp(uint64_t handle, const std::string& key, double value) {
    objDoubleProps_[handle][key] = value;
}

bool IosRuntime::getObjDoubleProp(uint64_t handle, const std::string& key, double& outValue) const {
    auto oIt = objDoubleProps_.find(handle);
    if (oIt == objDoubleProps_.end()) return false;
    auto kIt = oIt->second.find(key);
    if (kIt == oIt->second.end()) return false;
    outValue = kIt->second;
    return true;
}

void IosRuntime::setObjStrProp(uint64_t handle, const std::string& key, const std::string& value) {
    objStrProps_[handle][key] = value;
}

bool IosRuntime::getObjStrProp(uint64_t handle, const std::string& key, std::string& outValue) const {
    auto oIt = objStrProps_.find(handle);
    if (oIt == objStrProps_.end()) return false;
    auto kIt = oIt->second.find(key);
    if (kIt == oIt->second.end()) return false;
    outValue = kIt->second;
    return true;
}

void IosRuntime::clearObjProps(uint64_t handle) {
    objProps_.erase(handle);
    objDoubleProps_.erase(handle);
    objStrProps_.erase(handle);
}

void IosRuntime::arrayAppend(uint64_t arrHandle, uint64_t item) {
    arrayStore_[arrHandle].push_back(item);
}

void IosRuntime::arrayClear(uint64_t arrHandle) {
    auto it = arrayStore_.find(arrHandle);
    if (it != arrayStore_.end()) it->second.clear();
}

void IosRuntime::arrayInsert(uint64_t arrHandle, size_t idx, uint64_t item) {
    auto& vec = arrayStore_[arrHandle];
    if (idx >= vec.size()) {
        vec.push_back(item);
    } else {
        vec.insert(vec.begin() + static_cast<std::ptrdiff_t>(idx), item);
    }
}

void IosRuntime::arrayReplace(uint64_t arrHandle, size_t idx, uint64_t item) {
    auto it = arrayStore_.find(arrHandle);
    if (it != arrayStore_.end() && idx < it->second.size()) {
        it->second[idx] = item;
    }
}

void IosRuntime::arrayRemoveAt(uint64_t arrHandle, size_t idx) {
    auto it = arrayStore_.find(arrHandle);
    if (it != arrayStore_.end() && idx < it->second.size()) {
        it->second.erase(it->second.begin() + static_cast<std::ptrdiff_t>(idx));
    }
}

void IosRuntime::arrayRemoveObject(uint64_t arrHandle, uint64_t item) {
    auto it = arrayStore_.find(arrHandle);
    if (it == arrayStore_.end()) return;
    auto& vec = it->second;
    vec.erase(std::remove(vec.begin(), vec.end(), item), vec.end());
}

const std::vector<uint64_t>* IosRuntime::arrayItems(uint64_t arrHandle) const {
    auto it = arrayStore_.find(arrHandle);
    return (it == arrayStore_.end()) ? nullptr : &it->second;
}

void IosRuntime::dictSet(uint64_t dictHandle, const std::string& key, uint64_t val) {
    dictStore_[dictHandle][key] = val;
}

bool IosRuntime::dictGet(uint64_t dictHandle, const std::string& key, uint64_t& outVal) const {
    auto dIt = dictStore_.find(dictHandle);
    if (dIt == dictStore_.end()) return false;
    auto kIt = dIt->second.find(key);
    if (kIt == dIt->second.end()) return false;
    outVal = kIt->second;
    return true;
}

void IosRuntime::dictRemove(uint64_t dictHandle, const std::string& key) {
    auto dIt = dictStore_.find(dictHandle);
    if (dIt != dictStore_.end()) dIt->second.erase(key);
}

void IosRuntime::dictClear(uint64_t dictHandle) {
    auto dIt = dictStore_.find(dictHandle);
    if (dIt != dictStore_.end()) dIt->second.clear();
}

const std::unordered_map<std::string, uint64_t>* IosRuntime::dictItems(uint64_t dictHandle) const {
    auto it = dictStore_.find(dictHandle);
    return (it == dictStore_.end()) ? nullptr : &it->second;
}

uint64_t IosRuntime::getOrCreateHleClass(const std::string& className) {
    auto it = hleClassByName_.find(className);
    if (it != hleClassByName_.end()) return it->second;
    const uint64_t handle = nextObjectHandle_;
    nextObjectHandle_ += 0x10ULL;
    hleClassByName_[className] = handle;
    hleClassByHandle_[handle] = className;
    return handle;
}

bool IosRuntime::lookupHleClass(uint64_t handle, std::string& outClassName) const {
    auto it = hleClassByHandle_.find(handle);
    if (it == hleClassByHandle_.end()) return false;
    outClassName = it->second;
    return true;
}

void IosRuntime::setDisplayLinkCallback(
    uint64_t linkHandle,
    uint64_t target,
    uint64_t selPtr,
    const std::string& selName
) {
    displayLinkHandle_ = linkHandle;
    displayLinkTarget_ = target;
    displayLinkSelectorPtr_ = selPtr;
    displayLinkSelectorName_ = selName;
}

void IosRuntime::enqueuePendingThread(const PendingThreadEntry& entry) {
    pendingThreads_.push_back(entry);
}

bool IosRuntime::popPendingThread(PendingThreadEntry& outEntry) {
    if (pendingThreads_.empty()) return false;
    outEntry = pendingThreads_.front();
    pendingThreads_.erase(pendingThreads_.begin());
    return true;
}

bool IosRuntime::handleMinimalMsgSend(
    uint64_t receiverX0,
    const std::string& selector,
    const std::string& receiverDesc,
    uint64_t& outReturnX0,
    std::string& outNote
) {
    // Real NSObject root semantics: [cls class] == cls, [obj class] == object's Class, [obj self/retain/autorelease] == obj
    if (selector == "class") {
        uint64_t ret = receiverX0;
        std::string instCls;
        uint64_t guestClsPtr = 0;
        if (lookupObjectInstance(receiverX0, instCls, guestClsPtr)) {
            if (guestClsPtr != 0) {
                ret = guestClsPtr;
            } else if (!instCls.empty()) {
                ret = getOrCreateHleClass(instCls);
            }
        }
        outReturnX0 = ret;
        std::ostringstream oss;
        oss << "HLE objc_msgSend([" << receiverDesc << " class]) -> 0x" << std::hex << ret;
        outNote = oss.str();
        return true;
    }
    if (selector == "self" || selector == "retain" || selector == "autorelease") {
        outReturnX0 = receiverX0;
        std::ostringstream oss;
        oss << "HLE objc_msgSend([" << receiverDesc << " " << selector
            << "]) -> 0x" << std::hex << receiverX0;
        outNote = oss.str();
        return true;
    }
    if (selector == "release") {
        outReturnX0 = 0;
        outNote = "HLE objc_msgSend([" + receiverDesc + " release]) (no-op in trace arena)";
        return true;
    }
    return false;
}

bool IosRuntime::handleMinimalObjcShim(
    const std::string& symbolName,
    uint64_t argX0,
    uint64_t& outReturnX0,
    std::string& outNote
) {
    if (symbolName == "_objc_autoreleasePoolPush") {
        const uint64_t token = nextPoolToken_++;
        autoreleasePoolStack_.push_back(token);
        outReturnX0 = token;
        std::ostringstream oss;
        oss << "HLE shim _objc_autoreleasePoolPush() -> pool=0x" << std::hex << token
            << std::dec << " (depth=" << autoreleasePoolStack_.size() << ")";
        outNote = oss.str();
        return true;
    }
    if (symbolName == "_objc_autoreleasePoolPop") {
        while (!autoreleasePoolStack_.empty()) {
            const uint64_t top = autoreleasePoolStack_.back();
            autoreleasePoolStack_.pop_back();
            if (top == argX0) break;
        }
        outReturnX0 = 0;
        outNote = "HLE shim _objc_autoreleasePoolPop() (depth=" + std::to_string(autoreleasePoolStack_.size()) + ")";
        return true;
    }
    if (symbolName == "_objc_retain" ||
        symbolName == "_objc_autorelease" ||
        symbolName == "_objc_retainAutorelease" ||
        symbolName == "_objc_retainAutoreleasedReturnValue" ||
        symbolName == "_objc_autoreleaseReturnValue" ||
        symbolName == "_objc_claimAutoreleasedReturnValue" ||
        symbolName == "_objc_unsafeClaimAutoreleasedReturnValue" ||
        symbolName == "_objc_retainAutoreleaseReturnValue") {
        outReturnX0 = argX0;
        outNote = "HLE shim " + symbolName + "() pass-through (X0 preserved)";
        return true;
    }
    if (symbolName == "_objc_release") {
        outReturnX0 = 0;
        outNote = "HLE shim _objc_release() (no-op in trace arena)";
        return true;
    }
    return false;
}

} // namespace loko2k
