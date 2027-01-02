#include "loko2k_subsystems.h"
#include <sys/mman.h>
#include <sys/time.h>
#include <algorithm>
#include <climits>
#include <cmath>
#include <cstring>
#include <iomanip>
#include <limits>
#include <sstream>

namespace loko2k {

namespace {
bool evalCond(uint64_t pstate, uint32_t cond) {
    const bool n = ((pstate >> 31) & 1ULL) != 0;
    const bool z = ((pstate >> 30) & 1ULL) != 0;
    const bool c = ((pstate >> 29) & 1ULL) != 0;
    const bool v = ((pstate >> 28) & 1ULL) != 0;
    switch (cond & 0xFu) {
        case 0x0: return z;
        case 0x1: return !z;
        case 0x2: return c;
        case 0x3: return !c;
        case 0x4: return n;
        case 0x5: return !n;
        case 0x6: return v;
        case 0x7: return !v;
        case 0x8: return c && !z;
        case 0x9: return !c || z;
        case 0xA: return (n == v);
        case 0xB: return (n != v);
        case 0xC: return !z && (n == v);
        case 0xD: return z || (n != v);
        default: return true;
    }
}

void setAddSubFlags(uint64_t& pstate, bool sf, bool isSub, uint64_t lhs, uint64_t rhs, uint64_t res) {
    const uint64_t signMask = sf ? (1ULL << 63) : (1ULL << 31);
    const uint64_t nBit = (res & signMask) ? 1ULL : 0ULL;
    const uint64_t zBit = (res == 0) ? 1ULL : 0ULL;
    const uint64_t cBit = isSub ? (lhs >= rhs ? 1ULL : 0ULL) : (res < lhs ? 1ULL : 0ULL);
    const uint64_t vBit = isSub
        ? (((lhs ^ rhs) & (lhs ^ res) & signMask) ? 1ULL : 0ULL)
        : ((~(lhs ^ rhs) & (lhs ^ res) & signMask) ? 1ULL : 0ULL);
    pstate = (pstate & ~0xF0000000ULL) | (nBit << 31) | (zBit << 30) | (cBit << 29) | (vBit << 28);
}

bool decodeLogicalImm(bool sf, uint32_t n, uint32_t immr, uint32_t imms, uint64_t& outMask) {
    const uint32_t lenVal = (n << 6) | (~imms & 0x3Fu);
    if (lenVal == 0) return false;
    int len = 31 - __builtin_clz(lenVal);
    if (len < 1) return false;
    const uint32_t esize = 1u << static_cast<uint32_t>(len);
    const uint32_t levels = esize - 1u;
    const uint32_t s = imms & levels;
    const uint32_t r = immr & levels;
    if (s == levels) return false;
    uint64_t welem = (s + 1u == 64u) ? ~0ULL : ((1ULL << (s + 1u)) - 1ULL);
    if (r != 0u) {
        const uint64_t emask = (esize == 64u) ? ~0ULL : ((1ULL << esize) - 1ULL);
        welem = ((welem >> r) | (welem << (esize - r))) & emask;
    }
    uint64_t result = welem;
    for (uint32_t i = esize; i < 64u; i <<= 1) {
        result |= (result << i);
    }
    outMask = sf ? result : (result & 0xFFFFFFFFULL);
    return true;
}

uint64_t expandVfpImm64(uint32_t imm8) {
    const uint64_t sign = static_cast<uint64_t>((imm8 >> 7) & 1u) << 63;
    const uint64_t exp = (((imm8 >> 6) & 1u) ? 0x3FCULL : 0x400ULL) | static_cast<uint64_t>((imm8 >> 4) & 0x3u);
    const uint64_t frac = static_cast<uint64_t>(imm8 & 0xFu) << 48;
    return sign | (exp << 52) | frac;
}

uint32_t expandVfpImm32(uint32_t imm8) {
    const uint32_t sign = ((imm8 >> 7) & 1u) << 31;
    const uint32_t exp = (((imm8 >> 6) & 1u) ? 0x7Cu : 0x80u) | ((imm8 >> 4) & 0x3u);
    const uint32_t frac = (imm8 & 0xFu) << 19;
    return sign | (exp << 23) | frac;
}

inline bool isChainedBindTag(uint64_t ptr) {
    // DYLD_CHAINED_PTR_64_OFFSET bind tag: bit 63 = 1, reserved bits 32..50 = 0
    return (ptr & (1ULL << 63)) != 0 && ((ptr >> 32) & 0x7FFFFULL) == 0;
}

std::string formatMemAddrDetail(uint64_t addr, uint32_t rn, uint64_t base, int64_t off) {
    std::ostringstream eo;
    eo << "addr=0x" << std::hex << addr
       << " base(" << (rn == 31 ? "SP" : ("X" + std::to_string(rn))) << ")=0x" << base
       << " off=" << (off < 0 ? "-0x" : "0x")
       << (off < 0 ? (0ULL - static_cast<uint64_t>(off)) : static_cast<uint64_t>(off));
    return eo.str();
}

struct FastTraceSink {
    std::ostringstream* os = nullptr;

    template <typename T>
    inline FastTraceSink& operator<<(const T& val) {
        if (__builtin_expect(os != nullptr, 0)) {
            *os << val;
        }
        return *this;
    }

    inline FastTraceSink& operator<<(std::ostream& (*manip)(std::ostream&)) {
        if (__builtin_expect(os != nullptr, 0)) {
            *os << manip;
        }
        return *this;
    }

    inline FastTraceSink& operator<<(std::basic_ios<char>& (*manip)(std::basic_ios<char>&)) {
        if (__builtin_expect(os != nullptr, 0)) {
            *os << manip;
        }
        return *this;
    }

    inline FastTraceSink& operator<<(std::ios_base& (*manip)(std::ios_base&)) {
        if (__builtin_expect(os != nullptr, 0)) {
            *os << manip;
        }
        return *this;
    }

    inline std::string str() const {
        return __builtin_expect(os != nullptr, 0) ? os->str() : std::string();
    }
};
} // namespace

Arm64Engine::~Arm64Engine() {
    shutdown();
}

EngineStatus Arm64Engine::initialize(size_t guestMemoryBytes, int32_t threadCount) {
    shutdown();
    if (guestMemoryBytes == 0) return EngineStatus::InvalidArgument;

    void* ptr = mmap(
        nullptr,
        guestMemoryBytes,
        PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS,
        -1,
        0
    );
    if (ptr == MAP_FAILED) {
        return EngineStatus::MemoryAllocationFailed;
    }

    memoryBase_ = static_cast<uint8_t*>(ptr);
    memorySize_ = guestMemoryBytes;
    threadCount_ = threadCount > 0 ? threadCount : 1;
    crc32AccelCalls_ = 0;
    crc32AccelBytes_ = 0;
    lzCopyAccelCalls_ = 0;
    lzCopyAccelBytes_ = 0;
    rans318fAccelCalls_ = 0;
    rans318fAccelBytes_ = 0;
    strEqAccelCalls_ = 0;
    strEqSigChecked_ = false;
    strEqSigOk_ = false;
    strCmpAccelCalls_ = 0;
    strCmpSigChecked_ = false;
    strCmpSigOk_ = false;
    currentMachTid_ = 0x102ULL;
    hotTidAccelCalls_ = 0;
    hotTidSigChecked_ = false;
    hotTidSigOk_ = false;
    stackChkGuardEnabled_ = false;
    stackChkGuardOrdinal_ = 0;
    stackChkGuardOrdinalMask_ = 0x00FFFFFFULL;
    stackChkGuardVal_ = 0;
    stackGuardFastCalls_ = 0;
    fastMutexCtx_ = nullptr;
    inInitPhase_ = true;
    vcMtxLockFastCalls_ = 0;
    vcMtxUnlockFastCalls_ = 0;
    vcMtxLockSigChecked_ = false;
    vcMtxLockSigOk_ = false;
    vcMtxUnlockSigChecked_ = false;
    vcMtxUnlockSigOk_ = false;
    w18MtxFastCalls_ = 0;
    w18MtxLockSigChecked_ = false;
    w18MtxLockSigOk_ = false;
    w18MtxUnlockSigChecked_ = false;
    w18MtxUnlockSigOk_ = false;
    poolPopFastCalls_ = 0;
    poolPopSigChecked_ = false;
    poolPopSigOk_ = false;
    poolPushFastCalls_ = 0;
    poolPushSigChecked_ = false;
    poolPushSigOk_ = false;
    hotSymTagsData_ = nullptr;
    hotSymTagsCount_ = 0;
    hotSymOrdinalMask_ = 0x00FFFFFFULL;
    hotTlsFastCalls_ = 0;
    hotTlsSigChecked_ = false;
    hotTlsSigOk_ = false;
    fastMemcpyCalls_ = 0;
    fastMemcpySigChecked_ = false;
    fastMemcpySigOk_ = false;
    fastStrlenCalls_ = 0;
    fastStrlenSigChecked_ = false;
    fastStrlenSigOk_ = false;
    fastStrncmpCalls_ = 0;
    fastStrncmpSigChecked_ = false;
    fastStrncmpSigOk_ = false;
    fastTlsGetSpecCalls_ = 0;
    fastTlsGetSpecSigChecked_ = false;
    fastTlsGetSpecSigOk_ = false;
    fastBzeroCalls_ = 0;
    fastBzeroSigChecked_ = false;
    fastBzeroSigOk_ = false;
    fastGtodCalls_ = 0;
    fastGtodSigChecked_ = false;
    fastGtodSigOk_ = false;
    scan2d07Calls_ = 0;
    scan2d07SigChecked_ = false;
    scan2d07SigOk_ = false;
    neonFastOps_ = 0;
    fallbackSteps_ = 0;
    fallbackSamples_.fill({});
    state_ = {};
    return EngineStatus::Ok;
}

void Arm64Engine::shutdown() {
    if (memoryBase_ != nullptr && memorySize_ > 0) {
        munmap(memoryBase_, memorySize_);
    }
    memoryBase_ = nullptr;
    memorySize_ = 0;
    lastTrapTarget_ = 0;
    lastTrapIsDataBind_ = false;
    lastTrapDestReg_ = 0;
    nullWriteCount_ = 0;
    crc32AccelCalls_ = 0;
    crc32AccelBytes_ = 0;
    lzCopyAccelCalls_ = 0;
    lzCopyAccelBytes_ = 0;
    rans318fAccelCalls_ = 0;
    rans318fAccelBytes_ = 0;
    strEqAccelCalls_ = 0;
    strEqSigChecked_ = false;
    strEqSigOk_ = false;
    strCmpAccelCalls_ = 0;
    strCmpSigChecked_ = false;
    strCmpSigOk_ = false;
    currentMachTid_ = 0x102ULL;
    hotTidAccelCalls_ = 0;
    hotTidSigChecked_ = false;
    hotTidSigOk_ = false;
    stackChkGuardEnabled_ = false;
    stackChkGuardOrdinal_ = 0;
    stackChkGuardOrdinalMask_ = 0x00FFFFFFULL;
    stackChkGuardVal_ = 0;
    stackGuardFastCalls_ = 0;
    fastMutexCtx_ = nullptr;
    inInitPhase_ = true;
    vcMtxLockFastCalls_ = 0;
    vcMtxUnlockFastCalls_ = 0;
    vcMtxLockSigChecked_ = false;
    vcMtxLockSigOk_ = false;
    vcMtxUnlockSigChecked_ = false;
    vcMtxUnlockSigOk_ = false;
    w18MtxFastCalls_ = 0;
    w18MtxLockSigChecked_ = false;
    w18MtxLockSigOk_ = false;
    w18MtxUnlockSigChecked_ = false;
    w18MtxUnlockSigOk_ = false;
    poolPopFastCalls_ = 0;
    poolPopSigChecked_ = false;
    poolPopSigOk_ = false;
    poolPushFastCalls_ = 0;
    poolPushSigChecked_ = false;
    poolPushSigOk_ = false;
    hotSymTagsData_ = nullptr;
    hotSymTagsCount_ = 0;
    hotSymOrdinalMask_ = 0x00FFFFFFULL;
    hotTlsFastCalls_ = 0;
    hotTlsSigChecked_ = false;
    hotTlsSigOk_ = false;
    fastMemcpyCalls_ = 0;
    fastMemcpySigChecked_ = false;
    fastMemcpySigOk_ = false;
    fastStrlenCalls_ = 0;
    fastStrlenSigChecked_ = false;
    fastStrlenSigOk_ = false;
    fastStrncmpCalls_ = 0;
    fastStrncmpSigChecked_ = false;
    fastStrncmpSigOk_ = false;
    fastTlsGetSpecCalls_ = 0;
    fastTlsGetSpecSigChecked_ = false;
    fastTlsGetSpecSigOk_ = false;
    fastBzeroCalls_ = 0;
    fastBzeroSigChecked_ = false;
    fastBzeroSigOk_ = false;
    fastGtodCalls_ = 0;
    fastGtodSigChecked_ = false;
    fastGtodSigOk_ = false;
    scan2d07Calls_ = 0;
    scan2d07SigChecked_ = false;
    scan2d07SigOk_ = false;
    neonFastOps_ = 0;
    fallbackSteps_ = 0;
    fallbackSamples_.fill({});
    firstNullWritePc_ = 0;
    firstNullWriteLr_ = 0;
    firstNullWriteAddr_ = 0;
    firstNullWriteVal_ = 0;
    state_ = {};
}

EngineStatus Arm64Engine::loadEntry(uint64_t entryPc, uint64_t initialSp) {
    if (!memoryBase_) return EngineStatus::NotInitialized;
    state_ = {};
    state_.pc = entryPc;
    state_.sp = initialSp;
    state_.halted = false;
    lastTrapTarget_ = 0;
    lastTrapIsDataBind_ = false;
    lastTrapDestReg_ = 0;
    nullWriteCount_ = 0;
    crc32AccelCalls_ = 0;
    crc32AccelBytes_ = 0;
    lzCopyAccelCalls_ = 0;
    lzCopyAccelBytes_ = 0;
    rans318fAccelCalls_ = 0;
    rans318fAccelBytes_ = 0;
    strEqAccelCalls_ = 0;
    strEqSigChecked_ = false;
    strEqSigOk_ = false;
    strCmpAccelCalls_ = 0;
    strCmpSigChecked_ = false;
    strCmpSigOk_ = false;
    currentMachTid_ = 0x102ULL;
    hotTidAccelCalls_ = 0;
    hotTidSigChecked_ = false;
    hotTidSigOk_ = false;
    stackGuardFastCalls_ = 0;
    vcMtxLockFastCalls_ = 0;
    vcMtxUnlockFastCalls_ = 0;
    vcMtxLockSigChecked_ = false;
    vcMtxLockSigOk_ = false;
    vcMtxUnlockSigChecked_ = false;
    vcMtxUnlockSigOk_ = false;
    w18MtxFastCalls_ = 0;
    w18MtxLockSigChecked_ = false;
    w18MtxLockSigOk_ = false;
    w18MtxUnlockSigChecked_ = false;
    w18MtxUnlockSigOk_ = false;
    poolPopFastCalls_ = 0;
    poolPopSigChecked_ = false;
    poolPopSigOk_ = false;
    poolPushFastCalls_ = 0;
    poolPushSigChecked_ = false;
    poolPushSigOk_ = false;
    hotTlsFastCalls_ = 0;
    hotTlsSigChecked_ = false;
    hotTlsSigOk_ = false;
    fastMemcpyCalls_ = 0;
    fastMemcpySigChecked_ = false;
    fastMemcpySigOk_ = false;
    fastStrlenCalls_ = 0;
    fastStrlenSigChecked_ = false;
    fastStrlenSigOk_ = false;
    fastStrncmpCalls_ = 0;
    fastStrncmpSigChecked_ = false;
    fastStrncmpSigOk_ = false;
    fastTlsGetSpecCalls_ = 0;
    fastTlsGetSpecSigChecked_ = false;
    fastTlsGetSpecSigOk_ = false;
    fastBzeroCalls_ = 0;
    fastBzeroSigChecked_ = false;
    fastBzeroSigOk_ = false;
    fastGtodCalls_ = 0;
    fastGtodSigChecked_ = false;
    fastGtodSigOk_ = false;
    scan2d07Calls_ = 0;
    scan2d07SigChecked_ = false;
    scan2d07SigOk_ = false;
    neonFastOps_ = 0;
    fallbackSteps_ = 0;
    fallbackSamples_.fill({});
    firstNullWritePc_ = 0;
    firstNullWriteLr_ = 0;
    firstNullWriteAddr_ = 0;
    firstNullWriteVal_ = 0;
    firstNullWriteX0_ = 0;
    firstNullWriteX19_ = 0;
    firstNullWriteX20_ = 0;
    firstNullWriteX21_ = 0;
    firstNullWriteBt_.fill(0);
    firstNullWriteBtCount_ = 0;
    return EngineStatus::Ok;
}

void Arm64Engine::recordNullWrite(uint64_t pc, uint64_t addr, uint64_t val) {
    if (nullWriteCount_ == 0) {
        firstNullWritePc_ = pc;
        firstNullWriteLr_ = state_.x[30];
        firstNullWriteAddr_ = addr;
        firstNullWriteVal_ = val;
        firstNullWriteX0_ = state_.x[0];
        firstNullWriteX19_ = state_.x[19];
        firstNullWriteX20_ = state_.x[20];
        firstNullWriteX21_ = state_.x[21];
        firstNullWriteBtCount_ = 0;
        uint64_t fp = state_.x[29];
        while (memoryBase_ && firstNullWriteBtCount_ < firstNullWriteBt_.size() &&
               fp >= 0x1000ULL && (fp & 0x7ULL) == 0ULL &&
               fp <= memorySize_ && memorySize_ - fp >= 16u) {
            uint64_t nextFp = 0;
            uint64_t retLr = 0;
            std::memcpy(&nextFp, memoryBase_ + fp, 8);
            std::memcpy(&retLr, memoryBase_ + fp + 8, 8);
            if (retLr == 0ULL) break;
            firstNullWriteBt_[firstNullWriteBtCount_++] = retLr;
            if (nextFp <= fp) break;
            fp = nextFp;
        }
    }
    nullWriteCount_++;
}

void Arm64Engine::resumeFromShim(uint64_t returnValueX0) {
    state_.x[0] = returnValueX0;
    state_.pc = state_.x[30];
    state_.halted = (state_.pc == 0);
    state_.instructionsExecuted++;
    lastTrapTarget_ = 0;
    lastTrapIsDataBind_ = false;
    lastTrapDestReg_ = 0;
}

void Arm64Engine::resumeAt(uint64_t nextPc) {
    state_.pc = nextPc;
    state_.halted = (nextPc == 0);
    lastTrapTarget_ = 0;
    lastTrapIsDataBind_ = false;
    lastTrapDestReg_ = 0;
}

void Arm64Engine::completeDataBindLoad(uint32_t destReg, uint64_t value) {
    if (destReg < 31) {
        state_.x[destReg] = lastTrapIsDataBind32_ ? (value & 0xFFFFFFFFULL) : value;
    }
    state_.pc += 4;
    state_.halted = false;
    state_.instructionsExecuted++;
    lastTrapTarget_ = 0;
    lastTrapIsDataBind_ = false;
    lastTrapIsDataBind32_ = false;
    lastTrapDestReg_ = 0;
}

void Arm64Engine::setDoubleReg(uint32_t idx, double value) {
    if (idx >= state_.v.size()) return;
    state_.v[idx].hi = 0;
    std::memcpy(&state_.v[idx].lo, &value, sizeof(double));
}

double Arm64Engine::getDoubleReg(uint32_t idx) const {
    if (idx >= state_.v.size()) return 0.0;
    double value = 0.0;
    std::memcpy(&value, &state_.v[idx].lo, sizeof(double));
    return value;
}

void Arm64Engine::enterMethod(uint64_t methodPc, uint64_t x0, uint64_t x1, uint64_t x2, uint64_t x3) {
    state_.pc = methodPc;
    state_.x[0] = x0;
    state_.x[1] = x1;
    state_.x[2] = x2;
    state_.x[3] = x3;
    state_.x[30] = 0; // sentinel return
    state_.halted = false;
    lastTrapTarget_ = 0;
    lastTrapIsDataBind_ = false;
    lastTrapDestReg_ = 0;
}

void Arm64Engine::restoreState(const Arm64CpuState& s) {
    state_ = s;
    lastTrapTarget_ = 0;
    lastTrapIsDataBind_ = false;
    lastTrapDestReg_ = 0;
}

__attribute__((noinline))
bool Arm64Engine::tryFastVcMutex(
    uint64_t pc,
    uint32_t insn,
    uint64_t x0,
    uint64_t x1,
    uint64_t lr,
    uint64_t& outX0,
    uint64_t& outNextPc
) {
    uint8_t* const mem = memoryBase_;
    const size_t memSize = memorySize_;
    if (inInitPhase_ || fastMutexCtx_ == nullptr || currentMachTid_ == 0ULL || !mem) {
        return false;
    }
    const uint64_t mtx = x0;
    if (pc == 0x31b3e4ULL) {
        if (insn != 0xd10103ffu || fastMutexCtx_->coopAnyMutexWaiter ||
            mtx < 0x1000ULL || mtx + 0x50ULL > memSize ||
            mtx == 0x2003b698ULL || mtx == 0xd3778f0ULL) {
            return false;
        }
        if (__builtin_expect(!poolPushSigChecked_, 0)) {
            poolPushSigChecked_ = true;
            poolPushSigOk_ = false;
            static constexpr uint32_t kPoolPushHeadSig[10] = {
                0xa90157f6u, 0xa9024ff4u, 0xa9037bfdu, 0x9100c3fdu,
                0xaa0003f3u, 0xf90007e1u, 0x940113aeu, 0x91010274u,
                0xb9404a68u, 0x350004c8u
            };
            static constexpr uint32_t kPoolPushTailSig[10] = {
                0x910023e1u, 0xaa1403e0u, 0x94000008u, 0xaa1303e0u,
                0x94011382u, 0xa9437bfdu, 0xa9424ff4u, 0xa94157f6u,
                0x910103ffu, 0xd65f03c0u
            };
            static constexpr uint32_t kVecPushHeadSig[9] = {
                0xa9bd57f6u, 0xa9014ff4u, 0xa9027bfdu, 0x910083fdu,
                0xaa0103f4u, 0xaa0003f3u, 0x29412408u, 0x6b09011fu,
                0x54000a21u
            };
            static constexpr uint32_t kVecPushFastSig[9] = {
                0xf9400289u, 0xf940026au, 0x1100050bu, 0xb9000a6bu,
                0xf8285949u, 0xa9427bfdu, 0xa9414ff4u, 0xa8c357f6u,
                0xd65f03c0u
            };
            if (0x31b654ULL <= memSize && 0x3602c0ULL <= memSize) {
                bool ok =
                    (std::memcmp(mem + 0x31b3e8ULL, kPoolPushHeadSig, sizeof(kPoolPushHeadSig)) == 0) &&
                    (std::memcmp(mem + 0x31b4a4ULL, kPoolPushTailSig, sizeof(kPoolPushTailSig)) == 0) &&
                    (std::memcmp(mem + 0x31b4ccULL, kVecPushHeadSig, sizeof(kVecPushHeadSig)) == 0) &&
                    (std::memcmp(mem + 0x31b630ULL, kVecPushFastSig, sizeof(kVecPushFastSig)) == 0);
                if (ok) {
                    uint32_t bLock = 0u, bUnlock = 0u;
                    std::memcpy(&bLock, mem + 0x3602b8ULL, 4);
                    std::memcpy(&bUnlock, mem + 0x3602bcULL, 4);
                    ok = (bLock == 0x14eaf7a8u && bUnlock == 0x14eaf7adu);
                }
                poolPushSigOk_ = ok;
            }
        }
        if (__builtin_expect(!poolPushSigOk_, 0)) {
            return false;
        }
        bool cacheHit = false;
        CoopMutexState& ms = fastMutexCtx_->getOrCreateCoopMutexFast(mtx, cacheHit);
        if (ms.ownerTid != 0ULL) {
            return false;
        }
        uint32_t count = 0u;
        uint32_t cap = 0u;
        uint64_t arrPtr = 0ULL;
        std::memcpy(&count, mem + mtx + 0x48ULL, 4);
        std::memcpy(&cap, mem + mtx + 0x4cULL, 4);
        if (count == 0u || count >= cap) {
            return false;
        }
        std::memcpy(&arrPtr, mem + mtx + 0x40ULL, 8);
        const uint64_t elemAddr = arrPtr + static_cast<uint64_t>(count) * 8ULL;
        if (arrPtr < 0x1000ULL || elemAddr > memSize || memSize - elemAddr < 8ULL) {
            return false;
        }
        const uint32_t newCount = count + 1u;
        std::memcpy(mem + elemAddr, &x1, 8);
        std::memcpy(mem + mtx + 0x48ULL, &newCount, 4);
        fastMutexCtx_->hotMutexFastCalls += 2u;
        if (cacheHit) fastMutexCtx_->hotMutexCacheHits += 2u;
        fastMutexCtx_->hotMutexSkipFlushCalls++;
        poolPushFastCalls_++;
        outX0 = 0ULL;
        outNextPc = lr;
        return true;
    }
    if (insn != 0xa9be4ff4u) {
        return false;
    }
    if (pc == 0x30c5304ULL || pc == 0x30c5334ULL) {
        const bool isLock = (pc == 0x30c5304ULL);
        if (isLock) {
            if (__builtin_expect(!w18MtxLockSigChecked_, 0)) {
                w18MtxLockSigChecked_ = true;
                w18MtxLockSigOk_ = false;
                static constexpr uint32_t kW18LockSig[11] = {
                    0xa9017bfdu, 0x910043fdu, 0x52800393u, 0xb4000080u,
                    0x94356390u, 0x7100001fu, 0x1a9303f3u, 0xaa1303e0u,
                    0xa9417bfdu, 0xa8c24ff4u, 0xd65f03c0u
                };
                if (0x30c5334ULL <= memSize) {
                    w18MtxLockSigOk_ =
                        (std::memcmp(mem + 0x30c5308ULL, kW18LockSig, sizeof(kW18LockSig)) == 0);
                }
            }
            if (__builtin_expect(!w18MtxLockSigOk_, 0)) return false;
        } else {
            if (__builtin_expect(!w18MtxUnlockSigChecked_, 0)) {
                w18MtxUnlockSigChecked_ = true;
                w18MtxUnlockSigOk_ = false;
                static constexpr uint32_t kW18UnlockSig[11] = {
                    0xa9017bfdu, 0x910043fdu, 0x52800393u, 0xb4000080u,
                    0x9435638au, 0x7100001fu, 0x1a9303f3u, 0xaa1303e0u,
                    0xa9417bfdu, 0xa8c24ff4u, 0xd65f03c0u
                };
                if (0x30c5364ULL <= memSize) {
                    w18MtxUnlockSigOk_ =
                        (std::memcmp(mem + 0x30c5338ULL, kW18UnlockSig, sizeof(kW18UnlockSig)) == 0);
                }
            }
            if (__builtin_expect(!w18MtxUnlockSigOk_, 0)) return false;
        }
        if (mtx == 0ULL) {
            outX0 = 28ULL;
            outNextPc = lr;
            w18MtxFastCalls_++;
            return true;
        }
        if (mtx < 0x1000ULL || mtx + 0x40ULL > memSize ||
            mtx == 0x2003b698ULL || mtx == 0xd3778f0ULL) {
            return false;
        }
        if (isLock) {
            bool cacheHit = false;
            CoopMutexState& ms = fastMutexCtx_->getOrCreateCoopMutexFast(mtx, cacheHit);
            if (ms.ownerTid == 0ULL || ms.ownerTid == currentMachTid_) {
                ms.ownerTid = currentMachTid_;
                ms.depth++;
                fastMutexCtx_->currentHeldMutexCount++;
                fastMutexCtx_->hotMutexFastCalls++;
                if (cacheHit) fastMutexCtx_->hotMutexCacheHits++;
                outX0 = 0ULL;
                outNextPc = lr;
                w18MtxFastCalls_++;
                return true;
            }
            return false;
        } else {
            if (!fastMutexCtx_->coopAnyMutexWaiter) {
                bool cacheHit = false;
                CoopMutexState* msp = fastMutexCtx_->findCoopMutexFast(mtx, cacheHit);
                if (msp != nullptr && msp->ownerTid == currentMachTid_ && msp->depth > 0u) {
                    msp->depth--;
                    if (fastMutexCtx_->currentHeldMutexCount > 0u) {
                        fastMutexCtx_->currentHeldMutexCount--;
                    }
                    if (msp->depth == 0u) {
                        msp->ownerTid = 0ULL;
                        fastMutexCtx_->hotMutexSkipFlushCalls++;
                    }
                    fastMutexCtx_->hotMutexFastCalls++;
                    if (cacheHit) fastMutexCtx_->hotMutexCacheHits++;
                    outX0 = 0ULL;
                    outNextPc = lr;
                    w18MtxFastCalls_++;
                    return true;
                }
            }
            return false;
        }
    }

    if (mtx < 0x1000ULL || mtx + 0x4cULL > memSize ||
        mtx == 0x2003b698ULL || mtx == 0xd3778f0ULL) {
        return false;
    }

    if (pc == 0x31b380ULL) {
        if (__builtin_expect(!poolPopSigChecked_, 0)) {
            poolPopSigChecked_ = true;
            poolPopSigOk_ = false;
            static constexpr uint32_t kPoolPopSig[16] = {
                0xa9017bfdu, 0x910043fdu, 0xaa0003f3u, 0x940113cau,
                0xb9404a68u, 0x34000168u, 0xf9402269u, 0x51000508u,
                0xb9004a68u, 0xf8685934u, 0xaa1303e0u, 0x940113c3u,
                0xaa1403e0u, 0xa9417bfdu, 0xa8c24ff4u, 0xd65f03c0u
            };
            if (0x31b3c4ULL <= memSize && 0x3602c0ULL <= memSize) {
                bool ok = (std::memcmp(mem + 0x31b384ULL, kPoolPopSig, sizeof(kPoolPopSig)) == 0);
                if (ok) {
                    uint32_t bLock = 0u, bUnlock = 0u;
                    std::memcpy(&bLock, mem + 0x3602b8ULL, 4);
                    std::memcpy(&bUnlock, mem + 0x3602bcULL, 4);
                    ok = (bLock == 0x14eaf7a8u && bUnlock == 0x14eaf7adu);
                }
                poolPopSigOk_ = ok;
            }
        }
        if (__builtin_expect(!poolPopSigOk_, 0) || fastMutexCtx_->coopAnyMutexWaiter) {
            return false;
        }
        bool cacheHit = false;
        CoopMutexState& ms = fastMutexCtx_->getOrCreateCoopMutexFast(mtx, cacheHit);
        if (ms.ownerTid != 0ULL) {
            return false;
        }
        uint32_t count = 0u;
        uint64_t arrPtr = 0ULL;
        std::memcpy(&count, mem + mtx + 0x48ULL, 4);
        if (count == 0u) {
            return false;
        }
        std::memcpy(&arrPtr, mem + mtx + 0x40ULL, 8);
        const uint32_t newCount = count - 1u;
        const uint64_t elemAddr = arrPtr + static_cast<uint64_t>(newCount) * 8ULL;
        if (arrPtr < 0x1000ULL || elemAddr > memSize || memSize - elemAddr < 8ULL) {
            return false;
        }
        uint64_t obj = 0ULL;
        std::memcpy(&obj, mem + elemAddr, 8);
        std::memcpy(mem + mtx + 0x48ULL, &newCount, 4);
        fastMutexCtx_->hotMutexFastCalls += 2u;
        if (cacheHit) fastMutexCtx_->hotMutexCacheHits += 2u;
        fastMutexCtx_->hotMutexSkipFlushCalls++;
        poolPopFastCalls_++;
        outX0 = obj;
        outNextPc = lr;
        return true;
    }
    if (pc == 0x15b3cULL) {
        if (__builtin_expect(!vcMtxLockSigChecked_, 0)) {
            vcMtxLockSigChecked_ = true;
            vcMtxLockSigOk_ = false;
            static constexpr uint32_t kVcLockSig[29] = {
                0xa9017bfdu, 0x910043fdu, 0xb9404808u, 0x340002c8u,
                0xaa0003f3u, 0xb9404014u, 0x940002ffu, 0x6b00029fu,
                0x540000e1u, 0xb9404668u, 0x7100051fu, 0x5400008bu,
                0x11000508u, 0xb9004668u, 0x1400000bu, 0xaa1303e0u,
                0x94f82176u, 0x34000060u, 0x52800000u, 0x14000007u,
                0xb9404668u, 0x11000508u, 0xb9004668u, 0x940002eeu,
                0xb9004260u, 0x52800020u, 0xa9417bfdu, 0xa8c24ff4u,
                0xd65f03c0u
            };
            if (0x15bb4ULL <= memSize && 0x16768ULL <= memSize) {
                bool ok = (std::memcmp(mem + 0x15b40ULL, kVcLockSig, sizeof(kVcLockSig)) == 0);
                if (ok) {
                    uint32_t t0 = 0u, t1 = 0u, t2 = 0u, t3 = 0u, t4 = 0u;
                    std::memcpy(&t0, mem + 0x16754ULL, 4);
                    std::memcpy(&t1, mem + 0x16758ULL, 4);
                    std::memcpy(&t2, mem + 0x1675cULL, 4);
                    std::memcpy(&t3, mem + 0x16760ULL, 4);
                    std::memcpy(&t4, mem + 0x16764ULL, 4);
                    ok = (t0 == 0xa9bf7bfdu && t1 == 0x910003fdu &&
                          t2 == 0x94f81ea9u && t3 == 0xa8c17bfdu &&
                          t4 == 0x14f81e74u);
                }
                vcMtxLockSigOk_ = ok;
            }
        }
        if (__builtin_expect(!vcMtxLockSigOk_, 0)) return false;

        uint32_t enabled = 0u;
        std::memcpy(&enabled, mem + mtx + 0x48ULL, 4);
        if (enabled == 0u) {
            outX0 = 1ULL;
            outNextPc = lr;
            vcMtxLockFastCalls_++;
            return true;
        }
        uint32_t owner = 0u;
        int32_t depth = 0;
        std::memcpy(&owner, mem + mtx + 0x40ULL, 4);
        std::memcpy(&depth, mem + mtx + 0x44ULL, 4);
        const uint32_t tid32 = static_cast<uint32_t>(currentMachTid_);
        if (owner == tid32 && depth >= 1) {
            const uint32_t nextDepth = static_cast<uint32_t>(depth) + 1u;
            std::memcpy(mem + mtx + 0x44ULL, &nextDepth, 4);
            outX0 = 1ULL;
            outNextPc = lr;
            vcMtxLockFastCalls_++;
            return true;
        }
        bool cacheHit = false;
        CoopMutexState& ms = fastMutexCtx_->getOrCreateCoopMutexFast(mtx, cacheHit);
        if (ms.ownerTid == 0ULL || ms.ownerTid == currentMachTid_) {
            ms.ownerTid = currentMachTid_;
            ms.depth++;
            fastMutexCtx_->currentHeldMutexCount++;
            fastMutexCtx_->hotMutexFastCalls++;
            if (cacheHit) fastMutexCtx_->hotMutexCacheHits++;
            const uint32_t nextDepth = static_cast<uint32_t>(depth) + 1u;
            std::memcpy(mem + mtx + 0x44ULL, &nextDepth, 4);
            std::memcpy(mem + mtx + 0x40ULL, &tid32, 4);
            outX0 = 1ULL;
            outNextPc = lr;
            vcMtxLockFastCalls_++;
            return true;
        }
        return false;
    }

    if (pc == 0x15a5cULL) {
        if (__builtin_expect(!vcMtxUnlockSigChecked_, 0)) {
            vcMtxUnlockSigChecked_ = true;
            vcMtxUnlockSigOk_ = false;
            static constexpr uint32_t kVcUnlockSig[24] = {
                0xa9017bfdu, 0x910043fdu, 0xb9404808u, 0x34000148u,
                0xaa0003f3u, 0x94000338u, 0xb9404268u, 0x6b00011fu,
                0x54000181u, 0xb9404668u, 0x71000508u, 0xb9004668u,
                0x54000060u, 0x52800020u, 0x14000007u, 0x12800008u,
                0xb9004268u, 0xaa1303e0u, 0x94f821b2u, 0x34ffff40u,
                0x52800000u, 0xa9417bfdu, 0xa8c24ff4u, 0xd65f03c0u
            };
            if (0x15ac0ULL <= memSize && 0x16768ULL <= memSize) {
                bool ok = (std::memcmp(mem + 0x15a60ULL, kVcUnlockSig, sizeof(kVcUnlockSig)) == 0);
                if (ok) {
                    uint32_t t0 = 0u, t1 = 0u, t2 = 0u, t3 = 0u, t4 = 0u;
                    std::memcpy(&t0, mem + 0x16754ULL, 4);
                    std::memcpy(&t1, mem + 0x16758ULL, 4);
                    std::memcpy(&t2, mem + 0x1675cULL, 4);
                    std::memcpy(&t3, mem + 0x16760ULL, 4);
                    std::memcpy(&t4, mem + 0x16764ULL, 4);
                    ok = (t0 == 0xa9bf7bfdu && t1 == 0x910003fdu &&
                          t2 == 0x94f81ea9u && t3 == 0xa8c17bfdu &&
                          t4 == 0x14f81e74u);
                }
                vcMtxUnlockSigOk_ = ok;
            }
        }
        if (__builtin_expect(!vcMtxUnlockSigOk_, 0)) return false;

        uint32_t enabled = 0u;
        std::memcpy(&enabled, mem + mtx + 0x48ULL, 4);
        if (enabled == 0u) {
            outX0 = 1ULL;
            outNextPc = lr;
            vcMtxUnlockFastCalls_++;
            return true;
        }
        uint32_t owner = 0u;
        uint32_t depth = 0u;
        std::memcpy(&owner, mem + mtx + 0x40ULL, 4);
        std::memcpy(&depth, mem + mtx + 0x44ULL, 4);
        const uint32_t tid32 = static_cast<uint32_t>(currentMachTid_);
        if (owner != tid32) {
            outX0 = 0ULL;
            outNextPc = lr;
            vcMtxUnlockFastCalls_++;
            return true;
        }
        const uint32_t newDepth = depth - 1u;
        if (newDepth != 0u) {
            std::memcpy(mem + mtx + 0x44ULL, &newDepth, 4);
            outX0 = 1ULL;
            outNextPc = lr;
            vcMtxUnlockFastCalls_++;
            return true;
        }
        if (!fastMutexCtx_->coopAnyMutexWaiter) {
            bool cacheHit = false;
            CoopMutexState* msp = fastMutexCtx_->findCoopMutexFast(mtx, cacheHit);
            if (msp != nullptr && msp->ownerTid == currentMachTid_ && msp->depth > 0u) {
                msp->depth--;
                if (fastMutexCtx_->currentHeldMutexCount > 0u) {
                    fastMutexCtx_->currentHeldMutexCount--;
                }
                if (msp->depth == 0u) {
                    msp->ownerTid = 0ULL;
                    fastMutexCtx_->hotMutexSkipFlushCalls++;
                }
                fastMutexCtx_->hotMutexFastCalls++;
                if (cacheHit) fastMutexCtx_->hotMutexCacheHits++;
                const uint32_t zero = 0u;
                const uint32_t invalidOwner = 0xFFFFFFFFu;
                std::memcpy(mem + mtx + 0x44ULL, &zero, 4);
                std::memcpy(mem + mtx + 0x40ULL, &invalidOwner, 4);
                outX0 = 1ULL;
                outNextPc = lr;
                vcMtxUnlockFastCalls_++;
                return true;
            }
        }
    }
    return false;
}

__attribute__((noinline))
bool Arm64Engine::tryFastHotCrt(
    uint64_t pc,
    uint32_t insn,
    uint64_t x0,
    uint64_t x1,
    uint64_t x2,
    uint64_t lr,
    uint64_t& outX0,
    uint64_t& outNextPc
) {
    uint8_t* const mem = memoryBase_;
    const size_t memSize = memorySize_;
    if (inInitPhase_ || !mem) {
        return false;
    }

    // 1. Hot TLS lazy-init getter @ 0x16dd8 (11.2% of main-thread samples + _pthread_getspecific).
    if (pc == 0x16dd8ULL) {
        if (insn != 0xa9bd57f6u || fastMutexCtx_ == nullptr) {
            return false;
        }
        if (__builtin_expect(!hotTlsSigChecked_, 0)) {
            hotTlsSigChecked_ = true;
            hotTlsSigOk_ = false;
            static constexpr uint32_t kHotTlsBodySig[27] = {
                0xa9014ff4u, 0xa9027bfdu, 0x910083fdu, 0xaa0103f4u,
                0xaa0003f3u, 0x3100041fu, 0x540000c0u, 0x2a1303e0u,
                0x94f81cc2u, 0xaa0003f5u, 0xb5000094u, 0x1400000bu,
                0xd2800015u, 0xb4000134u, 0xb5000115u, 0x52800020u,
                0xaa1403e1u, 0x94f81b7bu, 0xaa0003f5u, 0x2a1303e0u,
                0xaa1503e1u, 0x94f81cfau, 0xaa1503e0u, 0xa9427bfdu,
                0xa9414ff4u, 0xa8c357f6u, 0xd65f03c0u
            };
            if (0x16e48ULL <= memSize) {
                hotTlsSigOk_ =
                    (std::memcmp(mem + 0x16ddcULL, kHotTlsBodySig, sizeof(kHotTlsBodySig)) == 0);
            }
        }
        if (__builtin_expect(!hotTlsSigOk_, 0)) {
            return false;
        }
        const uint32_t slot = static_cast<uint32_t>(x0);
        if (slot == 0xFFFFFFFFu) {
            if (x1 == 0ULL) {
                hotTlsFastCalls_++;
                outX0 = 0ULL;
                outNextPc = lr;
                return true;
            }
            return false;
        }
        if (slot < fastMutexCtx_->tlsSlots.size()) {
            const uint64_t val = fastMutexCtx_->tlsSlots[slot];
            if (val != 0ULL || x1 == 0ULL) {
                hotTlsFastCalls_++;
                outX0 = val;
                outNextPc = lr;
                return true;
            }
        }
        return false;
    }

    // 2. Verify ADRP X16; LDR X16, [X16, #uimm]; BR X16 stub + GOT chained-fixup tag once per stub.
    auto verifyImportStub = [&](uint64_t stubPc, uint8_t expectedTag) -> bool {
        if (hotSymTagsData_ == nullptr || hotSymTagsCount_ == 0u || stubPc + 12ULL > memSize) {
            return false;
        }
        uint32_t w0 = 0u, w1 = 0u, w2 = 0u;
        std::memcpy(&w0, mem + stubPc, 4);
        std::memcpy(&w1, mem + stubPc + 4ULL, 4);
        std::memcpy(&w2, mem + stubPc + 8ULL, 4);
        if (w0 != insn ||
            (w0 & 0x9F00001Fu) != 0x90000010u ||
            (w1 & 0xFFC003FFu) != 0xF9400210u ||
            w2 != 0xD61F0200u) {
            return false;
        }
        const uint64_t immlo = static_cast<uint64_t>((w0 >> 29) & 0x3u);
        const uint64_t immhi = static_cast<uint64_t>((w0 >> 5) & 0x7FFFFu);
        const int64_t imm = (static_cast<int64_t>((immhi << 2) | immlo) << 43) >> 31;
        const uint64_t page = (stubPc & ~0xFFFULL) + static_cast<uint64_t>(imm);
        const uint64_t gotOff = static_cast<uint64_t>((w1 >> 10) & 0xFFFu) * 8ULL;
        const uint64_t gotAddr = page + gotOff;
        if (gotAddr > memSize || memSize - gotAddr < 8ULL) {
            return false;
        }
        uint64_t slotVal = 0ULL;
        std::memcpy(&slotVal, mem + gotAddr, 8);
        if ((slotVal & (1ULL << 63)) == 0ULL) {
            return false;
        }
        const uint64_t ordinal = slotVal & hotSymOrdinalMask_;
        return ordinal < hotSymTagsCount_ && hotSymTagsData_[ordinal] == expectedTag;
    };

    // HotSymTag values from emulator_bridge_jni.cpp:
    // kHotPthreadGetSpecific=5, kHotGettimeofday=7, kHotStrlen=9, kHotStrncmp=11, kHotMemcpy=12, kHotBzero=14.
    if (pc == 0x3e1dc00ULL) {
        if (__builtin_expect(!fastBzeroSigChecked_, 0)) {
            fastBzeroSigChecked_ = true;
            fastBzeroSigOk_ = verifyImportStub(0x3e1dc00ULL, 14u);
        }
        if (__builtin_expect(!fastBzeroSigOk_, 0)) return false;
        if (x1 == 0ULL) {
            fastBzeroCalls_++;
            outX0 = 0ULL;
            outNextPc = lr;
            return true;
        }
        if (x0 != 0ULL && x1 <= 0x04000000ULL && x0 <= memSize && memSize - x0 >= x1) {
            std::memset(mem + x0, 0, static_cast<size_t>(x1));
            fastBzeroCalls_++;
            outX0 = 0ULL;
            outNextPc = lr;
            return true;
        }
        return false;
    }

    if (pc == 0x3e1de34ULL) {
        if (__builtin_expect(!fastGtodSigChecked_, 0)) {
            fastGtodSigChecked_ = true;
            fastGtodSigOk_ = verifyImportStub(0x3e1de34ULL, 7u);
        }
        if (__builtin_expect(!fastGtodSigOk_, 0)) return false;
        struct timeval tv{};
        ::gettimeofday(&tv, nullptr);
        if (x0 != 0ULL && x0 <= memSize && memSize - x0 >= 16u) {
            const int64_t sec = static_cast<int64_t>(tv.tv_sec);
            const int32_t usec = static_cast<int32_t>(tv.tv_usec);
            const int32_t pad = 0;
            uint8_t* dst = mem + x0;
            std::memcpy(dst, &sec, 8);
            std::memcpy(dst + 8, &usec, 4);
            std::memcpy(dst + 12, &pad, 4);
        }
        fastGtodCalls_++;
        outX0 = 0ULL;
        outNextPc = lr;
        return true;
    }

    if (pc == 0x3e1dedcULL) {
        if (__builtin_expect(!fastMemcpySigChecked_, 0)) {
            fastMemcpySigChecked_ = true;
            fastMemcpySigOk_ = verifyImportStub(0x3e1dedcULL, 12u);
        }
        if (__builtin_expect(!fastMemcpySigOk_, 0)) return false;
        if (x0 != 0ULL && x1 != 0ULL && x2 <= 0x04000000ULL &&
            x0 <= memSize && memSize - x0 >= x2 &&
            x1 <= memSize && memSize - x1 >= x2) {
            if (x2 > 0ULL) {
                std::memmove(mem + x0, mem + x1, static_cast<size_t>(x2));
            }
            fastMemcpyCalls_++;
            outX0 = x0;
            outNextPc = lr;
            return true;
        }
        return false;
    }

    if (pc == 0x3e1e104ULL) {
        if (fastMutexCtx_ == nullptr) return false;
        if (__builtin_expect(!fastTlsGetSpecSigChecked_, 0)) {
            fastTlsGetSpecSigChecked_ = true;
            fastTlsGetSpecSigOk_ = verifyImportStub(0x3e1e104ULL, 5u);
        }
        if (__builtin_expect(!fastTlsGetSpecSigOk_, 0)) return false;
        if (x0 < fastMutexCtx_->tlsSlots.size()) {
            fastTlsGetSpecCalls_++;
            outX0 = fastMutexCtx_->tlsSlots[static_cast<size_t>(x0)];
            outNextPc = lr;
            return true;
        }
        return false;
    }

    if (pc == 0x3e1e3e0ULL) {
        if (__builtin_expect(!fastStrlenSigChecked_, 0)) {
            fastStrlenSigChecked_ = true;
            fastStrlenSigOk_ = verifyImportStub(0x3e1e3e0ULL, 9u);
        }
        if (__builtin_expect(!fastStrlenSigOk_, 0)) return false;
        if (x0 != 0ULL && x0 < memSize) {
            const size_t avail = memSize - static_cast<size_t>(x0);
            const size_t maxCap = avail < 65536u ? avail : 65536u;
            const void* nul = std::memchr(mem + x0, 0, maxCap);
            const size_t len = nul
                ? static_cast<size_t>(static_cast<const uint8_t*>(nul) - (mem + x0))
                : maxCap;
            fastStrlenCalls_++;
            outX0 = static_cast<uint64_t>(len);
            outNextPc = lr;
            return true;
        }
        return false;
    }

    if (pc == 0x3e1e3ecULL) {
        if (__builtin_expect(!fastStrncmpSigChecked_, 0)) {
            fastStrncmpSigChecked_ = true;
            fastStrncmpSigOk_ = verifyImportStub(0x3e1e3ecULL, 11u);
        }
        if (__builtin_expect(!fastStrncmpSigOk_, 0)) return false;
        if (x0 != 0ULL && x1 != 0ULL && x0 < memSize && x1 < memSize) {
            const uint64_t avail1 = memSize - static_cast<size_t>(x0);
            const uint64_t avail2 = memSize - static_cast<size_t>(x1);
            const size_t cap = static_cast<size_t>(std::min<uint64_t>(x2, std::min(avail1, avail2)));
            const int cmp = std::strncmp(
                reinterpret_cast<const char*>(mem + x0),
                reinterpret_cast<const char*>(mem + x1),
                cap
            );
            fastStrncmpCalls_++;
            outX0 = static_cast<uint64_t>(static_cast<int64_t>(cmp));
            outNextPc = lr;
            return true;
        }
        return false;
    }

    return false;
}

uint32_t Arm64Engine::runFastSlice(
    uint32_t maxSteps,
    uint64_t* tailPc,
    uint32_t* tailInsn,
    size_t tailMask,
    size_t& tailIdx,
    size_t& tailCount,
    EngineStatus& outStatus,
    std::string& outError
) {
    uint8_t* const mem = memoryBase_;
    const size_t memSize = memorySize_;
    if (!mem || maxSteps == 0u) {
        if (!mem) {
            outError = "ARM64 PC out of mapped guest memory bounds";
            state_.halted = true;
            outStatus = EngineStatus::MemoryAllocationFailed;
        } else {
            outStatus = EngineStatus::Ok;
        }
        return 0u;
    }

    uint64_t pc = state_.pc;
    uint64_t sp = state_.sp;
    uint64_t pstate = state_.pstate;
    uint64_t* const x = state_.x.data();
    NeonReg* const v = state_.v.data();
    uint64_t execCount = state_.instructionsExecuted;
    std::string unusedTrace;

    auto finish = [&](uint32_t executed, EngineStatus st) -> uint32_t {
        state_.pc = pc;
        state_.sp = sp;
        state_.pstate = pstate;
        state_.instructionsExecuted = execCount;
        if (tailPc != nullptr && tailInsn != nullptr && executed > 0u) {
            tailIdx &= tailMask;
            const size_t cap = tailMask + 1u;
            const size_t avail = (tailCount < cap) ? (cap - tailCount) : 0u;
            tailCount += (executed < avail) ? executed : avail;
        }
        outStatus = st;
        return executed;
    };

    for (uint32_t step = 0; step < maxSteps; ++step) {
        if (__builtin_expect(pc + 4u > memSize, 0)) {
            outError = "ARM64 PC out of mapped guest memory bounds";
            state_.halted = true;
            return finish(step, EngineStatus::MemoryAllocationFailed);
        }

        uint32_t insn = 0;
        std::memcpy(&insn, mem + pc, 4);

        if (tailPc != nullptr && tailInsn != nullptr) {
            const size_t slot = tailIdx & tailMask;
            tailPc[slot] = pc;
            tailInsn[slot] = insn;
            tailIdx++;
        }

        // 0. Exact bit-for-bit native accelerator for guest 7-instruction table-driven CRC32 loops:
        //    X0 variant (0x31cec): LDRB W11, [X0], #1 ... CMP X0, X9; B.LO -0x18
        //    X1 variant (0x31cb0/0x31d30): LDRB W11, [X1], #1 ... CMP X1, X9; B.LO -0x18
        if (__builtin_expect((insn == 0x3840140bu || insn == 0x3840142bu) && pc + 28ULL <= memSize, 0)) {
            uint32_t op[6];
            std::memcpy(op, mem + pc + 4ULL, sizeof(op));
            const bool isX1 = (insn == 0x3840142bu);
            const uint32_t expectCmp = isX1 ? 0xeb09003fu : 0xeb09001fu;
            if (op[0] == 0x12001d0cu && op[1] == 0x4a0b018bu &&
                op[2] == 0xb86b594bu && op[3] == 0x4a482168u &&
                op[4] == expectCmp && op[5] == 0x54ffff43u) {
                const uint32_t ptrReg = isX1 ? 1u : 0u;
                const uint64_t ptr = x[ptrReg];
                const uint64_t end = x[9];
                const uint64_t tblAddr = x[10];
                if (ptr < end && end <= memSize &&
                    tblAddr <= memSize && memSize - tblAddr >= 1024ULL &&
                    (end <= tblAddr || ptr >= tblAddr + 1024ULL)) {
                    uint32_t tbl[256];
                    std::memcpy(tbl, mem + tblAddr, sizeof(tbl));
                    const uint64_t count = end - ptr;
                    uint32_t w8 = static_cast<uint32_t>(x[8]);
                    uint32_t lastW12 = 0u;
                    uint32_t lastW11 = 0u;
                    for (uint64_t i = 0; i < count; ++i) {
                        lastW12 = w8 & 0xFFu;
                        const uint32_t idx = lastW12 ^ static_cast<uint32_t>(mem[ptr + i]);
                        lastW11 = tbl[idx];
                        w8 = lastW11 ^ (w8 >> 8);
                    }
                    x[ptrReg] = end;
                    x[8] = static_cast<uint64_t>(w8);
                    x[11] = static_cast<uint64_t>(lastW11);
                    x[12] = static_cast<uint64_t>(lastW12);
                    pstate = (pstate & ~0xF0000000ULL) | 0x60000000ULL; // CMP(end, end): Z=1, C=1
                    pc += 28ULL;
                    execCount++;
                    crc32AccelCalls_++;
                    crc32AccelBytes_ += count;
                    continue;
                }
            }
        }

        // 0b. Exact bit-for-bit native accelerator for guest 6-instruction LZ copy loop (0x3191154..0x3191168):
        //     LDR  X11, [X9, X19]   (0xf873692b)
        //     STUR X11, [X19, #1]   (0xf800126b)
        //     ADD  X19, X19, #8     (0x91002273)
        //     SUB  X10, X10, #8     (0xd100214a)
        //     CMP  X10, #8          (0xf100215f)
        //     B.GT -0x14            (0x54ffff6c)
        if (__builtin_expect(insn == 0xf873692bu && pc + 24ULL <= memSize, 0)) {
            uint32_t op[5];
            std::memcpy(op, mem + pc + 4ULL, sizeof(op));
            if (op[0] == 0xf800126bu && op[1] == 0x91002273u &&
                op[2] == 0xd100214au && op[3] == 0xf100215fu &&
                op[4] == 0x54ffff6cu) {
                const uint64_t rem = x[10];
                if (rem > 8ULL && rem <= 0x01000000ULL) {
                    const uint64_t iters = (rem - 1ULL) >> 3;
                    const uint64_t totalBytes = iters << 3;
                    const uint64_t curX19 = x[19];
                    const uint64_t startSrc = curX19 + x[9];
                    const uint64_t startDst = curX19 + 1ULL;
                    if (startDst >= 0x1000ULL &&
                        startSrc <= memSize && memSize - startSrc >= totalBytes &&
                        startDst <= memSize && memSize - startDst >= totalBytes) {
                        uint64_t lastX11 = 0ULL;
                        if (startSrc >= startDst || (startDst - startSrc) >= totalBytes) {
                            std::memcpy(&lastX11, mem + startSrc + (iters - 1ULL) * 8ULL, 8);
                            std::memmove(mem + startDst, mem + startSrc, static_cast<size_t>(totalBytes));
                        } else {
                            // Forward-overlapping LZ match: preserve exact 8-byte step propagation.
                            uint64_t s = startSrc;
                            uint64_t d = startDst;
                            for (uint64_t i = 0; i < iters; ++i) {
                                std::memcpy(&lastX11, mem + s, 8);
                                std::memcpy(mem + d, &lastX11, 8);
                                s += 8ULL;
                                d += 8ULL;
                            }
                        }
                        const uint64_t newX10 = rem - totalBytes;
                        x[11] = lastX11;
                        x[19] = curX19 + totalBytes;
                        x[10] = newX10;
                        setAddSubFlags(pstate, true, true, newX10, 8ULL, newX10 - 8ULL);
                        pc += 24ULL;
                        execCount++;
                        lzCopyAccelCalls_++;
                        lzCopyAccelBytes_ += totalBytes;
                        continue;
                    }
                }
            }
        }

        // 0c..0i. Single 64-bit hot-PC page mask gating all address-specific fast-paths:
        //   0x30c5(&63=5), 0x318f(&63=15), 0x2d0(&63=16), 0x15(&63=21), 0x16(&63=22),
        //   0x31b(&63=27), 0x3e1d(&63=29), 0x3e1e(&63=30), 0x35f(&63=31).
        // Avoids 15+ sequential PC compares/branches per instruction on cold hot-loop pages.
        static constexpr uint64_t kHotPcPageMask =
            (1ULL << 5) | (1ULL << 15) | (1ULL << 16) | (1ULL << 21) | (1ULL << 22) |
            (1ULL << 27) | (1ULL << 29) | (1ULL << 30) | (1ULL << 31);
        if (__builtin_expect(((kHotPcPageMask >> ((pc >> 12) & 63u)) & 1ULL) != 0ULL, 0)) {

        // 0c. Exact bit-for-bit native super-loop for guest 2-stream 15-bit rANS 4-bit nibble literal decoder (0x318f3e8..0x318f6a0)
        if (pc == 0x318f3e8ULL && insn == 0x8b0d0189u && x[16] == 0x22ULL &&
            0x318f6a4ULL <= memSize) {
            uint32_t s1 = 0u, s2 = 0u, s3 = 0u, s4 = 0u, s5 = 0u, s6 = 0u, s7 = 0u;
            std::memcpy(&s1, mem + 0x318f430ULL, 4);
            std::memcpy(&s2, mem + 0x318f4c8ULL, 4);
            std::memcpy(&s3, mem + 0x318f524ULL, 4);
            std::memcpy(&s4, mem + 0x318f644ULL, 4);
            std::memcpy(&s5, mem + 0x318f650ULL, 4);
            std::memcpy(&s6, mem + 0x318f664ULL, 4);
            std::memcpy(&s7, mem + 0x318f6a0ULL, 4);
            if (s1 == 0x3cc20da1u && s2 == 0xad0009a1u && s3 == 0xad400961u &&
                s4 == 0x380016e8u && s5 == 0xb8b97919u && s6 == 0xeb0002dfu &&
                s7 == 0x54ffea43u) {
                uint16_t v5h[8], v6h[8], v7h[8];
                std::memcpy(v5h, &v[5], 16);
                std::memcpy(v6h, &v[6], 16);
                std::memcpy(v7h, &v[7], 16);
                constexpr uint64_t kNextStateTable = 0xa5c23a0ULL;
                constexpr uint32_t kMaxBurst = 8192u;
                uint64_t decoded = 0ULL;
                uint64_t exitPc = 0x318f3e8ULL;
                uint64_t rX22 = x[22], rX23 = x[23], rX24 = x[24], rX27 = x[27];
                uint64_t rX21 = x[21], rX19 = x[19], rX25 = x[25], rX26 = x[26], rX28 = x[28];
                uint64_t rX8 = x[8], rX9 = x[9], rX10 = x[10], rX11 = x[11], rX12 = x[12], rX13 = x[13];
                const uint64_t rX0 = x[0], rX20 = x[20], rX29 = x[29];
                uint64_t lastX14 = x[14], lastX15 = x[15], lastX16 = x[16];
                uint64_t lastPstate = pstate;
                bool touchedSimd = false;
                uint16_t lastCdf1[8]{}, lastCdf2[8]{}, lastM0[8]{}, lastM1[8]{}, lastV4[8]{};

                auto decodeNibble = [&](uint64_t cdfAddr, uint64_t state,
                                        uint64_t& outNewState, uint64_t& outSym) -> bool {
                    uint16_t cdf[17];
                    std::memcpy(cdf, mem + cdfAddr, sizeof(cdf));
                    const uint32_t freq = static_cast<uint32_t>(state & 0x7FFFULL);
                    const uint64_t gt4 = (cdf[4] > freq) ? 0ULL : 1ULL;
                    const uint64_t x16_1 = (cdf[4] <= freq) ? 2ULL : 1ULL;
                    uint64_t q = (cdf[8] > freq) ? gt4 : x16_1;
                    q = (cdf[12] > freq) ? q : (q + 1ULL);
                    const uint64_t b = q << 2;
                    const uint64_t bit0 = (cdf[b + 1u] > freq) ? 0ULL : 1ULL;
                    uint64_t sym = (q << 2) | bit0;
                    sym = (cdf[b + 2u] > freq) ? sym : (sym + 1ULL);
                    sym = (cdf[b + 3u] > freq) ? sym : (sym + 1ULL);
                    const uint32_t loCdf = cdf[sym];
                    const uint32_t hiCdf = cdf[sym + 1u];
                    const uint32_t symFreq = hiCdf - loCdf;
                    uint16_t d0[8], d1[8];
                    for (int k = 0; k < 8; ++k) {
                        const uint16_t mk0 = (cdf[k] > freq) ? 0xFFFFu : 0x0000u;
                        const uint16_t m0 = static_cast<uint16_t>(mk0 & v5h[k]);
                        const uint16_t sub0 = static_cast<uint16_t>(v6h[k] - cdf[k]);
                        const uint16_t add0 = static_cast<uint16_t>(sub0 + m0);
                        d0[k] = static_cast<uint16_t>(cdf[k] + static_cast<uint16_t>(static_cast<int16_t>(add0) >> 7));

                        const uint16_t mk1 = (cdf[8 + k] > freq) ? 0xFFFFu : 0x0000u;
                        const uint16_t m1 = static_cast<uint16_t>(mk1 & v5h[k]);
                        const uint16_t sub1 = static_cast<uint16_t>(v7h[k] - cdf[8 + k]);
                        const uint16_t add1 = static_cast<uint16_t>(sub1 + m1);
                        d1[k] = static_cast<uint16_t>(cdf[8 + k] + static_cast<uint16_t>(static_cast<int16_t>(add1) >> 7));

                        lastM0[k] = add1;
                        lastM1[k] = sub1;
                        lastV4[k] = sub0;
                        lastCdf1[k] = d0[k];
                        lastCdf2[k] = d1[k];
                    }
                    touchedSimd = true;
                    std::memcpy(mem + cdfAddr, d0, 16);
                    std::memcpy(mem + cdfAddr + 16u, d1, 16);
                    uint64_t ns = static_cast<uint64_t>(symFreq) * (state >> 15) +
                                  (static_cast<uint64_t>(freq) - static_cast<uint64_t>(loCdf));
                    if ((ns >> 31) == 0ULL) {
                        uint32_t word = 0u;
                        std::memcpy(&word, mem + rX22, 4);
                        rX22 += 4ULL;
                        ns = (ns << 32) | static_cast<uint64_t>(word);
                    }
                    outNewState = ns;
                    outSym = sym;
                    return true;
                };

                while (decoded < kMaxBurst) {
                    const uint64_t hiPred = rX8 >> 4;
                    const uint64_t loPred = rX8 & 0xFULL;
                    const uint64_t ctxBase = rX20 + (rX21 & 3ULL) * 0x660ULL + 0x20ULL;
                    const uint64_t cdf1Addr = ctxBase + hiPred * 0x22ULL;
                    const uint64_t maxCdf2Addr = ctxBase + 15ULL * 0x22ULL + 0x440ULL;
                    const uint64_t tableAddr = static_cast<uint64_t>(
                        static_cast<int64_t>(kNextStateTable) + static_cast<int64_t>(rX25) * 4LL);
                    // Pre-validate all reads/writes for atomic iteration execution.
                    if (__builtin_expect(
                            rX10 < 0x1000ULL || rX10 > memSize || memSize - rX10 < 2u ||
                            rX22 > memSize || memSize - rX22 < 12u ||
                            rX23 < 0x1000ULL || rX23 > memSize || memSize - rX23 < 1u ||
                            cdf1Addr < 0x1000ULL || cdf1Addr > memSize || memSize - cdf1Addr < 34u ||
                            ctxBase < 0x1000ULL || maxCdf2Addr > memSize || memSize - maxCdf2Addr < 34u ||
                            tableAddr > memSize || memSize - tableAddr < 4u, 0)) {
                        exitPc = 0x318f3e8ULL;
                        break;
                    }
                    // 1. Is-literal probability update + renorm (0x318f3e8..0x318f410)
                    uint64_t newRansA = rX12 + rX13;
                    const uint32_t newProb = static_cast<uint32_t>(rX11) +
                                             ((0x2000u - static_cast<uint32_t>(rX11)) >> 5);
                    const uint16_t prob16 = static_cast<uint16_t>(newProb);
                    std::memcpy(mem + rX10, &prob16, 2);
                    if ((newRansA >> 31) == 0ULL) {
                        uint32_t word = 0u;
                        std::memcpy(&word, mem + rX22, 4);
                        rX22 += 4ULL;
                        newRansA = (newRansA << 32) | static_cast<uint64_t>(word);
                    }
                    // 2. High-nibble rANS decode (0x318f414..0x318f4ec)
                    uint64_t newRansB = 0ULL;
                    uint64_t hiSym = 0ULL;
                    decodeNibble(cdf1Addr, rX27, newRansB, hiSym);
                    // 3. Low-nibble rANS decode (0x318f4f0..0x318f5dc)
                    const uint64_t cdf2Addr = (hiPred == hiSym)
                        ? (ctxBase + loPred * 0x22ULL + 0x220ULL)
                        : (ctxBase + hiSym * 0x22ULL + 0x440ULL);
                    uint64_t newRansA2 = 0ULL;
                    uint64_t loSym = 0ULL;
                    decodeNibble(cdf2Addr, newRansA, newRansA2, loSym);
                    // 4. Emit literal byte + update state/counters (0x318f640..0x318f660)
                    mem[rX23] = static_cast<uint8_t>((loSym | (hiSym << 4)) & 0xFFu);
                    rX23 += 1ULL;
                    int32_t nextSt = 0;
                    std::memcpy(&nextSt, mem + tableAddr, 4);
                    rX25 = static_cast<uint64_t>(static_cast<int64_t>(nextSt));
                    rX21 += 1ULL;
                    rX19 += 1ULL;
                    rX26 += 1ULL;
                    rX28 += 1ULL;
                    rX24 = newRansB;
                    rX27 = newRansA2;
                    rX8 = loSym;
                    rX9 = newRansA;
                    rX10 = hiSym;
                    lastX14 = cdf2Addr;
                    lastX15 = 0ULL;
                    lastX16 = 0x22ULL;
                    decoded++;
                    // 5. Refill check (0x318f664..0x318f668)
                    setAddSubFlags(lastPstate, true, true, rX22, rX0, rX22 - rX0);
                    if (rX22 >= rX0) {
                        exitPc = 0x318f5e4ULL;
                        break;
                    }
                    // 6. Next-iteration match/literal flag check (0x318f66c..0x318f6a0)
                    const uint64_t fpOff = rX29 - 192ULL;
                    if (__builtin_expect(fpOff > memSize || memSize - fpOff < 4u, 0)) {
                        exitPc = 0x318f66cULL;
                        break;
                    }
                    uint32_t matchDist = 0u;
                    std::memcpy(&matchDist, mem + fpOff, 4);
                    const uint64_t predAddr = rX23 - static_cast<uint64_t>(matchDist);
                    if (__builtin_expect(predAddr > memSize || memSize - predAddr < 1u, 0)) {
                        exitPc = 0x318f66cULL;
                        break;
                    }
                    rX8 = static_cast<uint64_t>(mem[predAddr]);
                    rX9 = (rX21 & 7ULL) | (rX25 << 3);
                    const uint64_t probAddr = rX20 + (rX9 << 1) + 0x19a0ULL;
                    if (__builtin_expect(probAddr > memSize || memSize - probAddr < 2u, 0)) {
                        exitPc = 0x318f66cULL;
                        break;
                    }
                    uint16_t nextP = 0u;
                    std::memcpy(&nextP, mem + probAddr, 2);
                    rX10 = probAddr;
                    rX11 = nextP;
                    rX13 = rX24 & 0x1FFFULL;
                    rX12 = rX11 * (rX24 >> 13);
                    setAddSubFlags(lastPstate, true, true, rX13, rX11, rX13 - rX11);
                    if (rX13 >= rX11) {
                        exitPc = 0x318f6a4ULL;
                        break;
                    }
                    exitPc = 0x318f3e8ULL;
                }

                if (decoded > 0ULL) {
                    x[22] = rX22; x[23] = rX23; x[24] = rX24; x[27] = rX27;
                    x[21] = rX21; x[19] = rX19; x[25] = rX25; x[26] = rX26; x[28] = rX28;
                    x[8] = rX8; x[9] = rX9; x[10] = rX10; x[11] = rX11; x[12] = rX12; x[13] = rX13;
                    x[14] = lastX14; x[15] = lastX15; x[16] = lastX16;
                    pstate = lastPstate;
                    if (touchedSimd) {
                        std::memcpy(&v[0], lastM0, 16);
                        std::memcpy(&v[1], lastCdf1, 16);
                        std::memcpy(&v[2], lastCdf2, 16);
                        std::memcpy(&v[3], lastM1, 16);
                        std::memcpy(&v[4], lastV4, 16);
                    }
                    pc = exitPc;
                    execCount++;
                    rans318fAccelCalls_++;
                    rans318fAccelBytes_ += decoded;
                    continue;
                }
            }

        // 0d. Exact native fast-path for guest SSO string-eq helper (0x35f5b0)
        // Eliminates millions of dyld _strlen/_memcmp traps inside linear ECS/schema registry scans.
        } else if (pc == 0x35f5b0ULL && insn == 0xa9bd57f6u) {
            if (__builtin_expect(!strEqSigChecked_, 0)) {
                strEqSigChecked_ = true;
                strEqSigOk_ = false;
                if (0x35f5dcULL <= memSize) {
                    uint32_t w0 = 0u, w1 = 0u, w2 = 0u;
                    std::memcpy(&w0, mem + 0x35f5c0ULL, 4);
                    std::memcpy(&w1, mem + 0x35f5c4ULL, 4);
                    std::memcpy(&w2, mem + 0x35f5d8ULL, 4);
                    strEqSigOk_ = (w0 == 0xaa0103f3u && w1 == 0xb9400014u && w2 == 0x94eafb82u);
                }
            }
            if (__builtin_expect(strEqSigOk_, 1)) {
                const uint64_t obj = x[0];
                const uint64_t rhs = x[1];
                if (obj >= 0x1000ULL && obj <= memSize && memSize - obj >= 16u) {
                    uint32_t llen = 0u;
                    std::memcpy(&llen, mem + obj, 4);
                    uint64_t heapPtr = 0ULL;
                    std::memcpy(&heapPtr, mem + obj + 8ULL, 8);
                    const uint64_t lhs = (llen < 12u) ? (obj + 8ULL) : heapPtr;
                    if (llen <= 0x10000u && lhs >= 0x1000ULL && lhs <= memSize && memSize - lhs >= llen) {
                        if (rhs == 0ULL) {
                            x[0] = 0ULL;
                            setAddSubFlags(pstate, false, true, 0xFFFFFFFFULL, 0ULL, 0xFFFFFFFFULL);
                            pc = x[30];
                            execCount++;
                            strEqAccelCalls_++;
                            continue;
                        }
                        if (rhs >= 0x1000ULL && rhs < memSize) {
                            const size_t availR = memSize - static_cast<size_t>(rhs);
                            const size_t scanLen = std::min<size_t>(availR, static_cast<size_t>(llen) + 1u);
                            const void* nul = std::memchr(mem + rhs, 0, scanLen);
                            if (nul != nullptr || availR > static_cast<size_t>(llen)) {
                                const size_t rlen = (nul != nullptr)
                                    ? static_cast<size_t>(static_cast<const uint8_t*>(nul) - (mem + rhs))
                                    : (static_cast<size_t>(llen) + 1u);
                                const bool eq = (rlen == static_cast<size_t>(llen)) &&
                                    (llen == 0u || std::memcmp(mem + lhs, mem + rhs, llen) == 0);
                                x[0] = eq ? 1ULL : 0ULL;
                                const uint64_t cmpVal = eq ? 0ULL : 1ULL;
                                setAddSubFlags(pstate, false, true, cmpVal, 0ULL, cmpVal);
                                pc = x[30];
                                execCount++;
                                strEqAccelCalls_++;
                                continue;
                            }
                        }
                    }
                }
            }

        // 0e. Exact native fast-path for guest string_view compare helper (0x35f9a8)
        // Eliminates remaining ~894K _memcmp dyld traps from non-0x35f5b0 callers.
        } else if (pc == 0x35f9a8ULL && insn == 0xa9be4ff4u) {
            if (__builtin_expect(!strCmpSigChecked_, 0)) {
                strCmpSigChecked_ = true;
                strCmpSigOk_ = false;
                if (0x35fa04ULL <= memSize) {
                    uint32_t w0 = 0u, w1 = 0u, w2 = 0u;
                    std::memcpy(&w0, mem + 0x35f9b4ULL, 4);
                    std::memcpy(&w1, mem + 0x35f9d4ULL, 4);
                    std::memcpy(&w2, mem + 0x35fa00ULL, 4);
                    strCmpSigOk_ = (w0 == 0xaa0303f3u && w1 == 0x94eaf93fu && w2 == 0x94eaf934u);
                }
            }
            if (__builtin_expect(strCmpSigOk_, 1)) {
                const uint64_t p1 = x[0];
                const uint64_t len1 = x[1];
                const uint64_t p2 = x[2];
                const uint64_t len2 = x[3];
                bool handled = false;
                int32_t res = 0;
                if (len1 == 0ULL) {
                    res = (p2 != 0ULL && len2 != 0ULL) ? 1 : 0;
                    handled = true;
                } else if (p2 == 0ULL) {
                    res = -1;
                    handled = true;
                } else {
                    const uint64_t n = std::min(len1, len2);
                    if (n == 0ULL) {
                        res = -1;
                        handled = true;
                    } else if (n <= 0x100000ULL &&
                               p1 >= 0x1000ULL && p1 <= memSize && memSize - p1 >= n &&
                               p2 >= 0x1000ULL && p2 <= memSize && memSize - p2 >= n) {
                        const int cmp = std::memcmp(mem + p1, mem + p2, static_cast<size_t>(n));
                        if (cmp != 0) {
                            res = static_cast<int32_t>(cmp);
                        } else if (len2 < len1) {
                            res = -1;
                        } else if (len2 == len1) {
                            res = 0;
                        } else {
                            res = 1;
                        }
                        handled = true;
                    }
                }
                if (handled) {
                    const uint64_t resU32 = static_cast<uint64_t>(static_cast<uint32_t>(res));
                    x[0] = resU32;
                    setAddSubFlags(pstate, false, true, resU32, 0ULL, resU32);
                    pc = x[30];
                    execCount++;
                    strCmpAccelCalls_++;
                    continue;
                }
            }

        // 0f. Exact native fast-path for guest mach thread id helper (0x16754)
        // Eliminates ~3.61M _pthread_self + ~3.61M _pthread_mach_thread_np (~7.22M dyld traps).
        } else if (pc == 0x16754ULL && insn == 0xa9bf7bfdu && currentMachTid_ != 0ULL) {
            if (__builtin_expect(!hotTidSigChecked_, 0)) {
                hotTidSigChecked_ = true;
                hotTidSigOk_ = false;
                if (0x16768ULL <= memSize) {
                    uint32_t w1 = 0u, w2 = 0u, w3 = 0u, w4 = 0u;
                    std::memcpy(&w1, mem + 0x16758ULL, 4);
                    std::memcpy(&w2, mem + 0x1675cULL, 4);
                    std::memcpy(&w3, mem + 0x16760ULL, 4);
                    std::memcpy(&w4, mem + 0x16764ULL, 4);
                    hotTidSigOk_ = (w1 == 0x910003fdu && w2 == 0x94f81ea9u &&
                                    w3 == 0xa8c17bfdu && w4 == 0x14f81e74u);
                }
            }
            if (__builtin_expect(hotTidSigOk_, 1)) {
                x[0] = currentMachTid_;
                pc = x[30];
                execCount++;
                hotTidAccelCalls_++;
                continue;
            }

        // 0g. Exact signature-verified out-of-line fast-path for VCMutexLock (0x15b3c) & VCMutexUnlock (0x15a5c).
        // Eliminates ~3.05M non-diagnostic _pthread_mutex_lock/_pthread_mutex_unlock dyld traps
        // without bloating runFastSlice L1i cache footprint.
        } else if (!inInitPhase_ &&
                   (pc == 0x15b3cULL || pc == 0x15a5cULL ||
                    pc == 0x30c5304ULL || pc == 0x30c5334ULL ||
                    pc == 0x31b380ULL || pc == 0x31b3e4ULL)) {
            uint64_t retX0 = 0ULL;
            uint64_t nextPc = 0ULL;
            if (tryFastVcMutex(pc, insn, x[0], x[1], x[30], retX0, nextPc)) {
                x[0] = retX0;
                pc = nextPc;
                execCount++;
                continue;
            }
        // 0h. Exact signature-verified out-of-line fast-path for hot TLS getter (0x16dd8) and
        // 6 leaf CRT/pthread/time import stubs (_bzero, _gettimeofday, _memcpy, _pthread_getspecific, _strlen, _strncmp).
        } else if (!inInitPhase_ &&
                   ((pc == 0x16dd8ULL) || (pc >= 0x3e1dc00ULL && pc <= 0x3e1e3ecULL))) {
            uint64_t retX0 = 0ULL;
            uint64_t nextPc = 0ULL;
            if (tryFastHotCrt(pc, insn, x[0], x[1], x[2], x[30], retX0, nextPc)) {
                x[0] = retX0;
                pc = nextPc;
                execCount++;
                continue;
            }
        // 0i. Exact bit-for-bit native accelerator for guest array flag scan loop
        // (0x2d07e4..0x2d0824 calling leaf vtable method 0x35c13c: (obj[0xf9] >> 2) & 1).
        // Covers ~10.7% of total sampled instructions (0x2d0000 + 0x35c000).
        } else if (!inInitPhase_ && pc == 0x2d07e4ULL && insn == 0x9100077bu) {
            if (__builtin_expect(!scan2d07SigChecked_, 0)) {
                scan2d07SigChecked_ = true;
                scan2d07SigOk_ = false;
                static constexpr uint32_t kScan2d07Sig[17] = {
                    0x9100077bu, 0xf9400aa8u, 0xb945f109u, 0xeb09037fu,
                    0x540006a2u, 0xb945d909u, 0xeb09037fu, 0x54000082u,
                    0xf942e908u, 0xf87b791au, 0x14000002u, 0xd280001au,
                    0xf9400348u, 0xf9405d08u, 0xaa1a03e0u, 0xd63f0100u,
                    0x34fffe00u
                };
                static constexpr uint32_t kFlagFn35c13cSig[3] = {
                    0x3943e408u, 0x53020900u, 0xd65f03c0u
                };
                if (0x2d0828ULL <= memSize && 0x35c148ULL <= memSize) {
                    scan2d07SigOk_ =
                        (std::memcmp(mem + 0x2d07e4ULL, kScan2d07Sig, sizeof(kScan2d07Sig)) == 0) &&
                        (std::memcmp(mem + 0x35c13cULL, kFlagFn35c13cSig, sizeof(kFlagFn35c13cSig)) == 0);
                }
            }
            if (__builtin_expect(scan2d07SigOk_, 1) &&
                x[21] >= 0x1000ULL && x[21] <= memSize && memSize - x[21] >= 0x18ULL) {
                uint64_t base = 0ULL;
                std::memcpy(&base, mem + x[21] + 0x10ULL, 8);
                if (base >= 0x1000ULL && base <= memSize && memSize - base >= 0x5f4ULL) {
                    uint32_t count = 0u;
                    uint32_t cap = 0u;
                    uint64_t arr = 0ULL;
                    std::memcpy(&count, mem + base + 0x5f0ULL, 4);
                    std::memcpy(&cap, mem + base + 0x5d8ULL, 4);
                    std::memcpy(&arr, mem + base + 0x5d0ULL, 8);
                    const uint64_t count64 = static_cast<uint64_t>(count);
                    const uint64_t cap64 = static_cast<uint64_t>(cap);
                    constexpr uint32_t kMaxBurst = 65536u;
                    uint64_t idx = x[27];
                    uint64_t scanned = 0ULL;
                    uint64_t lastObj = x[26];
                    uint64_t lastFlagByte = 0ULL;
                    bool ranAnyBody = false;
                    bool handled = false;
                    for (uint32_t iter = 0u; iter < kMaxBurst; ++iter) {
                        idx = idx + 1ULL;
                        if (idx >= count64) {
                            x[27] = idx;
                            x[8] = base;
                            x[9] = count64;
                            if (ranAnyBody) {
                                x[26] = lastObj;
                                x[0] = 0ULL;
                                x[30] = 0x2d0824ULL;
                            }
                            setAddSubFlags(pstate, true, true, idx, count64, idx - count64);
                            pc = 0x2d08c8ULL;
                            scanned++;
                            handled = true;
                            break;
                        }
                        if (idx >= cap64) {
                            x[27] = idx;
                            x[26] = 0ULL;
                            x[8] = base;
                            x[9] = cap64;
                            setAddSubFlags(pstate, true, true, idx, cap64, idx - cap64);
                            pc = 0x2d0814ULL;
                            scanned++;
                            handled = true;
                            break;
                        }
                        if (arr < 0x1000ULL || arr > memSize || (memSize - arr) < 8ULL ||
                            idx >= (memSize - arr) / 8ULL) {
                            if (ranAnyBody) {
                                x[27] = idx;
                                x[8] = base;
                                x[9] = cap64;
                                x[26] = lastObj;
                                x[0] = 0ULL;
                                x[30] = 0x2d0824ULL;
                                setAddSubFlags(pstate, true, true, idx, cap64, idx - cap64);
                                pc = 0x2d0804ULL;
                                handled = true;
                            }
                            break;
                        }
                        uint64_t obj = 0ULL;
                        std::memcpy(&obj, mem + arr + idx * 8ULL, 8);
                        if (obj < 0x1000ULL || obj > memSize || memSize - obj < 0xfaULL) {
                            x[27] = idx;
                            x[26] = obj;
                            x[8] = arr;
                            x[9] = cap64;
                            setAddSubFlags(pstate, true, true, idx, cap64, idx - cap64);
                            pc = 0x2d0814ULL;
                            scanned++;
                            handled = true;
                            break;
                        }
                        uint64_t vtbl = 0ULL;
                        std::memcpy(&vtbl, mem + obj, 8);
                        if (vtbl < 0x1000ULL || vtbl > memSize || memSize - vtbl < 0xc0ULL) {
                            x[27] = idx;
                            x[26] = obj;
                            x[8] = vtbl;
                            x[9] = cap64;
                            setAddSubFlags(pstate, true, true, idx, cap64, idx - cap64);
                            pc = 0x2d0818ULL;
                            scanned++;
                            handled = true;
                            break;
                        }
                        uint64_t fn = 0ULL;
                        std::memcpy(&fn, mem + vtbl + 0xb8ULL, 8);
                        if (__builtin_expect(fn != 0x35c13cULL, 0)) {
                            x[27] = idx;
                            x[26] = obj;
                            x[8] = fn;
                            x[9] = cap64;
                            x[0] = obj;
                            setAddSubFlags(pstate, true, true, idx, cap64, idx - cap64);
                            pc = 0x2d0820ULL;
                            scanned++;
                            handled = true;
                            break;
                        }
                        const uint64_t flagByte = static_cast<uint64_t>(mem[obj + 0xf9ULL]);
                        lastObj = obj;
                        lastFlagByte = flagByte;
                        ranAnyBody = true;
                        scanned++;
                        if ((flagByte & 4ULL) != 0ULL) {
                            x[27] = idx;
                            x[26] = obj;
                            x[0] = 1ULL;
                            x[8] = flagByte;
                            x[9] = cap64;
                            x[30] = 0x2d0824ULL;
                            setAddSubFlags(pstate, true, true, idx, cap64, idx - cap64);
                            pc = 0x2d0828ULL;
                            handled = true;
                            break;
                        }
                    }
                    if (!handled && ranAnyBody) {
                        x[27] = idx;
                        x[26] = lastObj;
                        x[0] = 0ULL;
                        x[8] = lastFlagByte;
                        x[9] = cap64;
                        x[30] = 0x2d0824ULL;
                        setAddSubFlags(pstate, true, true, idx, cap64, idx - cap64);
                        pc = 0x2d07e4ULL;
                        handled = true;
                    }
                    if (handled) {
                        execCount++;
                        scan2d07Calls_ += scanned;
                        continue;
                    }
                }
            }
        }
        } // end kHotPcPageMask gate (0c..0i)

        // 1. STR / LDR (unsigned immediate, 32-bit & 64-bit)
        if ((insn & 0xBF800000u) == 0xB9000000u) {
            const bool is64 = (insn & 0x40000000u) != 0;
            const bool isLoad = (insn & 0x00400000u) != 0;
            const uint64_t off = static_cast<uint64_t>((insn >> 10) & 0xFFFu) << (is64 ? 3 : 2);
            const uint32_t rn = (insn >> 5) & 0x1Fu;
            const uint32_t rt = insn & 0x1Fu;
            const uint64_t base = (rn == 31u) ? sp : x[rn];
            const uint64_t addr = base + off;
            const size_t width = is64 ? 8u : 4u;
            if (__builtin_expect(isLoad && is64 && off == 0u && (base & (1ULL << 63)) != 0u, 0)) {
                if (__builtin_expect(stackChkGuardEnabled_ &&
                                     ((base >> 24) & 0x7FFFFFFULL) == 0ULL &&
                                     (base & stackChkGuardOrdinalMask_) == stackChkGuardOrdinal_, 1)) {
                    if (rt < 31u) x[rt] = stackChkGuardVal_;
                    pc += 4u;
                    execCount++;
                    stackGuardFastCalls_++;
                    continue;
                }
                goto fallback_step;
            }
            if (__builtin_expect(addr > memSize || memSize - addr < width, 0)) {
                goto fallback_step;
            }
            if (isLoad) {
                uint64_t val = 0;
                std::memcpy(&val, mem + addr, width);
                if (rt < 31u) x[rt] = val;
            } else {
                const uint64_t val = (rt < 31u) ? x[rt] : 0ULL;
                if (__builtin_expect(addr < 0x1000ULL, 0)) {
                    recordNullWrite(pc, addr, val);
                } else {
                    std::memcpy(mem + addr, &val, width);
                }
            }
            pc += 4u;
            execCount++;
            continue;
        }

        // 2. ADD / SUB / ADDS / SUBS (immediate)
        if ((insn & 0x1F000000u) == 0x11000000u) {
            const bool sf = (insn & 0x80000000u) != 0;
            const bool isSub = (insn & 0x40000000u) != 0;
            const bool setFlags = (insn & 0x20000000u) != 0;
            uint64_t imm12 = (insn >> 10) & 0xFFFu;
            if (insn & 0x00400000u) imm12 <<= 12;
            const uint32_t rn = (insn >> 5) & 0x1Fu;
            const uint32_t rd = insn & 0x1Fu;
            const uint64_t lhs = (rn == 31u) ? sp : x[rn];
            uint64_t res = isSub ? (lhs - imm12) : (lhs + imm12);
            if (!sf) res &= 0xFFFFFFFFULL;
            if (rd == 31u) {
                if (!setFlags) sp = res;
            } else {
                x[rd] = res;
            }
            if (setFlags) {
                const uint64_t lhsMasked = sf ? lhs : (lhs & 0xFFFFFFFFULL);
                const uint64_t rhsMasked = sf ? imm12 : (imm12 & 0xFFFFFFFFULL);
                setAddSubFlags(pstate, sf, isSub, lhsMasked, rhsMasked, res);
            }
            pc += 4u;
            execCount++;
            continue;
        }

        // 3. B / BL imm26
        if ((insn & 0x7C000000u) == 0x14000000u) {
            const bool link = (insn & 0x80000000u) != 0;
            int32_t imm26 = static_cast<int32_t>(insn & 0x03FFFFFFu);
            if (imm26 & 0x02000000) imm26 |= static_cast<int32_t>(0xFC000000u);
            if (link) x[30] = pc + 4u;
            pc = static_cast<uint64_t>(static_cast<int64_t>(pc) + static_cast<int64_t>(imm26) * 4);
            execCount++;
            continue;
        }

        // 4. B.cond imm19
        if ((insn & 0xFF000010u) == 0x54000000u) {
            const uint32_t cond = insn & 0xFu;
            int64_t imm19 = static_cast<int64_t>((insn >> 5) & 0x7FFFFu);
            if (imm19 & (1LL << 18)) imm19 |= ~((1LL << 19) - 1);
            pc = evalCond(pstate, cond)
                ? static_cast<uint64_t>(static_cast<int64_t>(pc) + imm19 * 4)
                : (pc + 4u);
            execCount++;
            continue;
        }

        // 5. CBZ / CBNZ (32/64-bit)
        if ((insn & 0x7E000000u) == 0x34000000u) {
            const bool sf = (insn & 0x80000000u) != 0;
            const bool isNz = (insn & 0x01000000u) != 0;
            const uint32_t rt = insn & 0x1Fu;
            int64_t imm19 = static_cast<int64_t>((insn >> 5) & 0x7FFFFu);
            if (imm19 & (1LL << 18)) imm19 |= ~((1LL << 19) - 1);
            uint64_t val = (rt < 31u) ? x[rt] : 0ULL;
            if (!sf) val &= 0xFFFFFFFFULL;
            const bool take = isNz ? (val != 0ULL) : (val == 0ULL);
            pc = take
                ? static_cast<uint64_t>(static_cast<int64_t>(pc) + imm19 * 4)
                : (pc + 4u);
            execCount++;
            continue;
        }

        // 6. MOV (register alias: ORR Xd/Wd, XZR/WZR, Xm/Wm)
        if ((insn & 0x7FE0FFE0u) == 0x2A0003E0u) {
            const bool sf = (insn & 0x80000000u) != 0;
            const uint32_t rm = (insn >> 16) & 0x1Fu;
            const uint32_t rd = insn & 0x1Fu;
            uint64_t val = (rm < 31u) ? x[rm] : 0ULL;
            if (!sf) val &= 0xFFFFFFFFULL;
            if (rd < 31u) x[rd] = val;
            pc += 4u;
            execCount++;
            continue;
        }

        // 7. ADD / SUB / ADDS / SUBS (shifted register)
        if ((insn & 0x1F200000u) == 0x0B000000u) {
            const bool sf = (insn & 0x80000000u) != 0;
            const bool isSub = (insn & 0x40000000u) != 0;
            const bool setFlags = (insn & 0x20000000u) != 0;
            const uint32_t shift = (insn >> 22) & 0x3u;
            const uint32_t imm6 = (insn >> 10) & 0x3Fu;
            const uint32_t maxBits = sf ? 64u : 32u;
            if (shift <= 2u && imm6 < maxBits) {
                const uint32_t rm = (insn >> 16) & 0x1Fu;
                const uint32_t rn = (insn >> 5) & 0x1Fu;
                const uint32_t rd = insn & 0x1Fu;
                uint64_t lhs = (rn < 31u) ? x[rn] : 0ULL;
                uint64_t rhs = (rm < 31u) ? x[rm] : 0ULL;
                if (!sf) { lhs &= 0xFFFFFFFFULL; rhs &= 0xFFFFFFFFULL; }
                if (shift == 0u) { rhs <<= imm6; if (!sf) rhs &= 0xFFFFFFFFULL; }
                else if (shift == 1u) rhs >>= imm6;
                else rhs = sf ? static_cast<uint64_t>(static_cast<int64_t>(rhs) >> imm6)
                              : static_cast<uint64_t>(static_cast<uint32_t>(static_cast<int32_t>(static_cast<uint32_t>(rhs)) >> imm6));
                uint64_t res = isSub ? (lhs - rhs) : (lhs + rhs);
                if (!sf) res &= 0xFFFFFFFFULL;
                if (rd < 31u) x[rd] = res;
                if (setFlags) setAddSubFlags(pstate, sf, isSub, lhs, rhs, res);
                pc += 4u;
                execCount++;
                continue;
            }
        }

        // 8. LDRB / STRB (unsigned immediate)
        if ((insn & 0xFF800000u) == 0x39000000u) {
            const bool isLoad = (insn & 0x00400000u) != 0;
            const uint64_t off = (insn >> 10) & 0xFFFu;
            const uint32_t rn = (insn >> 5) & 0x1Fu;
            const uint32_t rt = insn & 0x1Fu;
            const uint64_t base = (rn == 31u) ? sp : x[rn];
            const uint64_t addr = base + off;
            if (__builtin_expect(addr > memSize || memSize - addr < 1u, 0)) {
                goto fallback_step;
            }
            if (isLoad) {
                if (rt < 31u) x[rt] = mem[addr];
            } else {
                const uint8_t bval = static_cast<uint8_t>((rt < 31u) ? (x[rt] & 0xFFu) : 0u);
                if (__builtin_expect(addr < 0x1000ULL, 0)) {
                    recordNullWrite(pc, addr, bval);
                } else {
                    mem[addr] = bval;
                }
            }
            pc += 4u;
            execCount++;
            continue;
        }

        // 9. STP / LDP (32-bit & 64-bit GPR)
        if ((insn & 0x7E000000u) == 0x28000000u && (insn & 0x40000000u) == 0u) {
            const uint32_t mode = (insn >> 23) & 0x3u;
            if (mode == 1u || mode == 2u || mode == 3u) {
                const bool is64 = (insn & 0x80000000u) != 0;
                const size_t width = is64 ? 8u : 4u;
                const bool isLoad = (insn & 0x00400000u) != 0;
                int64_t imm7 = static_cast<int64_t>((insn >> 15) & 0x7Fu);
                if (imm7 & (1LL << 6)) imm7 |= ~((1LL << 7) - 1);
                const int64_t off = imm7 * static_cast<int64_t>(width);
                const uint32_t rt2 = (insn >> 10) & 0x1Fu;
                const uint32_t rn = (insn >> 5) & 0x1Fu;
                const uint32_t rt = insn & 0x1Fu;
                const uint64_t base = (rn == 31u) ? sp : x[rn];
                const uint64_t addr = (mode == 1u) ? base : static_cast<uint64_t>(static_cast<int64_t>(base) + off);
                if (__builtin_expect(addr > memSize || memSize - addr < width * 2u, 0)) {
                    goto fallback_step;
                }
                if (isLoad) {
                    uint64_t v1 = 0, v2 = 0;
                    std::memcpy(&v1, mem + addr, width);
                    std::memcpy(&v2, mem + addr + width, width);
                    if (rt < 31u) x[rt] = v1;
                    if (rt2 < 31u) x[rt2] = v2;
                } else {
                    const uint64_t v1 = (rt < 31u) ? x[rt] : 0ULL;
                    const uint64_t v2 = (rt2 < 31u) ? x[rt2] : 0ULL;
                    if (__builtin_expect(addr < 0x1000ULL, 0)) {
                        recordNullWrite(pc, addr, v1);
                    } else {
                        std::memcpy(mem + addr, &v1, width);
                        std::memcpy(mem + addr + width, &v2, width);
                    }
                }
                if (mode == 1u || mode == 3u) {
                    const uint64_t updated = static_cast<uint64_t>(static_cast<int64_t>(base) + off);
                    if (rn == 31u) sp = updated; else x[rn] = updated;
                }
                pc += 4u;
                execCount++;
                continue;
            }
        }

        // 10. ADRP / ADR
        if ((insn & 0x1F000000u) == 0x10000000u) {
            const bool isAdrp = (insn & 0x80000000u) != 0;
            const uint32_t rd = insn & 0x1Fu;
            int64_t immlo = (insn >> 29) & 0x3u;
            int64_t immhi = (insn >> 5) & 0x7FFFFu;
            int64_t imm = (immhi << 2) | immlo;
            if (imm & (1LL << 20)) imm |= ~((1LL << 21) - 1);
            const uint64_t result = isAdrp
                ? ((pc & ~0xFFFULL) + (static_cast<uint64_t>(imm) << 12))
                : static_cast<uint64_t>(static_cast<int64_t>(pc) + imm);
            if (rd < 31u) x[rd] = result;
            pc += 4u;
            execCount++;
            continue;
        }

        // 11. MOVZ / MOVN / MOVK
        if ((insn & 0x1F800000u) == 0x12800000u) {
            const uint32_t opc = (insn >> 29) & 0x3u;
            if (opc == 0u || opc == 2u || opc == 3u) {
                const bool sf = (insn & 0x80000000u) != 0;
                const uint32_t hw = (insn >> 21) & 0x3u;
                const uint64_t imm16 = (insn >> 5) & 0xFFFFu;
                const uint32_t rd = insn & 0x1Fu;
                const uint32_t shift = hw * 16u;
                if (opc == 2u || opc == 0u) {
                    uint64_t val = imm16 << shift;
                    if (opc == 0u) val = ~val;
                    if (!sf) val &= 0xFFFFFFFFULL;
                    if (rd < 31u) x[rd] = val;
                } else if (rd < 31u) {
                    const uint64_t mask = ~(0xFFFFULL << shift);
                    uint64_t val = (x[rd] & mask) | (imm16 << shift);
                    if (!sf) val &= 0xFFFFFFFFULL;
                    x[rd] = val;
                }
                pc += 4u;
                execCount++;
                continue;
            }
        }

        // 12. RET Xn
        if ((insn & 0xFFFFFC1Fu) == 0xD65F0000u) {
            const uint32_t rn = (insn >> 5) & 0x1Fu;
            pc = (rn < 31u) ? x[rn] : 0ULL;
            execCount++;
            if (pc == 0ULL) {
                state_.halted = true;
                return finish(step + 1u, EngineStatus::Ok);
            }
            continue;
        }

        // 13. TBZ / TBNZ
        if ((insn & 0x7E000000u) == 0x36000000u) {
            const bool isNz = (insn & 0x01000000u) != 0;
            const uint32_t bitPos = (((insn >> 31) & 1u) << 5) | ((insn >> 19) & 0x1Fu);
            const uint32_t rt = insn & 0x1Fu;
            int64_t imm14 = static_cast<int64_t>((insn >> 5) & 0x3FFFu);
            if (imm14 & (1LL << 13)) imm14 |= ~((1LL << 14) - 1);
            const uint64_t val = (rt < 31u) ? x[rt] : 0ULL;
            const bool bitSet = ((val >> bitPos) & 1ULL) != 0;
            const bool take = isNz ? bitSet : !bitSet;
            pc = take
                ? static_cast<uint64_t>(static_cast<int64_t>(pc) + imm14 * 4)
                : (pc + 4u);
            execCount++;
            continue;
        }

        // 14. LDRH / STRH (unsigned immediate)
        if ((insn & 0xFF800000u) == 0x79000000u) {
            const bool isLoad = (insn & 0x00400000u) != 0;
            const uint64_t off = static_cast<uint64_t>((insn >> 10) & 0xFFFu) << 1;
            const uint32_t rn = (insn >> 5) & 0x1Fu;
            const uint32_t rt = insn & 0x1Fu;
            const uint64_t base = (rn == 31u) ? sp : x[rn];
            const uint64_t addr = base + off;
            if (__builtin_expect(addr > memSize || memSize - addr < 2u, 0)) {
                goto fallback_step;
            }
            if (isLoad) {
                uint16_t hval = 0;
                std::memcpy(&hval, mem + addr, 2);
                if (rt < 31u) x[rt] = hval;
            } else {
                const uint16_t hval = static_cast<uint16_t>((rt < 31u) ? (x[rt] & 0xFFFFu) : 0u);
                if (__builtin_expect(addr < 0x1000ULL, 0)) {
                    recordNullWrite(pc, addr, hval);
                } else {
                    std::memcpy(mem + addr, &hval, 2);
                }
            }
            pc += 4u;
            execCount++;
            continue;
        }

        // 15. CSEL / CSINC / CSINV / CSNEG (including CSET / CSETM)
        if ((insn & 0x1FE00800u) == 0x1A800000u) {
            const bool sf = (insn & 0x80000000u) != 0;
            const bool op = (insn & 0x40000000u) != 0;
            const bool op2 = (insn & 0x00000400u) != 0;
            const uint32_t rm = (insn >> 16) & 0x1Fu;
            const uint32_t cond = (insn >> 12) & 0xFu;
            const uint32_t rn = (insn >> 5) & 0x1Fu;
            const uint32_t rd = insn & 0x1Fu;
            uint64_t lhs = (rn < 31u) ? x[rn] : 0ULL;
            uint64_t rhs = (rm < 31u) ? x[rm] : 0ULL;
            if (!sf) { lhs &= 0xFFFFFFFFULL; rhs &= 0xFFFFFFFFULL; }
            uint64_t res = 0ULL;
            if (evalCond(pstate, cond)) {
                res = lhs;
            } else if (!op && !op2) {
                res = rhs;
            } else if (!op && op2) {
                res = rhs + 1ULL;
            } else if (op && !op2) {
                res = ~rhs;
            } else {
                res = static_cast<uint64_t>(0ULL - rhs);
            }
            if (!sf) res &= 0xFFFFFFFFULL;
            if (rd < 31u) x[rd] = res;
            pc += 4u;
            execCount++;
            continue;
        }

        // 16. MADD / MSUB (including MUL alias)
        if ((insn & 0x7FE00000u) == 0x1B000000u) {
            const bool sf = (insn & 0x80000000u) != 0;
            const bool isSub = (insn & 0x00008000u) != 0;
            const uint32_t rm = (insn >> 16) & 0x1Fu;
            const uint32_t ra = (insn >> 10) & 0x1Fu;
            const uint32_t rn = (insn >> 5) & 0x1Fu;
            const uint32_t rd = insn & 0x1Fu;
            const uint64_t va = (ra < 31u) ? x[ra] : 0ULL;
            const uint64_t vn = (rn < 31u) ? x[rn] : 0ULL;
            const uint64_t vm = (rm < 31u) ? x[rm] : 0ULL;
            uint64_t res = isSub ? (va - vn * vm) : (va + vn * vm);
            if (!sf) res &= 0xFFFFFFFFULL;
            if (rd < 31u) x[rd] = res;
            pc += 4u;
            execCount++;
            continue;
        }

        // 17. Logical (shifted register): AND / BIC / ORR / ORN / EOR / EON / ANDS / BICS
        if ((insn & 0x1F000000u) == 0x0A000000u) {
            const bool sf = (insn & 0x80000000u) != 0;
            const uint32_t imm6 = (insn >> 10) & 0x3Fu;
            const uint32_t maxBits = sf ? 64u : 32u;
            if (imm6 < maxBits) {
                const uint32_t opc = (insn >> 29) & 0x3u;
                const uint32_t shift = (insn >> 22) & 0x3u;
                const bool invert = (insn & 0x00200000u) != 0;
                const uint32_t rm = (insn >> 16) & 0x1Fu;
                const uint32_t rn = (insn >> 5) & 0x1Fu;
                const uint32_t rd = insn & 0x1Fu;
                uint64_t lhs = (rn < 31u) ? x[rn] : 0ULL;
                uint64_t rhs = (rm < 31u) ? x[rm] : 0ULL;
                if (!sf) { lhs &= 0xFFFFFFFFULL; rhs &= 0xFFFFFFFFULL; }
                if (shift == 0u) rhs <<= imm6;
                else if (shift == 1u) rhs >>= imm6;
                else if (shift == 2u) {
                    rhs = sf ? static_cast<uint64_t>(static_cast<int64_t>(rhs) >> imm6)
                             : static_cast<uint64_t>(static_cast<uint32_t>(static_cast<int32_t>(static_cast<uint32_t>(rhs)) >> imm6));
                } else if (imm6 != 0u) {
                    rhs = sf ? ((rhs >> imm6) | (rhs << (64u - imm6)))
                             : ((((rhs & 0xFFFFFFFFULL) >> imm6) | ((rhs & 0xFFFFFFFFULL) << (32u - imm6))) & 0xFFFFFFFFULL);
                }
                if (invert) rhs = sf ? ~rhs : (~rhs & 0xFFFFFFFFULL);
                uint64_t res = 0ULL;
                if (opc == 0u || opc == 3u) res = lhs & rhs;
                else if (opc == 1u) res = lhs | rhs;
                else res = lhs ^ rhs;
                if (!sf) res &= 0xFFFFFFFFULL;
                if (rd < 31u) x[rd] = res;
                if (opc == 3u) {
                    const uint64_t nBit = sf ? ((res >> 63) & 1ULL) : ((res >> 31) & 1ULL);
                    const uint64_t zBit = (res == 0ULL) ? 1ULL : 0ULL;
                    pstate = (pstate & ~0xF0000000ULL) | (nBit << 31) | (zBit << 30);
                }
                pc += 4u;
                execCount++;
                continue;
            }
        }

        // 18. Logical (immediate): AND / ORR / EOR / ANDS (including MOV imm bitmask & TST imm)
        if ((insn & 0x1F800000u) == 0x12000000u) {
            const bool sf = (insn & 0x80000000u) != 0;
            const uint32_t n = (insn >> 22) & 0x1u;
            const uint32_t immr = (insn >> 16) & 0x3Fu;
            const uint32_t imms = (insn >> 10) & 0x3Fu;
            uint64_t mask = 0ULL;
            if ((sf || n == 0u) && decodeLogicalImm(sf, n, immr, imms, mask)) {
                const uint32_t opc = (insn >> 29) & 0x3u;
                const uint32_t rn = (insn >> 5) & 0x1Fu;
                const uint32_t rd = insn & 0x1Fu;
                uint64_t lhs = (rn < 31u) ? x[rn] : 0ULL;
                if (!sf) lhs &= 0xFFFFFFFFULL;
                uint64_t res = 0ULL;
                if (opc == 0u || opc == 3u) res = lhs & mask;
                else if (opc == 1u) res = lhs | mask;
                else res = lhs ^ mask;
                if (!sf) res &= 0xFFFFFFFFULL;
                if (opc == 3u) {
                    if (rd < 31u) x[rd] = res;
                    const uint64_t nBit = sf ? ((res >> 63) & 1ULL) : ((res >> 31) & 1ULL);
                    const uint64_t zBit = (res == 0ULL) ? 1ULL : 0ULL;
                    pstate = (pstate & ~0xF0000000ULL) | (nBit << 31) | (zBit << 30);
                } else {
                    if (rd == 31u) sp = res; else x[rd] = res;
                }
                pc += 4u;
                execCount++;
                continue;
            }
        }

        // 19. SBFM / UBFM (LSL, LSR, ASR, UXTB, UXTH, SXTB, SXTH, SXTW)
        if ((insn & 0x1F800000u) == 0x13000000u) {
            const bool sf = (insn & 0x80000000u) != 0;
            const uint32_t opc = (insn >> 29) & 0x3u;
            const uint32_t immr = (insn >> 16) & 0x3Fu;
            const uint32_t imms = (insn >> 10) & 0x3Fu;
            const uint32_t maxBits = sf ? 64u : 32u;
            if ((opc == 0u || opc == 2u) && immr < maxBits && imms < maxBits) {
                const bool isSigned = (opc == 0u);
                const uint32_t rn = (insn >> 5) & 0x1Fu;
                const uint32_t rd = insn & 0x1Fu;
                uint64_t src = (rn < 31u) ? x[rn] : 0ULL;
                if (!sf) src &= 0xFFFFFFFFULL;
                uint64_t res = 0ULL;
                if (imms >= immr) {
                    const uint32_t width = imms - immr + 1u;
                    const uint64_t wmask = (width == 64u) ? ~0ULL : ((1ULL << width) - 1ULL);
                    res = (src >> immr) & wmask;
                    if (isSigned && width < 64u && ((res >> (width - 1u)) & 1ULL)) {
                        res |= ~wmask;
                    }
                } else {
                    const uint32_t lshift = maxBits - immr;
                    const uint32_t width = imms + 1u;
                    const uint64_t wmask = (width == 64u) ? ~0ULL : ((1ULL << width) - 1ULL);
                    uint64_t val = src & wmask;
                    if (isSigned && width < 64u && ((val >> (width - 1u)) & 1ULL)) {
                        val |= ~wmask;
                    }
                    res = (lshift < 64u) ? (val << lshift) : 0ULL;
                }
                if (!sf) res &= 0xFFFFFFFFULL;
                if (rd < 31u) x[rd] = res;
                pc += 4u;
                execCount++;
                continue;
            }
        }

        // 20. SIMD/FP STP / LDP (S=32b, D=64b, Q=128b; post-index, signed offset, pre-index)
        if ((insn & 0x3E000000u) == 0x2C000000u) {
            const uint32_t opc = (insn >> 30) & 0x3u;
            const uint32_t mode = (insn >> 23) & 0x3u;
            if (opc <= 2u && (mode == 1u || mode == 2u || mode == 3u)) {
                const bool isLoad = (insn & 0x00400000u) != 0;
                const size_t width = (opc == 0u) ? 4u : (opc == 1u ? 8u : 16u);
                int64_t imm7 = static_cast<int64_t>((insn >> 15) & 0x7Fu);
                if (imm7 & (1LL << 6)) imm7 |= ~((1LL << 7) - 1);
                const int64_t off = imm7 * static_cast<int64_t>(width);
                const uint32_t rt2 = (insn >> 10) & 0x1Fu;
                const uint32_t rn = (insn >> 5) & 0x1Fu;
                const uint32_t rt = insn & 0x1Fu;
                const uint64_t base = (rn == 31u) ? sp : x[rn];
                const uint64_t addr = (mode == 1u) ? base : static_cast<uint64_t>(static_cast<int64_t>(base) + off);
                if (__builtin_expect(addr > memSize || memSize - addr < width * 2u, 0)) {
                    goto fallback_step;
                }
                if (isLoad) {
                    v[rt] = {};
                    v[rt2] = {};
                    std::memcpy(&v[rt], mem + addr, width);
                    std::memcpy(&v[rt2], mem + addr + width, width);
                } else {
                    if (__builtin_expect(addr < 0x1000ULL, 0)) {
                        recordNullWrite(pc, addr, v[rt].lo);
                    } else {
                        std::memcpy(mem + addr, &v[rt], width);
                        std::memcpy(mem + addr + width, &v[rt2], width);
                    }
                }
                if (mode == 1u || mode == 3u) {
                    const uint64_t updated = static_cast<uint64_t>(static_cast<int64_t>(base) + off);
                    if (rn == 31u) sp = updated; else x[rn] = updated;
                }
                pc += 4u;
                execCount++;
                neonFastOps_++;
                continue;
            }
        }

        // 21. SIMD/FP STR / LDR (unsigned immediate: B/H/S/D/Q)
        if ((insn & 0x3F000000u) == 0x3D000000u) {
            const uint32_t size = (insn >> 30) & 0x3u;
            const uint32_t opc = (insn >> 22) & 0x3u;
            if (size == 0u || (opc & 2u) == 0u) {
                const bool isQ = (size == 0u) && ((opc & 2u) != 0u);
                const bool isLoad = (opc & 1u) != 0u;
                const size_t width = isQ ? 16u : (size_t{1} << size);
                const uint64_t off = static_cast<uint64_t>((insn >> 10) & 0xFFFu) * width;
                const uint32_t rn = (insn >> 5) & 0x1Fu;
                const uint32_t rt = insn & 0x1Fu;
                const uint64_t base = (rn == 31u) ? sp : x[rn];
                const uint64_t addr = base + off;
                if (__builtin_expect(addr > memSize || memSize - addr < width, 0)) {
                    goto fallback_step;
                }
                if (isLoad) {
                    v[rt] = {};
                    std::memcpy(&v[rt], mem + addr, width);
                } else {
                    if (__builtin_expect(addr < 0x1000ULL, 0)) {
                        recordNullWrite(pc, addr, v[rt].lo);
                    } else {
                        std::memcpy(mem + addr, &v[rt], width);
                    }
                }
                pc += 4u;
                execCount++;
                neonFastOps_++;
                continue;
            }
        }

        // 22. SIMD/FP pre-index / post-index STR / LDR (B/H/S/D/Q)
        if ((insn & 0x3F200400u) == 0x3C000400u) {
            const uint32_t size = (insn >> 30) & 0x3u;
            const uint32_t opc = (insn >> 22) & 0x3u;
            if (size == 0u || (opc & 2u) == 0u) {
                const bool isQ = (size == 0u) && ((opc & 2u) != 0u);
                const bool isLoad = (opc & 1u) != 0u;
                const bool isPre = (insn & 0x00000800u) != 0;
                const size_t width = isQ ? 16u : (size_t{1} << size);
                int64_t imm9 = static_cast<int64_t>((insn >> 12) & 0x1FFu);
                if (imm9 & (1LL << 8)) imm9 |= ~((1LL << 9) - 1);
                const uint32_t rn = (insn >> 5) & 0x1Fu;
                const uint32_t rt = insn & 0x1Fu;
                const uint64_t base = (rn == 31u) ? sp : x[rn];
                const uint64_t addr = isPre ? static_cast<uint64_t>(static_cast<int64_t>(base) + imm9) : base;
                if (__builtin_expect(addr > memSize || memSize - addr < width, 0)) {
                    goto fallback_step;
                }
                if (isLoad) {
                    v[rt] = {};
                    std::memcpy(&v[rt], mem + addr, width);
                } else {
                    if (__builtin_expect(addr < 0x1000ULL, 0)) {
                        recordNullWrite(pc, addr, v[rt].lo);
                    } else {
                        std::memcpy(mem + addr, &v[rt], width);
                    }
                }
                const uint64_t updated = static_cast<uint64_t>(static_cast<int64_t>(base) + imm9);
                if (rn == 31u) sp = updated; else x[rn] = updated;
                pc += 4u;
                execCount++;
                neonFastOps_++;
                continue;
            }
        }

        // 23. SIMD/FP STUR / LDUR (unscaled signed 9-bit offset: B/H/S/D/Q)
        if ((insn & 0x3F200C00u) == 0x3C000000u) {
            const uint32_t size = (insn >> 30) & 0x3u;
            const uint32_t opc = (insn >> 22) & 0x3u;
            if (size == 0u || (opc & 2u) == 0u) {
                const bool isQ = (size == 0u) && ((opc & 2u) != 0u);
                const bool isLoad = (opc & 1u) != 0u;
                const size_t width = isQ ? 16u : (size_t{1} << size);
                int64_t imm9 = static_cast<int64_t>((insn >> 12) & 0x1FFu);
                if (imm9 & (1LL << 8)) imm9 |= ~((1LL << 9) - 1);
                const uint32_t rn = (insn >> 5) & 0x1Fu;
                const uint32_t rt = insn & 0x1Fu;
                const uint64_t base = (rn == 31u) ? sp : x[rn];
                const uint64_t addr = static_cast<uint64_t>(static_cast<int64_t>(base) + imm9);
                if (__builtin_expect(addr > memSize || memSize - addr < width, 0)) {
                    goto fallback_step;
                }
                if (isLoad) {
                    v[rt] = {};
                    std::memcpy(&v[rt], mem + addr, width);
                } else {
                    if (__builtin_expect(addr < 0x1000ULL, 0)) {
                        recordNullWrite(pc, addr, v[rt].lo);
                    } else {
                        std::memcpy(mem + addr, &v[rt], width);
                    }
                }
                pc += 4u;
                execCount++;
                neonFastOps_++;
                continue;
            }
        }

        // 24. NEON DUP Vd.T, Rn
        if ((insn & 0xBFF8FC00u) == 0x0E000C00u) {
            const uint32_t imm5 = (insn >> 16) & 0x1Fu;
            if (imm5 != 0u) {
                const uint32_t tz = static_cast<uint32_t>(__builtin_ctz(imm5));
                if (tz <= 3u) {
                    const bool isQ = (insn & 0x40000000u) != 0;
                    const uint32_t rn = (insn >> 5) & 0x1Fu;
                    const uint32_t rd = insn & 0x1Fu;
                    const uint64_t src = (rn < 31u) ? x[rn] : 0ULL;
                    uint64_t dup64 = 0ULL;
                    if (tz == 0u) {
                        dup64 = (src & 0xFFULL) * 0x0101010101010101ULL;
                    } else if (tz == 1u) {
                        dup64 = (src & 0xFFFFULL) * 0x0001000100010001ULL;
                    } else if (tz == 2u) {
                        const uint64_t w = src & 0xFFFFFFFFULL;
                        dup64 = w | (w << 32);
                    } else {
                        dup64 = src;
                    }
                    v[rd].lo = dup64;
                    v[rd].hi = isQ ? dup64 : 0ULL;
                    pc += 4u;
                    execCount++;
                    neonFastOps_++;
                    continue;
                }
            }
        }

        // 25. NEON bitwise AND / BIC / ORR / ORN / EOR (8B / 16B)
        if ((insn & 0xBF20FC00u) == 0x0E201C00u || (insn & 0xBFE0FC00u) == 0x2E201C00u) {
            const bool isQ = (insn & 0x40000000u) != 0;
            const bool isEor = (insn & 0x20000000u) != 0;
            const uint32_t size = (insn >> 22) & 0x3u;
            const uint32_t rm = (insn >> 16) & 0x1Fu;
            const uint32_t rn = (insn >> 5) & 0x1Fu;
            const uint32_t rd = insn & 0x1Fu;
            const uint64_t al = v[rn].lo, ah = v[rn].hi;
            const uint64_t bl = v[rm].lo, bh = v[rm].hi;
            if (isEor) {
                v[rd].lo = al ^ bl;
                v[rd].hi = isQ ? (ah ^ bh) : 0ULL;
            } else if (size == 0u) {
                v[rd].lo = al & bl;
                v[rd].hi = isQ ? (ah & bh) : 0ULL;
            } else if (size == 1u) {
                v[rd].lo = al & ~bl;
                v[rd].hi = isQ ? (ah & ~bh) : 0ULL;
            } else if (size == 2u) {
                v[rd].lo = al | bl;
                v[rd].hi = isQ ? (ah | bh) : 0ULL;
            } else {
                v[rd].lo = al | ~bl;
                v[rd].hi = isQ ? (ah | ~bh) : 0ULL;
            }
            pc += 4u;
            execCount++;
            neonFastOps_++;
            continue;
        }

        // 26. NEON integer ADD / SUB (vector 8B/16B/4H/8H/2S/4S/2D)
        if ((insn & 0x9F20FC00u) == 0x0E208400u) {
            const bool isQ = (insn & 0x40000000u) != 0;
            const bool isSub = (insn & 0x20000000u) != 0;
            const uint32_t size = (insn >> 22) & 0x3u;
            const uint32_t rm = (insn >> 16) & 0x1Fu;
            const uint32_t rn = (insn >> 5) & 0x1Fu;
            const uint32_t rd = insn & 0x1Fu;
            auto laneAddSub = [isSub, size](uint64_t a, uint64_t b) -> uint64_t {
                if (size == 1u) {
                    uint16_t la[4], lb[4], ld[4];
                    std::memcpy(la, &a, 8);
                    std::memcpy(lb, &b, 8);
                    for (int i = 0; i < 4; ++i) {
                        ld[i] = static_cast<uint16_t>(isSub ? (la[i] - lb[i]) : (la[i] + lb[i]));
                    }
                    uint64_t r = 0ULL;
                    std::memcpy(&r, ld, 8);
                    return r;
                }
                if (size == 2u) {
                    uint32_t la[2], lb[2], ld[2];
                    std::memcpy(la, &a, 8);
                    std::memcpy(lb, &b, 8);
                    ld[0] = isSub ? (la[0] - lb[0]) : (la[0] + lb[0]);
                    ld[1] = isSub ? (la[1] - lb[1]) : (la[1] + lb[1]);
                    uint64_t r = 0ULL;
                    std::memcpy(&r, ld, 8);
                    return r;
                }
                if (size == 3u) {
                    return isSub ? (a - b) : (a + b);
                }
                uint8_t la[8], lb[8], ld[8];
                std::memcpy(la, &a, 8);
                std::memcpy(lb, &b, 8);
                for (int i = 0; i < 8; ++i) {
                    ld[i] = static_cast<uint8_t>(isSub ? (la[i] - lb[i]) : (la[i] + lb[i]));
                }
                uint64_t r = 0ULL;
                std::memcpy(&r, ld, 8);
                return r;
            };
            const uint64_t lo = laneAddSub(v[rn].lo, v[rm].lo);
            const uint64_t hi = isQ ? laneAddSub(v[rn].hi, v[rm].hi) : 0ULL;
            v[rd].lo = lo;
            v[rd].hi = hi;
            pc += 4u;
            execCount++;
            neonFastOps_++;
            continue;
        }

        // 27. NEON UMOV Rd, Vn.T[idx]
        if ((insn & 0xBFE0FC00u) == 0x0E003C00u) {
            const uint32_t imm5 = (insn >> 16) & 0x1Fu;
            if (imm5 != 0u) {
                const uint32_t tz = static_cast<uint32_t>(__builtin_ctz(imm5));
                if (tz <= 3u) {
                    const size_t elemBytes = size_t{1} << tz;
                    const size_t idx = static_cast<size_t>(imm5 >> (tz + 1u));
                    const size_t byteOff = idx * elemBytes;
                    if (byteOff + elemBytes <= 16u) {
                        const uint32_t rn = (insn >> 5) & 0x1Fu;
                        const uint32_t rd = insn & 0x1Fu;
                        uint8_t laneBuf[16];
                        std::memcpy(laneBuf, &v[rn].lo, 8);
                        std::memcpy(laneBuf + 8, &v[rn].hi, 8);
                        uint64_t out = 0ULL;
                        std::memcpy(&out, laneBuf + byteOff, elemBytes);
                        if (rd < 31u) x[rd] = out;
                        pc += 4u;
                        execCount++;
                        neonFastOps_++;
                        continue;
                    }
                }
            }
        }

        // 28. NEON integer three-same compares: CMEQ / CMGT / CMHI / CMGE / CMHS
        if ((insn & 0x9F200400u) == 0x0E200400u) {
            const uint32_t opc = (insn >> 11) & 0x1Fu;
            const bool isU = (insn & 0x20000000u) != 0;
            const bool isQ = (insn & 0x40000000u) != 0;
            const uint32_t size = (insn >> 22) & 0x3u;
            if (!(size == 3u && !isQ) &&
                ((opc == 0x11u && isU) || opc == 0x06u || opc == 0x07u)) {
                const uint32_t rm = (insn >> 16) & 0x1Fu;
                const uint32_t rn = (insn >> 5) & 0x1Fu;
                const uint32_t rd = insn & 0x1Fu;
                auto cmp64 = [opc, isU, size](uint64_t a, uint64_t b) -> uint64_t {
                    if (size == 1u) {
                        uint16_t la[4], lb[4], ld[4];
                        std::memcpy(la, &a, 8);
                        std::memcpy(lb, &b, 8);
                        for (int i = 0; i < 4; ++i) {
                            bool hit = false;
                            if (opc == 0x11u) hit = (la[i] == lb[i]);
                            else if (opc == 0x06u) hit = isU ? (la[i] > lb[i])
                                : (static_cast<int16_t>(la[i]) > static_cast<int16_t>(lb[i]));
                            else hit = isU ? (la[i] >= lb[i])
                                : (static_cast<int16_t>(la[i]) >= static_cast<int16_t>(lb[i]));
                            ld[i] = hit ? 0xFFFFu : 0u;
                        }
                        uint64_t r = 0ULL;
                        std::memcpy(&r, ld, 8);
                        return r;
                    }
                    if (size == 0u) {
                        uint8_t la[8], lb[8], ld[8];
                        std::memcpy(la, &a, 8);
                        std::memcpy(lb, &b, 8);
                        for (int i = 0; i < 8; ++i) {
                            bool hit = false;
                            if (opc == 0x11u) hit = (la[i] == lb[i]);
                            else if (opc == 0x06u) hit = isU ? (la[i] > lb[i])
                                : (static_cast<int8_t>(la[i]) > static_cast<int8_t>(lb[i]));
                            else hit = isU ? (la[i] >= lb[i])
                                : (static_cast<int8_t>(la[i]) >= static_cast<int8_t>(lb[i]));
                            ld[i] = hit ? 0xFFu : 0u;
                        }
                        uint64_t r = 0ULL;
                        std::memcpy(&r, ld, 8);
                        return r;
                    }
                    if (size == 2u) {
                        uint32_t la[2], lb[2], ld[2];
                        std::memcpy(la, &a, 8);
                        std::memcpy(lb, &b, 8);
                        for (int i = 0; i < 2; ++i) {
                            bool hit = false;
                            if (opc == 0x11u) hit = (la[i] == lb[i]);
                            else if (opc == 0x06u) hit = isU ? (la[i] > lb[i])
                                : (static_cast<int32_t>(la[i]) > static_cast<int32_t>(lb[i]));
                            else hit = isU ? (la[i] >= lb[i])
                                : (static_cast<int32_t>(la[i]) >= static_cast<int32_t>(lb[i]));
                            ld[i] = hit ? 0xFFFFFFFFu : 0u;
                        }
                        uint64_t r = 0ULL;
                        std::memcpy(&r, ld, 8);
                        return r;
                    }
                    bool hit = false;
                    if (opc == 0x11u) hit = (a == b);
                    else if (opc == 0x06u) hit = isU ? (a > b)
                        : (static_cast<int64_t>(a) > static_cast<int64_t>(b));
                    else hit = isU ? (a >= b)
                        : (static_cast<int64_t>(a) >= static_cast<int64_t>(b));
                    return hit ? ~0ULL : 0ULL;
                };
                const uint64_t lo = cmp64(v[rn].lo, v[rm].lo);
                const uint64_t hi = isQ ? cmp64(v[rn].hi, v[rm].hi) : 0ULL;
                v[rd].lo = lo;
                v[rd].hi = hi;
                pc += 4u;
                execCount++;
                neonFastOps_++;
                continue;
            }
        }

        // 29. NEON vector shift by immediate: SSHR / USHR / SSRA / USRA / SHL
        if ((insn & 0x9F800400u) == 0x0F000400u && ((insn >> 19) & 0xFu) != 0u) {
            const bool isQ = (insn & 0x40000000u) != 0;
            const bool isU = (insn & 0x20000000u) != 0;
            const uint32_t opc = (insn >> 11) & 0x1Fu;
            if (opc == 0x00u || opc == 0x02u || (opc == 0x0Au && !isU)) {
                const uint32_t immh = (insn >> 19) & 0xFu;
                const uint32_t immb = (insn >> 16) & 0x7u;
                uint32_t esize = 8u;
                if (immh & 0x8u) esize = 64u;
                else if (immh & 0x4u) esize = 32u;
                else if (immh & 0x2u) esize = 16u;
                if (!(esize == 64u && !isQ)) {
                    const uint32_t rn = (insn >> 5) & 0x1Fu;
                    const uint32_t rd = insn & 0x1Fu;
                    const uint32_t immhb = (immh << 3) | immb;
                    const bool isLeft = (opc == 0x0Au);
                    const bool isAccum = (opc == 0x02u);
                    const uint32_t shift = isLeft ? (immhb - esize) : (esize * 2u - immhb);
                    auto shift64 = [esize, isU, isLeft, isAccum, shift](uint64_t src, uint64_t od) -> uint64_t {
                        if (esize == 16u) {
                            uint16_t s[4], d[4], out[4];
                            std::memcpy(s, &src, 8);
                            std::memcpy(d, &od, 8);
                            const uint32_t rsh = (shift >= 16u) ? 15u : shift;
                            for (int i = 0; i < 4; ++i) {
                                uint16_t sv = 0u;
                                if (isLeft) {
                                    sv = (shift < 16u) ? static_cast<uint16_t>(s[i] << shift) : 0u;
                                } else if (isU) {
                                    sv = (shift < 16u) ? static_cast<uint16_t>(s[i] >> shift) : 0u;
                                } else {
                                    sv = static_cast<uint16_t>(static_cast<int16_t>(s[i]) >> rsh);
                                }
                                out[i] = isAccum ? static_cast<uint16_t>(d[i] + sv) : sv;
                            }
                            uint64_t r = 0ULL;
                            std::memcpy(&r, out, 8);
                            return r;
                        }
                        if (esize == 8u) {
                            uint8_t s[8], d[8], out[8];
                            std::memcpy(s, &src, 8);
                            std::memcpy(d, &od, 8);
                            const uint32_t rsh = (shift >= 8u) ? 7u : shift;
                            for (int i = 0; i < 8; ++i) {
                                uint8_t sv = 0u;
                                if (isLeft) {
                                    sv = (shift < 8u) ? static_cast<uint8_t>(s[i] << shift) : 0u;
                                } else if (isU) {
                                    sv = (shift < 8u) ? static_cast<uint8_t>(s[i] >> shift) : 0u;
                                } else {
                                    sv = static_cast<uint8_t>(static_cast<int8_t>(s[i]) >> rsh);
                                }
                                out[i] = isAccum ? static_cast<uint8_t>(d[i] + sv) : sv;
                            }
                            uint64_t r = 0ULL;
                            std::memcpy(&r, out, 8);
                            return r;
                        }
                        if (esize == 32u) {
                            uint32_t s[2], d[2], out[2];
                            std::memcpy(s, &src, 8);
                            std::memcpy(d, &od, 8);
                            const uint32_t rsh = (shift >= 32u) ? 31u : shift;
                            for (int i = 0; i < 2; ++i) {
                                uint32_t sv = 0u;
                                if (isLeft) {
                                    sv = (shift < 32u) ? (s[i] << shift) : 0u;
                                } else if (isU) {
                                    sv = (shift < 32u) ? (s[i] >> shift) : 0u;
                                } else {
                                    sv = static_cast<uint32_t>(static_cast<int32_t>(s[i]) >> rsh);
                                }
                                out[i] = isAccum ? (d[i] + sv) : sv;
                            }
                            uint64_t r = 0ULL;
                            std::memcpy(&r, out, 8);
                            return r;
                        }
                        const uint32_t rsh = (shift >= 64u) ? 63u : shift;
                        uint64_t sv = 0ULL;
                        if (isLeft) {
                            sv = (shift < 64u) ? (src << shift) : 0ULL;
                        } else if (isU) {
                            sv = (shift < 64u) ? (src >> shift) : 0ULL;
                        } else {
                            sv = static_cast<uint64_t>(static_cast<int64_t>(src) >> rsh);
                        }
                        return isAccum ? (od + sv) : sv;
                    };
                    const uint64_t lo = shift64(v[rn].lo, v[rd].lo);
                    const uint64_t hi = isQ ? shift64(v[rn].hi, v[rd].hi) : 0ULL;
                    v[rd].lo = lo;
                    v[rd].hi = hi;
                    pc += 4u;
                    execCount++;
                    neonFastOps_++;
                    continue;
                }
            }
        }

        // 30. GPR pre-index / post-index load/store (B/H/W/X and signed SB/SH/SW)
        if ((insn & 0x3F200400u) == 0x38000400u) {
            const uint32_t size = (insn >> 30) & 0x3u;
            const uint32_t opc = (insn >> 22) & 0x3u;
            if (!(size == 3u && opc >= 2u) && !(size == 2u && opc == 3u)) {
                const bool isPre = (insn & 0x00000800u) != 0;
                int64_t imm9 = static_cast<int64_t>((insn >> 12) & 0x1FFu);
                if (imm9 & (1LL << 8)) imm9 |= ~((1LL << 9) - 1);
                const uint32_t rn = (insn >> 5) & 0x1Fu;
                const uint32_t rt = insn & 0x1Fu;
                const uint64_t base = (rn == 31u) ? sp : x[rn];
                const uint64_t addr = isPre ? static_cast<uint64_t>(static_cast<int64_t>(base) + imm9) : base;
                const size_t width = size_t{1} << size;
                if (__builtin_expect(addr > memSize || memSize - addr < width, 0)) {
                    goto fallback_step;
                }
                if (opc == 0u) {
                    const uint64_t val = (rt < 31u) ? x[rt] : 0ULL;
                    if (__builtin_expect(addr < 0x1000ULL, 0)) {
                        recordNullWrite(pc, addr, val);
                    } else {
                        std::memcpy(mem + addr, &val, width);
                    }
                } else if (opc == 1u) {
                    uint64_t val = 0ULL;
                    std::memcpy(&val, mem + addr, width);
                    if (rt < 31u) x[rt] = val;
                } else {
                    int64_t sval = 0;
                    if (size == 0u) { int8_t b = 0; std::memcpy(&b, mem + addr, 1); sval = b; }
                    else if (size == 1u) { int16_t h = 0; std::memcpy(&h, mem + addr, 2); sval = h; }
                    else { int32_t w = 0; std::memcpy(&w, mem + addr, 4); sval = w; }
                    if (rt < 31u) {
                        x[rt] = (opc == 2u) ? static_cast<uint64_t>(sval)
                                            : static_cast<uint64_t>(static_cast<uint32_t>(sval));
                    }
                }
                const uint64_t updated = static_cast<uint64_t>(static_cast<int64_t>(base) + imm9);
                if (rn == 31u) sp = updated; else x[rn] = updated;
                pc += 4u;
                execCount++;
                continue;
            }
        }

        // 31. GPR unscaled LDUR / STUR / LDURB / STURB / LDURH / STURH / LDURSB / LDURSH / LDURSW
        if ((insn & 0x3FA00C00u) == 0x38000000u) {
            const uint32_t size = (insn >> 30) & 0x3u;
            const bool isLoad = (insn & 0x00400000u) != 0;
            int64_t imm9 = static_cast<int64_t>((insn >> 12) & 0x1FFu);
            if (imm9 & (1LL << 8)) imm9 |= ~((1LL << 9) - 1);
            const uint32_t rn = (insn >> 5) & 0x1Fu;
            const uint32_t rt = insn & 0x1Fu;
            const uint64_t base = (rn == 31u) ? sp : x[rn];
            const uint64_t addr = static_cast<uint64_t>(static_cast<int64_t>(base) + imm9);
            const size_t width = size_t{1} << size;
            if (__builtin_expect(addr > memSize || memSize - addr < width, 0)) {
                goto fallback_step;
            }
            if (isLoad) {
                uint64_t val = 0ULL;
                std::memcpy(&val, mem + addr, width);
                if (rt < 31u) x[rt] = val;
            } else {
                const uint64_t val = (rt < 31u) ? x[rt] : 0ULL;
                if (__builtin_expect(addr < 0x1000ULL, 0)) {
                    recordNullWrite(pc, addr, val);
                } else {
                    std::memcpy(mem + addr, &val, width);
                }
            }
            pc += 4u;
            execCount++;
            continue;
        }
        if ((insn & 0x3FA00C00u) == 0x38800000u) {
            const uint32_t size = (insn >> 30) & 0x3u;
            const uint32_t opc = (insn >> 22) & 0x3u;
            if (size <= 2u && !(size == 2u && opc == 3u)) {
                int64_t imm9 = static_cast<int64_t>((insn >> 12) & 0x1FFu);
                if (imm9 & (1LL << 8)) imm9 |= ~((1LL << 9) - 1);
                const uint32_t rn = (insn >> 5) & 0x1Fu;
                const uint32_t rt = insn & 0x1Fu;
                const uint64_t base = (rn == 31u) ? sp : x[rn];
                const uint64_t addr = static_cast<uint64_t>(static_cast<int64_t>(base) + imm9);
                const size_t width = size_t{1} << size;
                if (__builtin_expect(addr > memSize || memSize - addr < width, 0)) {
                    goto fallback_step;
                }
                int64_t sval = 0;
                if (size == 0u) { int8_t b = 0; std::memcpy(&b, mem + addr, 1); sval = b; }
                else if (size == 1u) { int16_t h = 0; std::memcpy(&h, mem + addr, 2); sval = h; }
                else { int32_t w = 0; std::memcpy(&w, mem + addr, 4); sval = w; }
                if (rt < 31u) {
                    x[rt] = (opc == 2u) ? static_cast<uint64_t>(sval)
                                        : static_cast<uint64_t>(static_cast<uint32_t>(sval));
                }
                pc += 4u;
                execCount++;
                continue;
            }
        }

        // 32. Unified GPR register-offset load/store (B/H/W/X and signed SB/SH/SW)
        if ((insn & 0x3F200C00u) == 0x38200800u) {
            const uint32_t size = (insn >> 30) & 0x3u;
            const uint32_t opc = (insn >> 22) & 0x3u;
            const uint32_t rm = (insn >> 16) & 0x1Fu;
            const uint32_t option = (insn >> 13) & 0x7u;
            const bool scale = (insn & 0x00001000u) != 0;
            const uint32_t rn = (insn >> 5) & 0x1Fu;
            const uint32_t rt = insn & 0x1Fu;
            if ((option == 2u || option == 3u || option == 6u || option == 7u) &&
                !(size == 3u && opc >= 2u) && !(size == 2u && opc == 3u)) {
                const uint64_t base = (rn == 31u) ? sp : x[rn];
                uint64_t idx = (rm < 31u) ? x[rm] : 0ULL;
                if (option == 2u) idx &= 0xFFFFFFFFULL;
                else if (option == 6u) idx = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(idx & 0xFFFFFFFFULL)));
                const uint32_t shift = scale ? size : 0u;
                const uint64_t addr = base + (idx << shift);
                const size_t width = size_t{1} << size;
                if (__builtin_expect(addr > memSize || memSize - addr < width, 0)) {
                    goto fallback_step;
                }
                if (opc == 0u) {
                    const uint64_t val = (rt < 31u) ? x[rt] : 0ULL;
                    if (__builtin_expect(addr < 0x1000ULL, 0)) {
                        recordNullWrite(pc, addr, val);
                    } else {
                        std::memcpy(mem + addr, &val, width);
                    }
                } else if (opc == 1u) {
                    uint64_t val = 0ULL;
                    std::memcpy(&val, mem + addr, width);
                    if (rt < 31u) x[rt] = val;
                } else {
                    int64_t sval = 0;
                    if (size == 0u) { int8_t b = 0; std::memcpy(&b, mem + addr, 1); sval = b; }
                    else if (size == 1u) { int16_t h = 0; std::memcpy(&h, mem + addr, 2); sval = h; }
                    else { int32_t w = 0; std::memcpy(&w, mem + addr, 4); sval = w; }
                    if (rt < 31u) {
                        x[rt] = (opc == 2u) ? static_cast<uint64_t>(sval)
                                            : static_cast<uint64_t>(static_cast<uint32_t>(sval));
                    }
                }
                pc += 4u;
                execCount++;
                continue;
            }
        }

        // 33. ADD / SUB / ADDS / SUBS (extended register, including SP)
        if ((insn & 0x1FE00000u) == 0x0B200000u) {
            const bool sf = (insn & 0x80000000u) != 0;
            const bool isSub = (insn & 0x40000000u) != 0;
            const bool setFlags = (insn & 0x20000000u) != 0;
            const uint32_t rm = (insn >> 16) & 0x1Fu;
            const uint32_t option = (insn >> 13) & 0x7u;
            const uint32_t imm3 = (insn >> 10) & 0x7u;
            const uint32_t rn = (insn >> 5) & 0x1Fu;
            const uint32_t rd = insn & 0x1Fu;
            if (imm3 <= 4u) {
                uint64_t lhs = (rn == 31u) ? sp : x[rn];
                uint64_t rhs = (rm < 31u) ? x[rm] : 0ULL;
                switch (option) {
                    case 0u: rhs = rhs & 0xFFULL; break;
                    case 1u: rhs = rhs & 0xFFFFULL; break;
                    case 2u: rhs = rhs & 0xFFFFFFFFULL; break;
                    case 3u: break;
                    case 4u: rhs = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int8_t>(rhs))); break;
                    case 5u: rhs = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int16_t>(rhs))); break;
                    case 6u: rhs = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(rhs))); break;
                    case 7u: break;
                    default: break;
                }
                rhs <<= imm3;
                if (!sf) { lhs &= 0xFFFFFFFFULL; rhs &= 0xFFFFFFFFULL; }
                uint64_t res = isSub ? (lhs - rhs) : (lhs + rhs);
                if (!sf) res &= 0xFFFFFFFFULL;
                if (setFlags) {
                    setAddSubFlags(pstate, sf, isSub, lhs, rhs, res);
                    if (rd < 31u) x[rd] = res;
                } else {
                    if (rd == 31u) sp = res; else x[rd] = res;
                }
                pc += 4u;
                execCount++;
                continue;
            }
        }

        // 34. LDRSW (unsigned immediate, sign-extending 32->64)
        if ((insn & 0xFFC00000u) == 0xB9800000u) {
            const uint64_t off = static_cast<uint64_t>((insn >> 10) & 0xFFFu) << 2;
            const uint32_t rn = (insn >> 5) & 0x1Fu;
            const uint32_t rt = insn & 0x1Fu;
            const uint64_t base = (rn == 31u) ? sp : x[rn];
            const uint64_t addr = base + off;
            if (__builtin_expect(addr > memSize || memSize - addr < 4u, 0)) {
                goto fallback_step;
            }
            int32_t sval = 0;
            std::memcpy(&sval, mem + addr, 4);
            if (rt < 31u) x[rt] = static_cast<uint64_t>(static_cast<int64_t>(sval));
            pc += 4u;
            execCount++;
            continue;
        }

        // 35. FMOV (GPR <-> FP: Wd/Sn, Sd/Wn, Xd/Dn, Dd/Xn)
        if ((insn & 0x7FBEFC00u) == 0x1E260000u) {
            const bool sf = (insn & 0x80000000u) != 0;
            const bool isD = (insn & 0x00400000u) != 0;
            if (sf == isD) {
                const bool toFp = (insn & 0x00010000u) != 0;
                const uint32_t rn = (insn >> 5) & 0x1Fu;
                const uint32_t rd = insn & 0x1Fu;
                if (toFp) {
                    const uint64_t val = (rn < 31u) ? x[rn] : 0ULL;
                    v[rd].lo = sf ? val : (val & 0xFFFFFFFFULL);
                    v[rd].hi = 0ULL;
                } else {
                    const uint64_t val = sf ? v[rn].lo : (v[rn].lo & 0xFFFFFFFFULL);
                    if (rd < 31u) x[rd] = val;
                }
                pc += 4u;
                execCount++;
                neonFastOps_++;
                continue;
            }
        }

        // 36. LSLV / LSRV / ASRV / RORV
        if ((insn & 0x7FE0F000u) == 0x1AC02000u) {
            const bool sf = (insn & 0x80000000u) != 0;
            const uint32_t op2 = (insn >> 10) & 0x3u;
            const uint32_t rm = (insn >> 16) & 0x1Fu;
            const uint32_t rn = (insn >> 5) & 0x1Fu;
            const uint32_t rd = insn & 0x1Fu;
            const uint32_t maxBits = sf ? 64u : 32u;
            const uint32_t sh = static_cast<uint32_t>(((rm < 31u) ? x[rm] : 0ULL) % maxBits);
            uint64_t lhs = (rn < 31u) ? x[rn] : 0ULL;
            if (!sf) lhs &= 0xFFFFFFFFULL;
            uint64_t res = lhs;
            if (op2 == 0u) res = lhs << sh;
            else if (op2 == 1u) res = lhs >> sh;
            else if (op2 == 2u) {
                res = sf ? static_cast<uint64_t>(static_cast<int64_t>(lhs) >> sh)
                         : static_cast<uint64_t>(static_cast<uint32_t>(static_cast<int32_t>(lhs) >> sh));
            } else if (sh != 0u) {
                res = (lhs >> sh) | (lhs << (maxBits - sh));
            }
            if (!sf) res &= 0xFFFFFFFFULL;
            if (rd < 31u) x[rd] = res;
            pc += 4u;
            execCount++;
            continue;
        }

        // 37. HINT / BTI / PAC / NOP (0xD5032000..0xD5032FFF)
        if ((insn & 0xFFFFF000u) == 0xD5032000u) {
            pc += 4u;
            execCount++;
            continue;
        }

        // 38. BLR Xn / BR Xn (mapped targets only; unresolved targets fall through to trap cleanly)
        if ((insn & 0xFFFFFC1Fu) == 0xD63F0000u) {
            const uint32_t rn = (insn >> 5) & 0x1Fu;
            const uint64_t target = (rn < 31u) ? x[rn] : 0ULL;
            if (__builtin_expect(target != 0ULL && target <= memSize && memSize - target >= 4u, 1)) {
                x[30] = pc + 4u;
                pc = target;
                execCount++;
                continue;
            }
        }
        if ((insn & 0xFFFFFC1Fu) == 0xD61F0000u) {
            const uint32_t rn = (insn >> 5) & 0x1Fu;
            const uint64_t target = (rn < 31u) ? x[rn] : 0ULL;
            if (__builtin_expect(target != 0ULL && target <= memSize && memSize - target >= 4u, 1)) {
                pc = target;
                execCount++;
                continue;
            }
        }

        // 39. CCMP / CCMN (register & immediate)
        if ((insn & 0x3FE00410u) == 0x3A400000u) {
            const bool sf = (insn & 0x80000000u) != 0;
            const bool isSub = (insn & 0x40000000u) != 0;
            const bool isImm = (insn & 0x00000800u) != 0;
            const uint32_t cond = (insn >> 12) & 0xFu;
            const uint32_t rn = (insn >> 5) & 0x1Fu;
            const uint32_t nzcv = insn & 0xFu;
            if (evalCond(pstate, cond)) {
                uint64_t lhs = (rn < 31u) ? x[rn] : 0ULL;
                const uint32_t rmOrImm = (insn >> 16) & 0x1Fu;
                uint64_t rhs = isImm ? static_cast<uint64_t>(rmOrImm) : ((rmOrImm < 31u) ? x[rmOrImm] : 0ULL);
                if (!sf) { lhs &= 0xFFFFFFFFULL; rhs &= 0xFFFFFFFFULL; }
                uint64_t res = isSub ? (lhs - rhs) : (lhs + rhs);
                if (!sf) res &= 0xFFFFFFFFULL;
                setAddSubFlags(pstate, sf, isSub, lhs, rhs, res);
            } else {
                pstate = (pstate & ~0xF0000000ULL) | (static_cast<uint64_t>(nzcv) << 28);
            }
            pc += 4u;
            execCount++;
            continue;
        }

        // 40. MOVI Vd.{8B,16B}, #imm8 (cmode=0xE, op=0)
        if ((insn & 0xBFF8FC00u) == 0x0F00E400u) {
            const bool isQ = (insn & 0x40000000u) != 0;
            const uint32_t imm8 = (((insn >> 16) & 0x7u) << 5) | ((insn >> 5) & 0x1Fu);
            const uint32_t rd = insn & 0x1Fu;
            const uint64_t byteSplat = static_cast<uint64_t>(imm8 & 0xFFu) * 0x0101010101010101ULL;
            v[rd].lo = byteSplat;
            v[rd].hi = isQ ? byteSplat : 0ULL;
            pc += 4u;
            execCount++;
            neonFastOps_++;
            continue;
        }

        // 41. CLZ (32/64-bit, 0x5AC01000 / 0xDAC01000)
        if ((insn & 0x7FFFFC00u) == 0x5AC01000u) {
            const bool sf = (insn & 0x80000000u) != 0;
            const uint32_t rn = (insn >> 5) & 0x1Fu;
            const uint32_t rd = insn & 0x1Fu;
            const uint64_t val = (rn < 31u) ? x[rn] : 0ULL;
            const uint64_t res = sf
                ? (val == 0ULL ? 64ULL : static_cast<uint64_t>(__builtin_clzll(val)))
                : ((val & 0xFFFFFFFFULL) == 0ULL ? 32ULL : static_cast<uint64_t>(__builtin_clz(static_cast<uint32_t>(val))));
            if (rd < 31u) x[rd] = res;
            pc += 4u;
            execCount++;
            continue;
        }

        // 42. LDRSB / LDRSH (unsigned immediate, sign-extending to 32/64-bit)
        if ((insn & 0xFF800000u) == 0x39800000u || (insn & 0xFF800000u) == 0x79800000u) {
            const bool isHalf = (insn & 0x40000000u) != 0;
            const bool to64 = (insn & 0x00400000u) == 0;
            const uint64_t off = static_cast<uint64_t>((insn >> 10) & 0xFFFu) << (isHalf ? 1 : 0);
            const uint32_t rn = (insn >> 5) & 0x1Fu;
            const uint32_t rt = insn & 0x1Fu;
            const uint64_t base = (rn == 31u) ? sp : x[rn];
            const uint64_t addr = base + off;
            const size_t width = isHalf ? 2u : 1u;
            if (__builtin_expect(addr > memSize || memSize - addr < width, 0)) {
                goto fallback_step;
            }
            int64_t sval = 0;
            if (isHalf) {
                int16_t hv = 0;
                std::memcpy(&hv, mem + addr, 2);
                sval = hv;
            } else {
                int8_t bv = 0;
                std::memcpy(&bv, mem + addr, 1);
                sval = bv;
            }
            if (rt < 31u) {
                x[rt] = to64 ? static_cast<uint64_t>(sval) : static_cast<uint64_t>(static_cast<uint32_t>(sval));
            }
            pc += 4u;
            execCount++;
            continue;
        }

        // 43. BFM (32/64-bit BFI / BFXIL: 0x33000000 / 0xB3400000)
        if ((insn & 0xFFC00000u) == 0x33000000u || (insn & 0xFFC00000u) == 0xB3400000u) {
            const bool sf = (insn & 0x80000000u) != 0;
            const uint32_t immr = (insn >> 16) & 0x3Fu;
            const uint32_t imms = (insn >> 10) & 0x3Fu;
            const uint32_t rn = (insn >> 5) & 0x1Fu;
            const uint32_t rd = insn & 0x1Fu;
            const uint32_t maxBits = sf ? 64u : 32u;
            if (immr < maxBits && imms < maxBits) {
                uint64_t src = (rn < 31u) ? x[rn] : 0ULL;
                uint64_t dst = (rd < 31u) ? x[rd] : 0ULL;
                if (!sf) { src &= 0xFFFFFFFFULL; dst &= 0xFFFFFFFFULL; }
                const uint64_t regMask = sf ? ~0ULL : 0xFFFFFFFFULL;
                uint64_t res = dst;
                if (imms >= immr) {
                    const uint32_t width = imms - immr + 1u;
                    const uint64_t wmask = (width == 64u) ? ~0ULL : ((1ULL << width) - 1ULL);
                    res = (dst & ~wmask) | ((src >> immr) & wmask);
                } else {
                    const uint32_t lshift = maxBits - immr;
                    const uint32_t width = imms + 1u;
                    const uint64_t wmask = (width == 64u) ? ~0ULL : ((1ULL << width) - 1ULL);
                    const uint64_t dmask = (lshift < 64u) ? (wmask << lshift) : 0ULL;
                    res = (dst & ~dmask) | ((src & wmask) << lshift);
                }
                if (rd < 31u) x[rd] = res & regMask;
                pc += 4u;
                execCount++;
                continue;
            }
        }

        // 44. RBIT (32/64-bit, 0x5AC00000 / 0xDAC00000)
        if ((insn & 0x7FFFFC00u) == 0x5AC00000u) {
            const bool sf = (insn & 0x80000000u) != 0;
            const uint32_t rn = (insn >> 5) & 0x1Fu;
            const uint32_t rd = insn & 0x1Fu;
            uint64_t v = (rn < 31u) ? x[rn] : 0ULL;
            if (sf) {
                v = ((v >> 1) & 0x5555555555555555ULL) | ((v & 0x5555555555555555ULL) << 1);
                v = ((v >> 2) & 0x3333333333333333ULL) | ((v & 0x3333333333333333ULL) << 2);
                v = ((v >> 4) & 0x0F0F0F0F0F0F0F0FULL) | ((v & 0x0F0F0F0F0F0F0F0FULL) << 4);
                v = __builtin_bswap64(v);
            } else {
                uint32_t w = static_cast<uint32_t>(v);
                w = ((w >> 1) & 0x55555555u) | ((w & 0x55555555u) << 1);
                w = ((w >> 2) & 0x33333333u) | ((w & 0x33333333u) << 2);
                w = ((w >> 4) & 0x0F0F0F0Fu) | ((w & 0x0F0F0F0Fu) << 4);
                v = static_cast<uint64_t>(__builtin_bswap32(w));
            }
            if (rd < 31u) x[rd] = v;
            pc += 4u;
            execCount++;
            continue;
        }

        // 45. REV16 / REV32 / REV64 (32/64-bit, 0x5AC00400..0xDAC00C00)
        if ((insn & 0x7FFFF000u) == 0x5AC00000u) {
            const uint32_t opc = (insn >> 10) & 0x3u;
            if (opc != 0u) {
                const bool sf = (insn & 0x80000000u) != 0;
                const uint32_t rn = (insn >> 5) & 0x1Fu;
                const uint32_t rd = insn & 0x1Fu;
                uint64_t val = (rn < 31u) ? x[rn] : 0ULL;
                uint64_t res = 0ULL;
                if (opc == 1u) { // REV16
                    if (sf) {
                        res = ((val >> 8) & 0x00FF00FF00FF00FFULL) |
                              ((val & 0x00FF00FF00FF00FFULL) << 8);
                    } else {
                        const uint32_t w = static_cast<uint32_t>(val);
                        res = static_cast<uint64_t>(((w >> 8) & 0x00FF00FFu) | ((w & 0x00FF00FFu) << 8));
                    }
                } else if (opc == 2u) { // REV32
                    if (sf) {
                        const uint32_t lo = __builtin_bswap32(static_cast<uint32_t>(val));
                        const uint32_t hi = __builtin_bswap32(static_cast<uint32_t>(val >> 32));
                        res = static_cast<uint64_t>(lo) | (static_cast<uint64_t>(hi) << 32);
                    } else {
                        res = static_cast<uint64_t>(__builtin_bswap32(static_cast<uint32_t>(val)));
                    }
                } else { // REV (64-bit) / REV (32-bit)
                    res = sf ? __builtin_bswap64(val)
                             : static_cast<uint64_t>(__builtin_bswap32(static_cast<uint32_t>(val)));
                }
                if (rd < 31u) x[rd] = res;
                pc += 4u;
                execCount++;
                continue;
            }
        }

        // 46. LDARB / LDARH / LDAR / STLRB / STLRH / STLR (acquire/release scalar memory ops)
        if ((insn & 0x3FFFFC00u) == 0x08DFFC00u || (insn & 0x3FFFFC00u) == 0x089FFC00u) {
            const uint32_t sz = (insn >> 30) & 0x3u;
            const bool isLoad = (insn & 0x00400000u) != 0;
            const size_t width = size_t{1} << sz;
            const uint32_t rn = (insn >> 5) & 0x1Fu;
            const uint32_t rt = insn & 0x1Fu;
            const uint64_t addr = (rn == 31u) ? sp : x[rn];
            if (addr <= memSize && memSize - addr >= width && (isLoad || addr >= 0x1000ULL)) {
                if (isLoad) {
                    uint64_t val = 0ULL;
                    std::memcpy(&val, mem + addr, width);
                    if (rt < 31u) x[rt] = val;
                } else {
                    const uint64_t val = (rt < 31u) ? x[rt] : 0ULL;
                    std::memcpy(mem + addr, &val, width);
                }
                pc += 4u;
                execCount++;
                continue;
            }
        }

        // 47. FMUL / FDIV / FADD / FSUB / FMAX / FMIN / FMAXNM / FMINNM scalar (S/D, matching fallback IEEE-754 path verbatim)
        if ((insn & 0xFFA00C00u) == 0x1E200800u && ((insn >> 12) & 0xFu) <= 7u) {
            const bool isD = (insn & 0x00400000u) != 0;
            const uint32_t op = (insn >> 12) & 0x7u;
            const uint32_t rm = (insn >> 16) & 0x1Fu;
            const uint32_t rn = (insn >> 5) & 0x1Fu;
            const uint32_t rd = insn & 0x1Fu;
            auto computeFp = [op](double a, double b) -> double {
                switch (op) {
                    case 0u: return a * b;
                    case 1u: return a / b;
                    case 2u: return a + b;
                    case 3u: return a - b;
                    case 4u: return (std::isnan(a) || std::isnan(b)) ? std::numeric_limits<double>::quiet_NaN() : (a > b ? a : b);
                    case 5u: return (std::isnan(a) || std::isnan(b)) ? std::numeric_limits<double>::quiet_NaN() : (a < b ? a : b);
                    case 6u: return std::fmax(a, b);
                    case 7u: return std::fmin(a, b);
                    default: return 0.0;
                }
            };
            if (isD) {
                double a = 0.0, b = 0.0;
                std::memcpy(&a, &v[rn].lo, 8);
                std::memcpy(&b, &v[rm].lo, 8);
                const double r = computeFp(a, b);
                v[rd].hi = 0ULL;
                std::memcpy(&v[rd].lo, &r, 8);
            } else {
                float a = 0.0f, b = 0.0f;
                const uint32_t al = static_cast<uint32_t>(v[rn].lo);
                const uint32_t bl = static_cast<uint32_t>(v[rm].lo);
                std::memcpy(&a, &al, 4);
                std::memcpy(&b, &bl, 4);
                const float r = static_cast<float>(computeFp(static_cast<double>(a), static_cast<double>(b)));
                uint32_t rl = 0u;
                std::memcpy(&rl, &r, 4);
                v[rd].hi = 0ULL;
                v[rd].lo = rl;
            }
            pc += 4u;
            execCount++;
            continue;
        }

        // 48. SDIV / UDIV (32/64-bit, matching fallback verbatim including div-by-zero -> 0 and MIN/-1 -> MIN)
        if ((insn & 0x7FE0F800u) == 0x1AC00800u) {
            const bool sf = (insn & 0x80000000u) != 0;
            const bool isSigned = (insn & 0x00000400u) != 0;
            const uint32_t rm = (insn >> 16) & 0x1Fu;
            const uint32_t rn = (insn >> 5) & 0x1Fu;
            const uint32_t rd = insn & 0x1Fu;
            const uint64_t lhs = (rn < 31u) ? x[rn] : 0ULL;
            const uint64_t rhs = (rm < 31u) ? x[rm] : 0ULL;
            uint64_t res = 0ULL;
            if (sf) {
                if (rhs != 0ULL) {
                    if (isSigned) {
                        const int64_t sl = static_cast<int64_t>(lhs);
                        const int64_t sr = static_cast<int64_t>(rhs);
                        res = (sl == INT64_MIN && sr == -1) ? static_cast<uint64_t>(INT64_MIN)
                                                            : static_cast<uint64_t>(sl / sr);
                    } else {
                        res = lhs / rhs;
                    }
                }
            } else {
                const uint32_t wl = static_cast<uint32_t>(lhs);
                const uint32_t wr = static_cast<uint32_t>(rhs);
                if (wr != 0u) {
                    if (isSigned) {
                        const int32_t sl = static_cast<int32_t>(wl);
                        const int32_t sr = static_cast<int32_t>(wr);
                        res = static_cast<uint32_t>((sl == INT32_MIN && sr == -1) ? INT32_MIN : (sl / sr));
                    } else {
                        res = wl / wr;
                    }
                }
            }
            if (rd < 31u) x[rd] = res;
            pc += 4u;
            execCount++;
            continue;
        }

        // 49. SMADDL / UMADDL / SMSUBL / UMSUBL (32x32->64, matching fallback verbatim)
        if ((insn & 0xFF200000u) == 0x9B200000u) {
            const bool isUnsigned = (insn & 0x00800000u) != 0;
            const bool isSub = (insn & 0x00008000u) != 0;
            const uint32_t rm = (insn >> 16) & 0x1Fu;
            const uint32_t ra = (insn >> 10) & 0x1Fu;
            const uint32_t rn = (insn >> 5) & 0x1Fu;
            const uint32_t rd = insn & 0x1Fu;
            const uint64_t va = (ra < 31u) ? x[ra] : 0ULL;
            const uint64_t vn = (rn < 31u) ? x[rn] : 0ULL;
            const uint64_t vm = (rm < 31u) ? x[rm] : 0ULL;
            const uint64_t prod = isUnsigned
                ? (static_cast<uint64_t>(static_cast<uint32_t>(vn)) * static_cast<uint64_t>(static_cast<uint32_t>(vm)))
                : static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(vn)) * static_cast<int64_t>(static_cast<int32_t>(vm)));
            if (rd < 31u) x[rd] = isSub ? (va - prod) : (va + prod);
            pc += 4u;
            execCount++;
            continue;
        }

        // 50. SCVTF / UCVTF (scalar GPR -> S/D, matching fallback verbatim)
        if ((insn & 0x7FBEFC00u) == 0x1E220000u) {
            const bool sf = (insn & 0x80000000u) != 0;
            const bool isD = (insn & 0x00400000u) != 0;
            const bool isUnsigned = (insn & 0x00010000u) != 0;
            const uint32_t rn = (insn >> 5) & 0x1Fu;
            const uint32_t rd = insn & 0x1Fu;
            const uint64_t raw = (rn < 31u) ? x[rn] : 0ULL;
            double val = 0.0;
            if (sf) {
                val = isUnsigned ? static_cast<double>(raw) : static_cast<double>(static_cast<int64_t>(raw));
            } else {
                val = isUnsigned ? static_cast<double>(static_cast<uint32_t>(raw)) : static_cast<double>(static_cast<int32_t>(raw));
            }
            v[rd].hi = 0ULL;
            if (isD) {
                std::memcpy(&v[rd].lo, &val, 8);
            } else {
                const float fv = static_cast<float>(val);
                uint32_t fl = 0u;
                std::memcpy(&fl, &fv, 4);
                v[rd].lo = fl;
            }
            pc += 4u;
            execCount++;
            continue;
        }

        // 51. NEON Across-Lanes Reductions: SADDLV, UADDLV, ADDV, SMAXV, UMAXV, SMINV, UMINV (hot 0x4e71b802 = 747K hits)
        if ((insn & 0x9F3FFC00u) == 0x0E303800u || (insn & 0x9F3FFC00u) == 0x0E30A800u ||
            (insn & 0x9F3FFC00u) == 0x0E31A800u || (insn & 0x9F3FFC00u) == 0x0E31B800u) {
            const bool isQ = (insn & 0x40000000u) != 0;
            const bool isU = (insn & 0x20000000u) != 0;
            const uint32_t size = (insn >> 22) & 0x3u;
            const uint32_t opc = (insn >> 12) & 0x1Fu;
            const uint32_t rn = (insn >> 5) & 0x1Fu;
            const uint32_t rd = insn & 0x1Fu;
            const bool validLayout = (size == 0u || size == 1u || (size == 2u && isQ));
            if (validLayout && !(opc == 0x1Bu && isU)) {
                const size_t eb = size_t{1} << size;
                const size_t totalBytes = isQ ? 16u : 8u;
                uint8_t src[16]{};
                std::memcpy(src, &v[rn].lo, 8);
                std::memcpy(src + 8, &v[rn].hi, 8);
                uint64_t outLo = 0ULL;
                if (opc == 0x03u || opc == 0x1Bu) {
                    if (isU && opc == 0x03u) {
                        uint64_t sum = 0ULL;
                        for (size_t off = 0u; off < totalBytes; off += eb) {
                            uint64_t u = 0ULL;
                            std::memcpy(&u, src + off, eb);
                            sum += u;
                        }
                        std::memcpy(&outLo, &sum, eb * 2u);
                    } else {
                        int64_t ssum = 0;
                        uint64_t usum = 0ULL;
                        for (size_t off = 0u; off < totalBytes; off += eb) {
                            if (eb == 1u) { int8_t t = 0; std::memcpy(&t, src + off, 1); ssum += t; usum += static_cast<uint8_t>(t); }
                            else if (eb == 2u) { int16_t t = 0; std::memcpy(&t, src + off, 2); ssum += t; usum += static_cast<uint16_t>(t); }
                            else { int32_t t = 0; std::memcpy(&t, src + off, 4); ssum += t; usum += static_cast<uint32_t>(t); }
                        }
                        if (opc == 0x03u) {
                            const uint64_t w = static_cast<uint64_t>(ssum);
                            std::memcpy(&outLo, &w, eb * 2u);
                        } else {
                            std::memcpy(&outLo, &usum, eb);
                        }
                    }
                } else {
                    const bool isMin = (opc == 0x1Au);
                    if (isU) {
                        uint64_t best = 0ULL;
                        for (size_t off = 0u; off < totalBytes; off += eb) {
                            uint64_t u = 0ULL;
                            std::memcpy(&u, src + off, eb);
                            if (off == 0u || (isMin ? (u < best) : (u > best))) best = u;
                        }
                        std::memcpy(&outLo, &best, eb);
                    } else {
                        int64_t best = 0;
                        for (size_t off = 0u; off < totalBytes; off += eb) {
                            int64_t s = 0;
                            if (eb == 1u) { int8_t t = 0; std::memcpy(&t, src + off, 1); s = t; }
                            else if (eb == 2u) { int16_t t = 0; std::memcpy(&t, src + off, 2); s = t; }
                            else { int32_t t = 0; std::memcpy(&t, src + off, 4); s = t; }
                            if (off == 0u || (isMin ? (s < best) : (s > best))) best = s;
                        }
                        const uint64_t bu = static_cast<uint64_t>(best);
                        std::memcpy(&outLo, &bu, eb);
                    }
                }
                v[rd].lo = outLo;
                v[rd].hi = 0ULL;
                neonFastOps_++;
                pc += 4u;
                execCount++;
                continue;
            }
        }

        // 52. FCVT (scalar S <-> D, matching fallback verbatim; hot 0x1e624108)
        if ((insn & 0xFFFFFC00u) == 0x1E22C000u || (insn & 0xFFFFFC00u) == 0x1E624000u) {
            const bool sToD = (insn & 0x00400000u) == 0;
            const uint32_t rn = (insn >> 5) & 0x1Fu;
            const uint32_t rd = insn & 0x1Fu;
            v[rd].hi = 0ULL;
            if (sToD) {
                float fv = 0.0f;
                const uint32_t fl = static_cast<uint32_t>(v[rn].lo);
                std::memcpy(&fv, &fl, 4);
                const double dv = static_cast<double>(fv);
                std::memcpy(&v[rd].lo, &dv, 8);
            } else {
                double dv = 0.0;
                std::memcpy(&dv, &v[rn].lo, 8);
                const float fv = static_cast<float>(dv);
                uint32_t fl = 0u;
                std::memcpy(&fl, &fv, 4);
                v[rd].lo = fl;
            }
            pc += 4u;
            execCount++;
            continue;
        }

        // 53. SIMD/FP register-offset load/store (B/H/S/D/Q; hot 0xfc686a80 LDR D0,[X20,X8])
        if ((insn & 0x3F200C00u) == 0x3C200800u) {
            const uint32_t size = (insn >> 30) & 0x3u;
            const uint32_t opc = (insn >> 22) & 0x3u;
            const uint32_t rm = (insn >> 16) & 0x1Fu;
            const uint32_t option = (insn >> 13) & 0x7u;
            const bool scale = (insn & 0x00001000u) != 0;
            const uint32_t rn = (insn >> 5) & 0x1Fu;
            const uint32_t rt = insn & 0x1Fu;
            if ((size == 0u || (opc & 2u) == 0u) && (option == 2u || option == 3u || option == 6u || option == 7u)) {
                const bool isQ = (size == 0u) && ((opc & 2u) != 0u);
                const bool isLoad = (opc & 1u) != 0u;
                const size_t width = isQ ? 16u : (size_t{1} << size);
                const uint32_t shift = scale ? (isQ ? 4u : size) : 0u;
                const uint64_t base = (rn == 31u) ? sp : x[rn];
                uint64_t idx = (rm < 31u) ? x[rm] : 0ULL;
                if (option == 2u) idx &= 0xFFFFFFFFULL;
                else if (option == 6u) idx = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(idx & 0xFFFFFFFFULL)));
                const uint64_t addr = base + (idx << shift);
                if (addr <= memSize && memSize - addr >= width && (isLoad || addr >= 0x1000ULL)) {
                    if (isLoad) {
                        v[rt] = {};
                        std::memcpy(&v[rt], mem + addr, width);
                    } else {
                        std::memcpy(mem + addr, &v[rt], width);
                    }
                    pc += 4u;
                    execCount++;
                    continue;
                }
            }
        }

        // 54. LD1R..LD4R replicate (scale==3, no-offset & post-index; hot 0x4d40c0a0 LD1R {V0.16B},[X5])
        if ((insn & 0xBF9F0000u) == 0x0D000000u || (insn & 0xBF800000u) == 0x0D800000u) {
            const uint32_t opcode = (insn >> 13) & 0x7u;
            const bool isLoad = (insn & 0x00400000u) != 0;
            const uint32_t S = (insn >> 12) & 0x1u;
            if ((opcode >> 1) == 3u && isLoad && S == 0u) {
                const bool isPost = (insn & 0x00800000u) != 0;
                const bool q = (insn & 0x40000000u) != 0;
                const uint32_t R = (insn >> 21) & 0x1u;
                const uint32_t rm = (insn >> 16) & 0x1Fu;
                const uint32_t size = (insn >> 10) & 0x3u;
                const uint32_t rn = (insn >> 5) & 0x1Fu;
                const uint32_t rt = insn & 0x1Fu;
                const uint32_t selem = (((opcode & 1u) << 1) | R) + 1u;
                const size_t esize = size_t{1} << size;
                const size_t totalBytes = static_cast<size_t>(selem) * esize;
                const uint64_t addr = (rn == 31u) ? sp : x[rn];
                if (addr <= memSize && memSize - addr >= totalBytes) {
                    const size_t datasize = q ? 16u : 8u;
                    const uint32_t elems = static_cast<uint32_t>(datasize / esize);
                    for (uint32_t s = 0; s < selem; ++s) {
                        const uint32_t reg = (rt + s) & 31u;
                        uint8_t buf[16]{};
                        for (uint32_t e = 0; e < elems; ++e) {
                            std::memcpy(buf + static_cast<size_t>(e) * esize, mem + addr + static_cast<size_t>(s) * esize, esize);
                        }
                        std::memcpy(&v[reg].lo, buf, 8);
                        if (q) std::memcpy(&v[reg].hi, buf + 8, 8);
                        else v[reg].hi = 0ULL;
                    }
                    if (isPost) {
                        const uint64_t inc = (rm == 31u) ? static_cast<uint64_t>(totalBytes) : x[rm];
                        const uint64_t nextAddr = addr + inc;
                        if (rn == 31u) sp = nextAddr; else x[rn] = nextAddr;
                    }
                    neonFastOps_++;
                    pc += 4u;
                    execCount++;
                    continue;
                }
            }
        }

        // 55. NEON Scalar Two-Register Misc (SCVTF/UCVTF/FCVT*S/*U/ABS/NEG/CM*#0/FCM*#0; hot 0x5e21d800 SCVTF)
        if ((insn & 0xDF3E0C00u) == 0x5E200800u) {
            const bool isU = (insn & 0x20000000u) != 0;
            const bool bit23 = (insn & 0x00800000u) != 0;
            const bool sz = (insn & 0x00400000u) != 0;
            const uint32_t opc = (insn >> 12) & 0x1Fu;
            const uint32_t rn = (insn >> 5) & 0x1Fu;
            const uint32_t rd = insn & 0x1Fu;
            bool handled = false;
            uint64_t outLo = 0ULL;
            if (!bit23 && opc == 0x1Du) { // SCVTF / UCVTF scalar (S or D)
                if (!sz) {
                    float res = 0.0f;
                    if (isU) {
                        const uint32_t uv = static_cast<uint32_t>(v[rn].lo);
                        res = static_cast<float>(uv);
                    } else {
                        int32_t sv = 0;
                        const uint32_t raw = static_cast<uint32_t>(v[rn].lo);
                        std::memcpy(&sv, &raw, 4);
                        res = static_cast<float>(sv);
                    }
                    uint32_t bits = 0u;
                    std::memcpy(&bits, &res, 4);
                    outLo = bits;
                } else {
                    double res = 0.0;
                    if (isU) {
                        res = static_cast<double>(v[rn].lo);
                    } else {
                        int64_t sv = 0;
                        std::memcpy(&sv, &v[rn].lo, 8);
                        res = static_cast<double>(sv);
                    }
                    std::memcpy(&outLo, &res, 8);
                }
                handled = true;
            } else if (bit23 && (opc == 0x1Au || opc == 0x1Bu || opc == 0x1Cu)) { // FCVT{N,M,P,A,Z}{S,U}
                if (!sz) {
                    float fv = 0.0f;
                    const uint32_t raw = static_cast<uint32_t>(v[rn].lo);
                    std::memcpy(&fv, &raw, 4);
                    double dv = fv;
                    if (opc == 0x1Au) dv = isU ? std::ceil(dv) : std::rint(dv);
                    else if (opc == 0x1Bu) dv = std::trunc(dv);
                    else dv = std::round(dv);
                    if (isU) {
                        const uint32_t u = (dv <= 0.0 || std::isnan(dv)) ? 0u :
                            (dv >= 4294967295.0 ? 0xFFFFFFFFu : static_cast<uint32_t>(dv));
                        outLo = u;
                    } else {
                        const int32_t s = std::isnan(dv) ? 0 :
                            (dv >= 2147483647.0 ? INT32_MAX :
                            (dv <= -2147483648.0 ? INT32_MIN : static_cast<int32_t>(dv)));
                        uint32_t u = 0u;
                        std::memcpy(&u, &s, 4);
                        outLo = u;
                    }
                } else {
                    double dv = 0.0;
                    std::memcpy(&dv, &v[rn].lo, 8);
                    if (opc == 0x1Au) dv = isU ? std::ceil(dv) : std::rint(dv);
                    else if (opc == 0x1Bu) dv = std::trunc(dv);
                    else dv = std::round(dv);
                    if (isU) {
                        outLo = (dv <= 0.0 || std::isnan(dv)) ? 0ULL :
                            (dv >= 18446744073709551616.0 ? UINT64_MAX : static_cast<uint64_t>(dv));
                    } else {
                        const int64_t s = std::isnan(dv) ? 0LL :
                            (dv >= 9223372036854775808.0 ? INT64_MAX :
                            (dv <= -9223372036854775808.0 ? INT64_MIN : static_cast<int64_t>(dv)));
                        std::memcpy(&outLo, &s, 8);
                    }
                }
                handled = true;
            } else if (bit23 && sz && opc == 0x0Bu) { // ABS / NEG (scalar 64b D)
                int64_t s = 0;
                std::memcpy(&s, &v[rn].lo, 8);
                const uint64_t us = static_cast<uint64_t>(s);
                const uint64_t neg = 0ULL - us;
                outLo = isU ? neg : (s < 0 ? neg : us);
                handled = true;
            } else if (bit23 && sz && (opc == 0x08u || opc == 0x09u || opc == 0x0Au)) { // CM* #0 (D)
                int64_t s = 0;
                std::memcpy(&s, &v[rn].lo, 8);
                bool hit = false;
                if (opc == 0x08u) hit = isU ? (s < 0) : (s > 0);
                else if (opc == 0x09u) hit = isU ? (s == 0) : (s >= 0);
                else hit = (s <= 0);
                outLo = hit ? ~0ULL : 0ULL;
                handled = true;
            } else if (bit23 && (opc == 0x0Cu || opc == 0x0Du || opc == 0x0Eu)) { // FCM* #0 (S/D)
                double dv = 0.0;
                if (!sz) {
                    float fv = 0.0f;
                    const uint32_t raw = static_cast<uint32_t>(v[rn].lo);
                    std::memcpy(&fv, &raw, 4);
                    dv = fv;
                } else {
                    std::memcpy(&dv, &v[rn].lo, 8);
                }
                bool hit = false;
                if (opc == 0x0Cu) hit = isU ? (dv < 0.0) : (dv > 0.0);
                else if (opc == 0x0Du) hit = isU ? (dv == 0.0) : (dv >= 0.0);
                else hit = (dv <= 0.0);
                outLo = hit ? (sz ? ~0ULL : 0xFFFFFFFFULL) : 0ULL;
                handled = true;
            }
            if (handled) {
                v[rd].lo = outLo;
                v[rd].hi = 0ULL;
                neonFastOps_++;
                pc += 4u;
                execCount++;
                continue;
            }
        }

        // 56. SMULH (signed 64x64 -> high 64 bits; hot 0x9b4b7d4c)
        if ((insn & 0xFFE0FC00u) == 0x9B407C00u) {
            const uint32_t rm = (insn >> 16) & 0x1Fu;
            const uint32_t rn = (insn >> 5) & 0x1Fu;
            const uint32_t rd = insn & 0x1Fu;
            const int64_t vn = static_cast<int64_t>((rn < 31u) ? x[rn] : 0ULL);
            const int64_t vm = static_cast<int64_t>((rm < 31u) ? x[rm] : 0ULL);
            uint64_t hi = 0ULL;
#if defined(__SIZEOF_INT128__)
            const __int128 prod = static_cast<__int128>(vn) * static_cast<__int128>(vm);
            hi = static_cast<uint64_t>(static_cast<unsigned __int128>(prod) >> 64);
#else
            const uint64_t ua = static_cast<uint64_t>(vn);
            const uint64_t ub = static_cast<uint64_t>(vm);
            const uint64_t aLo = ua & 0xFFFFFFFFULL, aHi = ua >> 32;
            const uint64_t bLo = ub & 0xFFFFFFFFULL, bHi = ub >> 32;
            const uint64_t p0 = aLo * bLo;
            const uint64_t p1 = aLo * bHi;
            const uint64_t p2 = aHi * bLo;
            const uint64_t p3 = aHi * bHi;
            const uint64_t mid = (p0 >> 32) + (p1 & 0xFFFFFFFFULL) + (p2 & 0xFFFFFFFFULL);
            uint64_t uhi = p3 + (p1 >> 32) + (p2 >> 32) + (mid >> 32);
            if (vn < 0) uhi -= ub;
            if (vm < 0) uhi -= ua;
            hi = uhi;
#endif
            if (rd < 31u) x[rd] = hi;
            pc += 4u;
            execCount++;
            continue;
        }

        // 57. FMOV scalar register move (S/D; hot 0x1e204008 FMOV S8,S0)
        if ((insn & 0xFFBFFC00u) == 0x1E204000u) {
            const bool isD = (insn & 0x00400000u) != 0;
            const uint32_t rn = (insn >> 5) & 0x1Fu;
            const uint32_t rd = insn & 0x1Fu;
            v[rd].lo = isD ? v[rn].lo : (v[rn].lo & 0xFFFFFFFFULL);
            v[rd].hi = 0ULL;
            pc += 4u;
            execCount++;
            continue;
        }

        // 58. FMOV scalar immediate (S/D; hot 0x1e2e1000 FMOV S0,#imm8)
        if ((insn & 0xFFA01FE0u) == 0x1E201000u) {
            const bool isD = (insn & 0x00400000u) != 0;
            const uint32_t imm8 = (insn >> 13) & 0xFFu;
            const uint32_t rd = insn & 0x1Fu;
            v[rd].lo = isD ? expandVfpImm64(imm8) : static_cast<uint64_t>(expandVfpImm32(imm8));
            v[rd].hi = 0ULL;
            pc += 4u;
            execCount++;
            continue;
        }

        // 59. FCMP scalar S/D with register or #0.0 (hot 0x1e202008 FCMP S0,#0.0)
        if ((insn & 0xFFA0FC17u) == 0x1E202000u) {
            const bool isD = (insn & 0x00400000u) != 0;
            const bool isZero = (insn & 0x00000008u) != 0;
            const uint32_t rm = (insn >> 16) & 0x1Fu;
            const uint32_t rn = (insn >> 5) & 0x1Fu;
            double a = 0.0, b = 0.0;
            if (isD) {
                std::memcpy(&a, &v[rn].lo, 8);
                if (!isZero) std::memcpy(&b, &v[rm].lo, 8);
            } else {
                float fa = 0.0f, fb = 0.0f;
                const uint32_t al = static_cast<uint32_t>(v[rn].lo);
                std::memcpy(&fa, &al, 4);
                a = fa;
                if (!isZero) {
                    const uint32_t bl = static_cast<uint32_t>(v[rm].lo);
                    std::memcpy(&fb, &bl, 4);
                    b = fb;
                }
            }
            uint64_t nzcv = 0ULL;
            if (a != a || b != b) nzcv = 0x30000000ULL;
            else if (a == b) nzcv = 0x60000000ULL;
            else if (a < b) nzcv = 0x80000000ULL;
            else nzcv = 0x20000000ULL;
            pstate = (pstate & ~0xF0000000ULL) | nzcv;
            pc += 4u;
            execCount++;
            continue;
        }

        // 60. FCVT{N,P,M,Z,A}{S,U} scalar S/D -> GPR (hot 0x1e200148 FCVTNS W8,S10)
        if ((insn & 0x7FA0FC00u) == 0x1E200000u) {
            const uint32_t rmode = (insn >> 19) & 0x3u;
            const uint32_t opc = (insn >> 16) & 0x7u;
            const bool isIntConv = (opc == 0u || opc == 1u) || (rmode == 0u && (opc == 4u || opc == 5u));
            if (isIntConv) {
                const bool sf = (insn & 0x80000000u) != 0;
                const bool isD = (insn & 0x00400000u) != 0;
                const bool isUnsigned = (opc & 1u) != 0;
                const uint32_t rn = (insn >> 5) & 0x1Fu;
                const uint32_t rd = insn & 0x1Fu;
                double val = 0.0;
                if (isD) {
                    std::memcpy(&val, &v[rn].lo, 8);
                } else {
                    float fv = 0.0f;
                    const uint32_t fl = static_cast<uint32_t>(v[rn].lo);
                    std::memcpy(&fv, &fl, 4);
                    val = fv;
                }
                if (opc >= 4u) val = std::round(val);
                else if (rmode == 0u) val = std::rint(val);
                else if (rmode == 1u) val = std::ceil(val);
                else if (rmode == 2u) val = std::floor(val);
                else val = std::trunc(val);
                uint64_t out = 0ULL;
                if (val == val) {
                    if (isUnsigned) {
                        if (val <= 0.0) out = 0ULL;
                        else if (sf) out = (val >= 18446744073709551616.0) ? UINT64_MAX : static_cast<uint64_t>(val);
                        else out = (val >= 4294967295.0) ? 0xFFFFFFFFULL : static_cast<uint64_t>(static_cast<uint32_t>(val));
                    } else {
                        if (sf) {
                            const int64_t sv = (val >= 9223372036854775808.0) ? INT64_MAX :
                                (val <= -9223372036854775808.0 ? INT64_MIN : static_cast<int64_t>(val));
                            out = static_cast<uint64_t>(sv);
                        } else {
                            const int32_t sv = (val >= 2147483647.0) ? INT32_MAX :
                                (val <= -2147483648.0 ? INT32_MIN : static_cast<int32_t>(val));
                            out = static_cast<uint32_t>(sv);
                        }
                    }
                }
                if (!sf) out &= 0xFFFFFFFFULL;
                if (rd < 31u) x[rd] = out;
                pc += 4u;
                execCount++;
                continue;
            }
        }

        // 61. FMADD / FMSUB / FNMADD / FNMSUB scalar S/D (hot 0x1f400442)
        if ((insn & 0xFF800000u) == 0x1F000000u) {
            const bool isD = (insn & 0x00400000u) != 0;
            const bool o1 = (insn & 0x00200000u) != 0;
            const bool o0 = (insn & 0x00008000u) != 0;
            const uint32_t rm = (insn >> 16) & 0x1Fu;
            const uint32_t ra = (insn >> 10) & 0x1Fu;
            const uint32_t rn = (insn >> 5) & 0x1Fu;
            const uint32_t rd = insn & 0x1Fu;
            auto evalFma = [o1, o0](double a, double n, double m) -> double {
                if (!o1 && !o0) return a + n * m;
                if (!o1 && o0)  return a - n * m;
                if (o1 && !o0)  return -a - n * m;
                return -a + n * m;
            };
            if (isD) {
                double a = 0.0, n = 0.0, m = 0.0;
                std::memcpy(&a, &v[ra].lo, 8);
                std::memcpy(&n, &v[rn].lo, 8);
                std::memcpy(&m, &v[rm].lo, 8);
                const double r = evalFma(a, n, m);
                v[rd].hi = 0;
                std::memcpy(&v[rd].lo, &r, 8);
            } else {
                float a = 0.0f, n = 0.0f, m = 0.0f;
                const uint32_t al = static_cast<uint32_t>(v[ra].lo);
                const uint32_t nl = static_cast<uint32_t>(v[rn].lo);
                const uint32_t ml = static_cast<uint32_t>(v[rm].lo);
                std::memcpy(&a, &al, 4);
                std::memcpy(&n, &nl, 4);
                std::memcpy(&m, &ml, 4);
                const float r = static_cast<float>(evalFma(a, n, m));
                uint32_t rl = 0;
                std::memcpy(&rl, &r, 4);
                v[rd].hi = 0;
                v[rd].lo = rl;
            }
            pc += 4u;
            execCount++;
            continue;
        }

        // 62. UMULH unsigned 64x64 -> high 64 bits (hot 0x9bc97d08)
        if ((insn & 0xFFE0FC00u) == 0x9BC07C00u) {
            const uint32_t rm = (insn >> 16) & 0x1Fu;
            const uint32_t rn = (insn >> 5) & 0x1Fu;
            const uint32_t rd = insn & 0x1Fu;
            const uint64_t vn = (rn < 31u) ? x[rn] : 0ULL;
            const uint64_t vm = (rm < 31u) ? x[rm] : 0ULL;
            uint64_t hi = 0ULL;
#if defined(__SIZEOF_INT128__)
            const unsigned __int128 prod = static_cast<unsigned __int128>(vn) * static_cast<unsigned __int128>(vm);
            hi = static_cast<uint64_t>(prod >> 64);
#else
            const uint64_t aLo = vn & 0xFFFFFFFFULL, aHi = vn >> 32;
            const uint64_t bLo = vm & 0xFFFFFFFFULL, bHi = vm >> 32;
            const uint64_t p0 = aLo * bLo;
            const uint64_t p1 = aLo * bHi;
            const uint64_t p2 = aHi * bLo;
            const uint64_t p3 = aHi * bHi;
            const uint64_t mid = (p0 >> 32) + (p1 & 0xFFFFFFFFULL) + (p2 & 0xFFFFFFFFULL);
            hi = p3 + (p1 >> 32) + (p2 >> 32) + (mid >> 32);
#endif
            if (rd < 31u) x[rd] = hi;
            pc += 4u;
            execCount++;
            continue;
        }

        // 63. LDXR / LDAXR / STXR / STLXR (hot 0x885ffd09 / 0x880afd09; single-threaded coop always succeeds)
        if ((insn & 0x3FA07C00u) == 0x08007C00u) {
            const uint32_t size = (insn >> 30) & 0x3u;
            const bool isLoad = (insn & 0x00400000u) != 0;
            const uint32_t rs = (insn >> 16) & 0x1Fu;
            const size_t width = size_t{1} << size;
            const uint32_t rn = (insn >> 5) & 0x1Fu;
            const uint32_t rt = insn & 0x1Fu;
            const uint64_t addr = (rn == 31u) ? state_.sp : x[rn];
            if (addr > memSize || memSize - addr < width) {
                goto fallback_step;
            }
            if (isLoad) {
                uint64_t val = 0ULL;
                std::memcpy(&val, mem + addr, width);
                if (rt < 31u) x[rt] = val;
            } else {
                const uint64_t val = (rt < 31u) ? x[rt] : 0ULL;
                if (__builtin_expect(addr < 0x1000ULL, 0)) {
                    recordNullWrite(pc, addr, val);
                } else {
                    std::memcpy(mem + addr, &val, width);
                }
                if (rs < 31u) x[rs] = 0ULL;
            }
            pc += 4u;
            execCount++;
            continue;
        }

        // 64. FCSEL scalar S/D floating-point conditional select (hot 0x1e600c20 / 0x1e203c20)
        if ((insn & 0xFFA00C00u) == 0x1E200C00u) {
            const bool isD = (insn & 0x00400000u) != 0;
            const uint32_t rm = (insn >> 16) & 0x1Fu;
            const uint32_t cond = (insn >> 12) & 0xFu;
            const uint32_t rn = (insn >> 5) & 0x1Fu;
            const uint32_t rd = insn & 0x1Fu;
            const uint32_t src = evalCond(pstate, cond) ? rn : rm;
            v[rd].hi = 0ULL;
            v[rd].lo = isD ? v[src].lo : (v[src].lo & 0xFFFFFFFFULL);
            pc += 4u;
            execCount++;
            continue;
        }

        // 65. FABS / FNEG / FSQRT scalar S/D (hot 0x1e614001 FNEG D1, D0)
        if ((insn & 0xFFBFFC00u) == 0x1E20C000u ||
            (insn & 0xFFBFFC00u) == 0x1E214000u ||
            (insn & 0xFFBFFC00u) == 0x1E21C000u) {
            const bool isD = (insn & 0x00400000u) != 0;
            const uint32_t opc = (insn >> 15) & 0x3u;
            const uint32_t rn = (insn >> 5) & 0x1Fu;
            const uint32_t rd = insn & 0x1Fu;
            v[rd].hi = 0ULL;
            if (isD) {
                double val = 0.0;
                std::memcpy(&val, &v[rn].lo, 8);
                const double r = (opc == 1u) ? std::fabs(val) : (opc == 2u ? -val : std::sqrt(val));
                std::memcpy(&v[rd].lo, &r, 8);
            } else {
                float val = 0.0f;
                const uint32_t vl = static_cast<uint32_t>(v[rn].lo);
                std::memcpy(&val, &vl, 4);
                const float r = static_cast<float>((opc == 1u) ? std::fabs(static_cast<double>(val))
                                                 : (opc == 2u ? -static_cast<double>(val)
                                                              : std::sqrt(static_cast<double>(val))));
                uint32_t rl = 0u;
                std::memcpy(&rl, &r, 4);
                v[rd].lo = rl;
            }
            pc += 4u;
            execCount++;
            continue;
        }

    fallback_step:
        fallbackSteps_++;
        {
            const uint32_t key = (insn & 0xFFFFFC00u);
            size_t emptyIdx = fallbackSamples_.size();
            size_t minIdx = 0u;
            bool hit = false;
            for (size_t i = 0; i < fallbackSamples_.size(); ++i) {
                if (fallbackSamples_[i].count > 0 && (fallbackSamples_[i].insn & 0xFFFFFC00u) == key) {
                    fallbackSamples_[i].count++;
                    hit = true;
                    break;
                }
                if (fallbackSamples_[i].count == 0 && emptyIdx == fallbackSamples_.size()) {
                    emptyIdx = i;
                }
                if (fallbackSamples_[i].count < fallbackSamples_[minIdx].count) {
                    minIdx = i;
                }
            }
            if (!hit) {
                const size_t dst = (emptyIdx < fallbackSamples_.size()) ? emptyIdx : minIdx;
                fallbackSamples_[dst] = {pc, insn, 1ULL};
            }
        }
        state_.pc = pc;
        state_.sp = sp;
        state_.pstate = pstate;
        state_.instructionsExecuted = execCount;
        EngineStatus fbRc = stepInstruction(unusedTrace, outError, false);
        pc = state_.pc;
        sp = state_.sp;
        pstate = state_.pstate;
        execCount = state_.instructionsExecuted;
        if (fbRc != EngineStatus::Ok || state_.halted) {
            return finish(step + 1u, fbRc);
        }
    }

    return finish(maxSteps, EngineStatus::Ok);
}

std::string Arm64Engine::formatFallbackSummary() const {
    std::array<FallbackSample, 16> sorted = fallbackSamples_;
    std::sort(sorted.begin(), sorted.end(), [](const FallbackSample& a, const FallbackSample& b) {
        return a.count > b.count;
    });
    std::ostringstream oss;
    bool any = false;
    for (size_t i = 0; i < 6u && i < sorted.size(); ++i) {
        if (sorted[i].count == 0) break;
        if (any) oss << " ";
        oss << "0x" << std::hex << sorted[i].pc << "[0x" << std::setw(8) << std::setfill('0')
            << sorted[i].insn << "]=" << std::dec << sorted[i].count;
        any = true;
    }
    return oss.str();
}

EngineStatus Arm64Engine::stepInstruction(std::string& outTrace, std::string& outError, bool wantTrace) {
    if (!memoryBase_ || state_.pc + 4 > memorySize_) {
        outError = "ARM64 PC out of mapped guest memory bounds";
        state_.halted = true;
        return EngineStatus::MemoryAllocationFailed;
    }

    const uint64_t curPc = state_.pc;
    uint32_t insn = 0;
    std::memcpy(&insn, memoryBase_ + curPc, sizeof(insn));

    thread_local std::ostringstream tlTrace;
    FastTraceSink tr{wantTrace ? &tlTrace : nullptr};
    if (__builtin_expect(wantTrace, 0)) {
        tlTrace.str(std::string());
        tlTrace.clear();
        tlTrace << std::dec << "PC=0x" << std::hex << curPc
                << " [0x" << std::setw(8) << std::setfill('0') << insn << std::dec << "] ";
    }

    auto failMem = [&](const char* op, uint64_t addr, uint32_t rn, uint64_t base, int64_t off, uint32_t rt) -> EngineStatus {
        const std::string detail = formatMemAddrDetail(addr, rn, base, off);
        if (isChainedBindTag(base)) {
            lastTrapTarget_ = base;
            lastTrapIsDataBind_ = false;
            lastTrapDestReg_ = rt;
            outError = std::string(op) + " deref chained bind " + detail;
            state_.halted = true;
            return EngineStatus::MissingRuntimeApi;
        }
        outError = std::string(op) + " OOB " + detail;
        state_.halted = true;
        return EngineStatus::MemoryAllocationFailed;
    };

    // NOP
    if (insn == 0xD503201Fu) {
        tr << "NOP";
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // BTI / HINT / PACIASP / AUTIASP (safe hint space 0xD503201F..0xD5032FFF)
    if ((insn & 0xFFFFF000u) == 0xD5032000u) {
        tr << "HINT/BTI/PAC (treated as architectural hint)";
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // CLREX / DSB / DMB / ISB / SB barriers (0xD5033x5F/9F/BF/DF/FF -> mask 0xFFFFF01F == 0xD503301F)
    if ((insn & 0xFFFFF01Fu) == 0xD503301Fu) {
        tr << "BARRIER/CLREX (no-op in cooperative A64 engine)";
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // RET Xn (default X30)
    if ((insn & 0xFFFFFC1Fu) == 0xD65F0000u) {
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        tr << "RET X" << rn;
        outTrace = tr.str();
        state_.pc = (rn < 31) ? state_.x[rn] : 0;
        state_.instructionsExecuted++;
        if (state_.pc == 0) state_.halted = true;
        return EngineStatus::Ok;
    }

    // BR / BLR Xn
    if ((insn & 0xFFDFFC1Fu) == 0xD61F0000u) {
        const bool link = (insn & 0x00200000u) != 0;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint64_t target = (rn < 31) ? state_.x[rn] : 0;
        tr << (link ? "BLR" : "BR") << " X" << rn << " -> 0x" << std::hex << target;
        outTrace = tr.str();
        if (target == 0 || target + 4 > memorySize_) {
            if (link) state_.x[30] = curPc + 4;
            lastTrapTarget_ = target;
            lastTrapIsDataBind_ = false;
            lastTrapDestReg_ = 0;
            outError = std::string(link ? "BLR" : "BR") + " jumped to unresolved/unmapped target (requires dyld/runtime shim).";
            state_.halted = true;
            return EngineStatus::MissingRuntimeApi;
        }
        if (link) state_.x[30] = curPc + 4;
        state_.pc = target;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // MOV (register alias: ORR Xd/Wd, XZR/WZR, Xm/Wm)
    if ((insn & 0x7FE0FFE0u) == 0x2A0003E0u) {
        const bool sf = (insn & 0x80000000u) != 0;
        const uint32_t rm = (insn >> 16) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        uint64_t val = (rm < 31) ? state_.x[rm] : 0;
        if (!sf) val &= 0xFFFFFFFFULL;
        if (rd < 31) state_.x[rd] = val;
        if (__builtin_expect(wantTrace, 0)) {
            tr << "MOV" << (sf ? " X" : " W") << rd << ", ";
            if (rm < 31) tr << (sf ? "X" : "W") << rm;
            else tr << (sf ? "XZR" : "WZR");
        }
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // FMOV (scalar register move: S/D)
    if ((insn & 0xFFBFFC00u) == 0x1E204000u) {
        const bool isD = (insn & 0x00400000u) != 0;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        if (isD) {
            state_.v[rd].lo = state_.v[rn].lo;
            state_.v[rd].hi = 0;
        } else {
            state_.v[rd].lo = state_.v[rn].lo & 0xFFFFFFFFULL;
            state_.v[rd].hi = 0;
        }
        tr << "FMOV " << (isD ? "D" : "S") << rd << ", " << (isD ? "D" : "S") << rn;
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // MOV Vd.16B/8B, Vn.16B/8B (ORR alias where Rm == Rn)
    if ((insn & 0xBFE0FC00u) == 0x0EA01C00u) {
        const uint32_t rm = (insn >> 16) & 0x1Fu;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        if (rm == rn) {
            const bool isQ = (insn & 0x40000000u) != 0;
            state_.v[rd].lo = state_.v[rn].lo;
            state_.v[rd].hi = isQ ? state_.v[rn].hi : 0;
            tr << "MOV V" << rd << (isQ ? ".16B" : ".8B") << ", V" << rn << (isQ ? ".16B" : ".8B");
            outTrace = tr.str();
            state_.pc += 4;
            state_.instructionsExecuted++;
            return EngineStatus::Ok;
        }
    }

    // SIMD modified immediate: MOVI / MVNI / ORR / BIC / FMOV (8B/16B/4H/8H/2S/4S/2D; fixes 0x4F00E400)
    if ((insn & 0x9FF80C00u) == 0x0F000400u) {
        const bool isQ = (insn & 0x40000000u) != 0;
        const bool op = (insn & 0x20000000u) != 0;
        const uint32_t cmode = (insn >> 12) & 0xFu;
        const uint32_t imm8 = (((insn >> 16) & 0x7u) << 5) | ((insn >> 5) & 0x1Fu);
        const uint32_t rd = insn & 0x1Fu;
        auto splat32 = [](uint32_t v) -> uint64_t {
            return static_cast<uint64_t>(v) | (static_cast<uint64_t>(v) << 32);
        };
        auto splat16 = [](uint16_t v) -> uint64_t {
            const uint64_t u = v;
            return u | (u << 16) | (u << 32) | (u << 48);
        };
        uint64_t val = 0;
        bool isOrr = false;
        bool isBic = false;
        if (cmode == 0xEu) {
            if (op) {
                for (int b = 0; b < 8; ++b) {
                    if ((imm8 >> b) & 1u) val |= (0xFFULL << (b * 8));
                }
            } else {
                const uint64_t byte = imm8 & 0xFFu;
                for (int b = 0; b < 8; ++b) val |= (byte << (b * 8));
            }
        } else if (cmode == 0xFu) {
            if (!op) {
                val = splat32(expandVfpImm32(imm8));
            } else if (isQ) {
                val = expandVfpImm64(imm8);
            } else {
                val = 0;
            }
        } else if ((cmode & 0x9u) == 0x0u) { // 32-bit MOVI / MVNI LSL
            const uint32_t shift = ((cmode >> 1) & 0x3u) * 8u;
            uint32_t w = imm8 << shift;
            if (op) w = ~w;
            val = splat32(w);
        } else if ((cmode & 0x9u) == 0x1u) { // 32-bit ORR / BIC LSL
            const uint32_t shift = ((cmode >> 1) & 0x3u) * 8u;
            val = splat32(imm8 << shift);
            isOrr = !op;
            isBic = op;
        } else if ((cmode & 0xDu) == 0x8u) { // 16-bit MOVI / MVNI LSL
            const uint32_t shift = (cmode & 0x2u) ? 8u : 0u;
            uint16_t h = static_cast<uint16_t>(imm8 << shift);
            if (op) h = static_cast<uint16_t>(~h);
            val = splat16(h);
        } else if ((cmode & 0xDu) == 0x9u) { // 16-bit ORR / BIC LSL
            const uint32_t shift = (cmode & 0x2u) ? 8u : 0u;
            val = splat16(static_cast<uint16_t>(imm8 << shift));
            isOrr = !op;
            isBic = op;
        } else if (cmode == 0xCu || cmode == 0xDu) { // 32-bit MSL #8 / #16
            uint32_t w = (cmode == 0xCu) ? ((imm8 << 8) | 0xFFu) : ((imm8 << 16) | 0xFFFFu);
            if (op) w = ~w;
            val = splat32(w);
        }
        if (isOrr) {
            state_.v[rd].lo |= val;
            state_.v[rd].hi = isQ ? (state_.v[rd].hi | val) : 0;
        } else if (isBic) {
            state_.v[rd].lo &= ~val;
            state_.v[rd].hi = isQ ? (state_.v[rd].hi & ~val) : 0;
        } else {
            state_.v[rd].lo = val;
            state_.v[rd].hi = isQ ? val : 0;
        }
        tr << (isOrr ? "ORR" : (isBic ? "BIC" : (cmode == 0xFu ? "FMOV" : (op && cmode != 0xEu ? "MVNI" : "MOVI"))))
           << " V" << rd << (isQ ? ".16B" : ".8B") << ", #0x" << std::hex << val;
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // FMOV (scalar immediate: S/D)
    if ((insn & 0xFFA01FE0u) == 0x1E201000u) {
        const bool isD = (insn & 0x00400000u) != 0;
        const uint32_t imm8 = (insn >> 13) & 0xFFu;
        const uint32_t rd = insn & 0x1Fu;
        state_.v[rd].lo = isD ? expandVfpImm64(imm8) : static_cast<uint64_t>(expandVfpImm32(imm8));
        state_.v[rd].hi = 0;
        tr << "FMOV " << (isD ? "D" : "S") << rd << ", #imm(0x" << std::hex << imm8 << ")";
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // FMOV (GPR <-> FP: Wd/Sn, Sd/Wn, Xd/Dn, Dd/Xn)
    if ((insn & 0x7FBEFC00u) == 0x1E260000u) {
        const bool sf = (insn & 0x80000000u) != 0;
        const bool isD = (insn & 0x00400000u) != 0;
        const bool toFp = (insn & 0x00010000u) != 0;
        if (sf == isD) {
            const uint32_t rn = (insn >> 5) & 0x1Fu;
            const uint32_t rd = insn & 0x1Fu;
            if (toFp) {
                const uint64_t val = (rn < 31) ? state_.x[rn] : 0;
                state_.v[rd].lo = sf ? val : (val & 0xFFFFFFFFULL);
                state_.v[rd].hi = 0;
                tr << "FMOV " << (isD ? "D" : "S") << rd << ", " << (sf ? "X" : "W") << rn;
            } else {
                const uint64_t val = sf ? state_.v[rn].lo : (state_.v[rn].lo & 0xFFFFFFFFULL);
                if (rd < 31) state_.x[rd] = val;
                tr << "FMOV " << (sf ? "X" : "W") << rd << ", " << (isD ? "D" : "S") << rn;
            }
            outTrace = tr.str();
            state_.pc += 4;
            state_.instructionsExecuted++;
            return EngineStatus::Ok;
        }
    }

    // CSEL / CSINC / CSINV / CSNEG (including CSET / CSETM)
    if ((insn & 0x1FE00000u) == 0x1A800000u) {
        const bool sf = (insn & 0x80000000u) != 0;
        const bool op = (insn & 0x40000000u) != 0;
        const bool op2 = (insn & 0x00000400u) != 0;
        const uint32_t rm = (insn >> 16) & 0x1Fu;
        const uint32_t cond = (insn >> 12) & 0xFu;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        uint64_t lhs = (rn < 31) ? state_.x[rn] : 0;
        uint64_t rhs = (rm < 31) ? state_.x[rm] : 0;
        if (!sf) { lhs &= 0xFFFFFFFFULL; rhs &= 0xFFFFFFFFULL; }
        uint64_t res = 0;
        if (evalCond(state_.pstate, cond)) {
            res = lhs;
        } else if (!op && !op2) {
            res = rhs;
        } else if (!op && op2) {
            res = rhs + 1ULL;
        } else if (op && !op2) {
            res = ~rhs;
        } else {
            res = static_cast<uint64_t>(0ULL - rhs);
        }
        if (!sf) res &= 0xFFFFFFFFULL;
        if (rd < 31) state_.x[rd] = res;
        const char* mnem = (!op && !op2) ? "CSEL" : ((!op && op2) ? "CSINC" : ((op && !op2) ? "CSINV" : "CSNEG"));
        tr << mnem << (sf ? " X" : " W") << rd << ", X" << rn << ", X" << rm << ", cond=" << cond;
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // MADD / MSUB (including MUL alias)
    if ((insn & 0x7FE00000u) == 0x1B000000u) {
        const bool sf = (insn & 0x80000000u) != 0;
        const bool isSub = (insn & 0x00008000u) != 0;
        const uint32_t rm = (insn >> 16) & 0x1Fu;
        const uint32_t ra = (insn >> 10) & 0x1Fu;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        const uint64_t va = (ra < 31) ? state_.x[ra] : 0;
        const uint64_t vn = (rn < 31) ? state_.x[rn] : 0;
        const uint64_t vm = (rm < 31) ? state_.x[rm] : 0;
        uint64_t res = isSub ? (va - vn * vm) : (va + vn * vm);
        if (!sf) res &= 0xFFFFFFFFULL;
        if (rd < 31) state_.x[rd] = res;
        tr << (isSub ? "MSUB" : "MADD") << (sf ? " X" : " W") << rd << ", X" << rn << ", X" << rm << ", X" << ra;
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // Logical (immediate): AND / ORR / EOR / ANDS (including MOV imm bitmask & TST imm)
    if ((insn & 0x1F800000u) == 0x12000000u) {
        const bool sf = (insn & 0x80000000u) != 0;
        const uint32_t opc = (insn >> 29) & 0x3u;
        const uint32_t n = (insn >> 22) & 0x1u;
        const uint32_t immr = (insn >> 16) & 0x3Fu;
        const uint32_t imms = (insn >> 10) & 0x3Fu;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        uint64_t mask = 0;
        if ((sf || n == 0u) && decodeLogicalImm(sf, n, immr, imms, mask)) {
            uint64_t lhs = (rn < 31) ? state_.x[rn] : 0;
            if (!sf) lhs &= 0xFFFFFFFFULL;
            uint64_t res = 0;
            const char* mnem = "AND";
            if (opc == 0u) { res = lhs & mask; mnem = "AND"; }
            else if (opc == 1u) { res = lhs | mask; mnem = "ORR"; }
            else if (opc == 2u) { res = lhs ^ mask; mnem = "EOR"; }
            else { res = lhs & mask; mnem = "ANDS"; }
            if (!sf) res &= 0xFFFFFFFFULL;
            if (opc == 3u) {
                if (rd < 31) state_.x[rd] = res;
                const uint64_t nBit = sf ? ((res >> 63) & 1ULL) : ((res >> 31) & 1ULL);
                const uint64_t zBit = (res == 0) ? 1ULL : 0ULL;
                state_.pstate = (state_.pstate & ~0xF0000000ULL) | (nBit << 31) | (zBit << 30);
            } else {
                if (rd == 31) state_.sp = res; else state_.x[rd] = res;
            }
            tr << mnem << (sf ? " X" : " W") << rd << ", X" << rn << ", #0x" << std::hex << mask;
            outTrace = tr.str();
            state_.pc += 4;
            state_.instructionsExecuted++;
            return EngineStatus::Ok;
        }
    }

    // Logical (shifted register): AND / BIC / ORR / ORN / EOR / EON / ANDS / BICS
    if ((insn & 0x1F000000u) == 0x0A000000u) {
        const bool sf = (insn & 0x80000000u) != 0;
        const uint32_t opc = (insn >> 29) & 0x3u;
        const uint32_t shift = (insn >> 22) & 0x3u;
        const bool invert = (insn & 0x00200000u) != 0;
        const uint32_t rm = (insn >> 16) & 0x1Fu;
        const uint32_t imm6 = (insn >> 10) & 0x3Fu;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        const uint32_t maxBits = sf ? 64u : 32u;
        if (imm6 < maxBits) {
            uint64_t lhs = (rn < 31) ? state_.x[rn] : 0;
            uint64_t rhs = (rm < 31) ? state_.x[rm] : 0;
            if (!sf) { lhs &= 0xFFFFFFFFULL; rhs &= 0xFFFFFFFFULL; }
            if (shift == 0u) rhs <<= imm6;
            else if (shift == 1u) rhs >>= imm6;
            else if (shift == 2u) {
                rhs = sf ? static_cast<uint64_t>(static_cast<int64_t>(rhs) >> imm6)
                         : static_cast<uint64_t>(static_cast<uint32_t>(static_cast<int32_t>(static_cast<uint32_t>(rhs)) >> imm6));
            } else {
                if (imm6 != 0u) {
                    rhs = sf ? ((rhs >> imm6) | (rhs << (64u - imm6)))
                             : ((((rhs & 0xFFFFFFFFULL) >> imm6) | ((rhs & 0xFFFFFFFFULL) << (32u - imm6))) & 0xFFFFFFFFULL);
                }
            }
            if (invert) rhs = sf ? ~rhs : (~rhs & 0xFFFFFFFFULL);
            uint64_t res = 0;
            if (opc == 0u || opc == 3u) res = lhs & rhs;
            else if (opc == 1u) res = lhs | rhs;
            else res = lhs ^ rhs;
            if (!sf) res &= 0xFFFFFFFFULL;
            if (rd < 31) state_.x[rd] = res;
            if (opc == 3u) {
                const uint64_t nBit = sf ? ((res >> 63) & 1ULL) : ((res >> 31) & 1ULL);
                const uint64_t zBit = (res == 0) ? 1ULL : 0ULL;
                state_.pstate = (state_.pstate & ~0xF0000000ULL) | (nBit << 31) | (zBit << 30);
            }
            tr << "LOGICAL(opc=" << opc << (invert ? ",inv" : "") << ")"
               << (sf ? " X" : " W") << rd << ", X" << rn << ", X" << rm;
            outTrace = tr.str();
            state_.pc += 4;
            state_.instructionsExecuted++;
            return EngineStatus::Ok;
        }
    }

    // SBFM / UBFM (LSL, LSR, ASR, UXTB, UXTH, SXTB, SXTH, SXTW)
    if ((insn & 0x1F800000u) == 0x13000000u) {
        const bool sf = (insn & 0x80000000u) != 0;
        const uint32_t opc = (insn >> 29) & 0x3u;
        const uint32_t immr = (insn >> 16) & 0x3Fu;
        const uint32_t imms = (insn >> 10) & 0x3Fu;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        const uint32_t maxBits = sf ? 64u : 32u;
        if ((opc == 0u || opc == 2u) && immr < maxBits && imms < maxBits) {
            const bool isSigned = (opc == 0u);
            uint64_t src = (rn < 31) ? state_.x[rn] : 0;
            if (!sf) src &= 0xFFFFFFFFULL;
            uint64_t res = 0;
            if (imms >= immr) {
                const uint32_t width = imms - immr + 1u;
                const uint64_t wmask = (width == 64u) ? ~0ULL : ((1ULL << width) - 1ULL);
                res = (src >> immr) & wmask;
                if (isSigned && width < 64u && ((res >> (width - 1u)) & 1ULL)) {
                    res |= ~wmask;
                }
            } else {
                const uint32_t lshift = maxBits - immr;
                const uint32_t width = imms + 1u;
                const uint64_t wmask = (width == 64u) ? ~0ULL : ((1ULL << width) - 1ULL);
                uint64_t val = src & wmask;
                if (isSigned && width < 64u && ((val >> (width - 1u)) & 1ULL)) {
                    val |= ~wmask;
                }
                res = (lshift < 64u) ? (val << lshift) : 0;
            }
            if (!sf) res &= 0xFFFFFFFFULL;
            if (rd < 31) state_.x[rd] = res;
            tr << (isSigned ? "SBFM" : "UBFM") << (sf ? " X" : " W") << rd << ", X" << rn
               << ", #" << immr << ", #" << imms;
            outTrace = tr.str();
            state_.pc += 4;
            state_.instructionsExecuted++;
            return EngineStatus::Ok;
        }
        // BFM (BFI / BFXIL)
        if (opc == 1u && immr < maxBits && imms < maxBits) {
            uint64_t src = (rn < 31) ? state_.x[rn] : 0;
            uint64_t dst = (rd < 31) ? state_.x[rd] : 0;
            if (!sf) { src &= 0xFFFFFFFFULL; dst &= 0xFFFFFFFFULL; }
            const uint64_t regMask = sf ? ~0ULL : 0xFFFFFFFFULL;
            uint64_t res = dst;
            if (imms >= immr) {
                const uint32_t width = imms - immr + 1u;
                const uint64_t wmask = (width == 64u) ? ~0ULL : ((1ULL << width) - 1ULL);
                res = (dst & ~wmask) | ((src >> immr) & wmask);
            } else {
                const uint32_t lshift = maxBits - immr;
                const uint32_t width = imms + 1u;
                const uint64_t wmask = (width == 64u) ? ~0ULL : ((1ULL << width) - 1ULL);
                const uint64_t dmask = (lshift < 64u) ? (wmask << lshift) : 0ULL;
                res = (dst & ~dmask) | ((src & wmask) << lshift);
            }
            if (rd < 31) state_.x[rd] = res & regMask;
            tr << "BFM" << (sf ? " X" : " W") << rd << ", X" << rn << ", #" << immr << ", #" << imms;
            outTrace = tr.str();
            state_.pc += 4;
            state_.instructionsExecuted++;
            return EngineStatus::Ok;
        }
    }

    // CBZ / CBNZ (32/64-bit)
    if ((insn & 0x7E000000u) == 0x34000000u) {
        const bool sf = (insn & 0x80000000u) != 0;
        const bool isNz = (insn & 0x01000000u) != 0;
        const uint32_t rt = insn & 0x1Fu;
        int64_t imm19 = static_cast<int64_t>((insn >> 5) & 0x7FFFFu);
        if (imm19 & (1LL << 18)) imm19 |= ~((1LL << 19) - 1);
        uint64_t val = (rt < 31) ? state_.x[rt] : 0;
        if (!sf) val &= 0xFFFFFFFFULL;
        const bool take = isNz ? (val != 0) : (val == 0);
        const int64_t delta = imm19 * 4;
        tr << (isNz ? "CBNZ" : "CBZ") << (sf ? " X" : " W") << rt << ", " << (delta >= 0 ? "+" : "") << delta
           << (take ? " [taken]" : " [not taken]");
        outTrace = tr.str();
        state_.pc = take ? static_cast<uint64_t>(static_cast<int64_t>(curPc) + delta) : (curPc + 4);
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // B.cond imm19
    if ((insn & 0xFF000010u) == 0x54000000u) {
        const uint32_t cond = insn & 0xFu;
        int64_t imm19 = static_cast<int64_t>((insn >> 5) & 0x7FFFFu);
        if (imm19 & (1LL << 18)) imm19 |= ~((1LL << 19) - 1);
        const bool take = evalCond(state_.pstate, cond);
        const int64_t delta = imm19 * 4;
        tr << "B.cond(" << cond << ") " << (delta >= 0 ? "+" : "") << delta << (take ? " [taken]" : " [not taken]");
        outTrace = tr.str();
        state_.pc = take ? static_cast<uint64_t>(static_cast<int64_t>(curPc) + delta) : (curPc + 4);
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // TBZ / TBNZ
    if ((insn & 0x7E000000u) == 0x36000000u) {
        const bool isNz = (insn & 0x01000000u) != 0;
        const uint32_t bitPos = (((insn >> 31) & 1u) << 5) | ((insn >> 19) & 0x1Fu);
        const uint32_t rt = insn & 0x1Fu;
        int64_t imm14 = static_cast<int64_t>((insn >> 5) & 0x3FFFu);
        if (imm14 & (1LL << 13)) imm14 |= ~((1LL << 14) - 1);
        const uint64_t val = (rt < 31) ? state_.x[rt] : 0;
        const bool bitSet = ((val >> bitPos) & 1ULL) != 0;
        const bool take = isNz ? bitSet : !bitSet;
        const int64_t delta = imm14 * 4;
        tr << (isNz ? "TBNZ" : "TBZ") << " X" << rt << ", #" << bitPos << ", " << (delta >= 0 ? "+" : "") << delta
           << (take ? " [taken]" : " [not taken]");
        outTrace = tr.str();
        state_.pc = take ? static_cast<uint64_t>(static_cast<int64_t>(curPc) + delta) : (curPc + 4);
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // LDUR / STUR (unscaled signed 9-bit offset, 32-bit & 64-bit)
    if ((insn & 0xBFA00C00u) == 0xB8000000u) {
        const bool is64 = (insn & 0x40000000u) != 0;
        const bool isLoad = (insn & 0x00400000u) != 0;
        int64_t imm9 = static_cast<int64_t>((insn >> 12) & 0x1FFu);
        if (imm9 & (1LL << 8)) imm9 |= ~((1LL << 9) - 1);
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rt = insn & 0x1Fu;
        const uint64_t base = (rn == 31) ? state_.sp : state_.x[rn];
        const uint64_t addr = static_cast<uint64_t>(static_cast<int64_t>(base) + imm9);
        const size_t width = is64 ? 8u : 4u;
        if (addr > memorySize_ || memorySize_ - addr < width) {
            return failMem(isLoad ? "LDUR" : "STUR", addr, rn, base, imm9, rt);
        }
        if (isLoad) {
            uint64_t val = 0;
            std::memcpy(&val, memoryBase_ + addr, width);
            if (rt < 31) state_.x[rt] = val;
        } else {
            const uint64_t val = (rt < 31) ? state_.x[rt] : 0;
            if (__builtin_expect(addr < 0x1000ULL, 0)) {
                recordNullWrite(curPc, addr, val);
            } else {
                std::memcpy(memoryBase_ + addr, &val, width);
            }
        }
        tr << (isLoad ? "LDUR" : "STUR") << (is64 ? " X" : " W") << rt << ", ["
           << (rn == 31 ? "SP" : "X" + std::to_string(rn)) << ", #" << imm9 << "]";
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // STP / LDP (SIMD/FP: S=32b, D=64b, Q=128b; post-index, signed offset, pre-index)
    if ((insn & 0x3E000000u) == 0x2C000000u) {
        const uint32_t opc = (insn >> 30) & 0x3u;
        const uint32_t mode = (insn >> 23) & 0x3u;
        if (opc <= 2u && (mode == 1u || mode == 2u || mode == 3u)) {
            const bool isLoad = (insn & 0x00400000u) != 0;
            const size_t width = (opc == 0u) ? 4u : (opc == 1u ? 8u : 16u);
            int64_t imm7 = static_cast<int64_t>((insn >> 15) & 0x7Fu);
            if (imm7 & (1LL << 6)) imm7 |= ~((1LL << 7) - 1);
            const int64_t off = imm7 * static_cast<int64_t>(width);
            const uint32_t rt2 = (insn >> 10) & 0x1Fu;
            const uint32_t rn = (insn >> 5) & 0x1Fu;
            const uint32_t rt = insn & 0x1Fu;
            const uint64_t base = (rn == 31) ? state_.sp : state_.x[rn];
            const uint64_t addr = (mode == 1u) ? base : static_cast<uint64_t>(static_cast<int64_t>(base) + off);
            if (addr > memorySize_ || memorySize_ - addr < width * 2u) {
                return failMem(isLoad ? "LDP(FP)" : "STP(FP)", addr, rn, base, (mode == 1u) ? 0 : off, rt);
            }
            if (isLoad) {
                state_.v[rt] = {};
                state_.v[rt2] = {};
                std::memcpy(&state_.v[rt], memoryBase_ + addr, width);
                std::memcpy(&state_.v[rt2], memoryBase_ + addr + width, width);
            } else {
                if (__builtin_expect(addr < 0x1000ULL, 0)) {
                    recordNullWrite(curPc, addr, state_.v[rt].lo);
                } else {
                    std::memcpy(memoryBase_ + addr, &state_.v[rt], width);
                    std::memcpy(memoryBase_ + addr + width, &state_.v[rt2], width);
                }
            }
            if (mode == 1u || mode == 3u) {
                const uint64_t updated = static_cast<uint64_t>(static_cast<int64_t>(base) + off);
                if (rn == 31) state_.sp = updated; else state_.x[rn] = updated;
            }
            const char regPrefix = (opc == 0u) ? 'S' : (opc == 1u ? 'D' : 'Q');
            tr << (isLoad ? "LDP " : "STP ") << regPrefix << rt << ", " << regPrefix << rt2 << ", ["
               << (rn == 31 ? "SP" : "X" + std::to_string(rn)) << ", #" << off << "]"
               << (mode == 3u ? "!" : (mode == 1u ? " (post)" : ""));
            outTrace = tr.str();
            state_.pc += 4;
            state_.instructionsExecuted++;
            return EngineStatus::Ok;
        }
    }

    // STR / LDR (SIMD/FP unsigned immediate: B/H/S/D/Q)
    if ((insn & 0x3F000000u) == 0x3D000000u) {
        const uint32_t size = (insn >> 30) & 0x3u;
        const uint32_t opc = (insn >> 22) & 0x3u;
        if (size == 0u || (opc & 2u) == 0u) {
            const bool isQ = (size == 0u) && ((opc & 2u) != 0);
            const bool isLoad = (opc & 1u) != 0;
            const size_t width = isQ ? 16u : (1u << size);
            const uint64_t imm12 = (insn >> 10) & 0xFFFu;
            const uint64_t off = imm12 * width;
            const uint32_t rn = (insn >> 5) & 0x1Fu;
            const uint32_t rt = insn & 0x1Fu;
            const uint64_t base = (rn == 31) ? state_.sp : state_.x[rn];
            const uint64_t addr = base + off;
            if (addr > memorySize_ || memorySize_ - addr < width) {
                return failMem(isLoad ? "LDR(FP)" : "STR(FP)", addr, rn, base, static_cast<int64_t>(off), rt);
            }
            if (isLoad) {
                state_.v[rt] = {};
                std::memcpy(&state_.v[rt], memoryBase_ + addr, width);
            } else {
                if (__builtin_expect(addr < 0x1000ULL, 0)) {
                    recordNullWrite(curPc, addr, state_.v[rt].lo);
                } else {
                    std::memcpy(memoryBase_ + addr, &state_.v[rt], width);
                }
            }
            const char rp = isQ ? 'Q' : (size == 3u ? 'D' : (size == 2u ? 'S' : (size == 1u ? 'H' : 'B')));
            tr << (isLoad ? "LDR " : "STR ") << rp << rt << ", ["
               << (rn == 31 ? "SP" : "X" + std::to_string(rn)) << ", #0x" << std::hex << off << "]";
            outTrace = tr.str();
            state_.pc += 4;
            state_.instructionsExecuted++;
            return EngineStatus::Ok;
        }
    }

    // LDRB / STRB (unsigned immediate)
    if ((insn & 0xFF800000u) == 0x39000000u) {
        const bool isLoad = (insn & 0x00400000u) != 0;
        const uint64_t off = (insn >> 10) & 0xFFFu;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rt = insn & 0x1Fu;
        const uint64_t base = (rn == 31) ? state_.sp : state_.x[rn];
        const uint64_t addr = base + off;
        if (addr > memorySize_ || memorySize_ - addr < 1u) {
            return failMem(isLoad ? "LDRB" : "STRB", addr, rn, base, static_cast<int64_t>(off), rt);
        }
        if (isLoad) {
            if (rt < 31) state_.x[rt] = memoryBase_[addr];
        } else {
            const uint8_t bval = static_cast<uint8_t>((rt < 31) ? (state_.x[rt] & 0xFFu) : 0u);
            if (__builtin_expect(addr < 0x1000ULL, 0)) {
                recordNullWrite(curPc, addr, bval);
            } else {
                memoryBase_[addr] = bval;
            }
        }
        tr << (isLoad ? "LDRB W" : "STRB W") << rt << ", ["
           << (rn == 31 ? "SP" : "X" + std::to_string(rn)) << ", #0x" << std::hex << off << "]";
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // LDRSW (unsigned immediate, sign-extending 32->64)
    if ((insn & 0xFFC00000u) == 0xB9800000u) {
        const uint64_t off = ((insn >> 10) & 0xFFFu) << 2;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rt = insn & 0x1Fu;
        const uint64_t base = (rn == 31) ? state_.sp : state_.x[rn];
        const uint64_t addr = base + off;
        if (addr > memorySize_ || memorySize_ - addr < 4u) {
            return failMem("LDRSW", addr, rn, base, static_cast<int64_t>(off), rt);
        }
        int32_t sval = 0;
        std::memcpy(&sval, memoryBase_ + addr, 4);
        if (rt < 31) state_.x[rt] = static_cast<uint64_t>(static_cast<int64_t>(sval));
        if (__builtin_expect(wantTrace, 0)) {
            tr << "LDRSW X" << rt << ", [";
            if (rn == 31) tr << "SP";
            else tr << "X" << rn;
            tr << ", #0x" << std::hex << off << "]";
        }
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // ADD / SUB / ADDS / SUBS (shifted register)
    if ((insn & 0x1F200000u) == 0x0B000000u) {
        const bool sf = (insn & 0x80000000u) != 0;
        const bool isSub = (insn & 0x40000000u) != 0;
        const bool setFlags = (insn & 0x20000000u) != 0;
        const uint32_t shift = (insn >> 22) & 0x3u;
        const uint32_t rm = (insn >> 16) & 0x1Fu;
        const uint32_t imm6 = (insn >> 10) & 0x3Fu;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        const uint32_t maxBits = sf ? 64u : 32u;
        if (shift <= 2u && imm6 < maxBits) {
            uint64_t lhs = (rn < 31) ? state_.x[rn] : 0;
            uint64_t rhs = (rm < 31) ? state_.x[rm] : 0;
            if (!sf) { lhs &= 0xFFFFFFFFULL; rhs &= 0xFFFFFFFFULL; }
            if (shift == 0u) { rhs <<= imm6; if (!sf) rhs &= 0xFFFFFFFFULL; }
            else if (shift == 1u) rhs >>= imm6;
            else rhs = sf ? static_cast<uint64_t>(static_cast<int64_t>(rhs) >> imm6)
                          : static_cast<uint64_t>(static_cast<uint32_t>(static_cast<int32_t>(static_cast<uint32_t>(rhs)) >> imm6));
            uint64_t res = isSub ? (lhs - rhs) : (lhs + rhs);
            if (!sf) res &= 0xFFFFFFFFULL;
            if (rd < 31) state_.x[rd] = res;
            if (setFlags) {
                const uint64_t signMask = sf ? (1ULL << 63) : (1ULL << 31);
                const uint64_t nBit = (res & signMask) ? 1ULL : 0ULL;
                const uint64_t zBit = (res == 0) ? 1ULL : 0ULL;
                const uint64_t cBit = isSub ? (lhs >= rhs ? 1ULL : 0ULL) : (res < lhs ? 1ULL : 0ULL);
                const uint64_t vBit = isSub
                    ? (((lhs ^ rhs) & (lhs ^ res) & signMask) ? 1ULL : 0ULL)
                    : ((~(lhs ^ rhs) & (lhs ^ res) & signMask) ? 1ULL : 0ULL);
                state_.pstate = (state_.pstate & ~0xF0000000ULL) | (nBit << 31) | (zBit << 30) | (cBit << 29) | (vBit << 28);
            }
            const char* regPfx = sf ? "X" : "W";
            tr << (isSub ? (setFlags ? "SUBS" : "SUB") : (setFlags ? "ADDS" : "ADD"))
               << " " << regPfx << rd << ", " << regPfx << rn << ", " << regPfx << rm;
            outTrace = tr.str();
            state_.pc += 4;
            state_.instructionsExecuted++;
            return EngineStatus::Ok;
        }
    }

    // STUR / LDUR (SIMD/FP unscaled signed 9-bit offset: B/H/S/D/Q)
    if ((insn & 0x3F200C00u) == 0x3C000000u) {
        const uint32_t size = (insn >> 30) & 0x3u;
        const uint32_t opc = (insn >> 22) & 0x3u;
        if (size == 0u || (opc & 2u) == 0u) {
            const bool isQ = (size == 0u) && ((opc & 2u) != 0);
            const bool isLoad = (opc & 1u) != 0;
            const size_t width = isQ ? 16u : (1u << size);
            int64_t imm9 = static_cast<int64_t>((insn >> 12) & 0x1FFu);
            if (imm9 & (1LL << 8)) imm9 |= ~((1LL << 9) - 1);
            const uint32_t rn = (insn >> 5) & 0x1Fu;
            const uint32_t rt = insn & 0x1Fu;
            const uint64_t base = (rn == 31) ? state_.sp : state_.x[rn];
            const uint64_t addr = static_cast<uint64_t>(static_cast<int64_t>(base) + imm9);
            const char rp = isQ ? 'Q' : (size == 3u ? 'D' : (size == 2u ? 'S' : (size == 1u ? 'H' : 'B')));
            tr << (isLoad ? "LDUR " : "STUR ") << rp << rt << ", ["
               << (rn == 31 ? "SP" : "X" + std::to_string(rn)) << ", #" << imm9 << "]";
            if (addr > memorySize_ || memorySize_ - addr < width) {
                outTrace = tr.str();
                return failMem(isLoad ? "LDUR(FP)" : "STUR(FP)", addr, rn, base, imm9, rt);
            }
            if (isLoad) {
                state_.v[rt] = {};
                std::memcpy(&state_.v[rt], memoryBase_ + addr, width);
            } else {
                if (__builtin_expect(addr < 0x1000ULL, 0)) {
                    recordNullWrite(curPc, addr, state_.v[rt].lo);
                } else {
                    std::memcpy(memoryBase_ + addr, &state_.v[rt], width);
                }
            }
            outTrace = tr.str();
            state_.pc += 4;
            state_.instructionsExecuted++;
            return EngineStatus::Ok;
        }
    }

    // LDRH / STRH (unsigned immediate)
    if ((insn & 0xFF800000u) == 0x79000000u) {
        const bool isLoad = (insn & 0x00400000u) != 0;
        const uint64_t off = ((insn >> 10) & 0xFFFu) << 1;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rt = insn & 0x1Fu;
        const uint64_t base = (rn == 31) ? state_.sp : state_.x[rn];
        const uint64_t addr = base + off;
        tr << (isLoad ? "LDRH W" : "STRH W") << rt << ", ["
           << (rn == 31 ? "SP" : "X" + std::to_string(rn)) << ", #0x" << std::hex << off << "]";
        if (addr > memorySize_ || memorySize_ - addr < 2u) {
            outTrace = tr.str();
            return failMem(isLoad ? "LDRH" : "STRH", addr, rn, base, static_cast<int64_t>(off), rt);
        }
        if (isLoad) {
            uint16_t hval = 0;
            std::memcpy(&hval, memoryBase_ + addr, 2);
            if (rt < 31) state_.x[rt] = hval;
        } else {
            const uint16_t hval = static_cast<uint16_t>((rt < 31) ? (state_.x[rt] & 0xFFFFu) : 0u);
            if (__builtin_expect(addr < 0x1000ULL, 0)) {
                recordNullWrite(curPc, addr, hval);
            } else {
                std::memcpy(memoryBase_ + addr, &hval, 2);
            }
        }
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // STR / LDR (pre-index / post-index, 32-bit & 64-bit)
    if ((insn & 0xBFA00400u) == 0xB8000400u) {
        const bool is64 = (insn & 0x40000000u) != 0;
        const bool isLoad = (insn & 0x00400000u) != 0;
        const bool isPre = (insn & 0x00000800u) != 0;
        int64_t imm9 = static_cast<int64_t>((insn >> 12) & 0x1FFu);
        if (imm9 & (1LL << 8)) imm9 |= ~((1LL << 9) - 1);
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rt = insn & 0x1Fu;
        const uint64_t base = (rn == 31) ? state_.sp : state_.x[rn];
        const uint64_t addr = isPre ? static_cast<uint64_t>(static_cast<int64_t>(base) + imm9) : base;
        const size_t width = is64 ? 8u : 4u;
        tr << (isLoad ? "LDR" : "STR") << (is64 ? " X" : " W") << rt << ", ["
           << (rn == 31 ? "SP" : "X" + std::to_string(rn)) << ", #" << imm9 << "]"
           << (isPre ? "!" : " (post)");
        if (addr > memorySize_ || memorySize_ - addr < width) {
            outTrace = tr.str();
            return failMem(isLoad ? "LDR(idx)" : "STR(idx)", addr, rn, base, isPre ? imm9 : 0, rt);
        }
        if (isLoad) {
            uint64_t val = 0;
            std::memcpy(&val, memoryBase_ + addr, width);
            if (rt < 31) state_.x[rt] = val;
        } else {
            const uint64_t val = (rt < 31) ? state_.x[rt] : 0;
            if (__builtin_expect(addr < 0x1000ULL, 0)) {
                recordNullWrite(curPc, addr, val);
            } else {
                std::memcpy(memoryBase_ + addr, &val, width);
            }
        }
        const uint64_t updated = static_cast<uint64_t>(static_cast<int64_t>(base) + imm9);
        if (rn == 31) state_.sp = updated; else state_.x[rn] = updated;
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // STP / LDP (32-bit & 64-bit GPR: post-index, signed offset, pre-index; excludes LDPSW)
    if ((insn & 0x7E000000u) == 0x28000000u && (insn & 0x40000000u) == 0u) {
        const bool is64 = (insn & 0x80000000u) != 0;
        const size_t width = is64 ? 8u : 4u;
        const uint32_t mode = (insn >> 23) & 0x3u;
        if (mode == 1 || mode == 2 || mode == 3) {
            const bool isLoad = (insn & 0x00400000u) != 0;
            int64_t imm7 = static_cast<int64_t>((insn >> 15) & 0x7Fu);
            if (imm7 & (1LL << 6)) imm7 |= ~((1LL << 7) - 1);
            const int64_t off = imm7 * static_cast<int64_t>(width);
            const uint32_t rt2 = (insn >> 10) & 0x1Fu;
            const uint32_t rn = (insn >> 5) & 0x1Fu;
            const uint32_t rt = insn & 0x1Fu;
            const uint64_t base = (rn == 31) ? state_.sp : state_.x[rn];
            const uint64_t addr = (mode == 1) ? base : static_cast<uint64_t>(static_cast<int64_t>(base) + off);
            const char* rp = is64 ? "X" : "W";
            tr << (isLoad ? "LDP " : "STP ") << rp << rt << ", " << rp << rt2 << ", ["
               << (rn == 31 ? "SP" : "X" + std::to_string(rn)) << ", #" << off << "]"
               << (mode == 3 ? "!" : (mode == 1 ? " (post)" : ""));
            if (addr > memorySize_ || memorySize_ - addr < width * 2u) {
                outTrace = tr.str();
                return failMem(isLoad ? "LDP" : "STP", addr, rn, base, (mode == 1) ? 0 : off, rt);
            }
            if (isLoad) {
                uint64_t v1 = 0, v2 = 0;
                std::memcpy(&v1, memoryBase_ + addr, width);
                std::memcpy(&v2, memoryBase_ + addr + width, width);
                if (rt < 31) state_.x[rt] = v1;
                if (rt2 < 31) state_.x[rt2] = v2;
            } else {
                const uint64_t v1 = (rt < 31) ? state_.x[rt] : 0;
                const uint64_t v2 = (rt2 < 31) ? state_.x[rt2] : 0;
                if (__builtin_expect(addr < 0x1000ULL, 0)) {
                    recordNullWrite(curPc, addr, v1);
                } else {
                    std::memcpy(memoryBase_ + addr, &v1, width);
                    std::memcpy(memoryBase_ + addr + width, &v2, width);
                }
            }
            if (mode == 1 || mode == 3) {
                const uint64_t updated = static_cast<uint64_t>(static_cast<int64_t>(base) + off);
                if (rn == 31) state_.sp = updated; else state_.x[rn] = updated;
            }
            outTrace = tr.str();
            state_.pc += 4;
            state_.instructionsExecuted++;
            return EngineStatus::Ok;
        }
    }

    // STR / LDR (register offset, 32-bit & 64-bit: UXTW/LSL/SXTW/SXTX)
    if ((insn & 0xBFA00C00u) == 0xB8200800u) {
        const bool is64 = (insn & 0x40000000u) != 0;
        const bool isLoad = (insn & 0x00400000u) != 0;
        const uint32_t rm = (insn >> 16) & 0x1Fu;
        const uint32_t option = (insn >> 13) & 0x7u;
        const bool scale = (insn & 0x00001000u) != 0;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rt = insn & 0x1Fu;
        if (option == 2u || option == 3u || option == 6u || option == 7u) {
            const uint64_t base = (rn == 31) ? state_.sp : state_.x[rn];
            uint64_t idx = (rm < 31) ? state_.x[rm] : 0;
            if (option == 2u) {
                idx &= 0xFFFFFFFFULL;
            } else if (option == 6u) {
                idx = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(idx & 0xFFFFFFFFULL)));
            }
            const uint32_t shift = scale ? (is64 ? 3u : 2u) : 0u;
            const uint64_t off = idx << shift;
            const uint64_t addr = base + off;
            const size_t width = is64 ? 8u : 4u;
            if (addr > memorySize_ || memorySize_ - addr < width) {
                tr << (isLoad ? "LDR" : "STR") << (is64 ? " X" : " W") << rt << ", ["
                   << (rn == 31 ? "SP" : "X" + std::to_string(rn)) << ", X" << rm;
                if (shift != 0u) tr << " LSL #" << shift;
                tr << "] -> OOB 0x" << std::hex << addr;
                outTrace = tr.str();
                return failMem(isLoad ? "LDR(reg)" : "STR(reg)", addr, rn, base, static_cast<int64_t>(off), rt);
            }
            if (isLoad) {
                uint64_t val = 0;
                std::memcpy(&val, memoryBase_ + addr, width);
                if (rt < 31) state_.x[rt] = val;
            } else {
                const uint64_t val = (rt < 31) ? state_.x[rt] : 0;
                if (__builtin_expect(addr < 0x1000ULL, 0)) {
                    recordNullWrite(curPc, addr, val);
                } else {
                    std::memcpy(memoryBase_ + addr, &val, width);
                }
            }
            tr << (isLoad ? "LDR" : "STR") << (is64 ? " X" : " W") << rt << ", ["
               << (rn == 31 ? "SP" : "X" + std::to_string(rn)) << ", X" << rm;
            if (shift != 0u) tr << " LSL #" << shift;
            tr << "]";
            outTrace = tr.str();
            state_.pc += 4;
            state_.instructionsExecuted++;
            return EngineStatus::Ok;
        }
    }

    // STR / LDR (unsigned immediate, 32-bit & 64-bit)
    if ((insn & 0xBF800000u) == 0xB9000000u) {
        const bool is64 = (insn & 0x40000000u) != 0;
        const bool isLoad = (insn & 0x00400000u) != 0;
        const uint64_t imm12 = (insn >> 10) & 0xFFFu;
        const uint64_t off = imm12 << (is64 ? 3 : 2);
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rt = insn & 0x1Fu;
        const uint64_t base = (rn == 31) ? state_.sp : state_.x[rn];
        const uint64_t addr = base + off;
        const size_t width = is64 ? 8u : 4u;
        tr << (isLoad ? "LDR" : "STR") << (is64 ? " X" : " W") << rt << ", ["
           << (rn == 31 ? "SP" : "X" + std::to_string(rn)) << ", #0x" << std::hex << off << "]";
        if (isLoad && off == 0 && isChainedBindTag(base)) {
            tr << " -> data bind 0x" << std::hex << base;
            outTrace = tr.str();
            lastTrapTarget_ = base;
            lastTrapIsDataBind_ = true;
            lastTrapIsDataBind32_ = !is64;
            lastTrapDestReg_ = rt;
            outError = "LDR dereferenced unresolved chained data bind (requires runtime data shim).";
            state_.halted = true;
            return EngineStatus::MissingRuntimeApi;
        }
        if (addr > memorySize_ || memorySize_ - addr < width) {
            tr << " -> OOB 0x" << std::hex << addr;
            outTrace = tr.str();
            return failMem(isLoad ? "LDR" : "STR", addr, rn, base, static_cast<int64_t>(off), rt);
        }
        if (isLoad) {
            uint64_t val = 0;
            std::memcpy(&val, memoryBase_ + addr, width);
            if (rt < 31) state_.x[rt] = val;
        } else {
            const uint64_t val = (rt < 31) ? state_.x[rt] : 0;
            if (__builtin_expect(addr < 0x1000ULL, 0)) {
                recordNullWrite(curPc, addr, val);
            } else {
                std::memcpy(memoryBase_ + addr, &val, width);
            }
        }
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // LDR (literal PC-relative, 32-bit & 64-bit)
    if ((insn & 0xBF000000u) == 0x18000000u) {
        const bool is64 = (insn & 0x40000000u) != 0;
        const uint32_t rt = insn & 0x1Fu;
        int64_t imm19 = static_cast<int64_t>((insn >> 5) & 0x7FFFFu);
        if (imm19 & (1LL << 18)) imm19 |= ~((1LL << 19) - 1);
        const uint64_t addr = static_cast<uint64_t>(static_cast<int64_t>(curPc) + imm19 * 4);
        const size_t width = is64 ? 8u : 4u;
        if (addr + width > memorySize_) {
            tr << "LDR" << (is64 ? " X" : " W") << rt << ", [PC -> OOB 0x" << std::hex << addr << "]";
            outTrace = tr.str();
            outError = "LDR literal address out of mapped guest arena bounds.";
            state_.halted = true;
            return EngineStatus::MemoryAllocationFailed;
        }
        uint64_t val = 0;
        std::memcpy(&val, memoryBase_ + addr, width);
        if (rt < 31) state_.x[rt] = val;
        tr << "LDR" << (is64 ? " X" : " W") << rt << ", [PC -> 0x" << std::hex << addr << "]";
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // B / BL imm26
    if ((insn & 0x7C000000u) == 0x14000000u) {
        const bool link = (insn & 0x80000000u) != 0;
        int32_t imm26 = static_cast<int32_t>(insn & 0x03FFFFFFu);
        if (imm26 & 0x02000000) imm26 |= static_cast<int32_t>(0xFC000000u);
        if (link) state_.x[30] = curPc + 4;
        const int64_t delta = static_cast<int64_t>(imm26) * 4;
        tr << (link ? "BL" : "B") << " " << (delta >= 0 ? "+" : "") << delta;
        outTrace = tr.str();
        state_.pc = static_cast<uint64_t>(static_cast<int64_t>(curPc) + delta);
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // ADRP / ADR
    if ((insn & 0x1F000000u) == 0x10000000u) {
        const bool isAdrp = (insn & 0x80000000u) != 0;
        const uint32_t rd = insn & 0x1Fu;
        int64_t immlo = (insn >> 29) & 0x3u;
        int64_t immhi = (insn >> 5) & 0x7FFFFu;
        int64_t imm = (immhi << 2) | immlo;
        if (imm & (1LL << 20)) imm |= ~((1LL << 21) - 1);
        uint64_t result = isAdrp
            ? ((curPc & ~0xFFFULL) + (static_cast<uint64_t>(imm) << 12))
            : static_cast<uint64_t>(static_cast<int64_t>(curPc) + imm);
        if (rd < 31) state_.x[rd] = result;
        tr << (isAdrp ? "ADRP" : "ADR") << " X" << rd << ", 0x" << std::hex << result;
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // MOVZ / MOVK (32-bit or 64-bit)
    if ((insn & 0x1F800000u) == 0x12800000u) {
        const bool sf = (insn & 0x80000000u) != 0;
        const uint32_t opc = (insn >> 29) & 0x3u;
        const uint32_t hw = (insn >> 21) & 0x3u;
        const uint64_t imm16 = (insn >> 5) & 0xFFFFu;
        const uint32_t rd = insn & 0x1Fu;
        const uint32_t shift = hw * 16;
        if (opc == 2 || opc == 0) { // MOVZ or MOVN
            uint64_t val = imm16 << shift;
            if (opc == 0) val = ~val;
            if (!sf) val &= 0xFFFFFFFFULL;
            if (rd < 31) state_.x[rd] = val;
            tr << (opc == 2 ? "MOVZ" : "MOVN") << (sf ? " X" : " W") << rd << ", #0x" << std::hex << val;
        } else if (opc == 3) { // MOVK
            if (rd < 31) {
                uint64_t mask = ~(0xFFFFULL << shift);
                uint64_t val = (state_.x[rd] & mask) | (imm16 << shift);
                if (!sf) val &= 0xFFFFFFFFULL;
                state_.x[rd] = val;
            }
            tr << "MOVK" << (sf ? " X" : " W") << rd << ", #0x" << std::hex << imm16 << " LSL #" << std::dec << shift;
        } else {
            tr << "UNIMPLEMENTED (MOV opc=" << opc << ")";
            outTrace = tr.str();
            outError = "Reserved MOV immediate encoding (opc=" + std::to_string(opc) + ")";
            state_.halted = true;
            return EngineStatus::UnimplementedInstruction;
        }
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // ADD / SUB (immediate, basic unshifted or LSL #12)
    if ((insn & 0x1F000000u) == 0x11000000u) {
        const bool sf = (insn & 0x80000000u) != 0;
        const bool isSub = (insn & 0x40000000u) != 0;
        const bool setFlags = (insn & 0x20000000u) != 0;
        const uint32_t sh = (insn >> 22) & 0x1u;
        uint64_t imm12 = (insn >> 10) & 0xFFFu;
        if (sh) imm12 <<= 12;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        const uint64_t lhs = (rn == 31) ? state_.sp : state_.x[rn];
        uint64_t res = isSub ? (lhs - imm12) : (lhs + imm12);
        if (!sf) res &= 0xFFFFFFFFULL;
        if (rd == 31) {
            if (!setFlags) state_.sp = res; // ADDS/SUBS with rd==31 writes XZR/WZR, not SP
        } else {
            state_.x[rd] = res;
        }
        if (setFlags) {
            const uint64_t lhsMasked = sf ? lhs : (lhs & 0xFFFFFFFFULL);
            const uint64_t rhsMasked = sf ? imm12 : (imm12 & 0xFFFFFFFFULL);
            setAddSubFlags(state_.pstate, sf, isSub, lhsMasked, rhsMasked, res);
        }
        tr << (isSub ? (setFlags ? "SUBS" : "SUB") : (setFlags ? "ADDS" : "ADD"))
           << (sf ? " X" : " W") << (rd == 31 ? (setFlags ? "ZR" : "SP") : std::to_string(rd))
           << ", " << (rn == 31 ? "SP" : ("X" + std::to_string(rn))) << ", #0x" << std::hex << imm12;
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // SDIV / UDIV (32/64-bit)
    if ((insn & 0x7FE0F800u) == 0x1AC00800u) {
        const bool sf = (insn & 0x80000000u) != 0;
        const bool isSigned = (insn & 0x00000400u) != 0;
        const uint32_t rm = (insn >> 16) & 0x1Fu;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        uint64_t lhs = (rn < 31) ? state_.x[rn] : 0;
        uint64_t rhs = (rm < 31) ? state_.x[rm] : 0;
        uint64_t res = 0;
        if (sf) {
            if (rhs != 0) {
                if (isSigned) {
                    const int64_t sl = static_cast<int64_t>(lhs);
                    const int64_t sr = static_cast<int64_t>(rhs);
                    res = (sl == INT64_MIN && sr == -1) ? static_cast<uint64_t>(INT64_MIN) : static_cast<uint64_t>(sl / sr);
                } else {
                    res = lhs / rhs;
                }
            }
        } else {
            const uint32_t wl = static_cast<uint32_t>(lhs);
            const uint32_t wr = static_cast<uint32_t>(rhs);
            if (wr != 0) {
                if (isSigned) {
                    const int32_t sl = static_cast<int32_t>(wl);
                    const int32_t sr = static_cast<int32_t>(wr);
                    res = static_cast<uint32_t>((sl == INT32_MIN && sr == -1) ? INT32_MIN : (sl / sr));
                } else {
                    res = wl / wr;
                }
            }
        }
        if (rd < 31) state_.x[rd] = res;
        tr << (isSigned ? "SDIV" : "UDIV") << (sf ? " X" : " W") << rd << ", X" << rn << ", X" << rm;
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // LDRSB / LDRSH (unsigned immediate, sign-extending to 32/64-bit)
    if ((insn & 0xFF800000u) == 0x39800000u || (insn & 0xFF800000u) == 0x79800000u) {
        const bool isHalf = (insn & 0x40000000u) != 0;
        const bool to64 = (insn & 0x00400000u) == 0;
        const uint64_t off = ((insn >> 10) & 0xFFFu) << (isHalf ? 1 : 0);
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rt = insn & 0x1Fu;
        const uint64_t base = (rn == 31) ? state_.sp : state_.x[rn];
        const uint64_t addr = base + off;
        const size_t width = isHalf ? 2u : 1u;
        if (addr > memorySize_ || memorySize_ - addr < width) {
            return failMem(isHalf ? "LDRSH" : "LDRSB", addr, rn, base, static_cast<int64_t>(off), rt);
        }
        int64_t sval = 0;
        if (isHalf) {
            int16_t hv = 0;
            std::memcpy(&hv, memoryBase_ + addr, 2);
            sval = hv;
        } else {
            int8_t bv = 0;
            std::memcpy(&bv, memoryBase_ + addr, 1);
            sval = bv;
        }
        if (rt < 31) {
            state_.x[rt] = to64 ? static_cast<uint64_t>(sval) : static_cast<uint64_t>(static_cast<uint32_t>(sval));
        }
        if (__builtin_expect(wantTrace, 0)) {
            tr << (isHalf ? "LDRSH" : "LDRSB") << (to64 ? " X" : " W") << rt << ", [";
            if (rn == 31) tr << "SP";
            else tr << "X" << rn;
            tr << ", #0x" << std::hex << off << "]";
        }
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // FADD / FSUB / FMUL / FDIV / FMAX / FMIN / FMAXNM / FMINNM (scalar S/D)
    if ((insn & 0xFFA00C00u) == 0x1E200800u && ((insn >> 12) & 0xFu) <= 7u) {
        const bool isD = (insn & 0x00400000u) != 0;
        const uint32_t op = (insn >> 12) & 0x7u;
        const uint32_t rm = (insn >> 16) & 0x1Fu;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        auto compute = [op](double a, double b) -> double {
            switch (op) {
                case 0u: return a * b;
                case 1u: return a / b;
                case 2u: return a + b;
                case 3u: return a - b;
                case 4u: return (std::isnan(a) || std::isnan(b)) ? std::numeric_limits<double>::quiet_NaN() : (a > b ? a : b);
                case 5u: return (std::isnan(a) || std::isnan(b)) ? std::numeric_limits<double>::quiet_NaN() : (a < b ? a : b);
                case 6u: return std::fmax(a, b);
                case 7u: return std::fmin(a, b);
                default: return 0.0;
            }
        };
        if (isD) {
            double a = 0.0, b = 0.0;
            std::memcpy(&a, &state_.v[rn].lo, 8);
            std::memcpy(&b, &state_.v[rm].lo, 8);
            const double r = compute(a, b);
            state_.v[rd].hi = 0;
            std::memcpy(&state_.v[rd].lo, &r, 8);
        } else {
            float a = 0.0f, b = 0.0f;
            const uint32_t al = static_cast<uint32_t>(state_.v[rn].lo);
            const uint32_t bl = static_cast<uint32_t>(state_.v[rm].lo);
            std::memcpy(&a, &al, 4);
            std::memcpy(&b, &bl, 4);
            const float r = static_cast<float>(compute(static_cast<double>(a), static_cast<double>(b)));
            uint32_t rl = 0;
            std::memcpy(&rl, &r, 4);
            state_.v[rd].hi = 0;
            state_.v[rd].lo = rl;
        }
        static const char* kNames[8] = {"FMUL", "FDIV", "FADD", "FSUB", "FMAX", "FMIN", "FMAXNM", "FMINNM"};
        tr << kNames[op] << (isD ? " D" : " S") << rd << ", " << (isD ? "D" : "S") << rn << ", " << (isD ? "D" : "S") << rm;
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // FCMP (scalar S/D with register or #0.0)
    if ((insn & 0xFFA0FC17u) == 0x1E202000u) {
        const bool isD = (insn & 0x00400000u) != 0;
        const bool isZero = (insn & 0x00000008u) != 0;
        const uint32_t rm = (insn >> 16) & 0x1Fu;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        double a = 0.0, b = 0.0;
        if (isD) {
            std::memcpy(&a, &state_.v[rn].lo, 8);
            if (!isZero) std::memcpy(&b, &state_.v[rm].lo, 8);
        } else {
            float fa = 0.0f, fb = 0.0f;
            const uint32_t al = static_cast<uint32_t>(state_.v[rn].lo);
            std::memcpy(&fa, &al, 4);
            a = fa;
            if (!isZero) {
                const uint32_t bl = static_cast<uint32_t>(state_.v[rm].lo);
                std::memcpy(&fb, &bl, 4);
                b = fb;
            }
        }
        uint64_t nzcv = 0;
        if (a != a || b != b) nzcv = 0x30000000ULL;       // unordered: C=1,V=1
        else if (a == b) nzcv = 0x60000000ULL;            // equal: Z=1,C=1
        else if (a < b) nzcv = 0x80000000ULL;             // less: N=1
        else nzcv = 0x20000000ULL;                        // greater: C=1
        state_.pstate = (state_.pstate & ~0xF0000000ULL) | nzcv;
        if (__builtin_expect(wantTrace, 0)) {
            tr << "FCMP " << (isD ? "D" : "S") << rn << ", ";
            if (isZero) tr << "#0.0";
            else tr << (isD ? "D" : "S") << rm;
        }
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // SCVTF / UCVTF (scalar GPR -> S/D)
    if ((insn & 0x7FBEFC00u) == 0x1E220000u) {
        const bool sf = (insn & 0x80000000u) != 0;
        const bool isD = (insn & 0x00400000u) != 0;
        const bool isUnsigned = (insn & 0x00010000u) != 0;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        const uint64_t raw = (rn < 31) ? state_.x[rn] : 0;
        double val = 0.0;
        if (sf) {
            val = isUnsigned ? static_cast<double>(raw) : static_cast<double>(static_cast<int64_t>(raw));
        } else {
            val = isUnsigned ? static_cast<double>(static_cast<uint32_t>(raw)) : static_cast<double>(static_cast<int32_t>(raw));
        }
        state_.v[rd].hi = 0;
        if (isD) {
            std::memcpy(&state_.v[rd].lo, &val, 8);
        } else {
            const float fv = static_cast<float>(val);
            uint32_t fl = 0;
            std::memcpy(&fl, &fv, 4);
            state_.v[rd].lo = fl;
        }
        tr << (isUnsigned ? "UCVTF" : "SCVTF") << (isD ? " D" : " S") << rd << ", " << (sf ? "X" : "W") << rn;
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // FCVT{N,P,M,Z,A}{S,U} (scalar S/D -> GPR; fixes FCVTNS W8, S10 = 0x1e200148)
    if ((insn & 0x7FA0FC00u) == 0x1E200000u) {
        const uint32_t rmode = (insn >> 19) & 0x3u;
        const uint32_t opc = (insn >> 16) & 0x7u;
        const bool isIntConv = (opc == 0u || opc == 1u) || (rmode == 0u && (opc == 4u || opc == 5u));
        if (isIntConv) {
            const bool sf = (insn & 0x80000000u) != 0;
            const bool isD = (insn & 0x00400000u) != 0;
            const bool isUnsigned = (opc & 1u) != 0;
            const uint32_t rn = (insn >> 5) & 0x1Fu;
            const uint32_t rd = insn & 0x1Fu;
            double val = 0.0;
            if (isD) {
                std::memcpy(&val, &state_.v[rn].lo, 8);
            } else {
                float fv = 0.0f;
                const uint32_t fl = static_cast<uint32_t>(state_.v[rn].lo);
                std::memcpy(&fv, &fl, 4);
                val = fv;
            }
            const char* mnem = "FCVTZS";
            if (opc >= 4u) {
                val = std::round(val);
                mnem = isUnsigned ? "FCVTAU" : "FCVTAS";
            } else if (rmode == 0u) {
                val = std::rint(val);
                mnem = isUnsigned ? "FCVTNU" : "FCVTNS";
            } else if (rmode == 1u) {
                val = std::ceil(val);
                mnem = isUnsigned ? "FCVTPU" : "FCVTPS";
            } else if (rmode == 2u) {
                val = std::floor(val);
                mnem = isUnsigned ? "FCVTMU" : "FCVTMS";
            } else {
                val = std::trunc(val);
                mnem = isUnsigned ? "FCVTZU" : "FCVTZS";
            }
            uint64_t out = 0;
            if (val == val) {
                if (isUnsigned) {
                    if (val <= 0.0) out = 0ULL;
                    else if (sf) out = (val >= 18446744073709551616.0) ? UINT64_MAX : static_cast<uint64_t>(val);
                    else out = (val >= 4294967295.0) ? 0xFFFFFFFFULL : static_cast<uint64_t>(static_cast<uint32_t>(val));
                } else {
                    if (sf) {
                        const int64_t sv = (val >= 9223372036854775808.0) ? INT64_MAX :
                            (val <= -9223372036854775808.0 ? INT64_MIN : static_cast<int64_t>(val));
                        out = static_cast<uint64_t>(sv);
                    } else {
                        const int32_t sv = (val >= 2147483647.0) ? INT32_MAX :
                            (val <= -2147483648.0 ? INT32_MIN : static_cast<int32_t>(val));
                        out = static_cast<uint32_t>(sv);
                    }
                }
            }
            if (!sf) out &= 0xFFFFFFFFULL;
            if (rd < 31) state_.x[rd] = out;
            tr << mnem << (sf ? " X" : " W") << rd << ", " << (isD ? "D" : "S") << rn;
            outTrace = tr.str();
            state_.pc += 4;
            state_.instructionsExecuted++;
            return EngineStatus::Ok;
        }
    }

    // SCVTF / UCVTF / FCVTZS / FCVTZU (fixed-point scalar GPR <-> S/D)
    if ((insn & 0x7FBE0000u) == 0x1E020000u || (insn & 0x7FBE0000u) == 0x1E180000u) {
        const bool isToInt = (insn & 0x00100000u) != 0;
        const bool sf = (insn & 0x80000000u) != 0;
        const bool isD = (insn & 0x00400000u) != 0;
        const bool isUnsigned = (insn & 0x00010000u) != 0;
        const uint32_t scale = (insn >> 10) & 0x3Fu;
        const uint32_t fbits = 64u - scale;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        if (fbits >= 1u && fbits <= (sf ? 64u : 32u)) {
            const double factor = std::ldexp(1.0, static_cast<int>(fbits));
            if (!isToInt) {
                const uint64_t raw = (rn < 31) ? state_.x[rn] : 0;
                double val = 0.0;
                if (sf) val = isUnsigned ? static_cast<double>(raw) : static_cast<double>(static_cast<int64_t>(raw));
                else val = isUnsigned ? static_cast<double>(static_cast<uint32_t>(raw)) : static_cast<double>(static_cast<int32_t>(raw));
                val /= factor;
                state_.v[rd].hi = 0;
                if (isD) std::memcpy(&state_.v[rd].lo, &val, 8);
                else {
                    const float fv = static_cast<float>(val);
                    uint32_t fl = 0; std::memcpy(&fl, &fv, 4); state_.v[rd].lo = fl;
                }
            } else {
                double val = 0.0;
                if (isD) std::memcpy(&val, &state_.v[rn].lo, 8);
                else {
                    float fv = 0.0f; const uint32_t fl = static_cast<uint32_t>(state_.v[rn].lo);
                    std::memcpy(&fv, &fl, 4); val = fv;
                }
                val = std::trunc(val * factor);
                uint64_t out = 0;
                if (val == val) {
                    if (isUnsigned) {
                        out = (val <= 0.0) ? 0ULL :
                            (sf ? (val >= 18446744073709551616.0 ? UINT64_MAX : static_cast<uint64_t>(val))
                                : (val >= 4294967295.0 ? 0xFFFFFFFFULL : static_cast<uint64_t>(static_cast<uint32_t>(val))));
                    } else {
                        out = sf ? static_cast<uint64_t>(val >= 9223372036854775808.0 ? INT64_MAX :
                                   (val <= -9223372036854775808.0 ? INT64_MIN : static_cast<int64_t>(val)))
                                 : static_cast<uint32_t>(val >= 2147483647.0 ? INT32_MAX :
                                   (val <= -2147483648.0 ? INT32_MIN : static_cast<int32_t>(val)));
                    }
                }
                if (!sf) out &= 0xFFFFFFFFULL;
                if (rd < 31) state_.x[rd] = out;
            }
            tr << (isToInt ? (isUnsigned ? "FCVTZU_FX" : "FCVTZS_FX") : (isUnsigned ? "UCVTF_FX" : "SCVTF_FX"));
            outTrace = tr.str();
            state_.pc += 4;
            state_.instructionsExecuted++;
            return EngineStatus::Ok;
        }
    }

    // FCCMP / FCCMPE (scalar S/D floating-point conditional compare)
    if ((insn & 0xFFA00C00u) == 0x1E200400u) {
        const bool isD = (insn & 0x00400000u) != 0;
        const uint32_t rm = (insn >> 16) & 0x1Fu;
        const uint32_t cond = (insn >> 12) & 0xFu;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint64_t nzcvImm = static_cast<uint64_t>(insn & 0xFu) << 28;
        uint64_t nzcv = nzcvImm;
        if (evalCond(state_.pstate, cond)) {
            double a = 0.0, b = 0.0;
            if (isD) {
                std::memcpy(&a, &state_.v[rn].lo, 8);
                std::memcpy(&b, &state_.v[rm].lo, 8);
            } else {
                float fa = 0.0f, fb = 0.0f;
                uint32_t al = static_cast<uint32_t>(state_.v[rn].lo);
                uint32_t bl = static_cast<uint32_t>(state_.v[rm].lo);
                std::memcpy(&fa, &al, 4); std::memcpy(&fb, &bl, 4);
                a = fa; b = fb;
            }
            if (a != a || b != b) nzcv = 0x30000000ULL;
            else if (a == b) nzcv = 0x60000000ULL;
            else if (a < b) nzcv = 0x80000000ULL;
            else nzcv = 0x20000000ULL;
        }
        state_.pstate = (state_.pstate & ~0xF0000000ULL) | nzcv;
        tr << "FCCMP " << (isD ? "D" : "S") << rn << ", " << (isD ? "D" : "S") << rm << ", cond=" << cond;
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // FNMUL (scalar S/D)
    if ((insn & 0xFFA0FC00u) == 0x1E208800u) {
        const bool isD = (insn & 0x00400000u) != 0;
        const uint32_t rm = (insn >> 16) & 0x1Fu;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        state_.v[rd].hi = 0;
        if (isD) {
            double a = 0.0, b = 0.0;
            std::memcpy(&a, &state_.v[rn].lo, 8); std::memcpy(&b, &state_.v[rm].lo, 8);
            const double r = -(a * b);
            std::memcpy(&state_.v[rd].lo, &r, 8);
        } else {
            float a = 0.0f, b = 0.0f;
            uint32_t al = static_cast<uint32_t>(state_.v[rn].lo);
            uint32_t bl = static_cast<uint32_t>(state_.v[rm].lo);
            std::memcpy(&a, &al, 4); std::memcpy(&b, &bl, 4);
            const float r = -(a * b);
            uint32_t rl = 0; std::memcpy(&rl, &r, 4);
            state_.v[rd].lo = rl;
        }
        tr << "FNMUL " << (isD ? "D" : "S") << rd << ", " << (isD ? "D" : "S") << rn << ", " << (isD ? "D" : "S") << rm;
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // FCVT (scalar S <-> D)
    if ((insn & 0xFFFFFC00u) == 0x1E22C000u || (insn & 0xFFFFFC00u) == 0x1E624000u) {
        const bool sToD = (insn & 0x00400000u) == 0;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        state_.v[rd].hi = 0;
        if (sToD) {
            float fv = 0.0f;
            const uint32_t fl = static_cast<uint32_t>(state_.v[rn].lo);
            std::memcpy(&fv, &fl, 4);
            const double dv = static_cast<double>(fv);
            std::memcpy(&state_.v[rd].lo, &dv, 8);
            tr << "FCVT D" << rd << ", S" << rn;
        } else {
            double dv = 0.0;
            std::memcpy(&dv, &state_.v[rn].lo, 8);
            const float fv = static_cast<float>(dv);
            uint32_t fl = 0;
            std::memcpy(&fl, &fv, 4);
            state_.v[rd].lo = fl;
            tr << "FCVT S" << rd << ", D" << rn;
        }
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // FCSEL (scalar S/D floating-point conditional select)
    if ((insn & 0xFFA00C00u) == 0x1E200C00u) {
        const bool isD = (insn & 0x00400000u) != 0;
        const uint32_t rm = (insn >> 16) & 0x1Fu;
        const uint32_t cond = (insn >> 12) & 0xFu;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        const uint32_t src = evalCond(state_.pstate, cond) ? rn : rm;
        state_.v[rd].hi = 0;
        state_.v[rd].lo = isD ? state_.v[src].lo : (state_.v[src].lo & 0xFFFFFFFFULL);
        tr << "FCSEL " << (isD ? "D" : "S") << rd << ", " << (isD ? "D" : "S") << rn
           << ", " << (isD ? "D" : "S") << rm << ", cond=" << cond;
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // FMADD / FMSUB / FNMADD / FNMSUB (scalar S/D)
    if ((insn & 0xFF800000u) == 0x1F000000u) {
        const bool isD = (insn & 0x00400000u) != 0;
        const bool o1 = (insn & 0x00200000u) != 0;
        const bool o0 = (insn & 0x00008000u) != 0;
        const uint32_t rm = (insn >> 16) & 0x1Fu;
        const uint32_t ra = (insn >> 10) & 0x1Fu;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        auto evalFma = [o1, o0](double a, double n, double m) -> double {
            if (!o1 && !o0) return a + n * m;
            if (!o1 && o0)  return a - n * m;
            if (o1 && !o0)  return -a - n * m;
            return -a + n * m;
        };
        if (isD) {
            double a = 0.0, n = 0.0, m = 0.0;
            std::memcpy(&a, &state_.v[ra].lo, 8);
            std::memcpy(&n, &state_.v[rn].lo, 8);
            std::memcpy(&m, &state_.v[rm].lo, 8);
            const double r = evalFma(a, n, m);
            state_.v[rd].hi = 0;
            std::memcpy(&state_.v[rd].lo, &r, 8);
        } else {
            float a = 0.0f, n = 0.0f, m = 0.0f;
            const uint32_t al = static_cast<uint32_t>(state_.v[ra].lo);
            const uint32_t nl = static_cast<uint32_t>(state_.v[rn].lo);
            const uint32_t ml = static_cast<uint32_t>(state_.v[rm].lo);
            std::memcpy(&a, &al, 4);
            std::memcpy(&n, &nl, 4);
            std::memcpy(&m, &ml, 4);
            const float r = static_cast<float>(evalFma(a, n, m));
            uint32_t rl = 0;
            std::memcpy(&rl, &r, 4);
            state_.v[rd].hi = 0;
            state_.v[rd].lo = rl;
        }
        tr << "FMA(o1=" << o1 << ",o0=" << o0 << ")" << (isD ? " D" : " S") << rd;
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // FABS / FNEG / FSQRT (scalar S/D)
    if ((insn & 0xFFBFFC00u) == 0x1E20C000u ||
        (insn & 0xFFBFFC00u) == 0x1E214000u ||
        (insn & 0xFFBFFC00u) == 0x1E21C000u) {
        const bool isD = (insn & 0x00400000u) != 0;
        const uint32_t opc = (insn >> 15) & 0x3u;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        auto fn = [opc](double x) -> double {
            if (opc == 1u) return std::fabs(x);
            if (opc == 2u) return -x;
            return std::sqrt(x);
        };
        state_.v[rd].hi = 0;
        if (isD) {
            double x = 0.0;
            std::memcpy(&x, &state_.v[rn].lo, 8);
            const double r = fn(x);
            std::memcpy(&state_.v[rd].lo, &r, 8);
        } else {
            float x = 0.0f;
            const uint32_t xl = static_cast<uint32_t>(state_.v[rn].lo);
            std::memcpy(&x, &xl, 4);
            const float r = static_cast<float>(fn(x));
            uint32_t rl = 0;
            std::memcpy(&rl, &r, 4);
            state_.v[rd].lo = rl;
        }
        tr << (opc == 1u ? "FABS" : (opc == 2u ? "FNEG" : "FSQRT")) << (isD ? " D" : " S") << rd << ", " << (isD ? "D" : "S") << rn;
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // FRINTN / FRINTP / FRINTM / FRINTZ / FRINTA / FRINTX / FRINTI (scalar S/D)
    if ((insn & 0xFFBC7C00u) == 0x1E244000u && ((insn >> 15) & 0x7u) != 5u) {
        const bool isD = (insn & 0x00400000u) != 0;
        const uint32_t opc = (insn >> 15) & 0x7u;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        auto fn = [opc](double x) -> double {
            switch (opc) {
                case 0u: return std::rint(x);
                case 1u: return std::ceil(x);
                case 2u: return std::floor(x);
                case 3u: return std::trunc(x);
                case 4u: return std::round(x);
                case 6u: return std::rint(x);
                case 7u: return std::rint(x);
                default: return x;
            }
        };
        state_.v[rd].hi = 0;
        if (isD) {
            double x = 0.0;
            std::memcpy(&x, &state_.v[rn].lo, 8);
            const double r = fn(x);
            std::memcpy(&state_.v[rd].lo, &r, 8);
        } else {
            float x = 0.0f;
            const uint32_t xl = static_cast<uint32_t>(state_.v[rn].lo);
            std::memcpy(&x, &xl, 4);
            const float r = static_cast<float>(fn(x));
            uint32_t rl = 0;
            std::memcpy(&rl, &r, 4);
            state_.v[rd].lo = rl;
        }
        tr << "FRINT" << opc << (isD ? " D" : " S") << rd << ", " << (isD ? "D" : "S") << rn;
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // CCMP / CCMN (register & immediate)
    if ((insn & 0x3FE00410u) == 0x3A400000u) {
        const bool sf = (insn & 0x80000000u) != 0;
        const bool isSub = (insn & 0x40000000u) != 0;
        const bool isImm = (insn & 0x00000800u) != 0;
        const uint32_t cond = (insn >> 12) & 0xFu;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t nzcv = insn & 0xFu;
        if (evalCond(state_.pstate, cond)) {
            uint64_t lhs = (rn < 31) ? state_.x[rn] : 0;
            uint64_t rhs = isImm ? ((insn >> 16) & 0x1Fu) : ((((insn >> 16) & 0x1Fu) < 31) ? state_.x[(insn >> 16) & 0x1Fu] : 0);
            if (!sf) { lhs &= 0xFFFFFFFFULL; rhs &= 0xFFFFFFFFULL; }
            uint64_t res = isSub ? (lhs - rhs) : (lhs + rhs);
            if (!sf) res &= 0xFFFFFFFFULL;
            setAddSubFlags(state_.pstate, sf, isSub, lhs, rhs, res);
        } else {
            state_.pstate = (state_.pstate & ~0xF0000000ULL) | (static_cast<uint64_t>(nzcv) << 28);
        }
        tr << (isSub ? "CCMP" : "CCMN") << (isImm ? " (imm)" : " (reg)") << " cond=" << cond;
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // LSLV / LSRV / ASRV / RORV
    if ((insn & 0x7FE0F000u) == 0x1AC02000u) {
        const bool sf = (insn & 0x80000000u) != 0;
        const uint32_t op2 = (insn >> 10) & 0x3u;
        const uint32_t rm = (insn >> 16) & 0x1Fu;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        const uint32_t maxBits = sf ? 64u : 32u;
        const uint32_t sh = static_cast<uint32_t>(((rm < 31) ? state_.x[rm] : 0) % maxBits);
        uint64_t lhs = (rn < 31) ? state_.x[rn] : 0;
        if (!sf) lhs &= 0xFFFFFFFFULL;
        uint64_t res = lhs;
        if (op2 == 0u) res = lhs << sh;
        else if (op2 == 1u) res = lhs >> sh;
        else if (op2 == 2u) res = sf ? static_cast<uint64_t>(static_cast<int64_t>(lhs) >> sh) : static_cast<uint64_t>(static_cast<uint32_t>(static_cast<int32_t>(lhs) >> sh));
        else if (sh != 0u) res = (lhs >> sh) | (lhs << (maxBits - sh));
        if (!sf) res &= 0xFFFFFFFFULL;
        if (rd < 31) state_.x[rd] = res;
        static const char* kShNames[4] = {"LSLV", "LSRV", "ASRV", "RORV"};
        tr << kShNames[op2] << (sf ? " X" : " W") << rd << ", X" << rn << ", X" << rm;
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // EXTR (extract register / ROR immediate)
    if ((insn & 0x7FA00000u) == 0x13800000u) {
        const bool sf = (insn & 0x80000000u) != 0;
        const uint32_t rm = (insn >> 16) & 0x1Fu;
        const uint32_t lsb = (insn >> 10) & 0x3Fu;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        const uint32_t maxBits = sf ? 64u : 32u;
        if (lsb < maxBits) {
            uint64_t hi = (rn < 31) ? state_.x[rn] : 0;
            uint64_t lo = (rm < 31) ? state_.x[rm] : 0;
            if (!sf) { hi &= 0xFFFFFFFFULL; lo &= 0xFFFFFFFFULL; }
            uint64_t res = (lsb == 0u) ? lo : ((lo >> lsb) | (hi << (maxBits - lsb)));
            if (!sf) res &= 0xFFFFFFFFULL;
            if (rd < 31) state_.x[rd] = res;
            tr << "EXTR" << (sf ? " X" : " W") << rd << ", X" << rn << ", X" << rm << ", #" << lsb;
            outTrace = tr.str();
            state_.pc += 4;
            state_.instructionsExecuted++;
            return EngineStatus::Ok;
        }
    }

    // CLZ / RBIT / REV (data processing 1-source)
    if ((insn & 0x7FFFFC00u) == 0x5AC01000u) {
        const bool sf = (insn & 0x80000000u) != 0;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        uint64_t val = (rn < 31) ? state_.x[rn] : 0;
        uint64_t res = sf ? (val == 0 ? 64ULL : static_cast<uint64_t>(__builtin_clzll(val)))
                          : ((val & 0xFFFFFFFFULL) == 0 ? 32ULL : static_cast<uint64_t>(__builtin_clz(static_cast<uint32_t>(val))));
        if (rd < 31) state_.x[rd] = res;
        tr << "CLZ" << (sf ? " X" : " W") << rd << ", X" << rn;
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // SMADDL / UMADDL / SMSUBL / UMSUBL (32x32->64)
    if ((insn & 0xFF200000u) == 0x9B200000u) {
        const bool isUnsigned = (insn & 0x00800000u) != 0;
        const bool isSub = (insn & 0x00008000u) != 0;
        const uint32_t rm = (insn >> 16) & 0x1Fu;
        const uint32_t ra = (insn >> 10) & 0x1Fu;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        const uint64_t va = (ra < 31) ? state_.x[ra] : 0;
        const uint64_t vn = (rn < 31) ? state_.x[rn] : 0;
        const uint64_t vm = (rm < 31) ? state_.x[rm] : 0;
        uint64_t prod = isUnsigned
            ? (static_cast<uint64_t>(static_cast<uint32_t>(vn)) * static_cast<uint64_t>(static_cast<uint32_t>(vm)))
            : static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(vn)) * static_cast<int64_t>(static_cast<int32_t>(vm)));
        if (rd < 31) state_.x[rd] = isSub ? (va - prod) : (va + prod);
        tr << (isUnsigned ? (isSub ? "UMSUBL" : "UMADDL") : (isSub ? "SMSUBL" : "SMADDL")) << " X" << rd;
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // SMULH (signed 64x64 -> high 64 bits; fixes trap 0x9b4c7d6c at PC=0x34698)
    if ((insn & 0xFFE0FC00u) == 0x9B407C00u) {
        const uint32_t rm = (insn >> 16) & 0x1Fu;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        const int64_t vn = static_cast<int64_t>((rn < 31) ? state_.x[rn] : 0ULL);
        const int64_t vm = static_cast<int64_t>((rm < 31) ? state_.x[rm] : 0ULL);
        uint64_t hi = 0;
#if defined(__SIZEOF_INT128__)
        const __int128 prod = static_cast<__int128>(vn) * static_cast<__int128>(vm);
        hi = static_cast<uint64_t>(static_cast<unsigned __int128>(prod) >> 64);
#else
        const uint64_t ua = static_cast<uint64_t>(vn);
        const uint64_t ub = static_cast<uint64_t>(vm);
        const uint64_t aLo = ua & 0xFFFFFFFFULL, aHi = ua >> 32;
        const uint64_t bLo = ub & 0xFFFFFFFFULL, bHi = ub >> 32;
        const uint64_t p0 = aLo * bLo;
        const uint64_t p1 = aLo * bHi;
        const uint64_t p2 = aHi * bLo;
        const uint64_t p3 = aHi * bHi;
        const uint64_t mid = (p0 >> 32) + (p1 & 0xFFFFFFFFULL) + (p2 & 0xFFFFFFFFULL);
        uint64_t uhi = p3 + (p1 >> 32) + (p2 >> 32) + (mid >> 32);
        if (vn < 0) uhi -= ub;
        if (vm < 0) uhi -= ua;
        hi = uhi;
#endif
        if (rd < 31) state_.x[rd] = hi;
        tr << "SMULH X" << rd << ", X" << rn << ", X" << rm;
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // UMULH (unsigned 64x64 -> high 64 bits)
    if ((insn & 0xFFE0FC00u) == 0x9BC07C00u) {
        const uint32_t rm = (insn >> 16) & 0x1Fu;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        const uint64_t vn = (rn < 31) ? state_.x[rn] : 0ULL;
        const uint64_t vm = (rm < 31) ? state_.x[rm] : 0ULL;
        uint64_t hi = 0;
#if defined(__SIZEOF_INT128__)
        const unsigned __int128 prod = static_cast<unsigned __int128>(vn) * static_cast<unsigned __int128>(vm);
        hi = static_cast<uint64_t>(prod >> 64);
#else
        const uint64_t aLo = vn & 0xFFFFFFFFULL, aHi = vn >> 32;
        const uint64_t bLo = vm & 0xFFFFFFFFULL, bHi = vm >> 32;
        const uint64_t p0 = aLo * bLo;
        const uint64_t p1 = aLo * bHi;
        const uint64_t p2 = aHi * bLo;
        const uint64_t p3 = aHi * bHi;
        const uint64_t mid = (p0 >> 32) + (p1 & 0xFFFFFFFFULL) + (p2 & 0xFFFFFFFFULL);
        hi = p3 + (p1 >> 32) + (p2 >> 32) + (mid >> 32);
#endif
        if (rd < 31) state_.x[rd] = hi;
        tr << "UMULH X" << rd << ", X" << rn << ", X" << rm;
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // CLS (count leading sign bits, 32/64-bit)
    if ((insn & 0x7FFFFC00u) == 0x5AC01400u) {
        const bool sf = (insn & 0x80000000u) != 0;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        uint64_t res = 0;
        if (sf) {
            const uint64_t v = (rn < 31) ? state_.x[rn] : 0ULL;
            const uint64_t shifted = (v & (1ULL << 63)) ? (~v) : v;
            res = (shifted == 0) ? 63ULL : (static_cast<uint64_t>(__builtin_clzll(shifted)) - 1ULL);
        } else {
            const uint32_t v = static_cast<uint32_t>((rn < 31) ? state_.x[rn] : 0ULL);
            const uint32_t shifted = (v & 0x80000000u) ? (~v) : v;
            res = (shifted == 0) ? 31ULL : (static_cast<uint64_t>(__builtin_clz(shifted)) - 1ULL);
        }
        if (rd < 31) state_.x[rd] = res;
        tr << "CLS" << (sf ? " X" : " W") << rd << ", " << (sf ? "X" : "W") << rn;
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // ADC / ADCS / SBC / SBCS (32/64-bit add/sub with carry)
    if ((insn & 0x1FE0FC00u) == 0x1A000000u) {
        const bool sf = (insn & 0x80000000u) != 0;
        const bool isSub = (insn & 0x40000000u) != 0;
        const bool setFlags = (insn & 0x20000000u) != 0;
        const uint32_t rm = (insn >> 16) & 0x1Fu;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        const uint64_t mask = sf ? ~0ULL : 0xFFFFFFFFULL;
        const uint64_t signMask = sf ? (1ULL << 63) : (1ULL << 31);
        const uint64_t lhs = ((rn < 31) ? state_.x[rn] : 0ULL) & mask;
        const uint64_t rawRhs = ((rm < 31) ? state_.x[rm] : 0ULL) & mask;
        const uint64_t rhs = (isSub ? ~rawRhs : rawRhs) & mask;
        const uint64_t carryIn = ((state_.pstate >> 29) & 1ULL);
        const uint64_t s1 = (lhs + rhs) & mask;
        const bool c1 = s1 < lhs;
        const uint64_t res = (s1 + carryIn) & mask;
        const bool c2 = res < s1;
        if (rd < 31) state_.x[rd] = res;
        if (setFlags) {
            const uint64_t nBit = (res & signMask) ? 1ULL : 0ULL;
            const uint64_t zBit = (res == 0) ? 1ULL : 0ULL;
            const uint64_t cBit = (c1 || c2) ? 1ULL : 0ULL;
            const uint64_t vBit = ((~(lhs ^ rhs) & (lhs ^ res)) & signMask) ? 1ULL : 0ULL;
            state_.pstate = (state_.pstate & ~0xF0000000ULL) | (nBit << 31) | (zBit << 30) | (cBit << 29) | (vBit << 28);
        }
        tr << (isSub ? (setFlags ? "SBCS" : "SBC") : (setFlags ? "ADCS" : "ADC"))
           << (sf ? " X" : " W") << rd << ", X" << rn << ", X" << rm;
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // PRFM (prefetch memory hint — architectural no-op)
    if ((insn & 0xFFC00000u) == 0xF9800000u ||
        (insn & 0xFFE00C00u) == 0xF8A00800u ||
        (insn & 0xFF000000u) == 0xD8000000u) {
        tr << "PRFM (hint no-op)";
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // LSE Atomics: SWP / SWPB / SWPH / SWP* (single-threaded guest arena)
    if ((insn & 0x3F20FC00u) == 0x38208000u) {
        const uint32_t size = (insn >> 30) & 0x3u;
        const size_t width = size_t{1} << size;
        const uint32_t rs = (insn >> 16) & 0x1Fu;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rt = insn & 0x1Fu;
        const uint64_t addr = (rn == 31) ? state_.sp : state_.x[rn];
        if (addr > memorySize_ || memorySize_ - addr < width) {
            return failMem("SWP", addr, rn, addr, 0, rt);
        }
        uint64_t oldVal = 0;
        std::memcpy(&oldVal, memoryBase_ + addr, width);
        const uint64_t newVal = (rs < 31) ? state_.x[rs] : 0ULL;
        if (__builtin_expect(addr < 0x1000ULL, 0)) {
            recordNullWrite(curPc, addr, newVal);
        } else {
            std::memcpy(memoryBase_ + addr, &newVal, width);
        }
        if (rt < 31) state_.x[rt] = oldVal;
        tr << "SWP(sz=" << width << ")";
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // LSE Atomics: LDADD / LDCLR / LDEOR / LDSET / LDSMAX / LDSMIN / LDUMAX / LDUMIN
    if ((insn & 0x3F208C00u) == 0x38200000u) {
        const uint32_t size = (insn >> 30) & 0x3u;
        const size_t width = size_t{1} << size;
        const uint32_t rs = (insn >> 16) & 0x1Fu;
        const uint32_t opc = (insn >> 12) & 0x7u;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rt = insn & 0x1Fu;
        const uint64_t addr = (rn == 31) ? state_.sp : state_.x[rn];
        if (addr > memorySize_ || memorySize_ - addr < width) {
            return failMem("LSE", addr, rn, addr, 0, rt);
        }
        const uint64_t mask = (width == 8u) ? ~0ULL : ((1ULL << (width * 8u)) - 1ULL);
        uint64_t oldVal = 0;
        std::memcpy(&oldVal, memoryBase_ + addr, width);
        const uint64_t arg = ((rs < 31) ? state_.x[rs] : 0ULL) & mask;
        const auto signExt = [width](uint64_t v) -> int64_t {
            const int sh = 64 - static_cast<int>(width * 8u);
            return static_cast<int64_t>(v << sh) >> sh;
        };
        uint64_t newVal = oldVal;
        switch (opc) {
            case 0u: newVal = oldVal + arg; break; // LDADD
            case 1u: newVal = oldVal & ~arg; break; // LDCLR
            case 2u: newVal = oldVal ^ arg; break; // LDEOR
            case 3u: newVal = oldVal | arg; break; // LDSET
            case 4u: newVal = (signExt(oldVal) > signExt(arg)) ? oldVal : arg; break; // LDSMAX
            case 5u: newVal = (signExt(oldVal) < signExt(arg)) ? oldVal : arg; break; // LDSMIN
            case 6u: newVal = (oldVal > arg) ? oldVal : arg; break; // LDUMAX
            case 7u: newVal = (oldVal < arg) ? oldVal : arg; break; // LDUMIN
            default: break;
        }
        newVal &= mask;
        if (__builtin_expect(addr < 0x1000ULL, 0)) {
            recordNullWrite(curPc, addr, newVal);
        } else {
            std::memcpy(memoryBase_ + addr, &newVal, width);
        }
        if (rt < 31) state_.x[rt] = oldVal;
        tr << "LDATOMIC(op=" << opc << ", sz=" << width << ")";
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // LSE Atomics: CAS / CASB / CASH / CAS* (single-threaded compare-and-swap)
    if ((insn & 0x3FA07C00u) == 0x08A07C00u) {
        const uint32_t size = (insn >> 30) & 0x3u;
        const size_t width = size_t{1} << size;
        const uint32_t rs = (insn >> 16) & 0x1Fu;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rt = insn & 0x1Fu;
        const uint64_t addr = (rn == 31) ? state_.sp : state_.x[rn];
        if (addr > memorySize_ || memorySize_ - addr < width) {
            return failMem("CAS", addr, rn, addr, 0, rt);
        }
        const uint64_t mask = (width == 8u) ? ~0ULL : ((1ULL << (width * 8u)) - 1ULL);
        uint64_t oldVal = 0;
        std::memcpy(&oldVal, memoryBase_ + addr, width);
        const uint64_t cmpVal = ((rs < 31) ? state_.x[rs] : 0ULL) & mask;
        const uint64_t newVal = ((rt < 31) ? state_.x[rt] : 0ULL) & mask;
        if (oldVal == cmpVal) {
            if (__builtin_expect(addr < 0x1000ULL, 0)) {
                recordNullWrite(curPc, addr, newVal);
            } else {
                std::memcpy(memoryBase_ + addr, &newVal, width);
            }
        }
        if (rs < 31) state_.x[rs] = oldVal;
        tr << "CAS(sz=" << width << ")";
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // LDPSW (signed 32-bit word pair load -> 64-bit)
    if ((insn & 0xFE400000u) == 0x68400000u) {
        const uint32_t mode = (insn >> 23) & 0x3u;
        if (mode == 1u || mode == 2u || mode == 3u) {
            int64_t imm7 = static_cast<int64_t>((insn >> 15) & 0x7Fu);
            if (imm7 & (1LL << 6)) imm7 |= ~((1LL << 7) - 1);
            const int64_t off = imm7 * 4;
            const uint32_t rt2 = (insn >> 10) & 0x1Fu;
            const uint32_t rn = (insn >> 5) & 0x1Fu;
            const uint32_t rt = insn & 0x1Fu;
            const uint64_t base = (rn == 31) ? state_.sp : state_.x[rn];
            const uint64_t addr = (mode == 1u) ? base : static_cast<uint64_t>(static_cast<int64_t>(base) + off);
            if (addr > memorySize_ || memorySize_ - addr < 8u) {
                return failMem("LDPSW", addr, rn, base, (mode == 1u) ? 0 : off, rt);
            }
            int32_t v1 = 0, v2 = 0;
            std::memcpy(&v1, memoryBase_ + addr, 4);
            std::memcpy(&v2, memoryBase_ + addr + 4, 4);
            if (rt < 31) state_.x[rt] = static_cast<uint64_t>(static_cast<int64_t>(v1));
            if (rt2 < 31) state_.x[rt2] = static_cast<uint64_t>(static_cast<int64_t>(v2));
            if (mode == 1u || mode == 3u) {
                const uint64_t updated = static_cast<uint64_t>(static_cast<int64_t>(base) + off);
                if (rn == 31) state_.sp = updated; else state_.x[rn] = updated;
            }
            tr << "LDPSW X" << rt << ", X" << rt2;
            outTrace = tr.str();
            state_.pc += 4;
            state_.instructionsExecuted++;
            return EngineStatus::Ok;
        }
    }

    // LDURB / STURB / LDURH / STURH (unscaled signed 9-bit)
    if ((insn & 0xBFA00C00u) == 0x38000000u) {
        const bool isHalf = (insn & 0x40000000u) != 0;
        const bool isLoad = (insn & 0x00400000u) != 0;
        int64_t imm9 = static_cast<int64_t>((insn >> 12) & 0x1FFu);
        if (imm9 & (1LL << 8)) imm9 |= ~((1LL << 9) - 1);
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rt = insn & 0x1Fu;
        const uint64_t base = (rn == 31) ? state_.sp : state_.x[rn];
        const uint64_t addr = static_cast<uint64_t>(static_cast<int64_t>(base) + imm9);
        const size_t width = isHalf ? 2u : 1u;
        if (addr > memorySize_ || memorySize_ - addr < width) {
            return failMem(isLoad ? (isHalf ? "LDURH" : "LDURB") : (isHalf ? "STURH" : "STURB"), addr, rn, base, imm9, rt);
        }
        if (isLoad) {
            uint64_t v = 0;
            std::memcpy(&v, memoryBase_ + addr, width);
            if (rt < 31) state_.x[rt] = v;
        } else {
            const uint64_t v = (rt < 31) ? state_.x[rt] : 0;
            if (__builtin_expect(addr < 0x1000ULL, 0)) {
                recordNullWrite(curPc, addr, v);
            } else {
                std::memcpy(memoryBase_ + addr, &v, width);
            }
        }
        tr << (isLoad ? "LDUR" : "STUR") << (isHalf ? "H" : "B") << " W" << rt;
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // LDURSB / LDURSH / LDURSW (unscaled signed 9-bit, opc=10 -> 64-bit, opc=11 -> 32-bit)
    if ((insn & 0x3FA00C00u) == 0x38800000u) {
        const uint32_t size = (insn >> 30) & 0x3u;
        const uint32_t opc = (insn >> 22) & 0x3u;
        if (size <= 2u && !(size == 2u && opc == 3u)) {
            int64_t imm9 = static_cast<int64_t>((insn >> 12) & 0x1FFu);
            if (imm9 & (1LL << 8)) imm9 |= ~((1LL << 9) - 1);
            const uint32_t rn = (insn >> 5) & 0x1Fu;
            const uint32_t rt = insn & 0x1Fu;
            const uint64_t base = (rn == 31) ? state_.sp : state_.x[rn];
            const uint64_t addr = static_cast<uint64_t>(static_cast<int64_t>(base) + imm9);
            const size_t width = (1u << size);
            const char* mnem = (size == 0u) ? "LDURSB" : (size == 1u) ? "LDURSH" : "LDURSW";
            if (addr > memorySize_ || memorySize_ - addr < width) {
                return failMem(mnem, addr, rn, base, imm9, rt);
            }
            int64_t sval = 0;
            if (size == 0u) {
                int8_t s = 0;
                std::memcpy(&s, memoryBase_ + addr, 1);
                sval = static_cast<int64_t>(s);
            } else if (size == 1u) {
                int16_t s = 0;
                std::memcpy(&s, memoryBase_ + addr, 2);
                sval = static_cast<int64_t>(s);
            } else {
                int32_t s = 0;
                std::memcpy(&s, memoryBase_ + addr, 4);
                sval = static_cast<int64_t>(s);
            }
            const bool dest64 = (opc == 2u);
            if (rt < 31) {
                state_.x[rt] = dest64
                    ? static_cast<uint64_t>(sval)
                    : static_cast<uint64_t>(static_cast<uint32_t>(sval));
            }
            tr << mnem << (dest64 ? " X" : " W") << rt;
            outTrace = tr.str();
            state_.pc += 4;
            state_.instructionsExecuted++;
            return EngineStatus::Ok;
        }
    }

    // MRS Xt, TPIDRRO_EL0 / TPIDR_EL0 (iOS/Darwin thread-local base pointer in guest arena)
    if ((insn & 0xFFFFFFC0u) == 0xD53BD040u) {
        const uint32_t rt = insn & 0x1Fu;
        constexpr uint64_t kGuestTlsBase = 0x1DF00000ULL;
        if (rt < 31) state_.x[rt] = kGuestTlsBase;
        tr << "MRS X" << rt << ", TPIDR(RO)_EL0 -> 0x" << std::hex << kGuestTlsBase;
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // Unified GPR register-offset load/store (B/H/W/X and signed SB/SH/SW; fixes STRH W8, [X20, X9])
    if ((insn & 0x3F200C00u) == 0x38200800u) {
        const uint32_t size = (insn >> 30) & 0x3u;
        const uint32_t opc = (insn >> 22) & 0x3u;
        const uint32_t rm = (insn >> 16) & 0x1Fu;
        const uint32_t option = (insn >> 13) & 0x7u;
        const bool scale = (insn & 0x00001000u) != 0;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rt = insn & 0x1Fu;
        if ((option == 2u || option == 3u || option == 6u || option == 7u) &&
            !(size == 3u && opc >= 2u) && !(size == 2u && opc == 3u)) {
            const uint64_t base = (rn == 31) ? state_.sp : state_.x[rn];
            uint64_t idx = (rm < 31) ? state_.x[rm] : 0;
            if (option == 2u) idx &= 0xFFFFFFFFULL;
            else if (option == 6u) idx = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(idx & 0xFFFFFFFFULL)));
            const uint32_t shift = scale ? size : 0u;
            const uint64_t addr = base + (idx << shift);
            const size_t width = size_t{1} << size;
            if (addr > memorySize_ || memorySize_ - addr < width) {
                return failMem(opc == 0u ? "STR(reg)" : (opc == 1u ? "LDR(reg)" : "LDRS(reg)"), addr, rn, base, static_cast<int64_t>(idx << shift), rt);
            }
            if (opc == 0u) {
                const uint64_t val = (rt < 31) ? state_.x[rt] : 0;
                if (__builtin_expect(addr < 0x1000ULL, 0)) {
                    recordNullWrite(curPc, addr, val);
                } else {
                    std::memcpy(memoryBase_ + addr, &val, width);
                }
            } else if (opc == 1u) {
                uint64_t val = 0;
                std::memcpy(&val, memoryBase_ + addr, width);
                if (rt < 31) state_.x[rt] = val;
            } else {
                int64_t sval = 0;
                if (size == 0u) { int8_t b = 0; std::memcpy(&b, memoryBase_ + addr, 1); sval = b; }
                else if (size == 1u) { int16_t h = 0; std::memcpy(&h, memoryBase_ + addr, 2); sval = h; }
                else { int32_t w = 0; std::memcpy(&w, memoryBase_ + addr, 4); sval = w; }
                if (rt < 31) {
                    state_.x[rt] = (opc == 2u) ? static_cast<uint64_t>(sval)
                                               : static_cast<uint64_t>(static_cast<uint32_t>(sval));
                }
            }
            static const char* kSz[4] = {"B", "H", "W", "X"};
            tr << (opc == 0u ? "STR" : (opc == 1u ? "LDR" : "LDRS")) << kSz[size]
               << (opc == 0u ? " " : " ") << (rt < 31 ? (size == 3u || opc == 2u ? "X" : "W") + std::to_string(rt) : "ZR")
               << ", [" << (rn == 31 ? "SP" : "X" + std::to_string(rn)) << ", X" << rm << "]";
            outTrace = tr.str();
            state_.pc += 4;
            state_.instructionsExecuted++;
            return EngineStatus::Ok;
        }
    }

    // GPR pre-index / post-index load/store (B/H/W/X and signed SB/SH/SW)
    if ((insn & 0x3F200400u) == 0x38000400u) {
        const uint32_t size = (insn >> 30) & 0x3u;
        const uint32_t opc = (insn >> 22) & 0x3u;
        if (!(size == 3u && opc >= 2u) && !(size == 2u && opc == 3u)) {
            const bool isPre = (insn & 0x00000800u) != 0;
            int64_t imm9 = static_cast<int64_t>((insn >> 12) & 0x1FFu);
            if (imm9 & (1LL << 8)) imm9 |= ~((1LL << 9) - 1);
            const uint32_t rn = (insn >> 5) & 0x1Fu;
            const uint32_t rt = insn & 0x1Fu;
            const uint64_t base = (rn == 31) ? state_.sp : state_.x[rn];
            const uint64_t addr = isPre ? static_cast<uint64_t>(static_cast<int64_t>(base) + imm9) : base;
            const size_t width = size_t{1} << size;
            if (addr > memorySize_ || memorySize_ - addr < width) {
                return failMem(opc == 0u ? "STR(idx)" : "LDR(idx)", addr, rn, base, isPre ? imm9 : 0, rt);
            }
            if (opc == 0u) {
                const uint64_t val = (rt < 31) ? state_.x[rt] : 0;
                if (__builtin_expect(addr < 0x1000ULL, 0)) {
                    recordNullWrite(curPc, addr, val);
                } else {
                    std::memcpy(memoryBase_ + addr, &val, width);
                }
            } else if (opc == 1u) {
                uint64_t val = 0;
                std::memcpy(&val, memoryBase_ + addr, width);
                if (rt < 31) state_.x[rt] = val;
            } else {
                int64_t sval = 0;
                if (size == 0u) { int8_t b = 0; std::memcpy(&b, memoryBase_ + addr, 1); sval = b; }
                else if (size == 1u) { int16_t h = 0; std::memcpy(&h, memoryBase_ + addr, 2); sval = h; }
                else { int32_t w = 0; std::memcpy(&w, memoryBase_ + addr, 4); sval = w; }
                if (rt < 31) {
                    state_.x[rt] = (opc == 2u) ? static_cast<uint64_t>(sval)
                                               : static_cast<uint64_t>(static_cast<uint32_t>(sval));
                }
            }
            const uint64_t updated = static_cast<uint64_t>(static_cast<int64_t>(base) + imm9);
            if (rn == 31) state_.sp = updated; else state_.x[rn] = updated;
            tr << (opc == 0u ? "STR" : "LDR") << "(idx sz=" << width << ") #" << imm9 << (isPre ? "!" : " (post)");
            outTrace = tr.str();
            state_.pc += 4;
            state_.instructionsExecuted++;
            return EngineStatus::Ok;
        }
    }

    // SIMD/FP register-offset load/store (B/H/S/D/Q)
    if ((insn & 0x3F200C00u) == 0x3C200800u) {
        const uint32_t size = (insn >> 30) & 0x3u;
        const uint32_t opc = (insn >> 22) & 0x3u;
        const uint32_t rm = (insn >> 16) & 0x1Fu;
        const uint32_t option = (insn >> 13) & 0x7u;
        const bool scale = (insn & 0x00001000u) != 0;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rt = insn & 0x1Fu;
        if ((size == 0u || (opc & 2u) == 0u) && (option == 2u || option == 3u || option == 6u || option == 7u)) {
            const bool isQ = (size == 0u) && ((opc & 2u) != 0u);
            const bool isLoad = (opc & 1u) != 0u;
            const size_t width = isQ ? 16u : (size_t{1} << size);
            const uint32_t shift = scale ? (isQ ? 4u : size) : 0u;
            const uint64_t base = (rn == 31) ? state_.sp : state_.x[rn];
            uint64_t idx = (rm < 31) ? state_.x[rm] : 0;
            if (option == 2u) idx &= 0xFFFFFFFFULL;
            else if (option == 6u) idx = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(idx & 0xFFFFFFFFULL)));
            const uint64_t addr = base + (idx << shift);
            if (addr > memorySize_ || memorySize_ - addr < width) {
                return failMem(isLoad ? "LDR(FP reg)" : "STR(FP reg)", addr, rn, base, static_cast<int64_t>(idx << shift), rt);
            }
            if (isLoad) {
                state_.v[rt] = {};
                std::memcpy(&state_.v[rt], memoryBase_ + addr, width);
            } else {
                if (__builtin_expect(addr < 0x1000ULL, 0)) {
                    recordNullWrite(curPc, addr, state_.v[rt].lo);
                } else {
                    std::memcpy(memoryBase_ + addr, &state_.v[rt], width);
                }
            }
            tr << (isLoad ? "LDR" : "STR") << "(FP reg sz=" << width << ") V" << rt << ", [X" << rn << ", X" << rm << "]";
            outTrace = tr.str();
            state_.pc += 4;
            state_.instructionsExecuted++;
            return EngineStatus::Ok;
        }
    }

    // SIMD/FP pre-index / post-index load/store (B/H/S/D/Q)
    if ((insn & 0x3F200400u) == 0x3C000400u) {
        const uint32_t size = (insn >> 30) & 0x3u;
        const uint32_t opc = (insn >> 22) & 0x3u;
        if (size == 0u || (opc & 2u) == 0u) {
            const bool isQ = (size == 0u) && ((opc & 2u) != 0u);
            const bool isLoad = (opc & 1u) != 0u;
            const bool isPre = (insn & 0x00000800u) != 0;
            const size_t width = isQ ? 16u : (size_t{1} << size);
            int64_t imm9 = static_cast<int64_t>((insn >> 12) & 0x1FFu);
            if (imm9 & (1LL << 8)) imm9 |= ~((1LL << 9) - 1);
            const uint32_t rn = (insn >> 5) & 0x1Fu;
            const uint32_t rt = insn & 0x1Fu;
            const uint64_t base = (rn == 31) ? state_.sp : state_.x[rn];
            const uint64_t addr = isPre ? static_cast<uint64_t>(static_cast<int64_t>(base) + imm9) : base;
            if (addr > memorySize_ || memorySize_ - addr < width) {
                return failMem(isLoad ? "LDR(FP idx)" : "STR(FP idx)", addr, rn, base, isPre ? imm9 : 0, rt);
            }
            if (isLoad) {
                state_.v[rt] = {};
                std::memcpy(&state_.v[rt], memoryBase_ + addr, width);
            } else {
                if (__builtin_expect(addr < 0x1000ULL, 0)) {
                    recordNullWrite(curPc, addr, state_.v[rt].lo);
                } else {
                    std::memcpy(memoryBase_ + addr, &state_.v[rt], width);
                }
            }
            const uint64_t updated = static_cast<uint64_t>(static_cast<int64_t>(base) + imm9);
            if (rn == 31) state_.sp = updated; else state_.x[rn] = updated;
            tr << (isLoad ? "LDR" : "STR") << "(FP idx sz=" << width << ") V" << rt;
            outTrace = tr.str();
            state_.pc += 4;
            state_.instructionsExecuted++;
            return EngineStatus::Ok;
        }
    }

    // STNP / LDNP (GPR non-temporal pair, 32/64-bit)
    if ((insn & 0x7E000000u) == 0x28000000u && (insn & 0x40000000u) == 0u && ((insn >> 23) & 0x3u) == 0u) {
        const bool is64 = (insn & 0x80000000u) != 0;
        const bool isLoad = (insn & 0x00400000u) != 0;
        const size_t width = is64 ? 8u : 4u;
        int64_t imm7 = static_cast<int64_t>((insn >> 15) & 0x7Fu);
        if (imm7 & (1LL << 6)) imm7 |= ~((1LL << 7) - 1);
        const int64_t off = imm7 * static_cast<int64_t>(width);
        const uint32_t rt2 = (insn >> 10) & 0x1Fu;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rt = insn & 0x1Fu;
        const uint64_t base = (rn == 31) ? state_.sp : state_.x[rn];
        const uint64_t addr = static_cast<uint64_t>(static_cast<int64_t>(base) + off);
        if (addr > memorySize_ || memorySize_ - addr < width * 2u) {
            return failMem(isLoad ? "LDNP" : "STNP", addr, rn, base, off, rt);
        }
        if (isLoad) {
            uint64_t v1 = 0, v2 = 0;
            std::memcpy(&v1, memoryBase_ + addr, width);
            std::memcpy(&v2, memoryBase_ + addr + width, width);
            if (rt < 31) state_.x[rt] = v1;
            if (rt2 < 31) state_.x[rt2] = v2;
        } else {
            const uint64_t v1 = (rt < 31) ? state_.x[rt] : 0;
            const uint64_t v2 = (rt2 < 31) ? state_.x[rt2] : 0;
            if (__builtin_expect(addr < 0x1000ULL, 0)) {
                recordNullWrite(curPc, addr, v1);
            } else {
                std::memcpy(memoryBase_ + addr, &v1, width);
                std::memcpy(memoryBase_ + addr + width, &v2, width);
            }
        }
        tr << (isLoad ? "LDNP" : "STNP") << (is64 ? " X" : " W") << rt << ", " << rt2;
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // STNP / LDNP (SIMD/FP non-temporal pair, S/D/Q)
    if ((insn & 0x3F800000u) == 0x2C000000u) {
        const uint32_t opc = (insn >> 30) & 0x3u;
        if (opc <= 2u) {
            const bool isLoad = (insn & 0x00400000u) != 0;
            const size_t width = (opc == 0u) ? 4u : (opc == 1u ? 8u : 16u);
            int64_t imm7 = static_cast<int64_t>((insn >> 15) & 0x7Fu);
            if (imm7 & (1LL << 6)) imm7 |= ~((1LL << 7) - 1);
            const int64_t off = imm7 * static_cast<int64_t>(width);
            const uint32_t rt2 = (insn >> 10) & 0x1Fu;
            const uint32_t rn = (insn >> 5) & 0x1Fu;
            const uint32_t rt = insn & 0x1Fu;
            const uint64_t base = (rn == 31) ? state_.sp : state_.x[rn];
            const uint64_t addr = static_cast<uint64_t>(static_cast<int64_t>(base) + off);
            if (addr > memorySize_ || memorySize_ - addr < width * 2u) {
                return failMem(isLoad ? "LDNP(FP)" : "STNP(FP)", addr, rn, base, off, rt);
            }
            if (isLoad) {
                state_.v[rt] = {};
                state_.v[rt2] = {};
                std::memcpy(&state_.v[rt], memoryBase_ + addr, width);
                std::memcpy(&state_.v[rt2], memoryBase_ + addr + width, width);
            } else {
                if (__builtin_expect(addr < 0x1000ULL, 0)) {
                    recordNullWrite(curPc, addr, state_.v[rt].lo);
                } else {
                    std::memcpy(memoryBase_ + addr, &state_.v[rt], width);
                    std::memcpy(memoryBase_ + addr + width, &state_.v[rt2], width);
                }
            }
            tr << (isLoad ? "LDNP" : "STNP") << "(FP) V" << rt << ", V" << rt2;
            outTrace = tr.str();
            state_.pc += 4;
            state_.instructionsExecuted++;
            return EngineStatus::Ok;
        }
    }

    // LDAR / STLR / LDARB / STLRB / LDARH / STLRH (single-threaded guest arena acquire/release)
    if ((insn & 0x3FFFFC00u) == 0x089FFC00u || (insn & 0x3FFFFC00u) == 0x08DFFC00u) {
        const uint32_t size = (insn >> 30) & 0x3u;
        const bool isLoad = (insn & 0x00400000u) != 0;
        const size_t width = size_t{1} << size;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rt = insn & 0x1Fu;
        const uint64_t addr = (rn == 31) ? state_.sp : state_.x[rn];
        if (addr > memorySize_ || memorySize_ - addr < width) {
            return failMem(isLoad ? "LDAR" : "STLR", addr, rn, addr, 0, rt);
        }
        if (isLoad) {
            uint64_t val = 0;
            std::memcpy(&val, memoryBase_ + addr, width);
            if (rt < 31) state_.x[rt] = val;
        } else {
            const uint64_t val = (rt < 31) ? state_.x[rt] : 0;
            if (__builtin_expect(addr < 0x1000ULL, 0)) {
                recordNullWrite(curPc, addr, val);
            } else {
                std::memcpy(memoryBase_ + addr, &val, width);
            }
        }
        if (__builtin_expect(wantTrace, 0)) {
            tr << (isLoad ? "LDAR" : "STLR") << "(sz=" << width << ") ";
            if (rt < 31) tr << "X" << rt;
            else tr << "ZR";
        }
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // LDXR / LDAXR / STXR / STLXR (B/H/W/X; single-threaded interpreter always succeeds exclusive store)
    if ((insn & 0x3FA07C00u) == 0x08007C00u) {
        const uint32_t size = (insn >> 30) & 0x3u;
        const bool isLoad = (insn & 0x00400000u) != 0;
        const uint32_t rs = (insn >> 16) & 0x1Fu;
        const size_t width = size_t{1} << size;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rt = insn & 0x1Fu;
        const uint64_t addr = (rn == 31) ? state_.sp : state_.x[rn];
        if (addr > memorySize_ || memorySize_ - addr < width) {
            return failMem(isLoad ? "LDAXR" : "STLXR", addr, rn, addr, 0, rt);
        }
        if (isLoad) {
            uint64_t val = 0;
            std::memcpy(&val, memoryBase_ + addr, width);
            if (rt < 31) state_.x[rt] = val;
        } else {
            const uint64_t val = (rt < 31) ? state_.x[rt] : 0;
            if (__builtin_expect(addr < 0x1000ULL, 0)) {
                recordNullWrite(curPc, addr, val);
            } else {
                std::memcpy(memoryBase_ + addr, &val, width);
            }
            if (rs < 31) state_.x[rs] = 0; // 0 = exclusive store succeeded
        }
        tr << (isLoad ? "LDAXR" : "STLXR") << "(sz=" << width << ")";
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // ADD / SUB / ADDS / SUBS (extended register, including SP)
    if ((insn & 0x1FE00000u) == 0x0B200000u) {
        const bool sf = (insn & 0x80000000u) != 0;
        const bool isSub = (insn & 0x40000000u) != 0;
        const bool setFlags = (insn & 0x20000000u) != 0;
        const uint32_t rm = (insn >> 16) & 0x1Fu;
        const uint32_t option = (insn >> 13) & 0x7u;
        const uint32_t imm3 = (insn >> 10) & 0x7u;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        if (imm3 <= 4u) {
            uint64_t lhs = (rn == 31) ? state_.sp : state_.x[rn];
            uint64_t rhs = (rm < 31) ? state_.x[rm] : 0;
            switch (option) {
                case 0u: rhs = rhs & 0xFFULL; break;                                                            // UXTB
                case 1u: rhs = rhs & 0xFFFFULL; break;                                                          // UXTH
                case 2u: rhs = rhs & 0xFFFFFFFFULL; break;                                                      // UXTW
                case 3u: break;                                                                                 // UXTX
                case 4u: rhs = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int8_t>(rhs))); break;    // SXTB
                case 5u: rhs = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int16_t>(rhs))); break;   // SXTH
                case 6u: rhs = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(rhs))); break;   // SXTW
                case 7u: break;                                                                                 // SXTX
                default: break;
            }
            rhs <<= imm3;
            if (!sf) { lhs &= 0xFFFFFFFFULL; rhs &= 0xFFFFFFFFULL; }
            uint64_t res = isSub ? (lhs - rhs) : (lhs + rhs);
            if (!sf) res &= 0xFFFFFFFFULL;
            if (setFlags) {
                setAddSubFlags(state_.pstate, sf, isSub, lhs, rhs, res);
                if (rd < 31) state_.x[rd] = res;
            } else {
                if (rd == 31) state_.sp = res; else state_.x[rd] = res;
            }
            tr << (isSub ? (setFlags ? "SUBS" : "SUB") : (setFlags ? "ADDS" : "ADD")) << "(ext)";
            outTrace = tr.str();
            state_.pc += 4;
            state_.instructionsExecuted++;
            return EngineStatus::Ok;
        }
    }

    // RBIT / REV16 / REV32 / REV64
    if ((insn & 0x7FFFF000u) == 0x5AC00000u) {
        const bool sf = (insn & 0x80000000u) != 0;
        const uint32_t opc = (insn >> 10) & 0x3u;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        uint64_t val = (rn < 31) ? state_.x[rn] : 0;
        uint64_t res = 0;
        if (opc == 0u) { // RBIT
            const int bits = sf ? 64 : 32;
            for (int b = 0; b < bits; ++b) {
                res = (res << 1) | ((val >> b) & 1ULL);
            }
        } else if (opc == 1u) { // REV16
            uint64_t out = 0;
            const int halves = sf ? 4 : 2;
            for (int i = 0; i < halves; ++i) {
                const uint16_t h = static_cast<uint16_t>((val >> (i * 16)) & 0xFFFFu);
                const uint16_t swapped = static_cast<uint16_t>((h >> 8) | (h << 8));
                out |= (static_cast<uint64_t>(swapped) << (i * 16));
            }
            res = out;
        } else if (opc == 2u) { // REV32 (32-bit REV / 64-bit word byte-swap)
            if (sf) {
                const uint32_t lo = __builtin_bswap32(static_cast<uint32_t>(val));
                const uint32_t hi = __builtin_bswap32(static_cast<uint32_t>(val >> 32));
                res = static_cast<uint64_t>(lo) | (static_cast<uint64_t>(hi) << 32);
            } else {
                res = __builtin_bswap32(static_cast<uint32_t>(val));
            }
        } else { // REV64
            res = sf ? __builtin_bswap64(val) : __builtin_bswap32(static_cast<uint32_t>(val));
        }
        if (!sf) res &= 0xFFFFFFFFULL;
        if (rd < 31) state_.x[rd] = res;
        tr << (opc == 0u ? "RBIT" : (opc == 1u ? "REV16" : (opc == 2u ? "REV32" : "REV"))) << (sf ? " X" : " W") << rd;
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // NEON DUP Vd.T, Rn
    if ((insn & 0xBFF8FC00u) == 0x0E000C00u) {
        const bool isQ = (insn & 0x40000000u) != 0;
        const uint32_t imm5 = (insn >> 16) & 0x1Fu;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        if (imm5 != 0u) {
            const uint32_t tz = static_cast<uint32_t>(__builtin_ctz(imm5));
            if (tz <= 3u) {
                const size_t elemBytes = size_t{1} << tz;
                const uint64_t src = (rn < 31) ? state_.x[rn] : 0;
                uint64_t lo = 0, hi = 0;
                const size_t per64 = 8u / elemBytes;
                const uint64_t mask = (elemBytes == 8u) ? ~0ULL : ((1ULL << (elemBytes * 8u)) - 1ULL);
                const uint64_t elem = src & mask;
                for (size_t i = 0; i < per64; ++i) {
                    lo |= (elem << (i * elemBytes * 8u));
                    hi |= (elem << (i * elemBytes * 8u));
                }
                state_.v[rd].lo = lo;
                state_.v[rd].hi = isQ ? hi : 0;
                tr << "DUP V" << rd << (isQ ? ".Q" : ".D") << ", X" << rn;
                outTrace = tr.str();
                state_.pc += 4;
                state_.instructionsExecuted++;
                return EngineStatus::Ok;
            }
        }
    }

    // NEON bitwise AND / BIC / ORR / ORN / EOR (8B / 16B)
    if ((insn & 0xBF20FC00u) == 0x0E201C00u || (insn & 0xBFE0FC00u) == 0x2E201C00u) {
        const bool isQ = (insn & 0x40000000u) != 0;
        const bool isEor = (insn & 0x20000000u) != 0;
        const uint32_t size = (insn >> 22) & 0x3u;
        const uint32_t rm = (insn >> 16) & 0x1Fu;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        auto opFn = [isEor, size](uint64_t a, uint64_t b) -> uint64_t {
            if (isEor) return a ^ b;
            if (size == 0u) return a & b;
            if (size == 1u) return a & ~b;
            if (size == 2u) return a | b;
            return a | ~b;
        };
        state_.v[rd].lo = opFn(state_.v[rn].lo, state_.v[rm].lo);
        state_.v[rd].hi = isQ ? opFn(state_.v[rn].hi, state_.v[rm].hi) : 0;
        tr << (isEor ? "EOR" : (size == 0u ? "AND" : (size == 1u ? "BIC" : (size == 2u ? "ORR" : "ORN"))))
           << " V" << rd << (isQ ? ".16B" : ".8B");
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // NEON integer ADD / SUB (vector 8B/16B/4H/8H/2S/4S/2D)
    if ((insn & 0x9F20FC00u) == 0x0E208400u) {
        const bool isQ = (insn & 0x40000000u) != 0;
        const bool isSub = (insn & 0x20000000u) != 0;
        const uint32_t size = (insn >> 22) & 0x3u;
        const uint32_t rm = (insn >> 16) & 0x1Fu;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        const size_t elemBits = size_t{8} << size;
        const uint64_t mask = (elemBits == 64u) ? ~0ULL : ((1ULL << elemBits) - 1ULL);
        auto laneOp = [isSub, elemBits, mask](uint64_t a, uint64_t b) -> uint64_t {
            uint64_t out = 0;
            for (size_t bit = 0; bit < 64u; bit += elemBits) {
                const uint64_t la = (a >> bit) & mask;
                const uint64_t lb = (b >> bit) & mask;
                const uint64_t r = (isSub ? (la - lb) : (la + lb)) & mask;
                out |= (r << bit);
            }
            return out;
        };
        state_.v[rd].lo = laneOp(state_.v[rn].lo, state_.v[rm].lo);
        state_.v[rd].hi = isQ ? laneOp(state_.v[rn].hi, state_.v[rm].hi) : 0;
        tr << (isSub ? "SUB" : "ADD") << "(vec sz=" << (size_t{1} << size) << ") V" << rd;
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // NEON INS Vd.T[idx], Rn (insert GPR into vector lane)
    if ((insn & 0xFFE0FC00u) == 0x4E001C00u) {
        const uint32_t imm5 = (insn >> 16) & 0x1Fu;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        if (imm5 != 0u) {
            const uint32_t tz = static_cast<uint32_t>(__builtin_ctz(imm5));
            if (tz <= 3u) {
                const size_t elemBytes = size_t{1} << tz;
                const size_t idx = static_cast<size_t>(imm5 >> (tz + 1u));
                const size_t byteOff = idx * elemBytes;
                if (byteOff + elemBytes <= 16u) {
                    uint8_t laneBuf[16]{};
                    std::memcpy(laneBuf, &state_.v[rd].lo, 8);
                    std::memcpy(laneBuf + 8, &state_.v[rd].hi, 8);
                    const uint64_t src = (rn < 31) ? state_.x[rn] : 0;
                    std::memcpy(laneBuf + byteOff, &src, elemBytes);
                    std::memcpy(&state_.v[rd].lo, laneBuf, 8);
                    std::memcpy(&state_.v[rd].hi, laneBuf + 8, 8);
                    tr << "INS V" << rd << "[" << idx << "], X" << rn;
                    outTrace = tr.str();
                    state_.pc += 4;
                    state_.instructionsExecuted++;
                    return EngineStatus::Ok;
                }
            }
        }
    }

    // NEON UMOV Rd, Vn.T[idx] (extract vector lane to GPR)
    if ((insn & 0xBFE0FC00u) == 0x0E003C00u) {
        const uint32_t imm5 = (insn >> 16) & 0x1Fu;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        if (imm5 != 0u) {
            const uint32_t tz = static_cast<uint32_t>(__builtin_ctz(imm5));
            if (tz <= 3u) {
                const size_t elemBytes = size_t{1} << tz;
                const size_t idx = static_cast<size_t>(imm5 >> (tz + 1u));
                const size_t byteOff = idx * elemBytes;
                if (byteOff + elemBytes <= 16u) {
                    uint8_t laneBuf[16]{};
                    std::memcpy(laneBuf, &state_.v[rn].lo, 8);
                    std::memcpy(laneBuf + 8, &state_.v[rn].hi, 8);
                    uint64_t out = 0;
                    std::memcpy(&out, laneBuf + byteOff, elemBytes);
                    if (rd < 31) state_.x[rd] = out;
                    tr << "UMOV X" << rd << ", V" << rn << "[" << idx << "]";
                    outTrace = tr.str();
                    state_.pc += 4;
                    state_.instructionsExecuted++;
                    return EngineStatus::Ok;
                }
            }
        }
    }

    // NEON BSL / BIT / BIF (8B / 16B)
    if ((insn & 0xBF20FC00u) == 0x2E201C00u && ((insn >> 22) & 0x3u) != 0u) {
        const bool isQ = (insn & 0x40000000u) != 0;
        const uint32_t sel = (insn >> 22) & 0x3u;
        const uint32_t rm = (insn >> 16) & 0x1Fu;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        auto mix = [sel](uint64_t d, uint64_t n, uint64_t m) -> uint64_t {
            if (sel == 1u) return (n & d) | (m & ~d);      // BSL
            if (sel == 2u) return d ^ ((d ^ n) & m);       // BIT
            return d ^ ((d ^ n) & ~m);                     // BIF
        };
        state_.v[rd].lo = mix(state_.v[rd].lo, state_.v[rn].lo, state_.v[rm].lo);
        state_.v[rd].hi = isQ ? mix(state_.v[rd].hi, state_.v[rn].hi, state_.v[rm].hi) : 0;
        tr << (sel == 1u ? "BSL" : (sel == 2u ? "BIT" : "BIF")) << " V" << rd;
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // NEON SMOV Rd, Vn.T[idx] (signed extract vector lane to W/X GPR)
    if ((insn & 0xBFE0FC00u) == 0x0E002C00u) {
        const bool isQ = (insn & 0x40000000u) != 0;
        const uint32_t imm5 = (insn >> 16) & 0x1Fu;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        if (imm5 != 0u) {
            const uint32_t tz = static_cast<uint32_t>(__builtin_ctz(imm5));
            if (tz <= 2u) {
                const size_t elemBytes = size_t{1} << tz;
                const size_t idx = static_cast<size_t>(imm5 >> (tz + 1u));
                const size_t byteOff = idx * elemBytes;
                if (byteOff + elemBytes <= 16u) {
                    uint8_t laneBuf[16]{};
                    std::memcpy(laneBuf, &state_.v[rn].lo, 8);
                    std::memcpy(laneBuf + 8, &state_.v[rn].hi, 8);
                    int64_t sval = 0;
                    if (elemBytes == 1u) {
                        int8_t b = 0;
                        std::memcpy(&b, laneBuf + byteOff, 1);
                        sval = static_cast<int64_t>(b);
                    } else if (elemBytes == 2u) {
                        int16_t h = 0;
                        std::memcpy(&h, laneBuf + byteOff, 2);
                        sval = static_cast<int64_t>(h);
                    } else {
                        int32_t w = 0;
                        std::memcpy(&w, laneBuf + byteOff, 4);
                        sval = static_cast<int64_t>(w);
                    }
                    uint64_t out = static_cast<uint64_t>(sval);
                    if (!isQ) out &= 0xFFFFFFFFULL;
                    if (rd < 31) state_.x[rd] = out;
                    tr << "SMOV " << (isQ ? "X" : "W") << rd << ", V" << rn << "[" << idx << "]";
                    outTrace = tr.str();
                    state_.pc += 4;
                    state_.instructionsExecuted++;
                    return EngineStatus::Ok;
                }
            }
        }
    }

    // NEON Two-Register Misc: CNT (fixes 0x0e205800), NOT, RBIT, REV64/32/16, ABS, NEG, CLZ, CLS, CM* #0
    if ((insn & 0x9F3FFC00u) == 0x0E200800u || (insn & 0x9F3FFC00u) == 0x0E201800u ||
        (insn & 0x9F3FFC00u) == 0x0E204800u || (insn & 0x9F3FFC00u) == 0x0E205800u ||
        (insn & 0x9F3FFC00u) == 0x0E208800u || (insn & 0x9F3FFC00u) == 0x0E209800u ||
        (insn & 0x9F3FFC00u) == 0x0E20A800u || (insn & 0x9F3FFC00u) == 0x0E20B800u) {
        const bool isQ = (insn & 0x40000000u) != 0;
        const bool isU = (insn & 0x20000000u) != 0;
        const uint32_t size = (insn >> 22) & 0x3u;
        const uint32_t opc = (insn >> 12) & 0x1Fu;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        const size_t totalBytes = isQ ? 16u : 8u;
        uint8_t src[16]{};
        uint8_t dst[16]{};
        std::memcpy(src, &state_.v[rn].lo, 8);
        std::memcpy(src + 8, &state_.v[rn].hi, 8);
        bool handled = true;
        const char* mnem = "NEON_MISC";

        if (opc == 0x05u) { // CNT / NOT / RBIT
            if (!isU && size == 0u) {
                for (size_t i = 0; i < totalBytes; ++i) dst[i] = static_cast<uint8_t>(__builtin_popcount(static_cast<unsigned>(src[i])));
                mnem = "CNT";
            } else if (isU && size == 0u) {
                for (size_t i = 0; i < totalBytes; ++i) dst[i] = static_cast<uint8_t>(~src[i]);
                mnem = "NOT";
            } else if (isU && size == 1u) {
                for (size_t i = 0; i < totalBytes; ++i) {
                    uint8_t x = src[i];
                    x = static_cast<uint8_t>(((x & 0xAAu) >> 1) | ((x & 0x55u) << 1));
                    x = static_cast<uint8_t>(((x & 0xCCu) >> 2) | ((x & 0x33u) << 2));
                    x = static_cast<uint8_t>((x >> 4) | (x << 4));
                    dst[i] = x;
                }
                mnem = "RBIT";
            } else {
                handled = false;
            }
        } else if (opc == 0x00u && !isU && size <= 2u) { // REV64
            const size_t eb = size_t{1} << size;
            for (size_t base = 0; base < totalBytes; base += 8u) {
                for (size_t j = 0; j < 8u; j += eb) {
                    std::memcpy(dst + base + (8u - eb - j), src + base + j, eb);
                }
            }
            mnem = "REV64";
        } else if (opc == 0x00u && isU && size <= 1u) { // REV32
            const size_t eb = size_t{1} << size;
            for (size_t base = 0; base < totalBytes; base += 4u) {
                for (size_t j = 0; j < 4u; j += eb) {
                    std::memcpy(dst + base + (4u - eb - j), src + base + j, eb);
                }
            }
            mnem = "REV32";
        } else if (opc == 0x01u && !isU && size == 0u) { // REV16
            for (size_t base = 0; base < totalBytes; base += 2u) {
                dst[base] = src[base + 1u];
                dst[base + 1u] = src[base];
            }
            mnem = "REV16";
        } else if (opc == 0x04u && size <= 2u) { // CLS / CLZ
            const size_t eb = size_t{1} << size;
            const uint32_t bits = static_cast<uint32_t>(eb * 8u);
            for (size_t off = 0; off < totalBytes; off += eb) {
                uint32_t u = 0;
                std::memcpy(&u, src + off, eb);
                uint32_t cnt = 0;
                if (isU) { // CLZ
                    cnt = (u == 0u) ? bits : static_cast<uint32_t>(__builtin_clz(u) - (32u - bits));
                } else { // CLS
                    const uint32_t signBit = (u >> (bits - 1u)) & 1u;
                    const uint32_t shifted = signBit ? (~u & ((bits == 32u) ? ~0u : ((1u << bits) - 1u))) : u;
                    cnt = (shifted == 0u) ? (bits - 1u) : static_cast<uint32_t>(__builtin_clz(shifted) - (32u - bits) - 1u);
                }
                std::memcpy(dst + off, &cnt, eb);
            }
            mnem = isU ? "CLZ" : "CLS";
        } else if (opc == 0x0Bu && (size <= 2u || (size == 3u && isQ))) { // ABS / NEG
            const size_t eb = size_t{1} << size;
            for (size_t off = 0; off < totalBytes; off += eb) {
                int64_t s = 0;
                if (eb == 1u) { int8_t t = 0; std::memcpy(&t, src + off, 1); s = t; }
                else if (eb == 2u) { int16_t t = 0; std::memcpy(&t, src + off, 2); s = t; }
                else if (eb == 4u) { int32_t t = 0; std::memcpy(&t, src + off, 4); s = t; }
                else { std::memcpy(&s, src + off, 8); }
                const uint64_t u = static_cast<uint64_t>(s);
                const uint64_t outU = isU ? (0ULL - u) : (s < 0 ? (0ULL - u) : u);
                std::memcpy(dst + off, &outU, eb);
            }
            mnem = isU ? "NEG" : "ABS";
        } else if ((opc == 0x08u || opc == 0x09u || (opc == 0x0Au && !isU)) && (size <= 2u || (size == 3u && isQ))) { // CM* #0
            const size_t eb = size_t{1} << size;
            for (size_t off = 0; off < totalBytes; off += eb) {
                int64_t s = 0;
                if (eb == 1u) { int8_t t = 0; std::memcpy(&t, src + off, 1); s = t; }
                else if (eb == 2u) { int16_t t = 0; std::memcpy(&t, src + off, 2); s = t; }
                else if (eb == 4u) { int32_t t = 0; std::memcpy(&t, src + off, 4); s = t; }
                else { std::memcpy(&s, src + off, 8); }
                bool cond = false;
                if (opc == 0x08u && !isU) { cond = (s > 0); mnem = "CMGT#0"; }
                else if (opc == 0x08u && isU) { cond = (s >= 0); mnem = "CMGE#0"; }
                else if (opc == 0x09u && !isU) { cond = (s == 0); mnem = "CMEQ#0"; }
                else if (opc == 0x09u && isU) { cond = (s <= 0); mnem = "CMLE#0"; }
                else { cond = (s < 0); mnem = "CMLT#0"; }
                const uint64_t mask = cond ? ~0ULL : 0ULL;
                std::memcpy(dst + off, &mask, eb);
            }
        } else {
            handled = false;
        }

        if (handled) {
            std::memcpy(&state_.v[rd].lo, dst, 8);
            state_.v[rd].hi = isQ ? [&]() { uint64_t h = 0; std::memcpy(&h, dst + 8, 8); return h; }() : 0ULL;
            tr << mnem << " V" << rd << ", V" << rn;
            outTrace = tr.str();
            state_.pc += 4;
            state_.instructionsExecuted++;
            return EngineStatus::Ok;
        }
    }

    // NEON Extract Narrow: XTN/XTN2, SQXTUN/SQXTUN2, SQXTN/SQXTN2, UQXTN/UQXTN2
    // (fixes 0x0e612885 = XTN V5.4H, V4.4S at PC=0x2375f0)
    if ((insn & 0x9F3FFC00u) == 0x0E212800u || (insn & 0x9F3FFC00u) == 0x0E214800u) {
        const bool isQ = (insn & 0x40000000u) != 0;
        const bool isU = (insn & 0x20000000u) != 0;
        const uint32_t size = (insn >> 22) & 0x3u;
        const bool isSatSame = ((insn >> 12) & 0x1Fu) == 0x14u;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        if (size <= 2u) {
            const size_t dstEb = size_t{1} << size;
            const size_t srcEb = dstEb * 2u;
            const size_t lanes = 8u / dstEb;
            const uint64_t umax = (dstEb == 1u) ? 0xFFULL : ((dstEb == 2u) ? 0xFFFFULL : 0xFFFFFFFFULL);
            const int64_t smin = (dstEb == 1u) ? -128LL : ((dstEb == 2u) ? -32768LL : -2147483648LL);
            const int64_t smax = (dstEb == 1u) ? 127LL : ((dstEb == 2u) ? 32767LL : 2147483647LL);
            uint8_t src[16]{};
            uint8_t part[8]{};
            std::memcpy(src, &state_.v[rn].lo, 8);
            std::memcpy(src + 8, &state_.v[rn].hi, 8);
            for (size_t i = 0; i < lanes; ++i) {
                const size_t srcOff = i * srcEb;
                const size_t dstOff = i * dstEb;
                if (!isU && !isSatSame) { // XTN / XTN2
                    std::memcpy(part + dstOff, src + srcOff, dstEb);
                } else if (isU && isSatSame) { // UQXTN / UQXTN2
                    uint64_t uv = 0;
                    if (srcEb == 2u) { uint16_t t = 0; std::memcpy(&t, src + srcOff, 2); uv = t; }
                    else if (srcEb == 4u) { uint32_t t = 0; std::memcpy(&t, src + srcOff, 4); uv = t; }
                    else { std::memcpy(&uv, src + srcOff, 8); }
                    if (uv > umax) uv = umax;
                    std::memcpy(part + dstOff, &uv, dstEb);
                } else {
                    int64_t sv = 0;
                    if (srcEb == 2u) { int16_t t = 0; std::memcpy(&t, src + srcOff, 2); sv = t; }
                    else if (srcEb == 4u) { int32_t t = 0; std::memcpy(&t, src + srcOff, 4); sv = t; }
                    else { std::memcpy(&sv, src + srcOff, 8); }
                    if (isU) { // SQXTUN / SQXTUN2
                        uint64_t uv = (sv < 0) ? 0ULL : static_cast<uint64_t>(sv);
                        if (uv > umax) uv = umax;
                        std::memcpy(part + dstOff, &uv, dstEb);
                    } else { // SQXTN / SQXTN2
                        if (sv < smin) sv = smin;
                        else if (sv > smax) sv = smax;
                        const uint64_t outU = static_cast<uint64_t>(sv);
                        std::memcpy(part + dstOff, &outU, dstEb);
                    }
                }
            }
            if (isQ) {
                std::memcpy(&state_.v[rd].hi, part, 8);
            } else {
                std::memcpy(&state_.v[rd].lo, part, 8);
                state_.v[rd].hi = 0ULL;
            }
            const char* mnem = isSatSame ? (isU ? "UQXTN" : "SQXTN") : (isU ? "SQXTUN" : "XTN");
            tr << mnem << (isQ ? "2" : "") << " V" << rd << ", V" << rn;
            outTrace = tr.str();
            state_.pc += 4;
            state_.instructionsExecuted++;
            return EngineStatus::Ok;
        }
    }

    // NEON Across-Lanes Reductions: SADDLV, UADDLV, ADDV, SMAXV, UMAXV, SMINV, UMINV
    if ((insn & 0x9F3FFC00u) == 0x0E303800u || (insn & 0x9F3FFC00u) == 0x0E30A800u ||
        (insn & 0x9F3FFC00u) == 0x0E31A800u || (insn & 0x9F3FFC00u) == 0x0E31B800u) {
        const bool isQ = (insn & 0x40000000u) != 0;
        const bool isU = (insn & 0x20000000u) != 0;
        const uint32_t size = (insn >> 22) & 0x3u;
        const uint32_t opc = (insn >> 12) & 0x1Fu;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        const bool validLayout = (size == 0u || size == 1u || (size == 2u && isQ));
        if (validLayout && !(opc == 0x1Bu && isU)) {
            const size_t eb = size_t{1} << size;
            const size_t totalBytes = isQ ? 16u : 8u;
            uint8_t src[16]{};
            std::memcpy(src, &state_.v[rn].lo, 8);
            std::memcpy(src + 8, &state_.v[rn].hi, 8);
            uint64_t outLo = 0;
            const char* mnem = "ADDV";
            if (opc == 0x03u || opc == 0x1Bu) { // SADDLV / UADDLV / ADDV
                if (isU && opc == 0x03u) {
                    uint64_t sum = 0;
                    for (size_t off = 0; off < totalBytes; off += eb) {
                        uint64_t u = 0;
                        std::memcpy(&u, src + off, eb);
                        sum += u;
                    }
                    const size_t outEb = eb * 2u;
                    std::memcpy(&outLo, &sum, outEb);
                    mnem = "UADDLV";
                } else {
                    int64_t ssum = 0;
                    uint64_t usum = 0;
                    for (size_t off = 0; off < totalBytes; off += eb) {
                        if (eb == 1u) { int8_t t = 0; std::memcpy(&t, src + off, 1); ssum += t; usum += static_cast<uint8_t>(t); }
                        else if (eb == 2u) { int16_t t = 0; std::memcpy(&t, src + off, 2); ssum += t; usum += static_cast<uint16_t>(t); }
                        else { int32_t t = 0; std::memcpy(&t, src + off, 4); ssum += t; usum += static_cast<uint32_t>(t); }
                    }
                    if (opc == 0x03u) {
                        const uint64_t w = static_cast<uint64_t>(ssum);
                        std::memcpy(&outLo, &w, eb * 2u);
                        mnem = "SADDLV";
                    } else {
                        std::memcpy(&outLo, &usum, eb);
                        mnem = "ADDV";
                    }
                }
            } else { // SMAXV / UMAXV / SMINV / UMINV
                const bool isMin = (opc == 0x1Au);
                if (isU) {
                    uint64_t best = 0;
                    for (size_t off = 0; off < totalBytes; off += eb) {
                        uint64_t u = 0;
                        std::memcpy(&u, src + off, eb);
                        if (off == 0u || (isMin ? (u < best) : (u > best))) best = u;
                    }
                    std::memcpy(&outLo, &best, eb);
                    mnem = isMin ? "UMINV" : "UMAXV";
                } else {
                    int64_t best = 0;
                    for (size_t off = 0; off < totalBytes; off += eb) {
                        int64_t s = 0;
                        if (eb == 1u) { int8_t t = 0; std::memcpy(&t, src + off, 1); s = t; }
                        else if (eb == 2u) { int16_t t = 0; std::memcpy(&t, src + off, 2); s = t; }
                        else { int32_t t = 0; std::memcpy(&t, src + off, 4); s = t; }
                        if (off == 0u || (isMin ? (s < best) : (s > best))) best = s;
                    }
                    const uint64_t bu = static_cast<uint64_t>(best);
                    std::memcpy(&outLo, &bu, eb);
                    mnem = isMin ? "SMINV" : "SMAXV";
                }
            }
            state_.v[rd].lo = outLo;
            state_.v[rd].hi = 0ULL;
            tr << mnem << " V" << rd << ", V" << rn;
            outTrace = tr.str();
            state_.pc += 4;
            state_.instructionsExecuted++;
            return EngineStatus::Ok;
        }
    }

    // NEON Vector Shift by Immediate: SSHR, USHR, SSRA, USRA, SRSHR, URSHR, SRSRA, URSRA, SRI, SHL, SLI
    if ((insn & 0x9F800400u) == 0x0F000400u && ((insn >> 19) & 0xFu) != 0u) {
        const bool isQ = (insn & 0x40000000u) != 0;
        const bool isU = (insn & 0x20000000u) != 0;
        const uint32_t immh = (insn >> 19) & 0xFu;
        const uint32_t immb = (insn >> 16) & 0x7u;
        const uint32_t opc = (insn >> 11) & 0x1Fu;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        const bool opcKnown =
            (opc == 0x00u) || (opc == 0x02u) || (opc == 0x04u) || (opc == 0x06u) ||
            (opc == 0x08u && isU) || (opc == 0x0Au);
        uint32_t esize = 0;
        if (immh & 0x8u) esize = 64u;
        else if (immh & 0x4u) esize = 32u;
        else if (immh & 0x2u) esize = 16u;
        else esize = 8u;
        if (opcKnown && !(esize == 64u && !isQ)) {
            const uint32_t immhb = (immh << 3) | immb;
            const size_t eb = static_cast<size_t>(esize / 8u);
            const size_t totalBytes = isQ ? 16u : 8u;
            uint8_t src[16]{};
            uint8_t oldDst[16]{};
            uint8_t dst[16]{};
            std::memcpy(src, &state_.v[rn].lo, 8);
            std::memcpy(src + 8, &state_.v[rn].hi, 8);
            std::memcpy(oldDst, &state_.v[rd].lo, 8);
            std::memcpy(oldDst + 8, &state_.v[rd].hi, 8);
            const bool isLeft = (opc == 0x0Au);
            const bool isAccum = (opc == 0x02u || opc == 0x06u);
            const bool isRound = (opc == 0x04u || opc == 0x06u);
            const bool isInsert = (opc == 0x08u || (opc == 0x0Au && isU));
            const uint32_t shift = isLeft ? (immhb - esize) : (esize * 2u - immhb);
            const uint64_t elemMask = (esize == 64u) ? ~0ULL : ((1ULL << esize) - 1ULL);
            for (size_t off = 0; off < totalBytes; off += eb) {
                uint64_t u = 0;
                uint64_t od = 0;
                std::memcpy(&u, src + off, eb);
                std::memcpy(&od, oldDst + off, eb);
                uint64_t res = 0;
                if (isInsert) {
                    if (isLeft) {
                        const uint64_t mask = (shift >= esize) ? 0ULL : (elemMask & (~0ULL << shift));
                        const uint64_t shv = (shift < esize) ? ((u << shift) & elemMask) : 0ULL;
                        res = (od & ~mask) | (shv & mask);
                    } else {
                        const uint64_t mask = (shift >= esize) ? 0ULL : (elemMask >> shift);
                        const uint64_t shv = (shift < esize) ? (u >> shift) : 0ULL;
                        res = (od & ~mask) | (shv & mask);
                    }
                } else if (isLeft) {
                    res = (shift < esize) ? ((u << shift) & elemMask) : 0ULL;
                } else {
                    uint64_t shv = 0;
                    if (isU) {
                        if (shift < esize) {
                            shv = u >> shift;
                            if (isRound && shift > 0u) shv += (u >> (shift - 1u)) & 1ULL;
                        } else if (isRound && shift == esize && esize > 0u) {
                            shv = (u >> (esize - 1u)) & 1ULL;
                        }
                        shv &= elemMask;
                    } else {
                        int64_t s = 0;
                        if (eb == 1u) { int8_t t = 0; std::memcpy(&t, &u, 1); s = t; }
                        else if (eb == 2u) { int16_t t = 0; std::memcpy(&t, &u, 2); s = t; }
                        else if (eb == 4u) { int32_t t = 0; std::memcpy(&t, &u, 4); s = t; }
                        else { std::memcpy(&s, &u, 8); }
                        if (isRound && shift > 0u) {
                            if (shift < esize) {
                                const uint64_t rnd = (u >> (shift - 1u)) & 1ULL;
                                shv = (static_cast<uint64_t>(s >> shift) + rnd) & elemMask;
                            } else {
                                shv = 0ULL;
                            }
                        } else {
                            const uint32_t sh = (shift >= esize) ? (esize - 1u) : shift;
                            shv = static_cast<uint64_t>(s >> sh) & elemMask;
                        }
                    }
                    res = isAccum ? ((od + shv) & elemMask) : shv;
                }
                std::memcpy(dst + off, &res, eb);
            }
            std::memcpy(&state_.v[rd].lo, dst, 8);
            state_.v[rd].hi = isQ ? [&]() { uint64_t h = 0; std::memcpy(&h, dst + 8, 8); return h; }() : 0ULL;
            const char* mn = "USHR";
            if (opc == 0x00u) mn = isU ? "USHR" : "SSHR";
            else if (opc == 0x02u) mn = isU ? "USRA" : "SSRA";
            else if (opc == 0x04u) mn = isU ? "URSHR" : "SRSHR";
            else if (opc == 0x06u) mn = isU ? "URSRA" : "SRSRA";
            else if (opc == 0x08u) mn = "SRI";
            else if (opc == 0x0Au) mn = isU ? "SLI" : "SHL";
            tr << mn << " V" << rd << ", V" << rn << ", #" << shift;
            outTrace = tr.str();
            state_.pc += 4;
            state_.instructionsExecuted++;
            return EngineStatus::Ok;
        }
    }

    // NEON Vector Shift Left Long by Immediate: SSHLL/SSHLL2/USHLL/USHLL2 (alias SXTL/SXTL2/UXTL/UXTL2 when shift==0)
    if ((insn & 0x9F80FC00u) == 0x0F00A400u) {
        const bool isQ = (insn & 0x40000000u) != 0;
        const bool isU = (insn & 0x20000000u) != 0;
        const uint32_t immh = (insn >> 19) & 0xFu;
        const uint32_t immb = (insn >> 16) & 0x7u;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        if (immh != 0u && (immh & 0x8u) == 0u) {
            uint32_t esize = 0u;
            if (immh & 0x4u) esize = 32u;
            else if (immh & 0x2u) esize = 16u;
            else esize = 8u;
            const uint32_t immhb = (immh << 3) | immb;
            const uint32_t shift = immhb - esize;
            const size_t srcBytes = static_cast<size_t>(esize / 8u);
            const size_t dstBytes = srcBytes * 2u;
            uint8_t src[16]{};
            uint8_t dst[16]{};
            std::memcpy(src, &state_.v[rn].lo, 8);
            std::memcpy(src + 8, &state_.v[rn].hi, 8);
            const size_t srcBase = isQ ? 8u : 0u;
            const size_t lanes = 8u / srcBytes;
            for (size_t i = 0; i < lanes; ++i) {
                uint64_t val = 0;
                if (isU) {
                    std::memcpy(&val, src + srcBase + i * srcBytes, srcBytes);
                } else {
                    int64_t sval = 0;
                    if (srcBytes == 1u) { int8_t t = 0; std::memcpy(&t, src + srcBase + i, 1); sval = t; }
                    else if (srcBytes == 2u) { int16_t t = 0; std::memcpy(&t, src + srcBase + i * 2u, 2); sval = t; }
                    else { int32_t t = 0; std::memcpy(&t, src + srcBase + i * 4u, 4); sval = t; }
                    val = static_cast<uint64_t>(sval);
                }
                const uint64_t res = (shift < esize * 2u) ? (val << shift) : 0ULL;
                std::memcpy(dst + i * dstBytes, &res, dstBytes);
            }
            std::memcpy(&state_.v[rd].lo, dst, 8);
            std::memcpy(&state_.v[rd].hi, dst + 8, 8);
            tr << (isU ? "USHLL" : "SSHLL") << (isQ ? "2" : "") << " V" << rd << ", V" << rn << ", #" << shift;
            outTrace = tr.str();
            state_.pc += 4;
            state_.instructionsExecuted++;
            return EngineStatus::Ok;
        }
    }

    // NEON Scalar Two-Register Misc: SCVTF/UCVTF (fixes 0x5e21d800), FCVTZS/FCVTZU, FCVT*S/*U, ABS, NEG, CM*#0, FCM*#0
    if ((insn & 0xDF3E0C00u) == 0x5E200800u) {
        const bool isU = (insn & 0x20000000u) != 0;
        const bool bit23 = (insn & 0x00800000u) != 0;
        const bool sz = (insn & 0x00400000u) != 0;
        const uint32_t opc = (insn >> 12) & 0x1Fu;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        bool handled = false;
        const char* mnem = "SIMD_S2M";
        uint64_t outLo = 0;
        if (!bit23 && opc == 0x1Du) { // SCVTF / UCVTF scalar (S or D)
            if (!sz) {
                float res = 0.0f;
                if (isU) {
                    uint32_t v = static_cast<uint32_t>(state_.v[rn].lo);
                    res = static_cast<float>(v);
                } else {
                    int32_t v = 0;
                    uint32_t raw = static_cast<uint32_t>(state_.v[rn].lo);
                    std::memcpy(&v, &raw, 4);
                    res = static_cast<float>(v);
                }
                uint32_t bits = 0;
                std::memcpy(&bits, &res, 4);
                outLo = bits;
            } else {
                double res = 0.0;
                if (isU) {
                    res = static_cast<double>(state_.v[rn].lo);
                } else {
                    int64_t v = 0;
                    std::memcpy(&v, &state_.v[rn].lo, 8);
                    res = static_cast<double>(v);
                }
                std::memcpy(&outLo, &res, 8);
            }
            mnem = isU ? "UCVTF" : "SCVTF";
            handled = true;
        } else if (bit23 && (opc == 0x1Au || opc == 0x1Bu || opc == 0x1Cu)) { // FCVT{N,M,P,A,Z}{S,U}
            if (!sz) {
                float fv = 0.0f;
                uint32_t raw = static_cast<uint32_t>(state_.v[rn].lo);
                std::memcpy(&fv, &raw, 4);
                double dv = fv;
                if (opc == 0x1Au) dv = isU ? std::ceil(dv) : std::rint(dv);
                else if (opc == 0x1Bu) dv = std::trunc(dv);
                else dv = std::round(dv);
                if (isU) {
                    uint32_t u = (dv <= 0.0 || std::isnan(dv)) ? 0u :
                        (dv >= 4294967295.0 ? 0xFFFFFFFFu : static_cast<uint32_t>(dv));
                    outLo = u;
                } else {
                    int32_t s = std::isnan(dv) ? 0 :
                        (dv >= 2147483647.0 ? INT32_MAX :
                        (dv <= -2147483648.0 ? INT32_MIN : static_cast<int32_t>(dv)));
                    uint32_t u = 0;
                    std::memcpy(&u, &s, 4);
                    outLo = u;
                }
            } else {
                double dv = 0.0;
                std::memcpy(&dv, &state_.v[rn].lo, 8);
                if (opc == 0x1Au) dv = isU ? std::ceil(dv) : std::rint(dv);
                else if (opc == 0x1Bu) dv = std::trunc(dv);
                else dv = std::round(dv);
                if (isU) {
                    uint64_t u = (dv <= 0.0 || std::isnan(dv)) ? 0ULL :
                        (dv >= 18446744073709551616.0 ? UINT64_MAX : static_cast<uint64_t>(dv));
                    outLo = u;
                } else {
                    int64_t s = std::isnan(dv) ? 0LL :
                        (dv >= 9223372036854775808.0 ? INT64_MAX :
                        (dv <= -9223372036854775808.0 ? INT64_MIN : static_cast<int64_t>(dv)));
                    std::memcpy(&outLo, &s, 8);
                }
            }
            mnem = isU ? "FCVTZU" : "FCVTZS";
            handled = true;
        } else if (bit23 && sz && opc == 0x0Bu) { // ABS / NEG (scalar 64b D)
            int64_t s = 0;
            std::memcpy(&s, &state_.v[rn].lo, 8);
            const uint64_t us = static_cast<uint64_t>(s);
            const uint64_t neg = 0ULL - us;
            outLo = isU ? neg : (s < 0 ? neg : us);
            mnem = isU ? "NEG" : "ABS";
            handled = true;
        } else if (bit23 && sz && (opc == 0x08u || opc == 0x09u || opc == 0x0Au)) { // CMGT/GE/EQ/LE/LT #0 (D)
            int64_t s = 0;
            std::memcpy(&s, &state_.v[rn].lo, 8);
            bool hit = false;
            if (opc == 0x08u) hit = isU ? (s < 0) : (s > 0);
            else if (opc == 0x09u) hit = isU ? (s == 0) : (s >= 0);
            else hit = (s <= 0);
            outLo = hit ? ~0ULL : 0ULL;
            mnem = "SCMP0";
            handled = true;
        } else if (bit23 && (opc == 0x0Cu || opc == 0x0Du || opc == 0x0Eu)) { // FCM* #0 (S/D)
            double dv = 0.0;
            if (!sz) {
                float fv = 0.0f;
                uint32_t raw = static_cast<uint32_t>(state_.v[rn].lo);
                std::memcpy(&fv, &raw, 4);
                dv = fv;
            } else {
                std::memcpy(&dv, &state_.v[rn].lo, 8);
            }
            bool hit = false;
            if (opc == 0x0Cu) hit = isU ? (dv < 0.0) : (dv > 0.0);
            else if (opc == 0x0Du) hit = isU ? (dv == 0.0) : (dv >= 0.0);
            else hit = (dv <= 0.0);
            outLo = hit ? (sz ? ~0ULL : 0xFFFFFFFFULL) : 0ULL;
            mnem = "SFCM0";
            handled = true;
        }
        if (handled) {
            state_.v[rd].lo = outLo;
            state_.v[rd].hi = 0ULL;
            tr << mnem << (sz ? " D" : " S") << rd << ", " << (sz ? "D" : "S") << rn;
            outTrace = tr.str();
            state_.pc += 4;
            state_.instructionsExecuted++;
            return EngineStatus::Ok;
        }
    }

    // NEON Vector Two-Register Misc FP/Conv: SCVTF, UCVTF, FCVTZS/ZU, FABS, FNEG, FSQRT, FRINT*, FCM*#0 (2S/4S/2D)
    if ((insn & 0x9F3E0C00u) == 0x0E200800u) {
        const bool isQ = (insn & 0x40000000u) != 0;
        const bool isU = (insn & 0x20000000u) != 0;
        const bool bit23 = (insn & 0x00800000u) != 0;
        const bool sz = (insn & 0x00400000u) != 0;
        const uint32_t opc = (insn >> 12) & 0x1Fu;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        if (!(sz && !isQ)) {
            const size_t lanes = sz ? 2u : (isQ ? 4u : 2u);
            uint8_t src[16]{};
            uint8_t dst[16]{};
            std::memcpy(src, &state_.v[rn].lo, 8);
            std::memcpy(src + 8, &state_.v[rn].hi, 8);
            bool handled = false;
            const char* mnem = "VFP2M";
            for (size_t i = 0; i < lanes; ++i) {
                const size_t off = i * (sz ? 8u : 4u);
                if (!bit23 && opc == 0x1Du) { // SCVTF / UCVTF
                    if (!sz) {
                        uint32_t raw = 0; std::memcpy(&raw, src + off, 4);
                        float f = 0.0f;
                        if (isU) f = static_cast<float>(raw);
                        else { int32_t s = 0; std::memcpy(&s, &raw, 4); f = static_cast<float>(s); }
                        std::memcpy(dst + off, &f, 4);
                    } else {
                        uint64_t raw = 0; std::memcpy(&raw, src + off, 8);
                        double d = 0.0;
                        if (isU) d = static_cast<double>(raw);
                        else { int64_t s = 0; std::memcpy(&s, &raw, 8); d = static_cast<double>(s); }
                        std::memcpy(dst + off, &d, 8);
                    }
                    mnem = isU ? "UCVTF" : "SCVTF";
                    handled = true;
                } else if (bit23 && opc == 0x1Bu) { // FCVTZS / FCVTZU
                    if (!sz) {
                        float f = 0.0f; std::memcpy(&f, src + off, 4);
                        double dv = std::trunc(static_cast<double>(f));
                        if (isU) {
                            uint32_t u = (dv <= 0.0 || std::isnan(dv)) ? 0u :
                                (dv >= 4294967295.0 ? 0xFFFFFFFFu : static_cast<uint32_t>(dv));
                            std::memcpy(dst + off, &u, 4);
                        } else {
                            int32_t s = std::isnan(dv) ? 0 :
                                (dv >= 2147483647.0 ? INT32_MAX :
                                (dv <= -2147483648.0 ? INT32_MIN : static_cast<int32_t>(dv)));
                            std::memcpy(dst + off, &s, 4);
                        }
                    } else {
                        double dv = 0.0; std::memcpy(&dv, src + off, 8);
                        dv = std::trunc(dv);
                        if (isU) {
                            uint64_t u = (dv <= 0.0 || std::isnan(dv)) ? 0ULL :
                                (dv >= 18446744073709551616.0 ? UINT64_MAX : static_cast<uint64_t>(dv));
                            std::memcpy(dst + off, &u, 8);
                        } else {
                            int64_t s = std::isnan(dv) ? 0LL :
                                (dv >= 9223372036854775808.0 ? INT64_MAX :
                                (dv <= -9223372036854775808.0 ? INT64_MIN : static_cast<int64_t>(dv)));
                            std::memcpy(dst + off, &s, 8);
                        }
                    }
                    mnem = isU ? "FCVTZU" : "FCVTZS";
                    handled = true;
                } else if (bit23 && opc == 0x0Fu) { // FABS / FNEG
                    if (!sz) {
                        float f = 0.0f; std::memcpy(&f, src + off, 4);
                        f = isU ? -f : std::fabs(f);
                        std::memcpy(dst + off, &f, 4);
                    } else {
                        double d = 0.0; std::memcpy(&d, src + off, 8);
                        d = isU ? -d : std::fabs(d);
                        std::memcpy(dst + off, &d, 8);
                    }
                    mnem = isU ? "FNEG" : "FABS";
                    handled = true;
                } else if (bit23 && isU && opc == 0x1Fu) { // FSQRT
                    if (!sz) {
                        float f = 0.0f; std::memcpy(&f, src + off, 4);
                        f = std::sqrt(f);
                        std::memcpy(dst + off, &f, 4);
                    } else {
                        double d = 0.0; std::memcpy(&d, src + off, 8);
                        d = std::sqrt(d);
                        std::memcpy(dst + off, &d, 8);
                    }
                    mnem = "FSQRT";
                    handled = true;
                } else if (opc == 0x18u || opc == 0x19u) { // FRINTN/P/M/Z/A
                    if (!sz) {
                        float f = 0.0f; std::memcpy(&f, src + off, 4);
                        if (opc == 0x18u) f = (!bit23 && !isU) ? std::rint(f) : (!bit23 ? std::ceil(f) : (!isU ? std::floor(f) : std::round(f)));
                        else f = std::trunc(f);
                        std::memcpy(dst + off, &f, 4);
                    } else {
                        double d = 0.0; std::memcpy(&d, src + off, 8);
                        if (opc == 0x18u) d = (!bit23 && !isU) ? std::rint(d) : (!bit23 ? std::ceil(d) : (!isU ? std::floor(d) : std::round(d)));
                        else d = std::trunc(d);
                        std::memcpy(dst + off, &d, 8);
                    }
                    mnem = "FRINT";
                    handled = true;
                } else if (bit23 && (opc == 0x0Cu || opc == 0x0Du || opc == 0x0Eu)) { // FCM* #0
                    double dv = 0.0;
                    if (!sz) { float f = 0.0f; std::memcpy(&f, src + off, 4); dv = f; }
                    else { std::memcpy(&dv, src + off, 8); }
                    bool hit = false;
                    if (opc == 0x0Cu) hit = isU ? (dv < 0.0) : (dv > 0.0);
                    else if (opc == 0x0Du) hit = isU ? (dv == 0.0) : (dv >= 0.0);
                    else hit = (dv <= 0.0);
                    if (!sz) { uint32_t m = hit ? 0xFFFFFFFFu : 0u; std::memcpy(dst + off, &m, 4); }
                    else { uint64_t m = hit ? ~0ULL : 0ULL; std::memcpy(dst + off, &m, 8); }
                    mnem = "FCM0";
                    handled = true;
                }
            }
            if (handled) {
                std::memcpy(&state_.v[rd].lo, dst, 8);
                state_.v[rd].hi = isQ ? [&]() { uint64_t h = 0; std::memcpy(&h, dst + 8, 8); return h; }() : 0ULL;
                tr << mnem << " V" << rd << ", V" << rn;
                outTrace = tr.str();
                state_.pc += 4;
                state_.instructionsExecuted++;
                return EngineStatus::Ok;
            }
        }
    }

    // NEON Scalar Three-Same Integer (64b D) & FP (S/D):
    //   Int: ADD, SUB, CMEQ, CMGT, CMGE, CMHI, CMHS
    //   FP:  FABD, FMULX, FCMEQ, FCMGE, FCMGT, FACGE, FACGT, FRECPS, FRSQRTS
    if ((insn & 0xDF200400u) == 0x5E200400u) {
        const bool isU = (insn & 0x20000000u) != 0;
        const bool bit23 = (insn & 0x00800000u) != 0;
        const bool sz = (insn & 0x00400000u) != 0;
        const uint32_t size = (insn >> 22) & 0x3u;
        const uint32_t rm = (insn >> 16) & 0x1Fu;
        const uint32_t opc = (insn >> 11) & 0x1Fu;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;

        if (opc == 0x1Au || opc == 0x1Bu || opc == 0x1Cu || opc == 0x1Du || opc == 0x1Fu) {
            bool handled = false;
            bool writeCmp = false;
            bool cmpHit = false;
            const char* mnem = "S3SF";
            uint64_t outLo = 0ULL;
            if (!sz) {
                float fa = 0.0f, fb = 0.0f, fres = 0.0f;
                const uint32_t ra = static_cast<uint32_t>(state_.v[rn].lo);
                const uint32_t rb = static_cast<uint32_t>(state_.v[rm].lo);
                std::memcpy(&fa, &ra, 4);
                std::memcpy(&fb, &rb, 4);
                if (opc == 0x1Au && isU && bit23) { fres = std::fabs(fa - fb); mnem = "FABD"; handled = true; }
                else if (opc == 0x1Bu && !isU && !bit23) {
                    fres = ((std::isinf(fa) && fb == 0.0f) || (fa == 0.0f && std::isinf(fb)))
                        ? (std::signbit(fa) != std::signbit(fb) ? -2.0f : 2.0f)
                        : (fa * fb);
                    mnem = "FMULX";
                    handled = true;
                } else if (opc == 0x1Cu) {
                    writeCmp = true;
                    if (!isU && !bit23) { cmpHit = (fa == fb); mnem = "FCMEQ"; handled = true; }
                    else if (isU && !bit23) { cmpHit = (fa >= fb); mnem = "FCMGE"; handled = true; }
                    else if (isU && bit23) { cmpHit = (fa > fb); mnem = "FCMGT"; handled = true; }
                } else if (opc == 0x1Du && isU) {
                    writeCmp = true;
                    if (!bit23) { cmpHit = (std::fabs(fa) >= std::fabs(fb)); mnem = "FACGE"; handled = true; }
                    else { cmpHit = (std::fabs(fa) > std::fabs(fb)); mnem = "FACGT"; handled = true; }
                } else if (opc == 0x1Fu && !isU) {
                    if (!bit23) {
                        fres = ((std::isinf(fa) && fb == 0.0f) || (fa == 0.0f && std::isinf(fb)))
                            ? 2.0f : (2.0f - fa * fb);
                        mnem = "FRECPS";
                        handled = true;
                    } else {
                        fres = ((std::isinf(fa) && fb == 0.0f) || (fa == 0.0f && std::isinf(fb)))
                            ? 1.5f : ((3.0f - fa * fb) * 0.5f);
                        mnem = "FRSQRTS";
                        handled = true;
                    }
                }
                if (handled) {
                    if (writeCmp) {
                        outLo = cmpHit ? 0xFFFFFFFFULL : 0ULL;
                    } else {
                        uint32_t outBits = 0u;
                        std::memcpy(&outBits, &fres, 4);
                        outLo = static_cast<uint64_t>(outBits);
                    }
                }
            } else {
                double da = 0.0, db = 0.0, dres = 0.0;
                std::memcpy(&da, &state_.v[rn].lo, 8);
                std::memcpy(&db, &state_.v[rm].lo, 8);
                if (opc == 0x1Au && isU && bit23) { dres = std::fabs(da - db); mnem = "FABD"; handled = true; }
                else if (opc == 0x1Bu && !isU && !bit23) {
                    dres = ((std::isinf(da) && db == 0.0) || (da == 0.0 && std::isinf(db)))
                        ? (std::signbit(da) != std::signbit(db) ? -2.0 : 2.0)
                        : (da * db);
                    mnem = "FMULX";
                    handled = true;
                } else if (opc == 0x1Cu) {
                    writeCmp = true;
                    if (!isU && !bit23) { cmpHit = (da == db); mnem = "FCMEQ"; handled = true; }
                    else if (isU && !bit23) { cmpHit = (da >= db); mnem = "FCMGE"; handled = true; }
                    else if (isU && bit23) { cmpHit = (da > db); mnem = "FCMGT"; handled = true; }
                } else if (opc == 0x1Du && isU) {
                    writeCmp = true;
                    if (!bit23) { cmpHit = (std::fabs(da) >= std::fabs(db)); mnem = "FACGE"; handled = true; }
                    else { cmpHit = (std::fabs(da) > std::fabs(db)); mnem = "FACGT"; handled = true; }
                } else if (opc == 0x1Fu && !isU) {
                    if (!bit23) {
                        dres = ((std::isinf(da) && db == 0.0) || (da == 0.0 && std::isinf(db)))
                            ? 2.0 : (2.0 - da * db);
                        mnem = "FRECPS";
                        handled = true;
                    } else {
                        dres = ((std::isinf(da) && db == 0.0) || (da == 0.0 && std::isinf(db)))
                            ? 1.5 : ((3.0 - da * db) * 0.5);
                        mnem = "FRSQRTS";
                        handled = true;
                    }
                }
                if (handled) {
                    if (writeCmp) {
                        outLo = cmpHit ? ~0ULL : 0ULL;
                    } else {
                        std::memcpy(&outLo, &dres, 8);
                    }
                }
            }
            if (handled) {
                state_.v[rd].lo = outLo;
                state_.v[rd].hi = 0ULL;
                const char regCh = sz ? 'D' : 'S';
                tr << mnem << " " << regCh << rd << ", " << regCh << rn << ", " << regCh << rm;
                outTrace = tr.str();
                state_.pc += 4;
                state_.instructionsExecuted++;
                return EngineStatus::Ok;
            }
        }

        if (size == 3u) {
            const uint64_t ua = state_.v[rn].lo;
            const uint64_t ub = state_.v[rm].lo;
            int64_t sa = 0, sb = 0;
            std::memcpy(&sa, &ua, 8);
            std::memcpy(&sb, &ub, 8);
            bool handled = false;
            const char* mnem = "S3S";
            uint64_t outLo = 0;
            if (opc == 0x10u) { outLo = isU ? (ua - ub) : (ua + ub); mnem = isU ? "SUB" : "ADD"; handled = true; }
            else if (opc == 0x11u && isU) { outLo = (ua == ub) ? ~0ULL : 0ULL; mnem = "CMEQ"; handled = true; }
            else if (opc == 0x06u) { outLo = (isU ? (ua > ub) : (sa > sb)) ? ~0ULL : 0ULL; mnem = isU ? "CMHI" : "CMGT"; handled = true; }
            else if (opc == 0x07u) { outLo = (isU ? (ua >= ub) : (sa >= sb)) ? ~0ULL : 0ULL; mnem = isU ? "CMHS" : "CMGE"; handled = true; }
            if (handled) {
                state_.v[rd].lo = outLo;
                state_.v[rd].hi = 0ULL;
                tr << mnem << " D" << rd << ", D" << rn << ", D" << rm;
                outTrace = tr.str();
                state_.pc += 4;
                state_.instructionsExecuted++;
                return EngineStatus::Ok;
            }
        }
    }

    // NEON Vector Three-Same FP & Integer: FADD/FSUB/FMUL/FDIV/FMAX/FMIN/FMLA/FMLS/FCM*, MUL/MLA/MLS/SMAX/UMAX/SMIN/UMIN/CM*
    if ((insn & 0x9F200400u) == 0x0E200400u) {
        const bool isQ = (insn & 0x40000000u) != 0;
        const bool isU = (insn & 0x20000000u) != 0;
        const bool bit23 = (insn & 0x00800000u) != 0;
        const uint32_t size = (insn >> 22) & 0x3u;
        const bool sz = (insn & 0x00400000u) != 0;
        const uint32_t rm = (insn >> 16) & 0x1Fu;
        const uint32_t opc = (insn >> 11) & 0x1Fu;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        uint8_t a[16]{}, b[16]{}, d[16]{};
        std::memcpy(a, &state_.v[rn].lo, 8); std::memcpy(a + 8, &state_.v[rn].hi, 8);
        std::memcpy(b, &state_.v[rm].lo, 8); std::memcpy(b + 8, &state_.v[rm].hi, 8);
        std::memcpy(d, &state_.v[rd].lo, 8); std::memcpy(d + 8, &state_.v[rd].hi, 8);
        bool handled = false;
        const char* mnem = "V3S";

        // FP three-same (opc 0x19..0x1F)
        if (!(sz && !isQ) && (opc == 0x19u || opc == 0x1Au || opc == 0x1Bu ||
            opc == 0x1Cu || opc == 0x1Eu || opc == 0x1Fu)) {
            const size_t lanes = sz ? 2u : (isQ ? 4u : 2u);
            for (size_t i = 0; i < lanes; ++i) {
                const size_t off = i * (sz ? 8u : 4u);
                double va = 0.0, vb = 0.0, vd = 0.0;
                if (!sz) {
                    float fa = 0.0f, fb = 0.0f, fd = 0.0f;
                    std::memcpy(&fa, a + off, 4); std::memcpy(&fb, b + off, 4); std::memcpy(&fd, d + off, 4);
                    va = fa; vb = fb; vd = fd;
                } else {
                    std::memcpy(&va, a + off, 8); std::memcpy(&vb, b + off, 8); std::memcpy(&vd, d + off, 8);
                }
                bool writeCmp = false;
                bool cmpHit = false;
                double res = vd;
                if (opc == 0x1Au && !isU) { res = bit23 ? (va - vb) : (va + vb); mnem = bit23 ? "FSUB" : "FADD"; handled = true; }
                else if (opc == 0x1Bu && isU && !bit23) { res = va * vb; mnem = "FMUL"; handled = true; }
                else if (opc == 0x1Fu && isU && !bit23) { res = va / vb; mnem = "FDIV"; handled = true; }
                else if (opc == 0x1Eu && !isU) { res = bit23 ? std::fmin(va, vb) : std::fmax(va, vb); mnem = bit23 ? "FMIN" : "FMAX"; handled = true; }
                else if (opc == 0x19u && !isU) { res = bit23 ? (vd - va * vb) : (vd + va * vb); mnem = bit23 ? "FMLS" : "FMLA"; handled = true; }
                else if (opc == 0x1Cu) {
                    writeCmp = true;
                    if (!isU && !bit23) { cmpHit = (va == vb); mnem = "FCMEQ"; handled = true; }
                    else if (isU && !bit23) { cmpHit = (va >= vb); mnem = "FCMGE"; handled = true; }
                    else if (isU && bit23) { cmpHit = (va > vb); mnem = "FCMGT"; handled = true; }
                }
                if (!handled) break;
                if (writeCmp) {
                    if (!sz) { uint32_t m = cmpHit ? 0xFFFFFFFFu : 0u; std::memcpy(d + off, &m, 4); }
                    else { uint64_t m = cmpHit ? ~0ULL : 0ULL; std::memcpy(d + off, &m, 8); }
                } else {
                    if (!sz) { float f = static_cast<float>(res); std::memcpy(d + off, &f, 4); }
                    else { std::memcpy(d + off, &res, 8); }
                }
            }
        }

        // Integer three-same: MUL/MLA/MLS/SMAX/UMAX/SMIN/UMIN/CMEQ/CMGT/CMGE/CMHI/CMHS
        if (!handled && !(size == 3u && !isQ) &&
            (opc == 0x13u || opc == 0x12u || opc == 0x11u || opc == 0x06u ||
             opc == 0x07u || opc == 0x0Cu || opc == 0x0Du)) {
            const size_t eb = 1u << size;
            const size_t totalBytes = isQ ? 16u : 8u;
            for (size_t off = 0; off < totalBytes; off += eb) {
                uint64_t ua = 0, ub = 0, ud = 0;
                std::memcpy(&ua, a + off, eb);
                std::memcpy(&ub, b + off, eb);
                std::memcpy(&ud, d + off, eb);
                int64_t sa = 0, sb = 0;
                if (eb == 1u) { int8_t t; std::memcpy(&t, &ua, 1); sa = t; std::memcpy(&t, &ub, 1); sb = t; }
                else if (eb == 2u) { int16_t t; std::memcpy(&t, &ua, 2); sa = t; std::memcpy(&t, &ub, 2); sb = t; }
                else if (eb == 4u) { int32_t t; std::memcpy(&t, &ua, 4); sa = t; std::memcpy(&t, &ub, 4); sb = t; }
                else { std::memcpy(&sa, &ua, 8); std::memcpy(&sb, &ub, 8); }
                const uint64_t mask = (eb == 8u) ? ~0ULL : ((1ULL << (eb * 8u)) - 1ULL);
                uint64_t res = 0;
                if (opc == 0x13u && !isU && size < 3u) { res = ua * ub; mnem = "MUL"; handled = true; }
                else if (opc == 0x12u && size < 3u) { res = isU ? (ud - ua * ub) : (ud + ua * ub); mnem = isU ? "MLS" : "MLA"; handled = true; }
                else if (opc == 0x11u && isU) { res = (ua == ub) ? mask : 0ULL; mnem = "CMEQ"; handled = true; }
                else if (opc == 0x06u) { res = (isU ? (ua > ub) : (sa > sb)) ? mask : 0ULL; mnem = isU ? "CMHI" : "CMGT"; handled = true; }
                else if (opc == 0x07u) { res = (isU ? (ua >= ub) : (sa >= sb)) ? mask : 0ULL; mnem = isU ? "CMHS" : "CMGE"; handled = true; }
                else if (opc == 0x0Cu && size < 3u) { res = isU ? (ua > ub ? ua : ub) : static_cast<uint64_t>(sa > sb ? sa : sb); mnem = isU ? "UMAX" : "SMAX"; handled = true; }
                else if (opc == 0x0Du && size < 3u) { res = isU ? (ua < ub ? ua : ub) : static_cast<uint64_t>(sa < sb ? sa : sb); mnem = isU ? "UMIN" : "SMIN"; handled = true; }
                if (!handled) break;
                std::memcpy(d + off, &res, eb);
            }
        }

        // Integer pairwise add: ADDP Vd.T, Vn.T, Vm.T (U=0, opc=0x17; fixes 0x0e21bc21 = ADDP V1.8B, V1.8B, V1.8B)
        if (!handled && !isU && opc == 0x17u && !(size == 3u && !isQ)) {
            const size_t eb = 1u << size;
            const size_t totalBytes = isQ ? 16u : 8u;
            const size_t numLanes = totalBytes / eb;
            const size_t half = numLanes / 2u;
            const uint64_t mask = (eb == 8u) ? ~0ULL : ((1ULL << (eb * 8u)) - 1ULL);
            uint8_t outBuf[16]{};
            for (size_t i = 0; i < half; ++i) {
                uint64_t a0 = 0, a1 = 0, b0 = 0, b1 = 0;
                std::memcpy(&a0, a + (2u * i) * eb, eb);
                std::memcpy(&a1, a + (2u * i + 1u) * eb, eb);
                std::memcpy(&b0, b + (2u * i) * eb, eb);
                std::memcpy(&b1, b + (2u * i + 1u) * eb, eb);
                const uint64_t r0 = (a0 + a1) & mask;
                const uint64_t r1 = (b0 + b1) & mask;
                std::memcpy(outBuf + i * eb, &r0, eb);
                std::memcpy(outBuf + (half + i) * eb, &r1, eb);
            }
            std::memcpy(d, outBuf, 16);
            mnem = "ADDP";
            handled = true;
        }

        // Integer halving/saturating three-same: SHADD/UHADD (0x00), SQADD/UQADD (0x01),
        // SRHADD/URHADD (0x02), SHSUB/UHSUB (0x04), SQSUB/UQSUB (0x05).
        // Fixes 0x6e210e31 = UQADD V17.16B, V17.16B, V1.16B at 0x315ea9c on VCGlobalAsyncThread.
        if (!handled && !(size == 3u && !isQ) &&
            (opc == 0x01u || opc == 0x05u ||
             (size < 3u && (opc == 0x00u || opc == 0x02u || opc == 0x04u)))) {
            const size_t eb = 1u << size;
            const size_t totalBytes = isQ ? 16u : 8u;
            const uint64_t mask = (eb == 8u) ? ~0ULL : ((1ULL << (eb * 8u)) - 1ULL);
            auto arithShr1 = [](int64_t x) -> int64_t {
                const uint64_t ux = static_cast<uint64_t>(x);
                return static_cast<int64_t>((ux >> 1) | (ux & (1ULL << 63)));
            };
            const int64_t smin64 = static_cast<int64_t>(1ULL << 63);
            const int64_t smax64 = static_cast<int64_t>(~(1ULL << 63));
            for (size_t off = 0; off < totalBytes; off += eb) {
                uint64_t ua = 0, ub = 0;
                std::memcpy(&ua, a + off, eb);
                std::memcpy(&ub, b + off, eb);
                int64_t sa = 0, sb = 0;
                if (eb == 1u) { int8_t t; std::memcpy(&t, &ua, 1); sa = t; std::memcpy(&t, &ub, 1); sb = t; }
                else if (eb == 2u) { int16_t t; std::memcpy(&t, &ua, 2); sa = t; std::memcpy(&t, &ub, 2); sb = t; }
                else if (eb == 4u) { int32_t t; std::memcpy(&t, &ua, 4); sa = t; std::memcpy(&t, &ub, 4); sb = t; }
                else { std::memcpy(&sa, &ua, 8); std::memcpy(&sb, &ub, 8); }
                uint64_t res = 0;
                if (opc == 0x00u) {
                    if (isU) {
                        res = (ua + ub) >> 1;
                        mnem = "UHADD";
                    } else {
                        res = static_cast<uint64_t>(arithShr1(sa + sb)) & mask;
                        mnem = "SHADD";
                    }
                    handled = true;
                } else if (opc == 0x02u) {
                    if (isU) {
                        res = (ua + ub + 1ULL) >> 1;
                        mnem = "URHADD";
                    } else {
                        res = static_cast<uint64_t>(arithShr1(sa + sb + 1LL)) & mask;
                        mnem = "SRHADD";
                    }
                    handled = true;
                } else if (opc == 0x04u) {
                    if (isU) {
                        res = static_cast<uint64_t>(arithShr1(static_cast<int64_t>(ua) - static_cast<int64_t>(ub))) & mask;
                        mnem = "UHSUB";
                    } else {
                        res = static_cast<uint64_t>(arithShr1(sa - sb)) & mask;
                        mnem = "SHSUB";
                    }
                    handled = true;
                } else if (opc == 0x01u) {
                    if (isU) {
                        const uint64_t sum = ua + ub;
                        res = (eb == 8u) ? ((sum < ua) ? ~0ULL : sum) : ((sum > mask) ? mask : sum);
                        mnem = "UQADD";
                    } else if (eb == 8u) {
                        const uint64_t usum = static_cast<uint64_t>(sa) + static_cast<uint64_t>(sb);
                        int64_t ssum = 0;
                        std::memcpy(&ssum, &usum, 8);
                        if (((sa ^ sb) >= 0) && ((sa ^ ssum) < 0)) {
                            ssum = (sa < 0) ? smin64 : smax64;
                        }
                        res = static_cast<uint64_t>(ssum);
                        mnem = "SQADD";
                    } else {
                        const int64_t smin = -(1LL << (eb * 8u - 1u));
                        const int64_t smax = (1LL << (eb * 8u - 1u)) - 1LL;
                        int64_t ssum = sa + sb;
                        if (ssum < smin) ssum = smin;
                        else if (ssum > smax) ssum = smax;
                        res = static_cast<uint64_t>(ssum) & mask;
                        mnem = "SQADD";
                    }
                    handled = true;
                } else if (opc == 0x05u) {
                    if (isU) {
                        res = (ua < ub) ? 0ULL : (ua - ub);
                        mnem = "UQSUB";
                    } else if (eb == 8u) {
                        const uint64_t udiff = static_cast<uint64_t>(sa) - static_cast<uint64_t>(sb);
                        int64_t sdiff = 0;
                        std::memcpy(&sdiff, &udiff, 8);
                        if (((sa ^ sb) < 0) && ((sa ^ sdiff) < 0)) {
                            sdiff = (sa < 0) ? smin64 : smax64;
                        }
                        res = static_cast<uint64_t>(sdiff);
                        mnem = "SQSUB";
                    } else {
                        const int64_t smin = -(1LL << (eb * 8u - 1u));
                        const int64_t smax = (1LL << (eb * 8u - 1u)) - 1LL;
                        int64_t sdiff = sa - sb;
                        if (sdiff < smin) sdiff = smin;
                        else if (sdiff > smax) sdiff = smax;
                        res = static_cast<uint64_t>(sdiff) & mask;
                        mnem = "SQSUB";
                    }
                    handled = true;
                }
                if (!handled) break;
                std::memcpy(d + off, &res, eb);
            }
        }

        // Integer variable shift three-same: SSHL (U=0, opc=0x08) / USHL (U=1, opc=0x08)
        // Encoding: 0 Q U 01110 size 1 Rm 01000 1 Rn Rd (Vn shifted by SInt(Vm<7:0>))
        // Fixes 0x6e754673/6e724692/6e7444d4/6e7144d1 = USHL Vd.8H, Vn.8H, Vm.8H at 0x315eb24..0x315eb38.
        if (!handled && opc == 0x08u && !(size == 3u && !isQ)) {
            const size_t eb = 1u << size;
            const size_t ebits = eb * 8u;
            const size_t totalBytes = isQ ? 16u : 8u;
            const uint64_t mask = (eb == 8u) ? ~0ULL : ((1ULL << ebits) - 1ULL);
            const uint64_t signBit = 1ULL << (ebits - 1u);
            for (size_t off = 0; off < totalBytes; off += eb) {
                uint64_t ua = 0, ub = 0;
                std::memcpy(&ua, a + off, eb);
                std::memcpy(&ub, b + off, eb);
                const int shift = static_cast<int>(static_cast<int8_t>(ub & 0xFFu));
                uint64_t res = 0;
                if (shift >= 0) {
                    const size_t ls = static_cast<size_t>(shift);
                    res = (ls >= ebits) ? 0ULL : ((ua << ls) & mask);
                } else {
                    const size_t rs = static_cast<size_t>(-shift);
                    if (isU) {
                        res = (rs >= ebits) ? 0ULL : (ua >> rs);
                    } else {
                        const bool neg = (ua & signBit) != 0;
                        if (rs >= ebits) {
                            res = neg ? mask : 0ULL;
                        } else {
                            const uint64_t fill = neg ? ((~0ULL << (ebits - rs)) & mask) : 0ULL;
                            res = ((ua >> rs) | fill) & mask;
                        }
                    }
                }
                std::memcpy(d + off, &res, eb);
            }
            mnem = isU ? "USHL" : "SSHL";
            handled = true;
        }

        if (handled) {
            std::memcpy(&state_.v[rd].lo, d, 8);
            state_.v[rd].hi = isQ ? [&]() { uint64_t h = 0; std::memcpy(&h, d + 8, 8); return h; }() : 0ULL;
            tr << mnem << " V" << rd << ", V" << rn << ", V" << rm;
            outTrace = tr.str();
            state_.pc += 4;
            state_.instructionsExecuted++;
            return EngineStatus::Ok;
        }
    }

    // NEON DUP Vd.T, Vn.T[idx] (element)
    if ((insn & 0xBFE0FC00u) == 0x0E000400u) {
        const bool isQ = (insn & 0x40000000u) != 0;
        const uint32_t imm5 = (insn >> 16) & 0x1Fu;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        size_t eb = 0, idx = 0;
        if (imm5 & 1u) { eb = 1u; idx = imm5 >> 1; }
        else if (imm5 & 2u) { eb = 2u; idx = imm5 >> 2; }
        else if (imm5 & 4u) { eb = 4u; idx = imm5 >> 3; }
        else if (imm5 & 8u) { eb = 8u; idx = imm5 >> 4; }
        if (eb != 0u && !(eb == 8u && !isQ) && (idx + 1u) * eb <= 16u) {
            uint8_t src[16]{}, dst[16]{};
            std::memcpy(src, &state_.v[rn].lo, 8);
            std::memcpy(src + 8, &state_.v[rn].hi, 8);
            const size_t total = isQ ? 16u : 8u;
            for (size_t off = 0; off < total; off += eb) {
                std::memcpy(dst + off, src + idx * eb, eb);
            }
            std::memcpy(&state_.v[rd].lo, dst, 8);
            state_.v[rd].hi = isQ ? [&]() { uint64_t h = 0; std::memcpy(&h, dst + 8, 8); return h; }() : 0ULL;
            tr << "DUP V" << rd << ", V" << rn << "[" << idx << "]";
            outTrace = tr.str();
            state_.pc += 4;
            state_.instructionsExecuted++;
            return EngineStatus::Ok;
        }
    }

    // NEON INS Vd.T[dst], Vn.T[src] (element)
    if ((insn & 0xFFE08400u) == 0x6E000400u) {
        const uint32_t imm5 = (insn >> 16) & 0x1Fu;
        const uint32_t imm4 = (insn >> 11) & 0xFu;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        size_t eb = 0, dstIdx = 0, srcIdx = 0;
        if (imm5 & 1u) { eb = 1u; dstIdx = imm5 >> 1; srcIdx = imm4; }
        else if (imm5 & 2u) { eb = 2u; dstIdx = imm5 >> 2; srcIdx = imm4 >> 1; }
        else if (imm5 & 4u) { eb = 4u; dstIdx = imm5 >> 3; srcIdx = imm4 >> 2; }
        else if (imm5 & 8u) { eb = 8u; dstIdx = imm5 >> 4; srcIdx = imm4 >> 3; }
        if (eb != 0u && (dstIdx + 1u) * eb <= 16u && (srcIdx + 1u) * eb <= 16u) {
            uint8_t src[16]{}, dst[16]{};
            std::memcpy(src, &state_.v[rn].lo, 8); std::memcpy(src + 8, &state_.v[rn].hi, 8);
            std::memcpy(dst, &state_.v[rd].lo, 8); std::memcpy(dst + 8, &state_.v[rd].hi, 8);
            std::memcpy(dst + dstIdx * eb, src + srcIdx * eb, eb);
            std::memcpy(&state_.v[rd].lo, dst, 8);
            std::memcpy(&state_.v[rd].hi, dst + 8, 8);
            tr << "INS V" << rd << "[" << dstIdx << "], V" << rn << "[" << srcIdx << "]";
            outTrace = tr.str();
            state_.pc += 4;
            state_.instructionsExecuted++;
            return EngineStatus::Ok;
        }
    }

    // NEON EXT Vd, Vn, Vm, #imm4 (8B / 16B)
    if ((insn & 0xBFE08400u) == 0x2E000000u) {
        const bool isQ = (insn & 0x40000000u) != 0;
        const uint32_t rm = (insn >> 16) & 0x1Fu;
        const uint32_t imm4 = (insn >> 11) & 0xFu;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        const size_t total = isQ ? 16u : 8u;
        if (imm4 < total) {
            uint8_t concat[32]{};
            std::memcpy(concat, &state_.v[rn].lo, 8);
            if (isQ) {
                std::memcpy(concat + 8, &state_.v[rn].hi, 8);
                std::memcpy(concat + 16, &state_.v[rm].lo, 8);
                std::memcpy(concat + 24, &state_.v[rm].hi, 8);
            } else {
                std::memcpy(concat + 8, &state_.v[rm].lo, 8);
            }
            uint8_t dst[16]{};
            std::memcpy(dst, concat + imm4, total);
            std::memcpy(&state_.v[rd].lo, dst, 8);
            state_.v[rd].hi = isQ ? [&]() { uint64_t h = 0; std::memcpy(&h, dst + 8, 8); return h; }() : 0ULL;
            tr << "EXT V" << rd << ", V" << rn << ", V" << rm << ", #" << imm4;
            outTrace = tr.str();
            state_.pc += 4;
            state_.instructionsExecuted++;
            return EngineStatus::Ok;
        }
    }

    // NEON Table Lookup: TBL / TBX Vd.T, {Vn..}, Vm.T (8B / 16B, len 0..3 -> 1..4 regs)
    // Encoding: 0 Q 0 01110 000 Rm 0 len op 0 0 Rn Rd
    // Fixes 0x0e150296 = TBL V22.8B, {V20.16B}, V21.8B at 0x315eae8 on VCGlobalAsyncThread.
    if ((insn & 0xBFE08C00u) == 0x0E000000u) {
        const bool isQ = (insn & 0x40000000u) != 0;
        const uint32_t rm = (insn >> 16) & 0x1Fu;
        const uint32_t len = (insn >> 13) & 0x3u;
        const bool isTbx = (insn & 0x00001000u) != 0;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        const size_t numRegs = static_cast<size_t>(len) + 1u;
        const size_t tableBytes = numRegs * 16u;
        uint8_t table[64]{};
        for (size_t k = 0; k < numRegs; ++k) {
            const uint32_t vr = (rn + static_cast<uint32_t>(k)) & 0x1Fu;
            std::memcpy(table + k * 16u, &state_.v[vr].lo, 8);
            std::memcpy(table + k * 16u + 8u, &state_.v[vr].hi, 8);
        }
        uint8_t indices[16]{}, dst[16]{};
        std::memcpy(indices, &state_.v[rm].lo, 8);
        std::memcpy(indices + 8, &state_.v[rm].hi, 8);
        if (isTbx) {
            std::memcpy(dst, &state_.v[rd].lo, 8);
            std::memcpy(dst + 8, &state_.v[rd].hi, 8);
        }
        const size_t total = isQ ? 16u : 8u;
        for (size_t i = 0; i < total; ++i) {
            const uint8_t idx = indices[i];
            if (idx < tableBytes) {
                dst[i] = table[idx];
            } else if (!isTbx) {
                dst[i] = 0u;
            }
        }
        std::memcpy(&state_.v[rd].lo, dst, 8);
        state_.v[rd].hi = isQ ? [&]() { uint64_t h = 0; std::memcpy(&h, dst + 8, 8); return h; }() : 0ULL;
        tr << (isTbx ? "TBX" : "TBL") << " V" << rd << ", {V" << rn << ".." << numRegs << "}, V" << rm;
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // NEON AdvSIMD Three-Different: SADDL/UADDL/SADDW/UADDW/SSUBL/USUBL/SSUBW/USUBW/
    // ADDHN/RADDHN/SABAL/UABAL/SUBHN/RSUBHN/SABDL/UABDL/SMLAL/UMLAL/SMLSL/UMLSL/SMULL/UMULL
    // Encoding: 0 Q U 01110 size 1 Rm opcode 00 Rn Rd
    // Fixes 0x0e3210b5 = SADDW V21.8H, V5.8H, V18.8B at 0x315eb1c on VCGlobalAsyncThread.
    if ((insn & 0x9F200C00u) == 0x0E200000u) {
        const bool isQ = (insn & 0x40000000u) != 0;
        const bool isU = (insn & 0x20000000u) != 0;
        const uint32_t size = (insn >> 22) & 0x3u;
        const uint32_t rm = (insn >> 16) & 0x1Fu;
        const uint32_t opc = (insn >> 12) & 0xFu;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        if (size < 3u) {
            const size_t eb = 1u << size;       // 1, 2, 4
            const size_t wEb = eb * 2u;         // 2, 4, 8
            const size_t lanes = 8u / eb;       // 8, 4, 2
            const size_t halfOff = isQ ? 8u : 0u;
            uint8_t nBytes[16]{}, mBytes[16]{}, dBytes[16]{};
            std::memcpy(nBytes, &state_.v[rn].lo, 8);
            std::memcpy(nBytes + 8, &state_.v[rn].hi, 8);
            std::memcpy(mBytes, &state_.v[rm].lo, 8);
            std::memcpy(mBytes + 8, &state_.v[rm].hi, 8);
            std::memcpy(dBytes, &state_.v[rd].lo, 8);
            std::memcpy(dBytes + 8, &state_.v[rd].hi, 8);

            auto loadNarrow = [&](const uint8_t* buf, size_t off) -> uint64_t {
                if (eb == 1u) {
                    return isU ? static_cast<uint64_t>(buf[off])
                               : static_cast<uint64_t>(static_cast<int64_t>(static_cast<int8_t>(buf[off])));
                }
                if (eb == 2u) {
                    uint16_t u = 0; std::memcpy(&u, buf + off, 2);
                    return isU ? static_cast<uint64_t>(u)
                               : static_cast<uint64_t>(static_cast<int64_t>(static_cast<int16_t>(u)));
                }
                uint32_t u = 0; std::memcpy(&u, buf + off, 4);
                return isU ? static_cast<uint64_t>(u)
                           : static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(u)));
            };
            auto loadWide = [&](const uint8_t* buf, size_t off) -> uint64_t {
                if (wEb == 2u) {
                    uint16_t u = 0; std::memcpy(&u, buf + off, 2);
                    return static_cast<uint64_t>(u);
                }
                if (wEb == 4u) {
                    uint32_t u = 0; std::memcpy(&u, buf + off, 4);
                    return static_cast<uint64_t>(u);
                }
                uint64_t u = 0; std::memcpy(&u, buf + off, 8);
                return u;
            };
            auto storeWide = [&](uint8_t* buf, size_t off, uint64_t val) {
                if (wEb == 2u) { uint16_t u = static_cast<uint16_t>(val); std::memcpy(buf + off, &u, 2); }
                else if (wEb == 4u) { uint32_t u = static_cast<uint32_t>(val); std::memcpy(buf + off, &u, 4); }
                else { std::memcpy(buf + off, &val, 8); }
            };
            auto storeNarrow = [&](uint8_t* buf, size_t off, uint64_t val) {
                if (eb == 1u) { buf[off] = static_cast<uint8_t>(val); }
                else if (eb == 2u) { uint16_t u = static_cast<uint16_t>(val); std::memcpy(buf + off, &u, 2); }
                else { uint32_t u = static_cast<uint32_t>(val); std::memcpy(buf + off, &u, 4); }
            };
            auto absDiff = [&](uint64_t a, uint64_t b) -> uint64_t {
                if (isU) return (a >= b) ? (a - b) : (b - a);
                const int64_t sa = static_cast<int64_t>(a);
                const int64_t sb = static_cast<int64_t>(b);
                return (sa >= sb) ? static_cast<uint64_t>(sa - sb) : static_cast<uint64_t>(sb - sa);
            };

            const char* mnem = nullptr;
            uint8_t outBytes[16]{};
            bool isNarrowOut = false;
            if (opc == 0x4u || opc == 0x6u) {
                isNarrowOut = true;
                if (isQ) std::memcpy(outBytes, dBytes, 8);
            }
            for (size_t i = 0; i < lanes; ++i) {
                const size_t nOff = halfOff + i * eb;
                const size_t wOff = i * wEb;
                const uint64_t nv = loadNarrow(nBytes, nOff);
                const uint64_t mv = loadNarrow(mBytes, nOff);
                const uint64_t nw = loadWide(nBytes, wOff);
                const uint64_t mw = loadWide(mBytes, wOff);
                const uint64_t dw = loadWide(dBytes, wOff);
                uint64_t res = 0;
                switch (opc) {
                    case 0x0u: res = nv + mv; mnem = isU ? "UADDL" : "SADDL"; break;
                    case 0x1u: res = nw + mv; mnem = isU ? "UADDW" : "SADDW"; break;
                    case 0x2u: res = nv - mv; mnem = isU ? "USUBL" : "SSUBL"; break;
                    case 0x3u: res = nw - mv; mnem = isU ? "USUBW" : "SSUBW"; break;
                    case 0x4u: {
                        const uint64_t r = isU ? (1ULL << (eb * 8u - 1u)) : 0ULL;
                        res = (nw + mw + r) >> (eb * 8u);
                        mnem = isU ? "RADDHN" : "ADDHN";
                        break;
                    }
                    case 0x5u: res = dw + absDiff(nv, mv); mnem = isU ? "UABAL" : "SABAL"; break;
                    case 0x6u: {
                        const uint64_t r = isU ? (1ULL << (eb * 8u - 1u)) : 0ULL;
                        res = (nw - mw + r) >> (eb * 8u);
                        mnem = isU ? "RSUBHN" : "SUBHN";
                        break;
                    }
                    case 0x7u: res = absDiff(nv, mv); mnem = isU ? "UABDL" : "SABDL"; break;
                    case 0x8u: res = dw + (nv * mv); mnem = isU ? "UMLAL" : "SMLAL"; break;
                    case 0xAu: res = dw - (nv * mv); mnem = isU ? "UMLSL" : "SMLSL"; break;
                    case 0xCu: res = nv * mv; mnem = isU ? "UMULL" : "SMULL"; break;
                    default: break;
                }
                if (!mnem) break;
                if (isNarrowOut) storeNarrow(outBytes, nOff, res);
                else storeWide(outBytes, wOff, res);
            }
            if (mnem) {
                std::memcpy(&state_.v[rd].lo, outBytes, 8);
                std::memcpy(&state_.v[rd].hi, outBytes + 8, 8);
                tr << mnem << (isQ ? "2" : "") << " V" << rd << ", V" << rn << ", V" << rm;
                outTrace = tr.str();
                state_.pc += 4;
                state_.instructionsExecuted++;
                return EngineStatus::Ok;
            }
        }
    }

    // NEON Permute: UZP1/UZP2, TRN1/TRN2, ZIP1/ZIP2 (8B/16B/4H/8H/2S/4S/2D)
    if ((insn & 0xBF208C00u) == 0x0E000800u) {
        const bool isQ = (insn & 0x40000000u) != 0;
        const uint32_t size = (insn >> 22) & 0x3u;
        const uint32_t rm = (insn >> 16) & 0x1Fu;
        const uint32_t opc = (insn >> 12) & 0x7u;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        if (opc >= 1u && opc <= 7u && opc != 4u && !(size == 3u && !isQ)) {
            const size_t eb = 1u << size;
            const size_t total = isQ ? 16u : 8u;
            const size_t lanes = total / eb;
            uint8_t a[16]{}, b[16]{}, d[16]{};
            std::memcpy(a, &state_.v[rn].lo, 8); std::memcpy(a + 8, &state_.v[rn].hi, 8);
            std::memcpy(b, &state_.v[rm].lo, 8); std::memcpy(b + 8, &state_.v[rm].hi, 8);
            const char* mnem = "PERM";
            if (opc == 1u || opc == 5u) { // UZP1 / UZP2
                const size_t part = (opc == 5u) ? 1u : 0u;
                for (size_t i = 0; i < lanes; ++i) {
                    const size_t idx = i * 2u + part;
                    const uint8_t* src = (idx < lanes) ? a : b;
                    std::memcpy(d + i * eb, src + (idx % lanes) * eb, eb);
                }
                mnem = part ? "UZP2" : "UZP1";
            } else if (opc == 2u || opc == 6u) { // TRN1 / TRN2
                const size_t part = (opc == 6u) ? 1u : 0u;
                for (size_t i = 0; i < lanes; i += 2u) {
                    std::memcpy(d + i * eb, a + (i + part) * eb, eb);
                    std::memcpy(d + (i + 1u) * eb, b + (i + part) * eb, eb);
                }
                mnem = part ? "TRN2" : "TRN1";
            } else { // ZIP1 (3) / ZIP2 (7)
                const size_t half = (opc == 7u) ? (lanes / 2u) : 0u;
                for (size_t i = 0; i < lanes / 2u; ++i) {
                    std::memcpy(d + (i * 2u) * eb, a + (half + i) * eb, eb);
                    std::memcpy(d + (i * 2u + 1u) * eb, b + (half + i) * eb, eb);
                }
                mnem = (opc == 7u) ? "ZIP2" : "ZIP1";
            }
            std::memcpy(&state_.v[rd].lo, d, 8);
            state_.v[rd].hi = isQ ? [&]() { uint64_t h = 0; std::memcpy(&h, d + 8, 8); return h; }() : 0ULL;
            tr << mnem << " V" << rd << ", V" << rn << ", V" << rm;
            outTrace = tr.str();
            state_.pc += 4;
            state_.instructionsExecuted++;
            return EngineStatus::Ok;
        }
    }

    // NEON Scalar Shift by Immediate: SSHR, USHR, SHL (64b D)
    if ((insn & 0xDF800400u) == 0x5F000400u) {
        const bool isU = (insn & 0x20000000u) != 0;
        const uint32_t immh = (insn >> 19) & 0xFu;
        const uint32_t immb = (insn >> 16) & 0x7u;
        const uint32_t opc = (insn >> 11) & 0x1Fu;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        if ((immh & 0x8u) != 0u && (opc == 0x00u || opc == 0x0Au)) {
            const uint32_t immhb = (immh << 3) | immb;
            const bool isLeft = (opc == 0x0Au);
            const uint32_t shift = isLeft ? (immhb - 64u) : (128u - immhb);
            const uint64_t u = state_.v[rn].lo;
            uint64_t res = 0;
            if (isLeft) {
                res = (shift < 64u) ? (u << shift) : 0ULL;
            } else if (isU) {
                res = (shift < 64u) ? (u >> shift) : 0ULL;
            } else {
                int64_t s = 0;
                std::memcpy(&s, &u, 8);
                res = static_cast<uint64_t>(s >> (shift >= 64u ? 63u : shift));
            }
            state_.v[rd].lo = res;
            state_.v[rd].hi = 0ULL;
            tr << (isLeft ? "SHL" : (isU ? "USHR" : "SSHR")) << " D" << rd << ", D" << rn << ", #" << shift;
            outTrace = tr.str();
            state_.pc += 4;
            state_.instructionsExecuted++;
            return EngineStatus::Ok;
        }
    }

    // NEON Scalar DUP <V><d>, <Vn>.<T>[<index>] (alias MOV B/H/S/D; fixes 0x5e0c0403 = MOV S3, V0.S[1])
    if ((insn & 0xFFE0FC00u) == 0x5E000400u) {
        const uint32_t imm5 = (insn >> 16) & 0x1Fu;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        size_t eb = 0, idx = 0;
        const char* pfx = "B";
        if (imm5 & 1u) { eb = 1u; idx = imm5 >> 1; pfx = "B"; }
        else if (imm5 & 2u) { eb = 2u; idx = imm5 >> 2; pfx = "H"; }
        else if (imm5 & 4u) { eb = 4u; idx = imm5 >> 3; pfx = "S"; }
        else if (imm5 & 8u) { eb = 8u; idx = imm5 >> 4; pfx = "D"; }
        if (eb != 0u && (idx + 1u) * eb <= 16u) {
            uint8_t src[16]{}, dst[16]{};
            std::memcpy(src, &state_.v[rn].lo, 8);
            std::memcpy(src + 8, &state_.v[rn].hi, 8);
            std::memcpy(dst, src + idx * eb, eb);
            std::memcpy(&state_.v[rd].lo, dst, 8);
            state_.v[rd].hi = 0ULL;
            tr << "MOV " << pfx << rd << ", V" << rn << "." << pfx << "[" << idx << "]";
            outTrace = tr.str();
            state_.pc += 4;
            state_.instructionsExecuted++;
            return EngineStatus::Ok;
        }
    }

    // NEON Scalar & Vector FP multiply / FMA by element: FMLA / FMLS / FMUL / FMULX (.S/.2S/.4S/.D/.2D)
    if ((insn & 0x8F800400u) == 0x0F800000u) {
        const bool isScalar = (insn & 0x10000000u) != 0;
        const bool isQ = (insn & 0x40000000u) != 0;
        const bool isU = (insn & 0x20000000u) != 0;
        const bool isD = (insn & 0x00400000u) != 0;
        const uint32_t bitL = (insn >> 21) & 1u;
        const uint32_t bitM = (insn >> 20) & 1u;
        const uint32_t rm4 = (insn >> 16) & 0xFu;
        const uint32_t rm = (bitM << 4) | rm4;
        const uint32_t opcode = (insn >> 12) & 0xFu;
        const uint32_t bitH = (insn >> 11) & 1u;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        const bool validWidth = isScalar ? isQ : (!isD || isQ);
        const bool validIdx = !isD || (bitL == 0u);
        const bool isFmla = (!isU && opcode == 0x1u);
        const bool isFmls = (!isU && opcode == 0x5u);
        const bool isFmul = (!isU && opcode == 0x9u);
        const bool isFmulx = (isU && opcode == 0x9u);
        if (validWidth && validIdx && (isFmla || isFmls || isFmul || isFmulx)) {
            const size_t idx = isD ? static_cast<size_t>(bitH) : static_cast<size_t>((bitH << 1) | bitL);
            uint8_t srcN[16]{}, srcM[16]{}, dst[16]{};
            std::memcpy(srcN, &state_.v[rn].lo, 8); std::memcpy(srcN + 8, &state_.v[rn].hi, 8);
            std::memcpy(srcM, &state_.v[rm].lo, 8); std::memcpy(srcM + 8, &state_.v[rm].hi, 8);
            std::memcpy(dst, &state_.v[rd].lo, 8); std::memcpy(dst + 8, &state_.v[rd].hi, 8);
            const size_t lanes = isScalar ? 1u : (isD ? 2u : (isQ ? 4u : 2u));
            if (isD) {
                double m = 0.0;
                std::memcpy(&m, srcM + idx * 8u, 8);
                uint8_t out[16]{};
                if (!isScalar) std::memcpy(out, dst, 16);
                for (size_t i = 0; i < lanes; ++i) {
                    double a = 0.0, d = 0.0;
                    std::memcpy(&a, srcN + i * 8u, 8);
                    std::memcpy(&d, dst + i * 8u, 8);
                    double r = 0.0;
                    if (isFmla) r = std::fma(a, m, d);
                    else if (isFmls) r = std::fma(-a, m, d);
                    else if (isFmulx && ((a == 0.0 && std::isinf(m)) || (std::isinf(a) && m == 0.0))) {
                        r = std::copysign(2.0, a * m);
                    } else {
                        r = a * m;
                    }
                    std::memcpy(out + i * 8u, &r, 8);
                }
                std::memcpy(&state_.v[rd].lo, out, 8);
                std::memcpy(&state_.v[rd].hi, out + 8, 8);
            } else {
                float m = 0.0f;
                std::memcpy(&m, srcM + idx * 4u, 4);
                uint8_t out[16]{};
                if (!isScalar && isQ) std::memcpy(out, dst, 16);
                for (size_t i = 0; i < lanes; ++i) {
                    float a = 0.0f, d = 0.0f;
                    std::memcpy(&a, srcN + i * 4u, 4);
                    std::memcpy(&d, dst + i * 4u, 4);
                    float r = 0.0f;
                    if (isFmla) r = std::fmaf(a, m, d);
                    else if (isFmls) r = std::fmaf(-a, m, d);
                    else if (isFmulx && ((a == 0.0f && std::isinf(m)) || (std::isinf(a) && m == 0.0f))) {
                        r = std::copysignf(2.0f, a * m);
                    } else {
                        r = a * m;
                    }
                    std::memcpy(out + i * 4u, &r, 4);
                }
                std::memcpy(&state_.v[rd].lo, out, 8);
                std::memcpy(&state_.v[rd].hi, out + 8, 8);
            }
            const char* mnem = isFmla ? "FMLA" : (isFmls ? "FMLS" : (isFmulx ? "FMULX" : "FMUL"));
            tr << mnem << " V" << rd << ", V" << rn << ", V" << rm << (isD ? ".D[" : ".S[") << idx << "]";
            outTrace = tr.str();
            state_.pc += 4;
            state_.instructionsExecuted++;
            return EngineStatus::Ok;
        }
    }

    // NEON Scalar Pairwise FADDP Sd, Vn.2S / Dd, Vn.2D
    if ((insn & 0xFFBFFC00u) == 0x7E30D800u) {
        const bool isD = (insn & 0x00400000u) != 0;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rd = insn & 0x1Fu;
        if (isD) {
            double a = 0.0, b = 0.0;
            std::memcpy(&a, &state_.v[rn].lo, 8);
            std::memcpy(&b, &state_.v[rn].hi, 8);
            const double r = a + b;
            std::memcpy(&state_.v[rd].lo, &r, 8);
            state_.v[rd].hi = 0ULL;
            tr << "FADDP D" << rd << ", V" << rn << ".2D";
        } else {
            uint32_t ba = static_cast<uint32_t>(state_.v[rn].lo & 0xFFFFFFFFULL);
            uint32_t bb = static_cast<uint32_t>((state_.v[rn].lo >> 32) & 0xFFFFFFFFULL);
            float a = 0.0f, b = 0.0f;
            std::memcpy(&a, &ba, 4);
            std::memcpy(&b, &bb, 4);
            const float r = a + b;
            uint32_t br = 0;
            std::memcpy(&br, &r, 4);
            state_.v[rd].lo = static_cast<uint64_t>(br);
            state_.v[rd].hi = 0ULL;
            tr << "FADDP S" << rd << ", V" << rn << ".2S";
        }
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // Advanced SIMD load/store multiple structures (LD1..LD4 / ST1..ST4, no-offset & post-index)
    if ((insn & 0xBFBF0000u) == 0x0C000000u || (insn & 0xBFA00000u) == 0x0C800000u) {
        const bool isPost = (insn & 0x00800000u) != 0;
        const bool q = (insn & 0x40000000u) != 0;
        const bool isLoad = (insn & 0x00400000u) != 0;
        const uint32_t rm = (insn >> 16) & 0x1Fu;
        const uint32_t opcode = (insn >> 12) & 0xFu;
        const uint32_t size = (insn >> 10) & 0x3u;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rt = insn & 0x1Fu;

        uint32_t rpts = 0;
        uint32_t selem = 0;
        switch (opcode) {
            case 0x0u: rpts = 1u; selem = 4u; break; // LD4/ST4
            case 0x2u: rpts = 4u; selem = 1u; break; // LD1/ST1 (4 regs)
            case 0x4u: rpts = 1u; selem = 3u; break; // LD3/ST3
            case 0x6u: rpts = 3u; selem = 1u; break; // LD1/ST1 (3 regs)
            case 0x7u: rpts = 1u; selem = 1u; break; // LD1/ST1 (1 reg)
            case 0x8u: rpts = 1u; selem = 2u; break; // LD2/ST2
            case 0xAu: rpts = 2u; selem = 1u; break; // LD1/ST1 (2 regs)
            default: break;
        }
        const bool validScale = !(size == 3u && !q && selem != 1u);
        if (rpts > 0u && selem > 0u && validScale) {
            const size_t esize = size_t{1} << size;
            const size_t datasize = q ? 16u : 8u;
            const uint32_t elems = static_cast<uint32_t>(datasize / esize);
            const uint32_t nregs = rpts * selem;
            const size_t totalBytes = static_cast<size_t>(nregs) * datasize;
            const uint64_t addr = (rn == 31u) ? state_.sp : state_.x[rn];
            const char* mnem = isLoad
                ? (selem == 1u ? "LD1" : (selem == 2u ? "LD2" : (selem == 3u ? "LD3" : "LD4")))
                : (selem == 1u ? "ST1" : (selem == 2u ? "ST2" : (selem == 3u ? "ST3" : "ST4")));
            if (addr > memorySize_ || memorySize_ - addr < totalBytes) {
                return failMem(mnem, addr, rn, addr, 0, rt);
            }
            uint8_t regBuf[4][16]{};
            if (!isLoad) {
                for (uint32_t k = 0; k < nregs; ++k) {
                    const uint32_t reg = (rt + k) & 31u;
                    std::memcpy(regBuf[k], &state_.v[reg].lo, 8);
                    if (q) std::memcpy(regBuf[k] + 8, &state_.v[reg].hi, 8);
                }
            }
            size_t off = 0u;
            for (uint32_t r = 0; r < rpts; ++r) {
                for (uint32_t e = 0; e < elems; ++e) {
                    for (uint32_t s = 0; s < selem; ++s) {
                        const uint32_t k = r + s;
                        const size_t regOff = static_cast<size_t>(e) * esize;
                        if (isLoad) {
                            std::memcpy(regBuf[k] + regOff, memoryBase_ + addr + off, esize);
                        } else {
                            if (__builtin_expect(addr + off < 0x1000ULL, 0)) {
                                uint64_t sample = 0;
                                std::memcpy(&sample, regBuf[k] + regOff, std::min<size_t>(esize, 8u));
                                recordNullWrite(curPc, addr + off, sample);
                            } else {
                                std::memcpy(memoryBase_ + addr + off, regBuf[k] + regOff, esize);
                            }
                        }
                        off += esize;
                    }
                }
            }
            if (isLoad) {
                for (uint32_t k = 0; k < nregs; ++k) {
                    const uint32_t reg = (rt + k) & 31u;
                    std::memcpy(&state_.v[reg].lo, regBuf[k], 8);
                    if (q) {
                        std::memcpy(&state_.v[reg].hi, regBuf[k] + 8, 8);
                    } else {
                        state_.v[reg].hi = 0ULL;
                    }
                }
            }
            if (isPost) {
                const uint64_t inc = (rm == 31u) ? static_cast<uint64_t>(totalBytes) : state_.x[rm];
                const uint64_t nextAddr = addr + inc;
                if (rn == 31u) state_.sp = nextAddr; else state_.x[rn] = nextAddr;
            }
            const char esuf = (size == 0u) ? 'B' : (size == 1u ? 'H' : (size == 2u ? 'S' : 'D'));
            tr << mnem << " {V" << rt << "." << elems << esuf << " x" << nregs << "}, [X" << rn << "]";
            if (isPost) {
                if (rm == 31u) tr << ", #" << totalBytes;
                else tr << ", X" << rm;
            }
            outTrace = tr.str();
            state_.pc += 4;
            state_.instructionsExecuted++;
            return EngineStatus::Ok;
        }
    }

    // Advanced SIMD load/store single structure (LD1..LD4 / ST1..ST4 lane & LD1R..LD4R replicate, no-offset & post-index)
    if ((insn & 0xBF9F0000u) == 0x0D000000u || (insn & 0xBF800000u) == 0x0D800000u) {
        const bool isPost = (insn & 0x00800000u) != 0;
        const bool q = (insn & 0x40000000u) != 0;
        const bool isLoad = (insn & 0x00400000u) != 0;
        const uint32_t R = (insn >> 21) & 0x1u;
        const uint32_t rm = (insn >> 16) & 0x1Fu;
        const uint32_t opcode = (insn >> 13) & 0x7u;
        const uint32_t S = (insn >> 12) & 0x1u;
        const uint32_t size = (insn >> 10) & 0x3u;
        const uint32_t rn = (insn >> 5) & 0x1Fu;
        const uint32_t rt = insn & 0x1Fu;
        const uint32_t selem = (((opcode & 1u) << 1) | R) + 1u;
        const uint32_t scale = opcode >> 1;

        bool valid = true;
        bool replicate = false;
        size_t esize = 0u;
        uint32_t index = 0u;
        char esuf = 'B';

        if (scale == 0u) {
            esize = 1u;
            index = ((q ? 1u : 0u) << 3) | (S << 2) | size;
            esuf = 'B';
        } else if (scale == 1u) {
            if ((size & 1u) != 0u) valid = false;
            esize = 2u;
            index = ((q ? 1u : 0u) << 2) | (S << 1) | (size >> 1);
            esuf = 'H';
        } else if (scale == 2u) {
            if ((size & 1u) != 0u) {
                valid = false;
            } else if ((size & 2u) == 0u) {
                esize = 4u;
                index = ((q ? 1u : 0u) << 1) | S;
                esuf = 'S';
            } else {
                if (S != 0u) valid = false;
                esize = 8u;
                index = q ? 1u : 0u;
                esuf = 'D';
            }
        } else { // scale == 3u -> LD1R..LD4R
            if (!isLoad || S != 0u) valid = false;
            replicate = true;
            esize = size_t{1} << size;
            esuf = (size == 0u) ? 'B' : (size == 1u ? 'H' : (size == 2u ? 'S' : 'D'));
        }

        if (valid && esize > 0u) {
            const size_t totalBytes = static_cast<size_t>(selem) * esize;
            const uint64_t addr = (rn == 31u) ? state_.sp : state_.x[rn];
            const char* mnem = replicate
                ? (selem == 1u ? "LD1R" : (selem == 2u ? "LD2R" : (selem == 3u ? "LD3R" : "LD4R")))
                : (isLoad
                    ? (selem == 1u ? "LD1" : (selem == 2u ? "LD2" : (selem == 3u ? "LD3" : "LD4")))
                    : (selem == 1u ? "ST1" : (selem == 2u ? "ST2" : (selem == 3u ? "ST3" : "ST4"))));
            if (addr > memorySize_ || memorySize_ - addr < totalBytes) {
                return failMem(mnem, addr, rn, addr, 0, rt);
            }
            if (replicate) {
                const size_t datasize = q ? 16u : 8u;
                const uint32_t elems = static_cast<uint32_t>(datasize / esize);
                for (uint32_t s = 0; s < selem; ++s) {
                    const uint32_t reg = (rt + s) & 31u;
                    uint8_t buf[16]{};
                    for (uint32_t e = 0; e < elems; ++e) {
                        std::memcpy(buf + static_cast<size_t>(e) * esize, memoryBase_ + addr + static_cast<size_t>(s) * esize, esize);
                    }
                    std::memcpy(&state_.v[reg].lo, buf, 8);
                    if (q) std::memcpy(&state_.v[reg].hi, buf + 8, 8);
                    else state_.v[reg].hi = 0ULL;
                }
            } else {
                const size_t laneOff = static_cast<size_t>(index) * esize;
                for (uint32_t s = 0; s < selem; ++s) {
                    const uint32_t reg = (rt + s) & 31u;
                    uint8_t buf[16]{};
                    std::memcpy(buf, &state_.v[reg].lo, 8);
                    std::memcpy(buf + 8, &state_.v[reg].hi, 8);
                    if (isLoad) {
                        std::memcpy(buf + laneOff, memoryBase_ + addr + static_cast<size_t>(s) * esize, esize);
                        std::memcpy(&state_.v[reg].lo, buf, 8);
                        std::memcpy(&state_.v[reg].hi, buf + 8, 8);
                    } else {
                        const uint64_t waddr = addr + static_cast<size_t>(s) * esize;
                        if (__builtin_expect(waddr < 0x1000ULL, 0)) {
                            uint64_t sample = 0;
                            std::memcpy(&sample, buf + laneOff, std::min<size_t>(esize, 8u));
                            recordNullWrite(curPc, waddr, sample);
                        } else {
                            std::memcpy(memoryBase_ + waddr, buf + laneOff, esize);
                        }
                    }
                }
            }
            if (isPost) {
                const uint64_t inc = (rm == 31u) ? static_cast<uint64_t>(totalBytes) : state_.x[rm];
                const uint64_t nextAddr = addr + inc;
                if (rn == 31u) state_.sp = nextAddr; else state_.x[rn] = nextAddr;
            }
            if (replicate) {
                tr << mnem << " {V" << rt << "." << ((q ? 16u : 8u) / esize) << esuf << " x" << selem << "}, [X" << rn << "]";
            } else {
                tr << mnem << " {V" << rt << "." << esuf << " x" << selem << "}[" << index << "], [X" << rn << "]";
            }
            if (isPost) {
                if (rm == 31u) tr << ", #" << totalBytes;
                else tr << ", X" << rm;
            }
            outTrace = tr.str();
            state_.pc += 4;
            state_.instructionsExecuted++;
            return EngineStatus::Ok;
        }
    }

    // SVC #imm16 (Darwin/iOS syscall trap)
    if ((insn & 0xFFE0001Fu) == 0xD4000001u) {
        const uint32_t imm16 = (insn >> 5) & 0xFFFFu;
        tr << "SVC #0x" << std::hex << imm16 << " (Darwin syscall X16=" << std::dec << state_.x[16] << ")";
        outTrace = tr.str();
        outError = "Trapped on iOS/Darwin syscall SVC (X16=" + std::to_string(state_.x[16]) + "). Syscall compatibility layer missing.";
        state_.halted = true;
        return EngineStatus::SyscallTrap;
    }

    // BRK #imm16 (software breakpoint trap)
    if ((insn & 0xFFE0001Fu) == 0xD4200000u) {
        const uint32_t imm16 = (insn >> 5) & 0xFFFFu;
        tr << "BRK #0x" << std::hex << imm16;
        outTrace = tr.str();
        outError = "Guest hit BRK breakpoint #0x" + std::to_string(imm16) + " at PC=0x" + std::to_string(curPc);
        state_.halted = true;
        return EngineStatus::LifecycleFault;
    }

    // Explicit honest trap on unimplemented opcode
    tr << "UNIMPLEMENTED";
    outTrace = tr.str();
    std::ostringstream err;
    err << "Stopped on unimplemented A64 instruction 0x" << std::hex << std::setw(8) << std::setfill('0') << insn
        << " at PC=0x" << curPc << std::dec << " after " << state_.instructionsExecuted << " instruction(s).";
    outError = err.str();
    state_.halted = true;
    return EngineStatus::UnimplementedInstruction;
}

std::string Arm64Engine::formatRegisterDump() const {
    std::ostringstream oss;
    oss << "PC=0x" << std::hex << state_.pc
        << " SP=0x" << state_.sp
        << " FP=0x" << state_.x[29]
        << " LR=0x" << state_.x[30] << "\n";
    for (int i = 0; i < 8; ++i) {
        oss << "X" << std::dec << i << "=0x" << std::hex << state_.x[i] << "  ";
        if (i == 3 || i == 7) oss << "\n";
    }
    oss << "X16=0x" << std::hex << state_.x[16]
        << "  PSTATE=0x" << state_.pstate
        << "  Executed=" << std::dec << state_.instructionsExecuted;
    return oss.str();
}

} // namespace loko2k
