#include "loko2k_subsystems.h"
#include <sys/mman.h>
#include <cstring>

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
    state_.pc = entryPc;
    state_.sp = initialSp;
    state_.halted = false;
    return EngineStatus::Ok;
}

EngineStatus Arm64Engine::stepInstruction(std::string& outError) {
    if (!memoryBase_ || state_.pc + 4 > memorySize_) {
        outError = "ARM64 PC out of mapped guest memory bounds";
        state_.halted = true;
        return EngineStatus::MemoryAllocationFailed;
    }

    uint32_t insn = 0;
    std::memcpy(&insn, memoryBase_ + state_.pc, sizeof(insn));

    // NOP (0xD503201F)
    if (insn == 0xD503201Fu) {
        state_.pc += 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // RET (0xD65F03C0)
    if (insn == 0xD65F03C0u) {
        state_.pc = state_.x[30];
        state_.instructionsExecuted++;
        if (state_.pc == 0) {
            state_.halted = true;
        }
        return EngineStatus::Ok;
    }

    // B imm26 (unconditional branch)
    if ((insn & 0xFC000000u) == 0x14000000u) {
        int32_t imm26 = static_cast<int32_t>(insn & 0x03FFFFFFu);
        if (imm26 & 0x02000000) imm26 |= static_cast<int32_t>(0xFC000000u);
        state_.pc += static_cast<int64_t>(imm26) * 4;
        state_.instructionsExecuted++;
        return EngineStatus::Ok;
    }

    // Explicit trap on unimplemented ARM64 opcode — never silently fake execution
    outError = "Unimplemented ARM64 opcode at PC=0x" + std::to_string(state_.pc) +
               " insn=0x" + std::to_string(insn) +
               ". Full A64/NEON/FP decoder & JIT/dynarmic backend required.";
    state_.halted = true;
    return EngineStatus::UnimplementedInstruction;
}

} // namespace loko2k
