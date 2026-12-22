#include "loko2k_subsystems.h"
#include <sys/mman.h>
#include <cstring>
#include <iomanip>
#include <sstream>

namespace loko2k {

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
    state_ = {};
}

EngineStatus Arm64Engine::loadEntry(uint64_t entryPc, uint64_t initialSp) {
    if (!memoryBase_) return EngineStatus::NotInitialized;
    state_ = {};
    state_.pc = entryPc;
    state_.sp = initialSp;
    state_.halted = false;
    lastTrapTarget_ = 0;
    return EngineStatus::Ok;
}

void Arm64Engine::resumeFromShim(uint64_t returnValueX0) {
    state_.x[0] = returnValueX0;
    state_.pc = state_.x[30];
    state_.halted = (state_.pc == 0);
    state_.instructionsExecuted++;
    lastTrapTarget_ = 0;
}

void Arm64Engine::resumeAt(uint64_t nextPc) {
    state_.pc = nextPc;
    state_.halted = (nextPc == 0);
    lastTrapTarget_ = 0;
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
}

EngineStatus Arm64Engine::stepInstruction(std::string& outTrace, std::string& outError) {
    if (!memoryBase_ || state_.pc + 4 > memorySize_) {
        outError = "ARM64 PC out of mapped guest memory bounds";
        state_.halted = true;
        return EngineStatus::MemoryAllocationFailed;
    }

    const uint64_t curPc = state_.pc;
    uint32_t insn = 0;
    std::memcpy(&insn, memoryBase_ + curPc, sizeof(insn));

    std::ostringstream tr;
    tr << "PC=0x" << std::hex << curPc << " [0x" << std::setw(8) << std::setfill('0') << insn << std::dec << "] ";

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
        tr << "MOV" << (sf ? " X" : " W") << rd << ", " << (rm < 31 ? (sf ? "X" : "W") + std::to_string(rm) : (sf ? "XZR" : "WZR"));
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
        const bool n = ((state_.pstate >> 31) & 1ULL) != 0;
        const bool z = ((state_.pstate >> 30) & 1ULL) != 0;
        const bool c = ((state_.pstate >> 29) & 1ULL) != 0;
        const bool v = ((state_.pstate >> 28) & 1ULL) != 0;
        bool take = false;
        switch (cond) {
            case 0x0: take = z; break;
            case 0x1: take = !z; break;
            case 0x2: take = c; break;
            case 0x3: take = !c; break;
            case 0x4: take = n; break;
            case 0x5: take = !n; break;
            case 0x6: take = v; break;
            case 0x7: take = !v; break;
            case 0x8: take = c && !z; break;
            case 0x9: take = !c || z; break;
            case 0xA: take = (n == v); break;
            case 0xB: take = (n != v); break;
            case 0xC: take = !z && (n == v); break;
            case 0xD: take = z || (n != v); break;
            default: take = true; break;
        }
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
        if (addr + width > memorySize_) {
            outError = std::string(isLoad ? "LDUR" : "STUR") + " memory access out of mapped guest arena bounds.";
            state_.halted = true;
            return EngineStatus::MemoryAllocationFailed;
        }
        if (isLoad) {
            uint64_t val = 0;
            std::memcpy(&val, memoryBase_ + addr, width);
            if (rt < 31) state_.x[rt] = val;
        } else {
            const uint64_t val = (rt < 31) ? state_.x[rt] : 0;
            std::memcpy(memoryBase_ + addr, &val, width);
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
            if (addr + width * 2u > memorySize_) {
                outError = std::string(isLoad ? "LDP(FP)" : "STP(FP)") + " memory access out of mapped guest arena bounds.";
                state_.halted = true;
                return EngineStatus::MemoryAllocationFailed;
            }
            if (isLoad) {
                state_.v[rt] = {};
                state_.v[rt2] = {};
                std::memcpy(&state_.v[rt], memoryBase_ + addr, width);
                std::memcpy(&state_.v[rt2], memoryBase_ + addr + width, width);
            } else {
                std::memcpy(memoryBase_ + addr, &state_.v[rt], width);
                std::memcpy(memoryBase_ + addr + width, &state_.v[rt2], width);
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
            if (addr + width > memorySize_) {
                outError = std::string(isLoad ? "LDR(FP)" : "STR(FP)") + " memory access out of mapped guest arena bounds.";
                state_.halted = true;
                return EngineStatus::MemoryAllocationFailed;
            }
            if (isLoad) {
                state_.v[rt] = {};
                std::memcpy(&state_.v[rt], memoryBase_ + addr, width);
            } else {
                std::memcpy(memoryBase_ + addr, &state_.v[rt], width);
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
        if (addr + 1u > memorySize_) {
            outError = std::string(isLoad ? "LDRB" : "STRB") + " memory access out of mapped guest arena bounds.";
            state_.halted = true;
            return EngineStatus::MemoryAllocationFailed;
        }
        if (isLoad) {
            if (rt < 31) state_.x[rt] = memoryBase_[addr];
        } else {
            memoryBase_[addr] = static_cast<uint8_t>((rt < 31) ? (state_.x[rt] & 0xFFu) : 0u);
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
        if (addr + 4u > memorySize_) {
            outError = "LDRSW memory access out of mapped guest arena bounds.";
            state_.halted = true;
            return EngineStatus::MemoryAllocationFailed;
        }
        int32_t sval = 0;
        std::memcpy(&sval, memoryBase_ + addr, 4);
        if (rt < 31) state_.x[rt] = static_cast<uint64_t>(static_cast<int64_t>(sval));
        tr << "LDRSW X" << rt << ", [" << (rn == 31 ? "SP" : "X" + std::to_string(rn)) << ", #0x" << std::hex << off << "]";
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
            if (shift == 0u) rhs <<= imm6;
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

    // STP / LDP (64-bit post-index, signed offset, pre-index)
    if ((insn & 0xFE000000u) == 0xA8000000u) {
        const uint32_t mode = (insn >> 23) & 0x3u;
        if (mode == 1 || mode == 2 || mode == 3) {
            const bool isLoad = (insn & 0x00400000u) != 0;
            int64_t imm7 = static_cast<int64_t>((insn >> 15) & 0x7Fu);
            if (imm7 & (1LL << 6)) imm7 |= ~((1LL << 7) - 1);
            const int64_t off = imm7 * 8;
            const uint32_t rt2 = (insn >> 10) & 0x1Fu;
            const uint32_t rn = (insn >> 5) & 0x1Fu;
            const uint32_t rt = insn & 0x1Fu;
            const uint64_t base = (rn == 31) ? state_.sp : state_.x[rn];
            const uint64_t addr = (mode == 1) ? base : static_cast<uint64_t>(static_cast<int64_t>(base) + off);
            if (addr + 16 > memorySize_) {
                outError = std::string(isLoad ? "LDP" : "STP") + " memory access out of mapped guest arena bounds.";
                state_.halted = true;
                return EngineStatus::MemoryAllocationFailed;
            }
            if (isLoad) {
                uint64_t v1 = 0, v2 = 0;
                std::memcpy(&v1, memoryBase_ + addr, 8);
                std::memcpy(&v2, memoryBase_ + addr + 8, 8);
                if (rt < 31) state_.x[rt] = v1;
                if (rt2 < 31) state_.x[rt2] = v2;
            } else {
                const uint64_t v1 = (rt < 31) ? state_.x[rt] : 0;
                const uint64_t v2 = (rt2 < 31) ? state_.x[rt2] : 0;
                std::memcpy(memoryBase_ + addr, &v1, 8);
                std::memcpy(memoryBase_ + addr + 8, &v2, 8);
            }
            if (mode == 1 || mode == 3) {
                const uint64_t updated = static_cast<uint64_t>(static_cast<int64_t>(base) + off);
                if (rn == 31) state_.sp = updated; else state_.x[rn] = updated;
            }
            tr << (isLoad ? "LDP" : "STP") << " X" << rt << ", X" << rt2 << ", ["
               << (rn == 31 ? "SP" : "X" + std::to_string(rn)) << ", #" << off << "]"
               << (mode == 3 ? "!" : (mode == 1 ? " (post)" : ""));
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
            if (addr + width > memorySize_) {
                outError = std::string(isLoad ? "LDR(reg)" : "STR(reg)") + " memory access out of mapped guest arena bounds.";
                state_.halted = true;
                return EngineStatus::MemoryAllocationFailed;
            }
            if (isLoad) {
                uint64_t val = 0;
                std::memcpy(&val, memoryBase_ + addr, width);
                if (rt < 31) state_.x[rt] = val;
            } else {
                const uint64_t val = (rt < 31) ? state_.x[rt] : 0;
                std::memcpy(memoryBase_ + addr, &val, width);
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
        if (addr + width > memorySize_) {
            outError = std::string(isLoad ? "LDR" : "STR") + " memory access out of mapped guest arena bounds.";
            state_.halted = true;
            return EngineStatus::MemoryAllocationFailed;
        }
        if (isLoad) {
            uint64_t val = 0;
            std::memcpy(&val, memoryBase_ + addr, width);
            if (rt < 31) state_.x[rt] = val;
        } else {
            const uint64_t val = (rt < 31) ? state_.x[rt] : 0;
            std::memcpy(memoryBase_ + addr, &val, width);
        }
        tr << (isLoad ? "LDR" : "STR") << (is64 ? " X" : " W") << rt << ", ["
           << (rn == 31 ? "SP" : "X" + std::to_string(rn)) << ", #0x" << std::hex << off << "]";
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
            uint64_t nBit = sf ? ((res >> 63) & 1ULL) : ((res >> 31) & 1ULL);
            uint64_t zBit = (res == 0) ? 1ULL : 0ULL;
            state_.pstate = (state_.pstate & ~0xC0000000ULL) | (nBit << 31) | (zBit << 30);
        }
        tr << (isSub ? (setFlags ? "SUBS" : "SUB") : (setFlags ? "ADDS" : "ADD"))
           << (sf ? " X" : " W") << (rd == 31 ? (setFlags ? "ZR" : "SP") : std::to_string(rd))
           << ", " << (rn == 31 ? "SP" : ("X" + std::to_string(rn))) << ", #0x" << std::hex << imm12;
        outTrace = tr.str();
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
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
