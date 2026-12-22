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
    state_ = {};
}

EngineStatus Arm64Engine::loadEntry(uint64_t entryPc, uint64_t initialSp) {
    if (!memoryBase_) return EngineStatus::NotInitialized;
    state_ = {};
    state_.pc = entryPc;
    state_.sp = initialSp;
    state_.halted = false;
    return EngineStatus::Ok;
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
        << " LR=0x" << state_.x[30] << "\n";
    for (int i = 0; i < 8; ++i) {
        oss << "X" << std::dec << i << "=0x" << std::hex << state_.x[i] << "  ";
        if (i == 3 || i == 7) oss << "\n";
    }
    oss << "Executed=" << std::dec << state_.instructionsExecuted;
    return oss.str();
}

} // namespace loko2k
