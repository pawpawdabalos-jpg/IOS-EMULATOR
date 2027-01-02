#include "loko2k_subsystems.h"
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <iomanip>
#include <limits>
#include <sstream>
#include <strings.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/utsname.h>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>

namespace loko2k {

namespace {

inline bool inGuestRange(uint64_t addr, uint64_t len, size_t memSize) {
    return addr != 0 && addr <= memSize && (memSize - addr) >= len;
}

std::string readGuestCStr(const uint8_t* mem, size_t memSize, uint64_t addr, size_t maxLen = 256) {
    if (!mem || addr == 0 || addr >= memSize) return "";
    const size_t avail = memSize - static_cast<size_t>(addr);
    const size_t cap = avail < maxLen ? avail : maxLen;
    const char* p = reinterpret_cast<const char*>(mem + addr);
    const size_t len = strnlen(p, cap);
    for (size_t i = 0; i < len; ++i) {
        const unsigned char c = static_cast<unsigned char>(p[i]);
        if (c < 0x20 || c > 0x7E) return "";
    }
    return std::string(p, len);
}

static constexpr uint64_t kHeapArenaStart = 0x20000000ULL;
static constexpr uint64_t kMaxSingleAlloc = 0x08000000ULL; // 128 MB cap per allocation
static constexpr uint64_t kHeapHdrMagic   = 0x4C4F4B4F48454150ULL; // "LOKOHEAP"
static constexpr uint64_t kHeapFreeMagic  = 0x4C4F4B4F46524545ULL; // "LOKOFREE"

uint64_t allocGuestCStr(HleDispatchContext& ctx, const std::string& val) {
    const size_t need = val.size() + 1u;
    const uint64_t step = (static_cast<uint64_t>(need) + 15ULL) & ~15ULL;
    const size_t memSize = ctx.cpu.memorySize();
    if (ctx.nextCStringAddr > ctx.cStringArenaEnd ||
        ctx.cStringArenaEnd - ctx.nextCStringAddr < step ||
        !inGuestRange(ctx.nextCStringAddr, need, memSize)) {
        return 0;
    }
    const uint64_t outPtr = ctx.nextCStringAddr;
    std::memcpy(ctx.cpu.memoryBase() + outPtr, val.c_str(), need);
    ctx.nextCStringAddr += step;
    return outPtr;
}

void recordBigAllocDiag(HleDispatchContext& ctx, uint64_t aligned, uint64_t outPtr, bool isOom) {
    if (aligned < 0x00100000ULL) return;
    const auto& st = ctx.cpu.state();
    const uint64_t lr = st.x[30];
    ctx.heapBigAllocCount++;
    ctx.heapBigAllocBytes += aligned;
    ctx.heapLastBigCallerLr = lr;

    bool foundLr = false;
    for (auto& e : ctx.bigAllocByLr) {
        if (e.lr == lr && e.size == aligned) {
            e.count++;
            if (isOom) e.oomCount++;
            foundLr = true;
            break;
        }
    }
    if (!foundLr && ctx.bigAllocByLr.size() < 16u) {
        ctx.bigAllocByLr.push_back(BigAllocCallerStat{lr, aligned, 1ULL, isOom ? 1ULL : 0ULL});
    }

    bool foundInit = false;
    for (auto& e : ctx.bigAllocByInit) {
        if (e.initIdx == ctx.currentInitIdx) {
            e.count++;
            e.bytes += aligned;
            if (isOom) e.oomCount++;
            foundInit = true;
            break;
        }
    }
    if (!foundInit && ctx.bigAllocByInit.size() < 16u) {
        ctx.bigAllocByInit.push_back(BigAllocInitStat{ctx.currentInitIdx, 1ULL, aligned, isOom ? 1ULL : 0ULL});
    }

    const bool isMain = (ctx.currentInitIdx < 0);
    const bool captureSample = isMain
        ? (ctx.bigAllocMainSampleCount < 2u)
        : (ctx.bigAllocInitSampleCount < 4u);
    if (captureSample) {
        if (isMain) ctx.bigAllocMainSampleCount++;
        else ctx.bigAllocInitSampleCount++;
        const uint8_t* mem = ctx.cpu.memoryBase();
        const size_t memSize = ctx.cpu.memorySize();
        std::ostringstream ss;
        if (isMain) ss << "main";
        else ss << "init[" << ctx.currentInitIdx << "]";
        ss << " sz=0x" << std::hex << aligned << " -> ";
        if (isOom || outPtr == 0) ss << "OOM";
        else ss << "0x" << outPtr;
        ss << " LR=0x" << lr << " FP=0x" << st.x[29] << " SP=0x" << st.sp
           << " X19=0x" << st.x[19] << " X20=0x" << st.x[20]
           << " X21=0x" << st.x[21] << " X22=0x" << st.x[22];
        // Unwind up to 4 guest ARM64 frame records: { prevFP, savedLR }
        uint64_t fp = st.x[29];
        bool firstFrame = true;
        for (int depth = 0; depth < 4; ++depth) {
            if (fp == 0 || (fp & 0x7ULL) != 0 || !inGuestRange(fp, 16ULL, memSize)) break;
            uint64_t prevFp = 0;
            uint64_t savedLr = 0;
            std::memcpy(&prevFp, mem + fp, 8);
            std::memcpy(&savedLr, mem + fp + 8ULL, 8);
            if (savedLr == 0) break;
            ss << (firstFrame ? " bt=" : "<-") << "0x" << savedLr;
            firstFrame = false;
            if (prevFp <= fp) break;
            fp = prevFp;
        }
        ctx.bigAllocSamples.push_back(ss.str());
    }
}

uint64_t allocGuestHeap(HleDispatchContext& ctx, uint64_t size, bool zeroInit, uint64_t align = 16ULL) {
    if (size > kMaxSingleAlloc) {
        ctx.heapOomCount++;
        recordBigAllocDiag(ctx, size, 0, true);
        return 0;
    }
    const uint64_t effAlign = (align >= 16ULL && align <= 0x10000ULL && (align & (align - 1ULL)) == 0) ? align : 16ULL;
    const uint64_t aligned = (size == 0) ? 16ULL : ((size + 15ULL) & ~15ULL);
    if (aligned > kMaxSingleAlloc) {
        ctx.heapOomCount++;
        recordBigAllocDiag(ctx, aligned, 0, true);
        return 0;
    }
    const uint64_t memSize = ctx.cpu.memorySize();
    uint8_t* mem = ctx.cpu.memoryBase();

    if (aligned > ctx.heapMaxSingleAlloc) {
        ctx.heapMaxSingleAlloc = aligned;
    }

    // Attempt free-list best-fit reuse before bumping nextHeapAddr
    size_t bestIdx = ctx.heapFreeList.size();
    uint64_t bestSz = ~0ULL;
    for (size_t i = 0; i < ctx.heapFreeList.size(); ++i) {
        const auto& blk = ctx.heapFreeList[i];
        if (blk.size >= aligned && (blk.ptr % effAlign) == 0 && blk.size < bestSz) {
            if (blk.size <= aligned + (aligned >> 1) + 4096ULL) {
                bestIdx = i;
                bestSz = blk.size;
                if (blk.size == aligned) break;
            }
        }
    }
    if (bestIdx < ctx.heapFreeList.size()) {
        const GuestFreeBlock blk = ctx.heapFreeList[bestIdx];
        ctx.heapFreeList[bestIdx] = ctx.heapFreeList.back();
        ctx.heapFreeList.pop_back();
        if (inGuestRange(blk.ptr - 16ULL, 16ULL, memSize) && inGuestRange(blk.ptr, blk.size, memSize)) {
            std::memcpy(mem + blk.ptr - 8ULL, &kHeapHdrMagic, 8);
            if (zeroInit) {
                std::memset(mem + blk.ptr, 0, static_cast<size_t>(aligned));
            }
            ctx.heapReusedCount++;
            ctx.heapReusedBytes += blk.size;
            recordBigAllocDiag(ctx, aligned, blk.ptr, false);
            return blk.ptr;
        }
    }

    if (ctx.nextHeapAddr > ctx.heapArenaEnd || ctx.heapArenaEnd - ctx.nextHeapAddr < 16ULL) {
        ctx.heapOomCount++;
        recordBigAllocDiag(ctx, aligned, 0, true);
        return 0;
    }
    const uint64_t afterHdr = ctx.nextHeapAddr + 16ULL;
    const uint64_t rem = afterHdr % effAlign;
    const uint64_t pad = (rem == 0) ? 0ULL : (effAlign - rem);
    if (ctx.heapArenaEnd - afterHdr < pad) {
        ctx.heapOomCount++;
        recordBigAllocDiag(ctx, aligned, 0, true);
        return 0;
    }
    const uint64_t outPtr = afterHdr + pad;
    if (ctx.heapArenaEnd - outPtr < aligned || !inGuestRange(outPtr, aligned, memSize)) {
        ctx.heapOomCount++;
        recordBigAllocDiag(ctx, aligned, 0, true);
        return 0;
    }
    if (!inGuestRange(outPtr - 16ULL, 16ULL, memSize)) {
        ctx.heapOomCount++;
        recordBigAllocDiag(ctx, aligned, 0, true);
        return 0;
    }
    std::memcpy(mem + outPtr - 16ULL, &aligned, 8);
    std::memcpy(mem + outPtr - 8ULL, &kHeapHdrMagic, 8);
    ctx.nextHeapAddr = outPtr + aligned;
    // Newly faulted anonymous mmap pages are already zero-filled; skip memset above 4 MB for trace speed.
    if (zeroInit && aligned <= 0x00400000ULL) {
        std::memset(mem + outPtr, 0, static_cast<size_t>(aligned));
    }
    recordBigAllocDiag(ctx, aligned, outPtr, false);
    return outPtr;
}

uint64_t getGuestAllocSize(const HleDispatchContext& ctx, uint64_t ptr) {
    const size_t memSize = ctx.cpu.memorySize();
    if (ptr < kHeapArenaStart + 16ULL || ptr >= ctx.heapArenaEnd || !inGuestRange(ptr - 16ULL, 16ULL, memSize)) {
        return 0;
    }
    const uint8_t* mem = ctx.cpu.memoryBase();
    uint64_t magic = 0;
    uint64_t sz = 0;
    std::memcpy(&magic, mem + ptr - 8ULL, 8);
    if (magic != kHeapHdrMagic) return 0;
    std::memcpy(&sz, mem + ptr - 16ULL, 8);
    if (sz > kMaxSingleAlloc || sz > (ctx.heapArenaEnd - ptr)) return 0;
    return sz;
}

bool freeGuestHeap(HleDispatchContext& ctx, uint64_t ptr) {
    const uint64_t sz = getGuestAllocSize(ctx, ptr);
    if (sz == 0) return false;
    uint8_t* mem = ctx.cpu.memoryBase();
    std::memcpy(mem + ptr - 8ULL, &kHeapFreeMagic, 8);
    ctx.heapFreeCount++;
    ctx.heapFreedBytes += sz;
    // Always retain large (>= 4 KB) freed blocks so 8 MB buffers are recycled; cap tiny blocks.
    if (sz >= 4096ULL || ctx.heapFreeList.size() < 4096u) {
        ctx.heapFreeList.push_back(GuestFreeBlock{ptr, sz});
    }
    return true;
}

bool readObjcStrOrCFStr(HleDispatchContext& ctx, uint64_t handle, std::string& outVal) {
    if (handle == 0) return false;
    if (ctx.runtime.lookupStringObject(handle, outVal)) return true;
    const uint8_t* mem = ctx.cpu.memoryBase();
    const size_t memSize = ctx.cpu.memorySize();
    if (!mem || (handle & (1ULL << 63)) != 0 || !inGuestRange(handle, 32, memSize)) return false;
    // Detect CFConstantString layout: { isa, flags, cStrPtr, length }
    uint64_t isa = 0;
    std::memcpy(&isa, mem + handle, 8);
    if ((isa & (1ULL << 63)) == 0) return false;
    uint64_t cStrPtr = 0;
    uint64_t len = 0;
    std::memcpy(&cStrPtr, mem + handle + 16, 8);
    std::memcpy(&len, mem + handle + 24, 8);
    if (len > 4096 || cStrPtr == 0 || cStrPtr >= memSize) return false;
    const std::string s = readGuestCStr(mem, memSize, cStrPtr, static_cast<size_t>(len) + 1u);
    if (!s.empty() || len == 0) {
        outVal = s;
        return true;
    }
    return false;
}

std::string formatHostUnameNode() {
    struct utsname host{};
    if (::uname(&host) == 0 && host.nodename[0] != '\0') {
        return std::string(host.nodename);
    }
    return "loko2k-android";
}

std::string formatHostUnameRelease() {
    struct utsname host{};
    if (::uname(&host) == 0 && host.release[0] != '\0') {
        return std::string(host.release);
    }
    return "0.0.0";
}

int64_t getRealCpuCount() {
    const long n = ::sysconf(_SC_NPROCESSORS_ONLN);
    return (n > 0) ? static_cast<int64_t>(n) : 4;
}

uint64_t getRealPhysMemory() {
    const long pages = ::sysconf(_SC_PHYS_PAGES);
    const long pgSize = ::sysconf(_SC_PAGESIZE);
    if (pages > 0 && pgSize > 0) {
        return static_cast<uint64_t>(pages) * static_cast<uint64_t>(pgSize);
    }
    return 4ULL * 1024ULL * 1024ULL * 1024ULL;
}

double getRealUptimeSeconds() {
    struct timespec ts{};
    if (::clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) * 1e-9;
    }
    return 0.0;
}

bool pathHasPrefixBoundary(const std::string& p, const std::string& root) {
    if (root.empty() || p.rfind(root, 0) != 0) return false;
    return p.size() == root.size() || p[root.size()] == '/' || root.back() == '/';
}

std::string getSandboxRoot(const HleDispatchContext& ctx) {
    std::string root = ctx.runtime.appBundlePath();
    if (root.empty() || root.find("..") != std::string::npos) return "";
    while (root.size() > 1 && root.back() == '/') root.pop_back();
    const size_t slash = root.find_last_of('/');
    if (slash == std::string::npos || slash == 0) return "";
    std::string parent = root.substr(0, slash);
    // Keep sandbox strictly inside the app-owned game directory (sibling of app/).
    if (parent.size() > 4 && parent.compare(parent.size() - 4, 4, "/app") == 0) {
        parent = parent.substr(0, parent.size() - 4);
    }
    return parent + "/sandbox";
}

bool isSafeSandboxPath(const HleDispatchContext& ctx, const std::string& p) {
    if (p.empty() || p.find("..") != std::string::npos) return false;
    const std::string sb = getSandboxRoot(ctx);
    return pathHasPrefixBoundary(p, sb);
}

bool isSafeBundlePath(const HleDispatchContext& ctx, const std::string& p) {
    if (p.empty() || p.find("..") != std::string::npos) return false;
    const std::string& root = ctx.runtime.appBundlePath();
    if (pathHasPrefixBoundary(p, root)) return true;
    return isSafeSandboxPath(ctx, p);
}

void ensureDirComponentsUnderRoot(const std::string& root, const std::string& fullPath) {
    if (root.empty() || !pathHasPrefixBoundary(fullPath, root)) return;
    ::mkdir(root.c_str(), 0755);
    size_t pos = root.size();
    while (pos < fullPath.size()) {
        if (fullPath[pos] == '/') {
            pos++;
            continue;
        }
        const size_t next = fullPath.find('/', pos);
        const std::string cur = (next == std::string::npos) ? fullPath : fullPath.substr(0, next);
        ::mkdir(cur.c_str(), 0755);
        if (next == std::string::npos) break;
        pos = next + 1;
    }
}

std::string ensureSandboxSubdir(const HleDispatchContext& ctx, const std::string& sub, bool trailingSlash) {
    const std::string sb = getSandboxRoot(ctx);
    if (sb.empty()) return "";
    std::string out = sub.empty() ? sb : (sb + "/" + sub);
    ensureDirComponentsUnderRoot(sb, out);
    if (trailingSlash && !out.empty() && out.back() != '/') out.push_back('/');
    return out;
}

std::string searchPathSubdir(uint64_t directoryEnum) {
    switch (directoryEnum) {
        case 5:  return "Library";                     // NSLibraryDirectory
        case 9:  return "Documents";                   // NSDocumentDirectory
        case 12: return "Desktop";                     // NSDesktopDirectory
        case 13: return "Library/Caches";              // NSCachesDirectory
        case 14: return "Library/Application Support"; // NSApplicationSupportDirectory
        case 15: return "Downloads";                   // NSDownloadsDirectory
        case 17: return "Movies";                      // NSMoviesDirectory
        case 18: return "Music";                       // NSMusicDirectory
        case 19: return "Pictures";                    // NSPicturesDirectory
        default: return "Library";
    }
}

void logHle(HleDispatchContext& ctx, const std::string& msg) {
    if (msg.rfind("HLE [NSTimeZone ", 0) == 0) {
        ctx.timeZoneLogCount++;
        if (ctx.timeZoneLogCount > 12u) {
            if (ctx.timeZoneLogCount == 13u) {
                ctx.traceOut += "  -> (further NSTimeZone logs suppressed)\n";
            }
            return;
        }
    } else if (msg.rfind("HLE _memcmp()", 0) == 0) {
        ctx.memcmpLogCount++;
        if (ctx.memcmpLogCount > 12u) {
            if (ctx.memcmpLogCount == 13u) {
                ctx.traceOut += "  -> (further _memcmp logs suppressed)\n";
            }
            return;
        }
    } else if (msg.rfind("HLE _malloc", 0) == 0 || msg.rfind("HLE _calloc", 0) == 0 ||
               msg.rfind("HLE _realloc", 0) == 0 || msg.rfind("HLE _free", 0) == 0 ||
               msg.rfind("HLE _valloc", 0) == 0) {
        ctx.allocLogCount++;
        if (ctx.allocLogCount > 24u) {
            if (ctx.allocLogCount == 25u) {
                ctx.traceOut += "  -> (further _malloc/_calloc/_realloc/_free logs suppressed)\n";
            }
            return;
        }
    } else if (msg.find(" nextDrawable] -> nil") != std::string::npos) {
        ctx.mtlNextDrawableNilCount++;
        if (ctx.mtlNextDrawableNilCount > 6u) {
            if (ctx.mtlNextDrawableNilCount == 7u) {
                ctx.traceOut += "  -> (further CAMetalLayer nextDrawable nil logs suppressed)\n";
            }
            return;
        }
    } else if (msg.find(" nextDrawable] -> CAMetalDrawable") != std::string::npos) {
        if (ctx.mtlNextDrawableOkCount > 6u) {
            if (ctx.mtlNextDrawableOkCount == 7u) {
                ctx.traceOut += "  -> (further CAMetalLayer nextDrawable CAMetalDrawable logs suppressed)\n";
            }
            return;
        }
    } else if (msg.rfind("HLE [MTLCommandBuffer presentDrawable:", 0) == 0) {
        ctx.mtlPresentCount++;
        if (ctx.mtlPresentCount > 6u) {
            if (ctx.mtlPresentCount == 7u) {
                ctx.traceOut += "  -> (further MTLCommandBuffer presentDrawable logs suppressed)\n";
            }
            return;
        }
    } else if (msg.rfind("HLE [MTLCommandBuffer addCompletedHandler:", 0) == 0 ||
               msg.rfind("HLE [MTLCommandBuffer addScheduledHandler:", 0) == 0) {
        ctx.mtlHandlerCount++;
        if (ctx.mtlHandlerCount > 6u) {
            if (ctx.mtlHandlerCount == 7u) {
                ctx.traceOut += "  -> (further MTLCommandBuffer handler logs suppressed)\n";
            }
            return;
        }
    } else if (msg.rfind("HLE [MTLCommandBuffer commit]", 0) == 0 ||
               msg.rfind("HLE [MTLCommandBuffer waitUntil", 0) == 0 ||
               msg.rfind("HLE [MTLCommandBuffer enqueue]", 0) == 0) {
        ctx.mtlCommitCount++;
        if (ctx.mtlCommitCount > 6u) {
            if (ctx.mtlCommitCount == 7u) {
                ctx.traceOut += "  -> (further MTLCommandBuffer commit logs suppressed)\n";
            }
            return;
        }
    }
    ctx.traceOut += "  -> " + msg + "\n";
}

void setDoubleRet(HleDispatchContext& ctx, double val) {
    ctx.cpu.resumeFromShim(0);
    ctx.cpu.setDoubleReg(0, val);
}

void setRectRet(HleDispatchContext& ctx, double x, double y, double w, double h) {
    ctx.cpu.resumeFromShim(0);
    ctx.cpu.setDoubleReg(0, x);
    ctx.cpu.setDoubleReg(1, y);
    ctx.cpu.setDoubleReg(2, w);
    ctx.cpu.setDoubleReg(3, h);
}

void setFloatRet(HleDispatchContext& ctx, float val) {
    uint32_t bits = 0;
    std::memcpy(&bits, &val, sizeof(bits));
    ctx.cpu.resumeFromShim(0);
    double d = 0.0;
    uint64_t raw = static_cast<uint64_t>(bits);
    std::memcpy(&d, &raw, sizeof(d));
    ctx.cpu.setDoubleReg(0, d);
}

std::string formatObjcStringWithStackArgs(HleDispatchContext& ctx, const std::string& fmt) {
    const uint8_t* mem = ctx.cpu.memoryBase();
    const size_t memSize = ctx.cpu.memorySize();
    const uint64_t sp = ctx.cpu.state().sp;
    size_t argIdx = 0;
    auto nextArg64 = [&]() -> uint64_t {
        const uint64_t addr = sp + static_cast<uint64_t>(argIdx) * 8ULL;
        argIdx++;
        if (inGuestRange(addr, 8, memSize)) {
            uint64_t v = 0;
            std::memcpy(&v, mem + addr, 8);
            return v;
        }
        return 0;
    };

    std::string result;
    result.reserve(fmt.size() + 32);
    for (size_t i = 0; i < fmt.size(); ++i) {
        if (fmt[i] != '%' || i + 1 >= fmt.size()) {
            result.push_back(fmt[i]);
            continue;
        }
        ++i;
        // Skip basic width/precision/length modifiers
        while (i < fmt.size() && (fmt[i] == '-' || fmt[i] == '+' || fmt[i] == '0' ||
               fmt[i] == ' ' || std::isdigit(static_cast<unsigned char>(fmt[i])) || fmt[i] == '.')) {
            ++i;
        }
        bool isLong = false;
        while (i < fmt.size() && (fmt[i] == 'l' || fmt[i] == 'h' || fmt[i] == 'z' || fmt[i] == 'q')) {
            isLong = true;
            ++i;
        }
        if (i >= fmt.size()) break;
        const char spec = fmt[i];
        if (spec == '%') {
            result.push_back('%');
        } else if (spec == '@') {
            const uint64_t obj = nextArg64();
            std::string s;
            if (readObjcStrOrCFStr(ctx, obj, s)) {
                result += s;
            } else if (obj == 0) {
                result += "(null)";
            } else {
                std::string cls;
                uint64_t clsPtr = 0;
                if (ctx.runtime.lookupObjectInstance(obj, cls, clsPtr)) {
                    result += "<" + cls + ">";
                } else {
                    std::ostringstream oss;
                    oss << "<0x" << std::hex << obj << ">";
                    result += oss.str();
                }
            }
        } else if (spec == 's') {
            const uint64_t p = nextArg64();
            result += (p == 0) ? "(null)" : readGuestCStr(mem, memSize, p, 512);
        } else if (spec == 'd' || spec == 'i') {
            const uint64_t v = nextArg64();
            result += std::to_string(isLong ? static_cast<int64_t>(v) : static_cast<int64_t>(static_cast<int32_t>(v)));
        } else if (spec == 'u') {
            const uint64_t v = nextArg64();
            result += std::to_string(isLong ? v : static_cast<uint64_t>(static_cast<uint32_t>(v)));
        } else if (spec == 'x' || spec == 'X' || spec == 'p') {
            const uint64_t v = nextArg64();
            std::ostringstream oss;
            if (spec == 'p') oss << "0x";
            oss << std::hex << (spec == 'X' ? std::uppercase : std::nouppercase) << v;
            result += oss.str();
        } else if (spec == 'c') {
            const uint64_t v = nextArg64();
            result.push_back(static_cast<char>(v & 0x7Fu));
        } else {
            result.push_back('%');
            result.push_back(spec);
        }
    }
    return result;
}

// === Sandbox-Safe POSIX Guest VFS (fd & FILE* tables) ===
struct GuestFdEntry {
    int hostFd = -1;
    bool writable = false;
    bool ownsHostFd = true;
    std::string label;
};

struct GuestFileEntry {
    FILE* fp = nullptr;
    bool writable = false;
    int linkedGuestFd = -1;
};

constexpr size_t kMaxGuestHandles = 128u;
constexpr uint64_t kMaxSingleIoBytes = 16ULL * 1024ULL * 1024ULL; // 16 MB per call cap
constexpr int kGuestFdBase = 32;
constexpr uint64_t kGuestFileBase = 0x1F900000ULL;
constexpr uint64_t kVfsLogLimit = 24ULL;

// Darwin arm64 <sys/fcntl.h> open flag constants (must be translated for Android/Linux!)
constexpr uint32_t kDarwinOAccMode  = 0x0003u;
constexpr uint32_t kDarwinOWrOnly   = 0x0001u;
constexpr uint32_t kDarwinORdWr     = 0x0002u;
constexpr uint32_t kDarwinONonBlock = 0x0004u;
constexpr uint32_t kDarwinOAppend   = 0x0008u;
constexpr uint32_t kDarwinOCreat    = 0x0200u;
constexpr uint32_t kDarwinOTrunc    = 0x0400u;
constexpr uint32_t kDarwinOExcl     = 0x0800u;

std::unordered_map<int, GuestFdEntry> gGuestFds;
std::unordered_map<uint64_t, GuestFileEntry> gGuestFiles;
int gNextGuestFd = kGuestFdBase;
uint64_t gNextGuestFileToken = kGuestFileBase;
uint64_t gVfsOpenOk = 0;
uint64_t gVfsOpenFail = 0;
uint64_t gVfsFopenOk = 0;
uint64_t gVfsFopenFail = 0;
uint64_t gVfsReadCalls = 0;
uint64_t gVfsBytesRead = 0;
uint64_t gVfsWriteCalls = 0;
uint64_t gVfsBytesWritten = 0;
uint64_t gVfsSeekCalls = 0;
uint64_t gVfsFstatCalls = 0;
uint64_t gVfsOpenLogs = 0;
uint64_t gVfsFopenLogs = 0;
uint64_t gVfsIoLogs = 0;
uint64_t gCacheWritePeekLogs = 0;
uint64_t gCacheWriteLargePeekLogs = 0;
uint64_t gCacheMtlbHits = 0;
uint64_t gCacheMtlbLogs = 0;
uint64_t gDispatchDataLogs = 0;
uint64_t gCurrentThreadLogCount = 0;
uint64_t gShaderDumpFilesSaved = 0;
uint64_t gShaderHexDumpLogs = 0;
std::unordered_set<uint64_t> gSeenDispatchDataHashes;
std::unordered_set<uint64_t> gSeenMtlLibHashes;
std::unordered_map<uint64_t, uint64_t> gCachedDiagMtlLibs;
std::unordered_map<uint64_t, std::vector<uint32_t>> gCachedLibSpirv;
std::unordered_map<std::string, uint64_t> gNsLogRepeatCounts;

uint64_t fnv1aHashBytes(const uint8_t* ptr, size_t size) {
    uint64_t h = 14695981039346656037ULL;
    if (ptr && size > 0) {
        // Fold size in first to separate distinct lengths sharing prefixes.
        h ^= static_cast<uint64_t>(size);
        h *= 1099511628211ULL;
        const size_t step = (size > 1024u) ? (size / 512u) : 1u;
        for (size_t i = 0; i < size; i += step) {
            h ^= static_cast<uint64_t>(ptr[i]);
            h *= 1099511628211ULL;
        }
        // Always mix the tail byte.
        h ^= static_cast<uint64_t>(ptr[size - 1u]);
        h *= 1099511628211ULL;
    }
    return h;
}

std::string formatHexOnly(const uint8_t* ptr, size_t avail, size_t maxBytes) {
    if (!ptr || avail == 0) return "";
    const size_t cnt = std::min(avail, maxBytes);
    std::ostringstream ps;
    for (size_t i = 0; i < cnt; ++i) {
        if (i > 0) ps << ' ';
        ps << std::hex << std::setw(2) << std::setfill('0') << static_cast<unsigned>(ptr[i]);
    }
    return ps.str();
}

std::string formatBytePeek(const uint8_t* ptr, size_t avail, size_t maxBytes) {
    if (!ptr || avail == 0) return "";
    const size_t cnt = std::min(avail, maxBytes);
    std::ostringstream ps;
    for (size_t i = 0; i < cnt; ++i) {
        if (i > 0) ps << ' ';
        ps << std::hex << std::setw(2) << std::setfill('0') << static_cast<unsigned>(ptr[i]);
    }
    ps << " |";
    for (size_t i = 0; i < cnt; ++i) {
        const unsigned char c = ptr[i];
        ps << ((c >= 0x20 && c <= 0x7E) ? static_cast<char>(c) : '.');
    }
    ps << "|";
    return ps.str();
}

std::string formatMetalLibSummary(const MetalLibrarySummary& lib) {
    std::string s = " [MTLB v" + std::to_string(lib.versionMajor) + "." +
                    std::to_string(lib.versionMinor) +
                    " plat=" + std::to_string(lib.platform) +
                    " type=" + std::to_string(lib.fileType) +
                    " os=" + std::to_string(lib.osType) +
                    ", funcs=" + std::to_string(lib.functionCount) +
                    " (decl=" + std::to_string(lib.declaredFunctionCount) +
                    " e0=" + std::to_string(lib.firstEntryLen) +
                    " V=" + std::to_string(lib.vertexCount) +
                    " F=" + std::to_string(lib.fragmentCount) +
                    " K=" + std::to_string(lib.kernelCount) + ")" +
                    ", fl=" + std::to_string(lib.funcListOffset) + "+" + std::to_string(lib.funcListSize) +
                    ", bc=" + std::to_string(lib.bitcodeOffset) + "+" + std::to_string(lib.bitcodeSizeBytes) +
                    ", AIR=" + (lib.hasAirBitcodeMagic ? "YES" : "NO");
    if (!lib.sampleFunctions.empty()) {
        s += ", fn=";
        const size_t limit = std::min<size_t>(lib.sampleFunctions.size(), 4u);
        for (size_t i = 0; i < limit; ++i) {
            if (i > 0) s += ",";
            s += lib.sampleFunctions[i];
        }
    }
    s += "]";
    return s;
}

void setGuestErrno(HleDispatchContext& ctx, int errVal) {
    uint64_t slot = 0;
    const uint64_t holder = ctx.runtime.getOrCreateSingleton("LOKO2K_Errno");
    if (!ctx.runtime.getObjProp(holder, "addr", slot) || slot == 0) {
        slot = allocGuestHeap(ctx, 16, true);
        if (slot != 0) ctx.runtime.setObjProp(holder, "addr", slot);
    }
    if (slot != 0 && inGuestRange(slot, 4, ctx.cpu.memorySize())) {
        const int32_t e = static_cast<int32_t>(errVal);
        std::memcpy(ctx.cpu.memoryBase() + slot, &e, 4);
    }
}

int translateDarwinOpenFlags(uint32_t darwinFlags, bool& outWantsWrite) {
    const uint32_t acc = darwinFlags & kDarwinOAccMode;
    int hostFlags = 0;
    if (acc == kDarwinOWrOnly) {
        hostFlags |= O_WRONLY;
        outWantsWrite = true;
    } else if (acc == kDarwinORdWr) {
        hostFlags |= O_RDWR;
        outWantsWrite = true;
    } else {
        hostFlags |= O_RDONLY;
        outWantsWrite = false;
    }
    if ((darwinFlags & kDarwinOCreat) != 0) {
        hostFlags |= O_CREAT;
        outWantsWrite = true;
    }
    if ((darwinFlags & kDarwinOTrunc) != 0) {
        hostFlags |= O_TRUNC;
        outWantsWrite = true;
    }
    if ((darwinFlags & kDarwinOExcl) != 0) {
        hostFlags |= O_EXCL;
    }
    if ((darwinFlags & kDarwinOAppend) != 0) {
        hostFlags |= O_APPEND;
    }
    if ((darwinFlags & kDarwinONonBlock) != 0) {
        hostFlags |= O_NONBLOCK;
    }
    hostFlags |= O_CLOEXEC;
    return hostFlags;
}

bool validateFopenMode(const std::string& mode, bool& outWantsWrite, std::string& outSanitized) {
    outWantsWrite = false;
    outSanitized.clear();
    if (mode.empty() || mode.size() > 8u) return false;
    const char first = mode[0];
    if (first != 'r' && first != 'w' && first != 'a') return false;
    if (first == 'w' || first == 'a') outWantsWrite = true;
    bool hasPlus = false;
    bool hasB = false;
    for (size_t i = 1; i < mode.size(); ++i) {
        const char c = mode[i];
        if (c == '+') {
            hasPlus = true;
            outWantsWrite = true;
        } else if (c == 'b') {
            hasB = true;
        } else if (c == 'e' || c == 't') {
            // Ignore Darwin/C11 extension modifiers safely
        } else {
            return false;
        }
    }
    outSanitized.push_back(first);
    if (hasB) outSanitized.push_back('b');
    if (hasPlus) outSanitized.push_back('+');
    return true;
}

void writeDarwinStat(uint8_t* mem, size_t memSize, uint64_t stBuf, const struct stat& hostSt) {
    if (!mem || !inGuestRange(stBuf, 144, memSize)) return;
    std::memset(mem + stBuf, 0, 144);
    const int32_t dev = static_cast<int32_t>(hostSt.st_dev);
    const uint16_t mode = static_cast<uint16_t>(hostSt.st_mode);
    const uint16_t nlink = static_cast<uint16_t>(hostSt.st_nlink);
    const uint64_t ino = static_cast<uint64_t>(hostSt.st_ino);
    const uint32_t uid = static_cast<uint32_t>(hostSt.st_uid);
    const uint32_t gid = static_cast<uint32_t>(hostSt.st_gid);
    const int64_t atimeSec = static_cast<int64_t>(hostSt.st_atime);
    const int64_t mtimeSec = static_cast<int64_t>(hostSt.st_mtime);
    const int64_t ctimeSec = static_cast<int64_t>(hostSt.st_ctime);
    const int64_t fsz = static_cast<int64_t>(hostSt.st_size);
    const int64_t blocks = static_cast<int64_t>(hostSt.st_blocks);
    const int32_t blksize = static_cast<int32_t>(hostSt.st_blksize > 0 ? hostSt.st_blksize : 4096);
    std::memcpy(mem + stBuf + 0, &dev, 4);        // Darwin arm64 st_dev
    std::memcpy(mem + stBuf + 4, &mode, 2);       // Darwin arm64 st_mode
    std::memcpy(mem + stBuf + 6, &nlink, 2);      // Darwin arm64 st_nlink
    std::memcpy(mem + stBuf + 8, &ino, 8);        // Darwin arm64 st_ino
    std::memcpy(mem + stBuf + 16, &uid, 4);       // Darwin arm64 st_uid
    std::memcpy(mem + stBuf + 20, &gid, 4);       // Darwin arm64 st_gid
    std::memcpy(mem + stBuf + 32, &atimeSec, 8);  // Darwin arm64 st_atimespec.tv_sec
    std::memcpy(mem + stBuf + 48, &mtimeSec, 8);  // Darwin arm64 st_mtimespec.tv_sec
    std::memcpy(mem + stBuf + 64, &ctimeSec, 8);  // Darwin arm64 st_ctimespec.tv_sec
    std::memcpy(mem + stBuf + 96, &fsz, 8);       // Darwin arm64 st_size
    std::memcpy(mem + stBuf + 104, &blocks, 8);   // Darwin arm64 st_blocks
    std::memcpy(mem + stBuf + 112, &blksize, 4);  // Darwin arm64 st_blksize
}

int allocGuestFdSlot(int hostFd, bool writable, bool ownsHostFd, const std::string& label = "") {
    if (gGuestFds.size() >= kMaxGuestHandles) return -1;
    int gfd = gNextGuestFd++;
    while (gfd < kGuestFdBase || gGuestFds.find(gfd) != gGuestFds.end()) {
        gfd = (gNextGuestFd >= 1024) ? kGuestFdBase : gNextGuestFd++;
    }
    gGuestFds[gfd] = GuestFdEntry{hostFd, writable, ownsHostFd, label};
    return gfd;
}

uint64_t allocGuestFileSlot(FILE* fp, bool writable) {
    if (gGuestFiles.size() >= kMaxGuestHandles) return 0;
    const uint64_t tok = gNextGuestFileToken;
    gNextGuestFileToken += 0x10ULL;
    gGuestFiles[tok] = GuestFileEntry{fp, writable, -1};
    return tok;
}

GuestFdEntry* findGuestFd(uint64_t rawFd) {
    const int64_t s = static_cast<int64_t>(static_cast<int32_t>(rawFd & 0xFFFFFFFFULL));
    if (s < kGuestFdBase) return nullptr;
    auto it = gGuestFds.find(static_cast<int>(s));
    return (it != gGuestFds.end()) ? &it->second : nullptr;
}

GuestFileEntry* findGuestFile(uint64_t tok) {
    if (tok == 0) return nullptr;
    auto it = gGuestFiles.find(tok);
    return (it != gGuestFiles.end()) ? &it->second : nullptr;
}

} // namespace

void resetGuestVfs() {
    for (auto& kv : gGuestFiles) {
        if (kv.second.fp != nullptr) {
            std::fclose(kv.second.fp);
            kv.second.fp = nullptr;
        }
    }
    gGuestFiles.clear();
    for (auto& kv : gGuestFds) {
        if (kv.second.ownsHostFd && kv.second.hostFd >= 0) {
            ::close(kv.second.hostFd);
        }
    }
    gGuestFds.clear();
    gNextGuestFd = kGuestFdBase;
    gNextGuestFileToken = kGuestFileBase;
    gVfsOpenOk = 0;
    gVfsOpenFail = 0;
    gVfsFopenOk = 0;
    gVfsFopenFail = 0;
    gVfsReadCalls = 0;
    gVfsBytesRead = 0;
    gVfsWriteCalls = 0;
    gVfsBytesWritten = 0;
    gVfsSeekCalls = 0;
    gVfsFstatCalls = 0;
    gVfsOpenLogs = 0;
    gVfsFopenLogs = 0;
    gVfsIoLogs = 0;
    gCacheWritePeekLogs = 0;
    gCacheWriteLargePeekLogs = 0;
    gCacheMtlbHits = 0;
    gCacheMtlbLogs = 0;
    gDispatchDataLogs = 0;
    gCurrentThreadLogCount = 0;
    gShaderDumpFilesSaved = 0;
    gShaderHexDumpLogs = 0;
    gSeenDispatchDataHashes.clear();
    gSeenMtlLibHashes.clear();
    gCachedDiagMtlLibs.clear();
    gCachedLibSpirv.clear();
    gNsLogRepeatCounts.clear();
}

std::string formatGuestVfsSummary() {
    if (gVfsOpenOk == 0 && gVfsOpenFail == 0 && gVfsFopenOk == 0 && gVfsFopenFail == 0 &&
        gVfsReadCalls == 0 && gVfsWriteCalls == 0 && gVfsSeekCalls == 0 && gVfsFstatCalls == 0) {
        return "";
    }
    std::ostringstream oss;
    oss << "HLE GuestVFS totals: _open(ok=" << gVfsOpenOk << ",fail=" << gVfsOpenFail
        << ") _fopen(ok=" << gVfsFopenOk << ",fail=" << gVfsFopenFail
        << ") read=" << gVfsReadCalls << "(" << gVfsBytesRead << "B)"
        << " write=" << gVfsWriteCalls << "(" << gVfsBytesWritten << "B)"
        << " seek=" << gVfsSeekCalls << " fstat=" << gVfsFstatCalls
        << " cacheMtlb=" << gCacheMtlbHits;
    return oss.str();
}

bool tryHandleExtendedDataBind(HleDispatchContext& ctx, const std::string& symName, uint32_t destReg) {
    if (symName == "_kCFCoreFoundationVersionNumber") {
        constexpr double kCfVer = 2048.121;
        uint64_t bits = 0;
        std::memcpy(&bits, &kCfVer, 8);
        logHle(ctx, "HLE GOT data bind _kCFCoreFoundationVersionNumber -> 2048.121");
        ctx.cpu.completeDataBindLoad(destReg, bits);
        return true;
    }
    if (symName == "_UIBackgroundTaskInvalid") {
        logHle(ctx, "HLE GOT data bind _UIBackgroundTaskInvalid -> 0");
        ctx.cpu.completeDataBindLoad(destReg, 0ULL);
        return true;
    }
    if (symName == "_NSBundleResourceRequestLoadingPriorityUrgent") {
        constexpr double kUrgent = 1.0;
        uint64_t bits = 0;
        std::memcpy(&bits, &kUrgent, 8);
        logHle(ctx, "HLE GOT data bind _NSBundleResourceRequestLoadingPriorityUrgent -> 1.0");
        ctx.cpu.completeDataBindLoad(destReg, bits);
        return true;
    }
    const char* strConst = nullptr;
    if (symName == "_NSRunLoopCommonModes") strConst = "kCFRunLoopCommonModes";
    else if (symName == "_NSDefaultRunLoopMode") strConst = "kCFRunLoopDefaultMode";
    else if (symName == "_kCAGravityResizeAspect") strConst = "resizeAspect";
    else if (symName == "_kCAGravityResize") strConst = "resize";
    else if (symName == "_kEAGLColorFormatRGBA8") strConst = "EAGLColorFormatRGBA8";
    else if (symName == "_kEAGLDrawablePropertyColorFormat") strConst = "EAGLDrawablePropertyColorFormat";
    else if (symName == "_kEAGLDrawablePropertyRetainedBacking") strConst = "EAGLDrawablePropertyRetainedBacking";
    else if (symName == "_UIApplicationDidBecomeActiveNotification") strConst = "UIApplicationDidBecomeActiveNotification";
    else if (symName == "_UIApplicationWillResignActiveNotification") strConst = "UIApplicationWillResignActiveNotification";
    else if (symName == "_UIApplicationDidEnterBackgroundNotification") strConst = "UIApplicationDidEnterBackgroundNotification";
    else if (symName == "_UIApplicationWillEnterForegroundNotification") strConst = "UIApplicationWillEnterForegroundNotification";
    else if (symName == "_UIApplicationDidReceiveMemoryWarningNotification") strConst = "UIApplicationDidReceiveMemoryWarningNotification";
    else if (symName == "_UIApplicationWillTerminateNotification") strConst = "UIApplicationWillTerminateNotification";
    else if (symName == "_UIDeviceOrientationDidChangeNotification") strConst = "UIDeviceOrientationDidChangeNotification";
    else if (symName == "_AVAudioSessionCategoryAmbient") strConst = "AVAudioSessionCategoryAmbient";
    else if (symName == "_AVAudioSessionCategorySoloAmbient") strConst = "AVAudioSessionCategorySoloAmbient";
    else if (symName == "_AVAudioSessionCategoryPlayback") strConst = "AVAudioSessionCategoryPlayback";
    else if (symName == "_AVAudioSessionCategoryPlayAndRecord") strConst = "AVAudioSessionCategoryPlayAndRecord";
    else if (symName == "_AVAudioSessionInterruptionNotification") strConst = "AVAudioSessionInterruptionNotification";
    else if (symName == "_AVAudioSessionInterruptionTypeKey") strConst = "AVAudioSessionInterruptionTypeKey";
    else if (symName == "_AVLayerVideoGravityResize") strConst = "AVLayerVideoGravityResize";
    else if (symName == "_AVPlayerItemDidPlayToEndTimeNotification") strConst = "AVPlayerItemDidPlayToEndTimeNotification";
    else if (symName == "_AVAudioSessionRouteChangeNotification") strConst = "AVAudioSessionRouteChangeNotification";
    else if (symName == "_AVAudioSessionMediaServicesWereResetNotification") strConst = "AVAudioSessionMediaServicesWereResetNotification";
    else if (symName == "_AVAudioSessionSilenceSecondaryAudioHintNotification") strConst = "AVAudioSessionSilenceSecondaryAudioHintNotification";
    else if (symName == "_GCControllerDidConnectNotification") strConst = "GCControllerDidConnectNotification";
    else if (symName == "_GCControllerDidDisconnectNotification") strConst = "GCControllerDidDisconnectNotification";
    else if (symName == "_GCControllerDidBecomeCurrentNotification") strConst = "GCControllerDidBecomeCurrentNotification";
    else if (symName == "_GCControllerDidStopBeingCurrentNotification") strConst = "GCControllerDidStopBeingCurrentNotification";
    else if (symName == "_GCKeyboardDidConnectNotification") strConst = "GCKeyboardDidConnectNotification";
    else if (symName == "_GCKeyboardDidDisconnectNotification") strConst = "GCKeyboardDidDisconnectNotification";
    else if (symName == "_GCMouseDidConnectNotification") strConst = "GCMouseDidConnectNotification";
    else if (symName == "_GCMouseDidDisconnectNotification") strConst = "GCMouseDidDisconnectNotification";
    else if (symName == "_UIApplicationWillChangeStatusBarOrientationNotification") strConst = "UIApplicationWillChangeStatusBarOrientationNotification";
    else if (symName == "_UIApplicationDidChangeStatusBarOrientationNotification") strConst = "UIApplicationDidChangeStatusBarOrientationNotification";
    else if (symName == "_UIKeyboardWillShowNotification") strConst = "UIKeyboardWillShowNotification";
    else if (symName == "_UIKeyboardDidShowNotification") strConst = "UIKeyboardDidShowNotification";
    else if (symName == "_UIKeyboardWillHideNotification") strConst = "UIKeyboardWillHideNotification";
    else if (symName == "_UIKeyboardDidHideNotification") strConst = "UIKeyboardDidHideNotification";
    else if (symName == "_UIDeviceBatteryLevelDidChangeNotification") strConst = "UIDeviceBatteryLevelDidChangeNotification";
    else if (symName == "_UIDeviceBatteryStateDidChangeNotification") strConst = "UIDeviceBatteryStateDidChangeNotification";
    else if (symName == "_UIScreenDidConnectNotification") strConst = "UIScreenDidConnectNotification";
    else if (symName == "_UIScreenDidDisconnectNotification") strConst = "UIScreenDidDisconnectNotification";
    else if (symName == "_GKPlayerAuthenticationDidChangeNotificationName") strConst = "GKPlayerAuthenticationDidChangeNotificationName";
    else if (symName == "_kCFRunLoopCommonModes") strConst = "kCFRunLoopCommonModes";
    else if (symName == "_kCFRunLoopDefaultMode") strConst = "kCFRunLoopDefaultMode";
    else if (symName == "_NSCocoaErrorDomain") strConst = "NSCocoaErrorDomain";
    else if (symName == "_NSLocalizedDescriptionKey") strConst = "NSLocalizedDescriptionKey";
    else if (symName == "_NSFileSize") strConst = "NSFileSize";
    else if (symName == "_NSFileModificationDate") strConst = "NSFileModificationDate";
    else if (symName == "_NSFileType") strConst = "NSFileType";
    else if (symName == "_NSFileTypeDirectory") strConst = "NSFileTypeDirectory";
    else if (symName == "_NSFileTypeRegular") strConst = "NSFileTypeRegular";
    if (strConst != nullptr) {
        const uint64_t h = ctx.runtime.createStringObject(strConst);
        logHle(ctx, "HLE GOT data bind " + symName + " -> NSString(\"" + std::string(strConst) + "\")");
        ctx.cpu.completeDataBindLoad(destReg, h);
        return true;
    }
    if (symName == "_kCFBooleanTrue") {
        const uint64_t h = ctx.runtime.getOrCreateSingleton("CFBooleanTrue");
        ctx.runtime.setObjProp(h, "boolVal", 1);
        ctx.cpu.completeDataBindLoad(destReg, h);
        return true;
    }
    if (symName == "_kCFBooleanFalse") {
        const uint64_t h = ctx.runtime.getOrCreateSingleton("CFBooleanFalse");
        ctx.runtime.setObjProp(h, "boolVal", 0);
        ctx.cpu.completeDataBindLoad(destReg, h);
        return true;
    }
    if (symName == "_kCFNull") {
        const uint64_t h = ctx.runtime.getOrCreateSingleton("NSNull");
        ctx.cpu.completeDataBindLoad(destReg, h);
        return true;
    }
    if (symName == "__dispatch_main_q") {
        const uint64_t h = ctx.runtime.getOrCreateSingleton("OS_dispatch_queue_main");
        ctx.cpu.completeDataBindLoad(destReg, h);
        return true;
    }
    if (symName == "__dispatch_data_empty") {
        const uint64_t h = ctx.runtime.getOrCreateSingleton("OS_dispatch_data");
        ctx.runtime.setObjProp(h, "data_ptr", 0ULL);
        ctx.runtime.setObjProp(h, "data_size", 0ULL);
        ctx.runtime.setObjProp(h, "ptr", 0ULL);
        ctx.runtime.setObjProp(h, "len", 0ULL);
        ctx.cpu.completeDataBindLoad(destReg, h);
        return true;
    }
    if (symName == "__dispatch_data_destructor_default") {
        ctx.cpu.completeDataBindLoad(destReg, 0ULL);
        return true;
    }
    if (symName == "__dispatch_data_destructor_free" ||
        symName == "__dispatch_data_destructor_munmap") {
        const uint64_t h = ctx.runtime.getOrCreateSingleton(symName);
        ctx.cpu.completeDataBindLoad(destReg, h);
        return true;
    }
    if (symName == "_mach_task_self_") {
        ctx.cpu.completeDataBindLoad(destReg, 0x101ULL);
        return true;
    }
    if (symName == "___stdinp" || symName == "___stdoutp" || symName == "___stderrp") {
        const uint64_t h = ctx.runtime.getOrCreateSingleton(symName);
        ctx.cpu.completeDataBindLoad(destReg, h);
        return true;
    }
    if (symName == "_vm_page_size" || symName == "_mach_vm_page_size") {
        ctx.cpu.completeDataBindLoad(destReg, 16384ULL);
        return true;
    }
    if (symName == "_kCFAllocatorNull") {
        ctx.cpu.completeDataBindLoad(destReg, 0ULL);
        return true;
    }
    if (symName == "_kCFAllocatorSystemDefault" || symName == "_kCFAllocatorMalloc" ||
        symName == "_kCFAllocatorMallocZone" || symName == "_kCFTypeDictionaryKeyCallBacks" ||
        symName == "_kCFTypeDictionaryValueCallBacks" || symName == "_kCFTypeArrayCallBacks" ||
        symName == "_kCFTypeSetCallBacks" || symName == "_kCFTypeBagCallBacks" ||
        symName == "__NSConcreteGlobalBlock" || symName == "__NSConcreteStackBlock" ||
        symName == "__NSConcreteMallocBlock") {
        const uint64_t h = ctx.runtime.getOrCreateSingleton(symName);
        ctx.cpu.completeDataBindLoad(destReg, h);
        return true;
    }
    if (symName == "_NSGenericException" || symName == "_NSInternalInconsistencyException" ||
        symName == "_NSInvalidArgumentException" || symName == "_NSRangeException" ||
        symName == "_NSMallocException" || symName == "_NSObjectInaccessibleException") {
        const uint64_t h = ctx.runtime.createStringObject(symName.substr(1));
        ctx.cpu.completeDataBindLoad(destReg, h);
        return true;
    }
    if (symName == "_CGAffineTransformIdentity") {
        const uint64_t p = allocGuestHeap(ctx, 48ULL, true);
        if (p != 0 && p + 48 <= ctx.cpu.memorySize()) {
            const double one = 1.0;
            std::memcpy(ctx.cpu.memoryBase() + p + 0, &one, 8);  // a
            std::memcpy(ctx.cpu.memoryBase() + p + 24, &one, 8); // d
        }
        ctx.cpu.completeDataBindLoad(destReg, p);
        return true;
    }
    if (symName == "_CGPointZero" || symName == "_CGSizeZero") {
        const uint64_t p = allocGuestHeap(ctx, 16ULL, true);
        ctx.cpu.completeDataBindLoad(destReg, p);
        return true;
    }
    if (symName == "_CGRectZero") {
        const uint64_t p = allocGuestHeap(ctx, 32ULL, true);
        ctx.cpu.completeDataBindLoad(destReg, p);
        return true;
    }
    if (symName == "_kCMTimeZero" || symName == "_CMTimeZero" || symName == "_kCMTimeInvalid") {
        const uint64_t p = allocGuestHeap(ctx, 24ULL, true);
        if (p != 0 && p + 24 <= ctx.cpu.memorySize()) {
            const int32_t timescale = (symName == "_kCMTimeInvalid") ? 0 : 1;
            const uint32_t flags = (symName == "_kCMTimeInvalid") ? 0u : 1u; // kCMTimeFlags_Valid
            std::memcpy(ctx.cpu.memoryBase() + p + 8, &timescale, 4);
            std::memcpy(ctx.cpu.memoryBase() + p + 12, &flags, 4);
        }
        ctx.cpu.completeDataBindLoad(destReg, p);
        return true;
    }
    const char* extraStrConst = nullptr;
    if (symName == "_kCGColorSpaceSRGB") extraStrConst = "kCGColorSpaceSRGB";
    else if (symName == "_kCGColorSpaceGenericRGB") extraStrConst = "kCGColorSpaceGenericRGB";
    else if (symName == "_kCGColorSpaceDisplayP3") extraStrConst = "kCGColorSpaceDisplayP3";
    else if (symName == "_kCFBundleIdentifierKey") extraStrConst = "CFBundleIdentifier";
    else if (symName == "_kCFBundleVersionKey") extraStrConst = "CFBundleVersion";
    else if (symName == "_kCFBundleShortVersionStringKey") extraStrConst = "CFBundleShortVersionString";
    else if (symName == "_kCFBundleNameKey") extraStrConst = "CFBundleName";
    else if (symName == "_kCFBundleExecutableKey") extraStrConst = "CFBundleExecutable";
    else if (symName == "_kSecClass") extraStrConst = "class";
    else if (symName == "_kSecClassGenericPassword") extraStrConst = "genp";
    else if (symName == "_kSecAttrAccount") extraStrConst = "acct";
    else if (symName == "_kSecAttrService") extraStrConst = "svce";
    else if (symName == "_kSecValueData") extraStrConst = "v_Data";
    else if (symName == "_kSecReturnData") extraStrConst = "r_Data";
    else if (symName == "_kSecMatchLimit") extraStrConst = "m_Limit";
    else if (symName == "_kSecMatchLimitOne") extraStrConst = "m_LimitOne";
    else if (symName == "_kCFStreamPropertyShouldCloseNativeSocket") extraStrConst = "kCFStreamPropertyShouldCloseNativeSocket";
    else if (symName == "_AVAudioSessionModeDefault") extraStrConst = "AVAudioSessionModeDefault";
    else if (symName == "_AVAudioSessionModeGameChat") extraStrConst = "AVAudioSessionModeGameChat";
    else if (symName == "_AVAudioSessionModeVideoRecording") extraStrConst = "AVAudioSessionModeVideoRecording";
    else if (symName == "_AVAudioSessionPortHeadphones") extraStrConst = "Headphones";
    else if (symName == "_AVAudioSessionPortBuiltInSpeaker") extraStrConst = "Speaker";
    else if (symName == "_NSHTTPCookieName") extraStrConst = "Name";
    else if (symName == "_NSOSStatusErrorDomain") extraStrConst = "NSOSStatusErrorDomain";
    else if (symName == "_NSPOSIXErrorDomain") extraStrConst = "NSPOSIXErrorDomain";
    else if (symName == "_NSURLErrorDomain") extraStrConst = "NSURLErrorDomain";
    else if (symName == "_UIApplicationLaunchOptionsURLKey") extraStrConst = "UIApplicationLaunchOptionsURLKey";
    else if (symName == "_UIApplicationLaunchOptionsSourceApplicationKey") extraStrConst = "UIApplicationLaunchOptionsSourceApplicationKey";
    else if (symName == "_UIWindowDidBecomeKeyNotification") extraStrConst = "UIWindowDidBecomeKeyNotification";
    else if (symName == "_UIWindowDidResignKeyNotification") extraStrConst = "UIWindowDidResignKeyNotification";
    else if (symName == "_UIAccessibilityVoiceOverStatusDidChangeNotification") extraStrConst = "UIAccessibilityVoiceOverStatusDidChangeNotification";
    else if (symName == "_UIAccessibilityReduceMotionStatusDidChangeNotification") extraStrConst = "UIAccessibilityReduceMotionStatusDidChangeNotification";
    else if (symName == "_NSSystemTimeZoneDidChangeNotification") extraStrConst = "NSSystemTimeZoneDidChangeNotification";
    else if (symName == "_NSCurrentLocaleDidChangeNotification") extraStrConst = "NSCurrentLocaleDidChangeNotification";
    else if (symName == "_NSLocaleLanguageCode") extraStrConst = "kCFLocaleLanguageCodeKey";
    else if (symName == "_NSLocaleCountryCode") extraStrConst = "kCFLocaleCountryCodeKey";
    else if (symName == "_NSLocaleScriptCode") extraStrConst = "kCFLocaleScriptCodeKey";
    else if (symName == "_NSLocaleVariantCode") extraStrConst = "kCFLocaleVariantCodeKey";
    else if (symName == "_NSLocaleIdentifier") extraStrConst = "kCFLocaleIdentifierKey";
    else if (symName == "_NSLocaleCurrencyCode") extraStrConst = "kCFLocaleCurrencyCodeKey";
    else if (symName == "_NSLocaleCurrencySymbol") extraStrConst = "kCFLocaleCurrencySymbolKey";
    else if (symName == "_NSLocaleDecimalSeparator") extraStrConst = "kCFLocaleDecimalSeparatorKey";
    else if (symName == "_NSLocaleGroupingSeparator") extraStrConst = "kCFLocaleGroupingSeparatorKey";
    else if (symName == "_NSLocaleCalendar") extraStrConst = "kCFLocaleCalendarKey";
    else if (symName == "_NSLocaleCollationIdentifier") extraStrConst = "kCFLocaleCollationIdentifierKey";
    else if (symName == "_NSLocaleUsesMetricSystem") extraStrConst = "kCFLocaleUsesMetricSystemKey";
    else if (symName == "_NSCalendarIdentifierGregorian") extraStrConst = "gregorian";
    else if (symName == "_NSFileSystemFreeSize") extraStrConst = "NSFileSystemFreeSize";
    else if (symName == "_NSFileSystemSize") extraStrConst = "NSFileSystemSize";
    else if (symName == "_NSFileProtectionNone") extraStrConst = "NSFileProtectionNone";
    else if (symName == "_NSFileProtectionKey") extraStrConst = "NSFileProtectionKey";
    else if (symName == "_NSKeyValueChangeNewKey") extraStrConst = "new";
    else if (symName == "_NSKeyValueChangeOldKey") extraStrConst = "old";
    else if (symName == "_UIContentSizeCategoryLarge") extraStrConst = "UICTContentSizeCategoryL";
    else if (symName == "_UIApplicationLaunchOptionsRemoteNotificationKey") extraStrConst = "UIApplicationLaunchOptionsRemoteNotificationKey";
    else if (symName == "_UISceneWillConnectNotification") extraStrConst = "UISceneWillConnectNotification";
    else if (symName == "_UISceneDidActivateNotification") extraStrConst = "UISceneDidActivateNotification";
    else if (symName == "_UISceneWillDeactivateNotification") extraStrConst = "UISceneWillDeactivateNotification";
    else if (symName == "_UISceneDidEnterBackgroundNotification") extraStrConst = "UISceneDidEnterBackgroundNotification";
    else if (symName == "_GKErrorDomain") extraStrConst = "GKErrorDomain";
    else if (symName == "_SKErrorDomain") extraStrConst = "SKErrorDomain";
    else if (symName == "_kCFLocaleLanguageCode") extraStrConst = "kCFLocaleLanguageCodeKey";
    else if (symName == "_kCFLocaleCountryCode") extraStrConst = "kCFLocaleCountryCodeKey";
    else if (symName == "_kCFLocaleScriptCode") extraStrConst = "kCFLocaleScriptCodeKey";
    else if (symName == "_kCFLocaleVariantCode") extraStrConst = "kCFLocaleVariantCodeKey";
    else if (symName == "_kCFLocaleIdentifier") extraStrConst = "kCFLocaleIdentifierKey";
    else if (symName == "_kCFLocaleCurrencyCode") extraStrConst = "kCFLocaleCurrencyCodeKey";
    else if (symName == "_kCFLocaleCurrencySymbol") extraStrConst = "kCFLocaleCurrencySymbolKey";
    else if (symName == "_kCFLocaleDecimalSeparator") extraStrConst = "kCFLocaleDecimalSeparatorKey";
    else if (symName == "_kCFLocaleGroupingSeparator") extraStrConst = "kCFLocaleGroupingSeparatorKey";
    else if (symName == "_kCFLocaleCalendar") extraStrConst = "kCFLocaleCalendarKey";
    else if (symName == "_kCFLocaleCollationIdentifier") extraStrConst = "kCFLocaleCollationIdentifierKey";
    else if (symName == "_kCFLocaleUsesMetricSystem") extraStrConst = "kCFLocaleUsesMetricSystemKey";
    else if (symName == "_NSURLIsExcludedFromBackupKey") extraStrConst = "NSURLIsExcludedFromBackupKey";
    else if (symName == "_NSURLIsDirectoryKey") extraStrConst = "NSURLIsDirectoryKey";
    else if (symName == "_NSURLIsRegularFileKey") extraStrConst = "NSURLIsRegularFileKey";
    else if (symName == "_NSURLIsSymbolicLinkKey") extraStrConst = "NSURLIsSymbolicLinkKey";
    else if (symName == "_NSURLIsReadableKey") extraStrConst = "NSURLIsReadableKey";
    else if (symName == "_NSURLIsWritableKey") extraStrConst = "NSURLIsWritableKey";
    else if (symName == "_NSURLIsExecutableKey") extraStrConst = "NSURLIsExecutableKey";
    else if (symName == "_NSURLIsHiddenKey") extraStrConst = "NSURLIsHiddenKey";
    else if (symName == "_NSURLNameKey") extraStrConst = "NSURLNameKey";
    else if (symName == "_NSURLLocalizedNameKey") extraStrConst = "NSURLLocalizedNameKey";
    else if (symName == "_NSURLPathKey") extraStrConst = "NSURLPathKey";
    else if (symName == "_NSURLFileSizeKey") extraStrConst = "NSURLFileSizeKey";
    else if (symName == "_NSURLTotalFileSizeKey") extraStrConst = "NSURLTotalFileSizeKey";
    else if (symName == "_NSURLFileAllocatedSizeKey") extraStrConst = "NSURLFileAllocatedSizeKey";
    else if (symName == "_NSURLContentModificationDateKey") extraStrConst = "NSURLContentModificationDateKey";
    else if (symName == "_NSURLCreationDateKey") extraStrConst = "NSURLCreationDateKey";
    else if (symName == "_NSURLContentAccessDateKey") extraStrConst = "NSURLContentAccessDateKey";
    else if (symName == "_NSURLTypeIdentifierKey") extraStrConst = "NSURLTypeIdentifierKey";
    else if (symName == "_NSURLFileResourceTypeKey") extraStrConst = "NSURLFileResourceTypeKey";
    else if (symName == "_NSURLFileResourceTypeRegular") extraStrConst = "NSURLFileResourceTypeRegular";
    else if (symName == "_NSURLFileResourceTypeDirectory") extraStrConst = "NSURLFileResourceTypeDirectory";
    else if (symName == "_NSURLVolumeAvailableCapacityKey") extraStrConst = "NSURLVolumeAvailableCapacityKey";
    else if (symName == "_NSURLVolumeAvailableCapacityForImportantUsageKey") extraStrConst = "NSURLVolumeAvailableCapacityForImportantUsageKey";
    else if (symName == "_NSURLVolumeTotalCapacityKey") extraStrConst = "NSURLVolumeTotalCapacityKey";
    else if (symName == "_NSFileCreationDate") extraStrConst = "NSFileCreationDate";
    else if (symName == "_NSFilePosixPermissions") extraStrConst = "NSFilePosixPermissions";
    else if (symName == "_NSFileReferenceCount") extraStrConst = "NSFileReferenceCount";
    else if (symName == "_NSFileOwnerAccountName") extraStrConst = "NSFileOwnerAccountName";
    else if (symName == "_NSFileGroupOwnerAccountName") extraStrConst = "NSFileGroupOwnerAccountName";
    else if (symName == "_NSFileSystemNumber") extraStrConst = "NSFileSystemNumber";
    else if (symName == "_NSFileSystemFileNumber") extraStrConst = "NSFileSystemFileNumber";
    else if (symName == "_NSFileImmutable") extraStrConst = "NSFileImmutable";
    else if (symName == "_NSFileAppendOnly") extraStrConst = "NSFileAppendOnly";
    else if (symName == "_kCFURLIsExcludedFromBackupKey") extraStrConst = "NSURLIsExcludedFromBackupKey";
    else if (symName == "_kCFURLIsDirectoryKey") extraStrConst = "NSURLIsDirectoryKey";
    else if (symName == "_kCFURLNameKey") extraStrConst = "NSURLNameKey";
    else if (symName == "_kCFURLFileSizeKey") extraStrConst = "NSURLFileSizeKey";
    else if (symName == "_kCFURLPathKey") extraStrConst = "NSURLPathKey";
    else if (symName == "_kCFURLContentModificationDateKey") extraStrConst = "NSURLContentModificationDateKey";
    else if (symName == "_kCFURLCreationDateKey") extraStrConst = "NSURLCreationDateKey";
    else if (symName == "_NSBundleResourceRequestLowDiskSpaceNotification") extraStrConst = "NSBundleResourceRequestLowDiskSpaceNotification";
    else if (symName == "_NSFileManagerUbiquityIdentityDidChangeNotification") extraStrConst = "NSFileManagerUbiquityIdentityDidChangeNotification";
    else if (symName == "_NSProcessInfoPowerStateDidChangeNotification") extraStrConst = "NSProcessInfoPowerStateDidChangeNotification";
    else if (symName == "_NSProcessInfoThermalStateDidChangeNotification") extraStrConst = "NSProcessInfoThermalStateDidChangeNotification";
    else if (symName == "_NSCalendarDayChangedNotification") extraStrConst = "NSCalendarDayChangedNotification";
    else if (symName == "_NSSystemClockDidChangeNotification") extraStrConst = "NSSystemClockDidChangeNotification";
    else if (symName == "_NSHTTPCookieManagerCookiesChangedNotification") extraStrConst = "NSHTTPCookieManagerCookiesChangedNotification";
    else if (symName == "_NSURLCredentialStorageChangedNotification") extraStrConst = "NSURLCredentialStorageChangedNotification";
    else if (symName == "_NSURLSessionDownloadTaskResumeData") extraStrConst = "NSURLSessionDownloadTaskResumeData";
    else if (symName == "_NSUserDefaultsDidChangeNotification") extraStrConst = "NSUserDefaultsDidChangeNotification";
    else if (symName == "_NSWillBecomeMultiThreadedNotification") extraStrConst = "NSWillBecomeMultiThreadedNotification";
    else if (symName == "_NSDidBecomeSingleThreadedNotification") extraStrConst = "NSDidBecomeSingleThreadedNotification";
    else if (symName == "_NSThreadWillExitNotification") extraStrConst = "NSThreadWillExitNotification";
    else if (symName == "_UIApplicationBackgroundRefreshStatusDidChangeNotification") extraStrConst = "UIApplicationBackgroundRefreshStatusDidChangeNotification";
    else if (symName == "_UIApplicationUserDidTakeScreenshotNotification") extraStrConst = "UIApplicationUserDidTakeScreenshotNotification";
    else if (symName == "_UIApplicationSignificantTimeChangeNotification") extraStrConst = "UIApplicationSignificantTimeChangeNotification";
    else if (symName == "_UIApplicationProtectedDataDidBecomeAvailable") extraStrConst = "UIApplicationProtectedDataDidBecomeAvailable";
    else if (symName == "_UIApplicationProtectedDataWillBecomeUnavailable") extraStrConst = "UIApplicationProtectedDataWillBecomeUnavailable";
    else if (symName == "_UISceneDidDisconnectNotification") extraStrConst = "UISceneDidDisconnectNotification";
    else if (symName == "_UISceneWillEnterForegroundNotification") extraStrConst = "UISceneWillEnterForegroundNotification";
    else if (symName == "_UIAccessibilityBoldTextStatusDidChangeNotification") extraStrConst = "UIAccessibilityBoldTextStatusDidChangeNotification";
    else if (symName == "_UIAccessibilityInvertColorsStatusDidChangeNotification") extraStrConst = "UIAccessibilityInvertColorsStatusDidChangeNotification";
    else if (symName == "_UIAccessibilitySwitchControlStatusDidChangeNotification") extraStrConst = "UIAccessibilitySwitchControlStatusDidChangeNotification";
    if (extraStrConst != nullptr) {
        const uint64_t h = ctx.runtime.createStringObject(extraStrConst);
        ctx.cpu.completeDataBindLoad(destReg, h);
        return true;
    }
    return false;
}

bool tryHandleExtendedCFunction(HleDispatchContext& ctx, const std::string& symName, bool& outHalted) {
    outHalted = false;
    auto& st = ctx.cpu.state();
    uint8_t* mem = ctx.cpu.memoryBase();
    const size_t memSize = ctx.cpu.memorySize();

    auto captureRawBt = [&](RawBtSnapshot& dst) {
        dst.tid = ctx.currentMachThreadId;
        dst.lr = st.x[30];
        dst.count = 0;
        dst.valid = true;
        uint64_t fp = st.x[29];
        for (int f = 0; f < 6; ++f) {
            if (!mem || fp < 0x1000ULL || (fp & 7ULL) != 0ULL || fp + 16ULL > memSize) break;
            uint64_t nextFp = 0, retLr = 0;
            std::memcpy(&nextFp, mem + fp, 8);
            std::memcpy(&retLr, mem + fp + 8ULL, 8);
            if (retLr == 0ULL) break;
            dst.frames[dst.count++] = retLr;
            if (nextFp <= fp) break;
            fp = nextFp;
        }
    };

    auto recordMtx3bEvent = [&](const char* op, uint64_t mtxAddr, uint64_t ownerTid, uint32_t depth) {
        if (mtxAddr != 0x2003b698ULL || ctx.currentInitIdx >= 0) return;
        uint64_t callerLr = 0;
        const uint64_t fp = st.x[29];
        if (mem && fp >= 0x1000ULL && (fp & 7ULL) == 0ULL && fp + 16ULL <= memSize) {
            std::memcpy(&callerLr, mem + fp + 8ULL, 8);
        }
        const size_t slot = ctx.mtx3bRingHead;
        ctx.mtx3bRing[slot] = Mtx3bEventRecord{
            op, ctx.currentMachThreadId, ownerTid, depth,
            ctx.currentHeldMutexCount, st.x[30], callerLr
        };
        ctx.mtx3bRingHead = (slot + 1u) & 15u;
        if (ctx.mtx3bRingCount < 16u) ctx.mtx3bRingCount++;
    };

    // Hot-path dispatch for the highest-frequency LC_MAIN imports (>1.16M calls per run)
    if (symName.size() >= 13u) {
        const char c1 = symName[1];
        if (c1 == 'p') {
            if (symName == "_pthread_mach_thread_np") {
                ctx.cpu.resumeFromShim(ctx.currentMachThreadId);
                return true;
            }
            if (symName == "_pthread_self") {
                if (ctx.currentPthreadHandle != 0) {
                    ctx.cpu.resumeFromShim(ctx.currentPthreadHandle);
                    return true;
                }
                if (ctx.cachedMainThread == 0) {
                    ctx.cachedMainThread = ctx.runtime.getOrCreateSingleton("NSThread");
                }
                ctx.cpu.resumeFromShim(ctx.cachedMainThread);
                return true;
            }
            if (symName == "_pthread_mutex_lock") {
                const uint64_t mtx = st.x[0];
                if (mtx != 0) {
                    bool hit = false;
                    auto& ms = ctx.getOrCreateCoopMutexFast(mtx, hit);
                    if (ms.ownerTid == 0 || ms.ownerTid == ctx.currentMachThreadId) {
                        ms.ownerTid = ctx.currentMachThreadId;
                        ms.depth++;
                        ctx.currentHeldMutexCount++;
                        recordMtx3bEvent("LOCK", mtx, ms.ownerTid, ms.depth);
                        if (ctx.currentInitIdx < 0 && ctx.currentMachThreadId == 0x102ULL) {
                            if (mtx == 0x2003b698ULL) {
                                ctx.mainMtx3bLockCount++;
                                captureRawBt(ctx.lastMainMtx3bBt);
                            } else if (mtx == 0xd3778f0ULL) {
                                ctx.mainMtxD3LockCount++;
                                captureRawBt(ctx.lastMainMtxD3Bt);
                            } else if (mtx == 0x20800c08ULL) {
                                captureRawBt(ctx.lastMainMtx208Bt);
                            }
                        }
                        ctx.cpu.resumeFromShim(0);
                        return true;
                    }
                    // Contended: leave PC at stub so thread retries lock once woken.
                    recordMtx3bEvent("CONTEND", mtx, ms.ownerTid, ms.depth);
                    if (ctx.currentInitIdx < 0 && mtx == 0x2003b698ULL && ctx.currentMachThreadId != 0x102ULL) {
                        captureRawBt(ctx.lastWorkerMtx3bBt);
                    }
                    ctx.mutexContendCount++;
                    ctx.coopWaitMutexAddr = mtx;
                    ctx.coopYieldRequested = true;
                    ctx.cpu.resumeAt(st.pc);
                    return true;
                }
                ctx.cpu.resumeFromShim(0);
                return true;
            }
            if (symName == "_pthread_mutex_unlock") {
                const uint64_t mtx = st.x[0];
                if (mtx != 0) {
                    bool hit = false;
                    CoopMutexState* msp = ctx.findCoopMutexFast(mtx, hit);
                    if (msp != nullptr &&
                        msp->ownerTid == ctx.currentMachThreadId &&
                        msp->depth > 0) {
                        msp->depth--;
                        if (ctx.currentHeldMutexCount > 0) ctx.currentHeldMutexCount--;
                        const uint32_t newDepth = msp->depth;
                        if (msp->depth == 0) {
                            msp->ownerTid = 0;
                            if (ctx.coopAnyMutexWaiter) {
                                ctx.coopWakeMutexAddr = mtx;
                            }
                        }
                        recordMtx3bEvent("UNLOCK", mtx, msp->ownerTid, newDepth);
                        if (ctx.currentInitIdx < 0 && ctx.currentMachThreadId == 0x102ULL) {
                            if (mtx == 0x2003b698ULL) {
                                ctx.mainMtx3bUnlockCount++;
                                captureRawBt(ctx.lastMainMtx3bUnlockBt);
                            } else if (mtx == 0xd3778f0ULL) {
                                ctx.mainMtxD3UnlockCount++;
                            }
                        }
                    } else if (mtx == 0x2003b698ULL && ctx.currentInitIdx < 0) {
                        const uint64_t own = (msp != nullptr) ? msp->ownerTid : 0ULL;
                        const uint32_t dep = (msp != nullptr) ? msp->depth : 0u;
                        recordMtx3bEvent("UNLOCK_MISS", mtx, own, dep);
                    }
                }
                ctx.cpu.resumeFromShim(0);
                return true;
            }
            if (symName == "_pthread_getspecific" && st.x[0] < ctx.tlsSlots.size()) {
                ctx.cpu.resumeFromShim(ctx.tlsSlots[static_cast<size_t>(st.x[0])]);
                return true;
            }
        } else if (c1 == 'm' && symName == "_mach_thread_self") {
            ctx.cpu.resumeFromShim(ctx.currentMachThreadId);
            return true;
        } else if (c1 == 'g' && symName == "_gettimeofday") {
            struct timeval tv{};
            ::gettimeofday(&tv, nullptr);
            if (inGuestRange(st.x[0], 16, memSize)) {
                const int64_t sec = static_cast<int64_t>(tv.tv_sec);
                const int32_t usec = static_cast<int32_t>(tv.tv_usec);
                const int32_t pad = 0;
                std::memcpy(mem + st.x[0], &sec, 8);
                std::memcpy(mem + st.x[0] + 8, &usec, 4);
                std::memcpy(mem + st.x[0] + 12, &pad, 4);
            }
            ctx.cpu.resumeFromShim(0);
            return true;
        }
    }

    if (symName == "_malloc" || symName == "_valloc" || symName == "_malloc_zone_malloc") {
        const uint64_t sz = (symName == "_malloc_zone_malloc") ? st.x[1] : st.x[0];
        const uint64_t align = (symName == "_valloc") ? 4096ULL : 16ULL;
        const uint64_t ptr = allocGuestHeap(ctx, sz, false, align);
        std::ostringstream sn;
        if (ptr != 0) {
            sn << "HLE " << symName << "(" << std::dec << sz << ") -> 0x" << std::hex << ptr;
        } else {
            const uint64_t rem = (ctx.heapArenaEnd > ctx.nextHeapAddr) ? (ctx.heapArenaEnd - ctx.nextHeapAddr) : 0ULL;
            sn << "HLE " << symName << "(" << std::dec << sz << ") -> NULL (OOM; rem=" << (rem / (1024ULL * 1024ULL)) << "MB)";
        }
        logHle(ctx, sn.str());
        ctx.cpu.resumeFromShim(ptr);
        return true;
    }
    if (symName == "_calloc" || symName == "_malloc_zone_calloc") {
        const uint64_t cnt = (symName == "_malloc_zone_calloc") ? st.x[1] : st.x[0];
        const uint64_t sz = (symName == "_malloc_zone_calloc") ? st.x[2] : st.x[1];
        const uint64_t total = (cnt > 0 && sz > 0 && cnt > (kMaxSingleAlloc / sz)) ? (kMaxSingleAlloc + 1ULL) : (cnt * sz);
        const uint64_t ptr = allocGuestHeap(ctx, total, true);
        std::ostringstream sn;
        if (ptr != 0) {
            sn << "HLE " << symName << "(" << std::dec << cnt << ", " << sz << ") -> 0x" << std::hex << ptr;
        } else {
            const uint64_t rem = (ctx.heapArenaEnd > ctx.nextHeapAddr) ? (ctx.heapArenaEnd - ctx.nextHeapAddr) : 0ULL;
            sn << "HLE " << symName << "(" << std::dec << cnt << ", " << sz << ") -> NULL (OOM; rem=" << (rem / (1024ULL * 1024ULL)) << "MB)";
        }
        logHle(ctx, sn.str());
        ctx.cpu.resumeFromShim(ptr);
        return true;
    }
    if (symName == "_free" || symName == "_malloc_zone_free") {
        const uint64_t p = (symName == "_malloc_zone_free") ? st.x[1] : st.x[0];
        const bool reclaimed = (p != 0) && freeGuestHeap(ctx, p);
        std::ostringstream sn;
        sn << "HLE " << symName << "(0x" << std::hex << p << ")" << (reclaimed ? " [freed]" : "");
        logHle(ctx, sn.str());
        ctx.cpu.resumeFromShim(0);
        return true;
    }
    if (symName == "_realloc" || symName == "_reallocf" || symName == "_malloc_zone_realloc") {
        const uint64_t oldPtr = (symName == "_malloc_zone_realloc") ? st.x[1] : st.x[0];
        const uint64_t newSz = (symName == "_malloc_zone_realloc") ? st.x[2] : st.x[1];
        const uint64_t newPtr = allocGuestHeap(ctx, newSz, true);
        std::ostringstream sn;
        if (newPtr != 0) {
            if (oldPtr >= kHeapArenaStart && oldPtr < ctx.heapArenaEnd && oldPtr < memSize) {
                const uint64_t oldSz = getGuestAllocSize(ctx, oldPtr);
                const uint64_t maxAvail = (oldSz > 0) ? oldSz : static_cast<uint64_t>(ctx.heapArenaEnd - oldPtr);
                const size_t copyCap = static_cast<size_t>(std::min<uint64_t>(newSz, maxAvail));
                if (copyCap > 0 && inGuestRange(oldPtr, copyCap, memSize) && inGuestRange(newPtr, copyCap, memSize)) {
                    std::memcpy(mem + newPtr, mem + oldPtr, copyCap);
                }
                if (oldSz > 0 && oldPtr != newPtr) {
                    freeGuestHeap(ctx, oldPtr);
                }
            }
            sn << "HLE " << symName << "(0x" << std::hex << oldPtr << ", " << std::dec << newSz << ") -> 0x" << std::hex << newPtr;
        } else {
            const uint64_t rem = (ctx.heapArenaEnd > ctx.nextHeapAddr) ? (ctx.heapArenaEnd - ctx.nextHeapAddr) : 0ULL;
            sn << "HLE " << symName << "(0x" << std::hex << oldPtr << ", " << std::dec << newSz << ") -> NULL (OOM; rem=" << (rem / (1024ULL * 1024ULL)) << "MB)";
        }
        logHle(ctx, sn.str());
        ctx.cpu.resumeFromShim(newPtr);
        return true;
    }
    if (symName == "_malloc_size" || symName == "_malloc_usable_size" || symName == "_malloc_zone_size") {
        const uint64_t p = (symName == "_malloc_zone_size") ? st.x[1] : st.x[0];
        const uint64_t sz = getGuestAllocSize(ctx, p);
        ctx.cpu.resumeFromShim(sz);
        return true;
    }
    if (symName == "_malloc_good_size") {
        const uint64_t sz = st.x[0];
        const uint64_t good = (sz == 0) ? 16ULL : ((sz <= kMaxSingleAlloc) ? ((sz + 15ULL) & ~15ULL) : sz);
        ctx.cpu.resumeFromShim(good);
        return true;
    }
    if (symName == "_malloc_default_zone" || symName == "_malloc_create_zone") {
        const uint64_t zone = (symName == "_malloc_default_zone")
            ? ctx.runtime.getOrCreateSingleton("malloc_zone")
            : ctx.runtime.createObjectInstance("malloc_zone", 0);
        ctx.cpu.resumeFromShim(zone);
        return true;
    }
    if (symName == "_malloc_set_zone_name" || symName == "_malloc_zone_check" ||
        symName == "_malloc_zone_pressure_relief") {
        ctx.cpu.resumeFromShim(symName == "_malloc_zone_check" ? 1ULL : 0ULL);
        return true;
    }
    if (symName == "_strcpy" || symName == "_strncpy") {
        const uint64_t dst = st.x[0];
        const uint64_t src = st.x[1];
        const size_t maxN = (symName == "_strncpy") ? static_cast<size_t>(st.x[2]) : 65536u;
        if (dst != 0 && src != 0 && dst < memSize && src < memSize && maxN <= 65536u) {
            const size_t cap = std::min(maxN, memSize - static_cast<size_t>(dst));
            if (symName == "_strncpy") {
                std::strncpy(reinterpret_cast<char*>(mem + dst), reinterpret_cast<const char*>(mem + src), cap);
            } else if (cap > 0) {
                const size_t len = strnlen(reinterpret_cast<const char*>(mem + src), std::min(cap - 1u, memSize - static_cast<size_t>(src)));
                std::memcpy(mem + dst, mem + src, len);
                mem[dst + len] = '\0';
            }
            logHle(ctx, "HLE " + symName + "()");
            ctx.cpu.resumeFromShim(dst);
            return true;
        }
    }
    if (symName == "_strrchr") {
        const uint64_t s = st.x[0];
        const int ch = static_cast<int>(st.x[1] & 0xFFu);
        if (s != 0 && s < memSize) {
            const char* p = reinterpret_cast<const char*>(mem + s);
            const size_t avail = std::min(memSize - static_cast<size_t>(s), static_cast<size_t>(65536u));
            const size_t len = strnlen(p, avail);
            uint64_t ret = 0;
            for (size_t i = len + 1; i > 0; --i) {
                if (static_cast<unsigned char>(p[i - 1]) == static_cast<unsigned char>(ch)) {
                    ret = s + static_cast<uint64_t>(i - 1);
                    break;
                }
            }
            logHle(ctx, "HLE _strrchr()");
            ctx.cpu.resumeFromShim(ret);
            return true;
        }
    }
    if (symName == "_strcasecmp" || symName == "_strncasecmp") {
        const uint64_t s1 = st.x[0];
        const uint64_t s2 = st.x[1];
        const size_t n = (symName == "_strncasecmp") ? static_cast<size_t>(st.x[2]) : 65536u;
        if (s1 != 0 && s2 != 0 && s1 < memSize && s2 < memSize) {
            const size_t cap = std::min(n, std::min(memSize - static_cast<size_t>(s1), memSize - static_cast<size_t>(s2)));
            const int cmp = ::strncasecmp(reinterpret_cast<const char*>(mem + s1), reinterpret_cast<const char*>(mem + s2), cap);
            logHle(ctx, "HLE " + symName + "() -> " + std::to_string(cmp));
            ctx.cpu.resumeFromShim(static_cast<uint64_t>(static_cast<int64_t>(cmp)));
            return true;
        }
    }
    if (symName == "_memcmp") {
        const uint64_t p1 = st.x[0];
        const uint64_t p2 = st.x[1];
        const size_t n = static_cast<size_t>(st.x[2]);
        if (p1 != 0 && p2 != 0 && n <= 0x100000u &&
            p1 <= memSize && memSize - static_cast<size_t>(p1) >= n &&
            p2 <= memSize && memSize - static_cast<size_t>(p2) >= n) {
            const int cmp = std::memcmp(mem + p1, mem + p2, n);
            if (ctx.memcmpLogCount < 12u) {
                logHle(ctx, "HLE _memcmp() -> " + std::to_string(cmp));
            } else {
                ctx.memcmpLogCount++;
            }
            ctx.cpu.resumeFromShim(static_cast<uint64_t>(static_cast<int64_t>(cmp)));
            return true;
        }
    }
    if (symName == "_memchr") {
        const uint64_t p = st.x[0];
        const int ch = static_cast<int>(st.x[1] & 0xFFu);
        const size_t n = static_cast<size_t>(st.x[2]);
        if (p != 0 && n <= 0x100000u && p <= memSize && memSize - static_cast<size_t>(p) >= n) {
            const void* found = std::memchr(mem + p, ch, n);
            const uint64_t ret = found ? (p + static_cast<uint64_t>(static_cast<const uint8_t*>(found) - (mem + p))) : 0ULL;
            ctx.cpu.resumeFromShim(ret);
            return true;
        }
    }
    if (symName == "_atoi" || symName == "_atol" || symName == "_strtol" || symName == "_strtoul") {
        const std::string s = readGuestCStr(mem, memSize, st.x[0], 128);
        const int base = (symName == "_strtol" || symName == "_strtoul") ? static_cast<int>(st.x[2]) : 10;
        const uint64_t ret = (symName == "_strtoul")
            ? static_cast<uint64_t>(std::strtoull(s.c_str(), nullptr, base))
            : static_cast<uint64_t>(std::strtoll(s.c_str(), nullptr, base));
        logHle(ctx, "HLE " + symName + "(\"" + s + "\") -> " + std::to_string(static_cast<int64_t>(ret)));
        ctx.cpu.resumeFromShim(ret);
        return true;
    }
    if (symName == "_sysconf") {
        const int name = static_cast<int>(st.x[0]);
        int64_t val = -1;
        // Map common Darwin _SC_* constants honestly to host Android values
        if (name == 29 || name == 58 || name == 57) { // _SC_PAGESIZE / _SC_NPROCESSORS_ONLN / _SC_NPROCESSORS_CONF
            val = (name == 29) ? static_cast<int64_t>(::sysconf(_SC_PAGESIZE)) : getRealCpuCount();
        }
        logHle(ctx, "HLE _sysconf(" + std::to_string(name) + ") -> " + std::to_string(val));
        ctx.cpu.resumeFromShim(static_cast<uint64_t>(val));
        return true;
    }
    if (symName == "_getpagesize") {
        const long pg = ::sysconf(_SC_PAGESIZE);
        logHle(ctx, "HLE _getpagesize() -> " + std::to_string(pg));
        ctx.cpu.resumeFromShim(static_cast<uint64_t>(pg > 0 ? pg : 4096));
        return true;
    }
    if (symName == "_time") {
        const time_t now = ::time(nullptr);
        if (inGuestRange(st.x[0], 8, memSize)) {
            const int64_t t = static_cast<int64_t>(now);
            std::memcpy(mem + st.x[0], &t, 8);
        }
        ctx.cpu.resumeFromShim(static_cast<uint64_t>(now));
        return true;
    }
    if (symName == "_gettimeofday") {
        struct timeval tv{};
        ::gettimeofday(&tv, nullptr);
        if (inGuestRange(st.x[0], 16, memSize)) {
            const int64_t sec = static_cast<int64_t>(tv.tv_sec);
            const int32_t usec = static_cast<int32_t>(tv.tv_usec);
            const int32_t pad = 0;
            std::memcpy(mem + st.x[0], &sec, 8);
            std::memcpy(mem + st.x[0] + 8, &usec, 4);
            std::memcpy(mem + st.x[0] + 12, &pad, 4);
        }
        ctx.cpu.resumeFromShim(0);
        return true;
    }
    if (symName == "_clock_gettime" || symName == "_clock_gettime_nsec_np") {
        auto mapDarwinClockId = [](uint64_t darwinClk) -> clockid_t {
            switch (darwinClk) {
                case 0:  return CLOCK_REALTIME;            // CLOCK_REALTIME
                case 4:                                    // CLOCK_MONOTONIC_RAW
                case 10:                                   // CLOCK_MONOTONIC_RAW_APPROX
#ifdef CLOCK_MONOTONIC_RAW
                    return CLOCK_MONOTONIC_RAW;
#else
                    return CLOCK_MONOTONIC;
#endif
                case 12:                                   // CLOCK_PROCESS_CPUTIME_ID
#ifdef CLOCK_PROCESS_CPUTIME_ID
                    return CLOCK_PROCESS_CPUTIME_ID;
#else
                    return CLOCK_MONOTONIC;
#endif
                case 16:                                   // CLOCK_THREAD_CPUTIME_ID
#ifdef CLOCK_THREAD_CPUTIME_ID
                    return CLOCK_THREAD_CPUTIME_ID;
#else
                    return CLOCK_MONOTONIC;
#endif
                case 6:                                    // CLOCK_MONOTONIC
                case 8:                                    // CLOCK_UPTIME_RAW
                case 9:                                    // CLOCK_UPTIME_RAW_APPROX
                default: return CLOCK_MONOTONIC;
            }
        };
        struct timespec ts{};
        const clockid_t clk = mapDarwinClockId(st.x[0]);
        const int rc = ::clock_gettime(clk, &ts);
        if (symName == "_clock_gettime_nsec_np") {
            const uint64_t ns = (rc == 0)
                ? (static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec))
                : 0ULL;
            ctx.cpu.resumeFromShim(ns);
            return true;
        }
        if (rc == 0 && inGuestRange(st.x[1], 16, memSize)) {
            const int64_t sec = static_cast<int64_t>(ts.tv_sec);
            const int64_t nsec = static_cast<int64_t>(ts.tv_nsec);
            std::memcpy(mem + st.x[1], &sec, 8);
            std::memcpy(mem + st.x[1] + 8, &nsec, 8);
        }
        ctx.cpu.resumeFromShim(static_cast<uint64_t>(static_cast<int64_t>(rc)));
        return true;
    }
    if (symName == "_mach_absolute_time") {
        struct timespec ts{};
        ::clock_gettime(CLOCK_MONOTONIC, &ts);
        const uint64_t ns = static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
        ctx.cpu.resumeFromShim(ns);
        return true;
    }
    if (symName == "_mach_timebase_info") {
        if (inGuestRange(st.x[0], 8, memSize)) {
            const uint32_t one = 1u;
            std::memcpy(mem + st.x[0], &one, 4);
            std::memcpy(mem + st.x[0] + 4, &one, 4);
        }
        ctx.cpu.resumeFromShim(0);
        return true;
    }
    if (symName == "_usleep" || symName == "_sched_yield" || symName == "_pthread_mutex_init" ||
        symName == "_pthread_mutex_destroy" || symName == "_pthread_mutexattr_init" ||
        symName == "_pthread_mutexattr_destroy" || symName == "_pthread_mutexattr_settype") {
        if ((symName == "_pthread_mutex_destroy" || symName == "_pthread_mutex_init") && st.x[0] != 0) {
            auto it = ctx.coopMutexes.find(st.x[0]);
            if (it != ctx.coopMutexes.end()) {
                recordMtx3bEvent(symName == "_pthread_mutex_init" ? "INIT_CLR" : "DESTROY",
                                 st.x[0], it->second.ownerTid, it->second.depth);
                if (it->second.ownerTid == ctx.currentMachThreadId &&
                    ctx.currentHeldMutexCount >= it->second.depth) {
                    ctx.currentHeldMutexCount -= it->second.depth;
                }
                ctx.coopMutexes.erase(it);
                ctx.coopMutexEpoch++;
            }
        }
        if (symName == "_usleep" || symName == "_sched_yield") {
            ctx.coopYieldRequested = true;
        }
        ctx.cpu.resumeFromShim(0);
        return true;
    }
    if (symName == "_sysctlbyname") {
        const std::string key = readGuestCStr(mem, memSize, st.x[0], 128);
        const uint64_t oldp = st.x[1];
        const uint64_t oldlenp = st.x[2];
        auto writeBytes = [&](const void* data, size_t len) -> int {
            if (oldlenp != 0 && oldlenp + 8 <= memSize) {
                uint64_t cap = 0;
                std::memcpy(&cap, mem + oldlenp, 8);
                const uint64_t outLen = static_cast<uint64_t>(len);
                std::memcpy(mem + oldlenp, &outLen, 8);
                if (oldp != 0) {
                    if (cap < len || oldp + len > memSize) return -1;
                    std::memcpy(mem + oldp, data, len);
                }
                return 0;
            }
            if (oldp != 0 && oldp + len <= memSize) {
                std::memcpy(mem + oldp, data, len);
                return 0;
            }
            return 0;
        };
        int rc = -1;
        std::string sval;
        if (key == "hw.machine") {
            sval = "arm64";
            rc = writeBytes(sval.c_str(), sval.size() + 1u);
        } else if (key == "hw.model") {
            sval = "LOKO2K-arm64";
            rc = writeBytes(sval.c_str(), sval.size() + 1u);
        } else if (key == "kern.ostype") {
            sval = "Darwin";
            rc = writeBytes(sval.c_str(), sval.size() + 1u);
        } else if (key == "kern.osrelease") {
            sval = formatHostUnameRelease();
            rc = writeBytes(sval.c_str(), sval.size() + 1u);
        } else if (key == "kern.hostname") {
            sval = formatHostUnameNode();
            rc = writeBytes(sval.c_str(), sval.size() + 1u);
        } else if (key == "hw.ncpu" || key == "hw.physicalcpu" || key == "hw.logicalcpu" || key == "hw.activecpu") {
            const int32_t cpus = static_cast<int32_t>(getRealCpuCount());
            rc = writeBytes(&cpus, sizeof(cpus));
        } else if (key == "hw.memsize") {
            const uint64_t ram = getRealPhysMemory();
            rc = writeBytes(&ram, sizeof(ram));
        } else if (key == "hw.pagesize") {
            const int32_t pg = static_cast<int32_t>(::sysconf(_SC_PAGESIZE));
            rc = writeBytes(&pg, sizeof(pg));
        }
        logHle(ctx, "HLE _sysctlbyname(\"" + key + "\") -> " + std::to_string(rc));
        ctx.cpu.resumeFromShim(static_cast<uint64_t>(static_cast<int64_t>(rc)));
        return true;
    }
    if (symName == "_getenv") {
        const std::string key = readGuestCStr(mem, memSize, st.x[0], 128);
        uint64_t ret = 0;
        if (key == "TMPDIR") {
            const std::string p = ensureSandboxSubdir(ctx, "tmp", true);
            if (!p.empty()) ret = allocGuestCStr(ctx, p);
        } else if (key == "HOME" || key == "CFFIXED_USER_HOME") {
            const std::string p = ensureSandboxSubdir(ctx, "", false);
            if (!p.empty()) ret = allocGuestCStr(ctx, p);
        }
        logHle(ctx, "HLE _getenv(\"" + key + "\") -> " + (ret ? "sandbox_path" : "NULL"));
        ctx.cpu.resumeFromShim(ret);
        return true;
    }
    if (symName == "_access") {
        const std::string p = readGuestCStr(mem, memSize, st.x[0], 512);
        int rc = -1;
        if (isSafeBundlePath(ctx, p)) {
            rc = ::access(p.c_str(), F_OK);
        }
        logHle(ctx, "HLE _access(\"" + p + "\") -> " + std::to_string(rc));
        ctx.cpu.resumeFromShim(static_cast<uint64_t>(static_cast<int64_t>(rc)));
        return true;
    }
    if (symName == "_dispatch_once") {
        const uint64_t predPtr = st.x[0];
        const uint64_t blockPtr = st.x[1];
        if (predPtr != 0 && predPtr + 8 <= memSize) {
            int64_t predVal = 0;
            std::memcpy(&predVal, mem + predPtr, 8);
            if (predVal == -1) {
                logHle(ctx, "HLE _dispatch_once() (already initialized)");
                ctx.cpu.resumeFromShim(0);
                return true;
            }
            const int64_t done = -1;
            std::memcpy(mem + predPtr, &done, 8);
            if (blockPtr != 0 && blockPtr + 24 <= memSize && ctx.callReturnStack.size() < 24) {
                uint64_t invokeFn = 0;
                std::memcpy(&invokeFn, mem + blockPtr + 16, 8);
                if (invokeFn != 0 && (invokeFn & (1ULL << 63)) == 0 && invokeFn + 4 <= memSize) {
                    if (st.x[30] != 0) {
                        ctx.callReturnStack.push_back(st.x[30]);
                    }
                    std::ostringstream dn;
                    dn << "HLE _dispatch_once() -> invoking real block @ 0x" << std::hex << invokeFn
                       << std::dec << " (depth=" << ctx.callReturnStack.size() << ")";
                    logHle(ctx, dn.str());
                    ctx.cpu.enterMethod(invokeFn, blockPtr, 0, 0, 0);
                    return true;
                }
            }
            logHle(ctx, "HLE _dispatch_once() -> marked done (block non-guest/null)");
            ctx.cpu.resumeFromShim(0);
            return true;
        }
    }
    if (symName == "_NSSelectorFromString") {
        std::string s;
        readObjcStrOrCFStr(ctx, st.x[0], s);
        const uint64_t selPtr = allocGuestCStr(ctx, s);
        logHle(ctx, "HLE _NSSelectorFromString(\"" + s + "\")");
        ctx.cpu.resumeFromShim(selPtr);
        return true;
    }
    if (symName == "_NSStringFromSelector") {
        const std::string s = readGuestCStr(mem, memSize, st.x[0], 128);
        const uint64_t strH = ctx.runtime.createStringObject(s);
        logHle(ctx, "HLE _NSStringFromSelector(\"" + s + "\")");
        ctx.cpu.resumeFromShim(strH);
        return true;
    }
    if (symName == "_NSLog") {
        std::string fmt;
        readObjcStrOrCFStr(ctx, st.x[0], fmt);
        const std::string msg = formatObjcStringWithStackArgs(ctx, fmt);
        uint64_t& seen = gNsLogRepeatCounts[msg];
        seen++;
        if (seen <= 3u) {
            logHle(ctx, "HLE _NSLog: \"" + msg + "\"");
        } else if (seen == 4u) {
            logHle(ctx, "HLE _NSLog: \"" + msg + "\" (further exact repeats suppressed)");
            ctx.nsLogSuppressedCount++;
        } else {
            ctx.nsLogSuppressedCount++;
        }
        ctx.cpu.resumeFromShim(0);
        return true;
    }
    if (symName == "_NSTemporaryDirectory") {
        const std::string tmpDir = ensureSandboxSubdir(ctx, "tmp", true);
        const std::string out = tmpDir.empty() ? "/tmp/" : tmpDir;
        const uint64_t strH = ctx.runtime.createStringObject(out);
        logHle(ctx, "HLE _NSTemporaryDirectory() -> \"" + out + "\"");
        ctx.cpu.resumeFromShim(strH);
        return true;
    }
    if (symName == "_NSHomeDirectory" || symName == "_NSHomeDirectoryForUser") {
        const std::string home = ensureSandboxSubdir(ctx, "", false);
        const std::string out = home.empty() ? "/" : home;
        const uint64_t strH = ctx.runtime.createStringObject(out);
        logHle(ctx, "HLE " + symName + "() -> \"" + out + "\"");
        ctx.cpu.resumeFromShim(strH);
        return true;
    }
    if (symName == "_NSSearchPathForDirectoriesInDomains") {
        const uint64_t dirEnum = st.x[0];
        const std::string sub = searchPathSubdir(dirEnum);
        const std::string full = ensureSandboxSubdir(ctx, sub, false);
        const uint64_t arr = ctx.runtime.createObjectInstance("NSArray", 0);
        if (!full.empty()) {
            ctx.runtime.arrayAppend(arr, ctx.runtime.createStringObject(full));
        }
        logHle(ctx, "HLE _NSSearchPathForDirectoriesInDomains(dir=" + std::to_string(dirEnum) +
            ") -> [\"" + full + "\"]");
        ctx.cpu.resumeFromShim(arr);
        return true;
    }
    if (symName == "_NSOpenStepRootDirectory") {
        ctx.cpu.resumeFromShim(ctx.runtime.createStringObject("/"));
        return true;
    }
    if (symName == "_NSUserName" || symName == "_NSFullUserName") {
        ctx.cpu.resumeFromShim(ctx.runtime.createStringObject("mobile"));
        return true;
    }
    if (symName == "_NSStringFromCGSize" || symName == "_NSStringFromSize") {
        std::ostringstream ss;
        ss << "{" << ctx.cpu.getDoubleReg(0) << ", " << ctx.cpu.getDoubleReg(1) << "}";
        ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(ss.str()));
        return true;
    }
    if (symName == "_NSStringFromCGPoint" || symName == "_NSStringFromPoint") {
        std::ostringstream ss;
        ss << "{" << ctx.cpu.getDoubleReg(0) << ", " << ctx.cpu.getDoubleReg(1) << "}";
        ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(ss.str()));
        return true;
    }
    if (symName == "_NSStringFromCGRect" || symName == "_NSStringFromRect") {
        std::ostringstream ss;
        ss << "{{" << ctx.cpu.getDoubleReg(0) << ", " << ctx.cpu.getDoubleReg(1) << "}, {"
           << ctx.cpu.getDoubleReg(2) << ", " << ctx.cpu.getDoubleReg(3) << "}}";
        ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(ss.str()));
        return true;
    }
    if (symName == "_NSStringFromRange") {
        std::ostringstream ss;
        ss << "{" << st.x[0] << ", " << st.x[1] << "}";
        ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(ss.str()));
        return true;
    }
    if (symName == "_NSGetUncaughtExceptionHandler" || symName == "_NSSetUncaughtExceptionHandler") {
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (symName == "_NSClassFromString") {
        std::string name;
        readObjcStrOrCFStr(ctx, st.x[0], name);
        static const char* kSupportedClasses[] = {
            "CADisplayLink", "CALayer", "CAMetalLayer", "CAMetalDrawable", "CAEAGLLayer",
            "UIScreen", "UIView", "UIWindow", "UIViewController",
            "UIDevice", "UIApplication", "UIColor",
            "NSProcessInfo", "NSNotificationCenter", "NSNotification", "NSRunLoop", "NSThread",
            "NSBundle", "NSFileManager", "NSUserDefaults", "NSLocale", "NSURL",
            "NSArray", "NSMutableArray", "NSDictionary", "NSMutableDictionary",
            "NSNumber", "NSString", "NSLock", "NSRecursiveLock",
            "NSMachPort", "NSPort", "AVAudioSession",
            "AVAsset", "AVURLAsset", "AVPlayerItem", "AVPlayer", "AVPlayerLayer",
            "GCController", "GCKeyboard", "GCMouse",
            "NSSet", "NSMutableSet", "NSDate", "NSData", "NSMutableData",
            "NSEnumerator", "NSNull", "NSUUID", "NSAutoreleasePool",
            "NSOperationQueue", "NSTimer", "NSValue", "UIImage", "UIFont",
            "NSObject", "NSError",
            "MTLDevice", "MTLTextureDescriptor", "MTLRenderPassDescriptor",
            "MTLRenderPipelineDescriptor", "MTLRenderPipelineColorAttachmentDescriptorArray",
            "MTLRenderPipelineColorAttachmentDescriptor", "MTLSamplerDescriptor",
            "MTLDepthStencilDescriptor", "MTLStencilDescriptor",
            "MTLVertexDescriptor", "MTLVertexAttributeDescriptorArray",
            "MTLVertexAttributeDescriptor", "MTLVertexBufferLayoutDescriptorArray",
            "MTLVertexBufferLayoutDescriptor", "MTLCompileOptions", "MTLCaptureManager"
        };
        for (const char* cls : kSupportedClasses) {
            if (name == cls) {
                const uint64_t clsHandle = ctx.runtime.getOrCreateHleClass(name);
                std::ostringstream cn;
                cn << "HLE _NSClassFromString(\"" << name << "\") -> Class(" << name << ") handle=0x"
                   << std::hex << clsHandle;
                logHle(ctx, cn.str());
                ctx.cpu.resumeFromShim(clsHandle);
                return true;
            }
        }
        logHle(ctx, "HLE _NSClassFromString(\"" + name + "\") -> nil (not registered)");
        ctx.cpu.resumeFromShim(0);
        return true;
    }
    if (symName == "_MTLCreateSystemDefaultDevice") {
        const VulkanDeviceInfo vk = MetalVulkanBackend::probeDeviceInfo();
        if (!vk.ok) {
            logHle(ctx, "HLE _MTLCreateSystemDefaultDevice() -> nil (Vulkan physical GPU unavailable)");
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        const uint64_t dev = ctx.runtime.getOrCreateSingleton("MTLDevice");
        ctx.runtime.setObjStrProp(dev, "gpuName", vk.deviceName);
        ctx.runtime.setObjProp(dev, "vramBytes", vk.deviceLocalMemBytes);
        ctx.runtime.setObjProp(dev, "registryID", (static_cast<uint64_t>(vk.vendorId) << 32) | vk.deviceId);
        ctx.runtime.setObjProp(dev, "maxTex2D", vk.maxImageDimension2D);
        logHle(ctx, "HLE _MTLCreateSystemDefaultDevice() -> MTLDevice(\"" + vk.deviceName +
               "\", Vulkan " + std::to_string(vk.apiMajor) + "." + std::to_string(vk.apiMinor) +
               ", VRAM " + std::to_string(vk.deviceLocalMemBytes / (1024ULL * 1024ULL)) + " MB; UI/2D AIR->SPIR-V active, 3D pending)");
        ctx.cpu.resumeFromShim(dev);
        return true;
    }
    if (symName == "_MTLCopyAllDevices") {
        const uint64_t arr = ctx.runtime.createObjectInstance("NSArray", 0);
        const VulkanDeviceInfo vk = MetalVulkanBackend::probeDeviceInfo();
        if (vk.ok) {
            const uint64_t dev = ctx.runtime.getOrCreateSingleton("MTLDevice");
            ctx.runtime.setObjStrProp(dev, "gpuName", vk.deviceName);
            ctx.runtime.setObjProp(dev, "vramBytes", vk.deviceLocalMemBytes);
            ctx.runtime.setObjProp(dev, "registryID", (static_cast<uint64_t>(vk.vendorId) << 32) | vk.deviceId);
            ctx.runtime.setObjProp(dev, "maxTex2D", vk.maxImageDimension2D);
            ctx.runtime.arrayAppend(arr, dev);
        }
        ctx.cpu.resumeFromShim(arr);
        return true;
    }
    if (symName == "_CGColorSpaceRelease") {
        ctx.cpu.resumeFromShim(0);
        return true;
    }
    if (symName == "_CGColorSpaceCreateDeviceRGB") {
        const uint64_t cs = ctx.runtime.createObjectInstance("CGColorSpace", 0);
        logHle(ctx, "HLE _CGColorSpaceCreateDeviceRGB() -> handle");
        ctx.cpu.resumeFromShim(cs);
        return true;
    }
    if (symName == "_CFStringGetLength") {
        std::string s;
        readObjcStrOrCFStr(ctx, st.x[0], s);
        ctx.cpu.resumeFromShim(s.size());
        return true;
    }
    if (symName == "_CFStringGetCString") {
        std::string s;
        const bool ok = readObjcStrOrCFStr(ctx, st.x[0], s);
        const uint64_t buf = st.x[1];
        const uint64_t bufSz = st.x[2];
        if (ok && buf != 0 && bufSz > s.size() && buf + bufSz <= memSize) {
            std::memcpy(mem + buf, s.c_str(), s.size() + 1u);
            ctx.cpu.resumeFromShim(1);
            return true;
        }
        ctx.cpu.resumeFromShim(0);
        return true;
    }
    if (symName == "_CACurrentMediaTime") {
        setDoubleRet(ctx, getRealUptimeSeconds());
        return true;
    }
    if (symName == "_dispatch_get_global_queue") {
        ctx.cpu.resumeFromShim(ctx.runtime.getOrCreateSingleton("OS_dispatch_queue_global"));
        return true;
    }
    if (symName == "_dispatch_queue_create" || symName == "_dispatch_group_create") {
        ctx.cpu.resumeFromShim(ctx.runtime.createObjectInstance(symName == "_dispatch_group_create" ? "OS_dispatch_group" : "OS_dispatch_queue", 0));
        return true;
    }
    if (symName == "_dispatch_data_create") {
        const uint64_t srcPtr = st.x[0];
        const uint64_t size = st.x[1];
        const uint64_t destructor = st.x[3];
        const uint64_t obj = ctx.runtime.createObjectInstance("OS_dispatch_data", 0);
        uint64_t storedPtr = srcPtr;
        uint64_t storedSize = size;
        constexpr uint64_t kMaxCopyBytes = 16ULL * 1024ULL * 1024ULL;
        const bool validSrc = (srcPtr != 0ULL && size > 0ULL && inGuestRange(srcPtr, size, memSize));
        if (!validSrc) {
            if (size == 0ULL) {
                storedPtr = 0ULL;
                storedSize = 0ULL;
            }
        } else if (destructor == 0ULL && size <= kMaxCopyBytes) {
            // DISPATCH_DATA_DESTRUCTOR_DEFAULT (NULL) copies the caller's buffer.
            const uint64_t copied = allocGuestHeap(ctx, size, false);
            if (copied != 0ULL && inGuestRange(copied, size, memSize)) {
                std::memcpy(mem + copied, mem + srcPtr, static_cast<size_t>(size));
                storedPtr = copied;
            }
        }
        ctx.runtime.setObjProp(obj, "data_ptr", storedPtr);
        ctx.runtime.setObjProp(obj, "data_size", storedSize);
        ctx.runtime.setObjProp(obj, "ptr", storedPtr);
        ctx.runtime.setObjProp(obj, "len", storedSize);
        if (validSrc) {
            const uint8_t* bytes = mem + srcPtr;
            const size_t nBytes = static_cast<size_t>(size);
            std::string mtlbTag;
            if (nBytes >= 88u && std::memcmp(bytes, "MTLB", 4u) == 0) {
                gCacheMtlbHits++;
                const MetalLibrarySummary lib = inspectMetalLibraryBuffer(bytes, nBytes, "dispatch_data");
                mtlbTag = lib.valid ? formatMetalLibSummary(lib) : " [MTLB header invalid]";
            } else {
                const size_t scanCap = std::min<size_t>(nBytes, 65536u);
                for (size_t off = 0; off + 4u <= scanCap; ++off) {
                    if (bytes[off] == 'M' && std::memcmp(bytes + off, "MTLB", 4u) == 0) {
                        gCacheMtlbHits++;
                        mtlbTag = " [MTLB@" + std::to_string(off) + "]";
                        break;
                    }
                    if (bytes[off] == 'a' && off + 5u <= scanCap && std::memcmp(bytes + off, "air64", 5u) == 0) {
                        mtlbTag = " [air64@" + std::to_string(off) + "]";
                        break;
                    }
                }
            }
            const uint64_t dHash = fnv1aHashBytes(bytes, nBytes);
            const bool isNewHash = gSeenDispatchDataHashes.insert(dHash).second;
            if (isNewHash && (gDispatchDataLogs < 12u || !mtlbTag.empty()) && gDispatchDataLogs < 20u) {
                gDispatchDataLogs++;
                std::ostringstream ds;
                ds << "HLE _dispatch_data_create(src=0x" << std::hex << srcPtr
                   << " size=" << std::dec << size << "B"
                   << " h=0x" << std::hex << dHash
                   << " dtor=0x" << destructor << std::dec << ")"
                   << mtlbTag << ": " << formatBytePeek(bytes, nBytes, 32u);
                logHle(ctx, ds.str());
            }
        }
        ctx.cpu.resumeFromShim(obj);
        return true;
    }
    if (symName == "_dispatch_data_get_size") {
        uint64_t sz = 0;
        if (st.x[0] != 0) {
            if (!ctx.runtime.getObjProp(st.x[0], "data_size", sz)) {
                ctx.runtime.getObjProp(st.x[0], "len", sz);
            }
        }
        ctx.cpu.resumeFromShim(sz);
        return true;
    }
    if (symName == "_dispatch_data_create_map") {
        const uint64_t d = st.x[0];
        const uint64_t bufOut = st.x[1];
        const uint64_t szOut = st.x[2];
        uint64_t p = 0, sz = 0;
        if (d != 0) {
            if (!ctx.runtime.getObjProp(d, "data_ptr", p)) ctx.runtime.getObjProp(d, "ptr", p);
            if (!ctx.runtime.getObjProp(d, "data_size", sz)) ctx.runtime.getObjProp(d, "len", sz);
        }
        if (bufOut != 0 && inGuestRange(bufOut, 8ULL, memSize)) {
            std::memcpy(mem + bufOut, &p, 8);
        }
        if (szOut != 0 && inGuestRange(szOut, 8ULL, memSize)) {
            std::memcpy(mem + szOut, &sz, 8);
        }
        ctx.cpu.resumeFromShim(d != 0 ? d : ctx.runtime.getOrCreateSingleton("OS_dispatch_data"));
        return true;
    }
    if (symName == "_dispatch_data_create_subrange") {
        const uint64_t d = st.x[0];
        const uint64_t offset = st.x[1];
        const uint64_t reqLen = st.x[2];
        uint64_t p = 0, sz = 0;
        if (d != 0) {
            if (!ctx.runtime.getObjProp(d, "data_ptr", p)) ctx.runtime.getObjProp(d, "ptr", p);
            if (!ctx.runtime.getObjProp(d, "data_size", sz)) ctx.runtime.getObjProp(d, "len", sz);
        }
        const uint64_t obj = ctx.runtime.createObjectInstance("OS_dispatch_data", 0);
        uint64_t subPtr = 0, subLen = 0;
        if (p != 0 && offset < sz) {
            subPtr = p + offset;
            subLen = std::min(reqLen, sz - offset);
        }
        ctx.runtime.setObjProp(obj, "data_ptr", subPtr);
        ctx.runtime.setObjProp(obj, "data_size", subLen);
        ctx.runtime.setObjProp(obj, "ptr", subPtr);
        ctx.runtime.setObjProp(obj, "len", subLen);
        ctx.cpu.resumeFromShim(obj);
        return true;
    }
    if (symName == "_dispatch_data_create_concat") {
        const uint64_t d1 = st.x[0];
        const uint64_t d2 = st.x[1];
        uint64_t p1 = 0, s1 = 0, p2 = 0, s2 = 0;
        if (d1 != 0) {
            if (!ctx.runtime.getObjProp(d1, "data_ptr", p1)) ctx.runtime.getObjProp(d1, "ptr", p1);
            if (!ctx.runtime.getObjProp(d1, "data_size", s1)) ctx.runtime.getObjProp(d1, "len", s1);
        }
        if (d2 != 0) {
            if (!ctx.runtime.getObjProp(d2, "data_ptr", p2)) ctx.runtime.getObjProp(d2, "ptr", p2);
            if (!ctx.runtime.getObjProp(d2, "data_size", s2)) ctx.runtime.getObjProp(d2, "len", s2);
        }
        if (s1 == 0ULL) { ctx.cpu.resumeFromShim(d2 != 0 ? d2 : ctx.runtime.getOrCreateSingleton("OS_dispatch_data")); return true; }
        if (s2 == 0ULL) { ctx.cpu.resumeFromShim(d1 != 0 ? d1 : ctx.runtime.getOrCreateSingleton("OS_dispatch_data")); return true; }
        constexpr uint64_t kMaxConcatBytes = 16ULL * 1024ULL * 1024ULL;
        const uint64_t obj = ctx.runtime.createObjectInstance("OS_dispatch_data", 0);
        uint64_t outPtr = 0, outSize = 0;
        if (s1 <= kMaxConcatBytes && s2 <= kMaxConcatBytes - s1 &&
            inGuestRange(p1, s1, memSize) && inGuestRange(p2, s2, memSize)) {
            const uint64_t total = s1 + s2;
            const uint64_t dst = allocGuestHeap(ctx, total, false);
            if (dst != 0ULL && inGuestRange(dst, total, memSize)) {
                std::memcpy(mem + dst, mem + p1, static_cast<size_t>(s1));
                std::memcpy(mem + dst + s1, mem + p2, static_cast<size_t>(s2));
                outPtr = dst;
                outSize = total;
            }
        }
        ctx.runtime.setObjProp(obj, "data_ptr", outPtr);
        ctx.runtime.setObjProp(obj, "data_size", outSize);
        ctx.runtime.setObjProp(obj, "ptr", outPtr);
        ctx.runtime.setObjProp(obj, "len", outSize);
        ctx.cpu.resumeFromShim(obj);
        return true;
    }
    if (symName == "_dispatch_data_apply") {
        const uint64_t d = st.x[0];
        const uint64_t blk = st.x[1];
        uint64_t p = 0, sz = 0;
        if (d != 0) {
            if (!ctx.runtime.getObjProp(d, "data_ptr", p)) ctx.runtime.getObjProp(d, "ptr", p);
            if (!ctx.runtime.getObjProp(d, "data_size", sz)) ctx.runtime.getObjProp(d, "len", sz);
        }
        if (sz > 0ULL && p != 0ULL && blk >= 0x1000ULL && (blk & (1ULL << 63)) == 0ULL &&
            inGuestRange(blk, 32ULL, memSize) && ctx.callReturnStack.size() < 24) {
            uint64_t invokePtr = 0;
            std::memcpy(&invokePtr, mem + blk + 16ULL, 8);
            if (invokePtr >= 0x1000ULL && (invokePtr & 3ULL) == 0ULL &&
                (invokePtr & (1ULL << 63)) == 0ULL && inGuestRange(invokePtr, 4ULL, memSize)) {
                if (st.x[30] != 0) ctx.callReturnStack.push_back(st.x[30]);
                // bool (^applier)(dispatch_data_t region, size_t offset, const void *buffer, size_t size)
                Arm64CpuState next = ctx.cpu.state();
                next.x[4] = sz;
                ctx.cpu.restoreState(next);
                ctx.cpu.enterMethod(invokePtr, blk, d, 0ULL, p);
                return true;
            }
        }
        ctx.cpu.resumeFromShim(1ULL);
        return true;
    }
    if (symName == "_dispatch_semaphore_create") {
        const uint64_t sem = ctx.runtime.createObjectInstance("OS_dispatch_semaphore", 0);
        ctx.runtime.setObjProp(sem, "count", st.x[0]);
        ctx.cpu.resumeFromShim(sem);
        return true;
    }
    if (symName == "_dispatch_semaphore_signal") {
        uint64_t cnt = 0;
        ctx.runtime.getObjProp(st.x[0], "count", cnt);
        ctx.runtime.setObjProp(st.x[0], "count", cnt + 1ULL);
        ctx.cpu.resumeFromShim(0);
        return true;
    }
    if (symName == "_dispatch_semaphore_wait") {
        uint64_t cnt = 0;
        ctx.runtime.getObjProp(st.x[0], "count", cnt);
        if (cnt > 0) {
            ctx.runtime.setObjProp(st.x[0], "count", cnt - 1ULL);
            ctx.cpu.resumeFromShim(0);
        } else {
            ctx.coopYieldRequested = true;
            ctx.cpu.resumeFromShim(1); // non-blocking honest timeout
        }
        return true;
    }
    if (symName == "_pthread_cond_signal" || symName == "_pthread_cond_broadcast") {
        const bool isBcast = (symName == "_pthread_cond_broadcast");
        if (isBcast) {
            ctx.condBroadcastCount++;
            ctx.coopSignalBroadcast = true;
        } else {
            ctx.condSignalCount++;
            ctx.coopSignalBroadcast = false;
        }
        ctx.coopSignalCondAddr = st.x[0];
        if (st.x[0] == ctx.lastMainTimedWaitCond || ctx.lastMainTimedWaitCond == 0) {
            ctx.mainTimedWaitNoSigStreak = 0;
        }
        if (ctx.currentInitIdx < 0 && ctx.condSyncLog.size() < 24u) {
            std::ostringstream cs;
            cs << "tid=0x" << std::hex << ctx.currentMachThreadId
               << (isBcast ? " BCAST" : " SIG")
               << " cond=0x" << st.x[0]
               << " lr=0x" << st.x[30];
            ctx.condSyncLog.push_back(cs.str());
        }
        ctx.cpu.resumeFromShim(0);
        return true;
    }
    if (symName == "_dispatch_group_enter" || symName == "_dispatch_group_leave" ||
        symName == "_dispatch_release" || symName == "_dispatch_retain" ||
        symName == "_pthread_cond_init" || symName == "_pthread_cond_destroy" ||
        symName == "_pthread_rwlock_init" || symName == "_pthread_rwlock_rdlock" ||
        symName == "_pthread_rwlock_wrlock" || symName == "_pthread_rwlock_unlock" ||
        symName == "_pthread_rwlock_destroy" || symName == "_CFRelease") {
        ctx.cpu.resumeFromShim(0);
        return true;
    }
    if (symName == "_CFRetain" || symName == "_CFAutorelease") {
        ctx.cpu.resumeFromShim(st.x[0]);
        return true;
    }
    if (symName == "_CFGetTypeID") {
        ctx.cpu.resumeFromShim(0);
        return true;
    }
    // === Apple libSystem Math Stret & libm Helpers (HFA/FP return in S0/D0) ===
    auto getF32Arg = [&](uint32_t idx) -> float {
        const uint32_t bits = static_cast<uint32_t>(st.v[idx].lo & 0xFFFFFFFFULL);
        float v = 0.0f;
        std::memcpy(&v, &bits, sizeof(v));
        return v;
    };
    auto retF32Pair = [&](float v0, float v1, bool setSecond) {
        uint32_t b0 = 0, b1 = 0;
        std::memcpy(&b0, &v0, sizeof(b0));
        if (setSecond) std::memcpy(&b1, &v1, sizeof(b1));
        double d0 = 0.0, d1 = 0.0;
        const uint64_t r0 = static_cast<uint64_t>(b0);
        const uint64_t r1 = static_cast<uint64_t>(b1);
        std::memcpy(&d0, &r0, sizeof(d0));
        if (setSecond) std::memcpy(&d1, &r1, sizeof(d1));
        ctx.cpu.resumeFromShim(0);
        ctx.cpu.setDoubleReg(0, d0);
        if (setSecond) ctx.cpu.setDoubleReg(1, d1);
    };
    if (symName == "___sincosf_stret") {
        const float x = getF32Arg(0);
        retF32Pair(std::sin(x), std::cos(x), true);
        return true;
    }
    if (symName == "___sincos_stret") {
        const double x = ctx.cpu.getDoubleReg(0);
        ctx.cpu.resumeFromShim(0);
        ctx.cpu.setDoubleReg(0, std::sin(x));
        ctx.cpu.setDoubleReg(1, std::cos(x));
        return true;
    }
    // 2-arg float math (fixes VCAUDIO3 trap at _atan2f)
    if (symName == "_atan2f")    { retF32Pair(std::atan2(getF32Arg(0), getF32Arg(1)), 0.0f, false); return true; }
    if (symName == "_powf")      { retF32Pair(std::pow(getF32Arg(0), getF32Arg(1)), 0.0f, false); return true; }
    if (symName == "_fmodf")     { retF32Pair(std::fmod(getF32Arg(0), getF32Arg(1)), 0.0f, false); return true; }
    if (symName == "_hypotf")    { retF32Pair(std::hypot(getF32Arg(0), getF32Arg(1)), 0.0f, false); return true; }
    if (symName == "_copysignf") { retF32Pair(std::copysign(getF32Arg(0), getF32Arg(1)), 0.0f, false); return true; }
    if (symName == "_ldexpf")    { retF32Pair(std::ldexp(getF32Arg(0), static_cast<int>(st.x[0])), 0.0f, false); return true; }
    // 1-arg float math
    if (symName == "_sinf")      { retF32Pair(std::sin(getF32Arg(0)), 0.0f, false); return true; }
    if (symName == "_cosf")      { retF32Pair(std::cos(getF32Arg(0)), 0.0f, false); return true; }
    if (symName == "_tanf")      { retF32Pair(std::tan(getF32Arg(0)), 0.0f, false); return true; }
    if (symName == "_asinf")     { retF32Pair(std::asin(getF32Arg(0)), 0.0f, false); return true; }
    if (symName == "_acosf")     { retF32Pair(std::acos(getF32Arg(0)), 0.0f, false); return true; }
    if (symName == "_atanf")     { retF32Pair(std::atan(getF32Arg(0)), 0.0f, false); return true; }
    if (symName == "_sinhf")     { retF32Pair(std::sinh(getF32Arg(0)), 0.0f, false); return true; }
    if (symName == "_coshf")     { retF32Pair(std::cosh(getF32Arg(0)), 0.0f, false); return true; }
    if (symName == "_tanhf")     { retF32Pair(std::tanh(getF32Arg(0)), 0.0f, false); return true; }
    if (symName == "_sqrtf")     { retF32Pair(std::sqrt(getF32Arg(0)), 0.0f, false); return true; }
    if (symName == "_cbrtf")     { retF32Pair(std::cbrt(getF32Arg(0)), 0.0f, false); return true; }
    if (symName == "_expf")      { retF32Pair(std::exp(getF32Arg(0)), 0.0f, false); return true; }
    if (symName == "_exp2f")     { retF32Pair(std::exp2(getF32Arg(0)), 0.0f, false); return true; }
    if (symName == "_logf")      { retF32Pair(std::log(getF32Arg(0)), 0.0f, false); return true; }
    if (symName == "_log2f")     { retF32Pair(std::log2(getF32Arg(0)), 0.0f, false); return true; }
    if (symName == "_log10f")    { retF32Pair(std::log10(getF32Arg(0)), 0.0f, false); return true; }
    if (symName == "_floorf")    { retF32Pair(std::floor(getF32Arg(0)), 0.0f, false); return true; }
    if (symName == "_ceilf")     { retF32Pair(std::ceil(getF32Arg(0)), 0.0f, false); return true; }
    if (symName == "_roundf")    { retF32Pair(std::round(getF32Arg(0)), 0.0f, false); return true; }
    if (symName == "_truncf")    { retF32Pair(std::trunc(getF32Arg(0)), 0.0f, false); return true; }
    if (symName == "_fabsf")     { retF32Pair(std::fabs(getF32Arg(0)), 0.0f, false); return true; }
    // 2-arg double math
    if (symName == "_atan2")     { setDoubleRet(ctx, std::atan2(ctx.cpu.getDoubleReg(0), ctx.cpu.getDoubleReg(1))); return true; }
    if (symName == "_pow")       { setDoubleRet(ctx, std::pow(ctx.cpu.getDoubleReg(0), ctx.cpu.getDoubleReg(1))); return true; }
    if (symName == "_fmod")      { setDoubleRet(ctx, std::fmod(ctx.cpu.getDoubleReg(0), ctx.cpu.getDoubleReg(1))); return true; }
    if (symName == "_hypot")     { setDoubleRet(ctx, std::hypot(ctx.cpu.getDoubleReg(0), ctx.cpu.getDoubleReg(1))); return true; }
    if (symName == "_copysign")  { setDoubleRet(ctx, std::copysign(ctx.cpu.getDoubleReg(0), ctx.cpu.getDoubleReg(1))); return true; }
    if (symName == "_ldexp")     { setDoubleRet(ctx, std::ldexp(ctx.cpu.getDoubleReg(0), static_cast<int>(st.x[0]))); return true; }
    // 1-arg double math
    if (symName == "_sin")       { setDoubleRet(ctx, std::sin(ctx.cpu.getDoubleReg(0))); return true; }
    if (symName == "_cos")       { setDoubleRet(ctx, std::cos(ctx.cpu.getDoubleReg(0))); return true; }
    if (symName == "_tan")       { setDoubleRet(ctx, std::tan(ctx.cpu.getDoubleReg(0))); return true; }
    if (symName == "_asin")      { setDoubleRet(ctx, std::asin(ctx.cpu.getDoubleReg(0))); return true; }
    if (symName == "_acos")      { setDoubleRet(ctx, std::acos(ctx.cpu.getDoubleReg(0))); return true; }
    if (symName == "_atan")      { setDoubleRet(ctx, std::atan(ctx.cpu.getDoubleReg(0))); return true; }
    if (symName == "_sinh")      { setDoubleRet(ctx, std::sinh(ctx.cpu.getDoubleReg(0))); return true; }
    if (symName == "_cosh")      { setDoubleRet(ctx, std::cosh(ctx.cpu.getDoubleReg(0))); return true; }
    if (symName == "_tanh")      { setDoubleRet(ctx, std::tanh(ctx.cpu.getDoubleReg(0))); return true; }
    if (symName == "_sqrt")      { setDoubleRet(ctx, std::sqrt(ctx.cpu.getDoubleReg(0))); return true; }
    if (symName == "_cbrt")      { setDoubleRet(ctx, std::cbrt(ctx.cpu.getDoubleReg(0))); return true; }
    if (symName == "_exp")       { setDoubleRet(ctx, std::exp(ctx.cpu.getDoubleReg(0))); return true; }
    if (symName == "_exp2")      { setDoubleRet(ctx, std::exp2(ctx.cpu.getDoubleReg(0))); return true; }
    if (symName == "_log")       { setDoubleRet(ctx, std::log(ctx.cpu.getDoubleReg(0))); return true; }
    if (symName == "_log2")      { setDoubleRet(ctx, std::log2(ctx.cpu.getDoubleReg(0))); return true; }
    if (symName == "_log10")     { setDoubleRet(ctx, std::log10(ctx.cpu.getDoubleReg(0))); return true; }
    if (symName == "_floor")     { setDoubleRet(ctx, std::floor(ctx.cpu.getDoubleReg(0))); return true; }
    if (symName == "_ceil")      { setDoubleRet(ctx, std::ceil(ctx.cpu.getDoubleReg(0))); return true; }
    if (symName == "_round")     { setDoubleRet(ctx, std::round(ctx.cpu.getDoubleReg(0))); return true; }
    if (symName == "_trunc")     { setDoubleRet(ctx, std::trunc(ctx.cpu.getDoubleReg(0))); return true; }
    if (symName == "_fabs")      { setDoubleRet(ctx, std::fabs(ctx.cpu.getDoubleReg(0))); return true; }

    // === Signals (SIGPIPE etc. — first real call inside NBA 2K26 vcmainLoop!) ===
    if (symName == "_signal") {
        const int sig = static_cast<int>(st.x[0]);
        const uint64_t handler = st.x[1];
        logHle(ctx, "HLE _signal(sig=" + std::to_string(sig) +
               ", handler=" + (handler == 1 ? "SIG_IGN" : (handler == 0 ? "SIG_DFL" : "fn")) + ") -> SIG_DFL");
        ctx.cpu.resumeFromShim(0);
        return true;
    }
    if (symName == "_sigaction" || symName == "_sigemptyset" || symName == "_sigfillset" ||
        symName == "_sigaddset" || symName == "_sigdelset" || symName == "_sigismember" ||
        symName == "_sigprocmask" || symName == "_sigaltstack" || symName == "_pthread_sigmask" ||
        symName == "_raise") {
        ctx.cpu.resumeFromShim(0);
        return true;
    }

    // === Errno & Process / Hardware Identity ===
    if (symName == "___error") {
        uint64_t slot = 0;
        const uint64_t app = ctx.runtime.getOrCreateSingleton("LOKO2K_Errno");
        if (!ctx.runtime.getObjProp(app, "addr", slot) || slot == 0) {
            slot = allocGuestHeap(ctx, 16, true);
            ctx.runtime.setObjProp(app, "addr", slot);
        }
        ctx.cpu.resumeFromShim(slot);
        return true;
    }
    if (symName == "_getpid") { ctx.cpu.resumeFromShim(static_cast<uint64_t>(getpid())); return true; }
    if (symName == "_getppid") { ctx.cpu.resumeFromShim(static_cast<uint64_t>(getppid())); return true; }
    if (symName == "_getuid" || symName == "_geteuid") { ctx.cpu.resumeFromShim(501ULL); return true; }
    if (symName == "_getgid" || symName == "_getegid") { ctx.cpu.resumeFromShim(501ULL); return true; }
    if (symName == "_isatty") { ctx.cpu.resumeFromShim(0); return true; }
    if (symName == "_setlocale") {
        const uint64_t outStr = allocGuestCStr(ctx, "C");
        ctx.cpu.resumeFromShim(outStr);
        return true;
    }
    if (symName == "_setenv" || symName == "_unsetenv" || symName == "_putenv" ||
        symName == "_getrlimit" || symName == "_setrlimit") {
        ctx.cpu.resumeFromShim(0);
        return true;
    }
    if (symName == "_arc4random" || symName == "_random" || symName == "_rand") {
        static uint64_t rng = 0x9E3779B97F4A7C15ULL;
        rng ^= rng >> 12; rng ^= rng << 25; rng ^= rng >> 27;
        const uint32_t v = static_cast<uint32_t>((rng * 2685821657736338717ULL) >> 32);
        ctx.cpu.resumeFromShim(symName == "_rand" ? (v & 0x7FFFFFFFU) : v);
        return true;
    }
    if (symName == "_arc4random_uniform") {
        const uint32_t upper = static_cast<uint32_t>(st.x[0]);
        if (upper <= 1) { ctx.cpu.resumeFromShim(0); return true; }
        static uint64_t rng = 0xD1B54A32D192ED03ULL;
        rng ^= rng >> 12; rng ^= rng << 25; rng ^= rng >> 27;
        ctx.cpu.resumeFromShim(static_cast<uint32_t>((rng * 2685821657736338717ULL) >> 32) % upper);
        return true;
    }
    if (symName == "_arc4random_buf") {
        const uint64_t buf = st.x[0];
        const size_t n = static_cast<size_t>(std::min<uint64_t>(st.x[1], 65536ULL));
        if (buf != 0 && buf + n <= memSize) {
            static uint64_t rng = 0xA0761D6478BD642FULL;
            for (size_t i = 0; i < n; ++i) {
                rng ^= rng >> 12; rng ^= rng << 25; rng ^= rng >> 27;
                mem[buf + i] = static_cast<uint8_t>((rng * 2685821657736338717ULL) >> 56);
            }
        }
        ctx.cpu.resumeFromShim(0);
        return true;
    }
    if (symName == "_srand" || symName == "_srandom") { ctx.cpu.resumeFromShim(0); return true; }
    if (symName == "_sleep" || symName == "_nanosleep") { ctx.coopYieldRequested = true; ctx.cpu.resumeFromShim(0); return true; }
    if (symName == "_mach_continuous_time") {
        struct timespec ts{};
        clock_gettime(CLOCK_MONOTONIC, &ts);
        const uint64_t ns = static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
        ctx.cpu.resumeFromShim(ns);
        return true;
    }
    if (symName == "_mach_task_self" || symName == "_mach_host_self") {
        ctx.cpu.resumeFromShim(0x101ULL);
        return true;
    }
    if (symName == "_sysctl") {
        const uint64_t mibPtr = st.x[0];
        const uint32_t namelen = static_cast<uint32_t>(st.x[1]);
        const uint64_t oldp = st.x[2];
        const uint64_t oldlenp = st.x[3];
        if (mibPtr != 0 && namelen >= 2 && mibPtr + 8 <= memSize) {
            int32_t mib0 = 0, mib1 = 0;
            std::memcpy(&mib0, mem + mibPtr, 4);
            std::memcpy(&mib1, mem + mibPtr + 4, 4);
            // CTL_HW=6, HW_NCPU=3, HW_MEMSIZE=24, HW_PAGESIZE=7
            if (mib0 == 6 && oldlenp != 0 && oldlenp + 8 <= memSize) {
                if (mib1 == 3 || mib1 == 25) {
                    long c = sysconf(_SC_NPROCESSORS_ONLN);
                    int32_t cores = static_cast<int32_t>(c > 0 ? c : 4);
                    uint64_t sz = 4;
                    if (oldp != 0 && oldp + 4 <= memSize) std::memcpy(mem + oldp, &cores, 4);
                    std::memcpy(mem + oldlenp, &sz, 8);
                    ctx.cpu.resumeFromShim(0);
                    return true;
                }
                if (mib1 == 24) {
                    const uint64_t memBytes = static_cast<uint64_t>(sysconf(_SC_PHYS_PAGES)) *
                                              static_cast<uint64_t>(sysconf(_SC_PAGESIZE));
                    uint64_t sz = 8;
                    if (oldp != 0 && oldp + 8 <= memSize) std::memcpy(mem + oldp, &memBytes, 8);
                    std::memcpy(mem + oldlenp, &sz, 8);
                    ctx.cpu.resumeFromShim(0);
                    return true;
                }
            }
        }
        ctx.cpu.resumeFromShim(static_cast<uint64_t>(-1));
        return true;
    }

    // === Memory & C++ Operators ===
    if (symName == "_posix_memalign") {
        const uint64_t outPtr = st.x[0];
        const uint64_t rawAlign = st.x[1];
        const uint64_t sz = st.x[2];
        if (rawAlign < 8ULL || (rawAlign & (rawAlign - 1ULL)) != 0 || rawAlign > 0x10000ULL) {
            ctx.cpu.resumeFromShim(static_cast<uint64_t>(EINVAL));
            return true;
        }
        const uint64_t p = allocGuestHeap(ctx, sz, false, std::max<uint64_t>(16ULL, rawAlign));
        if (p != 0 && inGuestRange(outPtr, 8, memSize)) {
            std::memcpy(mem + outPtr, &p, 8);
        }
        ctx.cpu.resumeFromShim(p != 0 ? 0ULL : static_cast<uint64_t>(ENOMEM));
        return true;
    }
    if (symName == "_aligned_alloc") {
        const uint64_t rawAlign = st.x[0];
        const uint64_t align = (rawAlign >= 16ULL && rawAlign <= 0x10000ULL && (rawAlign & (rawAlign - 1ULL)) == 0) ? rawAlign : 16ULL;
        const uint64_t p = allocGuestHeap(ctx, st.x[1], false, align);
        ctx.cpu.resumeFromShim(p);
        return true;
    }
    if (symName == "__Znwm" || symName == "__Znam" ||
        symName == "__ZnwmRKSt9nothrow_t" || symName == "__ZnamRKSt9nothrow_t") {
        const uint64_t p = allocGuestHeap(ctx, st.x[0] == 0 ? 16ULL : st.x[0], true);
        ctx.cpu.resumeFromShim(p);
        return true;
    }
    if (symName == "__ZdlPv" || symName == "__ZdaPv" ||
        symName == "__ZdlPvm" || symName == "__ZdaPvm") {
        if (st.x[0] != 0 && freeGuestHeap(ctx, st.x[0])) {
            ctx.operatorDeleteFreeCount++;
        }
        ctx.cpu.resumeFromShim(0);
        return true;
    }
    if (symName == "_memset_pattern4" || symName == "_memset_pattern8" || symName == "_memset_pattern16") {
        const uint64_t dst = st.x[0];
        const uint64_t pat = st.x[1];
        const uint64_t len = st.x[2];
        const size_t patLen = (symName == "_memset_pattern4") ? 4 : (symName == "_memset_pattern8" ? 8 : 16);
        if (len <= 0x04000000ULL && inGuestRange(dst, len, memSize) && inGuestRange(pat, patLen, memSize)) {
            for (size_t i = 0; i < static_cast<size_t>(len); ++i) mem[dst + i] = mem[pat + (i % patLen)];
        }
        ctx.cpu.resumeFromShim(0);
        return true;
    }

    // === Strings & Numeric Parsing ===
    if (symName == "_strnlen") {
        const uint64_t p = st.x[0];
        const size_t maxN = static_cast<size_t>(st.x[1]);
        if (p == 0 || p >= memSize) { ctx.cpu.resumeFromShim(0); return true; }
        const size_t cap = std::min<size_t>(maxN, memSize - static_cast<size_t>(p));
        ctx.cpu.resumeFromShim(strnlen(reinterpret_cast<const char*>(mem + p), cap));
        return true;
    }
    if (symName == "_strchr") {
        const uint64_t p = st.x[0];
        const char ch = static_cast<char>(st.x[1] & 0xFFU);
        if (p != 0 && p < memSize) {
            const size_t avail = memSize - static_cast<size_t>(p);
            const char* s = reinterpret_cast<const char*>(mem + p);
            const size_t len = strnlen(s, std::min<size_t>(avail, 65536u));
            for (size_t i = 0; i <= len; ++i) {
                if (s[i] == ch) { ctx.cpu.resumeFromShim(p + i); return true; }
            }
        }
        ctx.cpu.resumeFromShim(0);
        return true;
    }
    if (symName == "_strstr") {
        const std::string hay = readGuestCStr(mem, memSize, st.x[0], 65536u);
        const std::string ndl = readGuestCStr(mem, memSize, st.x[1], 1024u);
        if (ndl.empty()) { ctx.cpu.resumeFromShim(st.x[0]); return true; }
        const size_t pos = hay.find(ndl);
        ctx.cpu.resumeFromShim(pos == std::string::npos ? 0ULL : (st.x[0] + pos));
        return true;
    }
    if (symName == "_strdup") {
        const std::string s = readGuestCStr(mem, memSize, st.x[0], 65536u);
        const uint64_t p = allocGuestHeap(ctx, s.size() + 1, false);
        if (p != 0) std::memcpy(mem + p, s.c_str(), s.size() + 1);
        ctx.cpu.resumeFromShim(p);
        return true;
    }
    if (symName == "_strlcpy") {
        const uint64_t dst = st.x[0];
        const uint64_t dstSize = st.x[2];
        const std::string src = readGuestCStr(mem, memSize, st.x[1], 65536u);
        if (dst != 0 && dstSize > 0 && dst < memSize) {
            const size_t maxWrite = std::min<size_t>(static_cast<size_t>(dstSize - 1), memSize - static_cast<size_t>(dst) - 1);
            const size_t n = std::min<size_t>(src.size(), maxWrite);
            std::memcpy(mem + dst, src.data(), n);
            mem[dst + n] = 0;
        }
        ctx.cpu.resumeFromShim(src.size());
        return true;
    }
    if (symName == "_strlcat" || symName == "_strcat" || symName == "_strncat") {
        const uint64_t dst = st.x[0];
        const std::string src = readGuestCStr(mem, memSize, st.x[1], 65536u);
        if (dst != 0 && dst < memSize) {
            const size_t avail = memSize - static_cast<size_t>(dst);
            const size_t dlen = strnlen(reinterpret_cast<const char*>(mem + dst), std::min<size_t>(avail, 65536u));
            const size_t cap = (symName == "_strlcat") ? static_cast<size_t>(st.x[2]) : avail;
            const size_t limit = (symName == "_strncat") ? static_cast<size_t>(st.x[2]) : src.size();
            if (dlen + 1 < cap && dst + dlen + 1 <= memSize) {
                const size_t n = std::min<size_t>({src.size(), limit, cap - dlen - 1, avail - dlen - 1});
                std::memcpy(mem + dst + dlen, src.data(), n);
                mem[dst + dlen + n] = 0;
            }
            ctx.cpu.resumeFromShim(symName == "_strlcat" ? (dlen + src.size()) : dst);
            return true;
        }
        ctx.cpu.resumeFromShim(symName == "_strlcat" ? src.size() : dst);
        return true;
    }
    if (symName == "_strcmp" || symName == "_strncmp") {
        const size_t n = (symName == "_strncmp") ? static_cast<size_t>(st.x[2]) : 65536u;
        const std::string a = readGuestCStr(mem, memSize, st.x[0], 65536u);
        const std::string b = readGuestCStr(mem, memSize, st.x[1], 65536u);
        const int r = (symName == "_strncmp") ? strncmp(a.c_str(), b.c_str(), n) : strcmp(a.c_str(), b.c_str());
        ctx.cpu.resumeFromShim(static_cast<uint64_t>(static_cast<int64_t>(r)));
        return true;
    }
    if (symName == "_atoll" || symName == "_strtoll") {
        const std::string s = readGuestCStr(mem, memSize, st.x[0], 128);
        const int base = (symName == "_strtoll") ? static_cast<int>(st.x[2]) : 10;
        char* endp = nullptr;
        const long long v = std::strtoll(s.c_str(), &endp, base);
        if (symName == "_strtoll" && inGuestRange(st.x[1], 8, memSize)) {
            const uint64_t adv = endp ? static_cast<uint64_t>(endp - s.c_str()) : 0ULL;
            const uint64_t outEnd = st.x[0] + adv;
            std::memcpy(mem + st.x[1], &outEnd, 8);
        }
        ctx.cpu.resumeFromShim(static_cast<uint64_t>(v));
        return true;
    }
    if (symName == "_strtoull") {
        const std::string s = readGuestCStr(mem, memSize, st.x[0], 128);
        const int base = static_cast<int>(st.x[2]);
        char* endp = nullptr;
        const unsigned long long v = std::strtoull(s.c_str(), &endp, base);
        if (inGuestRange(st.x[1], 8, memSize)) {
            const uint64_t adv = endp ? static_cast<uint64_t>(endp - s.c_str()) : 0ULL;
            const uint64_t outEnd = st.x[0] + adv;
            std::memcpy(mem + st.x[1], &outEnd, 8);
        }
        ctx.cpu.resumeFromShim(static_cast<uint64_t>(v));
        return true;
    }
    if (symName == "_atof" || symName == "_strtod" || symName == "_strtof") {
        const std::string s = readGuestCStr(mem, memSize, st.x[0], 128);
        const double v = std::strtod(s.c_str(), nullptr);
        if (symName == "_strtof") {
            setFloatRet(ctx, static_cast<float>(v));
        } else {
            setDoubleRet(ctx, v);
        }
        return true;
    }

    // === POSIX / Darwin Threads & Locks ===
    if (symName == "_pthread_self") {
        if (ctx.currentPthreadHandle != 0) {
            ctx.cpu.resumeFromShim(ctx.currentPthreadHandle);
            return true;
        }
        if (ctx.cachedMainThread == 0) {
            ctx.cachedMainThread = ctx.runtime.getOrCreateSingleton("NSThread");
        }
        ctx.cpu.resumeFromShim(ctx.cachedMainThread);
        return true;
    }
    if (symName == "_pthread_equal") {
        ctx.cpu.resumeFromShim(st.x[0] == st.x[1] ? 1ULL : 0ULL);
        return true;
    }
    if (symName == "_pthread_main_np") {
        ctx.cpu.resumeFromShim(ctx.currentMachThreadId == 0x102ULL ? 1ULL : 0ULL);
        return true;
    }
    if (symName == "_pthread_once") {
        const uint64_t oncePtr = st.x[0];
        const uint64_t initFn = st.x[1];
        if (oncePtr != 0 && oncePtr + 8 <= memSize) {
            uint64_t flag = 0;
            std::memcpy(&flag, mem + oncePtr, 8);
            constexpr uint64_t kOnceDone = 0x4C4F4B4F32303236ULL;
            if (flag == kOnceDone) {
                ctx.cpu.resumeFromShim(0);
                return true;
            }
            std::memcpy(mem + oncePtr, &kOnceDone, 8);
            if (initFn != 0 && (initFn & (1ULL << 63)) == 0 && initFn + 4 <= memSize &&
                ctx.callReturnStack.size() < 24) {
                if (st.x[30] != 0) ctx.callReturnStack.push_back(st.x[30]);
                ctx.cpu.enterMethod(initFn, 0, 0, 0, 0);
                return true;
            }
        }
        ctx.cpu.resumeFromShim(0);
        return true;
    }
    if (symName == "_pthread_mutex_trylock") {
        const uint64_t mtx = st.x[0];
        if (mtx != 0) {
            auto& ms = ctx.coopMutexes[mtx];
            if (ms.ownerTid == 0 || ms.ownerTid == ctx.currentMachThreadId) {
                ms.ownerTid = ctx.currentMachThreadId;
                ms.depth++;
                ctx.currentHeldMutexCount++;
                recordMtx3bEvent("TRYLOCK", mtx, ms.ownerTid, ms.depth);
                ctx.cpu.resumeFromShim(0);
                return true;
            }
            recordMtx3bEvent("TRYLOCK_BUSY", mtx, ms.ownerTid, ms.depth);
            ctx.cpu.resumeFromShim(16ULL); // EBUSY
            return true;
        }
        ctx.cpu.resumeFromShim(0);
        return true;
    }
    if (symName == "_pthread_cond_wait" || symName == "_pthread_cond_timedwait") {
        const uint64_t cond = st.x[0];
        const uint64_t mtx = st.x[1];
        const bool isTimed = (symName == "_pthread_cond_timedwait");
        if (ctx.currentInitIdx < 0 && ctx.condSyncLog.size() < 24u) {
            uint64_t ownerTid = 0;
            uint32_t depth = 0;
            if (mtx != 0) {
                auto itOwner = ctx.coopMutexes.find(mtx);
                if (itOwner != ctx.coopMutexes.end()) {
                    ownerTid = itOwner->second.ownerTid;
                    depth = itOwner->second.depth;
                }
            }
            std::ostringstream cs;
            cs << "tid=0x" << std::hex << ctx.currentMachThreadId
               << (isTimed ? " TWAIT" : " WAIT")
               << " cond=0x" << cond
               << " mtx=0x" << mtx
               << " owner=0x" << ownerTid
               << std::dec << " d=" << depth
               << " held=" << ctx.currentHeldMutexCount
               << std::hex << " lr=0x" << st.x[30];
            ctx.condSyncLog.push_back(cs.str());
        }
        if (ctx.currentMachThreadId != 0x102ULL) {
            // Release associated mutex while parked so main/other workers can signal.
            if (mtx != 0) {
                auto it = ctx.coopMutexes.find(mtx);
                if (it != ctx.coopMutexes.end() &&
                    it->second.ownerTid == ctx.currentMachThreadId &&
                    it->second.depth > 0) {
                    if (ctx.currentHeldMutexCount >= it->second.depth) {
                        ctx.currentHeldMutexCount -= it->second.depth;
                    } else {
                        ctx.currentHeldMutexCount = 0;
                    }
                    it->second.depth = 0;
                    it->second.ownerTid = 0;
                    ctx.coopWakeMutexAddr = mtx;
                    ctx.coopCondRelockMutexAddr = mtx;
                }
            }
            ctx.coopWaitCondAddr = (cond != 0) ? cond : 1ULL;
            ctx.coopWaitIsTimed = isTimed;
            ctx.coopYieldRequested = true;
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        // Main thread: release associated mutex while yielding (POSIX semantics) so workers
        // waiting on mtx (e.g., VCAUDIO3) are never deadlocked, then relock on resume.
        if (mtx != 0) {
            auto it = ctx.coopMutexes.find(mtx);
            if (it != ctx.coopMutexes.end() &&
                it->second.ownerTid == ctx.currentMachThreadId &&
                it->second.depth > 0) {
                if (ctx.currentHeldMutexCount >= it->second.depth) {
                    ctx.currentHeldMutexCount -= it->second.depth;
                } else {
                    ctx.currentHeldMutexCount = 0;
                }
                it->second.depth = 0;
                it->second.ownerTid = 0;
                ctx.coopWakeMutexAddr = mtx;
                ctx.coopCondRelockMutexAddr = mtx;
            }
        }
        ctx.mainCondWaitCount++;
        ctx.lastMainCondAddr = cond;
        ctx.lastMainCondMutexAddr = mtx;
        uint64_t retCode = 0ULL;
        if (isTimed) {
            ctx.mainCondTimedWaitCount++;
            if (cond != ctx.lastMainTimedWaitCond) {
                ctx.lastMainTimedWaitCond = cond;
                ctx.mainTimedWaitNoSigStreak = 0;
            }
            ctx.mainTimedWaitNoSigStreak++;
            bool expired = false;
            int64_t dtMs = -999999;
            if (inGuestRange(st.x[2], 16ULL, memSize)) {
                int64_t absSec = 0;
                int64_t absNsec = 0;
                std::memcpy(&absSec, mem + st.x[2], 8);
                std::memcpy(&absNsec, mem + st.x[2] + 8, 8);
                struct timespec nowTs{};
                ::clock_gettime(CLOCK_REALTIME, &nowTs);
                const int64_t dSec = absSec - static_cast<int64_t>(nowTs.tv_sec);
                const int64_t dNsec = absNsec - static_cast<int64_t>(nowTs.tv_nsec);
                if (dSec < -1000000LL) {
                    dtMs = -1000000000LL;
                } else if (dSec > 1000000LL) {
                    dtMs = 1000000000LL;
                } else {
                    dtMs = dSec * 1000LL + (dNsec / 1000000LL);
                }
                if (absSec < static_cast<int64_t>(nowTs.tv_sec) ||
                    (absSec == static_cast<int64_t>(nowTs.tv_sec) &&
                     absNsec <= static_cast<int64_t>(nowTs.tv_nsec))) {
                    expired = true;
                }
            } else {
                expired = true;
            }
            if (expired || ctx.mainTimedWaitNoSigStreak >= 4u) {
                retCode = 60ULL; // Darwin ETIMEDOUT
                ctx.mainCondTimeoutCount++;
                ctx.mainTimedWaitNoSigStreak = 0;
            }
            if (ctx.currentInitIdx < 0 && ctx.mainCondTimedWaitCount <= 8u && ctx.condSyncLog.size() < 32u) {
                std::ostringstream ts;
                ts << "tid=0x102 TWAIT_DT cond=0x" << std::hex << cond
                   << std::dec << " dtMs=" << dtMs
                   << " ret=" << retCode
                   << (expired ? " (expired)" : (retCode == 60ULL ? " (nosig)" : " (yield)"));
                ctx.condSyncLog.push_back(ts.str());
            }
        }
        ctx.coopYieldRequested = true;
        ctx.cpu.resumeFromShim(retCode);
        return true;
    }
    if (symName == "__ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE6resizeEmc") {
        // Darwin arm64 _LIBCPP_ALTERNATE_STRING_LAYOUT std::string (24 bytes, little-endian):
        //   short: data at bytes[0..22], NUL at [size], byte[23] = size (bit 7 == 0)
        //   long:  qword[0] = dataPtr, qword[1] = size, qword[2] = (allocCap | (1ULL << 63)) (byte[23] bit 7 == 1)
        const uint64_t thisPtr = st.x[0];
        const uint64_t newSize = st.x[1];
        const uint8_t fillChar = static_cast<uint8_t>(st.x[2] & 0xFFu);
        if (!inGuestRange(thisPtr, 24ULL, memSize) || newSize > 0x04000000ULL) {
            ctx.cpu.resumeFromShim(thisPtr);
            return true;
        }
        uint8_t raw[24];
        std::memcpy(raw, mem + thisPtr, 24);
        const bool isLong = (raw[23] & 0x80u) != 0u;
        uint64_t oldCap = 22ULL;
        uint64_t oldSize = 0;
        uint64_t oldDataPtr = 0;
        if (!isLong) {
            oldSize = static_cast<uint64_t>(raw[23] & 0x7Fu);
            if (oldSize > 22ULL) oldSize = 22ULL;
        } else {
            uint64_t capWord = 0;
            std::memcpy(&oldDataPtr, raw + 0, 8);
            std::memcpy(&oldSize, raw + 8, 8);
            std::memcpy(&capWord, raw + 16, 8);
            oldCap = capWord & ~(1ULL << 63);
            if (oldCap > 0x08000000ULL || oldDataPtr == 0 || !inGuestRange(oldDataPtr, oldSize, memSize)) {
                oldCap = 0;
                oldSize = 0;
                oldDataPtr = 0;
            }
        }
        if (!isLong && newSize <= 22ULL) {
            if (newSize > oldSize) {
                std::memset(mem + thisPtr + oldSize, fillChar, static_cast<size_t>(newSize - oldSize));
            }
            mem[thisPtr + newSize] = 0;
            mem[thisPtr + 23ULL] = static_cast<uint8_t>(newSize);
        } else if (isLong && oldCap > newSize && oldDataPtr != 0 && inGuestRange(oldDataPtr, newSize + 1ULL, memSize)) {
            if (newSize > oldSize) {
                std::memset(mem + oldDataPtr + oldSize, fillChar, static_cast<size_t>(newSize - oldSize));
            }
            mem[oldDataPtr + newSize] = 0;
            std::memcpy(mem + thisPtr + 8ULL, &newSize, 8);
        } else {
            uint64_t allocCap = (newSize + 1ULL + 15ULL) & ~15ULL;
            if (allocCap < 32ULL) allocCap = 32ULL;
            const uint64_t newPtr = allocGuestHeap(ctx, allocCap, false, 16ULL);
            if (newPtr != 0 && inGuestRange(newPtr, allocCap, memSize)) {
                const uint64_t copyLen = std::min<uint64_t>(oldSize, newSize);
                if (copyLen > 0) {
                    if (!isLong) {
                        std::memcpy(mem + newPtr, raw, static_cast<size_t>(copyLen));
                    } else if (oldDataPtr != 0 && inGuestRange(oldDataPtr, copyLen, memSize)) {
                        std::memcpy(mem + newPtr, mem + oldDataPtr, static_cast<size_t>(copyLen));
                    }
                }
                if (newSize > oldSize) {
                    std::memset(mem + newPtr + oldSize, fillChar, static_cast<size_t>(newSize - oldSize));
                }
                mem[newPtr + newSize] = 0;
                if (isLong && oldDataPtr >= kHeapArenaStart && oldDataPtr < ctx.heapArenaEnd) {
                    freeGuestHeap(ctx, oldDataPtr);
                }
                const uint64_t storedCap = allocCap | (1ULL << 63);
                std::memcpy(mem + thisPtr + 0ULL, &newPtr, 8);
                std::memcpy(mem + thisPtr + 8ULL, &newSize, 8);
                std::memcpy(mem + thisPtr + 16ULL, &storedCap, 8);
            }
        }
        ctx.cppStringResizeCount++;
        if (ctx.cppStringResizeCount <= 8u) {
            std::ostringstream ss;
            ss << "HLE std::string::resize(this=0x" << std::hex << thisPtr
               << ", n=" << std::dec << newSize
               << ", c=0x" << std::hex << static_cast<unsigned>(fillChar)
               << ", lr=0x" << st.x[30]
               << ", oldSz=" << std::dec << oldSize
               << ", oldLong=" << (isLong ? 1 : 0)
               << ", raw=" << std::hex;
            for (int ri = 0; ri < 24; ri += 8) {
                uint64_t qw = 0;
                std::memcpy(&qw, raw + ri, 8);
                ss << (ri ? "," : "") << "0x" << qw;
            }
            ss << ")";
            logHle(ctx, ss.str());
        }
        ctx.cpu.resumeFromShim(thisPtr);
        return true;
    }
    if (symName == "__ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE6appendEPKc" ||
        symName == "__ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE6appendEPKcm") {
        // Darwin arm64 _LIBCPP_ALTERNATE_STRING_LAYOUT std::string::append (alias-safe copy before realloc)
        const uint64_t thisPtr = st.x[0];
        const uint64_t srcPtr = st.x[1];
        const bool hasLen = (symName == "__ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE6appendEPKcm");
        if (!inGuestRange(thisPtr, 24ULL, memSize) || srcPtr == 0 || srcPtr >= memSize) {
            ctx.cpu.resumeFromShim(thisPtr);
            return true;
        }
        const uint64_t availSrc = static_cast<uint64_t>(memSize) - srcPtr;
        const uint64_t addLen = hasLen
            ? st.x[2]
            : static_cast<uint64_t>(::strnlen(reinterpret_cast<const char*>(mem + srcPtr),
                                              static_cast<size_t>(std::min<uint64_t>(availSrc, 0x04000000ULL))));
        if (addLen > 0x04000000ULL || !inGuestRange(srcPtr, addLen, memSize)) {
            ctx.cpu.resumeFromShim(thisPtr);
            return true;
        }
        uint8_t raw[24];
        std::memcpy(raw, mem + thisPtr, 24);
        const bool isLong = (raw[23] & 0x80u) != 0u;
        uint64_t oldCap = 22ULL;
        uint64_t oldSize = 0;
        uint64_t oldDataPtr = 0;
        if (!isLong) {
            oldSize = static_cast<uint64_t>(raw[23] & 0x7Fu);
            if (oldSize > 22ULL) oldSize = 22ULL;
        } else {
            uint64_t capWord = 0;
            std::memcpy(&oldDataPtr, raw + 0, 8);
            std::memcpy(&oldSize, raw + 8, 8);
            std::memcpy(&capWord, raw + 16, 8);
            oldCap = capWord & ~(1ULL << 63);
            if (oldCap > 0x08000000ULL || oldDataPtr == 0 || !inGuestRange(oldDataPtr, oldSize, memSize)) {
                oldCap = 0;
                oldSize = 0;
                oldDataPtr = 0;
            }
        }
        if (oldSize > 0x04000000ULL - addLen) {
            ctx.cpu.resumeFromShim(thisPtr);
            return true;
        }
        const uint64_t newSize = oldSize + addLen;
        std::string tmp;
        if (addLen > 0) {
            tmp.assign(reinterpret_cast<const char*>(mem + srcPtr), static_cast<size_t>(addLen));
        }
        if (!isLong && newSize <= 22ULL) {
            if (addLen > 0) {
                std::memcpy(mem + thisPtr + oldSize, tmp.data(), static_cast<size_t>(addLen));
            }
            mem[thisPtr + newSize] = 0;
            mem[thisPtr + 23ULL] = static_cast<uint8_t>(newSize);
        } else if (isLong && oldCap > newSize && oldDataPtr != 0 && inGuestRange(oldDataPtr, newSize + 1ULL, memSize)) {
            if (addLen > 0) {
                std::memcpy(mem + oldDataPtr + oldSize, tmp.data(), static_cast<size_t>(addLen));
            }
            mem[oldDataPtr + newSize] = 0;
            std::memcpy(mem + thisPtr + 8ULL, &newSize, 8);
        } else {
            uint64_t allocCap = (newSize + 1ULL + 15ULL) & ~15ULL;
            if (allocCap < 32ULL) allocCap = 32ULL;
            if (isLong && oldCap > 0 && oldCap <= 0x02000000ULL && oldCap * 2ULL > allocCap) {
                allocCap = oldCap * 2ULL;
            }
            const uint64_t newPtr = allocGuestHeap(ctx, allocCap, false, 16ULL);
            if (newPtr != 0 && inGuestRange(newPtr, allocCap, memSize)) {
                if (oldSize > 0) {
                    if (!isLong) {
                        std::memcpy(mem + newPtr, raw, static_cast<size_t>(oldSize));
                    } else if (oldDataPtr != 0 && inGuestRange(oldDataPtr, oldSize, memSize)) {
                        std::memcpy(mem + newPtr, mem + oldDataPtr, static_cast<size_t>(oldSize));
                    }
                }
                if (addLen > 0) {
                    std::memcpy(mem + newPtr + oldSize, tmp.data(), static_cast<size_t>(addLen));
                }
                mem[newPtr + newSize] = 0;
                if (isLong && oldDataPtr >= kHeapArenaStart && oldDataPtr < ctx.heapArenaEnd) {
                    freeGuestHeap(ctx, oldDataPtr);
                }
                const uint64_t storedCap = allocCap | (1ULL << 63);
                std::memcpy(mem + thisPtr + 0ULL, &newPtr, 8);
                std::memcpy(mem + thisPtr + 8ULL, &newSize, 8);
                std::memcpy(mem + thisPtr + 16ULL, &storedCap, 8);
            }
        }
        ctx.cppStringAppendCount++;
        if (ctx.cppStringAppendCount <= 8u) {
            std::string preview;
            preview.reserve(std::min<size_t>(tmp.size(), 96u));
            for (size_t i = 0; i < tmp.size() && i < 96u; ++i) {
                const unsigned char ch = static_cast<unsigned char>(tmp[i]);
                preview.push_back((ch >= 0x20 && ch <= 0x7E) ? static_cast<char>(ch) : '.');
            }
            std::ostringstream ss;
            ss << "HLE std::string::append(this=0x" << std::hex << thisPtr
               << ", add=" << std::dec << addLen
               << ", newSz=" << newSize
               << ", txt=\"" << preview << "\")";
            logHle(ctx, ss.str());
        }
        ctx.cpu.resumeFromShim(thisPtr);
        return true;
    }
    if (symName == "__ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE9push_backEc") {
        uint8_t* mem = ctx.cpu.memoryBase();
        const size_t memSize = ctx.cpu.memorySize();
        const auto& st = ctx.cpu.state();
        const uint64_t thisPtr = st.x[0];
        const uint8_t ch = static_cast<uint8_t>(st.x[1] & 0xFFu);
        if (!inGuestRange(thisPtr, 24ULL, memSize)) {
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        uint8_t raw[24];
        std::memcpy(raw, mem + thisPtr, 24);
        const bool isLong = (raw[23] & 0x80u) != 0u;
        uint64_t oldCap = 22ULL;
        uint64_t oldSize = 0;
        uint64_t oldDataPtr = 0;
        if (!isLong) {
            oldSize = static_cast<uint64_t>(raw[23] & 0x7Fu);
            if (oldSize > 22ULL) oldSize = 22ULL;
        } else {
            uint64_t capWord = 0;
            std::memcpy(&oldDataPtr, raw + 0, 8);
            std::memcpy(&oldSize, raw + 8, 8);
            std::memcpy(&capWord, raw + 16, 8);
            oldCap = capWord & ~(1ULL << 63);
            if (oldCap > 0x08000000ULL || oldDataPtr == 0 || !inGuestRange(oldDataPtr, oldSize, memSize)) {
                oldCap = 0;
                oldSize = 0;
                oldDataPtr = 0;
            }
        }
        if (oldSize >= 0x04000000ULL) {
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        const uint64_t newSize = oldSize + 1ULL;
        if (!isLong && newSize <= 22ULL) {
            mem[thisPtr + oldSize] = ch;
            mem[thisPtr + newSize] = 0;
            mem[thisPtr + 23ULL] = static_cast<uint8_t>(newSize);
        } else if (isLong && oldCap > newSize && oldDataPtr != 0 && inGuestRange(oldDataPtr, newSize + 1ULL, memSize)) {
            mem[oldDataPtr + oldSize] = ch;
            mem[oldDataPtr + newSize] = 0;
            std::memcpy(mem + thisPtr + 8ULL, &newSize, 8);
        } else {
            uint64_t allocCap = (newSize + 1ULL + 15ULL) & ~15ULL;
            if (allocCap < 32ULL) allocCap = 32ULL;
            if (isLong && oldCap > 0 && oldCap <= 0x02000000ULL && oldCap * 2ULL > allocCap) {
                allocCap = oldCap * 2ULL;
            }
            const uint64_t newPtr = allocGuestHeap(ctx, allocCap, false, 16ULL);
            if (newPtr != 0 && inGuestRange(newPtr, allocCap, memSize)) {
                if (oldSize > 0) {
                    if (!isLong) {
                        std::memcpy(mem + newPtr, raw, static_cast<size_t>(oldSize));
                    } else if (oldDataPtr != 0 && inGuestRange(oldDataPtr, oldSize, memSize)) {
                        std::memcpy(mem + newPtr, mem + oldDataPtr, static_cast<size_t>(oldSize));
                    }
                }
                mem[newPtr + oldSize] = ch;
                mem[newPtr + newSize] = 0;
                if (isLong && oldDataPtr >= kHeapArenaStart && oldDataPtr < ctx.heapArenaEnd) {
                    freeGuestHeap(ctx, oldDataPtr);
                }
                const uint64_t storedCap = allocCap | (1ULL << 63);
                std::memcpy(mem + thisPtr + 0ULL, &newPtr, 8);
                std::memcpy(mem + thisPtr + 8ULL, &newSize, 8);
                std::memcpy(mem + thisPtr + 16ULL, &storedCap, 8);
            }
        }
        static uint32_t sPushBackLog = 0;
        if (sPushBackLog < 8u) {
            sPushBackLog++;
            const char dispCh = (ch >= 0x20u && ch <= 0x7Eu) ? static_cast<char>(ch) : '.';
            std::ostringstream ss;
            ss << "HLE std::string::push_back(this=0x" << std::hex << thisPtr
               << ", ch=0x" << static_cast<unsigned>(ch) << " '" << dispCh << "'"
               << ", newSz=" << std::dec << newSize << ")";
            logHle(ctx, ss.str());
        }
        ctx.cpu.resumeFromShim(0);
        return true;
    }
    if (symName == "_pthread_attr_init" || symName == "_pthread_attr_destroy" ||
        symName == "_pthread_attr_setstacksize" || symName == "_pthread_attr_getstacksize" ||
        symName == "_pthread_attr_setdetachstate" || symName == "_pthread_attr_setschedpolicy" ||
        symName == "_pthread_attr_setschedparam" || symName == "_pthread_setname_np" ||
        symName == "_pthread_getname_np" ||
        symName == "_pthread_mutexattr_setpshared" || symName == "_pthread_condattr_init" ||
        symName == "_pthread_condattr_destroy" ||
        symName == "_pthread_rwlock_tryrdlock" ||
        symName == "_pthread_rwlock_trywrlock" || symName == "_pthread_detach" ||
        symName == "_pthread_join" || symName == "_os_unfair_lock_lock" ||
        symName == "_os_unfair_lock_unlock" || symName == "_OSSpinLockLock" ||
        symName == "_OSSpinLockUnlock" || symName == "_OSAtomicBarrier" ||
        symName == "_OSMemoryBarrier") {
        if (symName == "_pthread_join") {
            ctx.coopYieldRequested = true;
        }
        ctx.cpu.resumeFromShim(0);
        return true;
    }
    if (symName == "_os_unfair_lock_trylock" || symName == "_OSSpinLockTry") {
        ctx.cpu.resumeFromShim(1ULL);
        return true;
    }
    // Apple <libkern/OSAtomic.h> family (cooperative single-threaded A64 engine)
    if (symName == "_OSAtomicIncrement32" || symName == "_OSAtomicIncrement32Barrier" ||
        symName == "_OSAtomicDecrement32" || symName == "_OSAtomicDecrement32Barrier") {
        const uint64_t ptr = st.x[0];
        const int32_t delta = (symName.find("Increment") != std::string::npos) ? 1 : -1;
        int32_t oldVal = 0;
        int32_t newVal = 0;
        if (ptr != 0 && inGuestRange(ptr, 4u, memSize)) {
            std::memcpy(&oldVal, mem + ptr, 4);
            newVal = static_cast<int32_t>(static_cast<uint32_t>(oldVal) + static_cast<uint32_t>(delta));
            std::memcpy(mem + ptr, &newVal, 4);
        }
        static uint32_t sOsAtomic32Log = 0;
        if (sOsAtomic32Log < 4u) {
            sOsAtomic32Log++;
            std::ostringstream ss;
            ss << "HLE " << symName << "(0x" << std::hex << ptr << ") " << std::dec << oldVal << " -> " << newVal;
            logHle(ctx, ss.str());
        }
        ctx.cpu.resumeFromShim(static_cast<uint64_t>(static_cast<uint32_t>(newVal)));
        return true;
    }
    if (symName == "_OSAtomicIncrement64" || symName == "_OSAtomicIncrement64Barrier" ||
        symName == "_OSAtomicDecrement64" || symName == "_OSAtomicDecrement64Barrier") {
        const uint64_t ptr = st.x[0];
        const int64_t delta = (symName.find("Increment") != std::string::npos) ? 1 : -1;
        int64_t oldVal = 0;
        int64_t newVal = 0;
        if (ptr != 0 && inGuestRange(ptr, 8u, memSize)) {
            std::memcpy(&oldVal, mem + ptr, 8);
            newVal = static_cast<int64_t>(static_cast<uint64_t>(oldVal) + static_cast<uint64_t>(delta));
            std::memcpy(mem + ptr, &newVal, 8);
        }
        ctx.cpu.resumeFromShim(static_cast<uint64_t>(newVal));
        return true;
    }
    if (symName == "_OSAtomicAdd32" || symName == "_OSAtomicAdd32Barrier" ||
        symName == "_OSAtomicAdd32Orig" || symName == "_OSAtomicAdd32OrigBarrier") {
        const uint32_t amount = static_cast<uint32_t>(st.x[0]);
        const uint64_t ptr = st.x[1];
        uint32_t oldVal = 0;
        uint32_t newVal = 0;
        if (ptr != 0 && inGuestRange(ptr, 4u, memSize)) {
            std::memcpy(&oldVal, mem + ptr, 4);
            newVal = oldVal + amount;
            std::memcpy(mem + ptr, &newVal, 4);
        }
        const bool orig = (symName.find("Orig") != std::string::npos);
        ctx.cpu.resumeFromShim(static_cast<uint64_t>(orig ? oldVal : newVal));
        return true;
    }
    if (symName == "_OSAtomicAdd64" || symName == "_OSAtomicAdd64Barrier" ||
        symName == "_OSAtomicAdd64Orig" || symName == "_OSAtomicAdd64OrigBarrier") {
        const uint64_t amount = st.x[0];
        const uint64_t ptr = st.x[1];
        uint64_t oldVal = 0;
        uint64_t newVal = 0;
        if (ptr != 0 && inGuestRange(ptr, 8u, memSize)) {
            std::memcpy(&oldVal, mem + ptr, 8);
            newVal = oldVal + amount;
            std::memcpy(mem + ptr, &newVal, 8);
        }
        const bool orig = (symName.find("Orig") != std::string::npos);
        ctx.cpu.resumeFromShim(orig ? oldVal : newVal);
        return true;
    }
    if (symName == "_OSAtomicCompareAndSwap32" || symName == "_OSAtomicCompareAndSwap32Barrier" ||
        symName == "_OSAtomicCompareAndSwapInt" || symName == "_OSAtomicCompareAndSwapIntBarrier") {
        const uint32_t oldExpected = static_cast<uint32_t>(st.x[0]);
        const uint32_t newVal = static_cast<uint32_t>(st.x[1]);
        const uint64_t ptr = st.x[2];
        bool swapped = false;
        if (ptr != 0 && inGuestRange(ptr, 4u, memSize)) {
            uint32_t cur = 0;
            std::memcpy(&cur, mem + ptr, 4);
            if (cur == oldExpected) {
                std::memcpy(mem + ptr, &newVal, 4);
                swapped = true;
            }
        }
        ctx.cpu.resumeFromShim(swapped ? 1ULL : 0ULL);
        return true;
    }
    if (symName == "_OSAtomicCompareAndSwap64" || symName == "_OSAtomicCompareAndSwap64Barrier" ||
        symName == "_OSAtomicCompareAndSwapLong" || symName == "_OSAtomicCompareAndSwapLongBarrier" ||
        symName == "_OSAtomicCompareAndSwapPtr" || symName == "_OSAtomicCompareAndSwapPtrBarrier") {
        const uint64_t oldExpected = st.x[0];
        const uint64_t newVal = st.x[1];
        const uint64_t ptr = st.x[2];
        bool swapped = false;
        if (ptr != 0 && inGuestRange(ptr, 8u, memSize)) {
            uint64_t cur = 0;
            std::memcpy(&cur, mem + ptr, 8);
            if (cur == oldExpected) {
                std::memcpy(mem + ptr, &newVal, 8);
                swapped = true;
            }
        }
        ctx.cpu.resumeFromShim(swapped ? 1ULL : 0ULL);
        return true;
    }
    if (symName == "_OSAtomicOr32" || symName == "_OSAtomicOr32Barrier" ||
        symName == "_OSAtomicOr32Orig" || symName == "_OSAtomicOr32OrigBarrier" ||
        symName == "_OSAtomicAnd32" || symName == "_OSAtomicAnd32Barrier" ||
        symName == "_OSAtomicAnd32Orig" || symName == "_OSAtomicAnd32OrigBarrier" ||
        symName == "_OSAtomicXor32" || symName == "_OSAtomicXor32Barrier" ||
        symName == "_OSAtomicXor32Orig" || symName == "_OSAtomicXor32OrigBarrier") {
        const uint32_t mask = static_cast<uint32_t>(st.x[0]);
        const uint64_t ptr = st.x[1];
        uint32_t oldVal = 0;
        uint32_t newVal = 0;
        if (ptr != 0 && inGuestRange(ptr, 4u, memSize)) {
            std::memcpy(&oldVal, mem + ptr, 4);
            if (symName.find("Or32") != std::string::npos) newVal = oldVal | mask;
            else if (symName.find("And32") != std::string::npos) newVal = oldVal & mask;
            else newVal = oldVal ^ mask;
            std::memcpy(mem + ptr, &newVal, 4);
        }
        const bool orig = (symName.find("Orig") != std::string::npos);
        ctx.cpu.resumeFromShim(static_cast<uint64_t>(orig ? oldVal : newVal));
        return true;
    }
    if (symName == "_OSAtomicTestAndSet" || symName == "_OSAtomicTestAndSetBarrier" ||
        symName == "_OSAtomicTestAndClear" || symName == "_OSAtomicTestAndClearBarrier") {
        const uint32_t bitIdx = static_cast<uint32_t>(st.x[0]);
        const uint64_t base = st.x[1];
        const uint64_t byteAddr = base + static_cast<uint64_t>(bitIdx >> 3);
        const uint8_t mask = static_cast<uint8_t>(0x80u >> (bitIdx & 7u));
        bool wasSet = false;
        if (base != 0 && inGuestRange(byteAddr, 1u, memSize)) {
            uint8_t b = mem[byteAddr];
            wasSet = (b & mask) != 0;
            if (symName.find("Set") != std::string::npos) b = static_cast<uint8_t>(b | mask);
            else b = static_cast<uint8_t>(b & static_cast<uint8_t>(~mask));
            mem[byteAddr] = b;
        }
        ctx.cpu.resumeFromShim(wasSet ? 1ULL : 0ULL);
        return true;
    }
    if (symName == "_pthread_key_create") {
        static uint32_t nextKey = 1;
        const uint64_t keyOut = st.x[0];
        if (keyOut != 0 && keyOut + 8 <= memSize) {
            const uint64_t k = nextKey++;
            std::memcpy(mem + keyOut, &k, 8);
        }
        ctx.cpu.resumeFromShim(0);
        return true;
    }
    if (symName == "_pthread_key_delete") { ctx.cpu.resumeFromShim(0); return true; }
    if (symName == "_pthread_setspecific") {
        if (st.x[0] < ctx.tlsSlots.size()) {
            ctx.tlsSlots[static_cast<size_t>(st.x[0])] = st.x[1];
        }
        if (ctx.currentMachThreadId == 0x102ULL) {
            const uint64_t tls = ctx.runtime.getOrCreateSingleton("LOKO2K_TLS");
            ctx.runtime.setObjProp(tls, "k_" + std::to_string(st.x[0]), st.x[1]);
        }
        ctx.cpu.resumeFromShim(0);
        return true;
    }
    if (symName == "_pthread_getspecific") {
        if (st.x[0] < ctx.tlsSlots.size()) {
            ctx.cpu.resumeFromShim(ctx.tlsSlots[static_cast<size_t>(st.x[0])]);
            return true;
        }
        const uint64_t tls = ctx.runtime.getOrCreateSingleton("LOKO2K_TLS");
        uint64_t v = 0;
        ctx.runtime.getObjProp(tls, "k_" + std::to_string(st.x[0]), v);
        ctx.cpu.resumeFromShim(v);
        return true;
    }
    if (symName == "_pthread_create") {
        const uint64_t outTid = st.x[0];
        const uint64_t startFn = st.x[2];
        const uint64_t arg = st.x[3];
        const uint64_t th = ctx.runtime.createObjectInstance("NSThread", 0);
        if (outTid != 0 && outTid + 8 <= memSize) std::memcpy(mem + outTid, &th, 8);
        if (ctx.spawnedThreads.size() < 32u) {
            SpawnedThreadRecord rec{};
            rec.startFn = startFn;
            rec.arg = arg;
            rec.tidHandle = th;
            rec.machTid = 0x103ULL + static_cast<uint64_t>(ctx.spawnedThreads.size());
            rec.initIdx = ctx.currentInitIdx;
            if (arg != 0 && inGuestRange(arg + 0x70ULL, 8u, memSize)) {
                std::memcpy(&rec.guestEntry70, mem + arg + 0x70ULL, 8);
                if (rec.guestEntry70 != 0 && rec.guestEntry70 < memSize) {
                    const std::string nm = readGuestCStr(mem, memSize, rec.guestEntry70, 48u);
                    bool printable = !nm.empty();
                    for (unsigned char ch : nm) {
                        if (ch < 32u || ch >= 127u) { printable = false; break; }
                    }
                    if (printable) rec.threadName = nm;
                }
            }
            if (arg != 0 && inGuestRange(arg + 0x38ULL, 8u, memSize)) {
                std::memcpy(&rec.stackSize38, mem + arg + 0x38ULL, 8);
            }
            ctx.spawnedThreads.push_back(rec);
        }
        std::ostringstream tn;
        tn << "HLE _pthread_create(fn=0x" << std::hex << startFn << ") (queued for coop scheduler)";
        logHle(ctx, tn.str());
        ctx.cpu.resumeFromShim(0);
        return true;
    }

    // === C++ Itanium ABI Static Guard & Atexit ===
    if (symName == "___cxa_guard_acquire") {
        const uint64_t g = st.x[0];
        if (g != 0 && g + 8 <= memSize) {
            uint8_t done = mem[g];
            ctx.cpu.resumeFromShim(done == 0 ? 1ULL : 0ULL);
            return true;
        }
        ctx.cpu.resumeFromShim(0);
        return true;
    }
    if (symName == "___cxa_guard_release") {
        const uint64_t g = st.x[0];
        if (g != 0 && g + 8 <= memSize) mem[g] = 1;
        ctx.cpu.resumeFromShim(0);
        return true;
    }
    if (symName == "___cxa_guard_abort" || symName == "___cxa_atexit") {
        ctx.cpu.resumeFromShim(0);
        return true;
    }
    if (symName == "___cxa_pure_virtual") {
        logHle(ctx, "HLE ___cxa_pure_virtual() -> halted");
        outHalted = true;
        return true;
    }

    // === Apple Blocks Runtime & ARC Return-Value Helpers (libSystem.B / libobjc) ===
    if (symName == "__Block_object_dispose") {
        ctx.cpu.resumeFromShim(0);
        return true;
    }
    if (symName == "__Block_object_assign") {
        const uint64_t dest = st.x[0];
        uint64_t src = st.x[1];
        const uint32_t flags = static_cast<uint32_t>(st.x[2] & 0x1Fu);
        if (flags == 8u && src != 0 && inGuestRange(src + 8ULL, 8ULL, memSize)) {
            // BLOCK_FIELD_IS_BYREF: follow __forwarding pointer at offset +8
            uint64_t forwarding = 0;
            std::memcpy(&forwarding, mem + src + 8ULL, 8);
            if (forwarding != 0 && forwarding < memSize) src = forwarding;
        }
        if (dest != 0 && inGuestRange(dest, 8ULL, memSize)) {
            std::memcpy(mem + dest, &src, 8);
        }
        ctx.cpu.resumeFromShim(0);
        return true;
    }
    if (symName == "__Block_copy") {
        const uint64_t blk = st.x[0];
        if (blk == 0) {
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        // Try copying stack block payload using Block_layout->descriptor->size
        if (inGuestRange(blk, 32ULL, memSize)) {
            uint64_t descPtr = 0;
            std::memcpy(&descPtr, mem + blk + 24ULL, 8);
            if (descPtr != 0 && inGuestRange(descPtr, 16ULL, memSize)) {
                uint64_t blkSize = 0;
                std::memcpy(&blkSize, mem + descPtr + 8ULL, 8);
                if (blkSize >= 32ULL && blkSize <= 4096ULL && inGuestRange(blk, blkSize, memSize)) {
                    const uint64_t heapBlk = allocGuestHeap(ctx, blkSize, false);
                    if (heapBlk != 0 && inGuestRange(heapBlk, blkSize, memSize)) {
                        std::memcpy(mem + heapBlk, mem + blk, static_cast<size_t>(blkSize));
                        ctx.cpu.resumeFromShim(heapBlk);
                        return true;
                    }
                }
            }
        }
        ctx.cpu.resumeFromShim(blk);
        return true;
    }
    if (symName == "__Block_release") {
        ctx.cpu.resumeFromShim(0);
        return true;
    }
    if (symName == "_objc_retainAutoreleasedReturnValue" ||
        symName == "_objc_unsafeClaimAutoreleasedReturnValue" ||
        symName == "_objc_retainAutoreleaseReturnValue" ||
        symName == "_objc_autoreleaseReturnValue" ||
        symName == "_objc_retainAutorelease") {
        ctx.cpu.resumeFromShim(st.x[0]);
        return true;
    }

    // === GCD / Logging / CoreFoundation ===
    if (symName == "_dispatch_get_main_queue") {
        ctx.cpu.resumeFromShim(ctx.runtime.getOrCreateSingleton("OS_dispatch_queue_main"));
        return true;
    }
    if (symName == "_dispatch_queue_attr_make_with_qos_class") {
        ctx.cpu.resumeFromShim(st.x[0]);
        return true;
    }
    if (symName == "_dispatch_once_f") {
        const uint64_t predPtr = st.x[0];
        const uint64_t context = st.x[1];
        const uint64_t workFn = st.x[2];
        if (predPtr != 0 && predPtr + 8 <= memSize) {
            int64_t predVal = 0;
            std::memcpy(&predVal, mem + predPtr, 8);
            if (predVal == -1) { ctx.cpu.resumeFromShim(0); return true; }
            const int64_t done = -1;
            std::memcpy(mem + predPtr, &done, 8);
            if (workFn != 0 && (workFn & (1ULL << 63)) == 0 && workFn + 4 <= memSize &&
                ctx.callReturnStack.size() < 24) {
                if (st.x[30] != 0) ctx.callReturnStack.push_back(st.x[30]);
                ctx.cpu.enterMethod(workFn, context, 0, 0, 0);
                return true;
            }
        }
        ctx.cpu.resumeFromShim(0);
        return true;
    }
    auto gcdQueueIsMain = [&](uint64_t q) -> bool {
        if (q == 0) return false;
        std::string qCls;
        uint64_t qClsPtr = 0;
        if (ctx.runtime.lookupObjectInstance(q, qCls, qClsPtr)) {
            return qCls == "OS_dispatch_queue_main";
        }
        return false;
    };
    auto gcdCopyBlock = [&](uint64_t blk, uint64_t& outInvoke, uint64_t& outStored) -> bool {
        outInvoke = 0;
        outStored = blk;
        if (blk < 0x1000ULL || (blk & (1ULL << 63)) != 0ULL || !inGuestRange(blk, 32ULL, memSize)) {
            return false;
        }
        uint32_t blkFlags = 0;
        uint64_t invokePtr = 0;
        uint64_t descPtr = 0;
        std::memcpy(&blkFlags, mem + blk + 8ULL, 4);
        std::memcpy(&invokePtr, mem + blk + 16ULL, 8);
        std::memcpy(&descPtr, mem + blk + 24ULL, 8);
        if (invokePtr < 0x1000ULL || (invokePtr & 3ULL) != 0ULL ||
            (invokePtr & (1ULL << 63)) != 0ULL || !inGuestRange(invokePtr, 4ULL, memSize)) {
            return false;
        }
        const bool isGlobal = (blkFlags & (1U << 28)) != 0U;
        if (!isGlobal && descPtr != 0 && inGuestRange(descPtr, 16ULL, memSize)) {
            uint64_t blkSize = 0;
            std::memcpy(&blkSize, mem + descPtr + 8ULL, 8);
            if (blkSize >= 32ULL && blkSize <= 4096ULL && inGuestRange(blk, blkSize, memSize)) {
                const uint64_t heapBlk = allocGuestHeap(ctx, blkSize, false);
                if (heapBlk != 0 && inGuestRange(heapBlk, blkSize, memSize)) {
                    std::memcpy(mem + heapBlk, mem + blk, static_cast<size_t>(blkSize));
                    outStored = heapBlk;
                }
            }
        }
        outInvoke = invokePtr;
        return true;
    };
    auto gcdLogSubmit = [&](const char* origin, uint64_t q, bool isMain, uint64_t blk, uint64_t inv, uint64_t arg1) {
        if (ctx.gcdLogCount >= 32u && inv != 0xd804ULL) return;
        ctx.gcdLogCount++;
        std::ostringstream gs;
        gs << "HLE GCD " << origin << " q=" << (isMain ? "MAIN" : "BG")
           << "(0x" << std::hex << q << ") inv=0x" << inv
           << " blk=0x" << blk;
        if (arg1 != 0) gs << " arg1=0x" << arg1;
        if (blk >= 0x1000ULL && (blk & (1ULL << 63)) == 0ULL && inGuestRange(blk, 40ULL, memSize)) {
            uint32_t w20 = 0, w24 = 0;
            std::memcpy(&w20, mem + blk + 32ULL, 4);
            std::memcpy(&w24, mem + blk + 36ULL, 4);
            gs << " [+20=" << std::dec << w20 << "," << w24 << "]";
        }
        logHle(ctx, gs.str());
    };
    auto gcdEnqueue = [&](uint64_t q, uint64_t blk, uint64_t inv, uint64_t arg1, bool isFunc, const char* origin) {
        const bool isMain = gcdQueueIsMain(q);
        if (ctx.gcdPendingBlocks.size() >= 128u) {
            ctx.gcdPendingBlocks.erase(ctx.gcdPendingBlocks.begin());
            ctx.gcdDropCount++;
        }
        PendingGcdBlock pb;
        pb.queuePtr = q;
        pb.blockPtr = blk;
        pb.invokePtr = inv;
        pb.arg1 = arg1;
        pb.isMainQueue = isMain;
        pb.isFunc = isFunc;
        pb.origin = origin;
        ctx.gcdPendingBlocks.push_back(pb);
        ctx.gcdEnqueueCount++;
        ctx.coopYieldRequested = true;
        gcdLogSubmit(origin, q, isMain, blk, inv, arg1);
    };
    if (symName == "_dispatch_async" || symName == "_dispatch_after") {
        const bool isAfter = (symName == "_dispatch_after");
        const uint64_t q = isAfter ? st.x[1] : st.x[0];
        const uint64_t blk = isAfter ? st.x[2] : st.x[1];
        uint64_t inv = 0, storedBlk = 0;
        if (gcdCopyBlock(blk, inv, storedBlk)) {
            gcdEnqueue(q, storedBlk, inv, 0, false, isAfter ? "after" : "async");
        } else {
            ctx.gcdDropCount++;
        }
        ctx.cpu.resumeFromShim(0);
        return true;
    }
    if (symName == "_dispatch_async_f" || symName == "_dispatch_after_f") {
        const bool isAfter = (symName == "_dispatch_after_f");
        const uint64_t q = isAfter ? st.x[1] : st.x[0];
        const uint64_t fctx = isAfter ? st.x[2] : st.x[1];
        const uint64_t fn = isAfter ? st.x[3] : st.x[2];
        if (fn >= 0x1000ULL && (fn & 3ULL) == 0ULL && (fn & (1ULL << 63)) == 0ULL &&
            inGuestRange(fn, 4ULL, memSize)) {
            gcdEnqueue(q, fctx, fn, 0, true, isAfter ? "after_f" : "async_f");
        } else {
            ctx.gcdDropCount++;
        }
        ctx.cpu.resumeFromShim(0);
        return true;
    }
    if (symName == "_dispatch_sync") {
        const uint64_t q = st.x[0];
        const uint64_t blk = st.x[1];
        uint64_t inv = 0, storedBlk = 0;
        if (gcdCopyBlock(blk, inv, storedBlk) && ctx.callReturnStack.size() < 24) {
            ctx.gcdSyncRunCount++;
            gcdLogSubmit("sync", q, gcdQueueIsMain(q), storedBlk, inv, 0);
            if (st.x[30] != 0) ctx.callReturnStack.push_back(st.x[30]);
            ctx.cpu.enterMethod(inv, storedBlk, 0, 0, 0);
            return true;
        }
        ctx.gcdDropCount++;
        ctx.cpu.resumeFromShim(0);
        return true;
    }
    if (symName == "_dispatch_sync_f") {
        const uint64_t q = st.x[0];
        const uint64_t fctx = st.x[1];
        const uint64_t fn = st.x[2];
        if (fn >= 0x1000ULL && (fn & 3ULL) == 0ULL && (fn & (1ULL << 63)) == 0ULL &&
            inGuestRange(fn, 4ULL, memSize) && ctx.callReturnStack.size() < 24) {
            ctx.gcdSyncRunCount++;
            gcdLogSubmit("sync_f", q, gcdQueueIsMain(q), fctx, fn, 0);
            if (st.x[30] != 0) ctx.callReturnStack.push_back(st.x[30]);
            ctx.cpu.enterMethod(fn, fctx, 0, 0, 0);
            return true;
        }
        ctx.gcdDropCount++;
        ctx.cpu.resumeFromShim(0);
        return true;
    }
    if (symName == "_dispatch_apply") {
        const uint64_t iters = st.x[0];
        const uint64_t q = st.x[1];
        const uint64_t blk = st.x[2];
        uint64_t inv = 0, storedBlk = 0;
        if (iters > 0 && gcdCopyBlock(blk, inv, storedBlk)) {
            const uint64_t capped = (iters > 64ULL) ? 64ULL : iters;
            for (uint64_t i = 0; i < capped; ++i) {
                gcdEnqueue(q, storedBlk, inv, i, false, "apply");
            }
        }
        ctx.cpu.resumeFromShim(0);
        return true;
    }
    if (symName == "_dispatch_resume" || symName == "_dispatch_suspend" ||
        symName == "_dispatch_source_cancel") {
        ctx.cpu.resumeFromShim(0);
        return true;
    }
    if (symName == "_dispatch_source_create") {
        ctx.cpu.resumeFromShim(ctx.runtime.createObjectInstance("OS_dispatch_source", 0));
        return true;
    }
    if (symName == "_os_log_create") {
        ctx.cpu.resumeFromShim(ctx.runtime.createObjectInstance("OS_os_log", 0));
        return true;
    }
    if (symName == "_os_log_type_enabled") { ctx.cpu.resumeFromShim(0); return true; }
    if (symName == "__os_log_impl") { ctx.cpu.resumeFromShim(0); return true; }
    if (symName == "_NSLogv") {
        std::string fmt;
        readObjcStrOrCFStr(ctx, st.x[0], fmt);
        if (!fmt.empty()) logHle(ctx, "GUEST NSLog: \"" + fmt + "\"");
        ctx.cpu.resumeFromShim(0);
        return true;
    }
    if (symName == "_CFBooleanGetValue") {
        uint64_t b = 0;
        ctx.runtime.getObjProp(st.x[0], "boolVal", b);
        ctx.cpu.resumeFromShim(b);
        return true;
    }
    if (symName == "_CFGetAllocator") { ctx.cpu.resumeFromShim(0); return true; }
    if (symName == "_CFBundleGetMainBundle") {
        ctx.cpu.resumeFromShim(ctx.runtime.getOrCreateSingleton("NSBundle"));
        return true;
    }
    auto makeCfFileUrl = [&](const std::string& path, bool isFileUrl = true) -> uint64_t {
        const uint64_t u = ctx.runtime.createObjectInstance("NSURL", 0);
        ctx.runtime.setObjStrProp(u, "path", path);
        ctx.runtime.setObjProp(u, "isFileURL", isFileUrl ? 1ULL : 0ULL);
        return u;
    };
    auto readCfUrlPath = [&](uint64_t handle, std::string& outPath, uint64_t& outIsFile) -> bool {
        outIsFile = 1ULL;
        if (handle == 0) return false;
        if (ctx.runtime.getObjStrProp(handle, "path", outPath)) {
            ctx.runtime.getObjProp(handle, "isFileURL", outIsFile);
            return true;
        }
        return readObjcStrOrCFStr(ctx, handle, outPath);
    };
    if (symName == "_CFBundleCopyResourcesDirectoryURL" || symName == "_CFBundleCopyBundleURL") {
        const std::string& p = ctx.runtime.appBundlePath();
        logHle(ctx, "HLE " + symName + "() -> \"" + p + "\"");
        ctx.cpu.resumeFromShim(p.empty() ? 0ULL : makeCfFileUrl(p, true));
        return true;
    }
    if (symName == "_CFBundleCopyExecutableURL") {
        const std::string& p = ctx.runtime.appExecutablePath();
        logHle(ctx, "HLE _CFBundleCopyExecutableURL() -> \"" + p + "\"");
        ctx.cpu.resumeFromShim(p.empty() ? 0ULL : makeCfFileUrl(p, true));
        return true;
    }
    if (symName == "_CFBundleCopyBuiltInPlugInsURL" ||
        symName == "_CFBundleCopyPrivateFrameworksURL" ||
        symName == "_CFBundleCopySharedFrameworksURL") {
        const std::string& root = ctx.runtime.appBundlePath();
        const std::string sub = (symName == "_CFBundleCopyBuiltInPlugInsURL") ? "/PlugIns" : "/Frameworks";
        ctx.cpu.resumeFromShim(root.empty() ? 0ULL : makeCfFileUrl(root + sub, true));
        return true;
    }
    if (symName == "_CFBundleCopyResourceURL") {
        std::string name, ext, sub;
        readObjcStrOrCFStr(ctx, st.x[1], name);
        readObjcStrOrCFStr(ctx, st.x[2], ext);
        readObjcStrOrCFStr(ctx, st.x[3], sub);
        std::string full = ctx.runtime.appBundlePath();
        if (!sub.empty()) full += "/" + sub;
        if (!name.empty()) full += "/" + name;
        if (!ext.empty()) full += "." + ext;
        const bool exists = isSafeBundlePath(ctx, full) && (::access(full.c_str(), F_OK) == 0);
        logHle(ctx, "HLE _CFBundleCopyResourceURL(\"" + name + "." + ext + "\") -> " +
            (exists ? "FOUND" : "NULL"));
        ctx.cpu.resumeFromShim(exists ? makeCfFileUrl(full, true) : 0ULL);
        return true;
    }
    if (symName == "_CFBundleCopyResourceURLsOfType") {
        std::string ext, sub;
        readObjcStrOrCFStr(ctx, st.x[1], ext);
        readObjcStrOrCFStr(ctx, st.x[2], sub);
        const uint64_t arr = ctx.runtime.createObjectInstance("NSArray", 0);
        std::string dirPath = ctx.runtime.appBundlePath();
        if (!sub.empty()) dirPath += "/" + sub;
        if (isSafeBundlePath(ctx, dirPath)) {
            DIR* dir = ::opendir(dirPath.c_str());
            if (dir != nullptr) {
                const std::string suffix = ext.empty() ? "" : ("." + ext);
                while (struct dirent* ent = ::readdir(dir)) {
                    const std::string n = ent->d_name;
                    if (n == "." || n == "..") continue;
                    if (suffix.empty() ||
                        (n.size() >= suffix.size() && n.compare(n.size() - suffix.size(), suffix.size(), suffix) == 0)) {
                        ctx.runtime.arrayAppend(arr, makeCfFileUrl(dirPath + "/" + n, true));
                    }
                }
                ::closedir(dir);
            }
        }
        ctx.cpu.resumeFromShim(arr);
        return true;
    }
    if (symName == "_CFBundleGetIdentifier") {
        ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(ctx.runtime.appBundleDirName()));
        return true;
    }
    if (symName == "_CFBundleGetInfoDictionary") {
        ctx.cpu.resumeFromShim(ctx.runtime.getOrCreateSingleton("NSDictionary_InfoPlist"));
        return true;
    }
    if (symName == "_CFBundleGetValueForInfoDictionaryKey" ||
        symName == "_CFBundleGetFunctionPointerForName") {
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (symName == "_CFURLGetFileSystemRepresentation") {
        std::string p;
        uint64_t isFile = 1;
        const bool has = readCfUrlPath(st.x[0], p, isFile);
        const uint64_t dst = st.x[2];
        const int64_t maxLen = static_cast<int64_t>(st.x[3]);
        const size_t need = p.size() + 1u;
        const bool ok = has && isFile != 0 && maxLen > 0 &&
            static_cast<uint64_t>(maxLen) >= need && inGuestRange(dst, need, memSize);
        if (ok) {
            std::memcpy(mem + dst, p.c_str(), need);
        }
        logHle(ctx, "HLE _CFURLGetFileSystemRepresentation(\"" + p + "\") -> " + (ok ? "TRUE" : "FALSE"));
        ctx.cpu.resumeFromShim(ok ? 1ULL : 0ULL);
        return true;
    }
    if (symName == "_CFURLCopyFileSystemPath" || symName == "_CFURLCopyPath") {
        std::string p;
        uint64_t isFile = 1;
        readCfUrlPath(st.x[0], p, isFile);
        ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(p));
        return true;
    }
    if (symName == "_CFURLCopyAbsoluteURL") {
        ctx.cpu.resumeFromShim(st.x[0]);
        return true;
    }
    if (symName == "_CFURLGetString") {
        std::string p;
        uint64_t isFile = 1;
        readCfUrlPath(st.x[0], p, isFile);
        const std::string out = (isFile != 0 && p.find("://") == std::string::npos) ? ("file://" + p) : p;
        ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(out));
        return true;
    }
    if (symName == "_CFURLCreateWithFileSystemPath") {
        std::string p;
        readObjcStrOrCFStr(ctx, st.x[1], p);
        ctx.cpu.resumeFromShim(makeCfFileUrl(p, true));
        return true;
    }
    if (symName == "_CFURLCreateFromFileSystemRepresentation") {
        const uint64_t buf = st.x[1];
        const int64_t len = static_cast<int64_t>(st.x[2]);
        std::string p;
        if (len > 0 && len <= 4096 && inGuestRange(buf, static_cast<uint64_t>(len), memSize)) {
            p.assign(reinterpret_cast<const char*>(mem + buf), static_cast<size_t>(len));
        } else {
            p = readGuestCStr(mem, memSize, buf, 1024);
        }
        ctx.cpu.resumeFromShim(makeCfFileUrl(p, true));
        return true;
    }
    if (symName == "_CFURLCreateWithString") {
        std::string s;
        readObjcStrOrCFStr(ctx, st.x[1], s);
        const bool isFile = (s.find("://") == std::string::npos || s.rfind("file://", 0) == 0);
        if (s.rfind("file://", 0) == 0) s = s.substr(7);
        ctx.cpu.resumeFromShim(makeCfFileUrl(s, isFile));
        return true;
    }
    if (symName == "_CFURLCreateCopyAppendingPathComponent") {
        std::string p, comp;
        uint64_t isFile = 1;
        readCfUrlPath(st.x[1], p, isFile);
        readObjcStrOrCFStr(ctx, st.x[2], comp);
        if (!p.empty() && p.back() != '/' && !comp.empty() && comp.front() != '/') {
            p.push_back('/');
        } else if (!p.empty() && p.back() == '/' && !comp.empty() && comp.front() == '/') {
            comp.erase(0, 1);
        }
        p += comp;
        ctx.cpu.resumeFromShim(makeCfFileUrl(p, isFile != 0));
        return true;
    }
    if (symName == "_CFURLCreateCopyAppendingPathExtension") {
        std::string p, ext;
        uint64_t isFile = 1;
        readCfUrlPath(st.x[1], p, isFile);
        readObjcStrOrCFStr(ctx, st.x[2], ext);
        if (!ext.empty()) p += "." + ext;
        ctx.cpu.resumeFromShim(makeCfFileUrl(p, isFile != 0));
        return true;
    }
    if (symName == "_CFURLCreateCopyDeletingLastPathComponent") {
        std::string p;
        uint64_t isFile = 1;
        readCfUrlPath(st.x[1], p, isFile);
        while (p.size() > 1 && p.back() == '/') p.pop_back();
        const size_t sl = p.find_last_of('/');
        const std::string parent = (sl == std::string::npos) ? "" : (sl == 0 ? "/" : p.substr(0, sl));
        ctx.cpu.resumeFromShim(makeCfFileUrl(parent, isFile != 0));
        return true;
    }
    if (symName == "_CFURLCopyLastPathComponent") {
        std::string p;
        uint64_t isFile = 1;
        readCfUrlPath(st.x[0], p, isFile);
        while (p.size() > 1 && p.back() == '/') p.pop_back();
        const size_t sl = p.find_last_of('/');
        ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(sl != std::string::npos ? p.substr(sl + 1) : p));
        return true;
    }
    if (symName == "_CFURLCopyPathExtension") {
        std::string p;
        uint64_t isFile = 1;
        readCfUrlPath(st.x[0], p, isFile);
        while (p.size() > 1 && p.back() == '/') p.pop_back();
        const size_t sl = p.find_last_of('/');
        const size_t dot = p.find_last_of('.');
        const std::string ext = (dot != std::string::npos && (sl == std::string::npos || dot > sl))
            ? p.substr(dot + 1) : "";
        ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(ext));
        return true;
    }
    if (symName == "_CFURLCopyScheme") {
        std::string p;
        uint64_t isFile = 1;
        readCfUrlPath(st.x[0], p, isFile);
        const size_t pos = p.find("://");
        const std::string sch = (pos != std::string::npos) ? p.substr(0, pos) : (isFile ? "file" : "");
        ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(sch));
        return true;
    }
    if (symName == "_CFURLCopyHostName") {
        std::string p, host;
        uint64_t isFile = 1;
        readCfUrlPath(st.x[0], p, isFile);
        const size_t pos = p.find("://");
        if (pos != std::string::npos) {
            const size_t start = pos + 3u;
            const size_t end = p.find_first_of("/:?#", start);
            host = p.substr(start, end == std::string::npos ? std::string::npos : (end - start));
        }
        ctx.cpu.resumeFromShim(host.empty() ? 0ULL : ctx.runtime.createStringObject(host));
        return true;
    }
    if (symName == "_CFURLHasDirectoryPath") {
        std::string p;
        uint64_t isFile = 1;
        readCfUrlPath(st.x[0], p, isFile);
        bool isDir = (!p.empty() && p.back() == '/');
        if (!isDir && isFile != 0 && isSafeBundlePath(ctx, p)) {
            struct stat sb{};
            isDir = (::stat(p.c_str(), &sb) == 0 && S_ISDIR(sb.st_mode));
        }
        ctx.cpu.resumeFromShim(isDir ? 1ULL : 0ULL);
        return true;
    }
    if (symName == "_CFURLResourceIsReachable") {
        std::string p;
        uint64_t isFile = 1;
        readCfUrlPath(st.x[0], p, isFile);
        bool ok = false;
        if (isFile != 0 && isSafeBundlePath(ctx, p)) {
            struct stat sb{};
            ok = (::stat(p.c_str(), &sb) == 0);
        }
        ctx.cpu.resumeFromShim(ok ? 1ULL : 0ULL);
        return true;
    }
    if (symName == "_CFStringCreateWithCString" || symName == "_CFStringCreateCopy") {
        if (symName == "_CFStringCreateCopy") {
            ctx.cpu.resumeFromShim(st.x[1]);
        } else {
            const std::string s = readGuestCStr(mem, memSize, st.x[1], 1024);
            ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(s));
        }
        return true;
    }
    if (symName == "_CFStringCreateWithBytes") {
        const uint64_t buf = st.x[1];
        const int64_t numBytes = static_cast<int64_t>(st.x[2]);
        std::string s;
        if (numBytes > 0 && numBytes <= 65536 && inGuestRange(buf, static_cast<uint64_t>(numBytes), memSize)) {
            s.assign(reinterpret_cast<const char*>(mem + buf), static_cast<size_t>(numBytes));
        }
        ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(s));
        return true;
    }
    if (symName == "_CFStringCreateWithFormat" || symName == "_CFStringCreateWithFormatAndArguments") {
        std::string fmt;
        readObjcStrOrCFStr(ctx, st.x[2], fmt);
        ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(formatObjcStringWithStackArgs(ctx, fmt)));
        return true;
    }
    if (symName == "_CFStringHasPrefix" || symName == "_CFStringHasSuffix") {
        std::string a, b;
        const bool ha = readObjcStrOrCFStr(ctx, st.x[0], a);
        const bool hb = readObjcStrOrCFStr(ctx, st.x[1], b);
        bool match = false;
        if (ha && hb) {
            match = (symName == "_CFStringHasPrefix")
                ? (a.rfind(b, 0) == 0)
                : (a.size() >= b.size() && a.compare(a.size() - b.size(), b.size(), b) == 0);
        }
        ctx.cpu.resumeFromShim(match ? 1ULL : 0ULL);
        return true;
    }
    if (symName == "_CFStringCompare") {
        std::string a, b;
        readObjcStrOrCFStr(ctx, st.x[0], a);
        readObjcStrOrCFStr(ctx, st.x[1], b);
        const int cmp = a.compare(b);
        const int64_t res = (cmp < 0) ? -1 : (cmp > 0 ? 1 : 0);
        ctx.cpu.resumeFromShim(static_cast<uint64_t>(res));
        return true;
    }
    if (symName == "_CFStringGetMaximumSizeForEncoding") {
        const uint64_t len = st.x[0];
        const uint64_t safeLen = (len > 0x0FFFFFFFULL) ? 0x0FFFFFFFULL : len;
        ctx.cpu.resumeFromShim(safeLen * 4ULL + 1ULL);
        return true;
    }

    // === Filesystem / Stdio (real read-only path checks, honest logging) ===
    if (symName == "_getcwd") {
        const std::string& p = ctx.runtime.appBundlePath();
        const uint64_t buf = st.x[0];
        const size_t sz = static_cast<size_t>(st.x[1]);
        if (buf != 0 && sz > p.size() && buf + sz <= memSize) {
            std::memcpy(mem + buf, p.c_str(), p.size() + 1);
            ctx.cpu.resumeFromShim(buf);
            return true;
        }
        ctx.cpu.resumeFromShim(0);
        return true;
    }
    if (symName == "_stat" || symName == "_lstat") {
        const std::string p = readGuestCStr(mem, memSize, st.x[0], 1024);
        const uint64_t stBuf = st.x[1];
        struct stat hostSt{};
        int rc = -1;
        if (isSafeBundlePath(ctx, p)) {
            rc = (symName == "_lstat") ? ::lstat(p.c_str(), &hostSt) : ::stat(p.c_str(), &hostSt);
            if (rc != 0) setGuestErrno(ctx, errno);
        } else {
            setGuestErrno(ctx, ENOENT);
        }
        if (rc == 0) writeDarwinStat(mem, memSize, stBuf, hostSt);
        ctx.cpu.resumeFromShim(rc == 0 ? 0ULL : static_cast<uint64_t>(-1));
        return true;
    }
    if (symName == "_fopen") {
        const std::string p = readGuestCStr(mem, memSize, st.x[0], 1024);
        const std::string rawMode = readGuestCStr(mem, memSize, st.x[1], 16);
        bool wantsWrite = false;
        std::string safeMode;
        if (!validateFopenMode(rawMode, wantsWrite, safeMode)) {
            gVfsFopenFail++;
            setGuestErrno(ctx, EINVAL);
            if (gVfsFopenLogs < kVfsLogLimit) {
                logHle(ctx, "HLE _fopen(\"" + p + "\", \"" + rawMode + "\") -> NULL (invalid mode)");
                gVfsFopenLogs++;
            }
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        const bool pathAllowed = wantsWrite ? isSafeSandboxPath(ctx, p) : isSafeBundlePath(ctx, p);
        if (!pathAllowed) {
            gVfsFopenFail++;
            setGuestErrno(ctx, wantsWrite ? EROFS : ENOENT);
            if (gVfsFopenLogs < kVfsLogLimit) {
                logHle(ctx, "HLE _fopen(\"" + p + "\", \"" + safeMode + "\") -> NULL (blocked outside " +
                       (wantsWrite ? "sandbox)" : "bundle/sandbox)"));
                gVfsFopenLogs++;
            }
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (gGuestFiles.size() >= kMaxGuestHandles) {
            gVfsFopenFail++;
            setGuestErrno(ctx, EMFILE);
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        FILE* fp = std::fopen(p.c_str(), safeMode.c_str());
        if (!fp) {
            const int savedErr = errno;
            gVfsFopenFail++;
            setGuestErrno(ctx, savedErr);
            if (gVfsFopenLogs < kVfsLogLimit) {
                logHle(ctx, "HLE _fopen(\"" + p + "\", \"" + safeMode + "\") -> NULL (errno=" +
                       std::to_string(savedErr) + ")");
                gVfsFopenLogs++;
            }
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        const uint64_t tok = allocGuestFileSlot(fp, wantsWrite);
        if (tok == 0) {
            std::fclose(fp);
            gVfsFopenFail++;
            setGuestErrno(ctx, EMFILE);
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        gVfsFopenOk++;
        if (gVfsFopenLogs < kVfsLogLimit) {
            std::ostringstream oss;
            oss << "HLE _fopen(\"" << p << "\", \"" << safeMode << "\") -> 0x" << std::hex << tok;
            logHle(ctx, oss.str());
            gVfsFopenLogs++;
        } else if (gVfsFopenLogs == kVfsLogLimit) {
            logHle(ctx, "(further _fopen logs suppressed; totals at trace end)");
            gVfsFopenLogs++;
        }
        ctx.cpu.resumeFromShim(tok);
        return true;
    }
    if (symName == "_open") {
        const std::string p = readGuestCStr(mem, memSize, st.x[0], 1024);
        const uint32_t darwinFlags = static_cast<uint32_t>(st.x[1] & 0xFFFFFFFFULL);
        bool wantsWrite = false;
        const int hostFlags = translateDarwinOpenFlags(darwinFlags, wantsWrite);
        const bool pathAllowed = wantsWrite ? isSafeSandboxPath(ctx, p) : isSafeBundlePath(ctx, p);
        if (!pathAllowed) {
            gVfsOpenFail++;
            setGuestErrno(ctx, wantsWrite ? EROFS : ENOENT);
            if (gVfsOpenLogs < kVfsLogLimit) {
                std::ostringstream oss;
                oss << "HLE _open(\"" << p << "\", 0x" << std::hex << darwinFlags
                    << ") -> -1 (blocked outside " << (wantsWrite ? "sandbox)" : "bundle/sandbox)");
                logHle(ctx, oss.str());
                gVfsOpenLogs++;
            }
            ctx.cpu.resumeFromShim(static_cast<uint64_t>(-1));
            return true;
        }
        if (gGuestFds.size() >= kMaxGuestHandles) {
            gVfsOpenFail++;
            setGuestErrno(ctx, EMFILE);
            ctx.cpu.resumeFromShim(static_cast<uint64_t>(-1));
            return true;
        }
        mode_t createMode = 0644;
        if ((darwinFlags & kDarwinOCreat) != 0) {
            // Darwin ARM64 passes variadic mode_t on the stack at [sp]
            if (inGuestRange(st.sp, 4, memSize)) {
                uint32_t rawMode = 0;
                std::memcpy(&rawMode, mem + st.sp, 4);
                rawMode &= 0777u;
                if (rawMode != 0) {
                    createMode = static_cast<mode_t>(rawMode | 0600u);
                }
            }
        }
        const int hostFd = ((hostFlags & O_CREAT) != 0)
            ? ::open(p.c_str(), hostFlags, createMode)
            : ::open(p.c_str(), hostFlags);
        if (hostFd < 0) {
            const int savedErr = errno;
            gVfsOpenFail++;
            setGuestErrno(ctx, savedErr);
            if (gVfsOpenLogs < kVfsLogLimit) {
                std::ostringstream oss;
                oss << "HLE _open(\"" << p << "\", 0x" << std::hex << darwinFlags
                    << ") -> -1 (errno=" << std::dec << savedErr << ")";
                logHle(ctx, oss.str());
                gVfsOpenLogs++;
            }
            ctx.cpu.resumeFromShim(static_cast<uint64_t>(-1));
            return true;
        }
        const size_t slashPos = p.find_last_of('/');
        const std::string shortLabel = (slashPos != std::string::npos) ? p.substr(slashPos + 1) : p;
        const int gfd = allocGuestFdSlot(hostFd, wantsWrite, true, shortLabel);
        if (gfd < 0) {
            ::close(hostFd);
            gVfsOpenFail++;
            setGuestErrno(ctx, EMFILE);
            ctx.cpu.resumeFromShim(static_cast<uint64_t>(-1));
            return true;
        }
        gVfsOpenOk++;
        if (gVfsOpenLogs < kVfsLogLimit) {
            struct stat hostSt{};
            const int64_t sz = (::fstat(hostFd, &hostSt) == 0) ? static_cast<int64_t>(hostSt.st_size) : -1;
            std::ostringstream oss;
            oss << "HLE _open(\"" << p << "\", 0x" << std::hex << darwinFlags
                << ") -> fd=" << std::dec << gfd << " (size=" << sz << "B"
                << (wantsWrite ? ", rw)" : ", ro)");
            logHle(ctx, oss.str());
            gVfsOpenLogs++;
        } else if (gVfsOpenLogs == kVfsLogLimit) {
            logHle(ctx, "(further _open logs suppressed; totals at trace end)");
            gVfsOpenLogs++;
        }
        ctx.cpu.resumeFromShim(static_cast<uint64_t>(static_cast<int64_t>(gfd)));
        return true;
    }
    if (symName == "_mkdir") {
        const std::string p = readGuestCStr(mem, memSize, st.x[0], 512);
        int rc = -1;
        if (isSafeSandboxPath(ctx, p)) {
            const int r = ::mkdir(p.c_str(), 0755);
            if (r == 0 || errno == EEXIST) {
                rc = 0;
            } else {
                setGuestErrno(ctx, errno);
            }
        } else {
            setGuestErrno(ctx, EROFS);
        }
        logHle(ctx, "HLE _mkdir(\"" + p + "\") -> " + std::to_string(rc));
        ctx.cpu.resumeFromShim(static_cast<uint64_t>(static_cast<int64_t>(rc)));
        return true;
    }
    if (symName == "_unlink" || symName == "_remove") {
        const std::string p = readGuestCStr(mem, memSize, st.x[0], 512);
        int rc = -1;
        if (isSafeSandboxPath(ctx, p)) {
            rc = (symName == "_unlink") ? ::unlink(p.c_str()) : ::remove(p.c_str());
            if (rc != 0) setGuestErrno(ctx, errno);
        } else {
            setGuestErrno(ctx, EROFS);
        }
        ctx.cpu.resumeFromShim(static_cast<uint64_t>(static_cast<int64_t>(rc)));
        return true;
    }
    if (symName == "_rmdir") {
        const std::string p = readGuestCStr(mem, memSize, st.x[0], 512);
        int rc = -1;
        if (isSafeSandboxPath(ctx, p)) {
            rc = ::rmdir(p.c_str());
            if (rc != 0) setGuestErrno(ctx, errno);
        } else {
            setGuestErrno(ctx, EROFS);
        }
        ctx.cpu.resumeFromShim(static_cast<uint64_t>(static_cast<int64_t>(rc)));
        return true;
    }
    if (symName == "_rename") {
        const std::string src = readGuestCStr(mem, memSize, st.x[0], 512);
        const std::string dst = readGuestCStr(mem, memSize, st.x[1], 512);
        int rc = -1;
        if (isSafeSandboxPath(ctx, src) && isSafeSandboxPath(ctx, dst)) {
            rc = ::rename(src.c_str(), dst.c_str());
            if (rc != 0) setGuestErrno(ctx, errno);
        } else {
            setGuestErrno(ctx, EROFS);
        }
        static size_t renameLogCount = 0;
        if (renameLogCount < 16u) {
            renameLogCount++;
            logHle(ctx, "HLE _rename(\"" + src + "\" -> \"" + dst + "\") -> " + std::to_string(rc));
        }
        ctx.cpu.resumeFromShim(static_cast<uint64_t>(static_cast<int64_t>(rc)));
        return true;
    }
    if (symName == "_close") {
        const int gfd = static_cast<int>(static_cast<int32_t>(st.x[0] & 0xFFFFFFFFULL));
        if (gfd >= 0 && gfd <= 2) {
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        auto it = gGuestFds.find(gfd);
        if (it == gGuestFds.end()) {
            setGuestErrno(ctx, EBADF);
            ctx.cpu.resumeFromShim(static_cast<uint64_t>(-1));
            return true;
        }
        int rc = 0;
        if (it->second.ownsHostFd && it->second.hostFd >= 0) {
            rc = ::close(it->second.hostFd);
            if (rc != 0) setGuestErrno(ctx, errno);
        }
        gGuestFds.erase(it);
        ctx.cpu.resumeFromShim(static_cast<uint64_t>(static_cast<int64_t>(rc)));
        return true;
    }
    if (symName == "_read") {
        const GuestFdEntry* entry = findGuestFd(st.x[0]);
        const uint64_t buf = st.x[1];
        const uint64_t count = st.x[2];
        if (!entry || entry->hostFd < 0) {
            setGuestErrno(ctx, EBADF);
            ctx.cpu.resumeFromShim(static_cast<uint64_t>(-1));
            return true;
        }
        if (count == 0) {
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        const uint64_t capped = std::min<uint64_t>(count, kMaxSingleIoBytes);
        if (!inGuestRange(buf, capped, memSize)) {
            setGuestErrno(ctx, EFAULT);
            ctx.cpu.resumeFromShim(static_cast<uint64_t>(-1));
            return true;
        }
        const ssize_t n = ::read(entry->hostFd, mem + buf, static_cast<size_t>(capped));
        if (n < 0) {
            setGuestErrno(ctx, errno);
            ctx.cpu.resumeFromShim(static_cast<uint64_t>(-1));
            return true;
        }
        gVfsReadCalls++;
        gVfsBytesRead += static_cast<uint64_t>(n);
        if (gVfsIoLogs < 12u) {
            std::ostringstream ios;
            ios << "HLE _read(fd=" << static_cast<int>(st.x[0]) << " \"" << entry->label
                << "\", n=" << n << "/" << count << ") head:";
            const size_t show = std::min<size_t>(8u, static_cast<size_t>(n));
            for (size_t i = 0; i < show; ++i) {
                ios << " " << std::hex << std::setw(2) << std::setfill('0') << static_cast<unsigned>(mem[buf + i]);
            }
            ios << std::setfill(' ') << std::dec;
            logHle(ctx, ios.str());
            gVfsIoLogs++;
        }
        ctx.cpu.resumeFromShim(static_cast<uint64_t>(n));
        return true;
    }
    if (symName == "_write") {
        const int rawFd = static_cast<int>(static_cast<int32_t>(st.x[0] & 0xFFFFFFFFULL));
        const uint64_t buf = st.x[1];
        const uint64_t count = st.x[2];
        if (rawFd == 1 || rawFd == 2) {
            ctx.cpu.resumeFromShim(count);
            return true;
        }
        const GuestFdEntry* entry = findGuestFd(st.x[0]);
        if (!entry || entry->hostFd < 0 || !entry->writable) {
            setGuestErrno(ctx, EBADF);
            ctx.cpu.resumeFromShim(static_cast<uint64_t>(-1));
            return true;
        }
        if (count == 0) {
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        const uint64_t capped = std::min<uint64_t>(count, kMaxSingleIoBytes);
        if (!inGuestRange(buf, capped, memSize)) {
            setGuestErrno(ctx, EFAULT);
            ctx.cpu.resumeFromShim(static_cast<uint64_t>(-1));
            return true;
        }
        const ssize_t n = ::write(entry->hostFd, mem + buf, static_cast<size_t>(capped));
        if (n < 0) {
            setGuestErrno(ctx, errno);
            ctx.cpu.resumeFromShim(static_cast<uint64_t>(-1));
            return true;
        }
        gVfsWriteCalls++;
        gVfsBytesWritten += static_cast<uint64_t>(n);
        if (n > 0) {
            static size_t anyWriteLogs = 0;
            if (anyWriteLogs < 6u) {
                anyWriteLogs++;
                logHle(ctx, "HLE _write(\"" + entry->label + "\", " + std::to_string(n) + "B)");
            }
        }
        if (n > 0 && (entry->label.find(".cfg") != std::string::npos || entry->label.find(".CFG") != std::string::npos)) {
            static size_t cfgWriteLogs = 0;
            if (cfgWriteLogs < 4u) {
                cfgWriteLogs++;
                const size_t peekN = std::min<size_t>(256u, static_cast<size_t>(n));
                std::string ascii;
                ascii.reserve(peekN);
                for (size_t pi = 0; pi < peekN; ++pi) {
                    const uint8_t ch = mem[buf + pi];
                    ascii.push_back((ch >= 32u && ch < 127u) ? static_cast<char>(ch) : (ch == '\n' || ch == '\r' || ch == '\t' ? ' ' : '.'));
                }
                logHle(ctx, "HLE _write(\"" + entry->label + "\", " + std::to_string(n) + "B) ascii=\"" + ascii + "\"");
            }
        }
        if (n > 0 && entry->label.find("GraphicsDiskCache") != std::string::npos) {
            static const char kHex[] = "0123456789abcdef";
            const size_t nBytes = static_cast<size_t>(n);
            auto formatPeek = [&](size_t startOff, size_t maxLen) -> std::string {
                const size_t peekN = std::min<size_t>(maxLen, (startOff < nBytes) ? (nBytes - startOff) : 0u);
                std::string hex;
                std::string ascii;
                hex.reserve(peekN * 3u);
                ascii.reserve(peekN);
                for (size_t pi = 0; pi < peekN; ++pi) {
                    const uint8_t ch = mem[buf + startOff + pi];
                    if (pi > 0) hex.push_back(' ');
                    hex.push_back(kHex[(ch >> 4) & 0xFu]);
                    hex.push_back(kHex[ch & 0xFu]);
                    ascii.push_back((ch >= 32u && ch < 127u) ? static_cast<char>(ch) : '.');
                }
                return hex + " | \"" + ascii + "\"";
            };
            if (gCacheWritePeekLogs < 4u) {
                gCacheWritePeekLogs++;
                logHle(ctx, "HLE cache peek \"" + entry->label + "\" (" + std::to_string(n) + "B): " + formatPeek(0u, 32u));
            }
            if (nBytes >= 16384u && gCacheWriteLargePeekLogs < 2u) {
                gCacheWriteLargePeekLogs++;
                logHle(ctx, "HLE cache large peek \"" + entry->label + "\" (" + std::to_string(n) + "B): " + formatPeek(0u, 64u));
            }
            // Scan written GraphicsDiskCache bytes for Metal library/AIR magic ("MTLB", "metallib", "air64").
            const uint8_t* ptr = mem + buf;
            for (size_t off = 0; off + 4u <= nBytes; ++off) {
                const uint8_t c0 = ptr[off];
                const char* matched = nullptr;
                if (c0 == 'M' && std::memcmp(ptr + off, "MTLB", 4u) == 0) {
                    matched = "MTLB";
                } else if (c0 == 'a' && off + 5u <= nBytes && std::memcmp(ptr + off, "air64", 5u) == 0) {
                    matched = "air64";
                } else if (c0 == 'm' && off + 8u <= nBytes && std::memcmp(ptr + off, "metallib", 8u) == 0) {
                    matched = "metallib";
                }
                if (matched != nullptr) {
                    gCacheMtlbHits++;
                    if (gCacheMtlbLogs < 4u) {
                        gCacheMtlbLogs++;
                        logHle(ctx, std::string("HLE cache MAGIC ") + matched + " in \"" + entry->label +
                               "\" @" + std::to_string(off) + "/" + std::to_string(n) + "B: " + formatPeek(off, 32u));
                    }
                    break;
                }
            }
        }
        ctx.cpu.resumeFromShim(static_cast<uint64_t>(n));
        return true;
    }
    if (symName == "_pread") {
        const GuestFdEntry* entry = findGuestFd(st.x[0]);
        const uint64_t buf = st.x[1];
        const uint64_t count = st.x[2];
        const off_t offset = static_cast<off_t>(static_cast<int64_t>(st.x[3]));
        if (!entry || entry->hostFd < 0) {
            setGuestErrno(ctx, EBADF);
            ctx.cpu.resumeFromShim(static_cast<uint64_t>(-1));
            return true;
        }
        if (count == 0) {
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        const uint64_t capped = std::min<uint64_t>(count, kMaxSingleIoBytes);
        if (!inGuestRange(buf, capped, memSize)) {
            setGuestErrno(ctx, EFAULT);
            ctx.cpu.resumeFromShim(static_cast<uint64_t>(-1));
            return true;
        }
        const ssize_t n = ::pread(entry->hostFd, mem + buf, static_cast<size_t>(capped), offset);
        if (n < 0) {
            setGuestErrno(ctx, errno);
            ctx.cpu.resumeFromShim(static_cast<uint64_t>(-1));
            return true;
        }
        gVfsReadCalls++;
        gVfsBytesRead += static_cast<uint64_t>(n);
        if (gVfsIoLogs < 12u) {
            std::ostringstream ios;
            ios << "HLE _pread(fd=" << static_cast<int>(st.x[0]) << " \"" << entry->label
                << "\", off=0x" << std::hex << static_cast<uint64_t>(offset) << std::dec
                << ", n=" << n << "/" << count << ") head:";
            const size_t show = std::min<size_t>(8u, static_cast<size_t>(n));
            for (size_t i = 0; i < show; ++i) {
                ios << " " << std::hex << std::setw(2) << std::setfill('0') << static_cast<unsigned>(mem[buf + i]);
            }
            ios << std::setfill(' ') << std::dec;
            logHle(ctx, ios.str());
            gVfsIoLogs++;
        }
        ctx.cpu.resumeFromShim(static_cast<uint64_t>(n));
        return true;
    }
    if (symName == "_pwrite") {
        const GuestFdEntry* entry = findGuestFd(st.x[0]);
        const uint64_t buf = st.x[1];
        const uint64_t count = st.x[2];
        const off_t offset = static_cast<off_t>(static_cast<int64_t>(st.x[3]));
        if (!entry || entry->hostFd < 0 || !entry->writable) {
            setGuestErrno(ctx, EBADF);
            ctx.cpu.resumeFromShim(static_cast<uint64_t>(-1));
            return true;
        }
        if (count == 0) {
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        const uint64_t capped = std::min<uint64_t>(count, kMaxSingleIoBytes);
        if (!inGuestRange(buf, capped, memSize)) {
            setGuestErrno(ctx, EFAULT);
            ctx.cpu.resumeFromShim(static_cast<uint64_t>(-1));
            return true;
        }
        const ssize_t n = ::pwrite(entry->hostFd, mem + buf, static_cast<size_t>(capped), offset);
        if (n < 0) {
            setGuestErrno(ctx, errno);
            ctx.cpu.resumeFromShim(static_cast<uint64_t>(-1));
            return true;
        }
        gVfsWriteCalls++;
        gVfsBytesWritten += static_cast<uint64_t>(n);
        if (n > 0) {
            static size_t anyPwriteLogs = 0;
            static size_t cfgPwriteLogs = 0;
            const bool isCfg = (entry->label.find(".cfg") != std::string::npos ||
                                entry->label.find(".CFG") != std::string::npos);
            const bool logGeneral = (anyPwriteLogs < 8u);
            const bool logCfg = (isCfg && cfgPwriteLogs < 4u);
            if (logGeneral || logCfg) {
                if (logGeneral) anyPwriteLogs++;
                if (logCfg) cfgPwriteLogs++;
                std::ostringstream pws;
                pws << "HLE _pwrite(\"" << entry->label << "\", off=0x" << std::hex << static_cast<uint64_t>(offset)
                    << std::dec << ", " << n << "B)";
                if (isCfg) {
                    const size_t peekN = std::min<size_t>(256u, static_cast<size_t>(n));
                    std::string ascii;
                    ascii.reserve(peekN);
                    for (size_t pi = 0; pi < peekN; ++pi) {
                        const uint8_t ch = mem[buf + pi];
                        ascii.push_back((ch >= 32u && ch < 127u) ? static_cast<char>(ch) : (ch == '\n' || ch == '\r' || ch == '\t' ? ' ' : '.'));
                    }
                    pws << " ascii=\"" << ascii << "\"";
                }
                logHle(ctx, pws.str());
            }
        }
        ctx.cpu.resumeFromShim(static_cast<uint64_t>(n));
        return true;
    }
    if (symName == "_lseek") {
        const GuestFdEntry* entry = findGuestFd(st.x[0]);
        const off_t offset = static_cast<off_t>(static_cast<int64_t>(st.x[1]));
        const int whence = static_cast<int>(static_cast<int32_t>(st.x[2] & 0xFFFFFFFFULL));
        if (!entry || entry->hostFd < 0) {
            setGuestErrno(ctx, EBADF);
            ctx.cpu.resumeFromShim(static_cast<uint64_t>(-1));
            return true;
        }
        if (whence != SEEK_SET && whence != SEEK_CUR && whence != SEEK_END) {
            setGuestErrno(ctx, EINVAL);
            ctx.cpu.resumeFromShim(static_cast<uint64_t>(-1));
            return true;
        }
        gVfsSeekCalls++;
        const off_t pos = ::lseek(entry->hostFd, offset, whence);
        if (pos < 0) {
            setGuestErrno(ctx, errno);
            ctx.cpu.resumeFromShim(static_cast<uint64_t>(-1));
            return true;
        }
        if (gVfsIoLogs < 12u) {
            std::ostringstream ios;
            ios << "HLE _lseek(fd=" << static_cast<int>(st.x[0]) << " \"" << entry->label
                << "\", off=0x" << std::hex << static_cast<uint64_t>(offset) << std::dec
                << ", w=" << whence << ") -> 0x" << std::hex << static_cast<uint64_t>(pos) << std::dec;
            logHle(ctx, ios.str());
            gVfsIoLogs++;
        }
        ctx.cpu.resumeFromShim(static_cast<uint64_t>(static_cast<int64_t>(pos)));
        return true;
    }
    if (symName == "_fstat") {
        const GuestFdEntry* entry = findGuestFd(st.x[0]);
        const uint64_t stBuf = st.x[1];
        if (!entry || entry->hostFd < 0) {
            setGuestErrno(ctx, EBADF);
            ctx.cpu.resumeFromShim(static_cast<uint64_t>(-1));
            return true;
        }
        struct stat hostSt{};
        gVfsFstatCalls++;
        if (::fstat(entry->hostFd, &hostSt) != 0) {
            setGuestErrno(ctx, errno);
            ctx.cpu.resumeFromShim(static_cast<uint64_t>(-1));
            return true;
        }
        writeDarwinStat(mem, memSize, stBuf, hostSt);
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (symName == "_fsync" || symName == "_fdatasync") {
        const GuestFdEntry* entry = findGuestFd(st.x[0]);
        if (!entry || entry->hostFd < 0) {
            setGuestErrno(ctx, EBADF);
            ctx.cpu.resumeFromShim(static_cast<uint64_t>(-1));
            return true;
        }
        const int rc = (symName == "_fsync") ? ::fsync(entry->hostFd) : ::fdatasync(entry->hostFd);
        if (rc != 0) setGuestErrno(ctx, errno);
        ctx.cpu.resumeFromShim(static_cast<uint64_t>(static_cast<int64_t>(rc)));
        return true;
    }
    if (symName == "_ftruncate") {
        const GuestFdEntry* entry = findGuestFd(st.x[0]);
        const off_t length = static_cast<off_t>(static_cast<int64_t>(st.x[1]));
        if (!entry || entry->hostFd < 0 || !entry->writable || length < 0) {
            setGuestErrno(ctx, (length < 0) ? EINVAL : EBADF);
            ctx.cpu.resumeFromShim(static_cast<uint64_t>(-1));
            return true;
        }
        const int rc = ::ftruncate(entry->hostFd, length);
        if (rc != 0) setGuestErrno(ctx, errno);
        ctx.cpu.resumeFromShim(static_cast<uint64_t>(static_cast<int64_t>(rc)));
        return true;
    }
    if (symName == "_fclose") {
        auto it = gGuestFiles.find(st.x[0]);
        if (it == gGuestFiles.end()) {
            setGuestErrno(ctx, EBADF);
            ctx.cpu.resumeFromShim(static_cast<uint64_t>(-1));
            return true;
        }
        if (it->second.linkedGuestFd >= kGuestFdBase) {
            gGuestFds.erase(it->second.linkedGuestFd);
        }
        const int rc = it->second.fp ? std::fclose(it->second.fp) : 0;
        if (rc != 0) setGuestErrno(ctx, errno);
        gGuestFiles.erase(it);
        ctx.cpu.resumeFromShim(static_cast<uint64_t>(static_cast<int64_t>(rc)));
        return true;
    }
    if (symName == "_fflush") {
        if (st.x[0] == 0) {
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        GuestFileEntry* entry = findGuestFile(st.x[0]);
        if (!entry || !entry->fp) {
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        const int rc = std::fflush(entry->fp);
        if (rc != 0) setGuestErrno(ctx, errno);
        ctx.cpu.resumeFromShim(static_cast<uint64_t>(static_cast<int64_t>(rc)));
        return true;
    }
    if (symName == "_fread") {
        const uint64_t buf = st.x[0];
        const uint64_t elemSize = st.x[1];
        const uint64_t nmemb = st.x[2];
        GuestFileEntry* entry = findGuestFile(st.x[3]);
        if (!entry || !entry->fp) {
            setGuestErrno(ctx, EBADF);
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (elemSize == 0 || nmemb == 0) {
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (nmemb > kMaxSingleIoBytes / elemSize) {
            setGuestErrno(ctx, EINVAL);
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        const uint64_t totalBytes = elemSize * nmemb;
        if (!inGuestRange(buf, totalBytes, memSize)) {
            setGuestErrno(ctx, EFAULT);
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        const size_t items = std::fread(mem + buf, static_cast<size_t>(elemSize), static_cast<size_t>(nmemb), entry->fp);
        gVfsReadCalls++;
        gVfsBytesRead += static_cast<uint64_t>(items) * elemSize;
        ctx.cpu.resumeFromShim(static_cast<uint64_t>(items));
        return true;
    }
    if (symName == "_fwrite") {
        const uint64_t buf = st.x[0];
        const uint64_t elemSize = st.x[1];
        const uint64_t nmemb = st.x[2];
        GuestFileEntry* entry = findGuestFile(st.x[3]);
        if (!entry || !entry->fp || !entry->writable) {
            setGuestErrno(ctx, EBADF);
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (elemSize == 0 || nmemb == 0) {
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (nmemb > kMaxSingleIoBytes / elemSize) {
            setGuestErrno(ctx, EINVAL);
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        const uint64_t totalBytes = elemSize * nmemb;
        if (!inGuestRange(buf, totalBytes, memSize)) {
            setGuestErrno(ctx, EFAULT);
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        const size_t items = std::fwrite(mem + buf, static_cast<size_t>(elemSize), static_cast<size_t>(nmemb), entry->fp);
        gVfsWriteCalls++;
        gVfsBytesWritten += static_cast<uint64_t>(items) * elemSize;
        ctx.cpu.resumeFromShim(static_cast<uint64_t>(items));
        return true;
    }
    if (symName == "_fseek" || symName == "_fseeko") {
        GuestFileEntry* entry = findGuestFile(st.x[0]);
        const off_t offset = static_cast<off_t>(static_cast<int64_t>(st.x[1]));
        const int whence = static_cast<int>(static_cast<int32_t>(st.x[2] & 0xFFFFFFFFULL));
        if (!entry || !entry->fp) {
            setGuestErrno(ctx, EBADF);
            ctx.cpu.resumeFromShim(static_cast<uint64_t>(-1));
            return true;
        }
        if (whence != SEEK_SET && whence != SEEK_CUR && whence != SEEK_END) {
            setGuestErrno(ctx, EINVAL);
            ctx.cpu.resumeFromShim(static_cast<uint64_t>(-1));
            return true;
        }
        gVfsSeekCalls++;
        const int rc = ::fseeko(entry->fp, offset, whence);
        if (rc != 0) setGuestErrno(ctx, errno);
        ctx.cpu.resumeFromShim(static_cast<uint64_t>(static_cast<int64_t>(rc)));
        return true;
    }
    if (symName == "_ftell" || symName == "_ftello") {
        GuestFileEntry* entry = findGuestFile(st.x[0]);
        if (!entry || !entry->fp) {
            setGuestErrno(ctx, EBADF);
            ctx.cpu.resumeFromShim(static_cast<uint64_t>(-1));
            return true;
        }
        const off_t pos = ::ftello(entry->fp);
        if (pos < 0) setGuestErrno(ctx, errno);
        ctx.cpu.resumeFromShim(static_cast<uint64_t>(static_cast<int64_t>(pos)));
        return true;
    }
    if (symName == "_feof") {
        GuestFileEntry* entry = findGuestFile(st.x[0]);
        ctx.cpu.resumeFromShim((entry && entry->fp) ? static_cast<uint64_t>(std::feof(entry->fp)) : 1ULL);
        return true;
    }
    if (symName == "_ferror") {
        GuestFileEntry* entry = findGuestFile(st.x[0]);
        ctx.cpu.resumeFromShim((entry && entry->fp) ? static_cast<uint64_t>(std::ferror(entry->fp)) : 1ULL);
        return true;
    }
    if (symName == "_clearerr") {
        GuestFileEntry* entry = findGuestFile(st.x[0]);
        if (entry && entry->fp) std::clearerr(entry->fp);
        ctx.cpu.resumeFromShim(0);
        return true;
    }
    if (symName == "_fgets") {
        const uint64_t buf = st.x[0];
        const int rawSz = static_cast<int>(static_cast<int32_t>(st.x[1] & 0xFFFFFFFFULL));
        GuestFileEntry* entry = findGuestFile(st.x[2]);
        if (!entry || !entry->fp || rawSz <= 0) {
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        const int cappedSz = std::min<int>(rawSz, 1024 * 1024);
        if (!inGuestRange(buf, static_cast<uint64_t>(cappedSz), memSize)) {
            setGuestErrno(ctx, EFAULT);
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        char* got = std::fgets(reinterpret_cast<char*>(mem + buf), cappedSz, entry->fp);
        if (!got) {
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        gVfsReadCalls++;
        gVfsBytesRead += static_cast<uint64_t>(strnlen(got, static_cast<size_t>(cappedSz)));
        ctx.cpu.resumeFromShim(buf);
        return true;
    }
    if (symName == "_fgetc") {
        GuestFileEntry* entry = findGuestFile(st.x[0]);
        if (!entry || !entry->fp) {
            ctx.cpu.resumeFromShim(static_cast<uint64_t>(-1));
            return true;
        }
        const int c = std::fgetc(entry->fp);
        if (c != EOF) {
            gVfsReadCalls++;
            gVfsBytesRead++;
        }
        ctx.cpu.resumeFromShim(static_cast<uint64_t>(static_cast<int64_t>(c)));
        return true;
    }
    if (symName == "_fputc") {
        const int ch = static_cast<int>(static_cast<int32_t>(st.x[0] & 0xFFFFFFFFULL));
        GuestFileEntry* entry = findGuestFile(st.x[1]);
        if (!entry || !entry->fp || !entry->writable) {
            ctx.cpu.resumeFromShim(static_cast<uint64_t>(-1));
            return true;
        }
        const int rc = std::fputc(ch, entry->fp);
        if (rc != EOF) {
            gVfsWriteCalls++;
            gVfsBytesWritten++;
        }
        ctx.cpu.resumeFromShim(static_cast<uint64_t>(static_cast<int64_t>(rc)));
        return true;
    }
    if (symName == "_fputs") {
        const std::string s = readGuestCStr(mem, memSize, st.x[0], 65536);
        GuestFileEntry* entry = findGuestFile(st.x[1]);
        if (!entry || !entry->fp || !entry->writable) {
            ctx.cpu.resumeFromShim(static_cast<uint64_t>(-1));
            return true;
        }
        const int rc = std::fputs(s.c_str(), entry->fp);
        if (rc != EOF) {
            gVfsWriteCalls++;
            gVfsBytesWritten += static_cast<uint64_t>(s.size());
        }
        ctx.cpu.resumeFromShim(static_cast<uint64_t>(static_cast<int64_t>(rc)));
        return true;
    }
    if (symName == "_fileno") {
        GuestFileEntry* entry = findGuestFile(st.x[0]);
        if (!entry || !entry->fp) {
            setGuestErrno(ctx, EBADF);
            ctx.cpu.resumeFromShim(static_cast<uint64_t>(-1));
            return true;
        }
        if (entry->linkedGuestFd >= kGuestFdBase) {
            ctx.cpu.resumeFromShim(static_cast<uint64_t>(static_cast<int64_t>(entry->linkedGuestFd)));
            return true;
        }
        const int hostFd = ::fileno(entry->fp);
        if (hostFd < 0) {
            setGuestErrno(ctx, EBADF);
            ctx.cpu.resumeFromShim(static_cast<uint64_t>(-1));
            return true;
        }
        const int gfd = allocGuestFdSlot(hostFd, entry->writable, false);
        if (gfd < 0) {
            setGuestErrno(ctx, EMFILE);
            ctx.cpu.resumeFromShim(static_cast<uint64_t>(-1));
            return true;
        }
        entry->linkedGuestFd = gfd;
        ctx.cpu.resumeFromShim(static_cast<uint64_t>(static_cast<int64_t>(gfd)));
        return true;
    }
    if (symName == "_chdir" || symName == "_puts" || symName == "_putchar" ||
        symName == "_printf" || symName == "_fprintf") {
        ctx.cpu.resumeFromShim(0);
        return true;
    }

    // === Mach / Thread / Task / Host / VM / QoS / Semaphores ===
    if (symName == "_pthread_mach_thread_np" || symName == "_mach_thread_self") {
        ctx.cpu.resumeFromShim(ctx.currentMachThreadId);
        return true;
    }
    if (symName == "_pthread_from_mach_thread_np") {
        if (ctx.currentPthreadHandle != 0) {
            ctx.cpu.resumeFromShim(ctx.currentPthreadHandle);
            return true;
        }
        if (ctx.cachedMainThread == 0) {
            ctx.cachedMainThread = ctx.runtime.getOrCreateSingleton("NSThread");
        }
        ctx.cpu.resumeFromShim(ctx.cachedMainThread);
        return true;
    }
    if (symName == "_mach_port_allocate") {
        static uint32_t nextPort = 0x200u;
        const uint64_t nameOut = st.x[2];
        if (nameOut != 0 && nameOut + 4 <= memSize) {
            const uint32_t p = nextPort++;
            std::memcpy(mem + nameOut, &p, 4);
        }
        ctx.cpu.resumeFromShim(0);
        return true;
    }
    if (symName == "_mach_port_deallocate" || symName == "_mach_port_insert_right" ||
        symName == "_mach_port_mod_refs" || symName == "_mach_port_destroy" ||
        symName == "_thread_policy_set" || symName == "_thread_policy_get" ||
        symName == "_thread_info" || symName == "_semaphore_wait" ||
        symName == "_semaphore_timedwait" || symName == "_semaphore_signal" ||
        symName == "_semaphore_signal_all" || symName == "_semaphore_destroy") {
        ctx.cpu.resumeFromShim(0);
        return true;
    }
    if (symName == "_semaphore_create") {
        static uint32_t nextSem = 0x400u;
        const uint64_t semOut = st.x[1];
        if (semOut != 0 && semOut + 4 <= memSize) {
            const uint32_t s = nextSem++;
            std::memcpy(mem + semOut, &s, 4);
        }
        ctx.cpu.resumeFromShim(0);
        return true;
    }
    if (symName == "_host_page_size") {
        const uint64_t outPtr = st.x[1];
        if (outPtr != 0 && outPtr + 8 <= memSize) {
            const uint64_t pg = 16384ULL;
            std::memcpy(mem + outPtr, &pg, 8);
        }
        ctx.cpu.resumeFromShim(0);
        return true;
    }
    if (symName == "_host_info" || symName == "_host_statistics" || symName == "_host_statistics64" ||
        symName == "_task_info") {
        const uint64_t infoOut = st.x[2];
        const uint64_t countPtr = st.x[3];
        if (infoOut != 0 && countPtr != 0 && countPtr + 4 <= memSize) {
            uint32_t cnt = 0;
            std::memcpy(&cnt, mem + countPtr, 4);
            const size_t bytes = std::min<size_t>(static_cast<size_t>(cnt) * 4u, 512u);
            if (bytes > 0 && infoOut + bytes <= memSize) {
                std::memset(mem + infoOut, 0, bytes);
            }
            // Populate basic host_basic_info (flavor=1): max_cpus(0), avail_cpus(1), memory_size(2..3)
            if (symName == "_host_info" && bytes >= 16 && infoOut + 16 <= memSize) {
                const uint32_t cpus = static_cast<uint32_t>(std::max<int64_t>(1, getRealCpuCount()));
                const uint64_t memBytes = getRealPhysMemory();
                const uint32_t mem32 = static_cast<uint32_t>(std::min<uint64_t>(memBytes, 0xFFFFFFFFULL));
                std::memcpy(mem + infoOut + 0, &cpus, 4);
                std::memcpy(mem + infoOut + 4, &cpus, 4);
                std::memcpy(mem + infoOut + 8, &mem32, 4);
            }
        }
        ctx.cpu.resumeFromShim(0);
        return true;
    }
    if (symName == "_task_threads") {
        const uint64_t listOut = st.x[1];
        const uint64_t countOut = st.x[2];
        const uint64_t arr = allocGuestHeap(ctx, 16ULL, true);
        if (arr != 0 && arr + 4 <= memSize) {
            const uint32_t mainMach = 0x102u;
            std::memcpy(mem + arr, &mainMach, 4);
        }
        if (listOut != 0 && listOut + 8 <= memSize) std::memcpy(mem + listOut, &arr, 8);
        if (countOut != 0 && countOut + 4 <= memSize) {
            const uint32_t one = 1u;
            std::memcpy(mem + countOut, &one, 4);
        }
        ctx.cpu.resumeFromShim(0);
        return true;
    }
    if (symName == "_vm_allocate" || symName == "_mach_vm_allocate") {
        const uint64_t addrPtr = st.x[1];
        const uint64_t sz = st.x[2];
        const uint64_t ptr = allocGuestHeap(ctx, sz, true, 4096ULL);
        if (ptr != 0 && inGuestRange(addrPtr, 8, memSize)) {
            std::memcpy(mem + addrPtr, &ptr, 8);
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        ctx.cpu.resumeFromShim(ptr != 0 ? 0ULL : 1ULL);
        return true;
    }
    if (symName == "_vm_deallocate" || symName == "_mach_vm_deallocate" ||
        symName == "_vm_protect" || symName == "_mach_vm_write") {
        ctx.cpu.resumeFromShim(0);
        return true;
    }
    if (symName == "_mach_vm_region" || symName == "_mach_vm_region_recurse" ||
        symName == "_mach_vm_read") {
        ctx.cpu.resumeFromShim(1ULL); // KERN_INVALID_ADDRESS
        return true;
    }
    if (symName == "_mach_error_string") {
        ctx.cpu.resumeFromShim(allocGuestCStr(ctx, "mach_ok"));
        return true;
    }
    if (symName == "_pthread_set_qos_class_self_np" || symName == "_pthread_setschedparam" ||
        symName == "_setpriority" || symName == "_pthread_yield_np") {
        ctx.cpu.resumeFromShim(0);
        return true;
    }
    if (symName == "_pthread_get_qos_class_np") {
        if (inGuestRange(st.x[1], 4, memSize)) {
            const uint32_t qosUserInteractive = 0x21u;
            std::memcpy(mem + st.x[1], &qosUserInteractive, 4);
        }
        if (inGuestRange(st.x[2], 4, memSize)) {
            const int32_t rel = 0;
            std::memcpy(mem + st.x[2], &rel, 4);
        }
        ctx.cpu.resumeFromShim(0);
        return true;
    }
    if (symName == "_pthread_getschedparam") {
        if (inGuestRange(st.x[1], 4, memSize)) {
            const int32_t pol = 0;
            std::memcpy(mem + st.x[1], &pol, 4);
        }
        if (inGuestRange(st.x[2], 4, memSize)) {
            const int32_t prio = 31;
            std::memcpy(mem + st.x[2], &prio, 4);
        }
        ctx.cpu.resumeFromShim(0);
        return true;
    }
    if (symName == "_pthread_get_stackaddr_np") {
        ctx.cpu.resumeFromShim(st.sp + 0x40000ULL);
        return true;
    }
    if (symName == "_pthread_get_stacksize_np") {
        ctx.cpu.resumeFromShim(512ULL * 1024ULL);
        return true;
    }
    if (symName == "_pthread_is_threaded_np") {
        ctx.cpu.resumeFromShim(1ULL);
        return true;
    }
    if (symName == "_qos_class_self") {
        ctx.cpu.resumeFromShim(0x21ULL); // QOS_CLASS_USER_INTERACTIVE
        return true;
    }
    if (symName == "_sched_get_priority_min") {
        ctx.cpu.resumeFromShim(15ULL);
        return true;
    }
    if (symName == "_sched_get_priority_max") {
        ctx.cpu.resumeFromShim(47ULL);
        return true;
    }
    if (symName == "_getpriority") {
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }

    // === Dyld / Dynamic Loader / ObjC Runtime Sync ===
    if (symName == "__dyld_image_count") {
        ctx.cpu.resumeFromShim(1ULL);
        return true;
    }
    if (symName == "__dyld_get_image_header") {
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (symName == "__dyld_get_image_name") {
        ctx.cpu.resumeFromShim(allocGuestCStr(ctx, ctx.runtime.appExecutablePath()));
        return true;
    }
    if (symName == "__dyld_get_image_vmaddr_slide") {
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (symName == "_dladdr") {
        const uint64_t infoOut = st.x[1];
        if (infoOut != 0 && infoOut + 32 <= memSize) {
            std::memset(mem + infoOut, 0, 32);
            const uint64_t fname = allocGuestCStr(ctx, ctx.runtime.appExecutablePath());
            std::memcpy(mem + infoOut, &fname, 8);
        }
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (symName == "_dlopen" || symName == "_dlsym" || symName == "_dlerror") {
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (symName == "_dlclose" || symName == "_objc_sync_enter" || symName == "_objc_sync_exit") {
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (symName == "_objc_getClass" || symName == "_objc_lookUpClass") {
        const std::string name = readGuestCStr(mem, memSize, st.x[0], 128);
        ctx.cpu.resumeFromShim(name.empty() ? 0ULL : ctx.runtime.getOrCreateHleClass(name));
        return true;
    }
    if (symName == "_sel_registerName" || symName == "_sel_getUid") {
        const std::string sel = readGuestCStr(mem, memSize, st.x[0], 128);
        ctx.cpu.resumeFromShim(allocGuestCStr(ctx, sel));
        return true;
    }
    if (symName == "_sel_getName") {
        ctx.cpu.resumeFromShim(st.x[0]);
        return true;
    }
    if (symName == "_object_getClass") {
        std::string cls;
        uint64_t clsPtr = 0;
        if (ctx.runtime.lookupObjectInstance(st.x[0], cls, clsPtr)) {
            ctx.cpu.resumeFromShim(clsPtr != 0 ? clsPtr : ctx.runtime.getOrCreateHleClass(cls));
            return true;
        }
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }

    // === Virtual Memory / Time / Sorting / Host / Files / Directories ===
    if (symName == "_mmap") {
        const uint64_t len = st.x[1];
        const int32_t fd = static_cast<int32_t>(st.x[4]);
        if (fd < 0 && len > 0) {
            const uint64_t ptr = allocGuestHeap(ctx, len, true, 4096ULL);
            if (ptr != 0) {
                ctx.cpu.resumeFromShim(ptr);
                return true;
            }
        }
        ctx.cpu.resumeFromShim(static_cast<uint64_t>(-1)); // MAP_FAILED
        return true;
    }
    if (symName == "_munmap" || symName == "_mprotect" || symName == "_madvise" ||
        symName == "_mlock" || symName == "_munlock" || symName == "_msync" || symName == "_mincore") {
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (symName == "_gmtime" || symName == "_gmtime_r" ||
        symName == "_localtime" || symName == "_localtime_r") {
        const bool isReentrant = (symName == "_gmtime_r" || symName == "_localtime_r");
        const bool isGm = (symName == "_gmtime" || symName == "_gmtime_r");
        time_t tv = 0;
        if (inGuestRange(st.x[0], 8, memSize)) {
            int64_t raw = 0;
            std::memcpy(&raw, mem + st.x[0], 8);
            tv = static_cast<time_t>(raw);
        }
        struct tm hostTm{};
        struct tm* ok = isGm ? ::gmtime_r(&tv, &hostTm) : ::localtime_r(&tv, &hostTm);
        if (!ok) {
            ctx.cpu.resumeFromShim(0ULL);
            return true;
        }
        const uint64_t outPtr = isReentrant ? st.x[1] : allocGuestHeap(ctx, 64ULL, true);
        if (outPtr != 0 && outPtr + 56 <= memSize) {
            std::memset(mem + outPtr, 0, 56);
            const int32_t fields[9] = {
                hostTm.tm_sec, hostTm.tm_min, hostTm.tm_hour,
                hostTm.tm_mday, hostTm.tm_mon, hostTm.tm_year,
                hostTm.tm_wday, hostTm.tm_yday, hostTm.tm_isdst
            };
            std::memcpy(mem + outPtr, fields, sizeof(fields));
            const int64_t gmtOff = static_cast<int64_t>(hostTm.tm_gmtoff);
            std::memcpy(mem + outPtr + 40, &gmtOff, 8);
            const uint64_t zonePtr = allocGuestCStr(ctx, hostTm.tm_zone ? hostTm.tm_zone : "UTC");
            std::memcpy(mem + outPtr + 48, &zonePtr, 8);
        }
        ctx.cpu.resumeFromShim(outPtr);
        return true;
    }
    if (symName == "_mktime") {
        struct tm hostTm{};
        if (inGuestRange(st.x[0], 36, memSize)) {
            int32_t fields[9]{};
            std::memcpy(fields, mem + st.x[0], sizeof(fields));
            hostTm.tm_sec = fields[0];
            hostTm.tm_min = fields[1];
            hostTm.tm_hour = fields[2];
            hostTm.tm_mday = fields[3];
            hostTm.tm_mon = fields[4];
            hostTm.tm_year = fields[5];
            hostTm.tm_wday = fields[6];
            hostTm.tm_yday = fields[7];
            hostTm.tm_isdst = fields[8];
        }
        const time_t t = ::mktime(&hostTm);
        ctx.cpu.resumeFromShim(static_cast<uint64_t>(static_cast<int64_t>(t)));
        return true;
    }
    if (symName == "_strftime") {
        const uint64_t buf = st.x[0];
        const size_t maxSz = static_cast<size_t>(st.x[1]);
        const std::string fmt = readGuestCStr(mem, memSize, st.x[2], 256);
        struct tm hostTm{};
        if (inGuestRange(st.x[3], 36, memSize)) {
            int32_t fields[9]{};
            std::memcpy(fields, mem + st.x[3], sizeof(fields));
            hostTm.tm_sec = fields[0];
            hostTm.tm_min = fields[1];
            hostTm.tm_hour = fields[2];
            hostTm.tm_mday = fields[3];
            hostTm.tm_mon = fields[4];
            hostTm.tm_year = fields[5];
            hostTm.tm_wday = fields[6];
            hostTm.tm_yday = fields[7];
            hostTm.tm_isdst = fields[8];
        }
        if (buf != 0 && maxSz > 0 && maxSz <= 4096 && buf + maxSz <= memSize) {
            const size_t written = ::strftime(reinterpret_cast<char*>(mem + buf), maxSz, fmt.c_str(), &hostTm);
            ctx.cpu.resumeFromShim(static_cast<uint64_t>(written));
            return true;
        }
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (symName == "_tzset") {
        ::tzset();
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (symName == "_difftime") {
        const double d = ::difftime(static_cast<time_t>(static_cast<int64_t>(st.x[0])),
                                    static_cast<time_t>(static_cast<int64_t>(st.x[1])));
        setDoubleRet(ctx, d);
        return true;
    }
    if (symName == "_clock") {
        ctx.cpu.resumeFromShim(static_cast<uint64_t>(::clock()));
        return true;
    }
    if (symName == "_qsort" || symName == "_qsort_b") {
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (symName == "_bsearch") {
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (symName == "_ffs") {
        const uint32_t v = static_cast<uint32_t>(st.x[0]);
        ctx.cpu.resumeFromShim(v == 0 ? 0ULL : static_cast<uint64_t>(__builtin_ctz(v) + 1));
        return true;
    }
    if (symName == "_fls") {
        const uint32_t v = static_cast<uint32_t>(st.x[0]);
        ctx.cpu.resumeFromShim(v == 0 ? 0ULL : static_cast<uint64_t>(32 - __builtin_clz(v)));
        return true;
    }
    if (symName == "_gethostname") {
        const uint64_t buf = st.x[0];
        const size_t len = static_cast<size_t>(st.x[1]);
        const std::string host = "localhost";
        if (buf != 0 && len > host.size() && buf + len <= memSize) {
            std::memcpy(mem + buf, host.c_str(), host.size() + 1);
            ctx.cpu.resumeFromShim(0ULL);
            return true;
        }
        ctx.cpu.resumeFromShim(static_cast<uint64_t>(-1));
        return true;
    }
    if (symName == "_getpwuid" || symName == "_opendir" || symName == "_readdir" ||
        symName == "_tmpnam") {
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (symName == "_readdir_r") {
        if (inGuestRange(st.x[2], 8, memSize)) {
            const uint64_t z = 0;
            std::memcpy(mem + st.x[2], &z, 8);
        }
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (symName == "_closedir" || symName == "_rewinddir" || symName == "_umask" ||
        symName == "_flock" || symName == "_truncate") {
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (symName == "_realpath") {
        const std::string p = readGuestCStr(mem, memSize, st.x[0], 1024);
        const uint64_t outBuf = (st.x[1] != 0) ? st.x[1] : allocGuestHeap(ctx, p.size() + 16ULL, true);
        if (!p.empty() && outBuf != 0 && outBuf + p.size() + 1 <= memSize) {
            std::memcpy(mem + outBuf, p.c_str(), p.size() + 1);
            ctx.cpu.resumeFromShim(outBuf);
            return true;
        }
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (symName == "_dirname") {
        std::string p = readGuestCStr(mem, memSize, st.x[0], 1024);
        while (p.size() > 1 && p.back() == '/') p.pop_back();
        const size_t slash = p.rfind('/');
        const std::string dir = (slash == std::string::npos) ? "." : (slash == 0 ? "/" : p.substr(0, slash));
        ctx.cpu.resumeFromShim(allocGuestCStr(ctx, dir));
        return true;
    }
    if (symName == "_basename") {
        std::string p = readGuestCStr(mem, memSize, st.x[0], 1024);
        while (p.size() > 1 && p.back() == '/') p.pop_back();
        const size_t slash = p.rfind('/');
        const std::string base = (slash == std::string::npos) ? p : p.substr(slash + 1);
        ctx.cpu.resumeFromShim(allocGuestCStr(ctx, base.empty() ? "/" : base));
        return true;
    }
    if (symName == "_fnmatch") {
        const std::string pat = readGuestCStr(mem, memSize, st.x[0], 256);
        const std::string str = readGuestCStr(mem, memSize, st.x[1], 1024);
        ctx.cpu.resumeFromShim(pat == str ? 0ULL : 1ULL);
        return true;
    }
    if (symName == "_fstatfs" || symName == "_statfs" ||
        symName == "_statvfs" || symName == "_fstatvfs" || symName == "_fcntl" ||
        symName == "_ioctl" || symName == "_mkstemp") {
        ctx.cpu.resumeFromShim(static_cast<uint64_t>(-1));
        return true;
    }

    // === CoreFoundation RunLoop / Locale / Collections / Data / UUID ===
    if (symName == "_CFRunLoopGetCurrent" || symName == "_CFRunLoopGetMain") {
        ctx.cpu.resumeFromShim(ctx.runtime.getOrCreateSingleton("NSRunLoop"));
        return true;
    }
    if (symName == "_CFRunLoopRunInMode") {
        ctx.cpu.resumeFromShim(3ULL); // kCFRunLoopRunTimedOut
        return true;
    }
    if (symName == "_CFRunLoopStop" || symName == "_CFRunLoopWakeUp" ||
        symName == "_CFRunLoopAddSource" || symName == "_CFRunLoopRemoveSource" ||
        symName == "_CFRunLoopAddObserver" || symName == "_CFRunLoopRemoveObserver" ||
        symName == "_CFRunLoopAddTimer" || symName == "_CFRunLoopRemoveTimer" ||
        symName == "_CFShow") {
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (symName == "_CFPreferencesCopyAppValue") {
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (symName == "_CFPreferencesGetAppBooleanValue") {
        if (st.x[2] != 0 && st.x[2] < memSize) mem[st.x[2]] = 0;
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (symName == "_CFTimeZoneCopyDefault" || symName == "_CFTimeZoneCopySystem") {
        ctx.cpu.resumeFromShim(ctx.runtime.getOrCreateSingleton("NSTimeZone"));
        return true;
    }
    if (symName == "_CFLocaleCopyCurrent") {
        ctx.cpu.resumeFromShim(ctx.runtime.getOrCreateSingleton("NSLocale"));
        return true;
    }
    if (symName == "_CFLocaleCopyPreferredLanguages") {
        const uint64_t arr = ctx.runtime.createObjectInstance("NSArray", 0);
        ctx.runtime.arrayAppend(arr, ctx.runtime.createStringObject("en-US"));
        ctx.cpu.resumeFromShim(arr);
        return true;
    }
    if (symName == "_CFLocaleGetIdentifier") {
        std::string ident;
        if (!ctx.runtime.getObjStrProp(st.x[0], "identifier", ident) || ident.empty()) ident = "en_US";
        ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(ident));
        return true;
    }
    if (symName == "_CFLocaleCreate") {
        std::string ident;
        readObjcStrOrCFStr(ctx, st.x[1], ident);
        const uint64_t h = ctx.runtime.createObjectInstance("NSLocale", 0);
        ctx.runtime.setObjStrProp(h, "identifier", ident.empty() ? "en_US" : ident);
        ctx.cpu.resumeFromShim(h);
        return true;
    }
    if (symName == "_CFLocaleGetValue") {
        std::string key;
        readObjcStrOrCFStr(ctx, st.x[1], key);
        if (key == "kCFLocaleLanguageCodeKey") { ctx.cpu.resumeFromShim(ctx.runtime.createStringObject("en")); return true; }
        if (key == "kCFLocaleCountryCodeKey") { ctx.cpu.resumeFromShim(ctx.runtime.createStringObject("US")); return true; }
        if (key == "kCFLocaleIdentifierKey") { ctx.cpu.resumeFromShim(ctx.runtime.createStringObject("en_US")); return true; }
        if (key == "kCFLocaleCurrencyCodeKey") { ctx.cpu.resumeFromShim(ctx.runtime.createStringObject("USD")); return true; }
        if (key == "kCFLocaleCurrencySymbolKey") { ctx.cpu.resumeFromShim(ctx.runtime.createStringObject("$")); return true; }
        if (key == "kCFLocaleDecimalSeparatorKey") { ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(".")); return true; }
        if (key == "kCFLocaleGroupingSeparatorKey") { ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(",")); return true; }
        if (key == "kCFLocaleCalendarKey") { ctx.cpu.resumeFromShim(ctx.runtime.getOrCreateSingleton("NSCalendar")); return true; }
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (symName == "_CFLocaleCreateComponentsFromLocaleIdentifier") {
        std::string ident;
        readObjcStrOrCFStr(ctx, st.x[1], ident);
        if (ident.empty()) ident = "en-US";
        std::string lang = "en";
        std::string country = "US";
        const size_t sep = ident.find_first_of("-_");
        if (sep != std::string::npos) {
            lang = ident.substr(0, sep);
            country = ident.substr(sep + 1);
            const size_t sep2 = country.find_first_of("-_");
            if (sep2 != std::string::npos) country = country.substr(0, sep2);
        } else {
            lang = ident;
        }
        const uint64_t dict = ctx.runtime.createObjectInstance("NSDictionary", 0);
        ctx.runtime.dictSet(dict, "kCFLocaleLanguageCodeKey", ctx.runtime.createStringObject(lang));
        ctx.runtime.dictSet(dict, "kCFLocaleCountryCodeKey", ctx.runtime.createStringObject(country));
        ctx.runtime.dictSet(dict, "kCFLocaleIdentifierKey", ctx.runtime.createStringObject(ident));
        ctx.runtime.dictSet(dict, "kCFLocaleCurrencyCodeKey", ctx.runtime.createStringObject("USD"));
        ctx.runtime.dictSet(dict, "kCFLocaleCurrencySymbolKey", ctx.runtime.createStringObject("$"));
        ctx.runtime.dictSet(dict, "kCFLocaleDecimalSeparatorKey", ctx.runtime.createStringObject("."));
        ctx.runtime.dictSet(dict, "kCFLocaleGroupingSeparatorKey", ctx.runtime.createStringObject(","));
        ctx.cpu.resumeFromShim(dict);
        return true;
    }
    if (symName == "_CFLocaleCreateCanonicalLanguageIdentifierFromString" ||
        symName == "_CFLocaleCreateCanonicalLocaleIdentifierFromString") {
        std::string ident;
        readObjcStrOrCFStr(ctx, st.x[1], ident);
        if (ident.empty()) ident = "en_US";
        std::replace(ident.begin(), ident.end(), '-', '_');
        ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(ident));
        return true;
    }
    if (symName == "_CFLocaleCopyISOLanguageCodes") {
        const uint64_t arr = ctx.runtime.createObjectInstance("NSArray", 0);
        ctx.runtime.arrayAppend(arr, ctx.runtime.createStringObject("en"));
        ctx.cpu.resumeFromShim(arr);
        return true;
    }
    if (symName == "_CFLocaleCopyISOCountryCodes") {
        const uint64_t arr = ctx.runtime.createObjectInstance("NSArray", 0);
        ctx.runtime.arrayAppend(arr, ctx.runtime.createStringObject("US"));
        ctx.cpu.resumeFromShim(arr);
        return true;
    }
    if (symName == "_CFUUIDCreate") {
        ctx.cpu.resumeFromShim(ctx.runtime.createObjectInstance("NSUUID", 0));
        return true;
    }
    if (symName == "_CFUUIDCreateString") {
        ctx.cpu.resumeFromShim(ctx.runtime.createStringObject("00000000-0000-4000-8000-000000002026"));
        return true;
    }
    if (symName == "_CFDictionaryCreate" || symName == "_CFDictionaryCreateMutable") {
        const uint64_t dict = ctx.runtime.createObjectInstance(
            symName == "_CFDictionaryCreateMutable" ? "NSMutableDictionary" : "NSDictionary", 0);
        if (symName == "_CFDictionaryCreate") {
            const uint64_t keysPtr = st.x[1];
            const uint64_t valsPtr = st.x[2];
            const int64_t cnt = std::min<int64_t>(static_cast<int64_t>(st.x[3]), 64);
            for (int64_t i = 0; i < cnt; ++i) {
                const uint64_t off = static_cast<uint64_t>(i) * 8ULL;
                if (keysPtr != 0 && valsPtr != 0 && keysPtr + off + 8 <= memSize && valsPtr + off + 8 <= memSize) {
                    uint64_t k = 0;
                    uint64_t v = 0;
                    std::memcpy(&k, mem + keysPtr + off, 8);
                    std::memcpy(&v, mem + valsPtr + off, 8);
                    std::string ks;
                    if (readObjcStrOrCFStr(ctx, k, ks) && !ks.empty()) {
                        ctx.runtime.dictSet(dict, ks, v);
                    }
                }
            }
        }
        ctx.cpu.resumeFromShim(dict);
        return true;
    }
    if (symName == "_CFDictionarySetValue") {
        std::string ks;
        if (readObjcStrOrCFStr(ctx, st.x[1], ks) && !ks.empty()) {
            ctx.runtime.dictSet(st.x[0], ks, st.x[2]);
        }
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (symName == "_CFDictionaryGetValue") {
        std::string ks;
        uint64_t val = 0;
        if (readObjcStrOrCFStr(ctx, st.x[1], ks) && ctx.runtime.dictGet(st.x[0], ks, val)) {
            ctx.cpu.resumeFromShim(val);
            return true;
        }
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (symName == "_CFDictionaryRemoveValue") {
        std::string ks;
        if (readObjcStrOrCFStr(ctx, st.x[1], ks)) {
            ctx.runtime.dictRemove(st.x[0], ks);
        }
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (symName == "_CFArrayCreate" || symName == "_CFArrayCreateMutable") {
        const uint64_t arr = ctx.runtime.createObjectInstance(
            symName == "_CFArrayCreateMutable" ? "NSMutableArray" : "NSArray", 0);
        if (symName == "_CFArrayCreate") {
            const uint64_t valsPtr = st.x[1];
            const int64_t cnt = std::min<int64_t>(static_cast<int64_t>(st.x[2]), 128);
            for (int64_t i = 0; i < cnt; ++i) {
                const uint64_t off = static_cast<uint64_t>(i) * 8ULL;
                if (valsPtr != 0 && valsPtr + off + 8 <= memSize) {
                    uint64_t v = 0;
                    std::memcpy(&v, mem + valsPtr + off, 8);
                    ctx.runtime.arrayAppend(arr, v);
                }
            }
        }
        ctx.cpu.resumeFromShim(arr);
        return true;
    }
    if (symName == "_CFArrayAppendValue") {
        ctx.runtime.arrayAppend(st.x[0], st.x[1]);
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (symName == "_CFArrayGetCount") {
        const auto* items = ctx.runtime.arrayItems(st.x[0]);
        ctx.cpu.resumeFromShim(items ? static_cast<uint64_t>(items->size()) : 0ULL);
        return true;
    }
    if (symName == "_CFArrayGetValueAtIndex") {
        const auto* items = ctx.runtime.arrayItems(st.x[0]);
        const size_t idx = static_cast<size_t>(st.x[1]);
        ctx.cpu.resumeFromShim((items && idx < items->size()) ? (*items)[idx] : 0ULL);
        return true;
    }
    if (symName == "_CFDataCreate") {
        const uint64_t srcPtr = st.x[1];
        const uint64_t len = static_cast<uint64_t>(std::max<int64_t>(0, static_cast<int64_t>(st.x[2])));
        const uint64_t dataObj = ctx.runtime.createObjectInstance("NSData", 0);
        uint64_t copyPtr = 0;
        if (srcPtr != 0 && len > 0 && len <= 0x00100000ULL && srcPtr + len <= memSize) {
            copyPtr = allocGuestHeap(ctx, len, false);
            if (copyPtr != 0 && copyPtr + len <= memSize) {
                std::memcpy(mem + copyPtr, mem + srcPtr, static_cast<size_t>(len));
            }
        }
        ctx.runtime.setObjProp(dataObj, "bytesPtr", copyPtr);
        ctx.runtime.setObjProp(dataObj, "length", copyPtr != 0 ? len : 0ULL);
        ctx.cpu.resumeFromShim(dataObj);
        return true;
    }
    if (symName == "_CFDataGetLength") {
        uint64_t len = 0;
        ctx.runtime.getObjProp(st.x[0], "length", len);
        ctx.cpu.resumeFromShim(len);
        return true;
    }
    if (symName == "_CFDataGetBytePtr") {
        uint64_t ptr = 0;
        ctx.runtime.getObjProp(st.x[0], "bytesPtr", ptr);
        ctx.cpu.resumeFromShim(ptr);
        return true;
    }
    if (symName == "_CFNumberCreate") {
        const int64_t typeId = static_cast<int64_t>(st.x[1]);
        const uint64_t valPtr = st.x[2];
        const uint64_t numObj = ctx.runtime.createObjectInstance("NSNumber", 0);
        if (valPtr != 0 && valPtr + 8 <= memSize) {
            if (typeId == 5 || typeId == 12) { // Float32
                float f = 0.0f;
                std::memcpy(&f, mem + valPtr, 4);
                ctx.runtime.setObjDoubleProp(numObj, "doubleVal", static_cast<double>(f));
                ctx.runtime.setObjProp(numObj, "intVal", static_cast<uint64_t>(static_cast<int64_t>(f)));
            } else if (typeId == 6 || typeId == 13) { // Float64
                double d = 0.0;
                std::memcpy(&d, mem + valPtr, 8);
                ctx.runtime.setObjDoubleProp(numObj, "doubleVal", d);
                ctx.runtime.setObjProp(numObj, "intVal", static_cast<uint64_t>(static_cast<int64_t>(d)));
            } else {
                int64_t iv = 0;
                if (typeId == 1 || typeId == 7) {
                    int8_t b = 0;
                    std::memcpy(&b, mem + valPtr, 1);
                    iv = b;
                } else if (typeId == 2 || typeId == 8) {
                    int16_t s = 0;
                    std::memcpy(&s, mem + valPtr, 2);
                    iv = s;
                } else if (typeId == 3 || typeId == 9) {
                    int32_t w = 0;
                    std::memcpy(&w, mem + valPtr, 4);
                    iv = w;
                } else {
                    std::memcpy(&iv, mem + valPtr, 8);
                }
                ctx.runtime.setObjProp(numObj, "intVal", static_cast<uint64_t>(iv));
                ctx.runtime.setObjDoubleProp(numObj, "doubleVal", static_cast<double>(iv));
            }
        }
        ctx.cpu.resumeFromShim(numObj);
        return true;
    }
    if (symName == "_CFNumberGetValue") {
        const int64_t typeId = static_cast<int64_t>(st.x[1]);
        const uint64_t outPtr = st.x[2];
        uint64_t rawInt = 0;
        double rawDbl = 0.0;
        if (!ctx.runtime.getObjProp(st.x[0], "intVal", rawInt)) {
            ctx.runtime.getObjProp(st.x[0], "ival", rawInt);
        }
        if (!ctx.runtime.getObjDoubleProp(st.x[0], "doubleVal", rawDbl) &&
            !ctx.runtime.getObjDoubleProp(st.x[0], "dval", rawDbl)) {
            rawDbl = static_cast<double>(static_cast<int64_t>(rawInt));
        }
        if (outPtr != 0 && outPtr + 8 <= memSize) {
            if (typeId == 5 || typeId == 12) {
                const float f = static_cast<float>(rawDbl);
                std::memcpy(mem + outPtr, &f, 4);
            } else if (typeId == 6 || typeId == 13) {
                std::memcpy(mem + outPtr, &rawDbl, 8);
            } else if (typeId == 1 || typeId == 7) {
                const int8_t b = static_cast<int8_t>(rawInt);
                std::memcpy(mem + outPtr, &b, 1);
            } else if (typeId == 2 || typeId == 8) {
                const int16_t s = static_cast<int16_t>(rawInt);
                std::memcpy(mem + outPtr, &s, 2);
            } else if (typeId == 3 || typeId == 9) {
                const int32_t w = static_cast<int32_t>(rawInt);
                std::memcpy(mem + outPtr, &w, 4);
            } else {
                std::memcpy(mem + outPtr, &rawInt, 8);
            }
            ctx.cpu.resumeFromShim(1ULL);
            return true;
        }
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (symName == "_CFStringGetCStringPtr") {
        std::string s;
        if (readObjcStrOrCFStr(ctx, st.x[0], s)) {
            ctx.cpu.resumeFromShim(allocGuestCStr(ctx, s));
            return true;
        }
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (symName == "_CFEqual") {
        if (st.x[0] == st.x[1]) {
            ctx.cpu.resumeFromShim(1ULL);
            return true;
        }
        std::string a, b;
        if (readObjcStrOrCFStr(ctx, st.x[0], a) && readObjcStrOrCFStr(ctx, st.x[1], b)) {
            ctx.cpu.resumeFromShim(a == b ? 1ULL : 0ULL);
            return true;
        }
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (symName == "_CFHash") {
        ctx.cpu.resumeFromShim(st.x[0] ^ (st.x[0] >> 16));
        return true;
    }

    // === Extended pthread Mutex/RWLock/Cond/Attr/Cancel/OS Lock Shims ===
    if (symName == "_pthread_mutexattr_setprotocol" || symName == "_pthread_mutexattr_getprotocol" ||
        symName == "_pthread_mutexattr_setprioceiling" || symName == "_pthread_mutexattr_getprioceiling" ||
        symName == "_pthread_mutexattr_gettype" || symName == "_pthread_mutexattr_getpshared" ||
        symName == "_pthread_mutexattr_setpolicy_np" || symName == "_pthread_rwlockattr_init" ||
        symName == "_pthread_rwlockattr_destroy" || symName == "_pthread_rwlockattr_setpshared" ||
        symName == "_pthread_condattr_setpshared" || symName == "_pthread_condattr_setclock" ||
        symName == "_pthread_setcancelstate" || symName == "_pthread_setcanceltype" ||
        symName == "_pthread_testcancel" || symName == "_pthread_cancel" ||
        symName == "_pthread_exit" || symName == "_pthread_attr_getdetachstate" ||
        symName == "_pthread_attr_getschedparam" || symName == "_pthread_attr_getschedpolicy" ||
        symName == "_pthread_attr_setinheritsched" || symName == "_pthread_attr_getinheritsched" ||
        symName == "_pthread_attr_setscope" || symName == "_pthread_attr_getscope" ||
        symName == "_pthread_attr_setguardsize" || symName == "_pthread_attr_getguardsize" ||
        symName == "_pthread_cpu_number_np" || symName == "_pthread_atfork" ||
        symName == "_pthread_override_qos_class_end_np" ||
        symName == "_os_unfair_lock_assert_owner" || symName == "_os_unfair_lock_assert_not_owner" ||
        symName == "_os_unfair_recursive_lock_lock_with_options" ||
        symName == "_os_unfair_recursive_lock_unlock" || symName == "_os_activity_initiate") {
        if (symName == "_pthread_exit" && ctx.currentMachThreadId != 0x102ULL) {
            ctx.coopThreadExitRequested = true;
        }
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (symName == "_pthread_threadid_np") {
        if (inGuestRange(st.x[1], 8, memSize)) {
            const uint64_t tid = ctx.currentMachThreadId;
            std::memcpy(mem + st.x[1], &tid, 8);
        }
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (symName == "_pthread_override_qos_class_start_np") {
        ctx.cpu.resumeFromShim(ctx.runtime.getOrCreateSingleton("LOKO2K_QosOverride"));
        return true;
    }
    if (symName == "_os_signpost_enabled") {
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }

    // === AudioToolbox Clean-Room Stubs (no-op / safe status for boot progression) ===
    if (symName == "_AudioComponentFindNext") {
        ctx.cpu.resumeFromShim(ctx.runtime.getOrCreateSingleton("AudioComponent"));
        return true;
    }
    if (symName == "_AudioComponentInstanceNew") {
        if (inGuestRange(st.x[1], 8, memSize)) {
            const uint64_t inst = ctx.runtime.createObjectInstance("AudioComponentInstance", 0);
            std::memcpy(mem + st.x[1], &inst, 8);
        }
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (symName == "_AudioComponentInstanceDispose" || symName == "_AudioComponentGetDescription" ||
        symName == "_AudioComponentCopyName" || symName == "_AudioFileClose" ||
        symName == "_AudioFileGetProperty" || symName == "_AudioFileGetPropertyInfo" ||
        symName == "_AudioFileReadBytes" || symName == "_AudioFileReadPacketData" ||
        symName == "_AudioOutputUnitStart" || symName == "_AudioOutputUnitStop" ||
        symName == "_AudioUnitInitialize" || symName == "_AudioUnitUninitialize" ||
        symName == "_AudioUnitSetProperty" || symName == "_AudioUnitGetProperty" ||
        symName == "_AudioUnitGetPropertyInfo" || symName == "_AudioUnitRender" ||
        symName == "_AudioUnitReset" || symName == "_AudioQueueDispose" ||
        symName == "_AudioQueueStart" || symName == "_AudioQueueStop" ||
        symName == "_AudioQueuePause" || symName == "_AudioQueueReset" ||
        symName == "_AudioQueueFlush" || symName == "_AudioQueueFreeBuffer" ||
        symName == "_AudioQueueEnqueueBuffer" || symName == "_AudioQueueSetParameter" ||
        symName == "_AudioQueueGetParameter" || symName == "_AudioQueueGetCurrentTime" ||
        symName == "_AudioQueueDisposeTimeline" || symName == "_AudioQueueAddPropertyListener" ||
        symName == "_AudioQueueSetProperty" || symName == "_AudioQueueGetProperty" ||
        symName == "_AudioServicesPlaySystemSound" || symName == "_AudioServicesPlayAlertSound" ||
        symName == "_AudioServicesCreateSystemSoundID" || symName == "_AudioServicesDisposeSystemSoundID" ||
        symName == "_AudioSessionInitialize" || symName == "_AudioSessionSetActive" ||
        symName == "_AudioSessionSetProperty" || symName == "_AudioSessionGetProperty" ||
        symName == "_AudioConverterDispose" || symName == "_AudioConverterFillComplexBuffer" ||
        symName == "_AudioConverterGetProperty" || symName == "_AudioConverterSetProperty") {
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (symName == "_AudioFileOpenURL" || symName == "_AudioFileOpenWithCallbacks") {
        ctx.cpu.resumeFromShim(static_cast<uint64_t>(static_cast<int64_t>(-43))); // fnfErr
        return true;
    }
    if (symName == "_AudioQueueNewOutput") {
        if (inGuestRange(st.x[5], 8, memSize)) {
            const uint64_t q = ctx.runtime.createObjectInstance("AudioQueue", 0);
            std::memcpy(mem + st.x[5], &q, 8);
        }
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (symName == "_AudioQueueCreateTimeline") {
        if (inGuestRange(st.x[1], 8, memSize)) {
            const uint64_t tl = ctx.runtime.createObjectInstance("AudioQueueTimeline", 0);
            std::memcpy(mem + st.x[1], &tl, 8);
        }
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (symName == "_AudioQueueAllocateBuffer") {
        const uint64_t cap = std::min<uint64_t>(st.x[1], 65536ULL);
        const uint64_t hdr = allocGuestHeap(ctx, 48ULL, true);
        const uint64_t audioData = allocGuestHeap(ctx, cap == 0 ? 1024ULL : cap, true);
        if (hdr != 0 && hdr + 48 <= memSize) {
            const uint32_t cap32 = static_cast<uint32_t>(cap);
            std::memcpy(mem + hdr + 0, &cap32, 4);     // mAudioDataBytesCapacity
            std::memcpy(mem + hdr + 8, &audioData, 8); // mAudioData
        }
        if (inGuestRange(st.x[2], 8, memSize)) {
            std::memcpy(mem + st.x[2], &hdr, 8);
        }
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (symName == "_AudioConverterNew") {
        if (inGuestRange(st.x[2], 8, memSize)) {
            const uint64_t c = ctx.runtime.createObjectInstance("AudioConverter", 0);
            std::memcpy(mem + st.x[2], &c, 8);
        }
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }

    // === CoreGraphics / CoreVideo / CoreMedia / CoreText / ImageIO / QuartzCore ===
    if (symName == "_CGRectGetWidth") {
        setDoubleRet(ctx, ctx.cpu.getDoubleReg(2));
        return true;
    }
    if (symName == "_CGRectGetHeight") {
        setDoubleRet(ctx, ctx.cpu.getDoubleReg(3));
        return true;
    }
    if (symName == "_CGRectGetMinX") {
        setDoubleRet(ctx, ctx.cpu.getDoubleReg(0));
        return true;
    }
    if (symName == "_CGRectGetMinY") {
        setDoubleRet(ctx, ctx.cpu.getDoubleReg(1));
        return true;
    }
    if (symName == "_CGRectGetMaxX") {
        setDoubleRet(ctx, ctx.cpu.getDoubleReg(0) + ctx.cpu.getDoubleReg(2));
        return true;
    }
    if (symName == "_CGRectGetMaxY") {
        setDoubleRet(ctx, ctx.cpu.getDoubleReg(1) + ctx.cpu.getDoubleReg(3));
        return true;
    }
    if (symName == "_CGRectGetMidX") {
        setDoubleRet(ctx, ctx.cpu.getDoubleReg(0) + ctx.cpu.getDoubleReg(2) * 0.5);
        return true;
    }
    if (symName == "_CGRectGetMidY") {
        setDoubleRet(ctx, ctx.cpu.getDoubleReg(1) + ctx.cpu.getDoubleReg(3) * 0.5);
        return true;
    }
    if (symName == "_CGRectIsEmpty" || symName == "_CGRectIsNull") {
        const double w = ctx.cpu.getDoubleReg(2);
        const double h = ctx.cpu.getDoubleReg(3);
        ctx.cpu.resumeFromShim((w <= 0.0 || h <= 0.0) ? 1ULL : 0ULL);
        return true;
    }
    if (symName == "_CGRectEqualToRect") {
        const bool eq = (ctx.cpu.getDoubleReg(0) == ctx.cpu.getDoubleReg(4)) &&
                        (ctx.cpu.getDoubleReg(1) == ctx.cpu.getDoubleReg(5)) &&
                        (ctx.cpu.getDoubleReg(2) == ctx.cpu.getDoubleReg(6)) &&
                        (ctx.cpu.getDoubleReg(3) == ctx.cpu.getDoubleReg(7));
        ctx.cpu.resumeFromShim(eq ? 1ULL : 0ULL);
        return true;
    }
    if (symName == "_CGSizeEqualToSize" || symName == "_CGPointEqualToPoint") {
        const bool eq = (ctx.cpu.getDoubleReg(0) == ctx.cpu.getDoubleReg(2)) &&
                        (ctx.cpu.getDoubleReg(1) == ctx.cpu.getDoubleReg(3));
        ctx.cpu.resumeFromShim(eq ? 1ULL : 0ULL);
        return true;
    }
    if (symName == "_CGAffineTransformIsIdentity") {
        ctx.cpu.resumeFromShim(1ULL);
        return true;
    }
    if (symName == "_CGColorSpaceCreateWithName") {
        ctx.cpu.resumeFromShim(ctx.runtime.getOrCreateSingleton("CGColorSpaceRGB"));
        return true;
    }
    if (symName == "_CGColorSpaceGetModel") {
        ctx.cpu.resumeFromShim(1ULL); // kCGColorSpaceModelRGB
        return true;
    }
    if (symName == "_CGColorSpaceGetNumberOfComponents") {
        ctx.cpu.resumeFromShim(3ULL);
        return true;
    }
    if (symName == "_CGColorCreate" || symName == "_CGColorCreateCopy" || symName == "_CGColorRetain") {
        ctx.cpu.resumeFromShim(symName == "_CGColorRetain" ? st.x[0] : ctx.runtime.createObjectInstance("CGColor", 0));
        return true;
    }
    if (symName == "_CGColorGetNumberOfComponents") {
        ctx.cpu.resumeFromShim(4ULL);
        return true;
    }
    if (symName == "_CGColorGetColorSpace") {
        ctx.cpu.resumeFromShim(ctx.runtime.getOrCreateSingleton("CGColorSpaceRGB"));
        return true;
    }
    if (symName == "_CGColorGetComponents") {
        const uint64_t comps = allocGuestHeap(ctx, 32ULL, true);
        if (comps != 0 && comps + 32 <= memSize) {
            const double one = 1.0;
            std::memcpy(mem + comps + 24, &one, 8);
        }
        ctx.cpu.resumeFromShim(comps);
        return true;
    }
    if (symName == "_CGBitmapContextCreate") {
        const uint64_t c = ctx.runtime.createObjectInstance("CGContext", 0);
        ctx.runtime.setObjProp(c, "data", st.x[0]);
        ctx.runtime.setObjProp(c, "width", st.x[1]);
        ctx.runtime.setObjProp(c, "height", st.x[2]);
        ctx.runtime.setObjProp(c, "bpr", st.x[4]);
        ctx.cpu.resumeFromShim(c);
        return true;
    }
    if (symName == "_CGBitmapContextCreateImage") {
        const uint64_t img = ctx.runtime.createObjectInstance("CGImage", 0);
        uint64_t w = 0, h = 0, bpr = 0;
        ctx.runtime.getObjProp(st.x[0], "width", w);
        ctx.runtime.getObjProp(st.x[0], "height", h);
        ctx.runtime.getObjProp(st.x[0], "bpr", bpr);
        ctx.runtime.setObjProp(img, "width", w);
        ctx.runtime.setObjProp(img, "height", h);
        ctx.runtime.setObjProp(img, "bpr", bpr);
        ctx.cpu.resumeFromShim(img);
        return true;
    }
    if (symName == "_CGBitmapContextGetData") {
        uint64_t d = 0;
        ctx.runtime.getObjProp(st.x[0], "data", d);
        ctx.cpu.resumeFromShim(d);
        return true;
    }
    if (symName == "_CGBitmapContextGetWidth" || symName == "_CGImageGetWidth" ||
        symName == "_CVPixelBufferGetWidth") {
        uint64_t w = 0;
        ctx.runtime.getObjProp(st.x[0], "width", w);
        ctx.cpu.resumeFromShim(w);
        return true;
    }
    if (symName == "_CGBitmapContextGetHeight" || symName == "_CGImageGetHeight" ||
        symName == "_CVPixelBufferGetHeight") {
        uint64_t h = 0;
        ctx.runtime.getObjProp(st.x[0], "height", h);
        ctx.cpu.resumeFromShim(h);
        return true;
    }
    if (symName == "_CGBitmapContextGetBytesPerRow" || symName == "_CGImageGetBytesPerRow" ||
        symName == "_CVPixelBufferGetBytesPerRow") {
        uint64_t bpr = 0;
        ctx.runtime.getObjProp(st.x[0], "bpr", bpr);
        ctx.cpu.resumeFromShim(bpr);
        return true;
    }
    if (symName == "_CGImageGetBitsPerPixel") { ctx.cpu.resumeFromShim(32ULL); return true; }
    if (symName == "_CGImageGetBitsPerComponent") { ctx.cpu.resumeFromShim(8ULL); return true; }
    if (symName == "_CGImageGetAlphaInfo") { ctx.cpu.resumeFromShim(1ULL); return true; }
    if (symName == "_CGImageGetColorSpace") { ctx.cpu.resumeFromShim(ctx.runtime.getOrCreateSingleton("CGColorSpaceRGB")); return true; }
    if (symName == "_CGImageGetDataProvider") { ctx.cpu.resumeFromShim(ctx.runtime.createObjectInstance("CGDataProvider", 0)); return true; }
    if (symName == "_CGDataProviderCopyData") { ctx.cpu.resumeFromShim(ctx.runtime.createObjectInstance("NSData", 0)); return true; }
    if (symName == "_CGDataProviderCreateWithData" || symName == "_CGDataProviderCreateWithCFData") {
        ctx.cpu.resumeFromShim(ctx.runtime.createObjectInstance("CGDataProvider", 0));
        return true;
    }
    if (symName == "_CGImageRetain" || symName == "_CGContextRetain") {
        ctx.cpu.resumeFromShim(st.x[0]);
        return true;
    }
    if (symName == "_CGColorRelease" || symName == "_CGContextSaveGState" ||
        symName == "_CGContextRestoreGState" || symName == "_CGContextRelease" ||
        symName == "_CGContextClearRect" || symName == "_CGContextFillRect" ||
        symName == "_CGContextSetFillColorWithColor" || symName == "_CGContextSetRGBFillColor" ||
        symName == "_CGContextScaleCTM" || symName == "_CGContextTranslateCTM" ||
        symName == "_CGContextConcatCTM" || symName == "_CGContextDrawImage" ||
        symName == "_CGImageRelease" || symName == "_CGDataProviderRelease" ||
        symName == "_CVDisplayLinkRelease" || symName == "_CVBufferRelease" ||
        symName == "_CVPixelBufferLockBaseAddress" || symName == "_CVPixelBufferUnlockBaseAddress") {
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (symName == "_CVPixelBufferGetBaseAddress" || symName == "_CGImageSourceCreateWithData" ||
        symName == "_CGImageSourceCreateImageAtIndex") {
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (symName == "_CGImageSourceGetCount") {
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (symName == "_CMClockGetHostTimeClock") {
        ctx.cpu.resumeFromShim(ctx.runtime.getOrCreateSingleton("CMClockHost"));
        return true;
    }
    if (symName == "_CMTimeGetSeconds") {
        setDoubleRet(ctx, 0.0);
        return true;
    }
    if (symName == "_CMTimeCompare") {
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (symName == "_CTFontCreateWithName") {
        ctx.cpu.resumeFromShim(ctx.runtime.createObjectInstance("UIFont", 0));
        return true;
    }
    if (symName == "_CTFontGetSize") {
        setDoubleRet(ctx, 14.0);
        return true;
    }

    // === Security / SystemConfiguration / CFNetwork / libz ===
    if (symName == "_SecRandomCopyBytes") {
        const size_t cnt = static_cast<size_t>(st.x[1]);
        const uint64_t dst = st.x[2];
        if (dst != 0 && cnt <= 4096 && dst + cnt <= memSize) {
            static uint32_t s = 0x5A3C91E7u;
            for (size_t i = 0; i < cnt; ++i) {
                s = s * 1664525u + 1013904223u;
                mem[dst + i] = static_cast<uint8_t>(s >> 24);
            }
        }
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (symName == "_SecItemCopyMatching") {
        ctx.cpu.resumeFromShim(static_cast<uint64_t>(static_cast<int64_t>(-25300))); // errSecItemNotFound
        return true;
    }
    if (symName == "_SecItemAdd" || symName == "_SecItemUpdate" || symName == "_SecItemDelete") {
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (symName == "_SecTrustEvaluate") {
        ctx.cpu.resumeFromShim(static_cast<uint64_t>(static_cast<int64_t>(-9807))); // errSecAuthFailed honest
        return true;
    }
    if (symName == "_SecTrustEvaluateWithError" || symName == "_CFNetworkCopySystemProxySettings") {
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (symName == "_SCNetworkReachabilityCreateWithName" ||
        symName == "_SCNetworkReachabilityCreateWithAddress") {
        ctx.cpu.resumeFromShim(ctx.runtime.createObjectInstance("SCNetworkReachability", 0));
        return true;
    }
    if (symName == "_SCNetworkReachabilityGetFlags") {
        if (inGuestRange(st.x[1], 4, memSize)) {
            const uint32_t reachable = 0u; // honest offline flag in HLE sandbox
            std::memcpy(mem + st.x[1], &reachable, 4);
        }
        ctx.cpu.resumeFromShim(1ULL);
        return true;
    }
    if (symName == "_SCNetworkReachabilitySetCallback" ||
        symName == "_SCNetworkReachabilityScheduleWithRunLoop" ||
        symName == "_SCNetworkReachabilityUnscheduleFromRunLoop") {
        ctx.cpu.resumeFromShim(1ULL);
        return true;
    }
    if (symName == "_zlibVersion") {
        ctx.cpu.resumeFromShim(allocGuestCStr(ctx, "1.2.12"));
        return true;
    }

    // === Standard C String/Error/Char/WideChar/Locale/BSD Socket Shims ===
    if (symName == "_strerror") {
        ctx.cpu.resumeFromShim(allocGuestCStr(ctx, "ok"));
        return true;
    }
    if (symName == "_strerror_r") {
        const uint64_t buf = st.x[1];
        const size_t sz = static_cast<size_t>(st.x[2]);
        if (buf != 0 && sz >= 3 && buf + sz <= memSize) {
            std::memcpy(mem + buf, "ok", 3);
        }
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (symName == "_perror") {
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (symName == "_snprintf" || symName == "_vsnprintf" || symName == "_sprintf" ||
        symName == "_vsprintf") {
        const uint64_t dst = st.x[0];
        if (dst != 0 && dst < memSize) mem[dst] = 0;
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (symName == "_sscanf" || symName == "_vsscanf" || symName == "_swprintf") {
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (symName == "_toupper") {
        ctx.cpu.resumeFromShim(static_cast<uint64_t>(std::toupper(static_cast<unsigned char>(st.x[0]))));
        return true;
    }
    if (symName == "_tolower") {
        ctx.cpu.resumeFromShim(static_cast<uint64_t>(std::tolower(static_cast<unsigned char>(st.x[0]))));
        return true;
    }
    if (symName == "_isalnum") { ctx.cpu.resumeFromShim(std::isalnum(static_cast<unsigned char>(st.x[0])) ? 1ULL : 0ULL); return true; }
    if (symName == "_isalpha") { ctx.cpu.resumeFromShim(std::isalpha(static_cast<unsigned char>(st.x[0])) ? 1ULL : 0ULL); return true; }
    if (symName == "_isdigit") { ctx.cpu.resumeFromShim(std::isdigit(static_cast<unsigned char>(st.x[0])) ? 1ULL : 0ULL); return true; }
    if (symName == "_isspace") { ctx.cpu.resumeFromShim(std::isspace(static_cast<unsigned char>(st.x[0])) ? 1ULL : 0ULL); return true; }
    if (symName == "_isxdigit") { ctx.cpu.resumeFromShim(std::isxdigit(static_cast<unsigned char>(st.x[0])) ? 1ULL : 0ULL); return true; }
    if (symName == "_isprint") { ctx.cpu.resumeFromShim(std::isprint(static_cast<unsigned char>(st.x[0])) ? 1ULL : 0ULL); return true; }
    if (symName == "_ispunct") { ctx.cpu.resumeFromShim(std::ispunct(static_cast<unsigned char>(st.x[0])) ? 1ULL : 0ULL); return true; }
    if (symName == "_islower") { ctx.cpu.resumeFromShim(std::islower(static_cast<unsigned char>(st.x[0])) ? 1ULL : 0ULL); return true; }
    if (symName == "_isupper") { ctx.cpu.resumeFromShim(std::isupper(static_cast<unsigned char>(st.x[0])) ? 1ULL : 0ULL); return true; }
    if (symName == "_wcslen" || symName == "_wcsnlen" || symName == "_wcscmp" ||
        symName == "_wcsncmp" || symName == "_mbrtowc" || symName == "_wcrtomb" ||
        symName == "_iswspace" || symName == "_iswdigit" || symName == "_iswalpha") {
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (symName == "_towlower" || symName == "_towupper" || symName == "_wcscpy") {
        ctx.cpu.resumeFromShim(st.x[0]);
        return true;
    }
    if (symName == "_localeconv" || symName == "_nl_langinfo") {
        ctx.cpu.resumeFromShim(symName == "_nl_langinfo" ? allocGuestCStr(ctx, "UTF-8") : allocGuestHeap(ctx, 128ULL, true));
        return true;
    }
    if (symName == "_socket" || symName == "_connect" || symName == "_bind" ||
        symName == "_listen" || symName == "_accept" || symName == "_send" ||
        symName == "_sendto" || symName == "_recv" || symName == "_recvfrom" ||
        symName == "_setsockopt" || symName == "_getsockopt" || symName == "_getsockname" ||
        symName == "_getpeername" || symName == "_shutdown" || symName == "_poll" ||
        symName == "_select" || symName == "_getaddrinfo" || symName == "_getifaddrs" ||
        symName == "_res_9_query") {
        ctx.cpu.resumeFromShim(static_cast<uint64_t>(-1)); // offline sandbox
        return true;
    }
    if (symName == "_freeaddrinfo" || symName == "_freeifaddrs" || symName == "_res_9_init" ||
        symName == "_if_nametoindex") {
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (symName == "_gai_strerror") {
        ctx.cpu.resumeFromShim(allocGuestCStr(ctx, "offline"));
        return true;
    }
    if (symName == "_inet_pton" || symName == "_inet_ntop" || symName == "_if_indextoname" ||
        symName == "_gethostbyname") {
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (symName == "_inet_addr") {
        ctx.cpu.resumeFromShim(0xFFFFFFFFULL);
        return true;
    }

    // === Exit / Abort ===
    if (symName == "_exit" || symName == "_abort" || symName == "___stack_chk_fail") {
        logHle(ctx, "HLE " + symName + "(code=" + std::to_string(static_cast<int64_t>(st.x[0])) + ") -> halted honestly");
        outHalted = true;
        return true;
    }
    return false;
}

bool isExtendedHleInstanceSelector(const std::string& clsName, const std::string& sel) {
    if (sel == "hash" || sel == "debugDescription" || sel == "isKindOfClass:" ||
        sel == "isMemberOfClass:" || sel == "conformsToProtocol:" ||
        sel == "isEqual:" || sel == "release" || sel == "copy" || sel == "mutableCopy" ||
        sel == "performSelector:" || sel == "performSelector:withObject:" ||
        sel == "performSelector:onThread:withObject:waitUntilDone:" ||
        sel == "performSelectorInBackground:withObject:") {
        return true;
    }
    if (clsName == "NSProcessInfo") {
        return sel == "operatingSystemVersion" || sel == "isOperatingSystemAtLeastVersion:" ||
            sel == "operatingSystemVersionString" || sel == "processorCount" ||
            sel == "activeProcessorCount" || sel == "physicalMemory" ||
            sel == "systemUptime" || sel == "thermalState" ||
            sel == "isLowPowerModeEnabled" || sel == "isiOSAppOnMac" ||
            sel == "isMacCatalystApp" || sel == "hostName" ||
            sel == "processName" || sel == "processIdentifier" ||
            sel == "arguments" || sel == "environment";
    }
    if (clsName == "UIDevice") {
        return sel == "systemName" || sel == "systemVersion" || sel == "model" ||
            sel == "localizedModel" || sel == "name" || sel == "userInterfaceIdiom" ||
            sel == "orientation" || sel == "isMultitaskingSupported" ||
            sel == "isBatteryMonitoringEnabled" || sel == "setBatteryMonitoringEnabled:" ||
            sel == "batteryLevel" || sel == "identifierForVendor" ||
            sel == "beginGeneratingDeviceOrientationNotifications" ||
            sel == "endGeneratingDeviceOrientationNotifications";
    }
    if (clsName == "NSBundle") {
        return sel == "bundlePath" || sel == "resourcePath" || sel == "executablePath" ||
            sel == "bundleIdentifier" || sel == "bundleURL" || sel == "resourceURL" ||
            sel == "infoDictionary" || sel == "localizedInfoDictionary" ||
            sel == "objectForInfoDictionaryKey:" || sel == "pathForResource:ofType:" ||
            sel == "pathForResource:ofType:inDirectory:" || sel == "URLForResource:withExtension:";
    }
    if (clsName == "NSURL") {
        return sel == "path" || sel == "absoluteString" || sel == "relativePath" ||
            sel == "scheme" || sel == "host" || sel == "query" ||
            sel == "lastPathComponent" || sel == "pathExtension" ||
            sel == "URLByAppendingPathComponent:" || sel == "URLByAppendingPathExtension:" ||
            sel == "URLByDeletingLastPathComponent" || sel == "standardizedURL" ||
            sel == "URLByStandardizingPath" || sel == "URLByResolvingSymlinksInPath" ||
            sel == "absoluteURL" || sel == "fileSystemRepresentation" ||
            sel == "getFileSystemRepresentation:maxLength:" || sel == "isFileURL" ||
            sel == "checkResourceIsReachableAndReturnError:" ||
            sel == "setResourceValue:forKey:error:" ||
            sel == "setResourceValues:error:" ||
            sel == "getResourceValue:forKey:error:" ||
            sel == "resourceValuesForKeys:error:";
    }
    if (clsName == "NSFileManager") {
        return sel == "fileExistsAtPath:" || sel == "fileExistsAtPath:isDirectory:" ||
            sel == "temporaryDirectory" || sel == "URLsForDirectory:inDomains:" ||
            sel == "URLForDirectory:inDomain:appropriateForURL:create:error:" ||
            sel == "createDirectoryAtPath:withIntermediateDirectories:attributes:error:" ||
            sel == "createDirectoryAtURL:withIntermediateDirectories:attributes:error:" ||
            sel == "removeItemAtPath:error:" || sel == "removeItemAtURL:error:" ||
            sel == "contentsOfDirectoryAtPath:error:" ||
            sel == "contentsOfDirectoryAtURL:includingPropertiesForKeys:options:error:" ||
            sel == "attributesOfItemAtPath:error:" ||
            sel == "isReadableFileAtPath:" || sel == "isWritableFileAtPath:" ||
            sel == "isDeletableFileAtPath:" || sel == "currentDirectoryPath" ||
            sel == "changeCurrentDirectoryPath:";
    }
    if (clsName == "NSUserDefaults") {
        return sel == "init" || sel == "initWithSuiteName:" || sel == "registerDefaults:" ||
            sel == "objectForKey:" || sel == "stringForKey:" || sel == "integerForKey:" ||
            sel == "boolForKey:" || sel == "floatForKey:" || sel == "doubleForKey:" ||
            sel == "arrayForKey:" || sel == "dictionaryForKey:" || sel == "dataForKey:" ||
            sel == "URLForKey:" || sel == "stringArrayForKey:" ||
            sel == "valueForKey:" || sel == "setValue:forKey:" || sel == "setURL:forKey:" ||
            sel == "setObject:forKey:" || sel == "setInteger:forKey:" || sel == "setBool:forKey:" ||
            sel == "setFloat:forKey:" || sel == "setDouble:forKey:" || sel == "removeObjectForKey:" ||
            sel == "dictionaryRepresentation" || sel == "addSuiteNamed:" || sel == "removeSuiteNamed:" ||
            sel == "persistentDomainForName:" || sel == "setPersistentDomain:forName:" ||
            sel == "removePersistentDomainForName:" || sel == "persistentDomainNames" ||
            sel == "volatileDomainForName:" || sel == "setVolatileDomain:forName:" ||
            sel == "removeVolatileDomainForName:" || sel == "volatileDomainNames" ||
            sel == "objectIsForcedForKey:" || sel == "objectIsForcedForKey:inDomain:" ||
            sel == "synchronize";
    }
    if (clsName == "NSNotificationCenter") {
        return sel == "addObserver:selector:name:object:" ||
            sel == "addObserverForName:object:queue:usingBlock:" ||
            sel == "removeObserver:" || sel == "removeObserver:name:object:" ||
            sel == "postNotificationName:object:" || sel == "postNotificationName:object:userInfo:" ||
            sel == "postNotification:";
    }
    if (clsName == "NSNotification") {
        return sel == "name" || sel == "object" || sel == "userInfo" || sel == "description";
    }
    if (clsName == "NSArray" || clsName == "NSMutableArray") {
        return sel == "init" || sel == "initWithCapacity:" || sel == "initWithArray:" ||
            sel == "initWithArray:copyItems:" || sel == "initWithObjects:count:" ||
            sel == "initWithContentsOfFile:" || sel == "count" ||
            sel == "objectAtIndex:" || sel == "objectAtIndexedSubscript:" ||
            sel == "firstObject" || sel == "lastObject" || sel == "containsObject:" ||
            sel == "indexOfObject:" || sel == "addObject:" || sel == "addObjectsFromArray:" ||
            sel == "insertObject:atIndex:" || sel == "replaceObjectAtIndex:withObject:" ||
            sel == "setObject:atIndexedSubscript:" || sel == "removeObjectAtIndex:" ||
            sel == "removeLastObject" || sel == "removeObject:" || sel == "removeAllObjects" ||
            sel == "exchangeObjectAtIndex:withObjectAtIndex:" ||
            sel == "arrayByAddingObject:" || sel == "arrayByAddingObjectsFromArray:" ||
            sel == "subarrayWithRange:" || sel == "objectEnumerator" ||
            sel == "reverseObjectEnumerator" ||
            sel == "countByEnumeratingWithState:objects:count:";
    }
    if (clsName == "NSDictionary" || clsName == "NSMutableDictionary") {
        return sel == "init" || sel == "initWithCapacity:" || sel == "initWithDictionary:" ||
            sel == "initWithDictionary:copyItems:" || sel == "initWithObjects:forKeys:count:" ||
            sel == "count" || sel == "objectForKey:" || sel == "objectForKeyedSubscript:" ||
            sel == "valueForKey:" || sel == "setObject:forKey:" ||
            sel == "setObject:forKeyedSubscript:" || sel == "setValue:forKey:" ||
            sel == "removeObjectForKey:" || sel == "removeObjectsForKeys:" ||
            sel == "removeAllObjects" || sel == "addEntriesFromDictionary:" ||
            sel == "allKeys" || sel == "allValues" || sel == "keyEnumerator" ||
            sel == "countByEnumeratingWithState:objects:count:";
    }
    if (clsName == "NSSet" || clsName == "NSMutableSet") {
        return sel == "init" || sel == "initWithCapacity:" || sel == "initWithArray:" ||
            sel == "initWithSet:" || sel == "count" || sel == "containsObject:" ||
            sel == "member:" || sel == "anyObject" || sel == "allObjects" ||
            sel == "addObject:" || sel == "addObjectsFromArray:" ||
            sel == "removeObject:" || sel == "removeAllObjects" ||
            sel == "objectEnumerator" || sel == "countByEnumeratingWithState:objects:count:";
    }
    if (clsName == "NSEnumerator") {
        return sel == "nextObject" || sel == "allObjects";
    }
    if (clsName == "NSDate") {
        return sel == "init" || sel == "timeIntervalSince1970" ||
            sel == "timeIntervalSinceNow" || sel == "timeIntervalSinceDate:" ||
            sel == "timeIntervalSinceReferenceDate";
    }
    if (clsName == "NSData" || clsName == "NSMutableData") {
        return sel == "init" || sel == "initWithCapacity:" || sel == "initWithLength:" ||
            sel == "initWithBytes:length:" || sel == "initWithBytesNoCopy:length:" ||
            sel == "bytes" || sel == "mutableBytes" || sel == "length" ||
            sel == "setLength:" || sel == "appendBytes:length:" || sel == "appendData:";
    }
    if (clsName == "NSUUID") {
        return sel == "init" || sel == "UUIDString";
    }
    if (clsName == "NSAutoreleasePool") {
        return sel == "init" || sel == "drain" || sel == "addObject:";
    }
    if (clsName == "NSTimer") {
        return sel == "invalidate" || sel == "isValid" || sel == "fire" ||
            sel == "timeInterval" || sel == "userInfo";
    }
    if (clsName == "NSOperationQueue") {
        return sel == "init" || sel == "setName:" || sel == "name" ||
            sel == "maxConcurrentOperationCount" || sel == "setMaxConcurrentOperationCount:" ||
            sel == "cancelAllOperations" || sel == "addOperationWithBlock:" ||
            sel == "waitUntilAllOperationsAreFinished" || sel == "isSuspended" ||
            sel == "setSuspended:";
    }
    if (clsName == "NSValue") {
        return sel == "pointerValue" || sel == "CGPointValue" || sel == "CGSizeValue" || sel == "CGRectValue";
    }
    if (clsName == "NSNumber") {
        return sel == "boolValue" || sel == "charValue" || sel == "unsignedCharValue" ||
            sel == "shortValue" || sel == "unsignedShortValue" ||
            sel == "intValue" || sel == "unsignedIntValue" ||
            sel == "longValue" || sel == "unsignedLongValue" ||
            sel == "integerValue" || sel == "unsignedIntegerValue" ||
            sel == "longLongValue" || sel == "unsignedLongLongValue" ||
            sel == "floatValue" || sel == "doubleValue" ||
            sel == "stringValue" || sel == "isEqualToNumber:" || sel == "compare:" ||
            sel == "objCType";
    }
    if (clsName == "NSLocale") {
        return sel == "localeIdentifier" || sel == "languageCode" || sel == "countryCode" ||
            sel == "scriptCode" || sel == "variantCode" || sel == "currencyCode" ||
            sel == "currencySymbol" || sel == "decimalSeparator" || sel == "groupingSeparator" ||
            sel == "calendarIdentifier" || sel == "usesMetricSystem" || sel == "objectForKey:";
    }
    if (clsName == "UIScreen") {
        return sel == "applicationFrame" || sel == "preferredMode" || sel == "currentMode" ||
            sel == "maximumFramesPerSecond" || sel == "brightness" || sel == "overscanCompensation" ||
            sel == "coordinateSpace" || sel == "fixedCoordinateSpace";
    }
    if (clsName == "UIScreenMode") {
        return sel == "size" || sel == "pixelAspectRatio";
    }
    if (clsName == "UIApplication") {
        return sel == "keyWindow" || sel == "windows" || sel == "delegate" || sel == "setDelegate:" ||
            sel == "applicationState" || sel == "statusBarOrientation" ||
            sel == "isStatusBarHidden" || sel == "isIdleTimerDisabled" ||
            sel == "setIdleTimerDisabled:" || sel == "userInterfaceLayoutDirection" ||
            sel == "canOpenURL:" ||
            sel == "beginBackgroundTaskWithExpirationHandler:" ||
            sel == "beginBackgroundTaskWithName:expirationHandler:" ||
            sel == "endBackgroundTask:" || sel == "backgroundTimeRemaining" ||
            sel == "applicationIconBadgeNumber" || sel == "setApplicationIconBadgeNumber:" ||
            sel == "isProtectedDataAvailable" ||
            sel == "beginIgnoringInteractionEvents" || sel == "endIgnoringInteractionEvents" ||
            sel == "isIgnoringInteractionEvents";
    }
    if (clsName == "UIWindow" || clsName == "UIView" || clsName == "VCBoot_GlView" ||
        clsName == "VCBoot_MoviePlayerView") {
        return sel == "initWithFrame:" || sel == "initWithCoder:" ||
            sel == "frame" || sel == "bounds" ||
            sel == "layer" || sel == "window" || sel == "superview" || sel == "subviews" ||
            sel == "center" || sel == "safeAreaInsets" || sel == "layoutMargins" ||
            sel == "alpha" || sel == "isHidden" || sel == "tag" || sel == "contentMode" ||
            sel == "setContentMode:" || sel == "isMultipleTouchEnabled" ||
            sel == "isUserInteractionEnabled" || sel == "layoutIfNeeded" ||
            sel == "layoutSubviews" || sel == "setNeedsUpdateConstraints" ||
            sel == "bringSubviewToFront:" || sel == "sendSubviewToBack:" ||
            sel == "removeFromSuperview" || sel == "addSubview:" ||
            sel == "insertSubview:atIndex:" || sel == "insertSubview:aboveSubview:" ||
            sel == "insertSubview:belowSubview:" || sel == "didAddSubview:" ||
            sel == "willRemoveSubview:" || sel == "setFrame:" || sel == "setBounds:" ||
            sel == "addGestureRecognizer:" || sel == "removeGestureRecognizer:" ||
            sel == "gestureRecognizers" || sel == "becomeFirstResponder" ||
            sel == "resignFirstResponder" || sel == "isFirstResponder" ||
            sel == "canBecomeFirstResponder" || sel == "setCenter:";
    }
    if (clsName == "AVPlayerLayer") {
        if (sel == "player" || sel == "setPlayer:" ||
            sel == "videoGravity" || sel == "setVideoGravity:" ||
            sel == "isReadyForDisplay" || sel == "videoRect" ||
            sel == "pixelBufferAttributes" || sel == "setPixelBufferAttributes:") {
            return true;
        }
    }
    if (clsName == "CALayer" || clsName == "CAEAGLLayer" || clsName == "CAMetalLayer" || clsName == "AVPlayerLayer") {
        return sel == "setContentsScale:" || sel == "contentsScale" ||
            sel == "setOpaque:" || sel == "isOpaque" ||
            sel == "setFrame:" || sel == "frame" || sel == "setBounds:" || sel == "bounds" ||
            sel == "setDrawableProperties:" || sel == "drawableProperties" ||
            sel == "setPixelFormat:" || sel == "pixelFormat" ||
            sel == "setFramebufferOnly:" || sel == "framebufferOnly" ||
            sel == "setDrawableSize:" || sel == "drawableSize" ||
            sel == "setDevice:" || sel == "device" ||
            sel == "setColorspace:" || sel == "setPresentsWithTransaction:" ||
            sel == "setAllowsNextDrawableTimeout:" ||
            sel == "nextDrawable" || sel == "maximumDrawableCount" ||
            sel == "setMaximumDrawableCount:" || sel == "displaySyncEnabled" ||
            sel == "setDisplaySyncEnabled:";
    }
    if (clsName == "CAMetalDrawable") {
        return sel == "texture" || sel == "layer" || sel == "drawableID" ||
            sel == "presentedTime" || sel == "present" || sel == "presentAtTime:" ||
            sel == "presentAfterMinimumDuration:" || sel == "addPresentedHandler:";
    }
    if (clsName == "MTLDevice") {
        return sel == "name" || sel == "registryID" ||
            sel == "newCommandQueue" || sel == "newCommandQueueWithMaxCommandBufferCount:" ||
            sel == "newDefaultLibrary" || sel == "newDefaultLibraryWithBundle:error:" ||
            sel == "newLibraryWithFile:error:" || sel == "newLibraryWithURL:error:" ||
            sel == "newLibraryWithData:error:" || sel == "newLibraryWithSource:options:error:" ||
            sel == "newBufferWithLength:options:" || sel == "newBufferWithBytes:length:options:" ||
            sel == "newBufferWithBytesNoCopy:length:options:deallocator:" ||
            sel == "newTextureWithDescriptor:" || sel == "newDepthStencilStateWithDescriptor:" ||
            sel == "newSamplerStateWithDescriptor:" ||
            sel == "newRenderPipelineStateWithDescriptor:error:" ||
            sel == "newRenderPipelineStateWithDescriptor:options:reflection:error:" ||
            sel == "newComputePipelineStateWithFunction:error:" ||
            sel == "newFence" || sel == "newEvent" || sel == "newSharedEvent" ||
            sel == "supportsFamily:" || sel == "supportsFeatureSet:" ||
            sel == "supportsTextureSampleCount:" || sel == "supportsVertexAmplificationCount:" ||
            sel == "recommendedMaxWorkingSetSize" || sel == "hasUnifiedMemory" ||
            sel == "maxBufferLength" || sel == "maxThreadsPerThreadgroup" ||
            sel == "argumentBuffersSupport" || sel == "readWriteTextureSupport" ||
            sel == "isLowPower" || sel == "isHeadless" || sel == "isRemovable" ||
            sel == "isDepth24Stencil8PixelFormatSupported";
    }
    if (clsName == "MTLCommandQueue") {
        return sel == "device" || sel == "commandBuffer" ||
            sel == "commandBufferWithUnretainedReferences" ||
            sel == "commandBufferWithDescriptor:" ||
            sel == "insertDebugCaptureBoundary" ||
            sel == "label" || sel == "setLabel:";
    }
    if (clsName == "MTLCommandBuffer") {
        return sel == "device" || sel == "commandQueue" || sel == "status" || sel == "error" ||
            sel == "label" || sel == "setLabel:" || sel == "commit" ||
            sel == "waitUntilCompleted" || sel == "waitUntilScheduled" || sel == "enqueue" ||
            sel == "presentDrawable:" || sel == "presentDrawable:atTime:" ||
            sel == "presentDrawable:afterMinimumDuration:" ||
            sel == "addCompletedHandler:" || sel == "addScheduledHandler:" ||
            sel == "encodeSignalEvent:value:" || sel == "encodeWaitForEvent:value:" ||
            sel == "pushDebugGroup:" || sel == "popDebugGroup" ||
            sel == "retainedReferences" || sel == "logs" ||
            sel == "errorOptions" || sel == "setErrorOptions:" ||
            sel == "kernelStartTime" || sel == "kernelEndTime" ||
            sel == "GPUStartTime" || sel == "GPUEndTime" ||
            sel == "renderCommandEncoderWithDescriptor:" ||
            sel == "parallelRenderCommandEncoderWithDescriptor:" ||
            sel == "blitCommandEncoder" || sel == "blitCommandEncoderWithDescriptor:" ||
            sel == "computeCommandEncoder" || sel == "computeCommandEncoderWithDispatchType:" ||
            sel == "computeCommandEncoderWithDescriptor:";
    }
    if (clsName == "MTLBuffer") {
        return sel == "contents" || sel == "length" || sel == "allocatedSize" ||
            sel == "device" || sel == "storageMode" || sel == "cpuCacheMode" ||
            sel == "resourceOptions" || sel == "hazardTrackingMode" ||
            sel == "gpuAddress" || sel == "setPurgeableState:" ||
            sel == "heap" || sel == "heapOffset" ||
            sel == "didModifyRange:" || sel == "addDebugMarker:range:" ||
            sel == "removeAllDebugMarkers" || sel == "label" || sel == "setLabel:" ||
            sel == "newTextureWithDescriptor:offset:bytesPerRow:";
    }
    if (clsName == "MTLTexture" || clsName == "MTLTextureDescriptor" ||
        clsName == "MTLRenderPassDescriptor" || clsName == "MTLRenderPipelineDescriptor" ||
        clsName == "MTLRenderPipelineColorAttachmentDescriptorArray" ||
        clsName == "MTLRenderPipelineColorAttachmentDescriptor" ||
        clsName == "MTLRenderPassColorAttachmentDescriptorArray" ||
        clsName == "MTLRenderPassColorAttachmentDescriptor" ||
        clsName == "MTLRenderPassDepthAttachmentDescriptor" ||
        clsName == "MTLRenderPassStencilAttachmentDescriptor" ||
        clsName == "MTLSamplerDescriptor" || clsName == "MTLDepthStencilDescriptor" ||
        clsName == "MTLStencilDescriptor" || clsName == "MTLVertexDescriptor" ||
        clsName == "MTLVertexAttributeDescriptorArray" ||
        clsName == "MTLVertexAttributeDescriptor" ||
        clsName == "MTLVertexBufferLayoutDescriptorArray" ||
        clsName == "MTLVertexBufferLayoutDescriptor" ||
        clsName == "MTLCompileOptions" || clsName == "MTLCaptureManager" ||
        clsName == "MTLDepthStencilState" || clsName == "MTLSamplerState" ||
        clsName == "MTLLibrary" || clsName == "MTLFunction" ||
        clsName == "MTLRenderPipelineState" || clsName == "MTLComputePipelineState" ||
        clsName == "MTLRenderCommandEncoder" || clsName == "MTLBlitCommandEncoder" ||
        clsName == "MTLComputeCommandEncoder" || clsName == "MTLParallelRenderCommandEncoder" ||
        clsName == "NSError") {
        return true;
    }
    if (clsName == "CADisplayLink") {
        return sel == "setPaused:" || sel == "isPaused" ||
            sel == "setPreferredFramesPerSecond:" || sel == "setFrameInterval:" ||
            sel == "preferredFramesPerSecond" || sel == "timestamp" ||
            sel == "targetTimestamp" || sel == "duration" ||
            sel == "addToRunLoop:forMode:" || sel == "removeFromRunLoop:forMode:" ||
            sel == "invalidate";
    }
    if (clsName == "NSRunLoop") {
        return sel == "addTimer:forMode:" || sel == "addPort:forMode:" ||
            sel == "removePort:forMode:" || sel == "performSelector:target:argument:order:modes:" ||
            sel == "runMode:beforeDate:" || sel == "limitDateForMode:" || sel == "currentMode";
    }
    if (clsName == "NSThread") {
        return sel == "init" || sel == "initWithTarget:selector:object:" || sel == "initWithBlock:" ||
            sel == "isMainThread" || sel == "name" || sel == "setName:" ||
            sel == "threadDictionary" || sel == "qualityOfService" || sel == "setQualityOfService:" ||
            sel == "threadPriority" || sel == "setThreadPriority:" ||
            sel == "stackSize" || sel == "setStackSize:" ||
            sel == "start" || sel == "cancel" ||
            sel == "isCancelled" || sel == "isExecuting" || sel == "isFinished";
    }
    if (clsName == "NSLock" || clsName == "NSRecursiveLock") {
        return sel == "lock" || sel == "unlock" || sel == "tryLock" ||
            sel == "name" || sel == "setName:";
    }
    if (clsName == "NSMachPort" || clsName == "NSPort") {
        return sel == "setDelegate:" || sel == "delegate" ||
            sel == "scheduleInRunLoop:forMode:" || sel == "removeFromRunLoop:forMode:" ||
            sel == "invalidate" || sel == "isValid" ||
            sel == "sendBeforeDate:components:from:reserved:" ||
            sel == "sendBeforeDate:msgid:components:from:reserved:";
    }
    if (clsName == "EAGLContext") {
        return sel == "initWithAPI:" || sel == "initWithAPI:sharegroup:";
    }
    if (clsName.find("GestureRecognizer") != std::string::npos) {
        return sel == "initWithTarget:action:" || sel == "setDelegate:" ||
            sel == "setNumberOfTapsRequired:" || sel == "setNumberOfTouchesRequired:" ||
            sel == "setMinimumNumberOfTouches:" || sel == "setMaximumNumberOfTouches:" ||
            sel == "setCancelsTouchesInView:" || sel == "setDelaysTouchesBegan:" ||
            sel == "setDelaysTouchesEnded:" || sel == "setEnabled:";
    }
    if (clsName == "AVAudioSession") {
        return sel == "setCategory:error:" || sel == "setCategory:withOptions:error:" ||
            sel == "setCategory:mode:options:error:" || sel == "setActive:error:" ||
            sel == "setActive:withOptions:error:" || sel == "category" ||
            sel == "categoryOptions" || sel == "mode" || sel == "setMode:error:" ||
            sel == "sampleRate" || sel == "preferredSampleRate" ||
            sel == "setPreferredSampleRate:error:" || sel == "IOBufferDuration" ||
            sel == "preferredIOBufferDuration" || sel == "setPreferredIOBufferDuration:error:" ||
            sel == "outputNumberOfChannels" || sel == "inputNumberOfChannels" ||
            sel == "preferredOutputNumberOfChannels" || sel == "preferredInputNumberOfChannels" ||
            sel == "setPreferredOutputNumberOfChannels:error:" ||
            sel == "setPreferredInputNumberOfChannels:error:" ||
            sel == "outputLatency" || sel == "inputLatency" || sel == "outputVolume" ||
            sel == "isOtherAudioPlaying" || sel == "isInputAvailable" || sel == "inputAvailable" ||
            sel == "secondaryAudioShouldBeSilencedHint" || sel == "overrideOutputAudioPort:error:" ||
            sel == "recordPermission" || sel == "requestRecordPermission:" ||
            sel == "availableCategories" || sel == "availableModes" ||
            sel == "availableInputs" || sel == "preferredInput" || sel == "setPreferredInput:error:" ||
            sel == "currentRoute";
    }
    if (clsName == "AVAsset" || clsName == "AVURLAsset") {
        return sel == "initWithURL:" || sel == "initWithURL:options:" ||
            sel == "URL" || sel == "duration" ||
            sel == "isPlayable" || sel == "isReadable" || sel == "hasProtectedContent" ||
            sel == "tracks" || sel == "tracksWithMediaType:" ||
            sel == "naturalSize" ||
            sel == "loadValuesAsynchronouslyForKeys:completionHandler:" ||
            sel == "statusOfValueForKey:error:";
    }
    if (clsName == "AVPlayerItem") {
        return sel == "initWithAsset:" || sel == "initWithAsset:automaticallyLoadedAssetKeys:" ||
            sel == "initWithURL:" || sel == "asset" ||
            sel == "status" || sel == "error" ||
            sel == "duration" || sel == "currentTime" ||
            sel == "isPlaybackLikelyToKeepUp" || sel == "isPlaybackBufferEmpty" ||
            sel == "isPlaybackBufferFull" || sel == "presentationSize" ||
            sel == "tracks" || sel == "canPlayFastForward" || sel == "canPlayReverse" ||
            sel == "seekToTime:" || sel == "seekToTime:completionHandler:" ||
            sel == "seekToTime:toleranceBefore:toleranceAfter:" ||
            sel == "seekToTime:toleranceBefore:toleranceAfter:completionHandler:" ||
            sel == "setForwardPlaybackEndTime:" || sel == "setReversePlaybackEndTime:" ||
            sel == "videoComposition" || sel == "setVideoComposition:" ||
            sel == "audioMix" || sel == "setAudioMix:" ||
            sel == "preferredMaximumResolution" || sel == "setPreferredMaximumResolution:";
    }
    if (clsName == "AVPlayer") {
        return sel == "initWithPlayerItem:" || sel == "initWithURL:" ||
            sel == "replaceCurrentItemWithPlayerItem:" || sel == "currentItem" ||
            sel == "status" || sel == "error" ||
            sel == "rate" || sel == "setRate:" || sel == "play" || sel == "pause" ||
            sel == "volume" || sel == "setVolume:" ||
            sel == "isMuted" || sel == "setMuted:" ||
            sel == "actionAtItemEnd" || sel == "setActionAtItemEnd:" ||
            sel == "currentTime" ||
            sel == "seekToTime:" || sel == "seekToTime:completionHandler:" ||
            sel == "seekToTime:toleranceBefore:toleranceAfter:" ||
            sel == "seekToTime:toleranceBefore:toleranceAfter:completionHandler:" ||
            sel == "timeControlStatus" || sel == "reasonForWaitingToPlay" ||
            sel == "automaticallyWaitsToMinimizeStalling" ||
            sel == "setAutomaticallyWaitsToMinimizeStalling:" ||
            sel == "addPeriodicTimeObserverForInterval:queue:usingBlock:" ||
            sel == "addBoundaryTimeObserverForTimes:queue:usingBlock:" ||
            sel == "removeTimeObserver:" ||
            sel == "allowsExternalPlayback" || sel == "setAllowsExternalPlayback:" ||
            sel == "preventsDisplaySleepDuringVideoPlayback" ||
            sel == "setPreventsDisplaySleepDuringVideoPlayback:";
    }
    if (clsName == "UIViewController" || clsName.find("ViewController") != std::string::npos) {
        return sel == "initWithNibName:bundle:" || sel == "initWithCoder:" ||
            sel == "initWithStyle:" || sel == "initWithContentRect:" ||
            sel == "initWithActivityIndicatorStyle:" || sel == "initWithFrame:" ||
            sel == "view" || sel == "setView:" || sel == "viewDidLoad" || sel == "loadView" ||
            sel == "viewWillAppear:" || sel == "viewDidAppear:" ||
            sel == "viewWillDisappear:" || sel == "viewDidDisappear:" ||
            sel == "viewWillLayoutSubviews" || sel == "viewDidLayoutSubviews" ||
            sel == "didReceiveMemoryWarning" ||
            sel == "isViewLoaded" || sel == "supportedInterfaceOrientations" ||
            sel == "interfaceOrientation" || sel == "prefersStatusBarHidden" ||
            sel == "preferredStatusBarStyle" ||
            sel == "prefersHomeIndicatorAutoHidden" || sel == "preferredScreenEdgesDeferringSystemGestures" ||
            sel == "setNeedsStatusBarAppearanceUpdate" ||
            sel == "setNeedsUpdateOfHomeIndicatorAutoHidden" ||
            sel == "setNeedsUpdateOfScreenEdgesDeferringSystemGestures" ||
            sel == "shouldAutorotate" || sel == "wantsFullScreenLayout" ||
            sel == "setWantsFullScreenLayout:" || sel == "modalPresentationStyle" ||
            sel == "setModalPresentationStyle:" || sel == "modalTransitionStyle" ||
            sel == "setModalTransitionStyle:" || sel == "edgesForExtendedLayout" ||
            sel == "setEdgesForExtendedLayout:" ||
            sel == "extendedLayoutIncludesOpaqueBars" ||
            sel == "setExtendedLayoutIncludesOpaqueBars:" ||
            sel == "automaticallyAdjustsScrollViewInsets" ||
            sel == "setAutomaticallyAdjustsScrollViewInsets:" ||
            sel == "definesPresentationContext" ||
            sel == "setDefinesPresentationContext:" ||
            sel == "providesPresentationContextTransitionStyle" ||
            sel == "setProvidesPresentationContextTransitionStyle:" ||
            sel == "preferredContentSize" || sel == "setPreferredContentSize:" ||
            sel == "title" || sel == "setTitle:" ||
            sel == "addChildViewController:" || sel == "removeFromParentViewController" ||
            sel == "willMoveToParentViewController:" || sel == "didMoveToParentViewController:" ||
            sel == "childViewControllerForStatusBarHidden" ||
            sel == "childViewControllerForStatusBarStyle" ||
            sel == "childViewControllerForHomeIndicatorAutoHidden" ||
            sel == "childViewControllerForScreenEdgesDeferringSystemGestures" ||
            sel == "childViewControllers" ||
            sel == "parentViewController" || sel == "presentingViewController" ||
            sel == "presentedViewController" || sel == "navigationController" ||
            sel == "presentViewController:animated:completion:" ||
            sel == "dismissViewControllerAnimated:completion:" ||
            sel == "tabBarController" || sel == "prefersPointerLocked" ||
            sel == "setNeedsUpdateOfPrefersPointerLocked";
    }
    if (clsName == "NSCalendar") {
        return sel == "calendarIdentifier" || sel == "timeZone" || sel == "setTimeZone:" ||
            sel == "locale" || sel == "setLocale:" || sel == "firstWeekday" ||
            sel == "setFirstWeekday:" || sel == "components:fromDate:" ||
            sel == "dateFromComponents:";
    }
    if (clsName == "NSTimeZone") {
        return sel == "name" || sel == "abbreviation" || sel == "secondsFromGMT" ||
            sel == "secondsFromGMTForDate:" || sel == "isDaylightSavingTime";
    }
    if (clsName == "GKLocalPlayer") {
        return sel == "isAuthenticated" || sel == "alias" || sel == "displayName" ||
            sel == "playerID" || sel == "gamePlayerID" || sel == "teamPlayerID" ||
            sel == "authenticateHandler" || sel == "setAuthenticateHandler:" ||
            sel == "isUnderage" || sel == "isMultiplayerGamingRestricted";
    }
    if (clsName == "SKPaymentQueue") {
        return sel == "transactions" || sel == "addTransactionObserver:" ||
            sel == "removeTransactionObserver:" || sel == "restoreCompletedTransactions";
    }
    if (clsName == "NSDateFormatter") {
        return sel == "setDateFormat:" || sel == "dateFormat" || sel == "setLocale:" ||
            sel == "setTimeZone:" || sel == "stringFromDate:" || sel == "dateFromString:";
    }
    if (clsName == "NSNumberFormatter") {
        return sel == "setNumberStyle:" || sel == "setLocale:" || sel == "stringFromNumber:" ||
            sel == "numberFromString:" || sel == "decimalSeparator" ||
            sel == "groupingSeparator" || sel == "currencyCode" || sel == "currencySymbol";
    }
    if (clsName == "UIPasteboard") {
        return sel == "string" || sel == "setString:" || sel == "hasStrings";
    }
    if (clsName == "NSHTTPCookieStorage") {
        return sel == "cookies" || sel == "cookiesForURL:" || sel == "setCookie:" || sel == "deleteCookie:";
    }
    if (clsName == "NSURLRequest" || clsName == "NSMutableURLRequest") {
        return sel == "initWithURL:" || sel == "initWithURL:cachePolicy:timeoutInterval:" ||
            sel == "URL" || sel == "HTTPMethod" || sel == "setHTTPMethod:" ||
            sel == "HTTPBody" || sel == "setHTTPBody:" ||
            sel == "allHTTPHeaderFields" || sel == "setAllHTTPHeaderFields:" ||
            sel == "valueForHTTPHeaderField:" || sel == "setValue:forHTTPHeaderField:" ||
            sel == "addValue:forHTTPHeaderField:" ||
            sel == "timeoutInterval" || sel == "setTimeoutInterval:" ||
            sel == "cachePolicy" || sel == "setCachePolicy:" ||
            sel == "allowsCellularAccess" || sel == "setAllowsCellularAccess:" ||
            sel == "networkServiceType" || sel == "setNetworkServiceType:" ||
            sel == "mainDocumentURL" || sel == "setMainDocumentURL:" ||
            sel == "HTTPShouldHandleCookies" || sel == "setHTTPShouldHandleCookies:" ||
            sel == "HTTPShouldUsePipelining" || sel == "setHTTPShouldUsePipelining:" ||
            sel == "copy" || sel == "mutableCopy";
    }
    if (clsName == "NSURLConnection") {
        return sel == "initWithRequest:delegate:" ||
            sel == "initWithRequest:delegate:startImmediately:" ||
            sel == "start" || sel == "cancel" ||
            sel == "scheduleInRunLoop:forMode:" || sel == "unscheduleFromRunLoop:forMode:";
    }
    if (clsName == "NSURLSession") {
        return sel == "dataTaskWithRequest:" || sel == "dataTaskWithURL:" ||
            sel == "dataTaskWithRequest:completionHandler:" ||
            sel == "dataTaskWithURL:completionHandler:" ||
            sel == "downloadTaskWithRequest:" || sel == "downloadTaskWithURL:" ||
            sel == "uploadTaskWithRequest:fromData:" || sel == "uploadTaskWithRequest:fromFile:" ||
            sel == "configuration" || sel == "delegate" ||
            sel == "invalidateAndCancel" || sel == "finishTasksAndInvalidate" ||
            sel == "flushWithCompletionHandler:" || sel == "resetWithCompletionHandler:" ||
            sel == "getAllTasksWithCompletionHandler:";
    }
    if (clsName == "NSURLSessionTask" || clsName == "NSURLSessionDataTask" ||
        clsName == "NSURLSessionDownloadTask" || clsName == "NSURLSessionUploadTask") {
        return sel == "resume" || sel == "suspend" || sel == "cancel" || sel == "state" ||
            sel == "taskIdentifier" || sel == "originalRequest" || sel == "currentRequest" ||
            sel == "response" || sel == "error" || sel == "priority" || sel == "setPriority:" ||
            sel == "taskDescription" || sel == "setTaskDescription:";
    }
    if (clsName == "NSURLSessionConfiguration") {
        return sel == "timeoutIntervalForRequest" || sel == "setTimeoutIntervalForRequest:" ||
            sel == "timeoutIntervalForResource" || sel == "setTimeoutIntervalForResource:" ||
            sel == "requestCachePolicy" || sel == "setRequestCachePolicy:" ||
            sel == "HTTPAdditionalHeaders" || sel == "setHTTPAdditionalHeaders:" ||
            sel == "allowsCellularAccess" || sel == "setAllowsCellularAccess:" ||
            sel == "URLCache" || sel == "setURLCache:" ||
            sel == "HTTPCookieStorage" || sel == "setHTTPCookieStorage:" ||
            sel == "sessionSendsLaunchEvents" || sel == "setSessionSendsLaunchEvents:" ||
            sel == "discretionary" || sel == "setDiscretionary:" ||
            sel == "networkServiceType" || sel == "setNetworkServiceType:";
    }
    if (clsName == "NSURLComponents") {
        return sel == "URL" || sel == "string" || sel == "scheme" || sel == "host" ||
            sel == "path" || sel == "query" || sel == "queryItems" || sel == "port";
    }
    if (clsName == "NSURLCache") {
        return sel == "memoryCapacity" || sel == "setMemoryCapacity:" ||
            sel == "diskCapacity" || sel == "setDiskCapacity:" ||
            sel == "removeAllCachedResponses" || sel == "cachedResponseForRequest:";
    }
    if (clsName == "NSURLResponse" || clsName == "NSHTTPURLResponse") {
        return sel == "URL" || sel == "MIMEType" || sel == "expectedContentLength" ||
            sel == "statusCode" || sel == "allHeaderFields";
    }
    if (clsName == "CKContainer") {
        return sel == "accountStatusWithCompletionHandler:" ||
            sel == "fetchUserRecordIDWithCompletionHandler:" ||
            sel == "containerIdentifier";
    }
    return false;
}

bool isExtendedHleClassSelector(const std::string& clsName, const std::string& sel) {
    if (clsName == "NSProcessInfo") return sel == "processInfo";
    if (clsName == "UIDevice") return sel == "currentDevice";
    if (clsName == "NSBundle") return sel == "mainBundle";
    if (clsName == "NSFileManager") return sel == "defaultManager";
    if (clsName == "NSUserDefaults") {
        return sel == "standardUserDefaults" || sel == "resetStandardUserDefaults";
    }
    if (clsName == "NSNotificationCenter") return sel == "defaultCenter";
    if (clsName == "NSNotification") {
        return sel == "notificationWithName:object:" || sel == "notificationWithName:object:userInfo:";
    }
    if (clsName == "UIApplication") return sel == "sharedApplication";
    if (clsName == "NSLocale") {
        return sel == "currentLocale" || sel == "autoupdatingCurrentLocale" ||
            sel == "systemLocale" || sel == "preferredLanguages" ||
            sel == "componentsFromLocaleIdentifier:" ||
            sel == "canonicalLocaleIdentifierFromString:" ||
            sel == "canonicalLanguageIdentifierFromString:" ||
            sel == "localeIdentifierFromComponents:" ||
            sel == "localeWithLocaleIdentifier:" ||
            sel == "availableLocaleIdentifiers" ||
            sel == "ISOLanguageCodes" || sel == "ISOCountryCodes" ||
            sel == "ISOCurrencyCodes" || sel == "commonISOCurrencyCodes" ||
            sel == "preferredLocalizations";
    }
    if (clsName == "NSURL") {
        return sel == "fileURLWithPath:" || sel == "fileURLWithPath:isDirectory:" || sel == "URLWithString:";
    }
    if (clsName == "NSArray" || clsName == "NSMutableArray") {
        return sel == "array" || sel == "arrayWithObject:" || sel == "arrayWithObjects:" ||
            sel == "arrayWithObjects:count:" ||
            sel == "arrayWithCapacity:" || sel == "arrayWithArray:";
    }
    if (clsName == "NSDictionary" || clsName == "NSMutableDictionary") {
        return sel == "dictionary" || sel == "dictionaryWithObject:forKey:" ||
            sel == "dictionaryWithObjects:forKeys:count:" ||
            sel == "dictionaryWithObjectsAndKeys:" ||
            sel == "dictionaryWithCapacity:" || sel == "dictionaryWithDictionary:";
    }
    if (clsName == "NSSet" || clsName == "NSMutableSet") {
        return sel == "set" || sel == "setWithObject:" || sel == "setWithObjects:" ||
            sel == "setWithArray:" ||
            sel == "setWithCapacity:" || sel == "setWithSet:";
    }
    if (clsName == "NSDate") {
        return sel == "date" || sel == "distantFuture" || sel == "distantPast" ||
            sel == "dateWithTimeIntervalSince1970:" || sel == "dateWithTimeIntervalSinceNow:" ||
            sel == "timeIntervalSinceReferenceDate";
    }
    if (clsName == "NSData" || clsName == "NSMutableData") {
        return sel == "data" || sel == "dataWithCapacity:" || sel == "dataWithLength:" ||
            sel == "dataWithBytes:length:" || sel == "dataWithBytesNoCopy:length:";
    }
    if (clsName == "NSNull") return sel == "null";
    if (clsName == "NSUUID") return sel == "UUID";
    if (clsName == "NSOperationQueue") return sel == "mainQueue" || sel == "currentQueue";
    if (clsName == "NSTimer") {
        return sel == "scheduledTimerWithTimeInterval:target:selector:userInfo:repeats:" ||
            sel == "timerWithTimeInterval:target:selector:userInfo:repeats:";
    }
    if (clsName == "NSValue") {
        return sel == "valueWithPointer:" || sel == "valueWithCGPoint:" ||
            sel == "valueWithCGSize:" || sel == "valueWithCGRect:";
    }
    if (clsName == "UIImage") {
        return sel == "imageNamed:" || sel == "imageWithContentsOfFile:";
    }
    if (clsName == "UIFont") {
        return sel == "systemFontOfSize:" || sel == "boldSystemFontOfSize:" || sel == "fontWithName:size:";
    }
    if (clsName == "NSNumber") {
        return sel == "numberWithBool:" || sel == "numberWithChar:" || sel == "numberWithUnsignedChar:" ||
            sel == "numberWithShort:" || sel == "numberWithUnsignedShort:" ||
            sel == "numberWithInt:" || sel == "numberWithUnsignedInt:" ||
            sel == "numberWithLong:" || sel == "numberWithUnsignedLong:" ||
            sel == "numberWithInteger:" || sel == "numberWithUnsignedInteger:" ||
            sel == "numberWithLongLong:" || sel == "numberWithUnsignedLongLong:" ||
            sel == "numberWithFloat:" || sel == "numberWithDouble:";
    }
    if (clsName == "MTLTextureDescriptor") {
        return sel == "texture2DDescriptorWithPixelFormat:width:height:mipmapped:" ||
            sel == "textureCubeDescriptorWithPixelFormat:size:mipmapped:" ||
            sel == "textureBufferDescriptorWithPixelFormat:width:resourceOptions:usage:";
    }
    if (clsName == "MTLRenderPassDescriptor") return sel == "renderPassDescriptor";
    if (clsName == "MTLVertexDescriptor") return sel == "vertexDescriptor";
    if (clsName == "MTLCaptureManager") return sel == "sharedCaptureManager";
    if (clsName == "NSError") return sel == "errorWithDomain:code:userInfo:";
    if (clsName == "NSString") return sel == "stringWithFormat:";
    if (clsName == "UIView" || clsName == "VCBoot_GlView") return sel == "layerClass";
    if (clsName == "CADisplayLink") return sel == "displayLinkWithTarget:selector:";
    if (clsName == "NSRunLoop") return sel == "mainRunLoop" || sel == "currentRunLoop";
    if (clsName == "NSThread") {
        return sel == "currentThread" || sel == "mainThread" || sel == "isMainThread" ||
            sel == "isMultiThreaded" || sel == "sleepForTimeInterval:" ||
            sel == "sleepUntilDate:" || sel == "detachNewThreadSelector:toTarget:withObject:" ||
            sel == "detachNewThreadWithBlock:";
    }
    if (clsName == "NSMachPort" || clsName == "NSPort") return sel == "port";
    if (clsName == "EAGLContext") return sel == "setCurrentContext:";
    if (clsName == "AVAudioSession") return sel == "sharedInstance";
    if (clsName == "AVAsset" || clsName == "AVURLAsset") {
        return sel == "assetWithURL:" || sel == "URLAssetWithURL:options:";
    }
    if (clsName == "AVPlayerItem") {
        return sel == "playerItemWithAsset:" || sel == "playerItemWithURL:";
    }
    if (clsName == "AVPlayer") {
        return sel == "playerWithPlayerItem:" || sel == "playerWithURL:";
    }
    if (clsName == "AVPlayerLayer") {
        return sel == "playerLayerWithPlayer:";
    }
    if (clsName == "GCController") {
        return sel == "controllers" || sel == "current" ||
            sel == "shouldMonitorBackgroundEvents" || sel == "setShouldMonitorBackgroundEvents:" ||
            sel == "supportsWirelessController" ||
            sel == "startWirelessControllerDiscoveryWithCompletionHandler:" ||
            sel == "stopWirelessControllerDiscovery";
    }
    if (clsName == "GCKeyboard") return sel == "coalescedKeyboard";
    if (clsName == "GCMouse") return sel == "current" || sel == "mice";
    if (clsName == "NSCalendar") {
        return sel == "currentCalendar" || sel == "autoupdatingCurrentCalendar" ||
            sel == "calendarWithIdentifier:";
    }
    if (clsName == "NSTimeZone") {
        return sel == "localTimeZone" || sel == "defaultTimeZone" ||
            sel == "systemTimeZone" || sel == "timeZoneWithName:" ||
            sel == "timeZoneForSecondsFromGMT:" || sel == "timeZoneWithAbbreviation:";
    }
    if (clsName == "GKLocalPlayer") return sel == "localPlayer";
    if (clsName == "SKPaymentQueue") return sel == "defaultQueue" || sel == "canMakePayments";
    if (clsName == "NSURLSession") {
        return sel == "sharedSession" || sel == "sessionWithConfiguration:" ||
            sel == "sessionWithConfiguration:delegate:delegateQueue:";
    }
    if (clsName == "NSURLSessionConfiguration") {
        return sel == "defaultSessionConfiguration" || sel == "ephemeralSessionConfiguration" ||
            sel == "backgroundSessionConfigurationWithIdentifier:";
    }
    if (clsName == "NSURLRequest" || clsName == "NSMutableURLRequest") {
        return sel == "requestWithURL:" || sel == "requestWithURL:cachePolicy:timeoutInterval:";
    }
    if (clsName == "NSURLConnection") {
        return sel == "canHandleRequest:" ||
            sel == "sendSynchronousRequest:returningResponse:error:" ||
            sel == "sendAsynchronousRequest:queue:completionHandler:" ||
            sel == "connectionWithRequest:delegate:";
    }
    if (clsName == "NSURLComponents") {
        return sel == "componentsWithString:" || sel == "componentsWithURL:resolvingAgainstBaseURL:";
    }
    if (clsName == "NSURLCache") {
        return sel == "sharedURLCache";
    }
    if (clsName == "CKContainer") {
        return sel == "defaultContainer" || sel == "containerWithIdentifier:";
    }
    if (clsName == "NSHTTPCookieStorage") return sel == "sharedHTTPCookieStorage";
    if (clsName == "UIPasteboard") return sel == "generalPasteboard";
    if (clsName == "NSCharacterSet") {
        return sel == "whitespaceCharacterSet" || sel == "whitespaceAndNewlineCharacterSet" ||
            sel == "newlineCharacterSet" || sel == "alphanumericCharacterSet" ||
            sel == "letterCharacterSet" || sel == "decimalDigitCharacterSet" ||
            sel == "URLQueryAllowedCharacterSet" || sel == "characterSetWithCharactersInString:";
    }
    if (clsName == "NSJSONSerialization") return sel == "isValidJSONObject:";
    return false;
}

bool tryHandleExtendedObjcMsgSend(
    HleDispatchContext& ctx,
    uint64_t rx,
    const std::string& rxDesc,
    const std::string& rxBindCls,
    const std::string& instCls,
    const std::string& selStr
) {
    auto& st = ctx.cpu.state();
    uint8_t* mem = ctx.cpu.memoryBase();
    const size_t memSize = ctx.cpu.memorySize();

    // 1. Class methods
    if (!rxBindCls.empty()) {
        if (rxBindCls == "NSProcessInfo" && selStr == "processInfo") {
            const uint64_t h = ctx.runtime.getOrCreateSingleton("NSProcessInfo");
            logHle(ctx, "HLE [NSProcessInfo processInfo] -> singleton");
            ctx.cpu.resumeFromShim(h);
            return true;
        }
        if (rxBindCls == "UIDevice" && selStr == "currentDevice") {
            const uint64_t h = ctx.runtime.getOrCreateSingleton("UIDevice");
            logHle(ctx, "HLE [UIDevice currentDevice] -> singleton");
            ctx.cpu.resumeFromShim(h);
            return true;
        }
        if (rxBindCls == "NSBundle" && selStr == "mainBundle") {
            const uint64_t h = ctx.runtime.getOrCreateSingleton("NSBundle");
            logHle(ctx, "HLE [NSBundle mainBundle] -> singleton (" + ctx.runtime.appBundleDirName() + ")");
            ctx.cpu.resumeFromShim(h);
            return true;
        }
        if (rxBindCls == "NSFileManager" && selStr == "defaultManager") {
            const uint64_t h = ctx.runtime.getOrCreateSingleton("NSFileManager");
            logHle(ctx, "HLE [NSFileManager defaultManager] -> singleton");
            ctx.cpu.resumeFromShim(h);
            return true;
        }
        if (rxBindCls == "NSUserDefaults" && selStr == "standardUserDefaults") {
            const uint64_t h = ctx.runtime.getOrCreateSingleton("NSUserDefaults");
            logHle(ctx, "HLE [NSUserDefaults standardUserDefaults] -> singleton");
            ctx.cpu.resumeFromShim(h);
            return true;
        }
        if (rxBindCls == "NSUserDefaults" && selStr == "resetStandardUserDefaults") {
            logHle(ctx, "HLE [NSUserDefaults resetStandardUserDefaults] -> no-op");
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (rxBindCls == "NSNotificationCenter" && selStr == "defaultCenter") {
            const uint64_t h = ctx.runtime.getOrCreateSingleton("NSNotificationCenter");
            logHle(ctx, "HLE [NSNotificationCenter defaultCenter] -> singleton");
            ctx.cpu.resumeFromShim(h);
            return true;
        }
        if (rxBindCls == "UIApplication" && selStr == "sharedApplication") {
            const uint64_t h = ctx.runtime.getOrCreateSingleton("UIApplication");
            logHle(ctx, "HLE [UIApplication sharedApplication] -> singleton");
            ctx.cpu.resumeFromShim(h);
            return true;
        }
        if (rxBindCls == "NSLocale") {
            if (selStr == "currentLocale" || selStr == "autoupdatingCurrentLocale" || selStr == "systemLocale") {
                const uint64_t h = ctx.runtime.getOrCreateSingleton("NSLocale");
                logHle(ctx, "HLE [NSLocale " + selStr + "] -> en_US");
                ctx.cpu.resumeFromShim(h);
                return true;
            }
            if (selStr == "localeWithLocaleIdentifier:") {
                std::string ident;
                readObjcStrOrCFStr(ctx, st.x[2], ident);
                const uint64_t h = ctx.runtime.createObjectInstance("NSLocale", 0);
                ctx.runtime.setObjStrProp(h, "identifier", ident.empty() ? "en_US" : ident);
                logHle(ctx, "HLE [NSLocale localeWithLocaleIdentifier:\"" + ident + "\"]");
                ctx.cpu.resumeFromShim(h);
                return true;
            }
            if (selStr == "preferredLanguages" || selStr == "preferredLocalizations") {
                const uint64_t arr = ctx.runtime.createObjectInstance("NSArray", 0);
                ctx.runtime.arrayAppend(arr, ctx.runtime.createStringObject("en-US"));
                logHle(ctx, "HLE [NSLocale " + selStr + "] -> [\"en-US\"]");
                ctx.cpu.resumeFromShim(arr);
                return true;
            }
            if (selStr == "componentsFromLocaleIdentifier:") {
                std::string ident;
                readObjcStrOrCFStr(ctx, st.x[2], ident);
                if (ident.empty()) ident = "en-US";
                std::string lang = "en";
                std::string country = "US";
                const size_t sep = ident.find_first_of("-_");
                if (sep != std::string::npos) {
                    lang = ident.substr(0, sep);
                    country = ident.substr(sep + 1);
                    const size_t sep2 = country.find_first_of("-_");
                    if (sep2 != std::string::npos) country = country.substr(0, sep2);
                } else {
                    lang = ident;
                }
                const uint64_t dict = ctx.runtime.createObjectInstance("NSDictionary", 0);
                ctx.runtime.dictSet(dict, "kCFLocaleLanguageCodeKey", ctx.runtime.createStringObject(lang));
                ctx.runtime.dictSet(dict, "kCFLocaleCountryCodeKey", ctx.runtime.createStringObject(country));
                ctx.runtime.dictSet(dict, "kCFLocaleIdentifierKey", ctx.runtime.createStringObject(ident));
                ctx.runtime.dictSet(dict, "kCFLocaleCurrencyCodeKey", ctx.runtime.createStringObject("USD"));
                ctx.runtime.dictSet(dict, "kCFLocaleCurrencySymbolKey", ctx.runtime.createStringObject("$"));
                ctx.runtime.dictSet(dict, "kCFLocaleDecimalSeparatorKey", ctx.runtime.createStringObject("."));
                ctx.runtime.dictSet(dict, "kCFLocaleGroupingSeparatorKey", ctx.runtime.createStringObject(","));
                logHle(ctx, "HLE [NSLocale componentsFromLocaleIdentifier:\"" + ident + "\"] -> {lang=\"" + lang + "\", country=\"" + country + "\"}");
                ctx.cpu.resumeFromShim(dict);
                return true;
            }
            if (selStr == "canonicalLocaleIdentifierFromString:" ||
                selStr == "canonicalLanguageIdentifierFromString:") {
                std::string ident;
                readObjcStrOrCFStr(ctx, st.x[2], ident);
                if (ident.empty()) ident = "en_US";
                std::replace(ident.begin(), ident.end(), '-', '_');
                ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(ident));
                return true;
            }
            if (selStr == "localeIdentifierFromComponents:") {
                std::string lang = "en";
                std::string country = "US";
                uint64_t lv = 0, cv = 0;
                if (ctx.runtime.dictGet(st.x[2], "kCFLocaleLanguageCodeKey", lv)) readObjcStrOrCFStr(ctx, lv, lang);
                if (ctx.runtime.dictGet(st.x[2], "kCFLocaleCountryCodeKey", cv)) readObjcStrOrCFStr(ctx, cv, country);
                ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(country.empty() ? lang : (lang + "_" + country)));
                return true;
            }
            if (selStr == "availableLocaleIdentifiers") {
                const uint64_t arr = ctx.runtime.createObjectInstance("NSArray", 0);
                ctx.runtime.arrayAppend(arr, ctx.runtime.createStringObject("en_US"));
                ctx.cpu.resumeFromShim(arr);
                return true;
            }
            if (selStr == "ISOLanguageCodes") {
                const uint64_t arr = ctx.runtime.createObjectInstance("NSArray", 0);
                ctx.runtime.arrayAppend(arr, ctx.runtime.createStringObject("en"));
                ctx.cpu.resumeFromShim(arr);
                return true;
            }
            if (selStr == "ISOCountryCodes") {
                const uint64_t arr = ctx.runtime.createObjectInstance("NSArray", 0);
                ctx.runtime.arrayAppend(arr, ctx.runtime.createStringObject("US"));
                ctx.cpu.resumeFromShim(arr);
                return true;
            }
            if (selStr == "ISOCurrencyCodes" || selStr == "commonISOCurrencyCodes") {
                const uint64_t arr = ctx.runtime.createObjectInstance("NSArray", 0);
                ctx.runtime.arrayAppend(arr, ctx.runtime.createStringObject("USD"));
                ctx.cpu.resumeFromShim(arr);
                return true;
            }
        }
        if (rxBindCls == "NSURL" &&
            (selStr == "fileURLWithPath:" || selStr == "fileURLWithPath:isDirectory:" || selStr == "URLWithString:")) {
            std::string path;
            readObjcStrOrCFStr(ctx, st.x[2], path);
            const uint64_t u = ctx.runtime.createObjectInstance("NSURL", 0);
            ctx.runtime.setObjStrProp(u, "path", path);
            ctx.runtime.setObjProp(u, "isFileURL", selStr == "URLWithString:" ? 0 : 1);
            logHle(ctx, "HLE [NSURL " + selStr + " \"" + path + "\"]");
            ctx.cpu.resumeFromShim(u);
            return true;
        }
        if (rxBindCls == "NSArray" || rxBindCls == "NSMutableArray") {
            if (selStr == "array") {
                const uint64_t a = ctx.runtime.createObjectInstance(rxBindCls, 0);
                ctx.cpu.resumeFromShim(a);
                return true;
            }
            if (selStr == "arrayWithObject:") {
                const uint64_t a = ctx.runtime.createObjectInstance(rxBindCls, 0);
                if (st.x[2] != 0) ctx.runtime.arrayAppend(a, st.x[2]);
                ctx.cpu.resumeFromShim(a);
                return true;
            }
            if (selStr == "arrayWithObjects:count:") {
                const uint64_t a = ctx.runtime.createObjectInstance(rxBindCls, 0);
                const uint64_t ptr = st.x[2];
                const uint64_t cnt = std::min<uint64_t>(st.x[3], 64ULL);
                if (ptr != 0 && ptr + cnt * 8ULL <= memSize) {
                    for (uint64_t i = 0; i < cnt; ++i) {
                        uint64_t item = 0;
                        std::memcpy(&item, mem + ptr + i * 8ULL, 8);
                        ctx.runtime.arrayAppend(a, item);
                    }
                }
                ctx.cpu.resumeFromShim(a);
                return true;
            }
            if (selStr == "arrayWithCapacity:") {
                const uint64_t a = ctx.runtime.createObjectInstance(rxBindCls, 0);
                ctx.cpu.resumeFromShim(a);
                return true;
            }
            if (selStr == "arrayWithArray:") {
                const uint64_t a = ctx.runtime.createObjectInstance(rxBindCls, 0);
                if (const auto* src = ctx.runtime.arrayItems(st.x[2])) {
                    for (uint64_t it : *src) ctx.runtime.arrayAppend(a, it);
                }
                ctx.cpu.resumeFromShim(a);
                return true;
            }
            if (selStr == "arrayWithObjects:") {
                const uint64_t a = ctx.runtime.createObjectInstance(rxBindCls, 0);
                if (st.x[2] != 0) {
                    ctx.runtime.arrayAppend(a, st.x[2]);
                    for (uint64_t i = 0; i < 64ULL; ++i) {
                        const uint64_t addr = st.sp + i * 8ULL;
                        if (!inGuestRange(addr, 8ULL, memSize)) break;
                        uint64_t v = 0;
                        std::memcpy(&v, mem + addr, 8);
                        if (v == 0) break;
                        ctx.runtime.arrayAppend(a, v);
                    }
                }
                ctx.cpu.resumeFromShim(a);
                return true;
            }
        }
        if (rxBindCls == "NSDictionary" || rxBindCls == "NSMutableDictionary") {
            if (selStr == "dictionary" || selStr == "dictionaryWithCapacity:") {
                const uint64_t d = ctx.runtime.createObjectInstance(rxBindCls, 0);
                ctx.cpu.resumeFromShim(d);
                return true;
            }
            if (selStr == "dictionaryWithDictionary:") {
                const uint64_t d = ctx.runtime.createObjectInstance(rxBindCls, 0);
                if (const auto* src = ctx.runtime.dictItems(st.x[2])) {
                    for (const auto& kv : *src) ctx.runtime.dictSet(d, kv.first, kv.second);
                }
                ctx.cpu.resumeFromShim(d);
                return true;
            }
            if (selStr == "dictionaryWithObject:forKey:") {
                const uint64_t d = ctx.runtime.createObjectInstance(rxBindCls, 0);
                std::string k;
                if (readObjcStrOrCFStr(ctx, st.x[3], k)) {
                    ctx.runtime.dictSet(d, k, st.x[2]);
                }
                ctx.cpu.resumeFromShim(d);
                return true;
            }
            if (selStr == "dictionaryWithObjects:forKeys:count:") {
                const uint64_t d = ctx.runtime.createObjectInstance(rxBindCls, 0);
                const uint64_t objs = st.x[2];
                const uint64_t keys = st.x[3];
                const uint64_t cnt = std::min<uint64_t>(st.x[4], 64ULL);
                if (objs != 0 && keys != 0 && objs + cnt * 8ULL <= memSize && keys + cnt * 8ULL <= memSize) {
                    for (uint64_t i = 0; i < cnt; ++i) {
                        uint64_t ov = 0, kv = 0;
                        std::memcpy(&ov, mem + objs + i * 8ULL, 8);
                        std::memcpy(&kv, mem + keys + i * 8ULL, 8);
                        std::string k;
                        if (readObjcStrOrCFStr(ctx, kv, k)) ctx.runtime.dictSet(d, k, ov);
                    }
                }
                ctx.cpu.resumeFromShim(d);
                return true;
            }
            if (selStr == "dictionaryWithObjectsAndKeys:") {
                const uint64_t d = ctx.runtime.createObjectInstance(rxBindCls, 0);
                uint64_t curObj = st.x[2];
                size_t vaIdx = 0;
                std::string keysDbg;
                while (curObj != 0 && vaIdx < 64u) {
                    const uint64_t kAddr = st.sp + static_cast<uint64_t>(vaIdx) * 8ULL;
                    if (!inGuestRange(kAddr, 8ULL, memSize)) break;
                    uint64_t curKey = 0;
                    std::memcpy(&curKey, mem + kAddr, 8);
                    if (curKey == 0) break;
                    std::string k;
                    if (readObjcStrOrCFStr(ctx, curKey, k)) {
                        ctx.runtime.dictSet(d, k, curObj);
                        if (!keysDbg.empty()) keysDbg += ", ";
                        keysDbg += k;
                    }
                    vaIdx++;
                    const uint64_t oAddr = st.sp + static_cast<uint64_t>(vaIdx) * 8ULL;
                    if (!inGuestRange(oAddr, 8ULL, memSize)) break;
                    std::memcpy(&curObj, mem + oAddr, 8);
                    vaIdx++;
                }
                logHle(ctx, "HLE [" + rxBindCls + " dictionaryWithObjectsAndKeys:] (" +
                    std::to_string(vaIdx / 2u) + " pairs: " + keysDbg + ")");
                ctx.cpu.resumeFromShim(d);
                return true;
            }
        }
        if (rxBindCls == "NSSet" || rxBindCls == "NSMutableSet") {
            const uint64_t s = ctx.runtime.createObjectInstance(rxBindCls, 0);
            if (selStr == "setWithObject:" && st.x[2] != 0) {
                ctx.runtime.arrayAppend(s, st.x[2]);
            } else if (selStr == "setWithObjects:" && st.x[2] != 0) {
                ctx.runtime.arrayAppend(s, st.x[2]);
                for (uint64_t i = 0; i < 64ULL; ++i) {
                    const uint64_t addr = st.sp + i * 8ULL;
                    if (!inGuestRange(addr, 8ULL, memSize)) break;
                    uint64_t v = 0;
                    std::memcpy(&v, mem + addr, 8);
                    if (v == 0) break;
                    ctx.runtime.arrayAppend(s, v);
                }
            } else if (selStr == "setWithArray:" || selStr == "setWithSet:") {
                if (const auto* src = ctx.runtime.arrayItems(st.x[2])) {
                    for (uint64_t it : *src) {
                        const auto* dst = ctx.runtime.arrayItems(s);
                        if (!dst || std::find(dst->begin(), dst->end(), it) == dst->end()) {
                            ctx.runtime.arrayAppend(s, it);
                        }
                    }
                }
            }
            ctx.cpu.resumeFromShim(s);
            return true;
        }
        if (rxBindCls == "NSDate") {
            struct timespec ts{};
            ::clock_gettime(CLOCK_REALTIME, &ts);
            const double now = static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) * 1e-9;
            if (selStr == "timeIntervalSinceReferenceDate") {
                setDoubleRet(ctx, now - 978307200.0);
                return true;
            }
            const uint64_t d = ctx.runtime.createObjectInstance("NSDate", 0);
            double val = now;
            if (selStr == "distantFuture") val = 64092211200.0;
            else if (selStr == "distantPast") val = -63114076800.0;
            else if (selStr == "dateWithTimeIntervalSince1970:") val = ctx.cpu.getDoubleReg(0);
            else if (selStr == "dateWithTimeIntervalSinceNow:") val = now + ctx.cpu.getDoubleReg(0);
            ctx.runtime.setObjDoubleProp(d, "ts", val);
            ctx.cpu.resumeFromShim(d);
            return true;
        }
        if (rxBindCls == "NSData" || rxBindCls == "NSMutableData") {
            const uint64_t d = ctx.runtime.createObjectInstance(rxBindCls, 0);
            uint64_t ptr = 0, len = 0;
            if (selStr == "dataWithLength:" && st.x[2] > 0) {
                len = st.x[2];
                ptr = allocGuestHeap(ctx, len, true);
                if (ptr == 0) len = 0;
            } else if ((selStr == "dataWithBytes:length:" || selStr == "dataWithBytesNoCopy:length:") &&
                       st.x[2] != 0 && st.x[3] > 0) {
                len = st.x[3];
                ptr = allocGuestHeap(ctx, len, false);
                if (ptr != 0 && st.x[2] <= memSize && memSize - static_cast<size_t>(st.x[2]) >= len) {
                    std::memcpy(mem + ptr, mem + st.x[2], static_cast<size_t>(len));
                } else {
                    ptr = 0;
                    len = 0;
                }
            }
            ctx.runtime.setObjProp(d, "ptr", ptr);
            ctx.runtime.setObjProp(d, "len", len);
            ctx.cpu.resumeFromShim(d);
            return true;
        }
        if (rxBindCls == "NSNull" && selStr == "null") {
            ctx.cpu.resumeFromShim(ctx.runtime.getOrCreateSingleton("NSNull"));
            return true;
        }
        if (rxBindCls == "NSUUID" && selStr == "UUID") {
            ctx.cpu.resumeFromShim(ctx.runtime.createObjectInstance("NSUUID", 0));
            return true;
        }
        if (rxBindCls == "NSOperationQueue" && (selStr == "mainQueue" || selStr == "currentQueue")) {
            ctx.cpu.resumeFromShim(ctx.runtime.getOrCreateSingleton("NSOperationQueue_main"));
            return true;
        }
        if (rxBindCls == "NSTimer") {
            const uint64_t t = ctx.runtime.createObjectInstance("NSTimer", 0);
            const double iv = ctx.cpu.getDoubleReg(0);
            const uint64_t target = st.x[2];
            const uint64_t selPtr = st.x[3];
            const uint64_t userInfo = st.x[4];
            const bool repeats = (st.x[5] & 1ULL) != 0ULL;
            const bool scheduled = (selStr == "scheduledTimerWithTimeInterval:target:selector:userInfo:repeats:");
            const std::string cbSel = readGuestCStr(mem, memSize, selPtr, 128);
            ctx.runtime.setObjProp(t, "valid", 1);
            ctx.runtime.setObjDoubleProp(t, "interval", iv);
            ctx.runtime.setObjProp(t, "target", target);
            ctx.runtime.setObjProp(t, "selector", selPtr);
            ctx.runtime.setObjProp(t, "userInfo", userInfo);
            ctx.runtime.setObjProp(t, "repeats", repeats ? 1ULL : 0ULL);
            ctx.runtime.setObjProp(t, "scheduled", scheduled ? 1ULL : 0ULL);
            if ((selStr == "scheduledTimerWithTimeInterval:target:selector:userInfo:repeats:" ||
                 selStr == "timerWithTimeInterval:target:selector:userInfo:repeats:") &&
                target != 0 && !cbSel.empty()) {
                PendingTimerRecord tr;
                tr.handle = t;
                tr.target = target;
                tr.selPtr = selPtr;
                tr.selName = cbSel;
                tr.userInfo = userInfo;
                tr.intervalSec = iv;
                tr.repeats = repeats;
                tr.scheduled = scheduled;
                tr.valid = true;
                ctx.timers.push_back(tr);
                if (scheduled) ctx.timerScheduleCount++;
            }
            std::ostringstream ts;
            ts << "HLE [NSTimer " << selStr << "] iv=" << iv
               << " tgt=0x" << std::hex << target << " sel=\"" << cbSel
               << "\" rep=" << (repeats ? 1 : 0) << " sched=" << (scheduled ? 1 : 0)
               << " ui=0x" << userInfo << std::dec << " -> 0x" << std::hex << t;
            logHle(ctx, ts.str());
            ctx.cpu.resumeFromShim(t);
            return true;
        }
        if (rxBindCls == "NSValue") {
            const uint64_t v = ctx.runtime.createObjectInstance("NSValue", 0);
            if (selStr == "valueWithPointer:") {
                ctx.runtime.setObjProp(v, "ptr", st.x[2]);
            } else {
                ctx.runtime.setObjDoubleProp(v, "d0", ctx.cpu.getDoubleReg(0));
                ctx.runtime.setObjDoubleProp(v, "d1", ctx.cpu.getDoubleReg(1));
                ctx.runtime.setObjDoubleProp(v, "d2", ctx.cpu.getDoubleReg(2));
                ctx.runtime.setObjDoubleProp(v, "d3", ctx.cpu.getDoubleReg(3));
            }
            ctx.cpu.resumeFromShim(v);
            return true;
        }
        if (rxBindCls == "UIImage") {
            ctx.cpu.resumeFromShim(0); // honest nil when resource not bundled/decoded
            return true;
        }
        if (rxBindCls == "UIFont") {
            ctx.cpu.resumeFromShim(ctx.runtime.createObjectInstance("UIFont", 0));
            return true;
        }
        if (rxBindCls == "MTLTextureDescriptor") {
            const uint64_t td = ctx.runtime.createObjectInstance("MTLTextureDescriptor", 0);
            ctx.runtime.setObjProp(td, "pixelFormat", st.x[2]);
            ctx.runtime.setObjProp(td, "width", st.x[3]);
            ctx.runtime.setObjProp(td, "height", st.x[4]);
            ctx.cpu.resumeFromShim(td);
            return true;
        }
        if (rxBindCls == "MTLRenderPassDescriptor" && selStr == "renderPassDescriptor") {
            ctx.cpu.resumeFromShim(ctx.runtime.createObjectInstance("MTLRenderPassDescriptor", 0));
            return true;
        }
        if (rxBindCls == "MTLVertexDescriptor" && selStr == "vertexDescriptor") {
            ctx.cpu.resumeFromShim(ctx.runtime.createObjectInstance("MTLVertexDescriptor", 0));
            return true;
        }
        if (rxBindCls == "MTLCaptureManager" && selStr == "sharedCaptureManager") {
            ctx.cpu.resumeFromShim(ctx.runtime.getOrCreateSingleton("MTLCaptureManager"));
            return true;
        }
        if (rxBindCls == "NSError" && selStr == "errorWithDomain:code:userInfo:") {
            const uint64_t e = ctx.runtime.createObjectInstance("NSError", 0);
            ctx.runtime.setObjProp(e, "domain", st.x[2]);
            ctx.runtime.setObjProp(e, "code", st.x[3]);
            ctx.cpu.resumeFromShim(e);
            return true;
        }
        if (rxBindCls == "NSNotification" &&
            (selStr == "notificationWithName:object:" || selStr == "notificationWithName:object:userInfo:")) {
            const uint64_t n = ctx.runtime.createObjectInstance("NSNotification", 0);
            std::string nName;
            readObjcStrOrCFStr(ctx, st.x[2], nName);
            ctx.runtime.setObjStrProp(n, "name", nName);
            ctx.runtime.setObjProp(n, "object", st.x[3]);
            ctx.runtime.setObjProp(n, "userInfo", selStr == "notificationWithName:object:userInfo:" ? st.x[4] : 0ULL);
            ctx.cpu.resumeFromShim(n);
            return true;
        }
        if (rxBindCls == "NSNumber") {
            if (selStr == "numberWithBool:" || selStr == "numberWithChar:" ||
                selStr == "numberWithUnsignedChar:" || selStr == "numberWithShort:" ||
                selStr == "numberWithUnsignedShort:" || selStr == "numberWithInt:" ||
                selStr == "numberWithUnsignedInt:" || selStr == "numberWithLong:" ||
                selStr == "numberWithUnsignedLong:" || selStr == "numberWithInteger:" ||
                selStr == "numberWithUnsignedInteger:" || selStr == "numberWithLongLong:" ||
                selStr == "numberWithUnsignedLongLong:") {
                const uint64_t n = ctx.runtime.createObjectInstance("NSNumber", 0);
                uint64_t raw = st.x[2];
                if (selStr == "numberWithBool:") raw &= 0xFFULL;
                else if (selStr == "numberWithChar:") raw = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int8_t>(raw & 0xFFULL)));
                else if (selStr == "numberWithUnsignedChar:") raw &= 0xFFULL;
                else if (selStr == "numberWithShort:") raw = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int16_t>(raw & 0xFFFFULL)));
                else if (selStr == "numberWithUnsignedShort:") raw &= 0xFFFFULL;
                else if (selStr == "numberWithInt:") raw = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(raw & 0xFFFFFFFFULL)));
                else if (selStr == "numberWithUnsignedInt:") raw &= 0xFFFFFFFFULL;
                ctx.runtime.setObjProp(n, "ival", raw);
                ctx.runtime.setObjDoubleProp(n, "dval", static_cast<double>(static_cast<int64_t>(raw)));
                ctx.cpu.resumeFromShim(n);
                return true;
            }
            if (selStr == "numberWithDouble:" || selStr == "numberWithFloat:") {
                const uint64_t n = ctx.runtime.createObjectInstance("NSNumber", 0);
                double dv = ctx.cpu.getDoubleReg(0);
                if (selStr == "numberWithFloat:") {
                    uint32_t fbits = static_cast<uint32_t>(st.v[0].lo & 0xFFFFFFFFULL);
                    float fv = 0.0f;
                    std::memcpy(&fv, &fbits, 4);
                    dv = static_cast<double>(fv);
                }
                ctx.runtime.setObjDoubleProp(n, "dval", dv);
                ctx.runtime.setObjProp(n, "ival", static_cast<uint64_t>(static_cast<int64_t>(dv)));
                ctx.cpu.resumeFromShim(n);
                return true;
            }
        }
        if (rxBindCls == "NSString" && selStr == "stringWithFormat:") {
            std::string fmt;
            readObjcStrOrCFStr(ctx, st.x[2], fmt);
            const std::string formatted = formatObjcStringWithStackArgs(ctx, fmt);
            const uint64_t h = ctx.runtime.createStringObject(formatted);
            logHle(ctx, "HLE [NSString stringWithFormat:] -> \"" + formatted + "\"");
            ctx.cpu.resumeFromShim(h);
            return true;
        }
        if (rxBindCls == "CADisplayLink" && selStr == "displayLinkWithTarget:selector:") {
            const uint64_t dl = ctx.runtime.createObjectInstance("CADisplayLink", 0);
            const uint64_t target = st.x[2];
            const uint64_t selPtr = st.x[3];
            const std::string cbSel = readGuestCStr(mem, memSize, selPtr, 128);
            ctx.runtime.setObjProp(dl, "target", target);
            ctx.runtime.setObjProp(dl, "selector", selPtr);
            ctx.runtime.setObjProp(dl, "fps", 60);
            ctx.runtime.setDisplayLinkCallback(dl, target, selPtr, cbSel);
            std::ostringstream dn;
            dn << "HLE [CADisplayLink displayLinkWithTarget:0x" << std::hex << target
               << " selector:\"" << cbSel << "\"] -> instance";
            logHle(ctx, dn.str());
            ctx.cpu.resumeFromShim(dl);
            return true;
        }
        if (rxBindCls == "NSRunLoop" && (selStr == "mainRunLoop" || selStr == "currentRunLoop")) {
            const uint64_t rl = ctx.runtime.getOrCreateSingleton("NSRunLoop");
            logHle(ctx, "HLE [NSRunLoop " + selStr + "] -> singleton");
            ctx.cpu.resumeFromShim(rl);
            return true;
        }
        if (rxBindCls == "NSThread") {
            if (selStr == "currentThread" || selStr == "mainThread") {
                const uint64_t th = ctx.runtime.getOrCreateSingleton("NSThread");
                ctx.runtime.setObjProp(th, "isMainThread", 1);
                if (gCurrentThreadLogCount < 6) {
                    logHle(ctx, "HLE [NSThread " + selStr + "] -> main singleton");
                } else if (gCurrentThreadLogCount == 6) {
                    logHle(ctx, "(further [NSThread currentThread/mainThread] logs suppressed)");
                }
                gCurrentThreadLogCount++;
                ctx.cpu.resumeFromShim(th);
                return true;
            }
            if (selStr == "isMainThread") { ctx.cpu.resumeFromShim(1); return true; }
            if (selStr == "isMultiThreaded") { ctx.cpu.resumeFromShim(1); return true; }
            if (selStr == "detachNewThreadSelector:toTarget:withObject:") {
                const uint64_t selPtr = st.x[2];
                const uint64_t target = st.x[3];
                const uint64_t arg = st.x[4];
                const std::string cbSel = readGuestCStr(mem, memSize, selPtr, 128);
                if (target != 0 && !cbSel.empty()) {
                    IosRuntime::PendingThreadEntry pe{};
                    pe.threadHandle = ctx.runtime.createObjectInstance("NSThread", 0);
                    pe.target = target;
                    pe.selPtr = selPtr;
                    pe.selName = cbSel;
                    pe.arg = arg;
                    ctx.runtime.enqueuePendingThread(pe);
                    std::ostringstream tn;
                    tn << "HLE [NSThread detachNewThreadSelector:\"" << cbSel
                       << "\" toTarget:0x" << std::hex << target << " withObject:0x" << arg
                       << "] (queued for guest trace)";
                    logHle(ctx, tn.str());
                } else {
                    logHle(ctx, "HLE [NSThread detachNewThreadSelector:toTarget:withObject:] (missing target/selector)");
                }
                ctx.cpu.resumeFromShim(0);
                return true;
            }
            if (selStr == "sleepForTimeInterval:" || selStr == "sleepUntilDate:" ||
                selStr == "detachNewThreadWithBlock:") {
                logHle(ctx, "HLE [NSThread " + selStr + "] (deferred in trace)");
                ctx.cpu.resumeFromShim(0);
                return true;
            }
        }
        if ((rxBindCls == "NSMachPort" || rxBindCls == "NSPort") && selStr == "port") {
            const uint64_t p = ctx.runtime.createObjectInstance(rxBindCls, 0);
            ctx.runtime.setObjProp(p, "valid", 1);
            logHle(ctx, "HLE [" + rxBindCls + " port] -> instance");
            ctx.cpu.resumeFromShim(p);
            return true;
        }
        if (rxBindCls == "EAGLContext" && selStr == "setCurrentContext:") {
            logHle(ctx, "HLE [EAGLContext setCurrentContext:] -> NO (OpenGL ES/Metal backend unimplemented)");
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (rxBindCls == "AVAudioSession" && selStr == "sharedInstance") {
            const uint64_t sess = ctx.runtime.getOrCreateSingleton("AVAudioSession");
            logHle(ctx, "HLE [AVAudioSession sharedInstance] -> singleton");
            ctx.cpu.resumeFromShim(sess);
            return true;
        }
        if ((rxBindCls == "AVAsset" || rxBindCls == "AVURLAsset") &&
            (selStr == "assetWithURL:" || selStr == "URLAssetWithURL:options:")) {
            const uint64_t asset = ctx.runtime.createObjectInstance("AVURLAsset", 0);
            ctx.runtime.setObjProp(asset, "url", st.x[2]);
            std::string urlPath;
            if (st.x[2] != 0) ctx.runtime.getObjStrProp(st.x[2], "path", urlPath);
            logHle(ctx, "HLE [" + rxBindCls + " " + selStr +
                   (urlPath.empty() ? "" : " \"" + urlPath + "\"") + "] -> AVURLAsset");
            ctx.cpu.resumeFromShim(asset);
            return true;
        }
        if (rxBindCls == "AVPlayerItem" &&
            (selStr == "playerItemWithAsset:" || selStr == "playerItemWithURL:")) {
            const uint64_t item = ctx.runtime.createObjectInstance("AVPlayerItem", 0);
            if (selStr == "playerItemWithAsset:") {
                ctx.runtime.setObjProp(item, "asset", st.x[2]);
            } else {
                const uint64_t asset = ctx.runtime.createObjectInstance("AVURLAsset", 0);
                ctx.runtime.setObjProp(asset, "url", st.x[2]);
                ctx.runtime.setObjProp(item, "asset", asset);
            }
            ctx.runtime.setObjProp(item, "status", 1ULL); // AVPlayerItemStatusReadyToPlay
            logHle(ctx, "HLE [AVPlayerItem " + selStr + "] -> ready AVPlayerItem");
            ctx.cpu.resumeFromShim(item);
            return true;
        }
        if (rxBindCls == "AVPlayer" &&
            (selStr == "playerWithPlayerItem:" || selStr == "playerWithURL:")) {
            const uint64_t player = ctx.runtime.createObjectInstance("AVPlayer", 0);
            uint64_t item = st.x[2];
            if (selStr == "playerWithURL:") {
                item = ctx.runtime.createObjectInstance("AVPlayerItem", 0);
                const uint64_t asset = ctx.runtime.createObjectInstance("AVURLAsset", 0);
                ctx.runtime.setObjProp(asset, "url", st.x[2]);
                ctx.runtime.setObjProp(item, "asset", asset);
                ctx.runtime.setObjProp(item, "status", 1ULL);
            }
            ctx.runtime.setObjProp(player, "currentItem", item);
            ctx.runtime.setObjProp(player, "status", 1ULL); // AVPlayerStatusReadyToPlay
            ctx.runtime.setObjDoubleProp(player, "volume", 1.0);
            ctx.runtime.setObjDoubleProp(player, "rate", 0.0);
            logHle(ctx, "HLE [AVPlayer " + selStr + "] -> ready AVPlayer");
            ctx.cpu.resumeFromShim(player);
            return true;
        }
        if (rxBindCls == "AVPlayerLayer" && selStr == "playerLayerWithPlayer:") {
            const uint64_t layer = ctx.runtime.createObjectInstance("AVPlayerLayer", 0);
            ctx.runtime.setObjProp(layer, "player", st.x[2]);
            ctx.runtime.setObjStrProp(layer, "videoGravity", "AVLayerVideoGravityResizeAspect");
            ctx.runtime.setWindowFrame(layer, 0.0, 0.0, ctx.runtime.displayWidthPt(), ctx.runtime.displayHeightPt());
            logHle(ctx, "HLE [AVPlayerLayer playerLayerWithPlayer:] -> AVPlayerLayer");
            ctx.cpu.resumeFromShim(layer);
            return true;
        }
        if (rxBindCls == "GCController") {
            if (selStr == "controllers") {
                const uint64_t arr = ctx.runtime.createObjectInstance("NSArray", 0);
                logHle(ctx, "HLE [GCController controllers] -> [] (0 connected)");
                ctx.cpu.resumeFromShim(arr);
                return true;
            }
            if (selStr == "current" || selStr == "shouldMonitorBackgroundEvents" ||
                selStr == "supportsWirelessController" ||
                selStr == "setShouldMonitorBackgroundEvents:" ||
                selStr == "startWirelessControllerDiscoveryWithCompletionHandler:" ||
                selStr == "stopWirelessControllerDiscovery") {
                logHle(ctx, "HLE [GCController " + selStr + "] -> 0/NO");
                ctx.cpu.resumeFromShim(0);
                return true;
            }
        }
        if (rxBindCls == "GCKeyboard" && selStr == "coalescedKeyboard") {
            logHle(ctx, "HLE [GCKeyboard coalescedKeyboard] -> nil");
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (rxBindCls == "GCMouse") {
            if (selStr == "mice") {
                const uint64_t arr = ctx.runtime.createObjectInstance("NSArray", 0);
                logHle(ctx, "HLE [GCMouse mice] -> [] (0 connected)");
                ctx.cpu.resumeFromShim(arr);
                return true;
            }
            if (selStr == "current") {
                logHle(ctx, "HLE [GCMouse current] -> nil");
                ctx.cpu.resumeFromShim(0);
                return true;
            }
        }
        if (rxBindCls == "NSCalendar") {
            const uint64_t h = ctx.runtime.getOrCreateSingleton("NSCalendar");
            logHle(ctx, "HLE [NSCalendar " + selStr + "] -> gregorian");
            ctx.cpu.resumeFromShim(h);
            return true;
        }
        if (rxBindCls == "NSTimeZone") {
            const uint64_t h = ctx.runtime.getOrCreateSingleton("NSTimeZone");
            logHle(ctx, "HLE [NSTimeZone " + selStr + "] -> UTC");
            ctx.cpu.resumeFromShim(h);
            return true;
        }
        if (rxBindCls == "GKLocalPlayer" && selStr == "localPlayer") {
            const uint64_t h = ctx.runtime.getOrCreateSingleton("GKLocalPlayer");
            logHle(ctx, "HLE [GKLocalPlayer localPlayer] -> unauthenticated offline singleton");
            ctx.cpu.resumeFromShim(h);
            return true;
        }
        if (rxBindCls == "SKPaymentQueue") {
            if (selStr == "defaultQueue") {
                const uint64_t h = ctx.runtime.getOrCreateSingleton("SKPaymentQueue");
                ctx.cpu.resumeFromShim(h);
                return true;
            }
            if (selStr == "canMakePayments") {
                ctx.cpu.resumeFromShim(0ULL);
                return true;
            }
        }
        if (rxBindCls == "NSURLRequest" || rxBindCls == "NSMutableURLRequest") {
            if (selStr == "requestWithURL:" || selStr == "requestWithURL:cachePolicy:timeoutInterval:") {
                const uint64_t req = ctx.runtime.createObjectInstance(rxBindCls, 0);
                ctx.runtime.setObjProp(req, "URL", st.x[2]);
                ctx.runtime.setObjStrProp(req, "HTTPMethod", "GET");
                if (selStr == "requestWithURL:cachePolicy:timeoutInterval:") {
                    ctx.runtime.setObjProp(req, "cachePolicy", st.x[3]);
                    ctx.runtime.setObjDoubleProp(req, "timeoutInterval", ctx.cpu.getDoubleReg(0));
                } else {
                    ctx.runtime.setObjDoubleProp(req, "timeoutInterval", 60.0);
                }
                std::string urlPath;
                if (st.x[2] != 0) ctx.runtime.getObjStrProp(st.x[2], "path", urlPath);
                logHle(ctx, "HLE [" + rxBindCls + " " + selStr + "] (offline; url=\"" + urlPath + "\")");
                ctx.cpu.resumeFromShim(req);
                return true;
            }
        }
        if (rxBindCls == "NSURLConnection") {
            if (selStr == "canHandleRequest:") {
                ctx.cpu.resumeFromShim(1ULL);
                return true;
            }
            if (selStr == "sendSynchronousRequest:returningResponse:error:") {
                const uint64_t errOutPtr = st.x[4];
                if (inGuestRange(errOutPtr, 8, memSize)) {
                    const uint64_t e = ctx.runtime.createObjectInstance("NSError", 0);
                    ctx.runtime.setObjStrProp(e, "domain", "NSURLErrorDomain");
                    ctx.runtime.setObjProp(e, "code", static_cast<uint64_t>(-1009LL));
                    std::memcpy(mem + errOutPtr, &e, 8);
                }
                logHle(ctx, "HLE [NSURLConnection sendSynchronousRequest:...] -> nil (offline NSURLError -1009)");
                ctx.cpu.resumeFromShim(0ULL);
                return true;
            }
            if (selStr == "sendAsynchronousRequest:queue:completionHandler:") {
                logHle(ctx, "HLE [NSURLConnection sendAsynchronousRequest:...] -> offline no-op");
                ctx.cpu.resumeFromShim(0ULL);
                return true;
            }
            if (selStr == "connectionWithRequest:delegate:") {
                const uint64_t c = ctx.runtime.createObjectInstance("NSURLConnection", 0);
                ctx.runtime.setObjProp(c, "request", st.x[2]);
                ctx.runtime.setObjProp(c, "delegate", st.x[3]);
                logHle(ctx, "HLE [NSURLConnection connectionWithRequest:delegate:] -> offline instance");
                ctx.cpu.resumeFromShim(c);
                return true;
            }
        }
        if (rxBindCls == "NSURLSession") {
            const uint64_t h = (selStr == "sharedSession")
                ? ctx.runtime.getOrCreateSingleton("NSURLSession")
                : ctx.runtime.createObjectInstance("NSURLSession", 0);
            if (selStr != "sharedSession") {
                ctx.runtime.setObjProp(h, "configuration", st.x[2]);
                if (selStr == "sessionWithConfiguration:delegate:delegateQueue:") {
                    ctx.runtime.setObjProp(h, "delegate", st.x[3]);
                }
            }
            ctx.cpu.resumeFromShim(h);
            return true;
        }
        if (rxBindCls == "NSURLSessionConfiguration") {
            const uint64_t h = ctx.runtime.createObjectInstance("NSURLSessionConfiguration", 0);
            ctx.runtime.setObjDoubleProp(h, "timeoutIntervalForRequest", 60.0);
            ctx.runtime.setObjDoubleProp(h, "timeoutIntervalForResource", 604800.0);
            ctx.cpu.resumeFromShim(h);
            return true;
        }
        if (rxBindCls == "NSURLComponents") {
            const uint64_t c = ctx.runtime.createObjectInstance("NSURLComponents", 0);
            if (selStr == "componentsWithString:") {
                std::string s;
                readObjcStrOrCFStr(ctx, st.x[2], s);
                ctx.runtime.setObjStrProp(c, "string", s);
            } else {
                std::string s;
                if (st.x[2] != 0) ctx.runtime.getObjStrProp(st.x[2], "path", s);
                ctx.runtime.setObjStrProp(c, "string", s);
                ctx.runtime.setObjProp(c, "URL", st.x[2]);
            }
            ctx.cpu.resumeFromShim(c);
            return true;
        }
        if (rxBindCls == "NSURLCache" && selStr == "sharedURLCache") {
            ctx.cpu.resumeFromShim(ctx.runtime.getOrCreateSingleton("NSURLCache"));
            return true;
        }
        if (rxBindCls == "CKContainer") {
            const uint64_t h = ctx.runtime.getOrCreateSingleton("CKContainer");
            logHle(ctx, "HLE [CKContainer " + selStr + "] -> offline unauthenticated singleton");
            ctx.cpu.resumeFromShim(h);
            return true;
        }
        if (rxBindCls == "NSHTTPCookieStorage" && selStr == "sharedHTTPCookieStorage") {
            ctx.cpu.resumeFromShim(ctx.runtime.getOrCreateSingleton("NSHTTPCookieStorage"));
            return true;
        }
        if (rxBindCls == "UIPasteboard" && selStr == "generalPasteboard") {
            ctx.cpu.resumeFromShim(ctx.runtime.getOrCreateSingleton("UIPasteboard"));
            return true;
        }
        if (rxBindCls == "NSCharacterSet") {
            ctx.cpu.resumeFromShim(ctx.runtime.getOrCreateSingleton("NSCharacterSet"));
            return true;
        }
        if (rxBindCls == "NSJSONSerialization" && selStr == "isValidJSONObject:") {
            ctx.cpu.resumeFromShim(0ULL);
            return true;
        }
    }

    // 2. Instance methods
    if (instCls.empty()) return false;

    if (selStr == "hash") {
        ctx.cpu.resumeFromShim(rx);
        return true;
    }
    if (selStr == "release") {
        ctx.cpu.resumeFromShim(0);
        return true;
    }
    if (selStr == "isEqual:") {
        ctx.cpu.resumeFromShim(rx == st.x[2] ? 1ULL : 0ULL);
        return true;
    }
    if (selStr == "debugDescription") {
        ctx.cpu.resumeFromShim(ctx.runtime.createStringObject("<" + instCls + ">"));
        return true;
    }
    if (selStr == "conformsToProtocol:") {
        ctx.cpu.resumeFromShim(0);
        return true;
    }
    if (selStr == "performSelector:" || selStr == "performSelector:withObject:" ||
        selStr == "performSelector:onThread:withObject:waitUntilDone:" ||
        selStr == "performSelectorInBackground:withObject:") {
        std::string tgtSel = readGuestCStr(mem, memSize, st.x[2], 96);
        logHle(ctx, "HLE [" + rxDesc + " " + selStr + "] sel=" + tgtSel + " (deferred/no-op)");
        ctx.cpu.resumeFromShim(0);
        return true;
    }
    if (selStr == "copy" || selStr == "mutableCopy") {
        if (instCls == "NSArray" || instCls == "NSMutableArray" ||
            instCls == "NSSet" || instCls == "NSMutableSet") {
            const std::string outCls = (instCls == "NSSet" || instCls == "NSMutableSet")
                ? (selStr == "mutableCopy" ? "NSMutableSet" : "NSSet")
                : (selStr == "mutableCopy" ? "NSMutableArray" : "NSArray");
            const uint64_t dup = ctx.runtime.createObjectInstance(outCls, 0);
            if (const auto* src = ctx.runtime.arrayItems(rx)) {
                for (uint64_t it : *src) ctx.runtime.arrayAppend(dup, it);
            }
            ctx.cpu.resumeFromShim(dup);
            return true;
        }
        if (instCls == "NSDictionary" || instCls == "NSMutableDictionary") {
            const uint64_t dup = ctx.runtime.createObjectInstance(
                selStr == "mutableCopy" ? "NSMutableDictionary" : "NSDictionary", 0);
            if (const auto* src = ctx.runtime.dictItems(rx)) {
                for (const auto& kv : *src) ctx.runtime.dictSet(dup, kv.first, kv.second);
            }
            ctx.cpu.resumeFromShim(dup);
            return true;
        }
        ctx.cpu.resumeFromShim(rx);
        return true;
    }
    if (instCls == "NSProcessInfo") {
        constexpr int64_t kMaj = 17, kMin = 0, kPat = 0;
        if (selStr == "operatingSystemVersion") {
            // ARM64 AAPCS64 indirect return for 24-byte struct via X8
            if (inGuestRange(st.x[8], 24, memSize)) {
                std::memcpy(mem + st.x[8], &kMaj, 8);
                std::memcpy(mem + st.x[8] + 8, &kMin, 8);
                std::memcpy(mem + st.x[8] + 16, &kPat, 8);
            }
            logHle(ctx, "HLE [NSProcessInfo operatingSystemVersion] -> 17.0.0");
            ctx.cpu.resumeFromShim(static_cast<uint64_t>(kMaj));
            return true;
        }
        if (selStr == "isOperatingSystemAtLeastVersion:") {
            int64_t reqMaj = 0, reqMin = 0, reqPat = 0;
            if (st.x[2] >= 0x1000 && inGuestRange(st.x[2], 24, memSize)) {
                std::memcpy(&reqMaj, mem + st.x[2], 8);
                std::memcpy(&reqMin, mem + st.x[2] + 8, 8);
                std::memcpy(&reqPat, mem + st.x[2] + 16, 8);
            } else {
                reqMaj = static_cast<int64_t>(st.x[2]);
                reqMin = static_cast<int64_t>(st.x[3]);
                reqPat = static_cast<int64_t>(st.x[4]);
            }
            const bool ok = (kMaj > reqMaj) ||
                (kMaj == reqMaj && kMin > reqMin) ||
                (kMaj == reqMaj && kMin == reqMin && kPat >= reqPat);
            std::ostringstream sn;
            sn << "HLE [NSProcessInfo isOperatingSystemAtLeastVersion:" << reqMaj << "." << reqMin << "." << reqPat
               << "] -> " << (ok ? "YES" : "NO");
            logHle(ctx, sn.str());
            ctx.cpu.resumeFromShim(ok ? 1ULL : 0ULL);
            return true;
        }
        if (selStr == "operatingSystemVersionString") {
            ctx.cpu.resumeFromShim(ctx.runtime.createStringObject("LOKO2K iOS-ABI 17.0 (Android)"));
            return true;
        }
        if (selStr == "processorCount" || selStr == "activeProcessorCount") {
            const int64_t cpus = getRealCpuCount();
            logHle(ctx, "HLE [NSProcessInfo " + selStr + "] -> " + std::to_string(cpus));
            ctx.cpu.resumeFromShim(static_cast<uint64_t>(cpus));
            return true;
        }
        if (selStr == "physicalMemory") {
            const uint64_t ram = getRealPhysMemory();
            logHle(ctx, "HLE [NSProcessInfo physicalMemory] -> " + std::to_string(ram / (1024 * 1024)) + " MB");
            ctx.cpu.resumeFromShim(ram);
            return true;
        }
        if (selStr == "systemUptime") {
            setDoubleRet(ctx, getRealUptimeSeconds());
            return true;
        }
        if (selStr == "thermalState" || selStr == "isLowPowerModeEnabled" ||
            selStr == "isiOSAppOnMac" || selStr == "isMacCatalystApp") {
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "hostName") {
            ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(formatHostUnameNode()));
            return true;
        }
        if (selStr == "processName") {
            const std::string& p = ctx.runtime.appExecutablePath();
            const size_t sl = p.find_last_of('/');
            ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(sl != std::string::npos ? p.substr(sl + 1) : p));
            return true;
        }
        if (selStr == "processIdentifier") {
            ctx.cpu.resumeFromShim(static_cast<uint64_t>(::getpid()));
            return true;
        }
        if (selStr == "arguments") {
            const uint64_t arr = ctx.runtime.createObjectInstance("NSArray", 0);
            ctx.runtime.arrayAppend(arr, ctx.runtime.createStringObject(ctx.runtime.appExecutablePath()));
            ctx.cpu.resumeFromShim(arr);
            return true;
        }
        if (selStr == "environment") {
            ctx.cpu.resumeFromShim(ctx.runtime.createObjectInstance("NSDictionary", 0));
            return true;
        }
    }

    if (instCls == "UIDevice") {
        if (selStr == "systemName") { ctx.cpu.resumeFromShim(ctx.runtime.createStringObject("iOS")); return true; }
        if (selStr == "systemVersion") { ctx.cpu.resumeFromShim(ctx.runtime.createStringObject("17.0")); return true; }
        if (selStr == "model" || selStr == "localizedModel") { ctx.cpu.resumeFromShim(ctx.runtime.createStringObject("iPhone")); return true; }
        if (selStr == "name") { ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(formatHostUnameNode())); return true; }
        if (selStr == "userInterfaceIdiom") { ctx.cpu.resumeFromShim(0); return true; }
        if (selStr == "orientation") { ctx.cpu.resumeFromShim(3); return true; } // LandscapeLeft
        if (selStr == "isMultitaskingSupported") { ctx.cpu.resumeFromShim(1); return true; }
        if (selStr == "setBatteryMonitoringEnabled:") {
            ctx.runtime.setObjProp(rx, "batMon", st.x[2] & 1ULL);
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "isBatteryMonitoringEnabled") {
            uint64_t v = 0;
            ctx.runtime.getObjProp(rx, "batMon", v);
            ctx.cpu.resumeFromShim(v);
            return true;
        }
        if (selStr == "batteryLevel") {
            setFloatRet(ctx, -1.0f); // Unknown (honest)
            return true;
        }
        if (selStr == "identifierForVendor") {
            ctx.cpu.resumeFromShim(ctx.runtime.createObjectInstance("NSUUID", 0));
            return true;
        }
        if (selStr == "beginGeneratingDeviceOrientationNotifications" ||
            selStr == "endGeneratingDeviceOrientationNotifications") {
            ctx.cpu.resumeFromShim(0);
            return true;
        }
    }

    if (instCls == "NSBundle") {
        if (selStr == "bundlePath" || selStr == "resourcePath") {
            logHle(ctx, "HLE [NSBundle " + selStr + "] -> \"" + ctx.runtime.appBundlePath() + "\"");
            ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(ctx.runtime.appBundlePath()));
            return true;
        }
        if (selStr == "executablePath") {
            ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(ctx.runtime.appExecutablePath()));
            return true;
        }
        if (selStr == "bundleIdentifier") {
            ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(ctx.runtime.appBundleDirName()));
            return true;
        }
        if (selStr == "bundleURL" || selStr == "resourceURL") {
            const uint64_t u = ctx.runtime.createObjectInstance("NSURL", 0);
            ctx.runtime.setObjStrProp(u, "path", ctx.runtime.appBundlePath());
            ctx.runtime.setObjProp(u, "isFileURL", 1);
            ctx.cpu.resumeFromShim(u);
            return true;
        }
        if (selStr == "infoDictionary" || selStr == "localizedInfoDictionary") {
            ctx.cpu.resumeFromShim(ctx.runtime.getOrCreateSingleton("NSDictionary_InfoPlist"));
            return true;
        }
        if (selStr == "objectForInfoDictionaryKey:") {
            std::string k;
            readObjcStrOrCFStr(ctx, st.x[2], k);
            logHle(ctx, "HLE [NSBundle objectForInfoDictionaryKey:\"" + k + "\"] -> nil");
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "pathForResource:ofType:" || selStr == "pathForResource:ofType:inDirectory:" ||
            selStr == "URLForResource:withExtension:") {
            std::string name, ext, sub;
            readObjcStrOrCFStr(ctx, st.x[2], name);
            readObjcStrOrCFStr(ctx, st.x[3], ext);
            if (selStr == "pathForResource:ofType:inDirectory:") {
                readObjcStrOrCFStr(ctx, st.x[4], sub);
            }
            std::string full = ctx.runtime.appBundlePath();
            if (!sub.empty()) full += "/" + sub;
            full += "/" + name;
            if (!ext.empty()) full += "." + ext;
            const bool exists = isSafeBundlePath(ctx, full) && (::access(full.c_str(), F_OK) == 0);
            logHle(ctx, "HLE [NSBundle " + selStr + " \"" + name + "." + ext + "\"] -> " + (exists ? "FOUND" : "nil"));
            if (!exists) {
                ctx.cpu.resumeFromShim(0);
                return true;
            }
            if (selStr == "URLForResource:withExtension:") {
                const uint64_t u = ctx.runtime.createObjectInstance("NSURL", 0);
                ctx.runtime.setObjStrProp(u, "path", full);
                ctx.runtime.setObjProp(u, "isFileURL", 1);
                ctx.cpu.resumeFromShim(u);
                return true;
            }
            ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(full));
            return true;
        }
    }

    if (instCls == "NSURL") {
        std::string p;
        ctx.runtime.getObjStrProp(rx, "path", p);
        uint64_t isFile = 1;
        ctx.runtime.getObjProp(rx, "isFileURL", isFile);
        if (selStr == "path" || selStr == "relativePath") {
            ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(p));
            return true;
        }
        if (selStr == "absoluteString") {
            const std::string abs = (isFile != 0 && p.find("://") == std::string::npos) ? ("file://" + p) : p;
            ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(abs));
            return true;
        }
        if (selStr == "scheme") {
            const size_t pos = p.find("://");
            const std::string sch = (pos != std::string::npos) ? p.substr(0, pos) : (isFile ? "file" : "");
            ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(sch));
            return true;
        }
        if (selStr == "host") {
            std::string host;
            const size_t pos = p.find("://");
            if (pos != std::string::npos) {
                const size_t start = pos + 3u;
                const size_t end = p.find_first_of("/:?#", start);
                host = p.substr(start, end == std::string::npos ? std::string::npos : (end - start));
            }
            ctx.cpu.resumeFromShim(host.empty() ? 0ULL : ctx.runtime.createStringObject(host));
            return true;
        }
        if (selStr == "query") {
            const size_t q = p.find('?');
            if (q == std::string::npos) {
                ctx.cpu.resumeFromShim(0ULL);
            } else {
                const size_t hash = p.find('#', q + 1u);
                ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(
                    p.substr(q + 1u, hash == std::string::npos ? std::string::npos : (hash - q - 1u))));
            }
            return true;
        }
        if (selStr == "lastPathComponent") {
            const size_t sl = p.find_last_of('/');
            ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(sl != std::string::npos ? p.substr(sl + 1) : p));
            return true;
        }
        if (selStr == "pathExtension") {
            const size_t sl = p.find_last_of('/');
            const size_t dot = p.find_last_of('.');
            const std::string ext = (dot != std::string::npos && (sl == std::string::npos || dot > sl)) ? p.substr(dot + 1) : "";
            ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(ext));
            return true;
        }
        if (selStr == "URLByAppendingPathComponent:") {
            std::string comp;
            readObjcStrOrCFStr(ctx, st.x[2], comp);
            std::string joined = p;
            if (!joined.empty() && joined.back() != '/' && !comp.empty() && comp.front() != '/') joined.push_back('/');
            joined += comp;
            const uint64_t u = ctx.runtime.createObjectInstance("NSURL", 0);
            ctx.runtime.setObjStrProp(u, "path", joined);
            ctx.runtime.setObjProp(u, "isFileURL", isFile);
            ctx.cpu.resumeFromShim(u);
            return true;
        }
        if (selStr == "URLByAppendingPathExtension:") {
            std::string ext;
            readObjcStrOrCFStr(ctx, st.x[2], ext);
            std::string joined = ext.empty() ? p : (p + "." + ext);
            const uint64_t u = ctx.runtime.createObjectInstance("NSURL", 0);
            ctx.runtime.setObjStrProp(u, "path", joined);
            ctx.runtime.setObjProp(u, "isFileURL", isFile);
            ctx.cpu.resumeFromShim(u);
            return true;
        }
        if (selStr == "URLByDeletingLastPathComponent") {
            const size_t sl = p.find_last_of('/');
            const std::string parent = (sl != std::string::npos && sl > 0) ? p.substr(0, sl) : "/";
            const uint64_t u = ctx.runtime.createObjectInstance("NSURL", 0);
            ctx.runtime.setObjStrProp(u, "path", parent);
            ctx.runtime.setObjProp(u, "isFileURL", isFile);
            ctx.cpu.resumeFromShim(u);
            return true;
        }
        if (selStr == "standardizedURL" || selStr == "URLByStandardizingPath" ||
            selStr == "URLByResolvingSymlinksInPath" || selStr == "absoluteURL") {
            ctx.cpu.resumeFromShim(rx);
            return true;
        }
        if (selStr == "fileSystemRepresentation") {
            ctx.cpu.resumeFromShim(allocGuestCStr(ctx, p));
            return true;
        }
        if (selStr == "getFileSystemRepresentation:maxLength:") {
            const uint64_t buf = st.x[2];
            const uint64_t maxLen = st.x[3];
            const size_t need = p.size() + 1u;
            if (maxLen >= need && inGuestRange(buf, need, memSize)) {
                std::memcpy(mem + buf, p.c_str(), need);
                ctx.cpu.resumeFromShim(1ULL);
            } else {
                ctx.cpu.resumeFromShim(0ULL);
            }
            return true;
        }
        if (selStr == "isFileURL") {
            ctx.cpu.resumeFromShim(isFile);
            return true;
        }
        if (selStr == "checkResourceIsReachableAndReturnError:") {
            bool exists = false;
            if (isFile != 0 && isSafeBundlePath(ctx, p)) {
                struct stat sb{};
                exists = (::stat(p.c_str(), &sb) == 0);
            }
            if (!exists && inGuestRange(st.x[2], 8, memSize)) {
                const uint64_t errH = ctx.runtime.createObjectInstance("NSError", 0);
                ctx.runtime.setObjProp(errH, "code", 260ULL); // NSFileReadNoSuchFileError
                std::memcpy(mem + st.x[2], &errH, 8);
            } else if (inGuestRange(st.x[2], 8, memSize)) {
                const uint64_t z = 0;
                std::memcpy(mem + st.x[2], &z, 8);
            }
            ctx.cpu.resumeFromShim(exists ? 1ULL : 0ULL);
            return true;
        }
        if (selStr == "setResourceValue:forKey:error:") {
            std::string key;
            readObjcStrOrCFStr(ctx, st.x[3], key);
            if (!key.empty()) {
                ctx.runtime.setObjProp(rx, "res:" + key, st.x[2]);
            }
            if (inGuestRange(st.x[4], 8, memSize)) {
                const uint64_t z = 0;
                std::memcpy(mem + st.x[4], &z, 8);
            }
            logHle(ctx, "HLE [NSURL setResourceValue:forKey:\"" + key + "\"] -> YES");
            ctx.cpu.resumeFromShim(1ULL);
            return true;
        }
        if (selStr == "setResourceValues:error:") {
            const auto* dict = ctx.runtime.dictItems(st.x[2]);
            if (dict) {
                for (const auto& kv : *dict) {
                    ctx.runtime.setObjProp(rx, "res:" + kv.first, kv.second);
                }
            }
            if (inGuestRange(st.x[3], 8, memSize)) {
                const uint64_t z = 0;
                std::memcpy(mem + st.x[3], &z, 8);
            }
            ctx.cpu.resumeFromShim(1ULL);
            return true;
        }
        if (selStr == "getResourceValue:forKey:error:") {
            std::string key;
            readObjcStrOrCFStr(ctx, st.x[3], key);
            uint64_t outVal = 0;
            bool found = false;
            if (!key.empty() && ctx.runtime.getObjProp(rx, "res:" + key, outVal)) {
                found = true;
            } else if (isFile != 0 && isSafeBundlePath(ctx, p)) {
                struct stat sb{};
                if (::stat(p.c_str(), &sb) == 0) {
                    if (key == "NSURLIsDirectoryKey") {
                        outVal = ctx.runtime.createObjectInstance("NSNumber", 0);
                        ctx.runtime.setObjProp(outVal, "intVal", S_ISDIR(sb.st_mode) ? 1ULL : 0ULL);
                        found = true;
                    } else if (key == "NSURLIsRegularFileKey") {
                        outVal = ctx.runtime.createObjectInstance("NSNumber", 0);
                        ctx.runtime.setObjProp(outVal, "intVal", S_ISREG(sb.st_mode) ? 1ULL : 0ULL);
                        found = true;
                    } else if (key == "NSURLFileSizeKey") {
                        outVal = ctx.runtime.createObjectInstance("NSNumber", 0);
                        ctx.runtime.setObjProp(outVal, "intVal", static_cast<uint64_t>(sb.st_size));
                        found = true;
                    } else if (key == "NSURLPathKey") {
                        outVal = ctx.runtime.createStringObject(p);
                        found = true;
                    } else if (key == "NSURLNameKey") {
                        const size_t sl = p.find_last_of('/');
                        outVal = ctx.runtime.createStringObject(sl == std::string::npos ? p : p.substr(sl + 1));
                        found = true;
                    } else if (key == "NSURLIsExcludedFromBackupKey") {
                        outVal = ctx.runtime.createObjectInstance("NSNumber", 0);
                        ctx.runtime.setObjProp(outVal, "intVal", 0ULL);
                        found = true;
                    }
                }
            }
            if (inGuestRange(st.x[2], 8, memSize)) {
                std::memcpy(mem + st.x[2], &outVal, 8);
            }
            if (inGuestRange(st.x[4], 8, memSize)) {
                const uint64_t z = 0;
                std::memcpy(mem + st.x[4], &z, 8);
            }
            ctx.cpu.resumeFromShim(found ? 1ULL : 0ULL);
            return true;
        }
        if (selStr == "resourceValuesForKeys:error:") {
            const uint64_t d = ctx.runtime.createObjectInstance("NSMutableDictionary", 0);
            struct stat sb{};
            const bool ok = (isFile != 0 && isSafeBundlePath(ctx, p) && ::stat(p.c_str(), &sb) == 0);
            if (const auto* keys = ctx.runtime.arrayItems(st.x[2])) {
                for (uint64_t kh : *keys) {
                    std::string key;
                    if (!readObjcStrOrCFStr(ctx, kh, key) || key.empty()) continue;
                    uint64_t val = 0;
                    if (ctx.runtime.getObjProp(rx, "res:" + key, val)) {
                        ctx.runtime.dictSet(d, key, val);
                    } else if (ok && key == "NSURLIsDirectoryKey") {
                        const uint64_t n = ctx.runtime.createObjectInstance("NSNumber", 0);
                        ctx.runtime.setObjProp(n, "intVal", S_ISDIR(sb.st_mode) ? 1ULL : 0ULL);
                        ctx.runtime.dictSet(d, key, n);
                    } else if (ok && key == "NSURLFileSizeKey") {
                        const uint64_t n = ctx.runtime.createObjectInstance("NSNumber", 0);
                        ctx.runtime.setObjProp(n, "intVal", static_cast<uint64_t>(sb.st_size));
                        ctx.runtime.dictSet(d, key, n);
                    } else if (ok && key == "NSURLPathKey") {
                        ctx.runtime.dictSet(d, key, ctx.runtime.createStringObject(p));
                    }
                }
            }
            if (inGuestRange(st.x[3], 8, memSize)) {
                const uint64_t z = 0;
                std::memcpy(mem + st.x[3], &z, 8);
            }
            ctx.cpu.resumeFromShim(d);
            return true;
        }
    }

    if (instCls == "NSFileManager") {
        auto makeFileUrl = [&](const std::string& path) -> uint64_t {
            const uint64_t u = ctx.runtime.createObjectInstance("NSURL", 0);
            ctx.runtime.setObjStrProp(u, "path", path);
            ctx.runtime.setObjProp(u, "isFileURL", 1ULL);
            return u;
        };
        if (selStr == "temporaryDirectory") {
            const std::string tmpDir = ensureSandboxSubdir(ctx, "tmp", true);
            const std::string out = tmpDir.empty() ? "/tmp/" : tmpDir;
            logHle(ctx, "HLE [NSFileManager temporaryDirectory] -> \"" + out + "\"");
            ctx.cpu.resumeFromShim(makeFileUrl(out));
            return true;
        }
        if (selStr == "URLsForDirectory:inDomains:") {
            const std::string sub = searchPathSubdir(st.x[2]);
            const std::string full = ensureSandboxSubdir(ctx, sub, false);
            const uint64_t arr = ctx.runtime.createObjectInstance("NSArray", 0);
            if (!full.empty()) ctx.runtime.arrayAppend(arr, makeFileUrl(full));
            logHle(ctx, "HLE [NSFileManager URLsForDirectory:" + std::to_string(st.x[2]) +
                "] -> [\"" + full + "\"]");
            ctx.cpu.resumeFromShim(arr);
            return true;
        }
        if (selStr == "URLForDirectory:inDomain:appropriateForURL:create:error:") {
            const std::string sub = searchPathSubdir(st.x[2]);
            const std::string full = ensureSandboxSubdir(ctx, sub, false);
            logHle(ctx, "HLE [NSFileManager URLForDirectory:" + std::to_string(st.x[2]) +
                "] -> \"" + full + "\"");
            ctx.cpu.resumeFromShim(full.empty() ? 0ULL : makeFileUrl(full));
            return true;
        }
        if (selStr == "fileExistsAtPath:" || selStr == "fileExistsAtPath:isDirectory:") {
            std::string p;
            readObjcStrOrCFStr(ctx, st.x[2], p);
            bool exists = false;
            uint8_t isDir = 0;
            if (isSafeBundlePath(ctx, p)) {
                struct stat sb{};
                if (::stat(p.c_str(), &sb) == 0) {
                    exists = true;
                    isDir = S_ISDIR(sb.st_mode) ? 1 : 0;
                }
            }
            if (selStr == "fileExistsAtPath:isDirectory:" && inGuestRange(st.x[3], 1, memSize)) {
                mem[st.x[3]] = isDir;
            }
            logHle(ctx, "HLE [NSFileManager " + selStr + " \"" + p + "\"] -> " + (exists ? "YES" : "NO"));
            ctx.cpu.resumeFromShim(exists ? 1ULL : 0ULL);
            return true;
        }
        if (selStr == "createDirectoryAtPath:withIntermediateDirectories:attributes:error:" ||
            selStr == "createDirectoryAtURL:withIntermediateDirectories:attributes:error:") {
            std::string p;
            if (selStr == "createDirectoryAtURL:withIntermediateDirectories:attributes:error:") {
                ctx.runtime.getObjStrProp(st.x[2], "path", p);
            } else {
                readObjcStrOrCFStr(ctx, st.x[2], p);
            }
            bool ok = false;
            if (isSafeSandboxPath(ctx, p)) {
                const bool withInter = (st.x[3] & 1ULL) != 0;
                if (withInter) {
                    ensureDirComponentsUnderRoot(getSandboxRoot(ctx), p);
                } else {
                    ::mkdir(p.c_str(), 0755);
                }
                struct stat sb{};
                ok = (::stat(p.c_str(), &sb) == 0 && S_ISDIR(sb.st_mode));
            }
            logHle(ctx, "HLE [NSFileManager " + selStr + " \"" + p + "\"] -> " + (ok ? "YES" : "NO"));
            ctx.cpu.resumeFromShim(ok ? 1ULL : 0ULL);
            return true;
        }
        if (selStr == "removeItemAtPath:error:" || selStr == "removeItemAtURL:error:") {
            std::string p;
            if (selStr == "removeItemAtURL:error:") {
                ctx.runtime.getObjStrProp(st.x[2], "path", p);
            } else {
                readObjcStrOrCFStr(ctx, st.x[2], p);
            }
            const bool ok = isSafeSandboxPath(ctx, p) && (::remove(p.c_str()) == 0);
            ctx.cpu.resumeFromShim(ok ? 1ULL : 0ULL);
            return true;
        }
        if (selStr == "contentsOfDirectoryAtPath:error:" ||
            selStr == "contentsOfDirectoryAtURL:includingPropertiesForKeys:options:error:") {
            std::string p;
            if (selStr == "contentsOfDirectoryAtURL:includingPropertiesForKeys:options:error:") {
                ctx.runtime.getObjStrProp(st.x[2], "path", p);
            } else {
                readObjcStrOrCFStr(ctx, st.x[2], p);
            }
            const uint64_t arr = ctx.runtime.createObjectInstance("NSArray", 0);
            if (isSafeBundlePath(ctx, p)) {
                DIR* dir = ::opendir(p.c_str());
                if (dir != nullptr) {
                    while (struct dirent* ent = ::readdir(dir)) {
                        const char* n = ent->d_name;
                        if (n[0] == '.' && (n[1] == '\0' || (n[1] == '.' && n[2] == '\0'))) continue;
                        if (selStr == "contentsOfDirectoryAtURL:includingPropertiesForKeys:options:error:") {
                            std::string full = p;
                            if (!full.empty() && full.back() != '/') full.push_back('/');
                            full += n;
                            ctx.runtime.arrayAppend(arr, makeFileUrl(full));
                        } else {
                            ctx.runtime.arrayAppend(arr, ctx.runtime.createStringObject(n));
                        }
                    }
                    ::closedir(dir);
                }
            }
            ctx.cpu.resumeFromShim(arr);
            return true;
        }
        if (selStr == "attributesOfItemAtPath:error:") {
            std::string p;
            readObjcStrOrCFStr(ctx, st.x[2], p);
            if (isSafeBundlePath(ctx, p)) {
                struct stat sb{};
                if (::stat(p.c_str(), &sb) == 0) {
                    const uint64_t dict = ctx.runtime.createObjectInstance("NSDictionary", 0);
                    const uint64_t szNum = ctx.runtime.createObjectInstance("NSNumber", 0);
                    ctx.runtime.setObjProp(szNum, "numVal", static_cast<uint64_t>(sb.st_size));
                    ctx.runtime.dictSet(dict, "NSFileSize", szNum);
                    ctx.runtime.dictSet(dict, "NSFileType", ctx.runtime.createStringObject(
                        S_ISDIR(sb.st_mode) ? "NSFileTypeDirectory" : "NSFileTypeRegular"));
                    ctx.cpu.resumeFromShim(dict);
                    return true;
                }
            }
            ctx.cpu.resumeFromShim(0ULL);
            return true;
        }
        if (selStr == "isReadableFileAtPath:") {
            std::string p;
            readObjcStrOrCFStr(ctx, st.x[2], p);
            const bool ok = isSafeBundlePath(ctx, p) && (::access(p.c_str(), R_OK) == 0);
            ctx.cpu.resumeFromShim(ok ? 1ULL : 0ULL);
            return true;
        }
        if (selStr == "isWritableFileAtPath:" || selStr == "isDeletableFileAtPath:") {
            std::string p;
            readObjcStrOrCFStr(ctx, st.x[2], p);
            const bool ok = isSafeSandboxPath(ctx, p) && (::access(p.c_str(), W_OK) == 0);
            ctx.cpu.resumeFromShim(ok ? 1ULL : 0ULL);
            return true;
        }
        if (selStr == "currentDirectoryPath") {
            ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(ctx.runtime.appBundlePath()));
            return true;
        }
        if (selStr == "changeCurrentDirectoryPath:") {
            std::string p;
            readObjcStrOrCFStr(ctx, st.x[2], p);
            ctx.cpu.resumeFromShim(isSafeBundlePath(ctx, p) ? 1ULL : 0ULL);
            return true;
        }
    }

    if (instCls == "NSUserDefaults") {
        auto getOrCreateRegDefaultsDict = [&]() -> uint64_t {
            uint64_t defDict = 0;
            if (!ctx.runtime.getObjProp(rx, "regDefaultsDict", defDict) || defDict == 0) {
                defDict = ctx.runtime.createObjectInstance("NSMutableDictionary", 0);
                ctx.runtime.setObjProp(rx, "regDefaultsDict", defDict);
            }
            return defDict;
        };
        auto resolveDefaultObj = [&](const std::string& k) -> uint64_t {
            uint64_t val = 0;
            if (ctx.runtime.dictGet(rx, k, val)) return val;
            uint64_t defDict = 0;
            if (ctx.runtime.getObjProp(rx, "regDefaultsDict", defDict) && defDict != 0) {
                if (ctx.runtime.dictGet(defDict, k, val)) return val;
            }
            // Legacy prop fallback (in case any earlier caller wrote "k:" directly)
            ctx.runtime.getObjProp(rx, "k:" + k, val);
            return val;
        };
        auto boxIntNumber = [&](uint64_t raw, bool isBool) -> uint64_t {
            const uint64_t n = ctx.runtime.createObjectInstance("NSNumber", 0);
            const uint64_t v = isBool ? (raw & 1ULL) : raw;
            ctx.runtime.setObjProp(n, "ival", v);
            ctx.runtime.setObjDoubleProp(n, "dval", static_cast<double>(static_cast<int64_t>(v)));
            return n;
        };
        auto boxDoubleNumber = [&](double dv) -> uint64_t {
            const uint64_t n = ctx.runtime.createObjectInstance("NSNumber", 0);
            ctx.runtime.setObjDoubleProp(n, "dval", dv);
            ctx.runtime.setObjProp(n, "ival", static_cast<uint64_t>(static_cast<int64_t>(dv)));
            return n;
        };
        auto readNumberFromObj = [&](uint64_t obj, uint64_t& outInt, double& outDbl) -> bool {
            if (obj == 0) return false;
            std::string cls;
            uint64_t clsPtr = 0;
            if (ctx.runtime.lookupObjectInstance(obj, cls, clsPtr) && cls == "NSNumber") {
                const bool hasI = ctx.runtime.getObjProp(obj, "ival", outInt) ||
                    ctx.runtime.getObjProp(obj, "intVal", outInt);
                const bool hasD = ctx.runtime.getObjDoubleProp(obj, "dval", outDbl) ||
                    ctx.runtime.getObjDoubleProp(obj, "doubleVal", outDbl);
                if (hasI && !hasD) outDbl = static_cast<double>(static_cast<int64_t>(outInt));
                else if (hasD && !hasI) outInt = static_cast<uint64_t>(static_cast<int64_t>(outDbl));
                return hasI || hasD;
            }
            std::string s;
            if (readObjcStrOrCFStr(ctx, obj, s) && !s.empty()) {
                if (strcasecmp(s.c_str(), "YES") == 0 || strcasecmp(s.c_str(), "true") == 0) {
                    outInt = 1;
                    outDbl = 1.0;
                    return true;
                }
                if (strcasecmp(s.c_str(), "NO") == 0 || strcasecmp(s.c_str(), "false") == 0) {
                    outInt = 0;
                    outDbl = 0.0;
                    return true;
                }
                char* endp = nullptr;
                const double dv = std::strtod(s.c_str(), &endp);
                if (endp != s.c_str()) {
                    outDbl = dv;
                    outInt = static_cast<uint64_t>(std::strtoll(s.c_str(), nullptr, 10));
                    return true;
                }
            }
            return false;
        };

        if (selStr == "init" || selStr == "initWithSuiteName:") {
            if (selStr == "initWithSuiteName:") {
                std::string suite;
                readObjcStrOrCFStr(ctx, st.x[2], suite);
                ctx.runtime.setObjStrProp(rx, "suiteName", suite);
                logHle(ctx, "HLE [NSUserDefaults initWithSuiteName:\"" + suite + "\"] -> self");
            } else {
                logHle(ctx, "HLE [NSUserDefaults init] -> self");
            }
            ctx.cpu.resumeFromShim(rx);
            return true;
        }
        if (selStr == "registerDefaults:") {
            const uint64_t defDict = getOrCreateRegDefaultsDict();
            size_t regCount = 0;
            std::string keyPreview;
            if (const auto* src = ctx.runtime.dictItems(st.x[2])) {
                for (const auto& kv : *src) {
                    ctx.runtime.dictSet(defDict, kv.first, kv.second);
                    if (regCount < 4) {
                        if (!keyPreview.empty()) keyPreview += ", ";
                        keyPreview += kv.first;
                    }
                    ++regCount;
                }
            }
            logHle(ctx, "HLE [NSUserDefaults registerDefaults:] (" + std::to_string(regCount) +
                " keys" + (keyPreview.empty() ? "" : ": " + keyPreview) + ")");
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "dictionaryRepresentation") {
            const uint64_t rep = ctx.runtime.createObjectInstance("NSDictionary", 0);
            uint64_t defDict = 0;
            if (ctx.runtime.getObjProp(rx, "regDefaultsDict", defDict) && defDict != 0) {
                if (const auto* defs = ctx.runtime.dictItems(defDict)) {
                    for (const auto& kv : *defs) ctx.runtime.dictSet(rep, kv.first, kv.second);
                }
            }
            if (const auto* usr = ctx.runtime.dictItems(rx)) {
                for (const auto& kv : *usr) ctx.runtime.dictSet(rep, kv.first, kv.second);
            }
            ctx.cpu.resumeFromShim(rep);
            return true;
        }
        if (selStr == "addSuiteNamed:" || selStr == "removeSuiteNamed:" ||
            selStr == "setPersistentDomain:forName:" || selStr == "removePersistentDomainForName:" ||
            selStr == "setVolatileDomain:forName:" || selStr == "removeVolatileDomainForName:") {
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "persistentDomainForName:" || selStr == "volatileDomainForName:") {
            const uint64_t d = ctx.runtime.createObjectInstance("NSDictionary", 0);
            if (const auto* usr = ctx.runtime.dictItems(rx)) {
                for (const auto& kv : *usr) ctx.runtime.dictSet(d, kv.first, kv.second);
            }
            ctx.cpu.resumeFromShim(d);
            return true;
        }
        if (selStr == "persistentDomainNames" || selStr == "volatileDomainNames") {
            ctx.cpu.resumeFromShim(ctx.runtime.createObjectInstance("NSArray", 0));
            return true;
        }
        if (selStr == "objectIsForcedForKey:" || selStr == "objectIsForcedForKey:inDomain:") {
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "synchronize") {
            ctx.cpu.resumeFromShim(1);
            return true;
        }

        const bool keyInX3 = (selStr == "setObject:forKey:" || selStr == "setValue:forKey:" ||
            selStr == "setURL:forKey:" || selStr == "setInteger:forKey:" || selStr == "setBool:forKey:");
        std::string key;
        readObjcStrOrCFStr(ctx, st.x[keyInX3 ? 3 : 2], key);
        if (selStr == "setObject:forKey:" || selStr == "setValue:forKey:" || selStr == "setURL:forKey:") {
            if (st.x[2] == 0) ctx.runtime.dictRemove(rx, key);
            else ctx.runtime.dictSet(rx, key, st.x[2]);
            ctx.runtime.setObjProp(rx, "k:" + key, st.x[2]);
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "setInteger:forKey:" || selStr == "setBool:forKey:") {
            const bool isBool = (selStr == "setBool:forKey:");
            const uint64_t num = boxIntNumber(st.x[2], isBool);
            ctx.runtime.dictSet(rx, key, num);
            ctx.runtime.setObjProp(rx, "k:" + key, isBool ? (st.x[2] & 1ULL) : st.x[2]);
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "setFloat:forKey:" || selStr == "setDouble:forKey:") {
            double dv = ctx.cpu.getDoubleReg(0);
            if (selStr == "setFloat:forKey:") {
                uint32_t fbits = static_cast<uint32_t>(st.v[0].lo & 0xFFFFFFFFULL);
                float fv = 0.0f;
                std::memcpy(&fv, &fbits, 4);
                dv = static_cast<double>(fv);
            }
            const uint64_t num = boxDoubleNumber(dv);
            ctx.runtime.dictSet(rx, key, num);
            ctx.runtime.setObjDoubleProp(rx, "d:" + key, dv);
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "objectForKey:" || selStr == "valueForKey:" ||
            selStr == "stringForKey:" || selStr == "arrayForKey:" ||
            selStr == "dictionaryForKey:" || selStr == "dataForKey:" ||
            selStr == "URLForKey:" || selStr == "stringArrayForKey:") {
            const uint64_t v = resolveDefaultObj(key);
            if (v != 0 && selStr == "stringForKey:") {
                std::string cls;
                uint64_t clsPtr = 0;
                if (ctx.runtime.lookupObjectInstance(v, cls, clsPtr) && cls == "NSNumber") {
                    uint64_t iv = 0;
                    double dv = 0.0;
                    readNumberFromObj(v, iv, dv);
                    ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(std::to_string(static_cast<int64_t>(iv))));
                    return true;
                }
            }
            ctx.cpu.resumeFromShim(v);
            return true;
        }
        if (selStr == "integerForKey:" || selStr == "boolForKey:") {
            const uint64_t obj = resolveDefaultObj(key);
            uint64_t iv = 0;
            double dv = 0.0;
            if (readNumberFromObj(obj, iv, dv)) {
                const uint64_t out = (selStr == "boolForKey:") ? ((iv != 0 || dv != 0.0) ? 1ULL : 0ULL) : iv;
                ctx.cpu.resumeFromShim(out);
            } else {
                ctx.cpu.resumeFromShim(0);
            }
            return true;
        }
        if (selStr == "floatForKey:" || selStr == "doubleForKey:") {
            const uint64_t obj = resolveDefaultObj(key);
            uint64_t iv = 0;
            double dv = 0.0;
            if (!readNumberFromObj(obj, iv, dv)) {
                ctx.runtime.getObjDoubleProp(rx, "d:" + key, dv);
            }
            if (selStr == "floatForKey:") setFloatRet(ctx, static_cast<float>(dv));
            else setDoubleRet(ctx, dv);
            return true;
        }
        if (selStr == "removeObjectForKey:") {
            ctx.runtime.dictRemove(rx, key);
            ctx.runtime.setObjProp(rx, "k:" + key, 0);
            ctx.runtime.setObjDoubleProp(rx, "d:" + key, 0.0);
            ctx.cpu.resumeFromShim(0);
            return true;
        }
    }

    if (instCls == "NSNotification") {
        if (selStr == "name") {
            std::string nName;
            ctx.runtime.getObjStrProp(rx, "name", nName);
            ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(nName));
            return true;
        }
        if (selStr == "object") {
            uint64_t obj = 0;
            ctx.runtime.getObjProp(rx, "object", obj);
            ctx.cpu.resumeFromShim(obj);
            return true;
        }
        if (selStr == "userInfo") {
            uint64_t ui = 0;
            ctx.runtime.getObjProp(rx, "userInfo", ui);
            ctx.cpu.resumeFromShim(ui);
            return true;
        }
        if (selStr == "description") {
            std::string nName;
            ctx.runtime.getObjStrProp(rx, "name", nName);
            ctx.cpu.resumeFromShim(ctx.runtime.createStringObject("<NSNotification name=" + nName + ">"));
            return true;
        }
    }

    if (instCls == "NSNotificationCenter") {
        if (selStr == "addObserver:selector:name:object:") {
            const uint64_t obs = st.x[2];
            const uint64_t selPtr = st.x[3];
            const std::string obsSel = readGuestCStr(mem, memSize, selPtr, 128);
            std::string nName;
            if (st.x[4] != 0) readObjcStrOrCFStr(ctx, st.x[4], nName);
            const uint64_t filterObj = st.x[5];
            if (obs != 0 && !obsSel.empty() && ctx.notifObservers.size() < 256u) {
                NotificationObserverRecord rec;
                rec.observer = obs;
                rec.selPtr = selPtr;
                rec.selName = obsSel;
                rec.name = nName;
                rec.filterObject = filterObj;
                rec.isBlock = false;
                ctx.notifObservers.push_back(rec);
            }
            if (ctx.notifLogCount < 48u) {
                ctx.notifLogCount++;
                std::ostringstream os;
                os << "HLE [NSNotificationCenter addObserver] obs=0x" << std::hex << obs
                   << " sel=" << obsSel
                   << " name=\"" << (nName.empty() ? "*" : nName) << "\""
                   << " filter=0x" << filterObj
                   << std::dec << " total=" << ctx.notifObservers.size();
                logHle(ctx, os.str());
            }
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "addObserverForName:object:queue:usingBlock:") {
            std::string nName;
            if (st.x[2] != 0) readObjcStrOrCFStr(ctx, st.x[2], nName);
            const uint64_t filterObj = st.x[3];
            const uint64_t blk = st.x[5];
            const uint64_t token = ctx.runtime.createObjectInstance("NSObject", 0);
            uint64_t inv = 0;
            uint64_t storedBlk = blk;
            if (blk >= 0x1000ULL && inGuestRange(blk, 32ULL, memSize)) {
                uint32_t blkFlags = 0;
                uint64_t descPtr = 0;
                std::memcpy(&blkFlags, mem + blk + 8ULL, 4);
                std::memcpy(&inv, mem + blk + 16ULL, 8);
                std::memcpy(&descPtr, mem + blk + 24ULL, 8);
                if (inv >= 0x1000ULL && (inv & 3ULL) == 0ULL && (inv & (1ULL << 63)) == 0ULL &&
                    inGuestRange(inv, 4ULL, memSize)) {
                    const bool isGlobal = (blkFlags & (1U << 28)) != 0U;
                    if (!isGlobal && descPtr != 0 && inGuestRange(descPtr, 16ULL, memSize)) {
                        uint64_t blkSize = 0;
                        std::memcpy(&blkSize, mem + descPtr + 8ULL, 8);
                        if (blkSize >= 32ULL && blkSize <= 4096ULL && inGuestRange(blk, blkSize, memSize)) {
                            const uint64_t heapBlk = allocGuestHeap(ctx, blkSize, false);
                            if (heapBlk != 0 && inGuestRange(heapBlk, blkSize, memSize)) {
                                std::memcpy(mem + heapBlk, mem + blk, static_cast<size_t>(blkSize));
                                storedBlk = heapBlk;
                            }
                        }
                    }
                    if (ctx.notifObservers.size() < 256u) {
                        NotificationObserverRecord rec;
                        rec.token = token;
                        rec.name = nName;
                        rec.filterObject = filterObj;
                        rec.blockPtr = storedBlk;
                        rec.invokePtr = inv;
                        rec.isBlock = true;
                        ctx.notifObservers.push_back(rec);
                    }
                } else {
                    inv = 0;
                }
            }
            if (ctx.notifLogCount < 48u) {
                ctx.notifLogCount++;
                std::ostringstream os;
                os << "HLE [NSNotificationCenter addObserverForName:\""
                   << (nName.empty() ? "*" : nName) << "\"] filter=0x" << std::hex << filterObj
                   << " inv=0x" << inv << std::dec << " total=" << ctx.notifObservers.size();
                logHle(ctx, os.str());
            }
            ctx.cpu.resumeFromShim(token);
            return true;
        }
        if (selStr == "removeObserver:" || selStr == "removeObserver:name:object:") {
            const uint64_t target = st.x[2];
            std::string filterName;
            if (selStr == "removeObserver:name:object:" && st.x[3] != 0) {
                readObjcStrOrCFStr(ctx, st.x[3], filterName);
            }
            const uint64_t filterObj = (selStr == "removeObserver:name:object:") ? st.x[4] : 0ULL;
            auto it = std::remove_if(ctx.notifObservers.begin(), ctx.notifObservers.end(),
                [&](const NotificationObserverRecord& rec) {
                    const bool whoMatch = (rec.isBlock ? rec.token == target : rec.observer == target);
                    if (!whoMatch) return false;
                    if (selStr == "removeObserver:") return true;
                    if (!filterName.empty() && rec.name != filterName) return false;
                    if (filterObj != 0 && rec.filterObject != filterObj) return false;
                    return true;
                });
            ctx.notifObservers.erase(it, ctx.notifObservers.end());
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "postNotificationName:object:" ||
            selStr == "postNotificationName:object:userInfo:" ||
            selStr == "postNotification:") {
            std::string nName;
            uint64_t postObj = 0;
            uint64_t userInfo = 0;
            uint64_t notifHandle = 0;
            if (selStr == "postNotification:") {
                notifHandle = st.x[2];
                if (notifHandle != 0) {
                    ctx.runtime.getObjStrProp(notifHandle, "name", nName);
                    ctx.runtime.getObjProp(notifHandle, "object", postObj);
                    ctx.runtime.getObjProp(notifHandle, "userInfo", userInfo);
                }
            } else {
                if (st.x[2] != 0) readObjcStrOrCFStr(ctx, st.x[2], nName);
                postObj = st.x[3];
                if (selStr == "postNotificationName:object:userInfo:") userInfo = st.x[4];
                notifHandle = ctx.runtime.createObjectInstance("NSNotification", 0);
                ctx.runtime.setObjStrProp(notifHandle, "name", nName);
                ctx.runtime.setObjProp(notifHandle, "object", postObj);
                ctx.runtime.setObjProp(notifHandle, "userInfo", userInfo);
            }
            ctx.notifPostCount++;
            std::string uiSummary;
            if (userInfo != 0) {
                if (const auto* dmap = ctx.runtime.dictItems(userInfo)) {
                    size_t shown = 0;
                    for (const auto& kv : *dmap) {
                        if (shown >= 6u) { uiSummary += ", ..."; break; }
                        if (!uiSummary.empty()) uiSummary += ", ";
                        std::string valStr;
                        if (kv.second != 0 && readObjcStrOrCFStr(ctx, kv.second, valStr)) {
                            uiSummary += kv.first + "=\"" + valStr + "\"";
                        } else {
                            std::ostringstream vs;
                            vs << kv.first << "=0x" << std::hex << kv.second;
                            uiSummary += vs.str();
                        }
                        shown++;
                    }
                }
            }
            size_t matchCount = 0;
            for (const auto& rec : ctx.notifObservers) {
                const bool nameMatch = rec.name.empty() || rec.name == nName;
                const bool objMatch = rec.filterObject == 0 || rec.filterObject == postObj;
                if (!nameMatch || !objMatch) continue;
                matchCount++;
                if (ctx.pendingNotifs.size() >= 64u) {
                    ctx.pendingNotifs.erase(ctx.pendingNotifs.begin());
                    ctx.notifDropCount++;
                }
                PendingNotifDispatch pn;
                pn.observer = rec.observer;
                pn.selPtr = rec.selPtr;
                pn.selName = rec.selName;
                pn.name = nName;
                pn.notifHandle = notifHandle;
                pn.blockPtr = rec.blockPtr;
                pn.invokePtr = rec.invokePtr;
                pn.isBlock = rec.isBlock;
                ctx.pendingNotifs.push_back(pn);
            }
            if (matchCount > 0) ctx.coopYieldRequested = true;
            if (ctx.notifPostCount <= 32u || matchCount > 0) {
                std::ostringstream os;
                os << "HLE [NSNotificationCenter " << selStr << "] name=\"" << nName
                   << "\" obj=0x" << std::hex << postObj << std::dec;
                if (!uiSummary.empty()) os << " userInfo={" << uiSummary << "}";
                os << " matches=" << matchCount;
                logHle(ctx, os.str());
            }
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        logHle(ctx, "HLE [NSNotificationCenter " + selStr + "] (tracked)");
        ctx.cpu.resumeFromShim(0);
        return true;
    }

    if (instCls == "NSArray" || instCls == "NSMutableArray") {
        const auto* items = ctx.runtime.arrayItems(rx);
        if (selStr == "init" || selStr == "initWithCapacity:" || selStr == "initWithContentsOfFile:") {
            logHle(ctx, "HLE [" + rxDesc + " " + selStr + "] -> self");
            ctx.cpu.resumeFromShim(rx);
            return true;
        }
        if (selStr == "initWithArray:" || selStr == "initWithArray:copyItems:") {
            if (const auto* src = ctx.runtime.arrayItems(st.x[2])) {
                for (uint64_t it : *src) ctx.runtime.arrayAppend(rx, it);
            }
            ctx.cpu.resumeFromShim(rx);
            return true;
        }
        if (selStr == "initWithObjects:count:") {
            const uint64_t ptr = st.x[2];
            const uint64_t cnt = std::min<uint64_t>(st.x[3], 64ULL);
            if (ptr != 0 && ptr + cnt * 8ULL <= memSize) {
                for (uint64_t i = 0; i < cnt; ++i) {
                    uint64_t item = 0;
                    std::memcpy(&item, mem + ptr + i * 8ULL, 8);
                    ctx.runtime.arrayAppend(rx, item);
                }
            }
            ctx.cpu.resumeFromShim(rx);
            return true;
        }
        if (selStr == "count") { ctx.cpu.resumeFromShim(items ? items->size() : 0); return true; }
        if (selStr == "objectAtIndex:" || selStr == "objectAtIndexedSubscript:") {
            const size_t idx = static_cast<size_t>(st.x[2]);
            ctx.cpu.resumeFromShim((items && idx < items->size()) ? (*items)[idx] : 0);
            return true;
        }
        if (selStr == "firstObject") { ctx.cpu.resumeFromShim((items && !items->empty()) ? items->front() : 0); return true; }
        if (selStr == "lastObject") { ctx.cpu.resumeFromShim((items && !items->empty()) ? items->back() : 0); return true; }
        if (selStr == "containsObject:") {
            const bool found = items && std::find(items->begin(), items->end(), st.x[2]) != items->end();
            ctx.cpu.resumeFromShim(found ? 1ULL : 0ULL);
            return true;
        }
        if (selStr == "indexOfObject:") {
            if (items) {
                auto it = std::find(items->begin(), items->end(), st.x[2]);
                if (it != items->end()) {
                    ctx.cpu.resumeFromShim(static_cast<uint64_t>(it - items->begin()));
                    return true;
                }
            }
            ctx.cpu.resumeFromShim(0x7FFFFFFFFFFFFFFFULL); // NSNotFound
            return true;
        }
        if (selStr == "addObject:") {
            if (st.x[2] != 0) ctx.runtime.arrayAppend(rx, st.x[2]);
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "addObjectsFromArray:") {
            if (const auto* src = ctx.runtime.arrayItems(st.x[2])) {
                for (uint64_t it : *src) ctx.runtime.arrayAppend(rx, it);
            }
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "insertObject:atIndex:") {
            if (st.x[2] != 0) ctx.runtime.arrayInsert(rx, static_cast<size_t>(st.x[3]), st.x[2]);
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "replaceObjectAtIndex:withObject:") {
            if (st.x[3] != 0) ctx.runtime.arrayReplace(rx, static_cast<size_t>(st.x[2]), st.x[3]);
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "setObject:atIndexedSubscript:") {
            const size_t idx = static_cast<size_t>(st.x[3]);
            if (items && idx < items->size()) ctx.runtime.arrayReplace(rx, idx, st.x[2]);
            else if (st.x[2] != 0) ctx.runtime.arrayAppend(rx, st.x[2]);
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "removeObjectAtIndex:") {
            ctx.runtime.arrayRemoveAt(rx, static_cast<size_t>(st.x[2]));
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "removeLastObject") {
            if (items && !items->empty()) ctx.runtime.arrayRemoveAt(rx, items->size() - 1);
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "removeObject:") {
            ctx.runtime.arrayRemoveObject(rx, st.x[2]);
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "removeAllObjects") {
            ctx.runtime.arrayClear(rx);
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "exchangeObjectAtIndex:withObjectAtIndex:") {
            const size_t a = static_cast<size_t>(st.x[2]);
            const size_t b = static_cast<size_t>(st.x[3]);
            if (items && a < items->size() && b < items->size()) {
                const uint64_t va = (*items)[a];
                const uint64_t vb = (*items)[b];
                ctx.runtime.arrayReplace(rx, a, vb);
                ctx.runtime.arrayReplace(rx, b, va);
            }
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "arrayByAddingObject:") {
            const uint64_t out = ctx.runtime.createObjectInstance("NSArray", 0);
            if (items) for (uint64_t it : *items) ctx.runtime.arrayAppend(out, it);
            if (st.x[2] != 0) ctx.runtime.arrayAppend(out, st.x[2]);
            ctx.cpu.resumeFromShim(out);
            return true;
        }
        if (selStr == "arrayByAddingObjectsFromArray:") {
            const uint64_t out = ctx.runtime.createObjectInstance("NSArray", 0);
            if (items) for (uint64_t it : *items) ctx.runtime.arrayAppend(out, it);
            if (const auto* src = ctx.runtime.arrayItems(st.x[2])) {
                for (uint64_t it : *src) ctx.runtime.arrayAppend(out, it);
            }
            ctx.cpu.resumeFromShim(out);
            return true;
        }
        if (selStr == "subarrayWithRange:") {
            const uint64_t out = ctx.runtime.createObjectInstance("NSArray", 0);
            const size_t loc = static_cast<size_t>(st.x[2]);
            const size_t len = static_cast<size_t>(st.x[3]);
            if (items && loc < items->size()) {
                const size_t end = std::min(items->size(), loc + len);
                for (size_t i = loc; i < end; ++i) ctx.runtime.arrayAppend(out, (*items)[i]);
            }
            ctx.cpu.resumeFromShim(out);
            return true;
        }
        if (selStr == "objectEnumerator" || selStr == "reverseObjectEnumerator") {
            const uint64_t en = ctx.runtime.createObjectInstance("NSEnumerator", 0);
            if (items) {
                if (selStr == "reverseObjectEnumerator") {
                    for (size_t i = items->size(); i > 0; --i) ctx.runtime.arrayAppend(en, (*items)[i - 1]);
                } else {
                    for (uint64_t it : *items) ctx.runtime.arrayAppend(en, it);
                }
            }
            ctx.runtime.setObjProp(en, "cursor", 0);
            ctx.cpu.resumeFromShim(en);
            return true;
        }
        if (selStr == "countByEnumeratingWithState:objects:count:") {
            const uint64_t statePtr = st.x[2];
            const uint64_t bufPtr = st.x[3];
            const uint64_t cap = st.x[4];
            if (!items || statePtr == 0 || statePtr + 32 > memSize || cap == 0) {
                ctx.cpu.resumeFromShim(0);
                return true;
            }
            uint64_t idx = 0;
            std::memcpy(&idx, mem + statePtr, 8);
            if (idx >= items->size()) {
                ctx.cpu.resumeFromShim(0);
                return true;
            }
            const uint64_t batch = std::min<uint64_t>(cap, static_cast<uint64_t>(items->size() - idx));
            if (bufPtr != 0 && bufPtr <= memSize && memSize - static_cast<size_t>(bufPtr) >= batch * 8ULL) {
                for (uint64_t i = 0; i < batch; ++i) {
                    const uint64_t val = (*items)[static_cast<size_t>(idx + i)];
                    std::memcpy(mem + bufPtr + i * 8ULL, &val, 8);
                }
                const uint64_t nextIdx = idx + batch;
                const uint64_t mutPtr = statePtr + 24ULL;
                std::memcpy(mem + statePtr, &nextIdx, 8);
                std::memcpy(mem + statePtr + 8ULL, &bufPtr, 8);
                std::memcpy(mem + statePtr + 16ULL, &mutPtr, 8);
                ctx.cpu.resumeFromShim(batch);
                return true;
            }
            ctx.cpu.resumeFromShim(0);
            return true;
        }
    }

    if (instCls == "NSDictionary" || instCls == "NSMutableDictionary") {
        const auto* map = ctx.runtime.dictItems(rx);
        if (selStr == "init" || selStr == "initWithCapacity:") {
            logHle(ctx, "HLE [" + rxDesc + " " + selStr + "] -> self");
            ctx.cpu.resumeFromShim(rx);
            return true;
        }
        if (selStr == "initWithDictionary:" || selStr == "initWithDictionary:copyItems:") {
            if (const auto* src = ctx.runtime.dictItems(st.x[2])) {
                for (const auto& kv : *src) ctx.runtime.dictSet(rx, kv.first, kv.second);
            }
            ctx.cpu.resumeFromShim(rx);
            return true;
        }
        if (selStr == "initWithObjects:forKeys:count:") {
            const uint64_t objs = st.x[2];
            const uint64_t keys = st.x[3];
            const uint64_t cnt = std::min<uint64_t>(st.x[4], 64ULL);
            if (objs != 0 && keys != 0 && objs + cnt * 8ULL <= memSize && keys + cnt * 8ULL <= memSize) {
                for (uint64_t i = 0; i < cnt; ++i) {
                    uint64_t ov = 0, kv = 0;
                    std::memcpy(&ov, mem + objs + i * 8ULL, 8);
                    std::memcpy(&kv, mem + keys + i * 8ULL, 8);
                    std::string k;
                    if (readObjcStrOrCFStr(ctx, kv, k)) ctx.runtime.dictSet(rx, k, ov);
                }
            }
            ctx.cpu.resumeFromShim(rx);
            return true;
        }
        if (selStr == "initWithObjectsAndKeys:") {
            uint64_t curObj = st.x[2];
            size_t vaIdx = 0;
            while (curObj != 0 && vaIdx < 64u) {
                const uint64_t kAddr = st.sp + static_cast<uint64_t>(vaIdx) * 8ULL;
                if (!inGuestRange(kAddr, 8ULL, memSize)) break;
                uint64_t curKey = 0;
                std::memcpy(&curKey, mem + kAddr, 8);
                if (curKey == 0) break;
                std::string k;
                if (readObjcStrOrCFStr(ctx, curKey, k)) ctx.runtime.dictSet(rx, k, curObj);
                vaIdx++;
                const uint64_t oAddr = st.sp + static_cast<uint64_t>(vaIdx) * 8ULL;
                if (!inGuestRange(oAddr, 8ULL, memSize)) break;
                std::memcpy(&curObj, mem + oAddr, 8);
                vaIdx++;
            }
            ctx.cpu.resumeFromShim(rx);
            return true;
        }
        if (selStr == "count") { ctx.cpu.resumeFromShim(map ? map->size() : 0); return true; }
        if (selStr == "objectForKey:" || selStr == "objectForKeyedSubscript:" || selStr == "valueForKey:") {
            std::string k;
            uint64_t val = 0;
            if (readObjcStrOrCFStr(ctx, st.x[2], k)) ctx.runtime.dictGet(rx, k, val);
            ctx.cpu.resumeFromShim(val);
            return true;
        }
        if (selStr == "setObject:forKey:" || selStr == "setObject:forKeyedSubscript:" || selStr == "setValue:forKey:") {
            std::string k;
            if (readObjcStrOrCFStr(ctx, st.x[3], k)) ctx.runtime.dictSet(rx, k, st.x[2]);
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "removeObjectForKey:") {
            std::string k;
            if (readObjcStrOrCFStr(ctx, st.x[2], k)) ctx.runtime.dictRemove(rx, k);
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "removeObjectsForKeys:") {
            if (const auto* ks = ctx.runtime.arrayItems(st.x[2])) {
                for (uint64_t kh : *ks) {
                    std::string k;
                    if (readObjcStrOrCFStr(ctx, kh, k)) ctx.runtime.dictRemove(rx, k);
                }
            }
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "removeAllObjects") {
            ctx.runtime.dictClear(rx);
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "addEntriesFromDictionary:") {
            if (const auto* src = ctx.runtime.dictItems(st.x[2])) {
                for (const auto& kv : *src) ctx.runtime.dictSet(rx, kv.first, kv.second);
            }
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "allKeys" || selStr == "allValues") {
            const uint64_t arr = ctx.runtime.createObjectInstance("NSArray", 0);
            if (map) {
                for (const auto& kv : *map) {
                    ctx.runtime.arrayAppend(arr, selStr == "allKeys" ? ctx.runtime.createStringObject(kv.first) : kv.second);
                }
            }
            ctx.cpu.resumeFromShim(arr);
            return true;
        }
        if (selStr == "keyEnumerator") {
            const uint64_t en = ctx.runtime.createObjectInstance("NSEnumerator", 0);
            if (map) {
                for (const auto& kv : *map) ctx.runtime.arrayAppend(en, ctx.runtime.createStringObject(kv.first));
            }
            ctx.runtime.setObjProp(en, "cursor", 0);
            ctx.cpu.resumeFromShim(en);
            return true;
        }
        if (selStr == "countByEnumeratingWithState:objects:count:") {
            const uint64_t statePtr = st.x[2];
            const uint64_t bufPtr = st.x[3];
            const uint64_t cap = st.x[4];
            if (!map || map->empty() || statePtr == 0 || statePtr + 32 > memSize || cap == 0) {
                ctx.cpu.resumeFromShim(0);
                return true;
            }
            uint64_t idx = 0;
            std::memcpy(&idx, mem + statePtr, 8);
            if (idx > 0) {
                ctx.cpu.resumeFromShim(0);
                return true;
            }
            uint64_t batch = 0;
            if (bufPtr != 0 && bufPtr <= memSize) {
                for (const auto& kv : *map) {
                    if (batch >= cap || memSize - static_cast<size_t>(bufPtr) < (batch + 1ULL) * 8ULL) break;
                    const uint64_t kh = ctx.runtime.createStringObject(kv.first);
                    std::memcpy(mem + bufPtr + batch * 8ULL, &kh, 8);
                    batch++;
                }
                const uint64_t done = 1ULL;
                const uint64_t mutPtr = statePtr + 24ULL;
                std::memcpy(mem + statePtr, &done, 8);
                std::memcpy(mem + statePtr + 8ULL, &bufPtr, 8);
                std::memcpy(mem + statePtr + 16ULL, &mutPtr, 8);
            }
            ctx.cpu.resumeFromShim(batch);
            return true;
        }
    }

    if (instCls == "NSSet" || instCls == "NSMutableSet") {
        const auto* items = ctx.runtime.arrayItems(rx);
        if (selStr == "init" || selStr == "initWithCapacity:") { ctx.cpu.resumeFromShim(rx); return true; }
        if (selStr == "initWithArray:" || selStr == "initWithSet:" || selStr == "addObjectsFromArray:") {
            if (const auto* src = ctx.runtime.arrayItems(st.x[2])) {
                for (uint64_t it : *src) {
                    const auto* cur = ctx.runtime.arrayItems(rx);
                    if (!cur || std::find(cur->begin(), cur->end(), it) == cur->end()) {
                        ctx.runtime.arrayAppend(rx, it);
                    }
                }
            }
            ctx.cpu.resumeFromShim(selStr == "addObjectsFromArray:" ? 0ULL : rx);
            return true;
        }
        if (selStr == "count") { ctx.cpu.resumeFromShim(items ? items->size() : 0); return true; }
        if (selStr == "containsObject:") {
            const bool found = items && std::find(items->begin(), items->end(), st.x[2]) != items->end();
            ctx.cpu.resumeFromShim(found ? 1ULL : 0ULL);
            return true;
        }
        if (selStr == "member:") {
            const bool found = items && std::find(items->begin(), items->end(), st.x[2]) != items->end();
            ctx.cpu.resumeFromShim(found ? st.x[2] : 0ULL);
            return true;
        }
        if (selStr == "anyObject") { ctx.cpu.resumeFromShim((items && !items->empty()) ? items->front() : 0); return true; }
        if (selStr == "allObjects") {
            const uint64_t arr = ctx.runtime.createObjectInstance("NSArray", 0);
            if (items) for (uint64_t it : *items) ctx.runtime.arrayAppend(arr, it);
            ctx.cpu.resumeFromShim(arr);
            return true;
        }
        if (selStr == "addObject:") {
            if (st.x[2] != 0 && (!items || std::find(items->begin(), items->end(), st.x[2]) == items->end())) {
                ctx.runtime.arrayAppend(rx, st.x[2]);
            }
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "removeObject:") { ctx.runtime.arrayRemoveObject(rx, st.x[2]); ctx.cpu.resumeFromShim(0); return true; }
        if (selStr == "removeAllObjects") { ctx.runtime.arrayClear(rx); ctx.cpu.resumeFromShim(0); return true; }
        if (selStr == "objectEnumerator") {
            const uint64_t en = ctx.runtime.createObjectInstance("NSEnumerator", 0);
            if (items) for (uint64_t it : *items) ctx.runtime.arrayAppend(en, it);
            ctx.runtime.setObjProp(en, "cursor", 0);
            ctx.cpu.resumeFromShim(en);
            return true;
        }
        if (selStr == "countByEnumeratingWithState:objects:count:") {
            const uint64_t statePtr = st.x[2];
            const uint64_t bufPtr = st.x[3];
            const uint64_t cap = st.x[4];
            if (!items || statePtr == 0 || statePtr + 32 > memSize || cap == 0) {
                ctx.cpu.resumeFromShim(0);
                return true;
            }
            uint64_t idx = 0;
            std::memcpy(&idx, mem + statePtr, 8);
            if (idx >= items->size()) { ctx.cpu.resumeFromShim(0); return true; }
            const uint64_t batch = std::min<uint64_t>(cap, static_cast<uint64_t>(items->size() - idx));
            if (bufPtr != 0 && bufPtr <= memSize && memSize - static_cast<size_t>(bufPtr) >= batch * 8ULL) {
                for (uint64_t i = 0; i < batch; ++i) {
                    const uint64_t val = (*items)[static_cast<size_t>(idx + i)];
                    std::memcpy(mem + bufPtr + i * 8ULL, &val, 8);
                }
                const uint64_t nextIdx = idx + batch;
                const uint64_t mutPtr = statePtr + 24ULL;
                std::memcpy(mem + statePtr, &nextIdx, 8);
                std::memcpy(mem + statePtr + 8ULL, &bufPtr, 8);
                std::memcpy(mem + statePtr + 16ULL, &mutPtr, 8);
                ctx.cpu.resumeFromShim(batch);
                return true;
            }
            ctx.cpu.resumeFromShim(0);
            return true;
        }
    }

    if (instCls == "NSEnumerator") {
        const auto* items = ctx.runtime.arrayItems(rx);
        uint64_t cursor = 0;
        ctx.runtime.getObjProp(rx, "cursor", cursor);
        if (selStr == "nextObject") {
            if (items && cursor < items->size()) {
                ctx.runtime.setObjProp(rx, "cursor", cursor + 1ULL);
                ctx.cpu.resumeFromShim((*items)[static_cast<size_t>(cursor)]);
            } else {
                ctx.cpu.resumeFromShim(0);
            }
            return true;
        }
        if (selStr == "allObjects") {
            const uint64_t arr = ctx.runtime.createObjectInstance("NSArray", 0);
            if (items) {
                for (size_t i = static_cast<size_t>(cursor); i < items->size(); ++i) {
                    ctx.runtime.arrayAppend(arr, (*items)[i]);
                }
            }
            ctx.runtime.setObjProp(rx, "cursor", items ? items->size() : 0);
            ctx.cpu.resumeFromShim(arr);
            return true;
        }
    }

    if (instCls == "NSDate") {
        struct timespec ts{};
        ::clock_gettime(CLOCK_REALTIME, &ts);
        const double now = static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) * 1e-9;
        if (selStr == "init") { ctx.runtime.setObjDoubleProp(rx, "ts", now); ctx.cpu.resumeFromShim(rx); return true; }
        double selfTs = now;
        ctx.runtime.getObjDoubleProp(rx, "ts", selfTs);
        if (selStr == "timeIntervalSince1970") { setDoubleRet(ctx, selfTs); return true; }
        if (selStr == "timeIntervalSinceReferenceDate") { setDoubleRet(ctx, selfTs - 978307200.0); return true; }
        if (selStr == "timeIntervalSinceNow") { setDoubleRet(ctx, selfTs - now); return true; }
        if (selStr == "timeIntervalSinceDate:") {
            double otherTs = now;
            ctx.runtime.getObjDoubleProp(st.x[2], "ts", otherTs);
            setDoubleRet(ctx, selfTs - otherTs);
            return true;
        }
    }

    if (instCls == "NSData" || instCls == "NSMutableData" || instCls == "OS_dispatch_data") {
        uint64_t ptr = 0, len = 0;
        ctx.runtime.getObjProp(rx, "ptr", ptr);
        ctx.runtime.getObjProp(rx, "len", len);
        if (selStr == "init" || selStr == "initWithCapacity:") { ctx.cpu.resumeFromShim(rx); return true; }
        if (selStr == "initWithLength:" && st.x[2] > 0) {
            len = st.x[2];
            ptr = allocGuestHeap(ctx, len, true);
            if (ptr == 0) len = 0;
            ctx.runtime.setObjProp(rx, "ptr", ptr);
            ctx.runtime.setObjProp(rx, "len", len);
            ctx.cpu.resumeFromShim(rx);
            return true;
        }
        if ((selStr == "initWithBytes:length:" || selStr == "initWithBytesNoCopy:length:") && st.x[2] != 0 && st.x[3] > 0) {
            len = st.x[3];
            ptr = allocGuestHeap(ctx, len, false);
            if (ptr != 0 && st.x[2] <= memSize && memSize - static_cast<size_t>(st.x[2]) >= len) {
                std::memcpy(mem + ptr, mem + st.x[2], static_cast<size_t>(len));
            } else {
                ptr = 0; len = 0;
            }
            ctx.runtime.setObjProp(rx, "ptr", ptr);
            ctx.runtime.setObjProp(rx, "len", len);
            ctx.cpu.resumeFromShim(rx);
            return true;
        }
        if (selStr == "bytes" || selStr == "mutableBytes") { ctx.cpu.resumeFromShim(ptr); return true; }
        if (selStr == "length") { ctx.cpu.resumeFromShim(len); return true; }
        if (selStr == "setLength:") {
            const uint64_t newLen = st.x[2];
            const uint64_t newPtr = (newLen > 0) ? allocGuestHeap(ctx, newLen, true) : 0;
            if (newPtr != 0 && ptr != 0 && len > 0) {
                std::memcpy(mem + newPtr, mem + ptr, static_cast<size_t>(std::min(len, newLen)));
            }
            ctx.runtime.setObjProp(rx, "ptr", newPtr);
            ctx.runtime.setObjProp(rx, "len", newPtr != 0 ? newLen : 0);
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "appendBytes:length:" || selStr == "appendData:") {
            uint64_t addPtr = st.x[2], addLen = st.x[3];
            if (selStr == "appendData:") {
                addPtr = 0; addLen = 0;
                ctx.runtime.getObjProp(st.x[2], "ptr", addPtr);
                ctx.runtime.getObjProp(st.x[2], "len", addLen);
            }
            if (addPtr != 0 && addLen > 0 && addPtr <= memSize && memSize - static_cast<size_t>(addPtr) >= addLen) {
                const uint64_t newPtr = allocGuestHeap(ctx, len + addLen, true);
                if (newPtr != 0) {
                    if (ptr != 0 && len > 0) std::memcpy(mem + newPtr, mem + ptr, static_cast<size_t>(len));
                    std::memcpy(mem + newPtr + len, mem + addPtr, static_cast<size_t>(addLen));
                    ctx.runtime.setObjProp(rx, "ptr", newPtr);
                    ctx.runtime.setObjProp(rx, "len", len + addLen);
                }
            }
            ctx.cpu.resumeFromShim(0);
            return true;
        }
    }

    if (instCls == "NSUUID") {
        if (selStr == "init") { ctx.cpu.resumeFromShim(rx); return true; }
        if (selStr == "UUIDString") {
            std::string id;
            if (!ctx.runtime.getObjStrProp(rx, "uuid", id)) {
                id = "00000000-0000-4000-8000-000000000000";
                ctx.runtime.setObjStrProp(rx, "uuid", id);
            }
            ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(id));
            return true;
        }
    }

    if (instCls == "NSAutoreleasePool") {
        ctx.cpu.resumeFromShim(selStr == "init" ? rx : 0);
        return true;
    }

    if (instCls == "NSTimer") {
        if (selStr == "invalidate") {
            ctx.runtime.setObjProp(rx, "valid", 0);
            for (auto& tr : ctx.timers) {
                if (tr.handle == rx && tr.valid) {
                    tr.valid = false;
                    ctx.timerInvalidateCount++;
                }
            }
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "isValid") {
            uint64_t v = 0; ctx.runtime.getObjProp(rx, "valid", v);
            ctx.cpu.resumeFromShim(v); return true;
        }
        if (selStr == "timeInterval") {
            double iv = 0.0; ctx.runtime.getObjDoubleProp(rx, "interval", iv);
            setDoubleRet(ctx, iv); return true;
        }
        if (selStr == "userInfo") {
            uint64_t ui = 0; ctx.runtime.getObjProp(rx, "userInfo", ui);
            ctx.cpu.resumeFromShim(ui); return true;
        }
        if (selStr == "fire") {
            for (auto& tr : ctx.timers) {
                if (tr.handle == rx && tr.valid) {
                    tr.scheduled = true;
                    tr.fireNow = true;
                }
            }
            ctx.cpu.resumeFromShim(0);
            return true;
        }
    }

    if (instCls == "NSOperationQueue") {
        if (selStr == "init") { ctx.cpu.resumeFromShim(rx); return true; }
        if (selStr == "setName:") {
            std::string n; readObjcStrOrCFStr(ctx, st.x[2], n);
            ctx.runtime.setObjStrProp(rx, "name", n);
            ctx.cpu.resumeFromShim(0); return true;
        }
        if (selStr == "name") {
            std::string n = "NSOperationQueue"; ctx.runtime.getObjStrProp(rx, "name", n);
            ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(n)); return true;
        }
        if (selStr == "setMaxConcurrentOperationCount:") { ctx.runtime.setObjProp(rx, "maxOps", st.x[2]); ctx.cpu.resumeFromShim(0); return true; }
        if (selStr == "maxConcurrentOperationCount") {
            uint64_t v = 4; ctx.runtime.getObjProp(rx, "maxOps", v);
            ctx.cpu.resumeFromShim(v); return true;
        }
        if (selStr == "setSuspended:") { ctx.runtime.setObjProp(rx, "suspended", st.x[2] & 1ULL); ctx.cpu.resumeFromShim(0); return true; }
        if (selStr == "isSuspended") {
            uint64_t v = 0; ctx.runtime.getObjProp(rx, "suspended", v);
            ctx.cpu.resumeFromShim(v); return true;
        }
        if (selStr == "addOperationWithBlock:") {
            const uint64_t blk = st.x[2];
            if (blk >= 0x1000ULL && (blk & (1ULL << 63)) == 0ULL && inGuestRange(blk, 32ULL, memSize)) {
                uint32_t blkFlags = 0;
                uint64_t inv = 0, descPtr = 0;
                std::memcpy(&blkFlags, mem + blk + 8ULL, 4);
                std::memcpy(&inv, mem + blk + 16ULL, 8);
                std::memcpy(&descPtr, mem + blk + 24ULL, 8);
                if (inv >= 0x1000ULL && (inv & 3ULL) == 0ULL && (inv & (1ULL << 63)) == 0ULL &&
                    inGuestRange(inv, 4ULL, memSize)) {
                    uint64_t storedBlk = blk;
                    const bool isGlobal = (blkFlags & (1U << 28)) != 0U;
                    if (!isGlobal && descPtr != 0 && inGuestRange(descPtr, 16ULL, memSize)) {
                        uint64_t blkSize = 0;
                        std::memcpy(&blkSize, mem + descPtr + 8ULL, 8);
                        if (blkSize >= 32ULL && blkSize <= 4096ULL && inGuestRange(blk, blkSize, memSize)) {
                            const uint64_t heapBlk = allocGuestHeap(ctx, blkSize, false);
                            if (heapBlk != 0 && inGuestRange(heapBlk, blkSize, memSize)) {
                                std::memcpy(mem + heapBlk, mem + blk, static_cast<size_t>(blkSize));
                                storedBlk = heapBlk;
                            }
                        }
                    }
                    if (ctx.gcdPendingBlocks.size() >= 128u) {
                        ctx.gcdPendingBlocks.erase(ctx.gcdPendingBlocks.begin());
                        ctx.gcdDropCount++;
                    }
                    PendingGcdBlock pb;
                    pb.queuePtr = rx;
                    pb.blockPtr = storedBlk;
                    pb.invokePtr = inv;
                    pb.isMainQueue = true;
                    pb.origin = "nsop";
                    ctx.gcdPendingBlocks.push_back(pb);
                    ctx.gcdEnqueueCount++;
                    ctx.coopYieldRequested = true;
                    std::ostringstream os;
                    os << "HLE [NSOperationQueue addOperationWithBlock:] inv=0x" << std::hex << inv
                       << " blk=0x" << storedBlk;
                    logHle(ctx, os.str());
                }
            }
            ctx.cpu.resumeFromShim(0); return true;
        }
        if (selStr == "cancelAllOperations" || selStr == "waitUntilAllOperationsAreFinished") {
            ctx.cpu.resumeFromShim(0); return true;
        }
    }

    if (instCls == "NSValue") {
        if (selStr == "pointerValue") {
            uint64_t p = 0; ctx.runtime.getObjProp(rx, "ptr", p);
            ctx.cpu.resumeFromShim(p); return true;
        }
        double d0 = 0, d1 = 0, d2 = 0, d3 = 0;
        ctx.runtime.getObjDoubleProp(rx, "d0", d0);
        ctx.runtime.getObjDoubleProp(rx, "d1", d1);
        ctx.runtime.getObjDoubleProp(rx, "d2", d2);
        ctx.runtime.getObjDoubleProp(rx, "d3", d3);
        if (selStr == "CGRectValue") { setRectRet(ctx, d0, d1, d2, d3); return true; }
        if (selStr == "CGPointValue" || selStr == "CGSizeValue") {
            ctx.cpu.resumeFromShim(0);
            ctx.cpu.setDoubleReg(0, d0);
            ctx.cpu.setDoubleReg(1, d1);
            return true;
        }
    }

    if (instCls == "NSNumber") {
        uint64_t iv = 0;
        double dv = 0.0;
        const bool hasI = ctx.runtime.getObjProp(rx, "ival", iv) ||
            ctx.runtime.getObjProp(rx, "intVal", iv);
        const bool hasD = ctx.runtime.getObjDoubleProp(rx, "dval", dv) ||
            ctx.runtime.getObjDoubleProp(rx, "doubleVal", dv);
        if (hasI && !hasD) dv = static_cast<double>(static_cast<int64_t>(iv));
        else if (hasD && !hasI) iv = static_cast<uint64_t>(static_cast<int64_t>(dv));

        if (selStr == "boolValue") { ctx.cpu.resumeFromShim(iv != 0 || dv != 0.0 ? 1ULL : 0ULL); return true; }
        if (selStr == "charValue") { ctx.cpu.resumeFromShim(static_cast<uint64_t>(static_cast<int64_t>(static_cast<int8_t>(iv & 0xFFULL)))); return true; }
        if (selStr == "unsignedCharValue") { ctx.cpu.resumeFromShim(iv & 0xFFULL); return true; }
        if (selStr == "shortValue") { ctx.cpu.resumeFromShim(static_cast<uint64_t>(static_cast<int64_t>(static_cast<int16_t>(iv & 0xFFFFULL)))); return true; }
        if (selStr == "unsignedShortValue") { ctx.cpu.resumeFromShim(iv & 0xFFFFULL); return true; }
        if (selStr == "unsignedIntValue") { ctx.cpu.resumeFromShim(iv & 0xFFFFFFFFULL); return true; }
        if (selStr == "intValue" || selStr == "integerValue" || selStr == "unsignedIntegerValue" ||
            selStr == "longValue" || selStr == "unsignedLongValue" ||
            selStr == "longLongValue" || selStr == "unsignedLongLongValue") {
            ctx.cpu.resumeFromShim(iv);
            return true;
        }
        if (selStr == "doubleValue") { setDoubleRet(ctx, dv); return true; }
        if (selStr == "floatValue") { setFloatRet(ctx, static_cast<float>(dv)); return true; }
        if (selStr == "stringValue") {
            std::ostringstream oss;
            if (std::floor(dv) == dv && std::fabs(dv) < 1e15) {
                oss << static_cast<int64_t>(iv);
            } else {
                oss << dv;
            }
            ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(oss.str()));
            return true;
        }
        if (selStr == "isEqualToNumber:" || selStr == "compare:") {
            uint64_t oiv = 0;
            double odv = 0.0;
            if (st.x[2] != 0) {
                const bool oHasI = ctx.runtime.getObjProp(st.x[2], "ival", oiv) ||
                    ctx.runtime.getObjProp(st.x[2], "intVal", oiv);
                const bool oHasD = ctx.runtime.getObjDoubleProp(st.x[2], "dval", odv) ||
                    ctx.runtime.getObjDoubleProp(st.x[2], "doubleVal", odv);
                if (oHasI && !oHasD) odv = static_cast<double>(static_cast<int64_t>(oiv));
                else if (oHasD && !oHasI) oiv = static_cast<uint64_t>(static_cast<int64_t>(odv));
            }
            if (selStr == "isEqualToNumber:") {
                ctx.cpu.resumeFromShim((st.x[2] != 0 && dv == odv && iv == oiv) ? 1ULL : 0ULL);
            } else {
                const uint64_t cmp = (dv < odv) ? static_cast<uint64_t>(-1LL) : ((dv > odv) ? 1ULL : 0ULL);
                ctx.cpu.resumeFromShim(cmp);
            }
            return true;
        }
        if (selStr == "objCType") {
            ctx.cpu.resumeFromShim(allocGuestCStr(ctx, (std::floor(dv) == dv) ? "q" : "d"));
            return true;
        }
    }

    if (instCls == "NSLocale") {
        if (selStr == "localeIdentifier") {
            std::string ident;
            if (!ctx.runtime.getObjStrProp(rx, "identifier", ident) || ident.empty()) ident = "en_US";
            ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(ident));
            return true;
        }
        if (selStr == "languageCode") { ctx.cpu.resumeFromShim(ctx.runtime.createStringObject("en")); return true; }
        if (selStr == "countryCode") { ctx.cpu.resumeFromShim(ctx.runtime.createStringObject("US")); return true; }
        if (selStr == "scriptCode" || selStr == "variantCode") { ctx.cpu.resumeFromShim(0); return true; }
        if (selStr == "currencyCode") { ctx.cpu.resumeFromShim(ctx.runtime.createStringObject("USD")); return true; }
        if (selStr == "currencySymbol") { ctx.cpu.resumeFromShim(ctx.runtime.createStringObject("$")); return true; }
        if (selStr == "decimalSeparator") { ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(".")); return true; }
        if (selStr == "groupingSeparator") { ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(",")); return true; }
        if (selStr == "calendarIdentifier") { ctx.cpu.resumeFromShim(ctx.runtime.createStringObject("gregorian")); return true; }
        if (selStr == "usesMetricSystem") { ctx.cpu.resumeFromShim(0ULL); return true; }
        if (selStr == "objectForKey:") {
            std::string key;
            readObjcStrOrCFStr(ctx, st.x[2], key);
            if (key == "kCFLocaleLanguageCodeKey") { ctx.cpu.resumeFromShim(ctx.runtime.createStringObject("en")); return true; }
            if (key == "kCFLocaleCountryCodeKey") { ctx.cpu.resumeFromShim(ctx.runtime.createStringObject("US")); return true; }
            if (key == "kCFLocaleIdentifierKey") { ctx.cpu.resumeFromShim(ctx.runtime.createStringObject("en_US")); return true; }
            if (key == "kCFLocaleCurrencyCodeKey") { ctx.cpu.resumeFromShim(ctx.runtime.createStringObject("USD")); return true; }
            if (key == "kCFLocaleCurrencySymbolKey") { ctx.cpu.resumeFromShim(ctx.runtime.createStringObject("$")); return true; }
            if (key == "kCFLocaleDecimalSeparatorKey") { ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(".")); return true; }
            if (key == "kCFLocaleGroupingSeparatorKey") { ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(",")); return true; }
            ctx.cpu.resumeFromShim(0);
            return true;
        }
    }
    if (instCls == "NSCalendar") {
        if (selStr == "calendarIdentifier") { ctx.cpu.resumeFromShim(ctx.runtime.createStringObject("gregorian")); return true; }
        if (selStr == "timeZone") { ctx.cpu.resumeFromShim(ctx.runtime.getOrCreateSingleton("NSTimeZone")); return true; }
        if (selStr == "locale") { ctx.cpu.resumeFromShim(ctx.runtime.getOrCreateSingleton("NSLocale")); return true; }
        if (selStr == "firstWeekday") { ctx.cpu.resumeFromShim(1ULL); return true; }
        if (selStr == "components:fromDate:") { ctx.cpu.resumeFromShim(ctx.runtime.createObjectInstance("NSDateComponents", 0)); return true; }
        if (selStr == "dateFromComponents:") { ctx.cpu.resumeFromShim(ctx.runtime.createObjectInstance("NSDate", 0)); return true; }
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (instCls == "NSTimeZone") {
        if (selStr == "name" || selStr == "abbreviation") { ctx.cpu.resumeFromShim(ctx.runtime.createStringObject("UTC")); return true; }
        if (selStr == "secondsFromGMT" || selStr == "secondsFromGMTForDate:" || selStr == "isDaylightSavingTime") {
            ctx.cpu.resumeFromShim(0ULL);
            return true;
        }
    }
    if (instCls == "GKLocalPlayer") {
        if (selStr == "isAuthenticated" || selStr == "isUnderage" || selStr == "isMultiplayerGamingRestricted") {
            ctx.cpu.resumeFromShim(0ULL);
            return true;
        }
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (instCls == "SKPaymentQueue") {
        if (selStr == "transactions") {
            ctx.cpu.resumeFromShim(ctx.runtime.createObjectInstance("NSArray", 0));
            return true;
        }
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (instCls == "NSDateFormatter") {
        if (selStr == "stringFromDate:" || selStr == "dateFormat") {
            ctx.cpu.resumeFromShim(ctx.runtime.createStringObject("2026-12-23"));
            return true;
        }
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (instCls == "NSNumberFormatter") {
        if (selStr == "decimalSeparator") { ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(".")); return true; }
        if (selStr == "groupingSeparator") { ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(",")); return true; }
        if (selStr == "currencyCode") { ctx.cpu.resumeFromShim(ctx.runtime.createStringObject("USD")); return true; }
        if (selStr == "currencySymbol") { ctx.cpu.resumeFromShim(ctx.runtime.createStringObject("$")); return true; }
        if (selStr == "stringFromNumber:") { ctx.cpu.resumeFromShim(ctx.runtime.createStringObject("0")); return true; }
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (instCls == "UIPasteboard") {
        if (selStr == "string") { ctx.cpu.resumeFromShim(ctx.runtime.createStringObject("")); return true; }
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }
    if (instCls == "NSHTTPCookieStorage") {
        if (selStr == "cookies" || selStr == "cookiesForURL:") {
            ctx.cpu.resumeFromShim(ctx.runtime.createObjectInstance("NSArray", 0));
            return true;
        }
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }

    if (instCls == "UIScreen") {
        if (selStr == "applicationFrame") {
            setRectRet(ctx, 0.0, 0.0, ctx.runtime.displayWidthPt(), ctx.runtime.displayHeightPt());
            return true;
        }
        if (selStr == "preferredMode" || selStr == "currentMode") {
            const uint64_t m = ctx.runtime.getOrCreateSingleton("UIScreenMode");
            ctx.cpu.resumeFromShim(m);
            return true;
        }
        if (selStr == "maximumFramesPerSecond") { ctx.cpu.resumeFromShim(60); return true; }
        if (selStr == "brightness") { setDoubleRet(ctx, 1.0); return true; }
        if (selStr == "overscanCompensation") { ctx.cpu.resumeFromShim(0); return true; }
        if (selStr == "coordinateSpace" || selStr == "fixedCoordinateSpace") { ctx.cpu.resumeFromShim(rx); return true; }
    }

    if (instCls == "UIScreenMode") {
        if (selStr == "size") {
            const double w = ctx.runtime.displayWidthPt() * ctx.runtime.displayScale();
            const double h = ctx.runtime.displayHeightPt() * ctx.runtime.displayScale();
            ctx.cpu.resumeFromShim(0);
            ctx.cpu.setDoubleReg(0, w);
            ctx.cpu.setDoubleReg(1, h);
            return true;
        }
        if (selStr == "pixelAspectRatio") { setDoubleRet(ctx, 1.0); return true; }
    }

    if (instCls == "UIApplication") {
        if (selStr == "windows") {
            ctx.cpu.resumeFromShim(ctx.runtime.createObjectInstance("NSArray", 0));
            return true;
        }
        if (selStr == "applicationState" || selStr == "userInterfaceLayoutDirection" || selStr == "canOpenURL:") {
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "statusBarOrientation") { ctx.cpu.resumeFromShim(3); return true; }
        if (selStr == "isStatusBarHidden") { ctx.cpu.resumeFromShim(1); return true; }
        if (selStr == "setIdleTimerDisabled:") {
            ctx.runtime.setObjProp(rx, "idleDisabled", st.x[2] & 1ULL);
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "isIdleTimerDisabled") {
            uint64_t v = 0;
            ctx.runtime.getObjProp(rx, "idleDisabled", v);
            ctx.cpu.resumeFromShim(v);
            return true;
        }
        if (selStr == "setDelegate:") {
            ctx.runtime.setObjProp(rx, "delegate", st.x[2]);
            std::ostringstream dn;
            dn << "HLE [UIApplication setDelegate:0x" << std::hex << st.x[2] << "]";
            logHle(ctx, dn.str());
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "keyWindow" || selStr == "delegate") {
            uint64_t val = 0;
            ctx.runtime.getObjProp(rx, selStr, val);
            std::ostringstream dn;
            dn << "HLE [UIApplication " << selStr << "] -> 0x" << std::hex << val;
            logHle(ctx, dn.str());
            ctx.cpu.resumeFromShim(val);
            return true;
        }
        if (selStr == "beginBackgroundTaskWithExpirationHandler:" ||
            selStr == "beginBackgroundTaskWithName:expirationHandler:") {
            uint64_t nextId = 0;
            ctx.runtime.getObjProp(rx, "nextBgTaskId", nextId);
            nextId += 1ULL;
            ctx.runtime.setObjProp(rx, "nextBgTaskId", nextId);
            logHle(ctx, "HLE [UIApplication " + selStr + "] -> " + std::to_string(nextId));
            ctx.cpu.resumeFromShim(nextId);
            return true;
        }
        if (selStr == "endBackgroundTask:") {
            logHle(ctx, "HLE [UIApplication endBackgroundTask:" + std::to_string(st.x[2]) + "]");
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "backgroundTimeRemaining") {
            setDoubleRet(ctx, std::numeric_limits<double>::max());
            return true;
        }
        if (selStr == "setApplicationIconBadgeNumber:") {
            ctx.runtime.setObjProp(rx, "badgeNumber", st.x[2]);
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "applicationIconBadgeNumber") {
            uint64_t v = 0;
            ctx.runtime.getObjProp(rx, "badgeNumber", v);
            ctx.cpu.resumeFromShim(v);
            return true;
        }
        if (selStr == "isProtectedDataAvailable") {
            ctx.cpu.resumeFromShim(1);
            return true;
        }
        if (selStr == "beginIgnoringInteractionEvents") {
            uint64_t cnt = 0;
            ctx.runtime.getObjProp(rx, "ignoreInteractionCount", cnt);
            ctx.runtime.setObjProp(rx, "ignoreInteractionCount", cnt + 1ULL);
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "endIgnoringInteractionEvents") {
            uint64_t cnt = 0;
            ctx.runtime.getObjProp(rx, "ignoreInteractionCount", cnt);
            if (cnt > 0) cnt -= 1ULL;
            ctx.runtime.setObjProp(rx, "ignoreInteractionCount", cnt);
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "isIgnoringInteractionEvents") {
            uint64_t cnt = 0;
            ctx.runtime.getObjProp(rx, "ignoreInteractionCount", cnt);
            ctx.cpu.resumeFromShim(cnt > 0 ? 1ULL : 0ULL);
            return true;
        }
    }

    if (instCls == "UIWindow" || instCls == "UIView" || instCls == "VCBoot_GlView" ||
        instCls == "VCBoot_MoviePlayerView") {
        if (selStr == "initWithFrame:") {
            const double x = ctx.cpu.getDoubleReg(0);
            const double y = ctx.cpu.getDoubleReg(1);
            const double w = ctx.cpu.getDoubleReg(2);
            const double h = ctx.cpu.getDoubleReg(3);
            ctx.runtime.setWindowFrame(rx, x, y, w, h);
            std::ostringstream fn;
            fn << "HLE [" << rxDesc << " initWithFrame:{{" << x << ", " << y << "}, {" << w << ", " << h << "}}] -> self";
            logHle(ctx, fn.str());
            ctx.cpu.resumeFromShim(rx);
            return true;
        }
        if (selStr == "initWithCoder:") {
            logHle(ctx, "HLE [" + rxDesc + " initWithCoder:] -> self");
            ctx.cpu.resumeFromShim(rx);
            return true;
        }
        if (selStr == "frame" || selStr == "bounds") {
            double x = 0.0, y = 0.0, w = ctx.runtime.displayWidthPt(), h = ctx.runtime.displayHeightPt();
            ctx.runtime.getWindowFrame(rx, x, y, w, h);
            const double outX = (selStr == "bounds") ? 0.0 : x;
            const double outY = (selStr == "bounds") ? 0.0 : y;
            setRectRet(ctx, outX, outY, w, h);
            std::ostringstream fn;
            fn << "HLE [" << rxDesc << " " << selStr << "] -> CGRect{{" << outX << ", " << outY << "}, {" << w << ", " << h << "}} (D0..D3)";
            logHle(ctx, fn.str());
            return true;
        }
        if (selStr == "layer") {
            const std::string layerCls = (instCls == "VCBoot_GlView") ? "CAMetalLayer" : "CALayer";
            const uint64_t lh = ctx.runtime.getOrCreateViewLayer(rx, layerCls);
            logHle(ctx, "HLE [" + rxDesc + " layer] -> Instance(" + layerCls + ")");
            ctx.cpu.resumeFromShim(lh);
            return true;
        }
        if (selStr == "subviews") { ctx.cpu.resumeFromShim(ctx.runtime.createObjectInstance("NSArray", 0)); return true; }
        if (selStr == "window" || selStr == "superview") { ctx.cpu.resumeFromShim(0); return true; }
        if (selStr == "center") {
            double x = 0, y = 0, w = 0, h = 0;
            ctx.runtime.getWindowFrame(rx, x, y, w, h);
            ctx.cpu.resumeFromShim(0);
            ctx.cpu.setDoubleReg(0, x + w * 0.5);
            ctx.cpu.setDoubleReg(1, y + h * 0.5);
            return true;
        }
        if (selStr == "safeAreaInsets" || selStr == "layoutMargins") {
            setRectRet(ctx, 0.0, 0.0, 0.0, 0.0);
            return true;
        }
        if (selStr == "alpha") { setDoubleRet(ctx, 1.0); return true; }
        if (selStr == "isHidden") { ctx.cpu.resumeFromShim(0); return true; }
        if (selStr == "isMultipleTouchEnabled" || selStr == "isUserInteractionEnabled") { ctx.cpu.resumeFromShim(1); return true; }
        if (selStr == "tag" || selStr == "contentMode") {
            uint64_t v = 0;
            ctx.runtime.getObjProp(rx, selStr, v);
            ctx.cpu.resumeFromShim(v);
            return true;
        }
        if (selStr == "setContentMode:") {
            ctx.runtime.setObjProp(rx, "contentMode", st.x[2]);
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "setFrame:" || selStr == "setBounds:") {
            double x = 0.0, y = 0.0, w = ctx.runtime.displayWidthPt(), h = ctx.runtime.displayHeightPt();
            ctx.runtime.getWindowFrame(rx, x, y, w, h);
            const double nx = (selStr == "setBounds:") ? x : ctx.cpu.getDoubleReg(0);
            const double ny = (selStr == "setBounds:") ? y : ctx.cpu.getDoubleReg(1);
            ctx.runtime.setWindowFrame(rx, nx, ny, ctx.cpu.getDoubleReg(2), ctx.cpu.getDoubleReg(3));
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "setCenter:") {
            double x = 0.0, y = 0.0, w = ctx.runtime.displayWidthPt(), h = ctx.runtime.displayHeightPt();
            ctx.runtime.getWindowFrame(rx, x, y, w, h);
            const double cx = ctx.cpu.getDoubleReg(0);
            const double cy = ctx.cpu.getDoubleReg(1);
            ctx.runtime.setWindowFrame(rx, cx - w * 0.5, cy - h * 0.5, w, h);
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "addSubview:" || selStr == "insertSubview:atIndex:" ||
            selStr == "insertSubview:aboveSubview:" || selStr == "insertSubview:belowSubview:") {
            ctx.runtime.addWindowSubview(rx, st.x[2]);
            logHle(ctx, "HLE [" + rxDesc + " " + selStr + "] (subview tracked)");
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "gestureRecognizers") {
            ctx.cpu.resumeFromShim(ctx.runtime.createObjectInstance("NSArray", 0));
            return true;
        }
        if (selStr == "becomeFirstResponder" || selStr == "resignFirstResponder" ||
            selStr == "canBecomeFirstResponder") {
            ctx.runtime.setObjProp(rx, "firstResponder", selStr == "resignFirstResponder" ? 0ULL : 1ULL);
            ctx.cpu.resumeFromShim(1);
            return true;
        }
        if (selStr == "isFirstResponder") {
            uint64_t v = 0;
            ctx.runtime.getObjProp(rx, "firstResponder", v);
            ctx.cpu.resumeFromShim(v);
            return true;
        }
        if (selStr == "layoutIfNeeded" || selStr == "layoutSubviews" || selStr == "setNeedsUpdateConstraints" ||
            selStr == "bringSubviewToFront:" || selStr == "sendSubviewToBack:" || selStr == "removeFromSuperview" ||
            selStr == "didAddSubview:" || selStr == "willRemoveSubview:" ||
            selStr == "addGestureRecognizer:" || selStr == "removeGestureRecognizer:") {
            ctx.cpu.resumeFromShim(0);
            return true;
        }
    }

    if (instCls == "CAMetalLayer" || instCls == "CAMetalDrawable" || instCls.rfind("MTL", 0) == 0) {
        const std::string key = instCls + "." + selStr;
        auto sit = ctx.mtlSelectorCounts.find(key);
        if (sit != ctx.mtlSelectorCounts.end()) {
            sit->second++;
        } else if (ctx.mtlSelectorCounts.size() < 256u) {
            ctx.mtlSelectorCounts.emplace(key, 1u);
        }
    }

    if (instCls == "AVPlayerLayer") {
        if (selStr == "setPlayer:") { ctx.runtime.setObjProp(rx, "player", st.x[2]); ctx.cpu.resumeFromShim(0); return true; }
        if (selStr == "player") { uint64_t p = 0; ctx.runtime.getObjProp(rx, "player", p); ctx.cpu.resumeFromShim(p); return true; }
        if (selStr == "setVideoGravity:") {
            std::string vg;
            if (st.x[2] != 0) readObjcStrOrCFStr(ctx, st.x[2], vg);
            ctx.runtime.setObjStrProp(rx, "videoGravity", vg);
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "videoGravity") {
            std::string vg = "AVLayerVideoGravityResizeAspect";
            ctx.runtime.getObjStrProp(rx, "videoGravity", vg);
            ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(vg));
            return true;
        }
        if (selStr == "isReadyForDisplay") { ctx.cpu.resumeFromShim(1ULL); return true; }
        if (selStr == "videoRect") {
            double x = 0, y = 0, w = ctx.runtime.displayWidthPt(), h = ctx.runtime.displayHeightPt();
            ctx.runtime.getWindowFrame(rx, x, y, w, h);
            setRectRet(ctx, 0.0, 0.0, w, h);
            return true;
        }
        if (selStr == "setPixelBufferAttributes:") { ctx.runtime.setObjProp(rx, "pbAttrs", st.x[2]); ctx.cpu.resumeFromShim(0); return true; }
        if (selStr == "pixelBufferAttributes") { uint64_t a = 0; ctx.runtime.getObjProp(rx, "pbAttrs", a); ctx.cpu.resumeFromShim(a); return true; }
    }

    if (instCls == "CALayer" || instCls == "CAEAGLLayer" || instCls == "CAMetalLayer" || instCls == "AVPlayerLayer") {
        if (selStr == "setContentsScale:") {
            ctx.runtime.setObjDoubleProp(rx, "contentsScale", ctx.cpu.getDoubleReg(0));
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "contentsScale") {
            double sc = ctx.runtime.displayScale();
            ctx.runtime.getObjDoubleProp(rx, "contentsScale", sc);
            setDoubleRet(ctx, sc);
            return true;
        }
        if (selStr == "setOpaque:") { ctx.runtime.setViewOpaque(rx, (st.x[2] & 1ULL) != 0); ctx.cpu.resumeFromShim(0); return true; }
        if (selStr == "isOpaque") { ctx.cpu.resumeFromShim(ctx.runtime.isViewOpaque(rx) ? 1ULL : 0ULL); return true; }
        if (selStr == "setFrame:") {
            ctx.runtime.setWindowFrame(rx, ctx.cpu.getDoubleReg(0), ctx.cpu.getDoubleReg(1), ctx.cpu.getDoubleReg(2), ctx.cpu.getDoubleReg(3));
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "frame" || selStr == "bounds") {
            double x = 0, y = 0, w = ctx.runtime.displayWidthPt(), h = ctx.runtime.displayHeightPt();
            ctx.runtime.getWindowFrame(rx, x, y, w, h);
            setRectRet(ctx, selStr == "bounds" ? 0.0 : x, selStr == "bounds" ? 0.0 : y, w, h);
            return true;
        }
        if (selStr == "setDrawableProperties:") { ctx.runtime.setObjProp(rx, "drawProps", st.x[2]); ctx.cpu.resumeFromShim(0); return true; }
        if (selStr == "drawableProperties") { uint64_t v = 0; ctx.runtime.getObjProp(rx, "drawProps", v); ctx.cpu.resumeFromShim(v); return true; }
        if (selStr == "setPixelFormat:") {
            ctx.runtime.setObjProp(rx, "pixFmt", st.x[2]);
            if (ctx.mtlCommitCount < 4u) {
                logHle(ctx, "HLE [" + rxDesc + " setPixelFormat:" + std::to_string(st.x[2]) + "]");
            }
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "pixelFormat") { uint64_t v = 80; ctx.runtime.getObjProp(rx, "pixFmt", v); ctx.cpu.resumeFromShim(v); return true; }
        if (selStr == "setFramebufferOnly:") {
            ctx.runtime.setObjProp(rx, "fbOnly", st.x[2] & 1ULL);
            if (ctx.mtlCommitCount < 4u) {
                logHle(ctx, "HLE [" + rxDesc + " setFramebufferOnly:" + std::to_string(st.x[2] & 1ULL) + "]");
            }
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "framebufferOnly") { uint64_t v = 1; ctx.runtime.getObjProp(rx, "fbOnly", v); ctx.cpu.resumeFromShim(v); return true; }
        if (selStr == "setDrawableSize:") {
            const double dw = ctx.cpu.getDoubleReg(0);
            const double dh = ctx.cpu.getDoubleReg(1);
            ctx.runtime.setObjDoubleProp(rx, "dw", dw);
            ctx.runtime.setObjDoubleProp(rx, "dh", dh);
            if (dw > 1.0 && dh > 1.0) {
                ctx.mtlDrawableW = static_cast<float>(dw);
                ctx.mtlDrawableH = static_cast<float>(dh);
            }
            if (ctx.mtlCommitCount < 4u) {
                std::ostringstream ds;
                ds << "HLE [" << rxDesc << " setDrawableSize:" << std::fixed << std::setprecision(1)
                   << dw << "x" << dh << "]";
                logHle(ctx, ds.str());
            }
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "drawableSize") {
            double dw = ctx.runtime.displayWidthPt() * ctx.runtime.displayScale();
            double dh = ctx.runtime.displayHeightPt() * ctx.runtime.displayScale();
            ctx.runtime.getObjDoubleProp(rx, "dw", dw);
            ctx.runtime.getObjDoubleProp(rx, "dh", dh);
            ctx.cpu.resumeFromShim(0);
            ctx.cpu.setDoubleReg(0, dw);
            ctx.cpu.setDoubleReg(1, dh);
            return true;
        }
        if (selStr == "device") {
            uint64_t dev = 0;
            ctx.runtime.getObjProp(rx, "device", dev);
            logHle(ctx, "HLE [" + rxDesc + " device] -> " + (dev != 0 ? "MTLDevice" : "nil"));
            ctx.cpu.resumeFromShim(dev);
            return true;
        }
        if (selStr == "setDevice:") {
            ctx.runtime.setObjProp(rx, "device", st.x[2]);
            logHle(ctx, "HLE [" + rxDesc + " setDevice:" + (st.x[2] != 0 ? "MTLDevice" : "nil") + "]");
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "nextDrawable") {
            const bool hasSwap = (ctx.graphics != nullptr && ctx.graphics->swapchainState().hasSwapchain);
            if (hasSwap) {
                const auto sw = ctx.graphics->swapchainState();
                uint64_t dev = 0;
                ctx.runtime.getObjProp(rx, "device", dev);
                uint64_t pfmt = 80ULL; // BGRA8Unorm default matching NBA 2K26
                ctx.runtime.getObjProp(rx, "pixelFormat", pfmt);
                if (pfmt == 0ULL) pfmt = 80ULL;
                if (ctx.cachedDrawableHandle == 0ULL) {
                    ctx.cachedDrawableHandle = ctx.runtime.createObjectInstance("CAMetalDrawable", 0);
                    ctx.cachedDrawableTexHandle = ctx.runtime.createObjectInstance("MTLTexture", 0);
                    ctx.runtime.setObjProp(ctx.cachedDrawableHandle, "texture", ctx.cachedDrawableTexHandle);
                }
                ctx.runtime.setObjProp(ctx.cachedDrawableHandle, "layer", rx);
                ctx.runtime.setObjProp(ctx.cachedDrawableTexHandle, "device", dev);
                ctx.runtime.setObjProp(ctx.cachedDrawableTexHandle, "width", sw.width);
                ctx.runtime.setObjProp(ctx.cachedDrawableTexHandle, "height", sw.height);
                ctx.runtime.setObjProp(ctx.cachedDrawableTexHandle, "depth", 1ULL);
                ctx.runtime.setObjProp(ctx.cachedDrawableTexHandle, "arrayLength", 1ULL);
                ctx.runtime.setObjProp(ctx.cachedDrawableTexHandle, "pixelFormat", pfmt);
                ctx.runtime.setObjProp(ctx.cachedDrawableTexHandle, "textureType", 2ULL); // MTLTextureType2D
                ctx.runtime.setObjProp(ctx.cachedDrawableTexHandle, "mipmapLevelCount", 1ULL);
                ctx.runtime.setObjProp(ctx.cachedDrawableTexHandle, "sampleCount", 1ULL);
                ctx.runtime.setObjProp(ctx.cachedDrawableTexHandle, "isSwapchain", 1ULL);
                ctx.mtlNextDrawableOkCount++;
                logHle(ctx, "HLE [" + rxDesc + " nextDrawable] -> CAMetalDrawable (VkSwapchainKHR " +
                       std::to_string(sw.width) + "x" + std::to_string(sw.height) +
                       " fmt=" + std::to_string(pfmt) + ")");
                ctx.cpu.resumeFromShim(ctx.cachedDrawableHandle);
                return true;
            }
            logHle(ctx, "HLE [" + rxDesc + " nextDrawable] -> nil (Vulkan swapchain presentation unimplemented)");
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "setMaximumDrawableCount:") {
            ctx.runtime.setObjProp(rx, "maxDraw", st.x[2]);
            if (ctx.mtlCommitCount < 4u) {
                logHle(ctx, "HLE [" + rxDesc + " setMaximumDrawableCount:" + std::to_string(st.x[2]) + "]");
            }
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "maximumDrawableCount") { uint64_t v = 3; ctx.runtime.getObjProp(rx, "maxDraw", v); ctx.cpu.resumeFromShim(v); return true; }
        if (selStr == "setDisplaySyncEnabled:") { ctx.runtime.setObjProp(rx, "vsync", st.x[2] & 1ULL); ctx.cpu.resumeFromShim(0); return true; }
        if (selStr == "displaySyncEnabled") { uint64_t v = 1; ctx.runtime.getObjProp(rx, "vsync", v); ctx.cpu.resumeFromShim(v); return true; }
        if (selStr == "setColorspace:" ||
            selStr == "setPresentsWithTransaction:" || selStr == "setAllowsNextDrawableTimeout:") {
            ctx.cpu.resumeFromShim(0);
            return true;
        }
    }

    if (instCls == "CAMetalDrawable") {
        if (selStr == "texture") {
            uint64_t tex = ctx.cachedDrawableTexHandle;
            ctx.runtime.getObjProp(rx, "texture", tex);
            ctx.cpu.resumeFromShim(tex);
            return true;
        }
        if (selStr == "layer") {
            uint64_t lyr = 0;
            ctx.runtime.getObjProp(rx, "layer", lyr);
            ctx.cpu.resumeFromShim(lyr);
            return true;
        }
        if (selStr == "drawableID") {
            ctx.cpu.resumeFromShim(static_cast<uint64_t>(ctx.mtlNextDrawableOkCount));
            return true;
        }
        if (selStr == "presentedTime") {
            setDoubleRet(ctx, 0.0);
            return true;
        }
        if (selStr == "present" || selStr == "presentAtTime:" || selStr == "presentAfterMinimumDuration:") {
            if (ctx.graphics != nullptr && ctx.graphics->swapchainState().hasSwapchain) {
                if (ctx.mtlVkPresentOkCount < 60u) {
                    std::string perr;
                    if (ctx.graphics->presentClearFrame(0.06f, 0.08f, 0.12f, 1.0f, perr)) {
                        ctx.mtlVkPresentOkCount++;
                    } else {
                        ctx.mtlVkPresentFailCount++;
                    }
                }
            }
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "addPresentedHandler:") {
            ctx.cpu.resumeFromShim(0);
            return true;
        }
    }

    if (instCls == "MTLDevice") {
        if (selStr == "name") {
            std::string gn = "Vulkan GPU";
            ctx.runtime.getObjStrProp(rx, "gpuName", gn);
            ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(gn));
            return true;
        }
        if (selStr == "registryID") {
            uint64_t rid = 0; ctx.runtime.getObjProp(rx, "registryID", rid);
            ctx.cpu.resumeFromShim(rid); return true;
        }
        if (selStr == "recommendedMaxWorkingSetSize") {
            uint64_t vr = 0; ctx.runtime.getObjProp(rx, "vramBytes", vr);
            ctx.cpu.resumeFromShim(vr); return true;
        }
        if (selStr == "maxBufferLength") {
            uint64_t vr = 256ULL * 1024ULL * 1024ULL;
            ctx.runtime.getObjProp(rx, "vramBytes", vr);
            ctx.cpu.resumeFromShim(std::min<uint64_t>(vr, 256ULL * 1024ULL * 1024ULL));
            return true;
        }
        if (selStr == "hasUnifiedMemory" || selStr == "supportsTextureSampleCount:" ||
            selStr == "supportsVertexAmplificationCount:") {
            ctx.cpu.resumeFromShim(1); return true;
        }
        if (selStr == "isLowPower" || selStr == "isHeadless" || selStr == "isRemovable" ||
            selStr == "isDepth24Stencil8PixelFormatSupported") {
            ctx.cpu.resumeFromShim(0); return true;
        }
        if (selStr == "argumentBuffersSupport" || selStr == "readWriteTextureSupport") {
            ctx.cpu.resumeFromShim(1); return true;
        }
        if (selStr == "supportsFamily:" || selStr == "supportsFeatureSet:") {
            ctx.cpu.resumeFromShim(1); return true;
        }
        if (selStr == "newCommandQueue" || selStr == "newCommandQueueWithMaxCommandBufferCount:") {
            const uint64_t q = ctx.runtime.createObjectInstance("MTLCommandQueue", 0);
            ctx.runtime.setObjProp(q, "device", rx);
            logHle(ctx, "HLE [MTLDevice " + selStr + "] -> Instance(MTLCommandQueue)");
            ctx.cpu.resumeFromShim(q);
            return true;
        }
        if (selStr == "newBufferWithLength:options:" ||
            selStr == "newBufferWithBytes:length:options:" ||
            selStr == "newBufferWithBytesNoCopy:length:options:deallocator:") {
            const bool hasSrc = (selStr != "newBufferWithLength:options:");
            const uint64_t len = hasSrc ? st.x[3] : st.x[2];
            const uint64_t src = hasSrc ? st.x[2] : 0;
            const uint64_t buf = ctx.runtime.createObjectInstance("MTLBuffer", 0);
            const uint64_t ptr = (len > 0) ? allocGuestHeap(ctx, len, !hasSrc) : 0;
            if (ptr != 0 && hasSrc && src != 0 && src <= memSize && memSize - static_cast<size_t>(src) >= len) {
                std::memcpy(mem + ptr, mem + src, static_cast<size_t>(len));
            }
            ctx.runtime.setObjProp(buf, "device", rx);
            ctx.runtime.setObjProp(buf, "ptr", ptr);
            ctx.runtime.setObjProp(buf, "len", ptr != 0 ? len : 0);
            logHle(ctx, "HLE [MTLDevice " + selStr + " len=" + std::to_string(len) + "] -> MTLBuffer");
            ctx.cpu.resumeFromShim(buf);
            return true;
        }
        if (selStr == "newTextureWithDescriptor:") {
            const uint64_t desc = st.x[2];
            const uint64_t t = ctx.runtime.createObjectInstance("MTLTexture", 0);
            ctx.runtime.setObjProp(t, "device", rx);
            uint64_t w = 0, h = 0, d = 1, fmt = 0, ttype = 0, mips = 1, sc = 1;
            if (desc != 0) {
                ctx.runtime.getObjProp(desc, "width", w);
                ctx.runtime.getObjProp(desc, "height", h);
                ctx.runtime.getObjProp(desc, "depth", d);
                ctx.runtime.getObjProp(desc, "pixelFormat", fmt);
                ctx.runtime.getObjProp(desc, "textureType", ttype);
                ctx.runtime.getObjProp(desc, "mipmapLevelCount", mips);
                ctx.runtime.getObjProp(desc, "sampleCount", sc);
                ctx.runtime.setObjProp(t, "width", w);
                ctx.runtime.setObjProp(t, "height", h);
                ctx.runtime.setObjProp(t, "depth", d);
                ctx.runtime.setObjProp(t, "pixelFormat", fmt);
                ctx.runtime.setObjProp(t, "textureType", ttype);
                ctx.runtime.setObjProp(t, "mipmapLevelCount", mips);
                ctx.runtime.setObjProp(t, "sampleCount", sc);
            }
            ctx.mtlTextureAllocCount++;
            if (ctx.mtlTextureAllocCount <= 16u) {
                logHle(ctx, "HLE [MTLDevice newTextureWithDescriptor: " +
                       std::to_string(w) + "x" + std::to_string(h) +
                       " fmt=" + std::to_string(fmt) + " mips=" + std::to_string(mips) +
                       "] -> MTLTexture (metadata handle)");
            }
            ctx.cpu.resumeFromShim(t);
            return true;
        }
        if (selStr == "newDepthStencilStateWithDescriptor:") {
            ctx.cpu.resumeFromShim(ctx.runtime.createObjectInstance("MTLDepthStencilState", 0));
            return true;
        }
        if (selStr == "newSamplerStateWithDescriptor:") {
            ctx.cpu.resumeFromShim(ctx.runtime.createObjectInstance("MTLSamplerState", 0));
            return true;
        }
        if (selStr == "newDefaultLibrary" || selStr == "newDefaultLibraryWithBundle:error:" ||
            selStr == "newLibraryWithFile:error:" || selStr == "newLibraryWithURL:error:" ||
            selStr == "newLibraryWithData:error:" || selStr == "newLibraryWithSource:options:error:" ||
            selStr == "newRenderPipelineStateWithDescriptor:error:" ||
            selStr == "newRenderPipelineStateWithDescriptor:options:reflection:error:" ||
            selStr == "newComputePipelineStateWithFunction:error:") {
            std::string detail;
            std::string libAudit;
            if (selStr == "newLibraryWithFile:error:") {
                readObjcStrOrCFStr(ctx, st.x[2], detail);
            } else if (selStr == "newDefaultLibrary" || selStr == "newDefaultLibraryWithBundle:error:") {
                const std::string& bundleDir = ctx.runtime.appBundlePath();
                if (!bundleDir.empty()) {
                    detail = bundleDir + (bundleDir.back() == '/' ? "" : "/") + "default.metallib";
                }
            }
            if (!detail.empty() &&
                (selStr == "newDefaultLibrary" || selStr == "newDefaultLibraryWithBundle:error:" ||
                 selStr == "newLibraryWithFile:error:")) {
                const MetalLibrarySummary lib = inspectMetalLibraryFile(detail);
                if (lib.valid) {
                    libAudit = " [MTLB v" + std::to_string(lib.versionMajor) + "." +
                               std::to_string(lib.versionMinor) +
                               ", funcs=" + std::to_string(lib.functionCount) +
                               " (V=" + std::to_string(lib.vertexCount) +
                               " F=" + std::to_string(lib.fragmentCount) +
                               " K=" + std::to_string(lib.kernelCount) + ")" +
                               ", AIR=" + (lib.hasAirBitcodeMagic ? "YES" : "NO") + "]";
                } else {
                    libAudit = " [metallib: " + lib.error + "]";
                }
            }
            const bool isLibCall = (selStr.find("Library") != std::string::npos);
            if (isLibCall) {
                ctx.mtlNewLibraryCount++;
                if (selStr == "newLibraryWithSource:options:error:") {
                    std::string src;
                    if (readObjcStrOrCFStr(ctx, st.x[2], src) && !src.empty()) {
                        detail = "src(" + std::to_string(src.size()) + "B): " + src.substr(0, 64);
                    }
                } else if (selStr == "newLibraryWithData:error:") {
                    uint64_t dataPtr = 0, len = 0;
                    if (!ctx.runtime.getObjProp(st.x[2], "data_ptr", dataPtr)) {
                        ctx.runtime.getObjProp(st.x[2], "ptr", dataPtr);
                    }
                    if (!ctx.runtime.getObjProp(st.x[2], "data_size", len)) {
                        if (!ctx.runtime.getObjProp(st.x[2], "len", len)) {
                            ctx.runtime.getObjProp(st.x[2], "length", len);
                        }
                    }
                    detail = "data(" + std::to_string(len) + "B)";
                    bool shouldLogLib = (ctx.mtlNewLibraryCount <= 6u);
                    if (dataPtr != 0ULL && len > 0ULL && inGuestRange(dataPtr, len, memSize)) {
                        const uint8_t* ptr = mem + dataPtr;
                        const size_t nBytes = static_cast<size_t>(len);
                        const uint64_t lHash = fnv1aHashBytes(ptr, nBytes);
                        auto cachedIt = gCachedDiagMtlLibs.find(lHash);
                        if (cachedIt != gCachedDiagMtlLibs.end() && cachedIt->second != 0ULL) {
                            if (st.x[3] != 0ULL && inGuestRange(st.x[3], 8ULL, memSize)) {
                                const uint64_t zeroErr = 0ULL;
                                std::memcpy(mem + st.x[3], &zeroErr, 8);
                            }
                            ctx.cpu.resumeFromShim(cachedIt->second);
                            return true;
                        }
                        const bool isUniq = gSeenMtlLibHashes.insert(lHash).second;
                        const MetalLibrarySummary lib = inspectMetalLibraryBuffer(ptr, nBytes, "newLibraryWithData");
                        if (isUniq) {
                            ctx.mtlUniqLibraryCount++;
                            ctx.mtlUniqLibraryBytes += len;
                            shouldLogLib = (ctx.mtlUniqLibraryCount <= 16u);
                        } else {
                            shouldLogLib = false;
                        }
                        uint64_t diagLibObj = 0ULL;
                        if (lib.valid) {
                            gCacheMtlbHits++;
                            libAudit = formatMetalLibSummary(lib);
                            const bool doFullDump = (isUniq && gShaderHexDumpLogs < 6u);
                            if (doFullDump) {
                                gShaderHexDumpLogs++;
                                std::ostringstream hd;
                                hd << "HLE MTLB#" << gShaderHexDumpLogs
                                   << " h=0x" << std::hex << lHash << std::dec
                                   << " sz=" << nBytes << "B"
                                   << " hdr=" << formatHexOnly(ptr, nBytes, 88u);
                                logHle(ctx, hd.str());
                                if (lib.funcListOffset < nBytes) {
                                    std::ostringstream fl;
                                    fl << "HLE MTLB#" << gShaderHexDumpLogs
                                       << " fl@0x" << std::hex << lib.funcListOffset << std::dec
                                       << ": " << formatBytePeek(ptr + lib.funcListOffset, nBytes - static_cast<size_t>(lib.funcListOffset), 64u);
                                    logHle(ctx, fl.str());
                                }
                                if (lib.bitcodeOffset < nBytes) {
                                    std::ostringstream bc;
                                    bc << "HLE MTLB#" << gShaderHexDumpLogs
                                       << " bc@0x" << std::hex << lib.bitcodeOffset << std::dec
                                       << ": " << formatHexOnly(ptr + lib.bitcodeOffset, nBytes - static_cast<size_t>(lib.bitcodeOffset), 32u);
                                    logHle(ctx, bc.str());
                                }
                            }
                            if (lib.bitcodeOffset < nBytes && lib.bitcodeSizeBytes > 0ULL &&
                                nBytes - static_cast<size_t>(lib.bitcodeOffset) >= static_cast<size_t>(lib.bitcodeSizeBytes)) {
                                if (doFullDump) {
                                    const AirBitcodeSummary air = inspectAirBitcodeBuffer(
                                        ptr + lib.bitcodeOffset,
                                        static_cast<size_t>(lib.bitcodeSizeBytes)
                                    );
                                    std::ostringstream as;
                                    as << "HLE AIR#" << gShaderHexDumpLogs
                                       << " wrap=" << (air.wrapped ? 1 : 0)
                                       << "(off=" << air.wrapperOffset << ",sz=" << air.wrapperSize << ",cpu=" << air.wrapperCpuType << ")"
                                       << " bc=" << (air.bcMagicOk ? "OK" : "NO")
                                       << " ok=" << (air.parsedOk ? 1 : 0)
                                       << " bits=" << air.bitsConsumed << "/" << air.totalBits
                                       << " blk=" << air.totalBlocks << "[" << air.blockHistogram << "]"
                                       << " ab=" << air.totalAbbrevs
                                       << " rec=" << air.totalRecords
                                       << "(ty=" << air.typeRecords
                                       << ",cst=" << air.constRecords
                                       << ",gv=" << air.globalVarRecords
                                       << ",fn=" << air.funcDeclRecords
                                       << ",inst=" << air.fnInstRecords
                                       << ",md=" << air.metadataRecords << ")";
                                    if (!air.fnTopOps.empty()) as << " fnOps=" << air.fnTopOps;
                                    if (!air.error.empty()) as << " err=" << air.error;
                                    logHle(ctx, as.str());
                                    if (!air.triple.empty() || !air.dataLayout.empty()) {
                                        logHle(ctx, "HLE AIR#" + std::to_string(gShaderHexDumpLogs) +
                                               " triple=" + air.triple +
                                               (air.dataLayout.empty() ? "" : " layout=" + air.dataLayout));
                                    }
                                    if (!air.vstSymbols.empty()) {
                                        logHle(ctx, "HLE AIR#" + std::to_string(gShaderHexDumpLogs) +
                                               " vst=" + air.vstSymbols);
                                    }
                                    if (!air.airStrings.empty()) {
                                        logHle(ctx, "HLE AIR#" + std::to_string(gShaderHexDumpLogs) +
                                               " toks=" + air.airStrings);
                                    }
                                    if (!air.strtabPeek.empty()) {
                                        logHle(ctx, "HLE AIR#" + std::to_string(gShaderHexDumpLogs) +
                                               " strtab=" + air.strtabPeek);
                                    }
                                    if (!air.metaStrPeek.empty()) {
                                        logHle(ctx, "HLE AIR#" + std::to_string(gShaderHexDumpLogs) +
                                               " mdstr(" + std::to_string(air.metaStrBlobCount) + "/" +
                                               std::to_string(air.metaStrBlobBytes) + "B)=" + air.metaStrPeek);
                                    }
                                    auto logAirChunked = [&](const char* tag, const std::string& val) {
                                        if (val.empty()) return;
                                        const size_t kChunk = 1200u;
                                        const std::string pfx = "HLE AIR#" + std::to_string(gShaderHexDumpLogs) + " " + tag;
                                        if (val.size() <= kChunk) {
                                            logHle(ctx, pfx + "=" + val);
                                            return;
                                        }
                                        size_t off = 0u;
                                        size_t part = 1u;
                                        while (off < val.size() && part <= 4u) {
                                            size_t lenChunk = std::min(kChunk, val.size() - off);
                                            if (off + lenChunk < val.size()) {
                                                const size_t sep = val.rfind(';', off + lenChunk);
                                                if (sep != std::string::npos && sep > off + 200u) {
                                                    lenChunk = (sep - off) + 1u;
                                                }
                                            }
                                            logHle(ctx, pfx + "[" + std::to_string(part) + "]=" + val.substr(off, lenChunk));
                                            off += lenChunk;
                                            part++;
                                        }
                                    };
                                    logAirChunked("types", air.typesDump);
                                    logAirChunked("fns", air.fnDeclsDump);
                                    logAirChunked("cst", air.constDump);
                                    logAirChunked("md", air.mdDump);
                                    logAirChunked("ir", air.fnBodyDump);
                                }

                                if (isUniq && ctx.mtlUniqLibraryCount <= 32u) {
                                    const std::string entryHint = lib.sampleFunctions.empty() ? "" : lib.sampleFunctions[0];
                                    const AirSpirvCompileResult spvRes = compileAirToSpirvDiagnostic(
                                        ptr + lib.bitcodeOffset,
                                        static_cast<size_t>(lib.bitcodeSizeBytes),
                                        entryHint
                                    );
                                    bool vkModOk = false;
                                    std::string vkStatus = "SKIP";
                                    if (!spvRes.spirvWords.empty()) {
                                        if (ctx.graphics != nullptr) {
                                            std::string vkErr;
                                            if (ctx.graphics->validateSpirvModule(spvRes.spirvWords, vkErr)) {
                                                vkModOk = true;
                                                vkStatus = "OK(" + std::to_string(spvRes.spirvWords.size() * 4u) + "B)";
                                            } else {
                                                vkStatus = "FAIL(" + vkErr + ")";
                                            }
                                        } else {
                                            vkStatus = "NO_GFX";
                                        }
                                    }
                                    std::ostringstream spvLog;
                                    spvLog << "HLE AIR#" << ctx.mtlUniqLibraryCount
                                           << " spirv=" << (spvRes.spirvWords.empty() ? "NONE" : ((spvRes.bodyLowered ? "REAL(" : "DIAG(") + std::to_string(spvRes.spirvWords.size()) + "w)"))
                                           << " parse=" << (spvRes.parsedOk ? 1 : 0)
                                           << " stage=" << spvRes.stage
                                           << " fn=" << spvRes.entryName
                                           << " args=" << spvRes.argCount
                                           << " bb=" << spvRes.bbCount
                                           << " inst=" << spvRes.instCount
                                           << " intr=" << spvRes.intrinsicCount
                                           << " mdStr=" << spvRes.mdStringCount
                                           << " prov=" << (spvRes.bindingsProvisional ? 1 : 0)
                                           << " bodyLowered=" << (spvRes.bodyLowered ? 1 : 0)
                                           << " dec=" << spvRes.decodedInstCount
                                           << " low=" << spvRes.loweredInstCount
                                           << " vkMod=" << vkStatus;
                                    if (!spvRes.bindSummary.empty()) spvLog << " bind=[" << spvRes.bindSummary << "]";
                                    if (!spvRes.error.empty()) spvLog << " note=" << spvRes.error;
                                    logHle(ctx, spvLog.str());

                                    if (!spvRes.decodedIrDump.empty() && ctx.mtlUniqLibraryCount <= 8u) {
                                        const size_t kDecChunk = 1200u;
                                        const std::string pfx = "HLE AIR#" + std::to_string(ctx.mtlUniqLibraryCount) + " dec";
                                        if (spvRes.decodedIrDump.size() <= kDecChunk) {
                                            logHle(ctx, pfx + "=" + spvRes.decodedIrDump);
                                        } else {
                                            size_t off = 0u;
                                            size_t part = 1u;
                                            while (off < spvRes.decodedIrDump.size() && part <= 6u) {
                                                size_t lenChunk = std::min(kDecChunk, spvRes.decodedIrDump.size() - off);
                                                if (off + lenChunk < spvRes.decodedIrDump.size()) {
                                                    const size_t sep = spvRes.decodedIrDump.rfind(';', off + lenChunk);
                                                    if (sep != std::string::npos && sep > off + 200u) {
                                                        lenChunk = (sep - off) + 1u;
                                                    }
                                                }
                                                logHle(ctx, pfx + "[" + std::to_string(part) + "]=" + spvRes.decodedIrDump.substr(off, lenChunk));
                                                off += lenChunk;
                                                part++;
                                            }
                                        }
                                    }

                                    if (vkModOk) {
                                        diagLibObj = ctx.runtime.createObjectInstance("MTLLibrary", 0);
                                        ctx.runtime.setObjProp(diagLibObj, "device", rx);
                                        ctx.runtime.setObjStrProp(diagLibObj, "entryName", spvRes.entryName.empty() ? "Main" : spvRes.entryName);
                                        ctx.runtime.setObjStrProp(diagLibObj, "stage", spvRes.stage);
                                        ctx.runtime.setObjStrProp(diagLibObj, "bindSummary", spvRes.bindSummary);
                                        ctx.runtime.setObjProp(diagLibObj, "diagBacked", 1ULL);
                                        ctx.runtime.setObjProp(diagLibObj, "vkModOk", 1ULL);
                                        ctx.runtime.setObjProp(diagLibObj, "bodyLowered", spvRes.bodyLowered ? 1ULL : 0ULL);
                                        if (spvRes.bodyLowered) ctx.mtlVkShaderLoweredCount++;
                                        gCachedDiagMtlLibs[lHash] = diagLibObj;
                                        gCachedLibSpirv[diagLibObj] = spvRes.spirvWords;
                                    }
                                }
                            }
                            if (doFullDump && gShaderDumpFilesSaved < 6u && nBytes <= 1024u * 1024u) {
                                const std::string tmpDir = ensureSandboxSubdir(ctx, "tmp", true);
                                if (!tmpDir.empty()) {
                                    const std::string outPath = tmpDir + "shader_dump_" + std::to_string(gShaderDumpFilesSaved + 1u) + ".metallib";
                                    FILE* fp = std::fopen(outPath.c_str(), "wb");
                                    if (fp) {
                                        const size_t written = std::fwrite(ptr, 1u, nBytes, fp);
                                        std::fclose(fp);
                                        if (written == nBytes) {
                                            gShaderDumpFilesSaved++;
                                            logHle(ctx, "HLE MTLB saved -> " + outPath + " (" + std::to_string(nBytes) + "B)");
                                        }
                                    }
                                }
                            }
                        } else {
                            libAudit = " [non-MTLB: " + formatBytePeek(ptr, nBytes, 32u) + "]";
                        }
                        if (diagLibObj != 0ULL) {
                            if (st.x[3] != 0ULL && inGuestRange(st.x[3], 8ULL, memSize)) {
                                const uint64_t zeroErr = 0ULL;
                                std::memcpy(mem + st.x[3], &zeroErr, 8);
                            }
                            if (shouldLogLib) {
                                uint64_t isLow = 0ULL;
                                ctx.runtime.getObjProp(diagLibObj, "bodyLowered", isLow);
                                logHle(ctx, "HLE [MTLDevice " + selStr +
                                       (detail.empty() ? "" : " \"" + detail + "\"") +
                                       "]" + libAudit +
                                       (isLow ? " -> MTLLibrary(REAL SPIR-V/vkMod=OK)" : " -> MTLLibrary(DIAG/vkMod=OK)"));
                            }
                            ctx.cpu.resumeFromShim(diagLibObj);
                            return true;
                        }
                    }
                    if (shouldLogLib) {
                        logHle(ctx, "HLE [MTLDevice " + selStr +
                               (detail.empty() ? "" : " \"" + detail + "\"") +
                               "]" + libAudit + " -> nil (shader profile pending AIR->SPIR-V lowering)");
                    }
                    ctx.cpu.resumeFromShim(0);
                    return true;
                }
                if (ctx.mtlNewLibraryCount <= 16u) {
                    logHle(ctx, "HLE [MTLDevice " + selStr +
                           (detail.empty() ? "" : " \"" + detail + "\"") +
                           "]" + libAudit + " -> nil (shader profile pending AIR->SPIR-V lowering)");
                }
            } else {
                ctx.mtlNewPipelineCount++;
                if (selStr == "newRenderPipelineStateWithDescriptor:error:" ||
                    selStr == "newRenderPipelineStateWithDescriptor:options:reflection:error:") {
                    uint64_t vFn = 0ULL, fFn = 0ULL;
                    if (st.x[2] != 0ULL) {
                        ctx.runtime.getObjProp(st.x[2], "vertexFunction", vFn);
                        ctx.runtime.getObjProp(st.x[2], "fragmentFunction", fFn);
                    }
                    if (vFn != 0ULL || fFn != 0ULL) {
                        const uint64_t pso = ctx.runtime.createObjectInstance("MTLRenderPipelineState", 0);
                        ctx.runtime.setObjProp(pso, "device", rx);
                        ctx.runtime.setObjProp(pso, "vertexFunction", vFn);
                        ctx.runtime.setObjProp(pso, "fragmentFunction", fFn);
                        ctx.runtime.setObjProp(pso, "diagBacked", 1ULL);
                        std::string vName = "?", fName = "?";
                        if (vFn != 0ULL) ctx.runtime.getObjStrProp(vFn, "name", vName);
                        if (fFn != 0ULL) ctx.runtime.getObjStrProp(fFn, "name", fName);
                        const uint64_t errOutPtr = (selStr.find("options:") != std::string::npos) ? st.x[5] : st.x[3];
                        if (errOutPtr != 0ULL && inGuestRange(errOutPtr, 8ULL, memSize)) {
                            const uint64_t zeroErr = 0ULL;
                            std::memcpy(mem + errOutPtr, &zeroErr, 8);
                        }
                        bool vkPsoOk = false;
                        std::string vkPsoStatus = "SKIP";
                        MtlPipelineCreateDesc pdesc{};
                        pdesc.psoHandle = pso;
                        uint64_t vLib = 0ULL, fLib = 0ULL;
                        if (vFn != 0ULL) ctx.runtime.getObjProp(vFn, "library", vLib);
                        if (fFn != 0ULL) ctx.runtime.getObjProp(fFn, "library", fLib);
                        uint64_t vLow = 0ULL, fLow = 0ULL;
                        if (vLib != 0ULL) ctx.runtime.getObjProp(vLib, "bodyLowered", vLow);
                        if (fLib != 0ULL) ctx.runtime.getObjProp(fLib, "bodyLowered", fLow);
                        auto vit = gCachedLibSpirv.find(vLib);
                        auto fit = gCachedLibSpirv.find(fLib);
                        if (vit != gCachedLibSpirv.end()) pdesc.vsSpirv = vit->second;
                        if (fit != gCachedLibSpirv.end()) pdesc.fsSpirv = fit->second;
                        if (st.x[2] != 0ULL) {
                            uint64_t colArr = 0ULL, vtxDesc = 0ULL;
                            ctx.runtime.getObjProp(st.x[2], "colorAttachments", colArr);
                            ctx.runtime.getObjProp(st.x[2], "vertexDescriptor", vtxDesc);
                            if (colArr != 0ULL) {
                                uint64_t c0 = 0ULL;
                                ctx.runtime.getObjProp(colArr, "c0", c0);
                                if (c0 != 0ULL) {
                                    uint64_t bl = 0, sRGB = 1, dRGB = 0, opRGB = 0, sA = 1, dA = 0, opA = 0, wm = 15;
                                    ctx.runtime.getObjProp(c0, "blendingEnabled", bl);
                                    ctx.runtime.getObjProp(c0, "sourceRGBBlendFactor", sRGB);
                                    ctx.runtime.getObjProp(c0, "destinationRGBBlendFactor", dRGB);
                                    ctx.runtime.getObjProp(c0, "rgbBlendOperation", opRGB);
                                    ctx.runtime.getObjProp(c0, "sourceAlphaBlendFactor", sA);
                                    ctx.runtime.getObjProp(c0, "destinationAlphaBlendFactor", dA);
                                    ctx.runtime.getObjProp(c0, "alphaBlendOperation", opA);
                                    ctx.runtime.getObjProp(c0, "writeMask", wm);
                                    pdesc.blendEnabled = ((bl & 1ULL) != 0ULL);
                                    pdesc.srcRgb = static_cast<uint32_t>(sRGB);
                                    pdesc.dstRgb = static_cast<uint32_t>(dRGB);
                                    pdesc.opRgb = static_cast<uint32_t>(opRGB);
                                    pdesc.srcA = static_cast<uint32_t>(sA);
                                    pdesc.dstA = static_cast<uint32_t>(dA);
                                    pdesc.opA = static_cast<uint32_t>(opA);
                                    pdesc.writeMask = static_cast<uint32_t>(wm ? wm : 15ULL);
                                }
                            }
                            if (vtxDesc != 0ULL) {
                                uint64_t attrs = 0ULL, lays = 0ULL;
                                ctx.runtime.getObjProp(vtxDesc, "attributes", attrs);
                                ctx.runtime.getObjProp(vtxDesc, "layouts", lays);
                                if (attrs != 0ULL) {
                                    for (uint32_t ai = 0; ai < 16u; ++ai) {
                                        uint64_t ao = 0ULL;
                                        if (ctx.runtime.getObjProp(attrs, "a" + std::to_string(ai), ao) && ao != 0ULL) {
                                            uint64_t afmt = 0, aoff = 0, abuf = 0;
                                            ctx.runtime.getObjProp(ao, "format", afmt);
                                            ctx.runtime.getObjProp(ao, "offset", aoff);
                                            ctx.runtime.getObjProp(ao, "bufferIndex", abuf);
                                            if (afmt != 0ULL) {
                                                pdesc.attrs.push_back({ai, static_cast<uint32_t>(afmt), static_cast<uint32_t>(aoff), static_cast<uint32_t>(abuf)});
                                            }
                                        }
                                    }
                                }
                                if (lays != 0ULL) {
                                    for (uint32_t li = 0; li < 32u; ++li) {
                                        uint64_t lo = 0ULL;
                                        if (ctx.runtime.getObjProp(lays, "l" + std::to_string(li), lo) && lo != 0ULL) {
                                            uint64_t stride = 0, stepFn = 1, stepRate = 0;
                                            ctx.runtime.getObjProp(lo, "stride", stride);
                                            ctx.runtime.getObjProp(lo, "stepFunction", stepFn);
                                            ctx.runtime.getObjProp(lo, "stepRate", stepRate);
                                            if (stride != 0ULL) {
                                                pdesc.layouts.push_back({li, static_cast<uint32_t>(stride), static_cast<uint32_t>(stepFn), static_cast<uint32_t>(stepRate)});
                                            }
                                        }
                                    }
                                }
                            }
                        }
                        if (vLow != 0ULL && fLow != 0ULL && ctx.graphics != nullptr &&
                            !pdesc.vsSpirv.empty() && !pdesc.fsSpirv.empty()) {
                            std::string psoErr;
                            if (ctx.graphics->createPipelineState(pdesc, psoErr)) {
                                vkPsoOk = true;
                                ctx.mtlVkPsoOkCount++;
                                uint64_t primaryStride = 24ULL;
                                for (const auto& lay : pdesc.layouts) {
                                    if (lay.stride > 0u) {
                                        primaryStride = static_cast<uint64_t>(lay.stride);
                                        break;
                                    }
                                }
                                ctx.runtime.setObjProp(pso, "vkPsoOk", 1ULL);
                                ctx.runtime.setObjProp(pso, "vtxStride", primaryStride);
                                vkPsoStatus = "OK";
                            } else {
                                ctx.mtlVkPsoFailCount++;
                                vkPsoStatus = "FAIL(" + psoErr + ")";
                            }
                        } else {
                            vkPsoStatus = "DIAG(vLow=" + std::to_string(vLow) + ",fLow=" + std::to_string(fLow) + ")";
                        }
                        if (ctx.mtlNewPipelineCount <= 12u) {
                            std::ostringstream psoLog;
                            psoLog << "HLE [MTLDevice " << selStr << " vs=" << vName << " fs=" << fName
                                   << " vkPso=" << vkPsoStatus;
                            if (st.x[2] != 0ULL) {
                                uint64_t depthFmt = 0, stencilFmt = 0, rSamples = 0;
                                ctx.runtime.getObjProp(st.x[2], "depthAttachmentPixelFormat", depthFmt);
                                ctx.runtime.getObjProp(st.x[2], "stencilAttachmentPixelFormat", stencilFmt);
                                ctx.runtime.getObjProp(st.x[2], "rasterSampleCount", rSamples);
                                if (rSamples == 0) ctx.runtime.getObjProp(st.x[2], "sampleCount", rSamples);
                                psoLog << " dFmt=" << depthFmt << " sFmt=" << stencilFmt << " sc=" << (rSamples ? rSamples : 1ULL)
                                       << " blend=" << (pdesc.blendEnabled ? 1 : 0)
                                       << " attrs=" << pdesc.attrs.size()
                                       << " lays=" << pdesc.layouts.size();
                                if (!pdesc.attrs.empty()) {
                                    psoLog << " attr=[";
                                    for (size_t ai = 0; ai < pdesc.attrs.size(); ++ai) {
                                        const auto& a = pdesc.attrs[ai];
                                        if (ai > 0u) psoLog << ",";
                                        psoLog << "a" << a.location << "=f" << a.mtlFormat << "@" << a.offset << "/b" << a.bufferIndex;
                                    }
                                    psoLog << "]";
                                }
                                if (!pdesc.layouts.empty()) {
                                    psoLog << " lay=[";
                                    for (size_t li = 0; li < pdesc.layouts.size(); ++li) {
                                        const auto& l = pdesc.layouts[li];
                                        if (li > 0u) psoLog << ",";
                                        psoLog << "l" << l.bufferIndex << "=s" << l.stride;
                                    }
                                    psoLog << "]";
                                }
                            }
                            psoLog << "] -> " << (vkPsoOk ? "MTLRenderPipelineState(REAL)" : "MTLRenderPipelineState(DIAG)");
                            logHle(ctx, psoLog.str());
                        }
                        ctx.cpu.resumeFromShim(pso);
                        return true;
                    }
                }
                if (ctx.mtlNewPipelineCount <= 12u) {
                    logHle(ctx, "HLE [MTLDevice " + selStr +
                           (detail.empty() ? "" : " \"" + detail + "\"") +
                           "]" + libAudit + " -> nil (PSO variant not yet supported)");
                }
            }
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "newFence" || selStr == "newEvent" || selStr == "newSharedEvent") {
            ctx.cpu.resumeFromShim(ctx.runtime.createObjectInstance("NSObject", 0));
            return true;
        }
        if (selStr == "maxThreadsPerThreadgroup") {
            if (inGuestRange(st.x[8], 24, memSize)) {
                const uint64_t t = 256ULL;
                const uint64_t z = 64ULL;
                std::memcpy(mem + st.x[8], &t, 8);
                std::memcpy(mem + st.x[8] + 8, &t, 8);
                std::memcpy(mem + st.x[8] + 16, &z, 8);
            }
            ctx.cpu.resumeFromShim(0);
            return true;
        }
    }

    if (instCls == "MTLCommandQueue") {
        if (selStr == "device") { uint64_t d = 0; ctx.runtime.getObjProp(rx, "device", d); ctx.cpu.resumeFromShim(d); return true; }
        if (selStr == "commandBuffer" || selStr == "commandBufferWithUnretainedReferences" ||
            selStr == "commandBufferWithDescriptor:") {
            const uint64_t cb = ctx.runtime.createObjectInstance("MTLCommandBuffer", 0);
            ctx.runtime.setObjProp(cb, "queue", rx);
            uint64_t d = 0; ctx.runtime.getObjProp(rx, "device", d);
            ctx.runtime.setObjProp(cb, "device", d);
            ctx.cpu.resumeFromShim(cb);
            return true;
        }
        if (selStr == "insertDebugCaptureBoundary") { ctx.cpu.resumeFromShim(0); return true; }
        if (selStr == "setLabel:") { std::string s; readObjcStrOrCFStr(ctx, st.x[2], s); ctx.runtime.setObjStrProp(rx, "label", s); ctx.cpu.resumeFromShim(0); return true; }
        if (selStr == "label") { std::string s; ctx.runtime.getObjStrProp(rx, "label", s); ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(s)); return true; }
    }

    if (instCls == "MTLCommandBuffer") {
        if (selStr == "device") { uint64_t d = 0; ctx.runtime.getObjProp(rx, "device", d); ctx.cpu.resumeFromShim(d); return true; }
        if (selStr == "commandQueue") { uint64_t q = 0; ctx.runtime.getObjProp(rx, "queue", q); ctx.cpu.resumeFromShim(q); return true; }
        if (selStr == "status") { ctx.cpu.resumeFromShim(4); return true; } // MTLCommandBufferStatusCompleted
        if (selStr == "error" || selStr == "errorOptions") { ctx.cpu.resumeFromShim(0); return true; }
        if (selStr == "retainedReferences") { ctx.cpu.resumeFromShim(1ULL); return true; }
        if (selStr == "logs") { ctx.cpu.resumeFromShim(ctx.runtime.createObjectInstance("NSArray", 0)); return true; }
        if (selStr == "kernelStartTime" || selStr == "kernelEndTime" ||
            selStr == "GPUStartTime" || selStr == "GPUEndTime") {
            setDoubleRet(ctx, 0.0);
            return true;
        }
        if (selStr == "setLabel:") { std::string s; readObjcStrOrCFStr(ctx, st.x[2], s); ctx.runtime.setObjStrProp(rx, "label", s); ctx.cpu.resumeFromShim(0); return true; }
        if (selStr == "label") { std::string s; ctx.runtime.getObjStrProp(rx, "label", s); ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(s)); return true; }
        if (selStr == "pushDebugGroup:" || selStr == "popDebugGroup" ||
            selStr == "setErrorOptions:" || selStr == "encodeSignalEvent:value:" ||
            selStr == "encodeWaitForEvent:value:") {
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "presentDrawable:afterMinimumDuration:" || selStr == "presentDrawable:atTime:") {
            const double t = ctx.cpu.getDoubleReg(0);
            std::string vkTag = "no-op; swapchain unavailable";
            if (ctx.graphics != nullptr && ctx.graphics->swapchainState().hasSwapchain && st.x[2] != 0ULL) {
                if (ctx.graphics->hasQueuedDraws() && ctx.mtlVkDrawPresentOkCount < 600u) {
                    uint32_t dOk = 0u, dFail = 0u;
                    std::string perr;
                    std::string pdiag;
                    if (ctx.graphics->presentFrameWithDraws(ctx.mtlClearR, ctx.mtlClearG, ctx.mtlClearB, ctx.mtlClearA, dOk, dFail, perr, &pdiag)) {
                        ctx.mtlVkDrawOkCount += dOk;
                        ctx.mtlVkDrawFailCount += dFail;
                        ctx.mtlVkDrawPresentOkCount++;
                        ctx.mtlVkPresentOkCount++;
                        vkTag = "VkSwapchainKHR REAL DRAWS #" + std::to_string(ctx.mtlVkDrawPresentOkCount) +
                                " (ok=" + std::to_string(dOk) + " fail=" + std::to_string(dFail) + ")";
                        if (!pdiag.empty()) logHle(ctx, pdiag);
                    } else {
                        ctx.mtlVkPresentFailCount++;
                        vkTag = "VkSwapchainKHR drawPresent ERR: " + perr;
                        if (!pdiag.empty()) logHle(ctx, pdiag);
                    }
                } else if (ctx.mtlVkPresentOkCount < 60u) {
                    std::string perr;
                    if (ctx.graphics->presentClearFrame(ctx.mtlClearR, ctx.mtlClearG, ctx.mtlClearB, ctx.mtlClearA, perr)) {
                        ctx.mtlVkPresentOkCount++;
                        vkTag = "VkSwapchainKHR clear presented #" + std::to_string(ctx.mtlVkPresentOkCount);
                    } else {
                        ctx.mtlVkPresentFailCount++;
                        vkTag = "VkSwapchainKHR present ERR: " + perr;
                    }
                } else {
                    vkTag = "VkSwapchainKHR present throttled";
                }
            }
            std::ostringstream mn;
            mn << "HLE [MTLCommandBuffer " << selStr << " " << std::fixed << std::setprecision(4)
               << t << "s] (" << vkTag << ")";
            logHle(ctx, mn.str());
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "presentDrawable:") {
            std::string vkTag = "no-op; swapchain unavailable";
            if (ctx.graphics != nullptr && ctx.graphics->swapchainState().hasSwapchain && st.x[2] != 0ULL) {
                if (ctx.graphics->hasQueuedDraws() && ctx.mtlVkDrawPresentOkCount < 600u) {
                    uint32_t dOk = 0u, dFail = 0u;
                    std::string perr;
                    std::string pdiag;
                    if (ctx.graphics->presentFrameWithDraws(ctx.mtlClearR, ctx.mtlClearG, ctx.mtlClearB, ctx.mtlClearA, dOk, dFail, perr, &pdiag)) {
                        ctx.mtlVkDrawOkCount += dOk;
                        ctx.mtlVkDrawFailCount += dFail;
                        ctx.mtlVkDrawPresentOkCount++;
                        ctx.mtlVkPresentOkCount++;
                        vkTag = "VkSwapchainKHR REAL DRAWS #" + std::to_string(ctx.mtlVkDrawPresentOkCount) +
                                " (ok=" + std::to_string(dOk) + " fail=" + std::to_string(dFail) + ")";
                        if (!pdiag.empty()) logHle(ctx, pdiag);
                    } else {
                        ctx.mtlVkPresentFailCount++;
                        vkTag = "VkSwapchainKHR drawPresent ERR: " + perr;
                        if (!pdiag.empty()) logHle(ctx, pdiag);
                    }
                } else if (ctx.mtlVkPresentOkCount < 60u) {
                    std::string perr;
                    if (ctx.graphics->presentClearFrame(ctx.mtlClearR, ctx.mtlClearG, ctx.mtlClearB, ctx.mtlClearA, perr)) {
                        ctx.mtlVkPresentOkCount++;
                        vkTag = "VkSwapchainKHR clear presented #" + std::to_string(ctx.mtlVkPresentOkCount);
                    } else {
                        ctx.mtlVkPresentFailCount++;
                        vkTag = "VkSwapchainKHR present ERR: " + perr;
                    }
                } else {
                    vkTag = "VkSwapchainKHR present throttled";
                }
            }
            logHle(ctx, "HLE [MTLCommandBuffer presentDrawable:] (" + vkTag + ")");
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "addCompletedHandler:" || selStr == "addScheduledHandler:") {
            const uint64_t blk = st.x[2];
            const bool isComp = (selStr == "addCompletedHandler:");
            bool queued = false;
            if (blk != 0 && inGuestRange(blk, 32ULL, memSize)) {
                uint32_t blkFlags = 0;
                uint64_t invokePtr = 0;
                uint64_t descPtr = 0;
                std::memcpy(&blkFlags, mem + blk + 8ULL, 4);
                std::memcpy(&invokePtr, mem + blk + 16ULL, 8);
                std::memcpy(&descPtr, mem + blk + 24ULL, 8);
                if (invokePtr >= 0x1000ULL && (invokePtr & 3ULL) == 0ULL &&
                    (invokePtr & (1ULL << 63)) == 0ULL && inGuestRange(invokePtr, 4ULL, memSize)) {
                    uint64_t storedBlk = blk;
                    const bool isGlobal = (blkFlags & (1U << 28)) != 0U;
                    if (!isGlobal && descPtr != 0 && inGuestRange(descPtr, 16ULL, memSize)) {
                        uint64_t blkSize = 0;
                        std::memcpy(&blkSize, mem + descPtr + 8ULL, 8);
                        if (blkSize >= 32ULL && blkSize <= 4096ULL && inGuestRange(blk, blkSize, memSize)) {
                            const uint64_t heapBlk = allocGuestHeap(ctx, blkSize, false);
                            if (heapBlk != 0 && inGuestRange(heapBlk, blkSize, memSize)) {
                                std::memcpy(mem + heapBlk, mem + blk, static_cast<size_t>(blkSize));
                                storedBlk = heapBlk;
                            }
                        }
                    }
                    if (ctx.mtlPendingHandlers.size() >= 64u) {
                        ctx.mtlPendingHandlers.erase(ctx.mtlPendingHandlers.begin());
                        ctx.mtlHandlersDropped++;
                    }
                    PendingMtlHandler ph;
                    ph.cmdBuf = rx;
                    ph.blockPtr = storedBlk;
                    ph.invokePtr = invokePtr;
                    ph.ownerTid = ctx.currentMachThreadId;
                    ph.isCompleted = isComp;
                    ctx.mtlPendingHandlers.push_back(ph);
                    queued = true;
                }
            }
            logHle(ctx, "HLE [MTLCommandBuffer " + selStr + "] (" +
                   (queued ? "queued for real dispatch on commit" : "no valid guest block") + ")");
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "commit" || selStr == "waitUntilCompleted" || selStr == "waitUntilScheduled" ||
            selStr == "enqueue") {
            logHle(ctx, "HLE [MTLCommandBuffer " + selStr + "] (live Vulkan commit when draws queued)");
            if (selStr != "enqueue") {
                std::vector<PendingMtlHandler> scheduledList;
                std::vector<PendingMtlHandler> completedList;
                std::vector<PendingMtlHandler> keepList;
                keepList.reserve(ctx.mtlPendingHandlers.size());
                for (const auto& ph : ctx.mtlPendingHandlers) {
                    if (ph.cmdBuf == rx && ph.ownerTid == ctx.currentMachThreadId) {
                        if (ph.isCompleted) completedList.push_back(ph);
                        else scheduledList.push_back(ph);
                    } else {
                        keepList.push_back(ph);
                    }
                }
                ctx.mtlPendingHandlers.swap(keepList);
                if (!scheduledList.empty() || !completedList.empty()) {
                    size_t sentinelDepth = 0;
                    for (uint64_t r : ctx.callReturnStack) {
                        if (r == kMtlHandlerChainSentinel) sentinelDepth++;
                    }
                    for (const auto& ph : scheduledList) ctx.mtlReadyHandlers.push_back(ph);
                    for (const auto& ph : completedList) ctx.mtlReadyHandlers.push_back(ph);
                    if (sentinelDepth < 2u && ctx.callReturnStack.size() < 20u) {
                        size_t pickIdx = ctx.mtlReadyHandlers.size();
                        for (size_t hi = 0; hi < ctx.mtlReadyHandlers.size(); ++hi) {
                            if (ctx.mtlReadyHandlers[hi].ownerTid == ctx.currentMachThreadId) {
                                pickIdx = hi;
                                break;
                            }
                        }
                        if (pickIdx < ctx.mtlReadyHandlers.size()) {
                            const PendingMtlHandler first = ctx.mtlReadyHandlers[pickIdx];
                            ctx.mtlReadyHandlers.erase(ctx.mtlReadyHandlers.begin() + static_cast<long>(pickIdx));
                            ctx.callReturnStack.push_back(st.x[30]);
                            ctx.callReturnStack.push_back(kMtlHandlerChainSentinel);
                            ctx.mtlHandlersInvoked++;
                            if (ctx.mtlHandlersInvoked <= 8u) {
                                std::ostringstream hs;
                                hs << "HLE [MTLCommandBuffer " << selStr << "] -> invoking "
                                   << (first.isCompleted ? "completed" : "scheduled")
                                   << " handler @ 0x" << std::hex << first.invokePtr
                                   << " blk=0x" << first.blockPtr;
                                logHle(ctx, hs.str());
                            }
                            ctx.cpu.enterMethod(first.invokePtr, first.blockPtr, first.cmdBuf, 0, 0);
                            return true;
                        }
                    }
                }
            }
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "renderCommandEncoderWithDescriptor:" ||
            selStr == "parallelRenderCommandEncoderWithDescriptor:" ||
            selStr == "blitCommandEncoder" || selStr == "blitCommandEncoderWithDescriptor:" ||
            selStr == "computeCommandEncoder" || selStr == "computeCommandEncoderWithDispatchType:" ||
            selStr == "computeCommandEncoderWithDescriptor:") {
            ctx.mtlRenderEncoderCount++;
            uint64_t dev = 0ULL;
            ctx.runtime.getObjProp(rx, "device", dev);
            const char* encClass = (selStr.find("blit") != std::string::npos) ? "MTLBlitCommandEncoder"
                                 : (selStr.find("compute") != std::string::npos) ? "MTLComputeCommandEncoder"
                                 : "MTLRenderCommandEncoder";
            const uint64_t enc = ctx.runtime.createObjectInstance(encClass, 0);
            ctx.runtime.setObjProp(enc, "device", dev);
            ctx.runtime.setObjProp(enc, "commandBuffer", rx);
            ctx.runtime.setObjProp(enc, "diagBacked", 1ULL);
            if (ctx.mtlRenderEncoderCount <= 12u) {
                logHle(ctx, std::string("HLE [MTLCommandBuffer ") + selStr +
                       "] -> " + encClass + "(live Vulkan UI/2D pipeline; 3D shaders pending)");
            }
            if (selStr == "renderCommandEncoderWithDescriptor:" && st.x[2] != 0ULL) {
                uint64_t cArr = 0ULL;
                if (ctx.runtime.getObjProp(st.x[2], "colorAttachments", cArr) && cArr != 0ULL) {
                    uint64_t c0 = 0ULL;
                    if (ctx.runtime.getObjProp(cArr, "c0", c0) && c0 != 0ULL) {
                        uint64_t la = 0;
                        ctx.runtime.getObjProp(c0, "loadAction", la);
                        uint64_t rBits = 0, gBits = 0, bBits = 0, aBits = 0;
                        double cr = 0, cg = 0, cb = 0, ca = 1;
                        if (ctx.runtime.getObjProp(c0, "clearR", rBits)) std::memcpy(&cr, &rBits, 8);
                        if (ctx.runtime.getObjProp(c0, "clearG", gBits)) std::memcpy(&cg, &gBits, 8);
                        if (ctx.runtime.getObjProp(c0, "clearB", bBits)) std::memcpy(&cb, &bBits, 8);
                        if (ctx.runtime.getObjProp(c0, "clearA", aBits)) std::memcpy(&ca, &aBits, 8);
                        if (la == 2ULL) {
                            ctx.mtlHasClearColor = true;
                            ctx.mtlClearR = static_cast<float>(cr);
                            ctx.mtlClearG = static_cast<float>(cg);
                            ctx.mtlClearB = static_cast<float>(cb);
                            ctx.mtlClearA = static_cast<float>(ca > 0.0 ? ca : 1.0);
                        }
                    }
                }
                if (ctx.mtlPassDescLogCount < 4u) {
                    ctx.mtlPassDescLogCount++;
                    std::ostringstream rp;
                    rp << "HLE [RPass#" << ctx.mtlPassDescLogCount;
                    if (cArr != 0ULL) {
                        uint64_t c0 = 0ULL;
                        if (ctx.runtime.getObjProp(cArr, "c0", c0) && c0 != 0ULL) {
                            uint64_t tex = 0, la = 0, sa = 0, tw = 0, th = 0, tf = 0;
                            ctx.runtime.getObjProp(c0, "texture", tex);
                            ctx.runtime.getObjProp(c0, "loadAction", la);
                            ctx.runtime.getObjProp(c0, "storeAction", sa);
                            if (tex != 0ULL) {
                                ctx.runtime.getObjProp(tex, "width", tw);
                                ctx.runtime.getObjProp(tex, "height", th);
                                ctx.runtime.getObjProp(tex, "pixelFormat", tf);
                            }
                            rp << " c0(" << tw << "x" << th << ",fmt=" << tf
                               << ",load=" << la << ",store=" << sa
                               << ",clear=" << ctx.mtlClearR << "," << ctx.mtlClearG << "," << ctx.mtlClearB << "," << ctx.mtlClearA << ")";
                        }
                    }
                    rp << "]";
                    logHle(ctx, rp.str());
                }
            }
            ctx.cpu.resumeFromShim(enc);
            return true;
        }
    }

    if (instCls == "MTLLibrary") {
        if (selStr == "device") { uint64_t d = 0; ctx.runtime.getObjProp(rx, "device", d); ctx.cpu.resumeFromShim(d); return true; }
        if (selStr == "label") { std::string s; ctx.runtime.getObjStrProp(rx, "label", s); ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(s)); return true; }
        if (selStr == "setLabel:") { std::string s; readObjcStrOrCFStr(ctx, st.x[2], s); ctx.runtime.setObjStrProp(rx, "label", s); ctx.cpu.resumeFromShim(0); return true; }
        if (selStr == "functionNames") {
            const uint64_t arr = ctx.runtime.createObjectInstance("NSArray", 0);
            std::string en;
            ctx.runtime.getObjStrProp(rx, "entryName", en);
            if (!en.empty()) {
                ctx.runtime.setObjProp(arr, "count", 1ULL);
                ctx.runtime.setObjProp(arr, "e0", ctx.runtime.createStringObject(en));
            }
            ctx.cpu.resumeFromShim(arr);
            return true;
        }
        if (selStr == "newFunctionWithName:" || selStr == "newFunctionWithName:constantValues:error:") {
            std::string reqName;
            readObjcStrOrCFStr(ctx, st.x[2], reqName);
            if (reqName.empty()) ctx.runtime.getObjStrProp(rx, "entryName", reqName);
            if (selStr == "newFunctionWithName:constantValues:error:" && st.x[4] != 0ULL && inGuestRange(st.x[4], 8ULL, memSize)) {
                const uint64_t zeroErr = 0ULL;
                std::memcpy(mem + st.x[4], &zeroErr, 8);
            }
            const std::string cacheKey = "fn_" + reqName;
            uint64_t fnObj = 0ULL;
            if (!ctx.runtime.getObjProp(rx, cacheKey, fnObj) || fnObj == 0ULL) {
                fnObj = ctx.runtime.createObjectInstance("MTLFunction", 0);
                uint64_t dev = 0ULL;
                ctx.runtime.getObjProp(rx, "device", dev);
                std::string stage;
                ctx.runtime.getObjStrProp(rx, "stage", stage);
                const uint64_t fnType = (stage == "vertex") ? 1ULL : (stage == "fragment") ? 2ULL : (stage == "kernel") ? 3ULL : 0ULL;
                ctx.runtime.setObjProp(fnObj, "device", dev);
                ctx.runtime.setObjProp(fnObj, "library", rx);
                ctx.runtime.setObjProp(fnObj, "functionType", fnType);
                ctx.runtime.setObjProp(fnObj, "diagBacked", 1ULL);
                ctx.runtime.setObjStrProp(fnObj, "name", reqName);
                ctx.runtime.setObjProp(rx, cacheKey, fnObj);
                ctx.mtlNewFunctionCount++;
                if (ctx.mtlNewFunctionCount <= 12u) {
                    logHle(ctx, "HLE [MTLLibrary " + selStr + " \"" + reqName +
                           "\" stage=" + stage + "] -> MTLFunction(DIAG)");
                }
            }
            ctx.cpu.resumeFromShim(fnObj);
            return true;
        }
        ctx.cpu.resumeFromShim(0);
        return true;
    }

    if (instCls == "MTLFunction") {
        if (selStr == "name") { std::string s; ctx.runtime.getObjStrProp(rx, "name", s); ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(s)); return true; }
        if (selStr == "functionType") { uint64_t t = 0; ctx.runtime.getObjProp(rx, "functionType", t); ctx.cpu.resumeFromShim(t); return true; }
        if (selStr == "device") { uint64_t d = 0; ctx.runtime.getObjProp(rx, "device", d); ctx.cpu.resumeFromShim(d); return true; }
        if (selStr == "label") { std::string s; ctx.runtime.getObjStrProp(rx, "label", s); ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(s)); return true; }
        if (selStr == "setLabel:") { std::string s; readObjcStrOrCFStr(ctx, st.x[2], s); ctx.runtime.setObjStrProp(rx, "label", s); ctx.cpu.resumeFromShim(0); return true; }
        if (selStr == "vertexAttributes" || selStr == "stageInputAttributes") {
            ctx.cpu.resumeFromShim(ctx.runtime.createObjectInstance("NSArray", 0)); return true;
        }
        if (selStr == "functionConstantsDictionary") {
            ctx.cpu.resumeFromShim(ctx.runtime.createObjectInstance("NSDictionary", 0)); return true;
        }
        ctx.cpu.resumeFromShim(0);
        return true;
    }

    if (instCls == "MTLRenderPipelineState" || instCls == "MTLComputePipelineState") {
        if (selStr == "device") { uint64_t d = 0; ctx.runtime.getObjProp(rx, "device", d); ctx.cpu.resumeFromShim(d); return true; }
        if (selStr == "label") { std::string s; ctx.runtime.getObjStrProp(rx, "label", s); ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(s)); return true; }
        if (selStr == "setLabel:") { std::string s; readObjcStrOrCFStr(ctx, st.x[2], s); ctx.runtime.setObjStrProp(rx, "label", s); ctx.cpu.resumeFromShim(0); return true; }
        if (selStr == "maxTotalThreadsPerThreadgroup") { ctx.cpu.resumeFromShim(256ULL); return true; }
        if (selStr == "threadExecutionWidth") { ctx.cpu.resumeFromShim(32ULL); return true; }
        ctx.cpu.resumeFromShim(0);
        return true;
    }

    if (instCls == "MTLRenderCommandEncoder" || instCls == "MTLParallelRenderCommandEncoder") {
        if (selStr == "device") { uint64_t d = 0; ctx.runtime.getObjProp(rx, "device", d); ctx.cpu.resumeFromShim(d); return true; }
        if (selStr == "setRenderPipelineState:") {
            ctx.runtime.setObjProp(rx, "pso", st.x[2]);
            if (ctx.mtlDrawLogCount < 24u && st.x[2] != 0ULL) {
                uint64_t vFn = 0ULL, fFn = 0ULL;
                ctx.runtime.getObjProp(st.x[2], "vertexFunction", vFn);
                ctx.runtime.getObjProp(st.x[2], "fragmentFunction", fFn);
                std::string vn = "?", fn = "?";
                if (vFn != 0ULL) ctx.runtime.getObjStrProp(vFn, "name", vn);
                if (fFn != 0ULL) ctx.runtime.getObjStrProp(fFn, "name", fn);
                ctx.mtlDrawLogCount++;
                logHle(ctx, "HLE [REnc setPSO vs=" + vn + " fs=" + fn + "]");
            }
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "setVertexBuffer:offset:atIndex:" || selStr == "setVertexBuffers:offsets:withRange:") {
            ctx.mtlBindVtxBufCount++;
            if (selStr == "setVertexBuffer:offset:atIndex:") {
                const uint64_t bIdx = st.x[4] & 31ULL;
                uint64_t bPtr = 0ULL, bLen = 0ULL;
                if (st.x[2] != 0ULL) {
                    ctx.runtime.getObjProp(st.x[2], "ptr", bPtr);
                    ctx.runtime.getObjProp(st.x[2], "len", bLen);
                }
                const std::string pfx = "vb" + std::to_string(bIdx);
                ctx.runtime.setObjProp(rx, pfx + "_ptr", bPtr);
                ctx.runtime.setObjProp(rx, pfx + "_off", st.x[3]);
                ctx.runtime.setObjProp(rx, pfx + "_len", bLen);
                if (ctx.mtlDrawLogCount < 24u) {
                    ctx.mtlDrawLogCount++;
                    std::ostringstream bs;
                    bs << "HLE [REnc setVtxBuf idx=" << bIdx << " off=" << st.x[3]
                       << " len=" << bLen << " ptr=0x" << std::hex << bPtr << "]";
                    logHle(ctx, bs.str());
                }
            }
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "setVertexBufferOffset:atIndex:") {
            ctx.mtlBindBufOffCount++;
            const uint64_t bIdx = st.x[3] & 31ULL;
            ctx.runtime.setObjProp(rx, "vb" + std::to_string(bIdx) + "_off", st.x[2]);
            if (ctx.mtlBindBufOffCount <= 12u) {
                logHle(ctx, "HLE [REnc setVtxBufOff idx=" + std::to_string(bIdx) +
                       " off=" + std::to_string(st.x[2]) + "]");
            }
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "setVertexBytes:length:atIndex:") {
            ctx.mtlBindVtxBufCount++;
            if (ctx.mtlDrawLogCount < 24u) {
                ctx.mtlDrawLogCount++;
                logHle(ctx, "HLE [REnc setVtxBytes idx=" + std::to_string(st.x[4]) +
                       " len=" + std::to_string(st.x[3]) + "]");
            }
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "setFragmentBuffer:offset:atIndex:") {
            ctx.mtlBindFragBufCount++;
            const uint64_t bIdx = st.x[4] & 31ULL;
            uint64_t bPtr = 0ULL, bLen = 0ULL;
            if (st.x[2] != 0ULL) {
                ctx.runtime.getObjProp(st.x[2], "ptr", bPtr);
                ctx.runtime.getObjProp(st.x[2], "len", bLen);
            }
            const std::string pfx = "fb" + std::to_string(bIdx);
            ctx.runtime.setObjProp(rx, pfx + "_ptr", bPtr);
            ctx.runtime.setObjProp(rx, pfx + "_off", st.x[3]);
            ctx.runtime.setObjProp(rx, pfx + "_len", bLen);
            if (ctx.mtlDrawLogCount < 24u) {
                ctx.mtlDrawLogCount++;
                logHle(ctx, "HLE [REnc setFragBuf idx=" + std::to_string(bIdx) +
                       " off=" + std::to_string(st.x[3]) + " len=" + std::to_string(bLen) + "]");
            }
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "setFragmentBufferOffset:atIndex:") {
            ctx.mtlBindBufOffCount++;
            const uint64_t bIdx = st.x[3] & 31ULL;
            ctx.runtime.setObjProp(rx, "fb" + std::to_string(bIdx) + "_off", st.x[2]);
            if (ctx.mtlBindBufOffCount <= 12u) {
                logHle(ctx, "HLE [REnc setFragBufOff idx=" + std::to_string(bIdx) +
                       " off=" + std::to_string(st.x[2]) + "]");
            }
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "setFragmentBytes:length:atIndex:") {
            ctx.mtlBindFragBufCount++;
            if (ctx.mtlDrawLogCount < 24u) {
                ctx.mtlDrawLogCount++;
                logHle(ctx, "HLE [REnc setFragBytes idx=" + std::to_string(st.x[4]) +
                       " len=" + std::to_string(st.x[3]) + "]");
            }
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "setFragmentTexture:atIndex:") {
            ctx.mtlBindFragTexCount++;
            const uint64_t tIdx = st.x[3] & 15ULL;
            ctx.runtime.setObjProp(rx, "ft" + std::to_string(tIdx), st.x[2]);
            if (tIdx == 0ULL) ctx.mtlActiveTex0 = st.x[2];
            else if (tIdx == 1ULL) ctx.mtlActiveTex1 = st.x[2];
            if (ctx.mtlDrawLogCount < 24u) {
                uint64_t tw = 0ULL, th = 0ULL, tf = 0ULL;
                if (st.x[2] != 0ULL) {
                    ctx.runtime.getObjProp(st.x[2], "width", tw);
                    ctx.runtime.getObjProp(st.x[2], "height", th);
                    ctx.runtime.getObjProp(st.x[2], "pixelFormat", tf);
                }
                ctx.mtlDrawLogCount++;
                logHle(ctx, "HLE [REnc setFragTex idx=" + std::to_string(st.x[3]) +
                       " " + std::to_string(tw) + "x" + std::to_string(th) +
                       " fmt=" + std::to_string(tf) + "]");
            }
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "setFragmentSamplerState:atIndex:") {
            ctx.mtlBindSampCount++;
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "setViewport:" && st.x[2] != 0ULL && inGuestRange(st.x[2], 48ULL, memSize)) {
            double ox = 0.0, oy = 0.0, w = 0.0, h = 0.0;
            std::memcpy(&ox, mem + st.x[2], 8);
            std::memcpy(&oy, mem + st.x[2] + 8u, 8);
            std::memcpy(&w, mem + st.x[2] + 16u, 8);
            std::memcpy(&h, mem + st.x[2] + 24u, 8);
            ctx.mtlLastHasViewport = true;
            ctx.mtlLastVpX = static_cast<float>(ox);
            ctx.mtlLastVpY = static_cast<float>(oy);
            ctx.mtlLastVpW = static_cast<float>(w);
            ctx.mtlLastVpH = static_cast<float>(h);
            if (ctx.mtlDrawLogCount < 24u) {
                ctx.mtlDrawLogCount++;
                std::ostringstream vs;
                vs << "HLE [REnc setViewport " << ox << "," << oy << " " << w << "x" << h << "]";
                logHle(ctx, vs.str());
            }
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "setScissorRect:" && st.x[2] != 0ULL && inGuestRange(st.x[2], 32ULL, memSize)) {
            if (ctx.mtlDrawLogCount < 24u) {
                uint64_t sx = 0ULL, sy = 0ULL, sw = 0ULL, sh = 0ULL;
                std::memcpy(&sx, mem + st.x[2], 8);
                std::memcpy(&sy, mem + st.x[2] + 8u, 8);
                std::memcpy(&sw, mem + st.x[2] + 16u, 8);
                std::memcpy(&sh, mem + st.x[2] + 24u, 8);
                ctx.mtlDrawLogCount++;
                logHle(ctx, "HLE [REnc setScissor " + std::to_string(sx) + "," + std::to_string(sy) +
                       " " + std::to_string(sw) + "x" + std::to_string(sh) + "]");
            }
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr.rfind("drawIndexedPrimitives:", 0) == 0) {
            ctx.mtlDrawCallCount++;
            ctx.mtlDrawIndexedCount++;
            const uint64_t prim = st.x[2];
            const uint64_t idxCount = st.x[3];
            const uint64_t idxType = st.x[4];
            const uint64_t idxBuf = st.x[5];
            const uint64_t idxOff = st.x[6];
            ctx.mtlTotalPrimsOrIndices += idxCount;
            if (ctx.mtlDrawIndexedCount <= 20u) {
                uint64_t bLen = 0ULL;
                if (idxBuf != 0ULL) ctx.runtime.getObjProp(idxBuf, "len", bLen);
                logHle(ctx, "HLE [REnc drawIndexed prim=" + std::to_string(prim) +
                       " count=" + std::to_string(idxCount) +
                       " type=" + std::to_string(idxType) +
                       " ibLen=" + std::to_string(bLen) +
                       " ibOff=" + std::to_string(idxOff) +
                       "] (pending indexed Vulkan draw)");
            }
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr.rfind("drawPrimitives:", 0) == 0) {
            ctx.mtlDrawCallCount++;
            const uint64_t prim = st.x[2];
            const uint64_t vStart = st.x[3];
            const uint64_t vCount = st.x[4];
            ctx.mtlTotalPrimsOrIndices += vCount;
            uint64_t pso = 0ULL, psoOk = 0ULL;
            ctx.runtime.getObjProp(rx, "pso", pso);
            if (pso != 0ULL) ctx.runtime.getObjProp(pso, "vkPsoOk", psoOk);

            auto copyGuestBuf = [&](const char* kind, uint32_t slot, size_t maxBytes, std::vector<uint8_t>& out) {
                const std::string pfx = std::string(kind) + std::to_string(slot);
                uint64_t bp = 0ULL, bo = 0ULL, bl = 0ULL;
                ctx.runtime.getObjProp(rx, pfx + "_ptr", bp);
                ctx.runtime.getObjProp(rx, pfx + "_off", bo);
                ctx.runtime.getObjProp(rx, pfx + "_len", bl);
                if (bp == 0ULL || bo >= bl) return;
                const uint64_t addr = bp + bo;
                const size_t avail = static_cast<size_t>(std::min<uint64_t>(bl - bo, maxBytes));
                if (avail == 0u || !inGuestRange(addr, avail, memSize)) return;
                out.assign(mem + addr, mem + addr + avail);
            };

            bool queued = false;
            std::string skipReason;
            uint64_t vtxStrideDbg = 24ULL;
            if (pso != 0ULL) ctx.runtime.getObjProp(pso, "vtxStride", vtxStrideDbg);
            if (vtxStrideDbg == 0ULL) vtxStrideDbg = 24ULL;

            const bool isTriList = (prim == 3ULL);
            const bool isTriStrip = (prim == 4ULL);
            if (psoOk == 0ULL || ctx.graphics == nullptr) {
                ctx.mtlDrawSkipNoPsoCount++;
                skipReason = "no-pso";
            } else if (!isTriList && !isTriStrip) {
                ctx.mtlDrawSkipPrimCount++;
                ctx.mtlDrawSkipPrimHist[prim < 5ULL ? prim : 5ULL]++;
                skipReason = "prim=" + std::to_string(prim);
            } else if (vCount == 0ULL || vCount > 65536ULL || (isTriStrip && (vCount < 3ULL || vCount > 21845ULL))) {
                ctx.mtlDrawSkipCountRangeCount++;
                skipReason = "cnt=" + std::to_string(vCount);
            } else {
                MtlDrawPacket pkt{};
                pkt.psoHandle = pso;
                pkt.primType = 3u; // normalized to VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST
                pkt.vertexStart = static_cast<uint32_t>(vStart);
                pkt.vertexCount = static_cast<uint32_t>(vCount);
                const uint64_t vtxStride = vtxStrideDbg;
                uint64_t vbPtr = 0ULL, vbOff = 0ULL, vbLen = 0ULL;
                ctx.runtime.getObjProp(rx, "vb20_ptr", vbPtr);
                ctx.runtime.getObjProp(rx, "vb20_off", vbOff);
                ctx.runtime.getObjProp(rx, "vb20_len", vbLen);
                if (vbPtr != 0ULL && vbOff < vbLen) {
                    const uint64_t avail = vbLen - vbOff;
                    const uint64_t needStart = vStart * vtxStride;
                    const uint64_t needBytes = vCount * vtxStride;
                    if (needStart < avail && needBytes > 0ULL && needBytes <= avail - needStart) {
                        const uint64_t addr = vbPtr + vbOff + needStart;
                        if (isTriList) {
                            const size_t copyBytes = static_cast<size_t>(
                                std::min<uint64_t>(needBytes, 512u * 1024u));
                            if (copyBytes > 0u && inGuestRange(addr, copyBytes, memSize)) {
                                pkt.vb20.assign(mem + addr, mem + addr + copyBytes);
                                pkt.vertexStart = 0u;
                            }
                        } else {
                            const uint64_t triCount = vCount - 2ULL;
                            const uint64_t outVerts = triCount * 3ULL;
                            const uint64_t outBytes = outVerts * vtxStride;
                            if (outBytes > 0ULL && outBytes <= 512u * 1024u && inGuestRange(addr, needBytes, memSize)) {
                                pkt.vb20.resize(static_cast<size_t>(outBytes));
                                uint8_t* dst = pkt.vb20.data();
                                const uint8_t* src = mem + addr;
                                const size_t ssz = static_cast<size_t>(vtxStride);
                                for (uint64_t ti = 0ULL; ti < triCount; ++ti) {
                                    const uint64_t i0 = (ti & 1ULL) == 0ULL ? ti : (ti + 1ULL);
                                    const uint64_t i1 = (ti & 1ULL) == 0ULL ? (ti + 1ULL) : ti;
                                    const uint64_t i2 = ti + 2ULL;
                                    std::memcpy(dst + (ti * 3ULL + 0ULL) * ssz, src + i0 * ssz, ssz);
                                    std::memcpy(dst + (ti * 3ULL + 1ULL) * ssz, src + i1 * ssz, ssz);
                                    std::memcpy(dst + (ti * 3ULL + 2ULL) * ssz, src + i2 * ssz, ssz);
                                }
                                pkt.vertexStart = 0u;
                                pkt.vertexCount = static_cast<uint32_t>(outVerts);
                                ctx.mtlDrawStripExpandedCount++;
                            } else {
                                ctx.mtlDrawSkipPrimCount++;
                                ctx.mtlDrawSkipPrimHist[4]++;
                                skipReason = "strip-oob";
                            }
                        }
                    }
                }
                copyGuestBuf("vb", 10u, 256u, pkt.vb10);
                copyGuestBuf("vb", 11u, 256u, pkt.vb11);
                copyGuestBuf("vb", 12u, 256u, pkt.vb12);
                copyGuestBuf("vb", 13u, 256u, pkt.vb13);
                copyGuestBuf("fb", 12u, 256u, pkt.fb12);
                uint64_t ft0 = 0ULL, ft1 = 0ULL;
                ctx.runtime.getObjProp(rx, "ft0", ft0);
                ctx.runtime.getObjProp(rx, "ft1", ft1);
                pkt.tex0Handle = (ft0 != 0ULL) ? ft0 : ctx.mtlActiveTex0;
                pkt.tex1Handle = (ft1 != 0ULL) ? ft1 : ctx.mtlActiveTex1;
                pkt.hasViewport = ctx.mtlLastHasViewport;
                pkt.vpX = ctx.mtlLastVpX;
                pkt.vpY = ctx.mtlLastVpY;
                pkt.vpW = ctx.mtlLastVpW;
                pkt.vpH = ctx.mtlLastVpH;
                if (ctx.mtlDrawableW > 1.0f && ctx.mtlDrawableH > 1.0f) {
                    pkt.logicalW = ctx.mtlDrawableW;
                    pkt.logicalH = ctx.mtlDrawableH;
                } else {
                    const float dispW = static_cast<float>(ctx.runtime.displayWidthPt() * ctx.runtime.displayScale());
                    const float dispH = static_cast<float>(ctx.runtime.displayHeightPt() * ctx.runtime.displayScale());
                    if (dispW > 1.0f && dispH > 1.0f) {
                        pkt.logicalW = dispW;
                        pkt.logicalH = dispH;
                    } else if (ctx.cachedDrawableTexHandle != 0ULL) {
                        uint64_t dw = 0ULL, dh = 0ULL;
                        ctx.runtime.getObjProp(ctx.cachedDrawableTexHandle, "width", dw);
                        ctx.runtime.getObjProp(ctx.cachedDrawableTexHandle, "height", dh);
                        if (dw > 0ULL && dh > 0ULL) {
                            pkt.logicalW = static_cast<float>(dw);
                            pkt.logicalH = static_cast<float>(dh);
                        }
                    }
                }
                if (!pkt.vb20.empty()) {
                    ctx.graphics->queueDrawCall(std::move(pkt));
                    queued = true;
                } else if (skipReason.empty()) {
                    ctx.mtlDrawSkipNoVboCount++;
                    skipReason = "no-vbo";
                }
            }

            if (ctx.mtlDrawCallCount <= 20u || (!queued && ctx.mtlDrawSkipPrimCount <= 8u && !isTriList && !isTriStrip)) {
                logHle(ctx, "HLE [REnc drawPrimitives prim=" + std::to_string(prim) +
                       " start=" + std::to_string(vStart) +
                       " count=" + std::to_string(vCount) +
                       " stride=" + std::to_string(vtxStrideDbg) +
                       "] -> " + (queued ? (isTriStrip ? "QUEUED_VK_STRIP" : "QUEUED_VK_DRAW") : ("SKIP(" + skipReason + ")")));
            }
            if (ctx.mtlDrawPeekCount < 3u) {
                ctx.mtlDrawPeekCount++;
                auto peekBufAt = [&](const char* kind, uint32_t slot, uint32_t extraOff, uint32_t numFloats) {
                    const std::string pfx = std::string(kind) + std::to_string(slot);
                    uint64_t bp = 0ULL, bo = 0ULL, bl = 0ULL;
                    ctx.runtime.getObjProp(rx, pfx + "_ptr", bp);
                    ctx.runtime.getObjProp(rx, pfx + "_off", bo);
                    ctx.runtime.getObjProp(rx, pfx + "_len", bl);
                    if (bp == 0ULL || bo + extraOff >= bl) return;
                    const uint64_t addr = bp + bo + extraOff;
                    const size_t bytes = static_cast<size_t>(numFloats) * 4u;
                    if (!inGuestRange(addr, bytes, memSize)) return;
                    std::ostringstream pk;
                    pk << "HLE [Draw#" << ctx.mtlDrawPeekCount << " " << pfx << "+" << extraOff << " f=";
                    for (uint32_t fi = 0; fi < numFloats; ++fi) {
                        float fv = 0.0f;
                        std::memcpy(&fv, mem + addr + fi * 4u, 4);
                        if (fi > 0u) pk << ",";
                        pk << fv;
                    }
                    pk << "]";
                    logHle(ctx, pk.str());
                };
                peekBufAt("vb", 10u, 128u, 12u); // matrix index + UV scale/off
            }
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        ctx.cpu.resumeFromShim(0);
        return true;
    }

    if (instCls == "MTLBlitCommandEncoder") {
        if (selStr.rfind("copyFrom", 0) == 0 || selStr.rfind("fillBuffer", 0) == 0 ||
            selStr == "generateMipmapsForTexture:") {
            ctx.mtlBlitCopyCount++;
            if (ctx.mtlBlitCopyCount <= 8u) {
                logHle(ctx, "HLE [Blit " + selStr + "] (DIAG X-ray)");
            }
        }
        ctx.cpu.resumeFromShim(0);
        return true;
    }

    if (instCls == "MTLComputeCommandEncoder") {
        ctx.cpu.resumeFromShim(0);
        return true;
    }

    if (instCls == "MTLBuffer") {
        if (selStr == "contents") { uint64_t p = 0; ctx.runtime.getObjProp(rx, "ptr", p); ctx.cpu.resumeFromShim(p); return true; }
        if (selStr == "length" || selStr == "allocatedSize") { uint64_t l = 0; ctx.runtime.getObjProp(rx, "len", l); ctx.cpu.resumeFromShim(l); return true; }
        if (selStr == "device") { uint64_t d = 0; ctx.runtime.getObjProp(rx, "device", d); ctx.cpu.resumeFromShim(d); return true; }
        if (selStr == "gpuAddress") { uint64_t p = 0; ctx.runtime.getObjProp(rx, "ptr", p); ctx.cpu.resumeFromShim(p); return true; }
        if (selStr == "storageMode" || selStr == "cpuCacheMode" || selStr == "resourceOptions" ||
            selStr == "hazardTrackingMode" || selStr == "heap" || selStr == "heapOffset") {
            ctx.cpu.resumeFromShim(0); return true;
        }
        if (selStr == "setPurgeableState:") {
            ctx.cpu.resumeFromShim(2ULL); // MTLPurgeableStateNonVolatile
            return true;
        }
        if (selStr == "didModifyRange:" || selStr == "addDebugMarker:range:" ||
            selStr == "removeAllDebugMarkers" || selStr == "setLabel:") {
            ctx.cpu.resumeFromShim(0); return true;
        }
        if (selStr == "label") { ctx.cpu.resumeFromShim(ctx.runtime.createStringObject("")); return true; }
        if (selStr == "newTextureWithDescriptor:offset:bytesPerRow:") {
            ctx.cpu.resumeFromShim(ctx.runtime.createObjectInstance("MTLTexture", 0)); return true;
        }
    }

    if (instCls == "MTLRenderPassColorAttachmentDescriptorArray") {
        static constexpr const char* kColorAttKeys[16] = {
            "c0", "c1", "c2", "c3", "c4", "c5", "c6", "c7",
            "c8", "c9", "c10", "c11", "c12", "c13", "c14", "c15"
        };
        if (selStr == "objectAtIndexedSubscript:" || selStr == "objectAtIndex:") {
            const char* key = kColorAttKeys[st.x[2] & 15ULL];
            uint64_t att = 0;
            if (!ctx.runtime.getObjProp(rx, key, att) || att == 0) {
                att = ctx.runtime.createObjectInstance("MTLRenderPassColorAttachmentDescriptor", 0);
                ctx.runtime.setObjProp(rx, key, att);
            }
            ctx.cpu.resumeFromShim(att);
            return true;
        }
        if (selStr == "setObject:atIndexedSubscript:") {
            const char* key = kColorAttKeys[st.x[3] & 15ULL];
            ctx.runtime.setObjProp(rx, key, st.x[2]);
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        ctx.cpu.resumeFromShim(0);
        return true;
    }

    if (instCls == "MTLRenderPassDescriptor") {
        if (selStr == "colorAttachments") {
            uint64_t arr = 0;
            if (!ctx.runtime.getObjProp(rx, "colorAttachments", arr) || arr == 0) {
                arr = ctx.runtime.createObjectInstance("MTLRenderPassColorAttachmentDescriptorArray", 0);
                ctx.runtime.setObjProp(rx, "colorAttachments", arr);
            }
            ctx.cpu.resumeFromShim(arr);
            return true;
        }
        if (selStr == "depthAttachment") {
            uint64_t d = 0;
            if (!ctx.runtime.getObjProp(rx, "depthAttachment", d) || d == 0) {
                d = ctx.runtime.createObjectInstance("MTLRenderPassDepthAttachmentDescriptor", 0);
                ctx.runtime.setObjProp(rx, "depthAttachment", d);
            }
            ctx.cpu.resumeFromShim(d);
            return true;
        }
        if (selStr == "stencilAttachment") {
            uint64_t s = 0;
            if (!ctx.runtime.getObjProp(rx, "stencilAttachment", s) || s == 0) {
                s = ctx.runtime.createObjectInstance("MTLRenderPassStencilAttachmentDescriptor", 0);
                ctx.runtime.setObjProp(rx, "stencilAttachment", s);
            }
            ctx.cpu.resumeFromShim(s);
            return true;
        }
    }

    if (instCls == "MTLRenderPipelineColorAttachmentDescriptorArray") {
        if (selStr == "objectAtIndexedSubscript:" || selStr == "objectAtIndex:") {
            const std::string key = "c" + std::to_string(st.x[2] & 15ULL);
            uint64_t att = 0;
            if (!ctx.runtime.getObjProp(rx, key, att) || att == 0) {
                att = ctx.runtime.createObjectInstance("MTLRenderPipelineColorAttachmentDescriptor", 0);
                ctx.runtime.setObjProp(rx, key, att);
            }
            ctx.cpu.resumeFromShim(att);
            return true;
        }
        if (selStr == "setObject:atIndexedSubscript:") {
            const std::string key = "c" + std::to_string(st.x[3] & 15ULL);
            ctx.runtime.setObjProp(rx, key, st.x[2]);
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        ctx.cpu.resumeFromShim(0);
        return true;
    }

    if (instCls == "MTLVertexAttributeDescriptorArray") {
        if (selStr == "objectAtIndexedSubscript:" || selStr == "objectAtIndex:") {
            const std::string key = "a" + std::to_string(st.x[2] & 31ULL);
            uint64_t att = 0;
            if (!ctx.runtime.getObjProp(rx, key, att) || att == 0) {
                att = ctx.runtime.createObjectInstance("MTLVertexAttributeDescriptor", 0);
                ctx.runtime.setObjProp(rx, key, att);
            }
            ctx.cpu.resumeFromShim(att);
            return true;
        }
        if (selStr == "setObject:atIndexedSubscript:") {
            const std::string key = "a" + std::to_string(st.x[3] & 31ULL);
            ctx.runtime.setObjProp(rx, key, st.x[2]);
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        ctx.cpu.resumeFromShim(0);
        return true;
    }

    if (instCls == "MTLVertexBufferLayoutDescriptorArray") {
        if (selStr == "objectAtIndexedSubscript:" || selStr == "objectAtIndex:") {
            const std::string key = "l" + std::to_string(st.x[2] & 31ULL);
            uint64_t lay = 0;
            if (!ctx.runtime.getObjProp(rx, key, lay) || lay == 0) {
                lay = ctx.runtime.createObjectInstance("MTLVertexBufferLayoutDescriptor", 0);
                ctx.runtime.setObjProp(rx, key, lay);
            }
            ctx.cpu.resumeFromShim(lay);
            return true;
        }
        if (selStr == "setObject:atIndexedSubscript:") {
            const std::string key = "l" + std::to_string(st.x[3] & 31ULL);
            ctx.runtime.setObjProp(rx, key, st.x[2]);
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        ctx.cpu.resumeFromShim(0);
        return true;
    }

    if (instCls == "MTLRenderPipelineDescriptor") {
        if (selStr == "colorAttachments") {
            uint64_t arr = 0;
            if (!ctx.runtime.getObjProp(rx, "colorAttachments", arr) || arr == 0) {
                arr = ctx.runtime.createObjectInstance("MTLRenderPipelineColorAttachmentDescriptorArray", 0);
                ctx.runtime.setObjProp(rx, "colorAttachments", arr);
            }
            ctx.cpu.resumeFromShim(arr);
            return true;
        }
        if (selStr == "reset") {
            static const char* kResetKeys[] = {
                "colorAttachments", "vertexFunction", "fragmentFunction",
                "vertexDescriptor", "depthAttachmentPixelFormat",
                "stencilAttachmentPixelFormat", "sampleCount", "rasterSampleCount",
                "alphaToCoverageEnabled", "alphaToOneEnabled",
                "rasterizationEnabled", "label", "inputPrimitiveTopology"
            };
            for (const char* k : kResetKeys) {
                ctx.runtime.setObjProp(rx, k, 0ULL);
            }
            ctx.cpu.resumeFromShim(0);
            return true;
        }
    }

    if (instCls == "MTLVertexDescriptor") {
        if (selStr == "attributes") {
            uint64_t arr = 0;
            if (!ctx.runtime.getObjProp(rx, "attributes", arr) || arr == 0) {
                arr = ctx.runtime.createObjectInstance("MTLVertexAttributeDescriptorArray", 0);
                ctx.runtime.setObjProp(rx, "attributes", arr);
            }
            ctx.cpu.resumeFromShim(arr);
            return true;
        }
        if (selStr == "layouts") {
            uint64_t arr = 0;
            if (!ctx.runtime.getObjProp(rx, "layouts", arr) || arr == 0) {
                arr = ctx.runtime.createObjectInstance("MTLVertexBufferLayoutDescriptorArray", 0);
                ctx.runtime.setObjProp(rx, "layouts", arr);
            }
            ctx.cpu.resumeFromShim(arr);
            return true;
        }
        if (selStr == "reset") {
            ctx.runtime.setObjProp(rx, "attributes", 0ULL);
            ctx.runtime.setObjProp(rx, "layouts", 0ULL);
            ctx.cpu.resumeFromShim(0);
            return true;
        }
    }

    if (instCls == "MTLTexture" || instCls == "MTLTextureDescriptor" ||
        instCls == "MTLRenderPassDescriptor" || instCls == "MTLRenderPipelineDescriptor" ||
        instCls == "MTLRenderPipelineColorAttachmentDescriptor" ||
        instCls == "MTLRenderPassColorAttachmentDescriptor" ||
        instCls == "MTLRenderPassDepthAttachmentDescriptor" ||
        instCls == "MTLRenderPassStencilAttachmentDescriptor" ||
        instCls == "MTLSamplerDescriptor" || instCls == "MTLDepthStencilDescriptor" ||
        instCls == "MTLStencilDescriptor" || instCls == "MTLVertexDescriptor" ||
        instCls == "MTLVertexAttributeDescriptor" || instCls == "MTLVertexBufferLayoutDescriptor" ||
        instCls == "MTLCompileOptions" || instCls == "MTLCaptureManager" ||
        instCls == "MTLDepthStencilState" || instCls == "MTLSamplerState") {
        if (instCls == "MTLTexture" &&
            (selStr == "replaceRegion:mipmapLevel:slice:withBytes:bytesPerRow:bytesPerImage:" ||
             selStr == "replaceRegion:mipmapLevel:withBytes:bytesPerRow:")) {
            ctx.mtlTextureUploadCount++;
            uint64_t fmt = 0, tw = 0, th = 0;
            ctx.runtime.getObjProp(rx, "pixelFormat", fmt);
            ctx.runtime.getObjProp(rx, "width", tw);
            ctx.runtime.getObjProp(rx, "height", th);
            uint64_t rw = tw, rh = th, rd = 1;
            if (inGuestRange(st.x[2], 48u, memSize)) {
                std::memcpy(&rw, mem + st.x[2] + 24u, 8);
                std::memcpy(&rh, mem + st.x[2] + 32u, 8);
                std::memcpy(&rd, mem + st.x[2] + 40u, 8);
            }
            const bool hasSlice = (selStr.find("slice:") != std::string::npos);
            const uint64_t mip = st.x[3];
            const uint64_t slice = hasSlice ? st.x[4] : 0ULL;
            const uint64_t pxPtr = hasSlice ? st.x[5] : st.x[4];
            const uint64_t bpr = hasSlice ? st.x[6] : st.x[5];

            std::string upTag = "SKIP";
            if (ctx.graphics != nullptr && mip == 0ULL && tw > 0ULL && th > 0ULL &&
                (rw == 0ULL || rw == tw) && (rh == 0ULL || rh == th) && pxPtr != 0ULL) {
                uint32_t bw = 1u, bh = 1u, bpb = 4u;
                bool knownFmt = true;
                switch (fmt) {
                    case 70u: case 71u: case 80u: case 81u: bw = 1u; bh = 1u; bpb = 4u; break;
                    case 186u: case 204u: bw = 4u; bh = 4u; bpb = 16u; break;
                    case 192u: case 210u: bw = 8u; bh = 5u; bpb = 16u; break;
                    case 193u: case 211u: bw = 8u; bh = 6u; bpb = 16u; break;
                    case 194u: case 212u: bw = 8u; bh = 8u; bpb = 16u; break;
                    case 195u: case 213u: bw = 10u; bh = 5u; bpb = 16u; break;
                    default: knownFmt = false; break;
                }
                if (knownFmt) {
                    const uint64_t blocksX = (tw + bw - 1u) / bw;
                    const uint64_t blocksY = (th + bh - 1u) / bh;
                    const uint64_t rowBytes = (bpr > 0ULL) ? bpr : (blocksX * bpb);
                    const uint64_t totalBytes = blocksY * rowBytes;
                    if (totalBytes > 0ULL && totalBytes <= 64ULL * 1024ULL * 1024ULL &&
                        inGuestRange(pxPtr, static_cast<size_t>(totalBytes), memSize)) {
                        std::string terr;
                        if (ctx.graphics->uploadTexture2D(
                                rx, static_cast<uint32_t>(tw), static_cast<uint32_t>(th),
                                static_cast<uint32_t>(fmt), 0u,
                                mem + pxPtr, static_cast<size_t>(totalBytes),
                                static_cast<uint32_t>(rowBytes), terr)) {
                            ctx.mtlVkTexUploadOkCount++;
                            upTag = "VK_OK(" + std::to_string(totalBytes) + "B)";
                        } else {
                            ctx.mtlVkTexUploadFailCount++;
                            upTag = "VK_FAIL(" + terr + ")";
                        }
                    } else {
                        upTag = "BAD_RANGE";
                    }
                } else {
                    upTag = "UNSUP_FMT";
                }
            }

            if (ctx.mtlTextureUploadCount <= 12u) {
                std::ostringstream ts;
                ts << "HLE [MTLTexture replaceRegion tex=" << tw << "x" << th
                   << " fmt=" << fmt << " reg=" << rw << "x" << rh << "x" << rd
                   << " mip=" << mip << " sl=" << slice << " bpr=" << bpr
                   << " -> " << upTag << "]";
                logHle(ctx, ts.str());
            }
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (instCls == "MTLTexture" &&
            (selStr == "newTextureViewWithPixelFormat:" ||
             selStr == "newTextureViewWithPixelFormat:textureType:levels:slices:")) {
            uint64_t w = 0, h = 0, d = 1, ttype = 2, mips = 1, sc = 1, dev = 0;
            ctx.runtime.getObjProp(rx, "width", w);
            ctx.runtime.getObjProp(rx, "height", h);
            ctx.runtime.getObjProp(rx, "depth", d);
            ctx.runtime.getObjProp(rx, "textureType", ttype);
            ctx.runtime.getObjProp(rx, "mipmapLevelCount", mips);
            ctx.runtime.getObjProp(rx, "sampleCount", sc);
            ctx.runtime.getObjProp(rx, "device", dev);
            const uint64_t reqFmt = st.x[2];
            if (rx == ctx.cachedDrawableTexHandle || (w > 0ULL && h > 0ULL)) {
                uint64_t tv = 0;
                bool reusedDrawableView = false;
                if (rx == ctx.cachedDrawableTexHandle) {
                    const std::string vKey = "cachedView_" + std::to_string(reqFmt);
                    uint64_t cachedTv = 0;
                    if (ctx.runtime.getObjProp(rx, vKey, cachedTv) && cachedTv != 0ULL) {
                        tv = cachedTv;
                        reusedDrawableView = true;
                    } else {
                        tv = ctx.runtime.createObjectInstance("MTLTexture", 0);
                        ctx.runtime.setObjProp(rx, vKey, tv);
                    }
                } else {
                    tv = ctx.runtime.createObjectInstance("MTLTexture", 0);
                }
                ctx.runtime.setObjProp(tv, "device", dev);
                ctx.runtime.setObjProp(tv, "width", w);
                ctx.runtime.setObjProp(tv, "height", h);
                ctx.runtime.setObjProp(tv, "depth", d);
                ctx.runtime.setObjProp(tv, "arrayLength", 1ULL);
                ctx.runtime.setObjProp(tv, "pixelFormat", reqFmt);
                ctx.runtime.setObjProp(tv, "textureType", ttype);
                ctx.runtime.setObjProp(tv, "mipmapLevelCount", mips);
                ctx.runtime.setObjProp(tv, "sampleCount", sc);
                ctx.runtime.setObjProp(tv, "parentTex", rx);
                std::string viewTag = reusedDrawableView ? " (cached)" : "";
                if (!reusedDrawableView && ctx.graphics != nullptr && rx != ctx.cachedDrawableTexHandle) {
                    std::string verr;
                    if (ctx.graphics->createTextureView(tv, rx, static_cast<uint32_t>(reqFmt), verr)) {
                        viewTag = " (vkView=OK)";
                    } else {
                        viewTag = " (vkView=" + verr + ")";
                    }
                }
                ctx.mtlTextureViewCount++;
                if (ctx.mtlTextureViewCount <= 8u) {
                    logHle(ctx, "HLE [MTLTexture " + selStr + " fmt=" + std::to_string(reqFmt) +
                           " " + std::to_string(w) + "x" + std::to_string(h) + "] -> MTLTexture view" + viewTag);
                }
                ctx.cpu.resumeFromShim(tv);
                return true;
            }
            if (ctx.mtlCommitCount < 4u) {
                logHle(ctx, "HLE [MTLTexture " + selStr + " fmt=" + std::to_string(reqFmt) +
                       "] -> nil (texture view unimplemented)");
            }
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (instCls == "MTLTexture" && selStr == "arrayLength") {
            uint64_t v = 1;
            ctx.runtime.getObjProp(rx, "arrayLength", v);
            ctx.cpu.resumeFromShim(v == 0 ? 1 : v);
            return true;
        }
        if (instCls == "MTLRenderPassColorAttachmentDescriptor" && selStr == "setClearColor:") {
            ctx.runtime.setObjProp(rx, "clearR", st.v[0].lo);
            ctx.runtime.setObjProp(rx, "clearG", st.v[1].lo);
            ctx.runtime.setObjProp(rx, "clearB", st.v[2].lo);
            ctx.runtime.setObjProp(rx, "clearA", st.v[3].lo);
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "init") { ctx.cpu.resumeFromShim(rx); return true; }
        if (selStr.rfind("set", 0) == 0 && selStr.size() > 4 && selStr.back() == ':') {
            std::string key = selStr.substr(3, selStr.size() - 4);
            key[0] = static_cast<char>(std::tolower(static_cast<unsigned char>(key[0])));
            ctx.runtime.setObjProp(rx, key, st.x[2]);
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        uint64_t val = 0;
        if (!ctx.runtime.getObjProp(rx, selStr, val)) {
            const std::string ckey = instCls + "." + selStr;
            auto cit = ctx.mtlCatchallCounts.find(ckey);
            if (cit != ctx.mtlCatchallCounts.end()) {
                cit->second++;
            } else if (ctx.mtlCatchallCounts.size() < 64u) {
                ctx.mtlCatchallCounts.emplace(ckey, 1u);
            }
        }
        ctx.cpu.resumeFromShim(val);
        return true;
    }

    if (instCls == "NSError") {
        if (selStr == "code") { uint64_t c = 0; ctx.runtime.getObjProp(rx, "code", c); ctx.cpu.resumeFromShim(c); return true; }
        if (selStr == "domain") { uint64_t d = 0; ctx.runtime.getObjProp(rx, "domain", d); ctx.cpu.resumeFromShim(d); return true; }
        if (selStr == "localizedDescription") {
            ctx.cpu.resumeFromShim(ctx.runtime.createStringObject("Metal AIR shader profile not yet lowered to SPIR-V."));
            return true;
        }
        ctx.cpu.resumeFromShim(0);
        return true;
    }

    if (instCls == "CADisplayLink") {
        if (selStr == "setPaused:") {
            const bool paused = (st.x[2] & 1ULL) != 0;
            ctx.runtime.setObjProp(rx, "paused", paused ? 1ULL : 0ULL);
            ctx.runtime.setDisplayLinkPaused(paused);
            logHle(ctx, std::string("HLE [CADisplayLink setPaused:") + (paused ? "YES" : "NO") + "]");
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "isPaused") { uint64_t v = 0; ctx.runtime.getObjProp(rx, "paused", v); ctx.cpu.resumeFromShim(v); return true; }
        if (selStr == "setPreferredFramesPerSecond:" || selStr == "setFrameInterval:") {
            const uint64_t val = st.x[2];
            ctx.runtime.setObjProp(rx, selStr == "setFrameInterval:" ? "interval" : "fps", val);
            if (selStr == "setPreferredFramesPerSecond:") {
                ctx.runtime.setDisplayLinkPreferredFps(val);
            }
            logHle(ctx, "HLE [CADisplayLink " + selStr + std::to_string(val) + "]");
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "preferredFramesPerSecond") { uint64_t v = 60; ctx.runtime.getObjProp(rx, "fps", v); ctx.cpu.resumeFromShim(v); return true; }
        if (selStr == "timestamp" || selStr == "targetTimestamp") { setDoubleRet(ctx, getRealUptimeSeconds()); return true; }
        if (selStr == "duration") { setDoubleRet(ctx, 1.0 / 60.0); return true; }
        if (selStr == "addToRunLoop:forMode:" || selStr == "removeFromRunLoop:forMode:" || selStr == "invalidate") {
            logHle(ctx, "HLE [CADisplayLink " + selStr + "] (tracked)");
            ctx.cpu.resumeFromShim(0);
            return true;
        }
    }

    if (instCls == "NSRunLoop") {
        if (selStr == "addTimer:forMode:") {
            const uint64_t timerObj = st.x[2];
            for (auto& tr : ctx.timers) {
                if (tr.handle == timerObj && tr.valid && !tr.scheduled) {
                    tr.scheduled = true;
                    ctx.timerScheduleCount++;
                }
            }
            logHle(ctx, "HLE [NSRunLoop addTimer:forMode:] (scheduled)");
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "addPort:forMode:" ||
            selStr == "removePort:forMode:" || selStr == "performSelector:target:argument:order:modes:") {
            logHle(ctx, "HLE [NSRunLoop " + selStr + "] (tracked)");
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "runMode:beforeDate:" || selStr == "limitDateForMode:") {
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "currentMode") {
            ctx.cpu.resumeFromShim(ctx.runtime.createStringObject("kCFRunLoopDefaultMode"));
            return true;
        }
    }

    if (instCls == "NSThread") {
        if (selStr == "init") {
            ctx.cpu.resumeFromShim(rx);
            return true;
        }
        if (selStr == "initWithTarget:selector:object:") {
            const uint64_t target = st.x[2];
            const uint64_t selPtr = st.x[3];
            const uint64_t arg = st.x[4];
            const std::string cbSel = readGuestCStr(mem, memSize, selPtr, 128);
            ctx.runtime.setObjProp(rx, "isMainThread", 0);
            ctx.runtime.setObjProp(rx, "target", target);
            ctx.runtime.setObjProp(rx, "selPtr", selPtr);
            ctx.runtime.setObjProp(rx, "arg", arg);
            ctx.runtime.setObjStrProp(rx, "selName", cbSel);
            std::ostringstream tn;
            tn << "HLE [Instance(NSThread) initWithTarget:0x" << std::hex << target
               << " selector:\"" << cbSel << "\" object:0x" << arg << "] -> 0x" << rx;
            logHle(ctx, tn.str());
            ctx.cpu.resumeFromShim(rx);
            return true;
        }
        if (selStr == "initWithBlock:") {
            ctx.runtime.setObjProp(rx, "isMainThread", 0);
            logHle(ctx, "HLE [Instance(NSThread) initWithBlock:] -> self (block execution deferred)");
            ctx.cpu.resumeFromShim(rx);
            return true;
        }
        if (selStr == "isMainThread") {
            uint64_t v = 1;
            ctx.runtime.getObjProp(rx, "isMainThread", v);
            ctx.cpu.resumeFromShim(v);
            return true;
        }
        if (selStr == "threadDictionary") {
            uint64_t d = 0;
            if (!ctx.runtime.getObjProp(rx, "threadDict", d) || d == 0) {
                d = ctx.runtime.createObjectInstance("NSMutableDictionary", 0);
                ctx.runtime.setObjProp(rx, "threadDict", d);
            }
            ctx.cpu.resumeFromShim(d);
            return true;
        }
        if (selStr == "setName:") {
            std::string n;
            readObjcStrOrCFStr(ctx, st.x[2], n);
            ctx.runtime.setObjStrProp(rx, "name", n);
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "name") {
            std::string n;
            ctx.runtime.getObjStrProp(rx, "name", n);
            ctx.cpu.resumeFromShim(n.empty() ? 0ULL : ctx.runtime.createStringObject(n));
            return true;
        }
        if (selStr == "setQualityOfService:") { ctx.runtime.setObjProp(rx, "qos", st.x[2]); ctx.cpu.resumeFromShim(0); return true; }
        if (selStr == "qualityOfService") { uint64_t v = 0; ctx.runtime.getObjProp(rx, "qos", v); ctx.cpu.resumeFromShim(v); return true; }
        if (selStr == "setThreadPriority:") { ctx.runtime.setObjDoubleProp(rx, "prio", ctx.cpu.getDoubleReg(0)); ctx.cpu.resumeFromShim(0); return true; }
        if (selStr == "threadPriority") { double p = 0.5; ctx.runtime.getObjDoubleProp(rx, "prio", p); setDoubleRet(ctx, p); return true; }
        if (selStr == "setStackSize:") { ctx.runtime.setObjProp(rx, "stackSize", st.x[2]); ctx.cpu.resumeFromShim(0); return true; }
        if (selStr == "stackSize") { uint64_t v = 512 * 1024; ctx.runtime.getObjProp(rx, "stackSize", v); ctx.cpu.resumeFromShim(v); return true; }
        if (selStr == "start") {
            ctx.runtime.setObjProp(rx, "executing", 1);
            uint64_t target = 0, selPtr = 0, arg = 0;
            std::string cbSel, thName;
            ctx.runtime.getObjProp(rx, "target", target);
            ctx.runtime.getObjProp(rx, "selPtr", selPtr);
            ctx.runtime.getObjProp(rx, "arg", arg);
            ctx.runtime.getObjStrProp(rx, "selName", cbSel);
            ctx.runtime.getObjStrProp(rx, "name", thName);
            if (target != 0 && !cbSel.empty()) {
                IosRuntime::PendingThreadEntry pe{};
                pe.threadHandle = rx;
                pe.target = target;
                pe.selPtr = selPtr;
                pe.selName = cbSel;
                pe.arg = arg;
                pe.name = thName;
                ctx.runtime.enqueuePendingThread(pe);
                std::ostringstream tn;
                tn << "HLE [Instance(NSThread) start] -> queued target=0x" << std::hex << target
                   << " selector:\"" << cbSel << "\""
                   << (thName.empty() ? "" : " name=\"" + thName + "\"");
                logHle(ctx, tn.str());
            } else {
                logHle(ctx, "HLE [Instance(NSThread) start] (no target/selector bound)");
            }
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "cancel") { ctx.runtime.setObjProp(rx, "cancelled", 1); ctx.cpu.resumeFromShim(0); return true; }
        if (selStr == "isCancelled") { uint64_t v = 0; ctx.runtime.getObjProp(rx, "cancelled", v); ctx.cpu.resumeFromShim(v); return true; }
        if (selStr == "isFinished") { uint64_t v = 0; ctx.runtime.getObjProp(rx, "finished", v); ctx.cpu.resumeFromShim(v); return true; }
        if (selStr == "isExecuting") { uint64_t v = 1; ctx.runtime.getObjProp(rx, "executing", v); ctx.cpu.resumeFromShim(v); return true; }
    }

    if (instCls == "NSLock" || instCls == "NSRecursiveLock") {
        if (selStr == "lock" || selStr == "unlock") { ctx.cpu.resumeFromShim(0); return true; }
        if (selStr == "tryLock") { ctx.cpu.resumeFromShim(1); return true; }
        if (selStr == "setName:") {
            std::string n;
            readObjcStrOrCFStr(ctx, st.x[2], n);
            ctx.runtime.setObjStrProp(rx, "name", n);
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "name") {
            std::string n;
            ctx.runtime.getObjStrProp(rx, "name", n);
            ctx.cpu.resumeFromShim(n.empty() ? 0ULL : ctx.runtime.createStringObject(n));
            return true;
        }
    }

    if (instCls == "NSMachPort" || instCls == "NSPort") {
        if (selStr == "setDelegate:") {
            ctx.runtime.setObjProp(rx, "delegate", st.x[2]);
            logHle(ctx, "HLE [" + instCls + " setDelegate:] (tracked)");
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "delegate") {
            uint64_t d = 0;
            ctx.runtime.getObjProp(rx, "delegate", d);
            ctx.cpu.resumeFromShim(d);
            return true;
        }
        if (selStr == "scheduleInRunLoop:forMode:" || selStr == "removeFromRunLoop:forMode:") {
            logHle(ctx, "HLE [" + instCls + " " + selStr + "] (tracked)");
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "invalidate") {
            ctx.runtime.setObjProp(rx, "valid", 0);
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "isValid") {
            uint64_t v = 1;
            ctx.runtime.getObjProp(rx, "valid", v);
            ctx.cpu.resumeFromShim(v);
            return true;
        }
        if (selStr == "sendBeforeDate:components:from:reserved:" ||
            selStr == "sendBeforeDate:msgid:components:from:reserved:") {
            ctx.cpu.resumeFromShim(1);
            return true;
        }
    }

    if (instCls == "EAGLContext") {
        if (selStr == "initWithAPI:" || selStr == "initWithAPI:sharegroup:") {
            logHle(ctx, "HLE [EAGLContext " + selStr + "] -> nil (OpenGL ES/Metal backend unimplemented)");
            ctx.cpu.resumeFromShim(0);
            return true;
        }
    }

    if (instCls.find("GestureRecognizer") != std::string::npos) {
        if (selStr == "initWithTarget:action:" || selStr == "setDelegate:" ||
            selStr == "setNumberOfTapsRequired:" || selStr == "setNumberOfTouchesRequired:" ||
            selStr == "setMinimumNumberOfTouches:" || selStr == "setMaximumNumberOfTouches:" ||
            selStr == "setCancelsTouchesInView:" || selStr == "setDelaysTouchesBegan:" ||
            selStr == "setDelaysTouchesEnded:" || selStr == "setEnabled:") {
            ctx.cpu.resumeFromShim(selStr == "initWithTarget:action:" ? rx : 0);
            return true;
        }
    }

    if (instCls == "AVAudioSession") {
        if (selStr == "setCategory:error:" || selStr == "setCategory:withOptions:error:" ||
            selStr == "setCategory:mode:options:error:") {
            std::string cat;
            readObjcStrOrCFStr(ctx, st.x[2], cat);
            ctx.runtime.setObjStrProp(rx, "category", cat);
            if (selStr == "setCategory:withOptions:error:") {
                ctx.runtime.setObjProp(rx, "categoryOptions", st.x[3]);
            } else if (selStr == "setCategory:mode:options:error:") {
                std::string mode;
                readObjcStrOrCFStr(ctx, st.x[3], mode);
                ctx.runtime.setObjStrProp(rx, "mode", mode);
                ctx.runtime.setObjProp(rx, "categoryOptions", st.x[4]);
            }
            logHle(ctx, "HLE [AVAudioSession " + selStr + " \"" + cat + "\"] -> YES");
            ctx.cpu.resumeFromShim(1);
            return true;
        }
        if (selStr == "category") {
            std::string cat = "AVAudioSessionCategoryAmbient";
            ctx.runtime.getObjStrProp(rx, "category", cat);
            ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(cat));
            return true;
        }
        if (selStr == "categoryOptions") {
            uint64_t opts = 0;
            ctx.runtime.getObjProp(rx, "categoryOptions", opts);
            ctx.cpu.resumeFromShim(opts);
            return true;
        }
        if (selStr == "setMode:error:") {
            std::string mode;
            readObjcStrOrCFStr(ctx, st.x[2], mode);
            ctx.runtime.setObjStrProp(rx, "mode", mode);
            ctx.cpu.resumeFromShim(1);
            return true;
        }
        if (selStr == "mode") {
            std::string mode = "AVAudioSessionModeDefault";
            ctx.runtime.getObjStrProp(rx, "mode", mode);
            ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(mode));
            return true;
        }
        if (selStr == "setActive:error:" || selStr == "setActive:withOptions:error:" ||
            selStr == "setPreferredSampleRate:error:" || selStr == "setPreferredIOBufferDuration:error:" ||
            selStr == "setPreferredOutputNumberOfChannels:error:" ||
            selStr == "setPreferredInputNumberOfChannels:error:" ||
            selStr == "setPreferredInput:error:" ||
            selStr == "overrideOutputAudioPort:error:") {
            logHle(ctx, "HLE [AVAudioSession " + selStr + "] -> YES (AAudio 48kHz host)");
            ctx.cpu.resumeFromShim(1);
            return true;
        }
        if (selStr == "sampleRate" || selStr == "preferredSampleRate") { setDoubleRet(ctx, 48000.0); return true; }
        if (selStr == "IOBufferDuration" || selStr == "preferredIOBufferDuration") { setDoubleRet(ctx, 256.0 / 48000.0); return true; }
        if (selStr == "outputLatency" || selStr == "inputLatency") { setDoubleRet(ctx, 0.01); return true; }
        if (selStr == "outputVolume") { setFloatRet(ctx, 1.0f); return true; }
        if (selStr == "outputNumberOfChannels" || selStr == "preferredOutputNumberOfChannels") { ctx.cpu.resumeFromShim(2); return true; }
        if (selStr == "inputNumberOfChannels" || selStr == "preferredInputNumberOfChannels") { ctx.cpu.resumeFromShim(0); return true; }
        if (selStr == "isOtherAudioPlaying" || selStr == "secondaryAudioShouldBeSilencedHint" ||
            selStr == "isInputAvailable" || selStr == "inputAvailable") {
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "recordPermission") {
            ctx.cpu.resumeFromShim(0x64656E79ULL); // AVAudioSessionRecordPermissionDenied ('deny')
            return true;
        }
        if (selStr == "requestRecordPermission:") {
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "availableCategories") {
            const uint64_t arr = ctx.runtime.createObjectInstance("NSArray", 0);
            ctx.runtime.arrayAppend(arr, ctx.runtime.createStringObject("AVAudioSessionCategoryAmbient"));
            ctx.runtime.arrayAppend(arr, ctx.runtime.createStringObject("AVAudioSessionCategorySoloAmbient"));
            ctx.runtime.arrayAppend(arr, ctx.runtime.createStringObject("AVAudioSessionCategoryPlayback"));
            ctx.cpu.resumeFromShim(arr);
            return true;
        }
        if (selStr == "availableModes") {
            const uint64_t arr = ctx.runtime.createObjectInstance("NSArray", 0);
            ctx.runtime.arrayAppend(arr, ctx.runtime.createStringObject("AVAudioSessionModeDefault"));
            ctx.cpu.resumeFromShim(arr);
            return true;
        }
        if (selStr == "availableInputs") {
            ctx.cpu.resumeFromShim(ctx.runtime.createObjectInstance("NSArray", 0));
            return true;
        }
        if (selStr == "preferredInput") {
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "currentRoute") {
            ctx.cpu.resumeFromShim(ctx.runtime.createObjectInstance("AVAudioSessionRouteDescription", 0));
            return true;
        }
    }

    if (instCls == "AVAsset" || instCls == "AVURLAsset" || instCls == "AVPlayerItem" || instCls == "AVPlayer") {
        // CMTime is 24 bytes (non-HFA): ARM64 AAPCS64 returns indirectly via x8.
        auto writeCmTimeRet = [&](int64_t value, int32_t timescale, uint32_t flags, int64_t epoch) {
            if (st.x[8] != 0 && inGuestRange(st.x[8], 24ULL, memSize)) {
                std::memcpy(mem + st.x[8], &value, 8);
                std::memcpy(mem + st.x[8] + 8, &timescale, 4);
                std::memcpy(mem + st.x[8] + 12, &flags, 4);
                std::memcpy(mem + st.x[8] + 16, &epoch, 8);
            }
            ctx.cpu.resumeFromShim(0);
        };
        auto enqueueAvBlock = [&](uint64_t blk, uint64_t arg1, const char* origin) {
            if (blk == 0 || !inGuestRange(blk, 32ULL, memSize)) return;
            uint32_t blkFlags = 0;
            uint64_t inv = 0, descPtr = 0;
            std::memcpy(&blkFlags, mem + blk + 8ULL, 4);
            std::memcpy(&inv, mem + blk + 16ULL, 8);
            std::memcpy(&descPtr, mem + blk + 24ULL, 8);
            if (inv == 0 || (inv & (1ULL << 63)) != 0ULL || (inv & 3ULL) != 0ULL ||
                !inGuestRange(inv, 4ULL, memSize)) {
                return;
            }
            uint64_t storedBlk = blk;
            const bool isGlobal = (blkFlags & (1U << 28)) != 0U;
            if (!isGlobal && descPtr != 0 && inGuestRange(descPtr, 16ULL, memSize)) {
                uint64_t blkSize = 0;
                std::memcpy(&blkSize, mem + descPtr + 8ULL, 8);
                if (blkSize >= 32ULL && blkSize <= 4096ULL && inGuestRange(blk, blkSize, memSize)) {
                    const uint64_t heapBlk = allocGuestHeap(ctx, blkSize, false);
                    if (heapBlk != 0 && inGuestRange(heapBlk, blkSize, memSize)) {
                        std::memcpy(mem + heapBlk, mem + blk, static_cast<size_t>(blkSize));
                        storedBlk = heapBlk;
                    }
                }
            }
            if (ctx.gcdPendingBlocks.size() >= 128u) {
                ctx.gcdPendingBlocks.erase(ctx.gcdPendingBlocks.begin());
                ctx.gcdDropCount++;
            }
            PendingGcdBlock pb;
            pb.queuePtr = 0;
            pb.blockPtr = storedBlk;
            pb.invokePtr = inv;
            pb.arg1 = arg1;
            pb.isMainQueue = true;
            pb.origin = origin;
            ctx.gcdPendingBlocks.push_back(pb);
            ctx.gcdEnqueueCount++;
            ctx.coopYieldRequested = true;
        };
        auto readFloatArg0 = [&]() -> double {
            const double d = ctx.cpu.getDoubleReg(0);
            uint64_t raw = 0;
            std::memcpy(&raw, &d, 8);
            uint32_t bits = static_cast<uint32_t>(raw);
            float f = 0.0f;
            std::memcpy(&f, &bits, 4);
            return static_cast<double>(f);
        };

        if (instCls == "AVAsset" || instCls == "AVURLAsset") {
            if (selStr == "initWithURL:" || selStr == "initWithURL:options:") {
                ctx.runtime.setObjProp(rx, "url", st.x[2]);
                ctx.cpu.resumeFromShim(rx);
                return true;
            }
            if (selStr == "URL") { uint64_t u = 0; ctx.runtime.getObjProp(rx, "url", u); ctx.cpu.resumeFromShim(u); return true; }
            if (selStr == "duration") { writeCmTimeRet(600, 600, 1u, 0); return true; }
            if (selStr == "isPlayable" || selStr == "isReadable") { ctx.cpu.resumeFromShim(1ULL); return true; }
            if (selStr == "hasProtectedContent") { ctx.cpu.resumeFromShim(0ULL); return true; }
            if (selStr == "tracks" || selStr == "tracksWithMediaType:") {
                ctx.cpu.resumeFromShim(ctx.runtime.createObjectInstance("NSArray", 0));
                return true;
            }
            if (selStr == "naturalSize") {
                ctx.cpu.resumeFromShim(0);
                ctx.cpu.setDoubleReg(0, 1280.0);
                ctx.cpu.setDoubleReg(1, 720.0);
                return true;
            }
            if (selStr == "loadValuesAsynchronouslyForKeys:completionHandler:") {
                logHle(ctx, "HLE [" + instCls + " loadValuesAsynchronouslyForKeys:completionHandler:] -> enqueue");
                enqueueAvBlock(st.x[3], 0, "avAssetLoad");
                ctx.cpu.resumeFromShim(0);
                return true;
            }
            if (selStr == "statusOfValueForKey:error:") {
                ctx.cpu.resumeFromShim(2ULL); // AVKeyValueStatusLoaded
                return true;
            }
        } else if (instCls == "AVPlayerItem") {
            if (selStr == "initWithAsset:" || selStr == "initWithAsset:automaticallyLoadedAssetKeys:") {
                ctx.runtime.setObjProp(rx, "asset", st.x[2]);
                ctx.runtime.setObjProp(rx, "status", 1ULL);
                ctx.cpu.resumeFromShim(rx);
                return true;
            }
            if (selStr == "initWithURL:") {
                const uint64_t asset = ctx.runtime.createObjectInstance("AVURLAsset", 0);
                ctx.runtime.setObjProp(asset, "url", st.x[2]);
                ctx.runtime.setObjProp(rx, "asset", asset);
                ctx.runtime.setObjProp(rx, "status", 1ULL);
                ctx.cpu.resumeFromShim(rx);
                return true;
            }
            if (selStr == "asset") { uint64_t a = 0; ctx.runtime.getObjProp(rx, "asset", a); ctx.cpu.resumeFromShim(a); return true; }
            if (selStr == "status") { ctx.cpu.resumeFromShim(1ULL); return true; }
            if (selStr == "error") { ctx.cpu.resumeFromShim(0ULL); return true; }
            if (selStr == "duration") { writeCmTimeRet(600, 600, 1u, 0); return true; }
            if (selStr == "currentTime") { writeCmTimeRet(0, 600, 1u, 0); return true; }
            if (selStr == "isPlaybackLikelyToKeepUp" || selStr == "isPlaybackBufferFull" ||
                selStr == "canPlayFastForward") {
                ctx.cpu.resumeFromShim(1ULL);
                return true;
            }
            if (selStr == "isPlaybackBufferEmpty" || selStr == "canPlayReverse") {
                ctx.cpu.resumeFromShim(0ULL);
                return true;
            }
            if (selStr == "presentationSize") {
                ctx.cpu.resumeFromShim(0);
                ctx.cpu.setDoubleReg(0, 1280.0);
                ctx.cpu.setDoubleReg(1, 720.0);
                return true;
            }
            if (selStr == "tracks") {
                ctx.cpu.resumeFromShim(ctx.runtime.createObjectInstance("NSArray", 0));
                return true;
            }
            if (selStr == "seekToTime:completionHandler:") {
                // On ARM64 AAPCS64, 24-byte CMTime passes by pointer in x2, so completionHandler is in x3.
                enqueueAvBlock(st.x[3], 1ULL, "avSeek");
                ctx.cpu.resumeFromShim(0);
                return true;
            }
            if (selStr == "seekToTime:toleranceBefore:toleranceAfter:completionHandler:") {
                // On ARM64 AAPCS64, three 24-byte CMTime args pass by pointer in x2..x4, so block is in x5.
                enqueueAvBlock(st.x[5], 1ULL, "avSeekTol");
                ctx.cpu.resumeFromShim(0);
                return true;
            }
            if (selStr == "seekToTime:" || selStr == "seekToTime:toleranceBefore:toleranceAfter:" ||
                selStr == "setForwardPlaybackEndTime:" || selStr == "setReversePlaybackEndTime:" ||
                selStr == "setVideoComposition:" || selStr == "setAudioMix:" ||
                selStr == "setPreferredMaximumResolution:") {
                ctx.cpu.resumeFromShim(0);
                return true;
            }
            if (selStr == "videoComposition" || selStr == "audioMix") { ctx.cpu.resumeFromShim(0); return true; }
            if (selStr == "preferredMaximumResolution") {
                ctx.cpu.resumeFromShim(0);
                ctx.cpu.setDoubleReg(0, 0.0);
                ctx.cpu.setDoubleReg(1, 0.0);
                return true;
            }
        } else if (instCls == "AVPlayer") {
            if (selStr == "initWithPlayerItem:") {
                ctx.runtime.setObjProp(rx, "currentItem", st.x[2]);
                ctx.runtime.setObjProp(rx, "status", 1ULL);
                ctx.runtime.setObjDoubleProp(rx, "volume", 1.0);
                ctx.runtime.setObjDoubleProp(rx, "rate", 0.0);
                ctx.cpu.resumeFromShim(rx);
                return true;
            }
            if (selStr == "initWithURL:") {
                const uint64_t item = ctx.runtime.createObjectInstance("AVPlayerItem", 0);
                const uint64_t asset = ctx.runtime.createObjectInstance("AVURLAsset", 0);
                ctx.runtime.setObjProp(asset, "url", st.x[2]);
                ctx.runtime.setObjProp(item, "asset", asset);
                ctx.runtime.setObjProp(item, "status", 1ULL);
                ctx.runtime.setObjProp(rx, "currentItem", item);
                ctx.runtime.setObjProp(rx, "status", 1ULL);
                ctx.runtime.setObjDoubleProp(rx, "volume", 1.0);
                ctx.runtime.setObjDoubleProp(rx, "rate", 0.0);
                ctx.cpu.resumeFromShim(rx);
                return true;
            }
            if (selStr == "replaceCurrentItemWithPlayerItem:") {
                ctx.runtime.setObjProp(rx, "currentItem", st.x[2]);
                ctx.cpu.resumeFromShim(0);
                return true;
            }
            if (selStr == "currentItem") { uint64_t it = 0; ctx.runtime.getObjProp(rx, "currentItem", it); ctx.cpu.resumeFromShim(it); return true; }
            if (selStr == "status") { ctx.cpu.resumeFromShim(1ULL); return true; }
            if (selStr == "error" || selStr == "reasonForWaitingToPlay") { ctx.cpu.resumeFromShim(0ULL); return true; }
            if (selStr == "play") {
                ctx.runtime.setObjDoubleProp(rx, "rate", 1.0);
                logHle(ctx, "HLE [AVPlayer play] -> rate=1.0 (video decode unimplemented)");
                ctx.cpu.resumeFromShim(0);
                return true;
            }
            if (selStr == "pause") {
                ctx.runtime.setObjDoubleProp(rx, "rate", 0.0);
                ctx.cpu.resumeFromShim(0);
                return true;
            }
            if (selStr == "setRate:") { ctx.runtime.setObjDoubleProp(rx, "rate", readFloatArg0()); ctx.cpu.resumeFromShim(0); return true; }
            if (selStr == "rate") {
                double r = 0.0;
                ctx.runtime.getObjDoubleProp(rx, "rate", r);
                setFloatRet(ctx, static_cast<float>(r));
                return true;
            }
            if (selStr == "timeControlStatus") {
                double r = 0.0;
                ctx.runtime.getObjDoubleProp(rx, "rate", r);
                ctx.cpu.resumeFromShim(r > 0.0 ? 2ULL : 0ULL);
                return true;
            }
            if (selStr == "setVolume:") { ctx.runtime.setObjDoubleProp(rx, "volume", readFloatArg0()); ctx.cpu.resumeFromShim(0); return true; }
            if (selStr == "volume") {
                double v = 1.0;
                ctx.runtime.getObjDoubleProp(rx, "volume", v);
                setFloatRet(ctx, static_cast<float>(v));
                return true;
            }
            if (selStr == "setMuted:") { ctx.runtime.setObjProp(rx, "muted", st.x[2] & 1ULL); ctx.cpu.resumeFromShim(0); return true; }
            if (selStr == "isMuted") { uint64_t m = 0; ctx.runtime.getObjProp(rx, "muted", m); ctx.cpu.resumeFromShim(m & 1ULL); return true; }
            if (selStr == "setActionAtItemEnd:") { ctx.runtime.setObjProp(rx, "actionAtItemEnd", st.x[2]); ctx.cpu.resumeFromShim(0); return true; }
            if (selStr == "actionAtItemEnd") { uint64_t a = 0; ctx.runtime.getObjProp(rx, "actionAtItemEnd", a); ctx.cpu.resumeFromShim(a); return true; }
            if (selStr == "currentTime") { writeCmTimeRet(0, 600, 1u, 0); return true; }
            if (selStr == "seekToTime:completionHandler:") {
                enqueueAvBlock(st.x[3], 1ULL, "avPlayerSeek");
                ctx.cpu.resumeFromShim(0);
                return true;
            }
            if (selStr == "seekToTime:toleranceBefore:toleranceAfter:completionHandler:") {
                enqueueAvBlock(st.x[5], 1ULL, "avPlayerSeekTol");
                ctx.cpu.resumeFromShim(0);
                return true;
            }
            if (selStr == "seekToTime:" || selStr == "seekToTime:toleranceBefore:toleranceAfter:" ||
                selStr == "removeTimeObserver:" || selStr == "setAutomaticallyWaitsToMinimizeStalling:" ||
                selStr == "setAllowsExternalPlayback:" || selStr == "setPreventsDisplaySleepDuringVideoPlayback:") {
                ctx.cpu.resumeFromShim(0);
                return true;
            }
            if (selStr == "automaticallyWaitsToMinimizeStalling" || selStr == "allowsExternalPlayback" ||
                selStr == "preventsDisplaySleepDuringVideoPlayback") {
                ctx.cpu.resumeFromShim(0);
                return true;
            }
            if (selStr == "addPeriodicTimeObserverForInterval:queue:usingBlock:" ||
                selStr == "addBoundaryTimeObserverForTimes:queue:usingBlock:") {
                ctx.cpu.resumeFromShim(ctx.runtime.createObjectInstance("NSObject", 0));
                return true;
            }
        }
    }

    if (instCls == "UIViewController" || instCls.find("ViewController") != std::string::npos) {
        if (selStr == "initWithNibName:bundle:" || selStr == "initWithCoder:" ||
            selStr == "initWithStyle:" || selStr == "initWithContentRect:" ||
            selStr == "initWithActivityIndicatorStyle:" || selStr == "initWithFrame:") {
            logHle(ctx, "HLE [" + rxDesc + " " + selStr + "] -> self");
            ctx.cpu.resumeFromShim(rx);
            return true;
        }
        if (selStr == "setView:") {
            ctx.runtime.setObjProp(rx, "view", st.x[2]);
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "view") {
            uint64_t v = 0;
            if (!ctx.runtime.getObjProp(rx, "view", v) || v == 0) {
                if (inGuestRange(rx + 8ULL, 8ULL, ctx.cpu.memorySize())) {
                    uint64_t cand = 0;
                    std::memcpy(&cand, ctx.cpu.memoryBase() + rx + 8ULL, 8);
                    std::string candCls;
                    uint64_t candPtr = 0;
                    if (cand != 0 && ctx.runtime.lookupObjectInstance(cand, candCls, candPtr) &&
                        (candCls.find("GlView") != std::string::npos ||
                         candCls.find("MTKView") != std::string::npos ||
                         candCls.find("MetalView") != std::string::npos)) {
                        v = cand;
                        ctx.runtime.setObjProp(rx, "view", v);
                    }
                }
                if (v == 0) {
                    v = ctx.runtime.createObjectInstance("UIView", 0);
                    ctx.runtime.setWindowFrame(v, 0.0, 0.0, ctx.runtime.displayWidthPt(), ctx.runtime.displayHeightPt());
                    ctx.runtime.setObjProp(rx, "view", v);
                }
            }
            ctx.cpu.resumeFromShim(v);
            return true;
        }
        if (selStr == "isViewLoaded") {
            uint64_t v = 0;
            ctx.cpu.resumeFromShim((ctx.runtime.getObjProp(rx, "view", v) && v != 0) ? 1ULL : 0ULL);
            return true;
        }
        if (selStr == "supportedInterfaceOrientations") { ctx.cpu.resumeFromShim(24); return true; } // Landscape
        if (selStr == "interfaceOrientation") { ctx.cpu.resumeFromShim(3); return true; } // LandscapeLeft
        if (selStr == "prefersStatusBarHidden" || selStr == "prefersHomeIndicatorAutoHidden" ||
            selStr == "shouldAutorotate" || selStr == "prefersPointerLocked") {
            ctx.cpu.resumeFromShim(1);
            return true;
        }
        if (selStr == "preferredStatusBarStyle") { ctx.cpu.resumeFromShim(1); return true; } // LightContent
        if (selStr == "preferredScreenEdgesDeferringSystemGestures") { ctx.cpu.resumeFromShim(0xF); return true; }
        if (selStr == "setExtendedLayoutIncludesOpaqueBars:" ||
            selStr == "setAutomaticallyAdjustsScrollViewInsets:" ||
            selStr == "setDefinesPresentationContext:" ||
            selStr == "setProvidesPresentationContextTransitionStyle:" ||
            selStr == "setWantsFullScreenLayout:") {
            const std::string key = selStr.substr(3, selStr.size() - 4);
            const uint64_t val = st.x[2] & 1ULL;
            ctx.runtime.setObjProp(rx, key, val);
            logHle(ctx, "HLE [" + rxDesc + " " + selStr + (val ? "YES" : "NO") + "]");
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "extendedLayoutIncludesOpaqueBars") {
            uint64_t v = 0;
            ctx.runtime.getObjProp(rx, "ExtendedLayoutIncludesOpaqueBars", v);
            ctx.cpu.resumeFromShim(v);
            return true;
        }
        if (selStr == "automaticallyAdjustsScrollViewInsets") {
            uint64_t v = 1;
            ctx.runtime.getObjProp(rx, "AutomaticallyAdjustsScrollViewInsets", v);
            ctx.cpu.resumeFromShim(v);
            return true;
        }
        if (selStr == "definesPresentationContext") {
            uint64_t v = 0;
            ctx.runtime.getObjProp(rx, "DefinesPresentationContext", v);
            ctx.cpu.resumeFromShim(v);
            return true;
        }
        if (selStr == "providesPresentationContextTransitionStyle") {
            uint64_t v = 0;
            ctx.runtime.getObjProp(rx, "ProvidesPresentationContextTransitionStyle", v);
            ctx.cpu.resumeFromShim(v);
            return true;
        }
        if (selStr == "wantsFullScreenLayout") {
            uint64_t v = 1;
            ctx.runtime.getObjProp(rx, "WantsFullScreenLayout", v);
            ctx.cpu.resumeFromShim(v);
            return true;
        }
        if (selStr == "setModalPresentationStyle:" || selStr == "setModalTransitionStyle:" ||
            selStr == "setEdgesForExtendedLayout:") {
            const std::string key = selStr.substr(3, selStr.size() - 4);
            ctx.runtime.setObjProp(rx, key, st.x[2]);
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "modalPresentationStyle") {
            uint64_t v = 0;
            ctx.runtime.getObjProp(rx, "ModalPresentationStyle", v);
            ctx.cpu.resumeFromShim(v);
            return true;
        }
        if (selStr == "modalTransitionStyle") {
            uint64_t v = 0;
            ctx.runtime.getObjProp(rx, "ModalTransitionStyle", v);
            ctx.cpu.resumeFromShim(v);
            return true;
        }
        if (selStr == "edgesForExtendedLayout") {
            uint64_t v = 0xF;
            ctx.runtime.getObjProp(rx, "EdgesForExtendedLayout", v);
            ctx.cpu.resumeFromShim(v);
            return true;
        }
        if (selStr == "setPreferredContentSize:") {
            ctx.runtime.setObjDoubleProp(rx, "pcsW", ctx.cpu.getDoubleReg(0));
            ctx.runtime.setObjDoubleProp(rx, "pcsH", ctx.cpu.getDoubleReg(1));
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "preferredContentSize") {
            double w = 0.0, h = 0.0;
            ctx.runtime.getObjDoubleProp(rx, "pcsW", w);
            ctx.runtime.getObjDoubleProp(rx, "pcsH", h);
            ctx.cpu.resumeFromShim(0);
            ctx.cpu.setDoubleReg(0, w);
            ctx.cpu.setDoubleReg(1, h);
            return true;
        }
        if (selStr == "setTitle:") {
            std::string t;
            readObjcStrOrCFStr(ctx, st.x[2], t);
            ctx.runtime.setObjStrProp(rx, "title", t);
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "title") {
            std::string t;
            ctx.runtime.getObjStrProp(rx, "title", t);
            ctx.cpu.resumeFromShim(t.empty() ? 0ULL : ctx.runtime.createStringObject(t));
            return true;
        }
        auto enqueueVcCompletion = [&](uint64_t blk, const char* origin) {
            if (blk < 0x1000ULL || (blk & (1ULL << 63)) != 0ULL || !inGuestRange(blk, 32ULL, memSize)) {
                return;
            }
            uint32_t blkFlags = 0;
            uint64_t inv = 0, descPtr = 0;
            std::memcpy(&blkFlags, mem + blk + 8ULL, 4);
            std::memcpy(&inv, mem + blk + 16ULL, 8);
            std::memcpy(&descPtr, mem + blk + 24ULL, 8);
            if (inv < 0x1000ULL || (inv & 3ULL) != 0ULL || (inv & (1ULL << 63)) != 0ULL ||
                !inGuestRange(inv, 4ULL, memSize)) {
                return;
            }
            uint64_t storedBlk = blk;
            const bool isGlobal = (blkFlags & (1U << 28)) != 0U;
            if (!isGlobal && descPtr != 0 && inGuestRange(descPtr, 16ULL, memSize)) {
                uint64_t blkSize = 0;
                std::memcpy(&blkSize, mem + descPtr + 8ULL, 8);
                if (blkSize >= 32ULL && blkSize <= 4096ULL && inGuestRange(blk, blkSize, memSize)) {
                    const uint64_t heapBlk = allocGuestHeap(ctx, blkSize, false);
                    if (heapBlk != 0 && inGuestRange(heapBlk, blkSize, memSize)) {
                        std::memcpy(mem + heapBlk, mem + blk, static_cast<size_t>(blkSize));
                        storedBlk = heapBlk;
                    }
                }
            }
            if (ctx.gcdPendingBlocks.size() >= 128u) {
                ctx.gcdPendingBlocks.erase(ctx.gcdPendingBlocks.begin());
                ctx.gcdDropCount++;
            }
            PendingGcdBlock pb;
            pb.queuePtr = 0;
            pb.blockPtr = storedBlk;
            pb.invokePtr = inv;
            pb.isMainQueue = true;
            pb.origin = origin;
            ctx.gcdPendingBlocks.push_back(pb);
            ctx.gcdEnqueueCount++;
            ctx.coopYieldRequested = true;
        };
        if (selStr == "presentViewController:animated:completion:") {
            const uint64_t vc = st.x[2];
            const bool anim = (st.x[3] & 1ULL) != 0ULL;
            const uint64_t comp = st.x[4];
            if (vc != 0) {
                ctx.runtime.setObjProp(rx, "presentedVC", vc);
                ctx.runtime.setObjProp(vc, "presentingVC", rx);
            }
            std::string vcCls;
            uint64_t vcClsPtr = 0;
            const bool hasVcCls = (vc != 0 && ctx.runtime.lookupObjectInstance(vc, vcCls, vcClsPtr));
            std::ostringstream os;
            os << "HLE [" << rxDesc << " presentViewController:"
               << (hasVcCls ? vcCls : "id") << "(0x" << std::hex << vc << ")"
               << " animated:" << (anim ? "YES" : "NO")
               << " comp=0x" << comp << "]";
            logHle(ctx, os.str());
            enqueueVcCompletion(comp, "presentVC");
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "dismissViewControllerAnimated:completion:") {
            const bool anim = (st.x[2] & 1ULL) != 0ULL;
            const uint64_t comp = st.x[3];
            uint64_t presented = 0, presenting = 0;
            if (ctx.runtime.getObjProp(rx, "presentedVC", presented) && presented != 0) {
                ctx.runtime.setObjProp(presented, "presentingVC", 0);
                ctx.runtime.setObjProp(rx, "presentedVC", 0);
            } else if (ctx.runtime.getObjProp(rx, "presentingVC", presenting) && presenting != 0) {
                ctx.runtime.setObjProp(presenting, "presentedVC", 0);
                ctx.runtime.setObjProp(rx, "presentingVC", 0);
            }
            std::ostringstream os;
            os << "HLE [" << rxDesc << " dismissViewControllerAnimated:"
               << (anim ? "YES" : "NO") << " comp=0x" << std::hex << comp << "]";
            logHle(ctx, os.str());
            enqueueVcCompletion(comp, "dismissVC");
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "presentedViewController") {
            uint64_t v = 0;
            ctx.runtime.getObjProp(rx, "presentedVC", v);
            ctx.cpu.resumeFromShim(v);
            return true;
        }
        if (selStr == "presentingViewController") {
            uint64_t v = 0;
            ctx.runtime.getObjProp(rx, "presentingVC", v);
            ctx.cpu.resumeFromShim(v);
            return true;
        }
        if (selStr == "parentViewController" || selStr == "navigationController" ||
            selStr == "tabBarController" || selStr == "childViewControllerForStatusBarHidden" ||
            selStr == "childViewControllerForStatusBarStyle" ||
            selStr == "childViewControllerForHomeIndicatorAutoHidden" ||
            selStr == "childViewControllerForScreenEdgesDeferringSystemGestures" ||
            selStr == "viewDidLoad" || selStr == "loadView" ||
            selStr == "viewWillAppear:" || selStr == "viewDidAppear:" ||
            selStr == "viewWillDisappear:" || selStr == "viewDidDisappear:" ||
            selStr == "viewWillLayoutSubviews" || selStr == "viewDidLayoutSubviews" ||
            selStr == "didReceiveMemoryWarning" ||
            selStr == "addChildViewController:" || selStr == "removeFromParentViewController" ||
            selStr == "willMoveToParentViewController:" || selStr == "didMoveToParentViewController:" ||
            selStr == "setNeedsStatusBarAppearanceUpdate" ||
            selStr == "setNeedsUpdateOfHomeIndicatorAutoHidden" ||
            selStr == "setNeedsUpdateOfScreenEdgesDeferringSystemGestures" ||
            selStr == "setNeedsUpdateOfPrefersPointerLocked") {
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "childViewControllers") {
            ctx.cpu.resumeFromShim(ctx.runtime.createObjectInstance("NSArray", 0));
            return true;
        }
    }

    if (instCls == "NSURLRequest" || instCls == "NSMutableURLRequest") {
        if (selStr == "initWithURL:" || selStr == "initWithURL:cachePolicy:timeoutInterval:") {
            ctx.runtime.setObjProp(rx, "URL", st.x[2]);
            ctx.runtime.setObjStrProp(rx, "HTTPMethod", "GET");
            if (selStr == "initWithURL:cachePolicy:timeoutInterval:") {
                ctx.runtime.setObjProp(rx, "cachePolicy", st.x[3]);
                ctx.runtime.setObjDoubleProp(rx, "timeoutInterval", ctx.cpu.getDoubleReg(0));
            } else {
                ctx.runtime.setObjDoubleProp(rx, "timeoutInterval", 60.0);
            }
            ctx.cpu.resumeFromShim(rx);
            return true;
        }
        if (selStr == "URL" || selStr == "HTTPBody" || selStr == "mainDocumentURL") {
            uint64_t v = 0;
            ctx.runtime.getObjProp(rx, selStr, v);
            ctx.cpu.resumeFromShim(v);
            return true;
        }
        if (selStr == "HTTPMethod") {
            std::string m = "GET";
            ctx.runtime.getObjStrProp(rx, "HTTPMethod", m);
            ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(m));
            return true;
        }
        if (selStr == "setHTTPMethod:") {
            std::string m;
            readObjcStrOrCFStr(ctx, st.x[2], m);
            ctx.runtime.setObjStrProp(rx, "HTTPMethod", m.empty() ? "GET" : m);
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "setHTTPBody:") {
            ctx.runtime.setObjProp(rx, "HTTPBody", st.x[2]);
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "setMainDocumentURL:") {
            ctx.runtime.setObjProp(rx, "mainDocumentURL", st.x[2]);
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "allHTTPHeaderFields") {
            uint64_t d = 0;
            if (!ctx.runtime.getObjProp(rx, "headers", d) || d == 0) {
                d = ctx.runtime.createObjectInstance("NSMutableDictionary", 0);
                ctx.runtime.setObjProp(rx, "headers", d);
            }
            ctx.cpu.resumeFromShim(d);
            return true;
        }
        if (selStr == "setAllHTTPHeaderFields:") {
            ctx.runtime.setObjProp(rx, "headers", st.x[2]);
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "valueForHTTPHeaderField:") {
            uint64_t d = 0;
            uint64_t outVal = 0;
            std::string k;
            if (ctx.runtime.getObjProp(rx, "headers", d) && d != 0 && readObjcStrOrCFStr(ctx, st.x[2], k)) {
                ctx.runtime.dictGet(d, k, outVal);
            }
            ctx.cpu.resumeFromShim(outVal);
            return true;
        }
        if (selStr == "setValue:forHTTPHeaderField:" || selStr == "addValue:forHTTPHeaderField:") {
            uint64_t d = 0;
            if (!ctx.runtime.getObjProp(rx, "headers", d) || d == 0) {
                d = ctx.runtime.createObjectInstance("NSMutableDictionary", 0);
                ctx.runtime.setObjProp(rx, "headers", d);
            }
            std::string k;
            if (readObjcStrOrCFStr(ctx, st.x[3], k)) {
                if (st.x[2] != 0) ctx.runtime.dictSet(d, k, st.x[2]);
                else ctx.runtime.dictRemove(d, k);
            }
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "timeoutInterval") {
            double v = 60.0;
            ctx.runtime.getObjDoubleProp(rx, "timeoutInterval", v);
            setDoubleRet(ctx, v);
            return true;
        }
        if (selStr == "setTimeoutInterval:") {
            ctx.runtime.setObjDoubleProp(rx, "timeoutInterval", ctx.cpu.getDoubleReg(0));
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "cachePolicy" || selStr == "networkServiceType") {
            uint64_t v = 0;
            ctx.runtime.getObjProp(rx, selStr, v);
            ctx.cpu.resumeFromShim(v);
            return true;
        }
        if (selStr == "setCachePolicy:" || selStr == "setNetworkServiceType:" ||
            selStr == "setAllowsCellularAccess:" || selStr == "setHTTPShouldHandleCookies:" ||
            selStr == "setHTTPShouldUsePipelining:") {
            const std::string key = (selStr == "setCachePolicy:") ? "cachePolicy"
                : (selStr == "setNetworkServiceType:") ? "networkServiceType"
                : (selStr == "setAllowsCellularAccess:") ? "allowsCellularAccess"
                : (selStr == "setHTTPShouldHandleCookies:") ? "HTTPShouldHandleCookies"
                : "HTTPShouldUsePipelining";
            ctx.runtime.setObjProp(rx, key, st.x[2]);
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "allowsCellularAccess" || selStr == "HTTPShouldHandleCookies" ||
            selStr == "HTTPShouldUsePipelining") {
            uint64_t v = 1;
            ctx.runtime.getObjProp(rx, selStr, v);
            ctx.cpu.resumeFromShim(v);
            return true;
        }
        if (selStr == "copy" || selStr == "mutableCopy") {
            const std::string targetCls = (selStr == "mutableCopy") ? "NSMutableURLRequest" : instCls;
            const uint64_t c = ctx.runtime.createObjectInstance(targetCls, 0);
            uint64_t url = 0;
            if (ctx.runtime.getObjProp(rx, "URL", url)) ctx.runtime.setObjProp(c, "URL", url);
            std::string m = "GET";
            ctx.runtime.getObjStrProp(rx, "HTTPMethod", m);
            ctx.runtime.setObjStrProp(c, "HTTPMethod", m);
            double t = 60.0;
            ctx.runtime.getObjDoubleProp(rx, "timeoutInterval", t);
            ctx.runtime.setObjDoubleProp(c, "timeoutInterval", t);
            ctx.cpu.resumeFromShim(c);
            return true;
        }
    }

    if (instCls == "NSURLConnection") {
        if (selStr == "initWithRequest:delegate:" || selStr == "initWithRequest:delegate:startImmediately:") {
            ctx.runtime.setObjProp(rx, "request", st.x[2]);
            ctx.runtime.setObjProp(rx, "delegate", st.x[3]);
            logHle(ctx, "HLE [NSURLConnection " + selStr + "] (offline; no remote connection opened)");
            ctx.cpu.resumeFromShim(rx);
            return true;
        }
        ctx.cpu.resumeFromShim(0);
        return true;
    }

    if (instCls == "NSURLSession") {
        if (selStr == "dataTaskWithRequest:" || selStr == "dataTaskWithURL:" ||
            selStr == "dataTaskWithRequest:completionHandler:" ||
            selStr == "dataTaskWithURL:completionHandler:" ||
            selStr == "downloadTaskWithRequest:" || selStr == "downloadTaskWithURL:" ||
            selStr == "uploadTaskWithRequest:fromData:" || selStr == "uploadTaskWithRequest:fromFile:") {
            const std::string taskCls = (selStr.rfind("downloadTask", 0) == 0) ? "NSURLSessionDownloadTask"
                : (selStr.rfind("uploadTask", 0) == 0) ? "NSURLSessionUploadTask" : "NSURLSessionDataTask";
            const uint64_t task = ctx.runtime.createObjectInstance(taskCls, 0);
            ctx.runtime.setObjProp(task, "originalRequest", st.x[2]);
            ctx.runtime.setObjProp(task, "currentRequest", st.x[2]);
            ctx.runtime.setObjProp(task, "state", 3ULL); // NSURLSessionTaskStateCompleted (offline)
            const uint64_t e = ctx.runtime.createObjectInstance("NSError", 0);
            ctx.runtime.setObjStrProp(e, "domain", "NSURLErrorDomain");
            ctx.runtime.setObjProp(e, "code", static_cast<uint64_t>(-1009LL));
            ctx.runtime.setObjProp(task, "error", e);
            logHle(ctx, "HLE [NSURLSession " + selStr + "] -> offline task (NSURLError -1009)");
            ctx.cpu.resumeFromShim(task);
            return true;
        }
        if (selStr == "configuration" || selStr == "delegate") {
            uint64_t v = 0;
            ctx.runtime.getObjProp(rx, selStr, v);
            ctx.cpu.resumeFromShim(v);
            return true;
        }
        ctx.cpu.resumeFromShim(0);
        return true;
    }

    if (instCls == "NSURLSessionTask" || instCls == "NSURLSessionDataTask" ||
        instCls == "NSURLSessionDownloadTask" || instCls == "NSURLSessionUploadTask") {
        if (selStr == "state") {
            uint64_t v = 3ULL;
            ctx.runtime.getObjProp(rx, "state", v);
            ctx.cpu.resumeFromShim(v);
            return true;
        }
        if (selStr == "taskIdentifier") {
            ctx.cpu.resumeFromShim(rx & 0xFFFFULL);
            return true;
        }
        if (selStr == "originalRequest" || selStr == "currentRequest" || selStr == "error") {
            uint64_t v = 0;
            ctx.runtime.getObjProp(rx, selStr, v);
            ctx.cpu.resumeFromShim(v);
            return true;
        }
        if (selStr == "response") {
            ctx.cpu.resumeFromShim(0ULL);
            return true;
        }
        if (selStr == "priority") {
            double v = 0.5;
            ctx.runtime.getObjDoubleProp(rx, "priority", v);
            setFloatRet(ctx, static_cast<float>(v));
            return true;
        }
        if (selStr == "taskDescription") {
            std::string s;
            ctx.runtime.getObjStrProp(rx, "taskDescription", s);
            ctx.cpu.resumeFromShim(s.empty() ? 0ULL : ctx.runtime.createStringObject(s));
            return true;
        }
        if (selStr == "setTaskDescription:") {
            std::string s;
            readObjcStrOrCFStr(ctx, st.x[2], s);
            ctx.runtime.setObjStrProp(rx, "taskDescription", s);
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        ctx.cpu.resumeFromShim(0);
        return true;
    }

    if (instCls == "NSURLSessionConfiguration") {
        if (selStr == "timeoutIntervalForRequest" || selStr == "timeoutIntervalForResource") {
            double v = (selStr == "timeoutIntervalForRequest") ? 60.0 : 604800.0;
            ctx.runtime.getObjDoubleProp(rx, selStr, v);
            setDoubleRet(ctx, v);
            return true;
        }
        if (selStr == "setTimeoutIntervalForRequest:" || selStr == "setTimeoutIntervalForResource:") {
            const std::string key = (selStr == "setTimeoutIntervalForRequest:")
                ? "timeoutIntervalForRequest" : "timeoutIntervalForResource";
            ctx.runtime.setObjDoubleProp(rx, key, ctx.cpu.getDoubleReg(0));
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        if (selStr == "HTTPAdditionalHeaders" || selStr == "URLCache" || selStr == "HTTPCookieStorage" ||
            selStr == "requestCachePolicy" || selStr == "networkServiceType") {
            uint64_t v = 0;
            ctx.runtime.getObjProp(rx, selStr, v);
            ctx.cpu.resumeFromShim(v);
            return true;
        }
        if (selStr == "allowsCellularAccess") {
            uint64_t v = 0;
            ctx.runtime.getObjProp(rx, "allowsCellularAccess", v);
            ctx.cpu.resumeFromShim(v);
            return true;
        }
        ctx.cpu.resumeFromShim(0);
        return true;
    }

    if (instCls == "NSURLComponents") {
        std::string s;
        ctx.runtime.getObjStrProp(rx, "string", s);
        if (selStr == "URL") {
            uint64_t u = 0;
            if (!ctx.runtime.getObjProp(rx, "URL", u) || u == 0) {
                u = ctx.runtime.createObjectInstance("NSURL", 0);
                ctx.runtime.setObjStrProp(u, "path", s);
                ctx.runtime.setObjProp(u, "isFileURL", s.rfind("file://", 0) == 0 ? 1ULL : 0ULL);
            }
            ctx.cpu.resumeFromShim(u);
            return true;
        }
        if (selStr == "string") {
            ctx.cpu.resumeFromShim(ctx.runtime.createStringObject(s));
            return true;
        }
        if (selStr == "queryItems") {
            ctx.cpu.resumeFromShim(ctx.runtime.createObjectInstance("NSArray", 0));
            return true;
        }
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }

    if (instCls == "NSURLCache") {
        if (selStr == "memoryCapacity" || selStr == "diskCapacity") {
            uint64_t v = 0;
            ctx.runtime.getObjProp(rx, selStr, v);
            ctx.cpu.resumeFromShim(v);
            return true;
        }
        if (selStr == "setMemoryCapacity:" || selStr == "setDiskCapacity:") {
            ctx.runtime.setObjProp(rx, selStr == "setMemoryCapacity:" ? "memoryCapacity" : "diskCapacity", st.x[2]);
            ctx.cpu.resumeFromShim(0);
            return true;
        }
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }

    if (instCls == "NSURLResponse" || instCls == "NSHTTPURLResponse") {
        if (selStr == "URL") {
            uint64_t u = 0;
            ctx.runtime.getObjProp(rx, "URL", u);
            ctx.cpu.resumeFromShim(u);
            return true;
        }
        if (selStr == "allHeaderFields") {
            ctx.cpu.resumeFromShim(ctx.runtime.createObjectInstance("NSDictionary", 0));
            return true;
        }
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }

    if (instCls == "CKContainer") {
        if (selStr == "containerIdentifier") {
            ctx.cpu.resumeFromShim(ctx.runtime.createStringObject("offline.unavailable"));
            return true;
        }
        ctx.cpu.resumeFromShim(0ULL);
        return true;
    }

    return false;
}

} // namespace loko2k
