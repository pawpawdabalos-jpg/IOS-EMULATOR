#include "loko2k_subsystems.h"
#include <algorithm>
#include <cstring>
#include <fstream>
#include <limits>
#include <sstream>
#include <vector>

namespace loko2k {

namespace {
constexpr uint32_t kMhMagic64 = 0xFEEDFACF;
constexpr uint32_t kMhCigam64 = 0xCFFAEDFE;
constexpr uint32_t kFatMagic = 0xCAFEBABE;
constexpr uint32_t kCpuTypeArm64 = 0x0100000C;

constexpr uint32_t kLcSegment64 = 0x19;
constexpr uint32_t kLcSymtab = 0x02;
constexpr uint32_t kLcLoadDylib = 0x0C;
constexpr uint32_t kLcLoadWeakDylib = 0x80000018;
constexpr uint32_t kLcReexportDylib = 0x8000001F;
constexpr uint32_t kLcRpath = 0x8000001C;
constexpr uint32_t kLcEncryptionInfo64 = 0x2C;
constexpr uint32_t kLcMain = 0x80000028;
constexpr uint32_t kLcDyldChainedFixups = 0x80000034;

uint32_t bswap32(uint32_t v) {
    return ((v & 0x000000FFu) << 24) |
           ((v & 0x0000FF00u) << 8)  |
           ((v & 0x00FF0000u) >> 8)  |
           ((v & 0xFF000000u) >> 24);
}

struct MachHeader64 {
    uint32_t magic;
    uint32_t cputype;
    uint32_t cpusubtype;
    uint32_t filetype;
    uint32_t ncmds;
    uint32_t sizeofcmds;
    uint32_t flags;
    uint32_t reserved;
};

struct LoadCommand {
    uint32_t cmd;
    uint32_t cmdsize;
};

struct SegmentCommand64 {
    uint32_t cmd;
    uint32_t cmdsize;
    char segname[16];
    uint64_t vmaddr;
    uint64_t vmsize;
    uint64_t fileoff;
    uint64_t filesize;
    uint32_t maxprot;
    uint32_t initprot;
    uint32_t nsects;
    uint32_t flags;
};

struct SymtabCommand {
    uint32_t cmd;
    uint32_t cmdsize;
    uint32_t symoff;
    uint32_t nsyms;
    uint32_t stroff;
    uint32_t strsize;
};

struct EncryptionInfo64 {
    uint32_t cmd;
    uint32_t cmdsize;
    uint32_t cryptoff;
    uint32_t cryptsize;
    uint32_t cryptid;
    uint32_t pad;
};

struct LinkeditDataCommand {
    uint32_t cmd;
    uint32_t cmdsize;
    uint32_t dataoff;
    uint32_t datasize;
};

struct ChainedFixupsHeader {
    uint32_t fixupsVersion;
    uint32_t startsOffset;
    uint32_t importsOffset;
    uint32_t symbolsOffset;
    uint32_t importsCount;
    uint32_t importsFormat;
    uint32_t symbolsFormat;
};

struct ChainedStartsInSegment {
    uint32_t size;
    uint16_t pageSize;
    uint16_t pointerFormat;
    uint64_t segmentOffset;
    uint32_t maxValidPointer;
    uint16_t pageCount;
};
} // namespace

MachOImage MachOLoader::parseFile(const std::string& path) {
    MachOImage img;
    img.sourcePath = path;
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file.is_open()) {
        img.error = "Unable to open executable: " + path;
        return img;
    }

    const std::streamsize fileSize = file.tellg();
    if (fileSize < static_cast<std::streamsize>(sizeof(MachHeader64))) {
        img.error = "Executable file smaller than Mach-O 64-bit header";
        return img;
    }

    file.seekg(0, std::ios::beg);
    uint32_t firstMagicRaw = 0;
    file.read(reinterpret_cast<char*>(&firstMagicRaw), sizeof(firstMagicRaw));
    uint32_t firstMagicBe = bswap32(firstMagicRaw);

    uint64_t sliceOffset = 0;
    if (firstMagicBe == kFatMagic) {
        img.isFat = true;
        uint32_t nfatRaw = 0;
        file.read(reinterpret_cast<char*>(&nfatRaw), sizeof(nfatRaw));
        const uint32_t nfat = bswap32(nfatRaw);
        bool foundArm64 = false;
        for (uint32_t i = 0; i < nfat && i < 16; ++i) {
            uint32_t arch[5]{};
            file.read(reinterpret_cast<char*>(arch), sizeof(arch));
            if (bswap32(arch[0]) == kCpuTypeArm64) {
                sliceOffset = bswap32(arch[2]);
                foundArm64 = true;
                break;
            }
        }
        if (!foundArm64) {
            img.error = "Universal Fat Binary does not contain an ARM64 slice";
            return img;
        }
    }

    img.sliceFileOffset = sliceOffset;
    file.seekg(static_cast<std::streamoff>(sliceOffset), std::ios::beg);
    MachHeader64 hdr{};
    file.read(reinterpret_cast<char*>(&hdr), sizeof(hdr));

    if (hdr.magic != kMhMagic64 && hdr.magic != kMhCigam64) {
        img.error = "Invalid Mach-O 64-bit magic number";
        return img;
    }

    img.valid = true;
    img.hasArm64 = (hdr.cputype == kCpuTypeArm64);
    if (!img.hasArm64) {
        img.error = "Mach-O slice is not ARM64 (CPU_TYPE_ARM64 required)";
        return img;
    }

    std::vector<uint8_t> cmdBuf(hdr.sizeofcmds);
    if (hdr.sizeofcmds > 0) {
        file.read(reinterpret_cast<char*>(cmdBuf.data()), hdr.sizeofcmds);
    }

    size_t cursor = 0;
    for (uint32_t i = 0; i < hdr.ncmds && cursor + sizeof(LoadCommand) <= cmdBuf.size(); ++i) {
        LoadCommand lc{};
        std::memcpy(&lc, cmdBuf.data() + cursor, sizeof(lc));
        if (lc.cmdsize < sizeof(LoadCommand) || cursor + lc.cmdsize > cmdBuf.size()) {
            break;
        }

        if (lc.cmd == kLcSegment64 && lc.cmdsize >= sizeof(SegmentCommand64)) {
            SegmentCommand64 sc{};
            std::memcpy(&sc, cmdBuf.data() + cursor, sizeof(sc));
            MachOSegment seg;
            seg.name = std::string(sc.segname, strnlen(sc.segname, 16));
            seg.vmAddr = sc.vmaddr;
            seg.vmSize = sc.vmsize;
            seg.fileOffset = sc.fileoff;
            seg.fileSize = sc.filesize;
            seg.maxProt = sc.maxprot;
            seg.initProt = sc.initprot;
            if (seg.name == "__TEXT") {
                img.textVmAddr = seg.vmAddr;
            }
            img.segments.push_back(seg);
        } else if (lc.cmd == kLcSymtab && lc.cmdsize >= sizeof(SymtabCommand)) {
            SymtabCommand st{};
            std::memcpy(&st, cmdBuf.data() + cursor, sizeof(st));
            img.symtabCount = st.nsyms;
        } else if (lc.cmd == kLcDyldChainedFixups && lc.cmdsize >= sizeof(LinkeditDataCommand)) {
            LinkeditDataCommand ld{};
            std::memcpy(&ld, cmdBuf.data() + cursor, sizeof(ld));
            img.hasChainedFixups = true;
            img.chainedFixupsOffset = ld.dataoff;
            img.chainedFixupsSize = ld.datasize;
        } else if ((lc.cmd == kLcLoadDylib || lc.cmd == kLcLoadWeakDylib || lc.cmd == kLcReexportDylib) && lc.cmdsize >= 24) {
            uint32_t strOff = 0;
            std::memcpy(&strOff, cmdBuf.data() + cursor + 8, sizeof(strOff));
            if (strOff < lc.cmdsize) {
                const char* cstr = reinterpret_cast<const char*>(cmdBuf.data() + cursor + strOff);
                img.linkedDylibs.emplace_back(cstr, strnlen(cstr, lc.cmdsize - strOff));
            }
        } else if (lc.cmd == kLcRpath && lc.cmdsize >= 12) {
            uint32_t strOff = 0;
            std::memcpy(&strOff, cmdBuf.data() + cursor + 8, sizeof(strOff));
            if (strOff < lc.cmdsize) {
                const char* cstr = reinterpret_cast<const char*>(cmdBuf.data() + cursor + strOff);
                img.rpaths.emplace_back(cstr, strnlen(cstr, lc.cmdsize - strOff));
            }
        } else if (lc.cmd == kLcEncryptionInfo64 && lc.cmdsize >= sizeof(EncryptionInfo64)) {
            EncryptionInfo64 enc{};
            std::memcpy(&enc, cmdBuf.data() + cursor, sizeof(enc));
            img.cryptId = enc.cryptid;
            img.isEncrypted = (enc.cryptid != 0);
        } else if (lc.cmd == kLcMain && lc.cmdsize >= 16) {
            std::memcpy(&img.entryPointOffset, cmdBuf.data() + cursor + 8, sizeof(uint64_t));
        }

        cursor += lc.cmdsize;
    }

    // Parse LC_DYLD_CHAINED_FIXUPS header, pointer format, and full import table (bulk read for speed)
    if (img.hasChainedFixups && img.chainedFixupsSize >= sizeof(ChainedFixupsHeader)) {
        const uint64_t fixupsPos = sliceOffset + static_cast<uint64_t>(img.chainedFixupsOffset);
        if (fixupsPos + img.chainedFixupsSize <= static_cast<uint64_t>(fileSize)) {
            file.seekg(static_cast<std::streamoff>(fixupsPos), std::ios::beg);
            ChainedFixupsHeader fh{};
            file.read(reinterpret_cast<char*>(&fh), sizeof(fh));
            if (file.gcount() == static_cast<std::streamsize>(sizeof(fh)) &&
                fh.importsOffset < img.chainedFixupsSize &&
                fh.symbolsOffset < img.chainedFixupsSize) {
                img.chainedImportCount = fh.importsCount;
                img.chainedImportsFormat = fh.importsFormat;

                // Read first non-zero segment's pointer_format from dyld_chained_starts_in_image
                if (fh.startsOffset + sizeof(uint32_t) <= img.chainedFixupsSize) {
                    file.seekg(static_cast<std::streamoff>(fixupsPos + fh.startsOffset), std::ios::beg);
                    uint32_t segCount = 0;
                    file.read(reinterpret_cast<char*>(&segCount), sizeof(segCount));
                    if (segCount > 0 && segCount <= 64 &&
                        fh.startsOffset + 4u + static_cast<uint64_t>(segCount) * 4u <= img.chainedFixupsSize) {
                        std::vector<uint32_t> segOffsets(segCount);
                        file.read(reinterpret_cast<char*>(segOffsets.data()), static_cast<std::streamsize>(segCount * 4u));
                        for (uint32_t sOff : segOffsets) {
                            if (sOff == 0) continue;
                            if (static_cast<uint64_t>(fh.startsOffset) + sOff + sizeof(ChainedStartsInSegment) <= img.chainedFixupsSize) {
                                ChainedStartsInSegment segStarts{};
                                file.seekg(static_cast<std::streamoff>(fixupsPos + fh.startsOffset + sOff), std::ios::beg);
                                file.read(reinterpret_cast<char*>(&segStarts), sizeof(segStarts));
                                if (segStarts.pointerFormat != 0) {
                                    img.chainedPointerFormat = segStarts.pointerFormat;
                                    break;
                                }
                            }
                        }
                    }
                }

                const size_t entrySize =
                    (fh.importsFormat == 1) ? 4u :
                    (fh.importsFormat == 2) ? 8u :
                    (fh.importsFormat == 3) ? 16u : 0u;
                const uint32_t maxSafeImports = std::min<uint32_t>(fh.importsCount, 200000u);
                if (entrySize > 0 && fh.symbolsFormat == 0) {
                    const uint64_t impTableBytes = static_cast<uint64_t>(maxSafeImports) * entrySize;
                    if (static_cast<uint64_t>(fh.importsOffset) + impTableBytes <= img.chainedFixupsSize) {
                        std::vector<uint8_t> impBuf(static_cast<size_t>(impTableBytes));
                        file.seekg(static_cast<std::streamoff>(fixupsPos + fh.importsOffset), std::ios::beg);
                        file.read(reinterpret_cast<char*>(impBuf.data()), static_cast<std::streamsize>(impTableBytes));
                        const size_t impBytesRead = static_cast<size_t>(file.gcount());

                        const size_t symRegionSize = static_cast<size_t>(img.chainedFixupsSize - fh.symbolsOffset);
                        const size_t cappedSymSize = std::min<size_t>(symRegionSize, 8u * 1024u * 1024u);
                        std::vector<char> symBuf(cappedSymSize);
                        file.seekg(static_cast<std::streamoff>(fixupsPos + fh.symbolsOffset), std::ios::beg);
                        file.read(symBuf.data(), static_cast<std::streamsize>(cappedSymSize));
                        const size_t symBytesRead = static_cast<size_t>(file.gcount());

                        img.chainedImports.reserve(maxSafeImports);
                        for (uint32_t i = 0; i < maxSafeImports; ++i) {
                            const size_t off = static_cast<size_t>(i) * entrySize;
                            if (off + entrySize > impBytesRead) break;

                            ChainedImport ci;
                            uint32_t nameOffset = 0;
                            if (fh.importsFormat == 3) {
                                uint64_t raw64 = 0;
                                std::memcpy(&raw64, impBuf.data() + off, sizeof(raw64));
                                const uint16_t ord16 = static_cast<uint16_t>(raw64 & 0xFFFFu);
                                ci.libOrdinal = (ord16 >= 0xFFF0u) ? static_cast<int16_t>(ord16) : static_cast<int32_t>(ord16);
                                ci.weakImport = ((raw64 >> 16) & 1u) != 0;
                                nameOffset = static_cast<uint32_t>((raw64 >> 32) & 0xFFFFFFFFULL);
                            } else {
                                uint32_t raw32 = 0;
                                std::memcpy(&raw32, impBuf.data() + off, sizeof(raw32));
                                const uint8_t ord8 = static_cast<uint8_t>(raw32 & 0xFFu);
                                ci.libOrdinal = (ord8 >= 0xF0u) ? static_cast<int8_t>(ord8) : static_cast<int32_t>(ord8);
                                ci.weakImport = ((raw32 >> 8) & 1u) != 0;
                                nameOffset = (raw32 >> 9) & 0x7FFFFFu;
                            }

                            if (nameOffset < symBytesRead) {
                                const char* namePtr = symBuf.data() + nameOffset;
                                const size_t maxLen = std::min<size_t>(symBytesRead - nameOffset, 256u);
                                ci.name.assign(namePtr, strnlen(namePtr, maxLen));
                            }
                            if (img.chainedImportSample.size() < 12 && !ci.name.empty()) {
                                img.chainedImportSample.push_back(ci.name);
                            }
                            img.chainedImports.push_back(std::move(ci));
                        }
                    }
                }
            }
        }
    }

    return img;
}

MapReport MachOLoader::mapSegments(
    const MachOImage& image,
    uint8_t* guestMemoryBase,
    size_t guestMemorySize
) {
    MapReport report;
    if (!image.valid || !image.hasArm64) {
        report.status = EngineStatus::InvalidMachO;
        report.summary = "Invalid or non-ARM64 Mach-O image.";
        return report;
    }
    if (image.isEncrypted) {
        report.status = EngineStatus::FairPlayEncrypted;
        report.summary = "Binary is FairPlay encrypted (cryptid != 0).";
        return report;
    }
    if (!guestMemoryBase || guestMemorySize == 0) {
        report.status = EngineStatus::MemoryAllocationFailed;
        report.summary = "Guest memory arena not allocated.";
        return report;
    }

    std::ifstream file(image.sourcePath, std::ios::binary);
    if (!file.is_open()) {
        report.status = EngineStatus::FileOpenFailed;
        report.summary = "Failed to reopen Mach-O file for segment mapping.";
        return report;
    }

    // Find lowest non-__PAGEZERO vmaddr as relative guest base
    uint64_t baseVm = std::numeric_limits<uint64_t>::max();
    for (const auto& seg : image.segments) {
        if (seg.name != "__PAGEZERO" && seg.vmSize > 0 && seg.vmAddr < baseVm) {
            baseVm = seg.vmAddr;
        }
    }
    if (baseVm == std::numeric_limits<uint64_t>::max()) {
        report.status = EngineStatus::InvalidMachO;
        report.summary = "No loadable LC_SEGMENT_64 segments found.";
        return report;
    }
    report.mappedBaseVm = baseVm;

    std::ostringstream oss;
    oss << "BaseVM=0x" << std::hex << baseVm << std::dec << " | ";

    for (const auto& seg : image.segments) {
        if (seg.name == "__PAGEZERO" || seg.vmSize == 0) continue;
        if (seg.vmAddr < baseVm) continue;

        const uint64_t relOffset = seg.vmAddr - baseVm;
        if (relOffset >= guestMemorySize) {
            oss << seg.name << "(OOB) ";
            continue;
        }
        const size_t copyLimit = std::min<size_t>(
            static_cast<size_t>(seg.fileSize),
            guestMemorySize - static_cast<size_t>(relOffset)
        );
        if (copyLimit > 0) {
            file.seekg(static_cast<std::streamoff>(image.sliceFileOffset + seg.fileOffset), std::ios::beg);
            file.read(reinterpret_cast<char*>(guestMemoryBase + relOffset), static_cast<std::streamsize>(copyLimit));
            const size_t actuallyRead = static_cast<size_t>(file.gcount());
            report.totalMappedBytes += actuallyRead;
            report.segmentsMapped++;
            oss << seg.name << "(" << actuallyRead << "B) ";
        }
    }

    // Apply real DYLD_CHAINED_PTR_64_OFFSET (fmt=6) rebases while preserving bind tags (bit 63 == 1)
    if (image.hasChainedFixups && image.chainedPointerFormat == 6 && image.chainedFixupsSize >= sizeof(ChainedFixupsHeader)) {
        const uint64_t fixupsPos = image.sliceFileOffset + static_cast<uint64_t>(image.chainedFixupsOffset);
        file.clear();
        file.seekg(static_cast<std::streamoff>(fixupsPos), std::ios::beg);
        ChainedFixupsHeader fh{};
        file.read(reinterpret_cast<char*>(&fh), sizeof(fh));
        if (file.gcount() == static_cast<std::streamsize>(sizeof(fh)) &&
            fh.startsOffset + sizeof(uint32_t) <= image.chainedFixupsSize) {
            file.seekg(static_cast<std::streamoff>(fixupsPos + fh.startsOffset), std::ios::beg);
            uint32_t segCount = 0;
            file.read(reinterpret_cast<char*>(&segCount), sizeof(segCount));
            if (segCount > 0 && segCount <= 64 &&
                fh.startsOffset + 4u + static_cast<uint64_t>(segCount) * 4u <= image.chainedFixupsSize) {
                std::vector<uint32_t> segOffsets(segCount);
                file.read(reinterpret_cast<char*>(segOffsets.data()), static_cast<std::streamsize>(segCount * 4u));
                for (uint32_t sOff : segOffsets) {
                    if (sOff == 0) continue;
                    const uint64_t segStartPos = static_cast<uint64_t>(fh.startsOffset) + sOff;
                    if (segStartPos + 22u > image.chainedFixupsSize) continue;

                    uint8_t segHdr[22]{};
                    file.seekg(static_cast<std::streamoff>(fixupsPos + segStartPos), std::ios::beg);
                    file.read(reinterpret_cast<char*>(segHdr), sizeof(segHdr));
                    if (file.gcount() != 22) continue;

                    uint16_t pageSize = 0;
                    uint16_t ptrFmt = 0;
                    uint64_t segOffset = 0;
                    uint16_t pageCount = 0;
                    std::memcpy(&pageSize, segHdr + 4, 2);
                    std::memcpy(&ptrFmt, segHdr + 6, 2);
                    std::memcpy(&segOffset, segHdr + 8, 8);
                    std::memcpy(&pageCount, segHdr + 20, 2);
                    if (ptrFmt != 6 || pageSize == 0 || pageCount == 0 || pageCount > 16384u) continue;
                    if (segStartPos + 22u + static_cast<uint64_t>(pageCount) * 2u > image.chainedFixupsSize) continue;

                    std::vector<uint16_t> pageStarts(pageCount);
                    file.read(reinterpret_cast<char*>(pageStarts.data()), static_cast<std::streamsize>(pageCount * 2u));
                    for (uint16_t p = 0; p < pageCount; ++p) {
                        const uint16_t ps = pageStarts[p];
                        if (ps == 0xFFFFu || (ps & 0x8000u) != 0) continue; // NONE or multi-start skipped safely
                        uint64_t cursorOff = segOffset + static_cast<uint64_t>(p) * pageSize + ps;
                        for (uint32_t hop = 0; hop < 4096u; ++hop) {
                            if (cursorOff + 8u > guestMemorySize) break;
                            uint64_t raw = 0;
                            std::memcpy(&raw, guestMemoryBase + cursorOff, 8);
                            const bool isBind = (raw & (1ULL << 63)) != 0;
                            const uint32_t nextStride = static_cast<uint32_t>((raw >> 51) & 0xFFFu);
                            if (isBind) {
                                report.bindsDetected++;
                            } else {
                                const uint64_t target = raw & 0x0000000FFFFFFFFFULL;
                                const uint64_t high8 = (raw >> 36) & 0xFFULL;
                                const uint64_t cleanPtr = target | (high8 << 56);
                                std::memcpy(guestMemoryBase + cursorOff, &cleanPtr, 8);
                                report.rebasesApplied++;
                            }
                            if (nextStride == 0) break;
                            cursorOff += static_cast<uint64_t>(nextStride) * 4ULL;
                        }
                    }
                }
            }
        }
        oss << "| Rebases=" << report.rebasesApplied << " Binds=" << report.bindsDetected << " ";
    }

    if (image.entryPointOffset > 0 && image.textVmAddr >= baseVm) {
        report.entryGuestOffset = (image.textVmAddr - baseVm) + image.entryPointOffset;
    } else {
        report.entryGuestOffset = image.entryPointOffset;
    }
    report.status = report.segmentsMapped > 0 ? EngineStatus::Ok : EngineStatus::MemoryAllocationFailed;
    report.summary = oss.str();
    return report;
}

} // namespace loko2k
