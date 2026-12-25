#ifndef LOKO2K_TYPES_H
#define LOKO2K_TYPES_H

#include <cstdint>
#include <string>
#include <vector>

namespace loko2k {

enum class EngineStatus : int32_t {
    Ok = 0,
    InvalidArgument = -1,
    NotInitialized = -2,
    FileOpenFailed = -10,
    InvalidMachO = -11,
    UnsupportedArchitecture = -12,
    FairPlayEncrypted = -13,
    MissingDynamicLibrary = -20,
    MissingRuntimeApi = -21,
    MemoryAllocationFailed = -30,
    UnimplementedInstruction = -31,
    SyscallTrap = -32,
    VulkanUnavailable = -40,
    MetalTranslationMissing = -41,
    AudioInitFailed = -50,
    LifecycleFault = -60
};

struct EngineConfig {
    int32_t cpuThreads = 4;
    int32_t memoryMb = 2048;
    std::string resolutionScale = "720p";
    bool audioEnabled = true;
};

struct InputState {
    uint32_t buttonMask = 0;
    float leftX = 0.0f;
    float leftY = 0.0f;
    float rightX = 0.0f;
    float rightY = 0.0f;
};

struct MachOSegment {
    std::string name;
    uint64_t vmAddr = 0;
    uint64_t vmSize = 0;
    uint64_t fileOffset = 0;
    uint64_t fileSize = 0;
    uint32_t maxProt = 0;
    uint32_t initProt = 0;
};

struct MachOSectionInfo {
    std::string segName;
    std::string sectName;
    uint64_t addr = 0;
    uint64_t size = 0;
    uint32_t flags = 0;
};

struct MachOInitSection {
    std::string segName;
    std::string sectName;
    uint64_t addr = 0;
    uint64_t size = 0;
    bool isOffsets32 = false; // true = S_INIT_FUNC_OFFSETS (0x16), false = S_MOD_INIT_FUNC_POINTERS (0x09)
};

struct ChainedImport {
    std::string name;
    int32_t libOrdinal = 0;
    bool weakImport = false;
    int64_t addend = 0;
};

struct MachOImage {
    bool valid = false;
    bool isFat = false;
    bool hasArm64 = false;
    bool isEncrypted = false;
    bool hasChainedFixups = false;
    uint32_t cryptId = 0;
    uint32_t symtabCount = 0;
    uint32_t chainedFixupsOffset = 0;
    uint32_t chainedFixupsSize = 0;
    uint32_t chainedImportCount = 0;
    uint32_t chainedImportsFormat = 0;
    uint32_t chainedPointerFormat = 0;
    uint32_t exportsTrieOffset = 0;
    uint32_t exportsTrieSize = 0;
    uint64_t entryPointOffset = 0;
    uint64_t textVmAddr = 0;
    uint64_t sliceFileOffset = 0;
    std::string sourcePath;
    std::vector<MachOSegment> segments;
    std::vector<MachOSectionInfo> sections;
    std::vector<MachOInitSection> initSections;
    std::vector<std::string> linkedDylibs;
    std::vector<std::string> rpaths;
    std::vector<std::string> chainedImportSample;
    std::vector<ChainedImport> chainedImports;
    std::string error;
};

struct MapReport {
    EngineStatus status = EngineStatus::Ok;
    uint64_t mappedBaseVm = 0;
    uint64_t totalMappedBytes = 0;
    uint32_t segmentsMapped = 0;
    uint32_t rebasesApplied = 0;
    uint32_t bindsDetected = 0;
    uint32_t multiStartsApplied = 0;
    uint32_t multiStartsSkipped = 0;
    uint32_t exportsParsed = 0;
    uint32_t selfBindsResolved = 0;
    uint64_t entryGuestOffset = 0;
    std::vector<uint64_t> initFuncOffsets;
    std::string summary;
};

} // namespace loko2k

#endif // LOKO2K_TYPES_H
