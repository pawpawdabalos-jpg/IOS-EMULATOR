#include "loko2k_subsystems.h"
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
        symbolName == "_objc_retainAutorelease" ||
        symbolName == "_objc_retainAutoreleasedReturnValue" ||
        symbolName == "_objc_autoreleaseReturnValue" ||
        symbolName == "_objc_claimAutoreleasedReturnValue") {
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
