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

} // namespace loko2k
