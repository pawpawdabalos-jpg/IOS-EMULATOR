#include "loko2k_subsystems.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <sstream>
#include <sys/stat.h>
#include <unordered_map>
#include <unordered_set>

namespace loko2k {

namespace {

uint16_t readU16LE(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t readU32LE(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t readU64LE(const uint8_t* p) {
    return static_cast<uint64_t>(readU32LE(p)) |
           (static_cast<uint64_t>(readU32LE(p + 4)) << 32);
}

bool hasSuffixCaseInsensitive(const std::string& name, const std::string& suffix) {
    if (name.size() < suffix.size()) return false;
    const size_t offset = name.size() - suffix.size();
    for (size_t i = 0; i < suffix.size(); ++i) {
        char a = name[offset + i];
        char b = suffix[i];
        if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
        if (a != b) return false;
    }
    return true;
}

std::string baseNameOf(const std::string& path) {
    const size_t pos = path.find_last_of("/\\");
    return (pos == std::string::npos) ? path : path.substr(pos + 1);
}

void scanDirRecursive(
    const std::string& dir,
    int depth,
    int maxDepth,
    size_t maxFiles,
    std::vector<std::string>& outPaths
) {
    if (depth > maxDepth || outPaths.size() >= maxFiles || dir.empty()) return;
    DIR* d = opendir(dir.c_str());
    if (!d) return;

    std::vector<std::string> subDirs;
    struct dirent* ent = nullptr;
    while ((ent = readdir(d)) != nullptr && outPaths.size() < maxFiles) {
        const std::string name = ent->d_name;
        if (name == "." || name == "..") continue;
        const std::string full = dir + (dir.back() == '/' ? "" : "/") + name;
        struct stat st{};
        if (stat(full.c_str(), &st) != 0) continue;
        if (S_ISREG(st.st_mode)) {
            if (hasSuffixCaseInsensitive(name, ".metallib")) {
                outPaths.push_back(full);
            }
        } else if (S_ISDIR(st.st_mode) && depth < maxDepth) {
            subDirs.push_back(full);
        }
    }
    closedir(d);

    std::sort(subDirs.begin(), subDirs.end());
    for (const auto& sub : subDirs) {
        if (outPaths.size() >= maxFiles) break;
        scanDirRecursive(sub, depth + 1, maxDepth, maxFiles, outPaths);
    }
}

} // namespace

void parseMetalFunctionList(const uint8_t* buf, size_t bufSize, MetalLibrarySummary& out) {
    if (!buf || bufSize < 4) return;
    const uint32_t rawCount = readU32LE(buf);
    out.declaredFunctionCount = rawCount;
    if (bufSize >= 8) {
        out.firstEntryLen = readU32LE(buf + 4);
    }
    const uint32_t declaredCount = std::min<uint32_t>(rawCount, 200000U);
    size_t pos = 4;
    for (uint32_t i = 0; i < declaredCount && pos + 4 <= bufSize; ++i) {
        const uint32_t entryLen = readU32LE(buf + pos);
        if (entryLen < 4 || pos + entryLen > bufSize) break;
        const size_t entryEnd = pos + entryLen;
        size_t cur = pos + 4;
        std::string fnName;
        bool hasType = false;
        uint8_t fnType = 0xFF;

        while (cur + 4 <= entryEnd) {
            const char* tag = reinterpret_cast<const char*>(buf + cur);
            cur += 4;
            if (std::memcmp(tag, "ENDT", 4) == 0) break;
            if (cur + 2 > entryEnd) break;
            const uint16_t tagLen = readU16LE(buf + cur);
            cur += 2;
            if (cur + tagLen > entryEnd) break;
            if (std::memcmp(tag, "NAME", 4) == 0 && tagLen > 0) {
                const char* raw = reinterpret_cast<const char*>(buf + cur);
                size_t sLen = tagLen;
                if (raw[sLen - 1] == '\0') sLen -= 1;
                fnName.assign(raw, sLen);
            } else if (std::memcmp(tag, "TYPE", 4) == 0 && tagLen >= 1) {
                hasType = true;
                fnType = buf[cur];
            }
            cur += tagLen;
        }

        out.functionCount++;
        if (hasType) {
            switch (fnType) {
                case 0: out.vertexCount++; break;
                case 1: out.fragmentCount++; break;
                case 2: out.kernelCount++; break;
                default: out.otherCount++; break;
            }
        } else {
            out.otherCount++;
        }

        if (!fnName.empty() && out.sampleFunctions.size() < 10) {
            out.sampleFunctions.push_back(fnName);
        }

        pos = entryEnd;
    }
}

bool hasAirBitcodeMagicBytes(const uint8_t* magic) {
    const bool isRawBitcode = (magic[0] == 'B' && magic[1] == 'C' && magic[2] == 0xC0 && magic[3] == 0xDE);
    const bool isBitcodeWrapper = (magic[0] == 0xDE && magic[1] == 0xC0 && magic[2] == 0x17 && magic[3] == 0x0B);
    return isRawBitcode || isBitcodeWrapper;
}

MetalLibrarySummary inspectMetalLibraryBuffer(const uint8_t* data, size_t size, const std::string& label) {
    MetalLibrarySummary out;
    out.path = label;
    out.fileName = label;
    out.fileSizeBytes = static_cast<uint64_t>(size);

    if (!data || size < 88) {
        out.error = "Buffer too small for MTLB header (" + std::to_string(size) + " B)";
        return out;
    }
    if (std::memcmp(data, "MTLB", 4) != 0) {
        out.error = "Invalid magic (expected MTLB)";
        return out;
    }

    out.valid = true;
    out.platform = readU16LE(data + 0x04);
    out.versionMajor = readU16LE(data + 0x06);
    out.versionMinor = readU16LE(data + 0x08);
    out.fileType = data[0x0A];
    out.osType = data[0x0B];

    const uint64_t funcListOffset = readU64LE(data + 0x18);
    const uint64_t funcListSize = readU64LE(data + 0x20);
    const uint64_t bitcodeOffset = readU64LE(data + 0x48);
    const uint64_t bitcodeSize = readU64LE(data + 0x50);
    out.funcListOffset = funcListOffset;
    out.funcListSize = funcListSize;
    out.bitcodeOffset = bitcodeOffset;
    out.bitcodeSizeBytes = bitcodeSize;

    if (bitcodeSize >= 4 && bitcodeOffset < out.fileSizeBytes &&
        out.fileSizeBytes - bitcodeOffset >= 4) {
        out.hasAirBitcodeMagic = hasAirBitcodeMagicBytes(data + bitcodeOffset);
    }

    constexpr uint64_t kMaxFuncListBytes = 16ULL * 1024ULL * 1024ULL;
    if (funcListSize >= 4 && funcListSize <= kMaxFuncListBytes &&
        funcListOffset < out.fileSizeBytes) {
        // MTLB funcListSize covers the entry payload or count+payload; include +4 safely if in bounds.
        const uint64_t avail = out.fileSizeBytes - funcListOffset;
        if (avail >= funcListSize) {
            const uint64_t readLen = std::min<uint64_t>(avail, funcListSize + 4ULL);
            parseMetalFunctionList(data + funcListOffset, static_cast<size_t>(readLen), out);
        }
    }

    return out;
}

MetalLibrarySummary inspectMetalLibraryFile(const std::string& filePath) {
    MetalLibrarySummary out;
    out.path = filePath;
    out.fileName = baseNameOf(filePath);

    struct stat st{};
    if (stat(filePath.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
        out.error = "File not found";
        return out;
    }
    out.fileSizeBytes = static_cast<uint64_t>(st.st_size);
    if (out.fileSizeBytes < 88) {
        out.error = "File too small for MTLB header (" + std::to_string(out.fileSizeBytes) + " B)";
        return out;
    }

    std::ifstream ifs(filePath, std::ios::binary);
    if (!ifs.is_open()) {
        out.error = "Unable to open file";
        return out;
    }

    uint8_t hdr[88]{};
    ifs.read(reinterpret_cast<char*>(hdr), sizeof(hdr));
    if (ifs.gcount() != static_cast<std::streamsize>(sizeof(hdr))) {
        out.error = "Short read on MTLB header";
        return out;
    }

    if (std::memcmp(hdr, "MTLB", 4) != 0) {
        out.error = "Invalid magic (expected MTLB)";
        return out;
    }

    out.valid = true;
    out.platform = readU16LE(hdr + 0x04);
    out.versionMajor = readU16LE(hdr + 0x06);
    out.versionMinor = readU16LE(hdr + 0x08);
    out.fileType = hdr[0x0A];
    out.osType = hdr[0x0B];

    const uint64_t funcListOffset = readU64LE(hdr + 0x18);
    const uint64_t funcListSize = readU64LE(hdr + 0x20);
    const uint64_t bitcodeOffset = readU64LE(hdr + 0x48);
    const uint64_t bitcodeSize = readU64LE(hdr + 0x50);
    out.funcListOffset = funcListOffset;
    out.funcListSize = funcListSize;
    out.bitcodeOffset = bitcodeOffset;
    out.bitcodeSizeBytes = bitcodeSize;

    // Inspect LLVM/AIR bitcode header magic without reading the whole shader payload.
    if (bitcodeSize >= 4 && bitcodeOffset < out.fileSizeBytes &&
        out.fileSizeBytes - bitcodeOffset >= 4) {
        uint8_t magic[4]{};
        ifs.seekg(static_cast<std::streamoff>(bitcodeOffset), std::ios::beg);
        ifs.read(reinterpret_cast<char*>(magic), sizeof(magic));
        if (ifs.gcount() == 4) {
            out.hasAirBitcodeMagic = hasAirBitcodeMagicBytes(magic);
        }
    }

    // Parse function list TLV directory (capped at 16 MB for safe mobile memory usage).
    constexpr uint64_t kMaxFuncListBytes = 16ULL * 1024ULL * 1024ULL;
    if (funcListSize >= 4 && funcListSize <= kMaxFuncListBytes &&
        funcListOffset < out.fileSizeBytes &&
        out.fileSizeBytes - funcListOffset >= funcListSize) {
        const uint64_t readLen = std::min<uint64_t>(out.fileSizeBytes - funcListOffset, funcListSize + 4ULL);
        std::vector<uint8_t> buf(static_cast<size_t>(readLen));
        ifs.seekg(static_cast<std::streamoff>(funcListOffset), std::ios::beg);
        ifs.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(readLen));
        if (ifs.gcount() >= 4) {
            parseMetalFunctionList(buf.data(), static_cast<size_t>(ifs.gcount()), out);
        }
    }

    return out;
}

std::vector<MetalLibrarySummary> scanBundleMetalLibraries(const std::string& bundleDir, size_t maxFiles) {
    std::vector<std::string> paths;
    scanDirRecursive(bundleDir, 0, 7, maxFiles, paths);
    if (paths.empty()) {
        const size_t slash = bundleDir.find_last_of("/\\");
        if (slash != std::string::npos && slash > 0) {
            const std::string parent = bundleDir.substr(0, slash);
            scanDirRecursive(parent, 0, 4, maxFiles, paths);
        }
    }
    std::sort(paths.begin(), paths.end());
    paths.erase(std::unique(paths.begin(), paths.end()), paths.end());

    std::vector<MetalLibrarySummary> results;
    results.reserve(paths.size());
    for (const auto& p : paths) {
        results.push_back(inspectMetalLibraryFile(p));
    }
    return results;
}

namespace {

class BitstreamReader {
public:
    BitstreamReader(const uint8_t* data, size_t sizeBytes)
        : data_(data), sizeBytes_(sizeBytes), totalBits_(static_cast<uint64_t>(sizeBytes) * 8ULL) {}

    uint64_t bitPos() const { return bitPos_; }
    uint64_t totalBits() const { return totalBits_; }
    uint64_t bitsRemaining() const { return (bitPos_ <= totalBits_) ? (totalBits_ - bitPos_) : 0ULL; }
    bool atEnd() const { return bitPos_ >= totalBits_; }

    bool read(uint32_t numBits, uint32_t& out) {
        out = 0u;
        if (numBits == 0u) return true;
        if (numBits > 32u || bitsRemaining() < numBits) return false;
        uint32_t val = 0u;
        uint32_t collected = 0u;
        while (collected < numBits) {
            const size_t byteIdx = static_cast<size_t>(bitPos_ >> 3);
            const uint32_t bitOff = static_cast<uint32_t>(bitPos_ & 7ULL);
            const uint32_t take = std::min<uint32_t>(8u - bitOff, numBits - collected);
            const uint32_t mask = (take == 8u) ? 0xFFu : ((1u << take) - 1u);
            const uint32_t chunk = (static_cast<uint32_t>(data_[byteIdx]) >> bitOff) & mask;
            val |= (chunk << collected);
            collected += take;
            bitPos_ += take;
        }
        out = val;
        return true;
    }

    bool readVbr64(uint32_t width, uint64_t& out) {
        out = 0ULL;
        if (width == 0u || width > 32u) return false;
        const uint32_t highBit = 1u << (width - 1u);
        const uint32_t payloadMask = highBit - 1u;
        uint64_t result = 0ULL;
        uint32_t shift = 0u;
        for (uint32_t iter = 0u; iter < 16u; ++iter) {
            uint32_t piece = 0u;
            if (!read(width, piece)) return false;
            const uint64_t part = static_cast<uint64_t>(piece & payloadMask);
            if (shift < 64u) {
                result |= (part << shift);
            }
            if ((piece & highBit) == 0u) {
                out = result;
                return true;
            }
            shift += (width - 1u);
        }
        return false;
    }

    bool align32() {
        const uint64_t rem = bitPos_ & 31ULL;
        if (rem == 0ULL) return true;
        const uint64_t skip = 32ULL - rem;
        if (bitsRemaining() < skip) return false;
        bitPos_ += skip;
        return true;
    }

    bool readBlob(std::vector<uint8_t>& outBlob, size_t maxKeepBytes) {
        outBlob.clear();
        uint64_t blobLen = 0ULL;
        if (!readVbr64(6u, blobLen)) return false;
        if (!align32()) return false;
        const uint64_t bytePos = bitPos_ >> 3;
        if (blobLen > static_cast<uint64_t>(sizeBytes_) || bytePos > static_cast<uint64_t>(sizeBytes_) - blobLen) {
            return false;
        }
        const size_t keep = static_cast<size_t>(std::min<uint64_t>(blobLen, static_cast<uint64_t>(maxKeepBytes)));
        if (keep > 0u) {
            outBlob.assign(data_ + static_cast<size_t>(bytePos), data_ + static_cast<size_t>(bytePos) + keep);
        }
        bitPos_ += blobLen * 8ULL;
        return align32();
    }

    bool skipToBit(uint64_t targetBit) {
        if (targetBit < bitPos_ || targetBit > totalBits_) return false;
        bitPos_ = targetBit;
        return true;
    }

private:
    const uint8_t* data_ = nullptr;
    size_t sizeBytes_ = 0u;
    uint64_t bitPos_ = 0ULL;
    uint64_t totalBits_ = 0ULL;
};

struct AbbrevOp {
    bool isLiteral = false;
    uint64_t value = 0ULL; // literal value or encoding data (width)
    uint32_t enc = 0u;     // 1=Fixed, 2=VBR, 3=Array, 4=Char6, 5=Blob
};

struct AbbrevDef {
    std::vector<AbbrevOp> ops;
};

struct BlockFrame {
    uint32_t blockId = 0u;
    uint32_t abbrevLen = 2u;
    uint64_t endBit = 0ULL;
    std::vector<AbbrevDef> abbrevs;
};

char decodeChar6(uint32_t v) {
    if (v <= 25u) return static_cast<char>('a' + v);
    if (v <= 51u) return static_cast<char>('A' + (v - 26u));
    if (v <= 61u) return static_cast<char>('0' + (v - 52u));
    if (v == 62u) return '.';
    if (v == 63u) return '_';
    return '?';
}

const char* llvmBlockName(uint32_t bid) {
    switch (bid) {
        case 0u: return "BI";
        case 8u: return "MOD";
        case 9u: return "PA";
        case 10u: return "PAG";
        case 11u: return "CST";
        case 12u: return "FN";
        case 13u: return "ID";
        case 14u: return "VST";
        case 15u: return "MD";
        case 16u: return "MDA";
        case 17u: return "TY";
        case 18u: return "UL";
        case 22u: return "MDK";
        case 23u: return "STR";
        case 24u: return "FLT";
        case 25u: return "SYM";
        case 26u: return "SYN";
        default: return "BLK";
    }
}

bool decodeSingleAbbrevScalar(BitstreamReader& br, const AbbrevOp& op, uint64_t& outVal) {
    if (op.isLiteral) {
        outVal = op.value;
        return true;
    }
    switch (op.enc) {
        case 1u: { // Fixed
            uint32_t v = 0u;
            if (!br.read(static_cast<uint32_t>(op.value), v)) return false;
            outVal = static_cast<uint64_t>(v);
            return true;
        }
        case 2u: // VBR
            return br.readVbr64(static_cast<uint32_t>(op.value), outVal);
        case 4u: { // Char6
            uint32_t v = 0u;
            if (!br.read(6u, v)) return false;
            outVal = static_cast<uint64_t>(static_cast<uint8_t>(decodeChar6(v)));
            return true;
        }
        default:
            return false;
    }
}

std::string opsToAscii(const std::vector<uint64_t>& ops, size_t startIdx, size_t maxLen) {
    std::string s;
    for (size_t i = startIdx; i < ops.size() && s.size() < maxLen; ++i) {
        const uint8_t ch = static_cast<uint8_t>(ops[i] & 0xFFu);
        if (ch >= 32u && ch <= 126u) s.push_back(static_cast<char>(ch));
        else if (ch == 0u) break;
        else s.push_back('.');
    }
    return s;
}

std::string bytesToAsciiPeek(const uint8_t* ptr, size_t len, size_t maxLen) {
    std::string s;
    if (!ptr || len == 0u) return s;
    const size_t lim = std::min(len, maxLen);
    for (size_t i = 0u; i < lim; ++i) {
        const uint8_t ch = ptr[i];
        if (ch >= 32u && ch <= 126u) s.push_back(static_cast<char>(ch));
        else s.push_back('|');
    }
    return s;
}

void collectAirTokens(const std::string& raw, std::vector<std::string>& outTokens,
                      std::unordered_set<std::string>& seen, size_t maxTokens) {
    if (outTokens.size() >= maxTokens) return;
    static const char* kKeys[] = {
        "air.", "llvm.", "apple", "metal", "Main", "position", "color", "tex", "samp",
        "buf", "coord", "vert", "frag", "float", "half", "uint", "int", "stage", "uniform"
    };
    std::string tok;
    auto flush = [&]() {
        if (tok.size() >= 3u && outTokens.size() < maxTokens) {
            bool interesting = false;
            for (const char* k : kKeys) {
                if (tok.find(k) != std::string::npos) {
                    interesting = true;
                    break;
                }
            }
            if (interesting && seen.insert(tok).second) {
                outTokens.push_back(tok);
            }
        }
        tok.clear();
    };
    for (char c : raw) {
        const unsigned char uc = static_cast<unsigned char>(c);
        if ((uc >= 'a' && uc <= 'z') || (uc >= 'A' && uc <= 'Z') ||
            (uc >= '0' && uc <= '9') || c == '.' || c == '_' || c == '-' || c == ':' || c == '$') {
            if (tok.size() < 64u) tok.push_back(c);
        } else {
            flush();
        }
    }
    flush();
}

} // namespace

AirBitcodeSummary inspectAirBitcodeBuffer(const uint8_t* data, size_t size) {
    AirBitcodeSummary out;
    if (!data || size < 8u) {
        out.error = "bitcode buffer too small";
        return out;
    }

    const uint8_t* bcData = data;
    size_t bcSize = size;
    if (size >= 20u && data[0] == 0xDE && data[1] == 0xC0 && data[2] == 0x17 && data[3] == 0x0B) {
        out.wrapped = true;
        out.wrapperVersion = readU32LE(data + 4);
        out.wrapperOffset = readU32LE(data + 8);
        out.wrapperSize = readU32LE(data + 12);
        out.wrapperCpuType = readU32LE(data + 16);
        if (out.wrapperOffset >= size || out.wrapperSize < 4u ||
            size - out.wrapperOffset < out.wrapperSize) {
            out.error = "invalid wrapper bounds";
            return out;
        }
        bcData = data + out.wrapperOffset;
        bcSize = static_cast<size_t>(out.wrapperSize);
    }

    if (bcSize < 4u || bcData[0] != 'B' || bcData[1] != 'C' || bcData[2] != 0xC0 || bcData[3] != 0xDE) {
        out.error = "missing BC C0 DE magic";
        return out;
    }
    out.bcMagicOk = true;

    BitstreamReader br(bcData + 4, bcSize - 4);
    out.totalBits = br.totalBits();

    std::vector<BlockFrame> stack;
    BlockFrame root;
    root.blockId = 0xFFFFFFFFu;
    root.abbrevLen = 2u;
    root.endBit = br.totalBits();
    stack.push_back(std::move(root));

    std::unordered_map<uint32_t, std::vector<AbbrevDef>> blockInfoAbbrevs;
    uint32_t currentBlockInfoBid = 0xFFFFFFFFu;
    std::unordered_map<uint32_t, uint32_t> blockCounts;
    std::unordered_map<uint32_t, uint32_t> fnOpCounts;
    std::vector<std::string> vstList;
    std::vector<std::string> airTokList;
    std::unordered_set<std::string> airTokSeen;

    constexpr uint32_t kMaxDepth = 12u;
    constexpr uint32_t kMaxIters = 200000u;
    constexpr size_t kMaxAbbrevsPerBlock = 256u;
    constexpr size_t kMaxRecordOps = 4096u;
    constexpr size_t kMaxBlobKeep = 65536u;

    auto processRecord = [&](uint32_t blockId, uint32_t code,
                             const std::vector<uint64_t>& ops,
                             const std::vector<uint8_t>& blob, bool hasBlob) {
        out.totalRecords++;
        if (blockId == 0u) { // BLOCKINFO
            if (code == 1u && !ops.empty()) {
                currentBlockInfoBid = static_cast<uint32_t>(ops[0]);
            }
            return;
        }
        if (blockId == 8u) { // MODULE
            if (code == 2u && out.triple.empty()) {
                out.triple = opsToAscii(ops, 0u, 80u);
            } else if (code == 3u && out.dataLayout.empty()) {
                out.dataLayout = opsToAscii(ops, 0u, 80u);
            } else if (code == 7u) {
                out.globalVarRecords++;
            } else if (code == 8u) {
                out.funcDeclRecords++;
            }
        } else if (blockId == 11u) { // CONSTANTS
            out.constRecords++;
        } else if (blockId == 12u) { // FUNCTION
            out.fnInstRecords++;
            fnOpCounts[code]++;
        } else if (blockId == 14u) { // VALUE_SYMTAB
            if (code == 1u && ops.size() >= 2u) {
                const std::string sym = opsToAscii(ops, 1u, 64u);
                if (!sym.empty() && vstList.size() < 24u) vstList.push_back(sym);
                collectAirTokens(sym, airTokList, airTokSeen, 32u);
            } else if (code == 2u && ops.size() >= 3u) {
                const std::string sym = opsToAscii(ops, 2u, 64u);
                if (!sym.empty() && vstList.size() < 24u) vstList.push_back(sym);
                collectAirTokens(sym, airTokList, airTokSeen, 32u);
            }
        } else if (blockId == 15u) { // METADATA
            out.metadataRecords++;
            if (code == 1u && !ops.empty()) {
                const std::string ms = opsToAscii(ops, 0u, 96u);
                collectAirTokens(ms, airTokList, airTokSeen, 32u);
            } else if (code == 22u && hasBlob) { // METADATA_STRINGS
                out.metaStrBlobCount = !ops.empty() ? static_cast<uint32_t>(ops[0]) : 0u;
                out.metaStrBlobBytes = static_cast<uint32_t>(blob.size());
                const size_t strOff = (ops.size() >= 2u)
                    ? static_cast<size_t>(std::min<uint64_t>(ops[1], blob.size()))
                    : 0u;
                if (strOff < blob.size()) {
                    const std::string peek = bytesToAsciiPeek(blob.data() + strOff, blob.size() - strOff, 220u);
                    if (out.metaStrPeek.empty()) out.metaStrPeek = peek;
                    collectAirTokens(peek, airTokList, airTokSeen, 32u);
                }
            }
        } else if (blockId == 17u) { // TYPE
            out.typeRecords++;
        } else if (blockId == 23u && code == 1u && hasBlob) { // STRTAB_BLOB
            const std::string peek = bytesToAsciiPeek(blob.data(), blob.size(), 180u);
            if (out.strtabPeek.empty()) out.strtabPeek = peek;
            collectAirTokens(std::string(reinterpret_cast<const char*>(blob.data()), blob.size()),
                             airTokList, airTokSeen, 32u);
        }
    };

    std::vector<uint64_t> recOps;
    std::vector<uint8_t> recBlob;
    recOps.reserve(64u);

    uint32_t iters = 0u;
    while (!stack.empty() && iters < kMaxIters) {
        iters++;
        BlockFrame& cur = stack.back();
        if (br.bitPos() >= cur.endBit || br.bitsRemaining() < cur.abbrevLen) {
            break;
        }
        uint32_t abbrevId = 0u;
        if (!br.read(cur.abbrevLen, abbrevId)) {
            out.error = "EOF reading abbrevId";
            break;
        }
        if (abbrevId == 0u) { // END_BLOCK
            if (!br.align32()) {
                out.error = "EOF align32 on END_BLOCK";
                break;
            }
            if (cur.blockId == 0u) currentBlockInfoBid = 0xFFFFFFFFu;
            stack.pop_back();
            continue;
        }
        if (abbrevId == 1u) { // ENTER_SUBBLOCK
            uint64_t bid64 = 0ULL;
            uint64_t newLen64 = 0ULL;
            uint32_t blockWords = 0u;
            if (!br.readVbr64(8u, bid64) || !br.readVbr64(4u, newLen64) ||
                !br.align32() || !br.read(32u, blockWords)) {
                out.error = "EOF in ENTER_SUBBLOCK";
                break;
            }
            if (newLen64 == 0ULL || newLen64 > 32ULL || stack.size() >= kMaxDepth) {
                out.error = "invalid subblock abbrevLen/depth";
                break;
            }
            const uint64_t subEnd = br.bitPos() + static_cast<uint64_t>(blockWords) * 32ULL;
            if (subEnd > br.totalBits()) {
                out.error = "subblock exceeds bitstream";
                break;
            }
            const uint32_t bid = static_cast<uint32_t>(bid64);
            BlockFrame nf;
            nf.blockId = bid;
            nf.abbrevLen = static_cast<uint32_t>(newLen64);
            nf.endBit = subEnd;
            auto biIt = blockInfoAbbrevs.find(bid);
            if (biIt != blockInfoAbbrevs.end()) {
                nf.abbrevs = biIt->second;
            }
            out.totalBlocks++;
            blockCounts[bid]++;
            stack.push_back(std::move(nf));
            continue;
        }
        if (abbrevId == 2u) { // DEFINE_ABBREV
            uint64_t numOps = 0ULL;
            if (!br.readVbr64(5u, numOps) || numOps > 64ULL) {
                out.error = "invalid DEFINE_ABBREV count";
                break;
            }
            AbbrevDef def;
            bool okDef = true;
            for (uint64_t i = 0ULL; i < numOps; ++i) {
                uint32_t isLit = 0u;
                if (!br.read(1u, isLit)) { okDef = false; break; }
                AbbrevOp op;
                if (isLit != 0u) {
                    op.isLiteral = true;
                    if (!br.readVbr64(8u, op.value)) { okDef = false; break; }
                } else {
                    uint32_t enc = 0u;
                    if (!br.read(3u, enc)) { okDef = false; break; }
                    op.enc = enc;
                    if (enc == 1u || enc == 2u) {
                        if (!br.readVbr64(5u, op.value) || op.value == 0ULL || op.value > 32ULL) {
                            okDef = false;
                            break;
                        }
                    } else if (enc != 3u && enc != 4u && enc != 5u) {
                        okDef = false;
                        break;
                    }
                }
                def.ops.push_back(op);
            }
            if (!okDef) {
                out.error = "malformed DEFINE_ABBREV";
                break;
            }
            out.totalAbbrevs++;
            if (cur.blockId == 0u && currentBlockInfoBid != 0xFFFFFFFFu) {
                auto& list = blockInfoAbbrevs[currentBlockInfoBid];
                if (list.size() < kMaxAbbrevsPerBlock) list.push_back(std::move(def));
            } else {
                if (cur.abbrevs.size() < kMaxAbbrevsPerBlock) cur.abbrevs.push_back(std::move(def));
            }
            continue;
        }
        if (abbrevId == 3u) { // UNABBREV_RECORD
            uint64_t code64 = 0ULL;
            uint64_t nOps = 0ULL;
            if (!br.readVbr64(6u, code64) || !br.readVbr64(6u, nOps) || nOps > 65536ULL) {
                out.error = "invalid UNABBREV_RECORD header";
                break;
            }
            recOps.clear();
            recBlob.clear();
            bool okRec = true;
            for (uint64_t i = 0ULL; i < nOps; ++i) {
                uint64_t v = 0ULL;
                if (!br.readVbr64(6u, v)) { okRec = false; break; }
                if (recOps.size() < kMaxRecordOps) recOps.push_back(v);
            }
            if (!okRec) {
                out.error = "EOF in UNABBREV_RECORD";
                break;
            }
            processRecord(cur.blockId, static_cast<uint32_t>(code64), recOps, recBlob, false);
            continue;
        }

        // Abbreviated record (>= 4)
        const size_t aIdx = static_cast<size_t>(abbrevId - 4u);
        if (aIdx >= cur.abbrevs.size()) {
            out.error = "abbrevId out of range (" + std::to_string(abbrevId) +
                        " in blk " + std::to_string(cur.blockId) + ")";
            break;
        }
        const AbbrevDef& def = cur.abbrevs[aIdx];
        if (def.ops.empty()) {
            out.error = "empty abbrev def";
            break;
        }
        uint64_t code64 = 0ULL;
        if (!decodeSingleAbbrevScalar(br, def.ops[0], code64)) {
            out.error = "EOF decoding abbrev code";
            break;
        }
        recOps.clear();
        recBlob.clear();
        bool hasBlob = false;
        bool okRec = true;
        for (size_t i = 1u; i < def.ops.size(); ++i) {
            const AbbrevOp& op = def.ops[i];
            if (!op.isLiteral && op.enc == 3u) { // Array
                if (i + 1u >= def.ops.size()) { okRec = false; break; }
                const AbbrevOp& elemOp = def.ops[i + 1u];
                uint64_t numElts = 0ULL;
                if (!br.readVbr64(6u, numElts) || numElts > 131072ULL) { okRec = false; break; }
                for (uint64_t e = 0ULL; e < numElts; ++e) {
                    uint64_t ev = 0ULL;
                    if (!decodeSingleAbbrevScalar(br, elemOp, ev)) { okRec = false; break; }
                    if (recOps.size() < kMaxRecordOps) recOps.push_back(ev);
                }
                i++; // consumed element operand
            } else if (!op.isLiteral && op.enc == 5u) { // Blob
                if (!br.readBlob(recBlob, kMaxBlobKeep)) { okRec = false; break; }
                hasBlob = true;
            } else {
                uint64_t v = 0ULL;
                if (!decodeSingleAbbrevScalar(br, op, v)) { okRec = false; break; }
                if (recOps.size() < kMaxRecordOps) recOps.push_back(v);
            }
            if (!okRec) break;
        }
        if (!okRec) {
            out.error = "EOF decoding abbrev record in blk " + std::to_string(cur.blockId);
            break;
        }
        processRecord(cur.blockId, static_cast<uint32_t>(code64), recOps, recBlob, hasBlob);
    }

    out.bitsConsumed = br.bitPos();
    out.parsedOk = out.error.empty() && out.totalBlocks > 0u;

    {
        std::vector<std::pair<uint32_t, uint32_t>> bv(blockCounts.begin(), blockCounts.end());
        std::sort(bv.begin(), bv.end());
        std::ostringstream hs;
        for (size_t i = 0u; i < bv.size(); ++i) {
            if (i > 0u) hs << ",";
            hs << llvmBlockName(bv[i].first);
            if (bv[i].first != 0u && bv[i].first != 8u && bv[i].first != 11u &&
                bv[i].first != 12u && bv[i].first != 14u && bv[i].first != 15u &&
                bv[i].first != 17u && bv[i].first != 23u) {
                hs << "(" << bv[i].first << ")";
            }
            hs << ":" << bv[i].second;
        }
        out.blockHistogram = hs.str();
    }
    {
        std::vector<std::pair<uint32_t, uint32_t>> fv(fnOpCounts.begin(), fnOpCounts.end());
        std::sort(fv.begin(), fv.end(), [](const auto& a, const auto& b) {
            return (a.second != b.second) ? (a.second > b.second) : (a.first < b.first);
        });
        std::ostringstream fs;
        const size_t lim = std::min<size_t>(fv.size(), 10u);
        for (size_t i = 0u; i < lim; ++i) {
            if (i > 0u) fs << ",";
            fs << fv[i].first << ":" << fv[i].second;
        }
        out.fnTopOps = fs.str();
    }
    {
        std::ostringstream vs;
        for (size_t i = 0u; i < vstList.size(); ++i) {
            if (i > 0u) vs << ",";
            vs << vstList[i];
        }
        out.vstSymbols = vs.str();
    }
    {
        std::ostringstream as;
        for (size_t i = 0u; i < airTokList.size(); ++i) {
            if (i > 0u) as << ",";
            as << airTokList[i];
        }
        out.airStrings = as.str();
    }
    return out;
}

std::vector<uint32_t> buildSpirvPassThroughVertexModule() {
    // Clean-room SPIR-V 1.0 vertex shader (strict Vulkan 1.1 gl_PerVertex Block):
    // out gl_PerVertex { vec4 gl_Position; };
    // void main() { gl_Position = vec4(0.0, 0.0, 0.0, 1.0); }
    return {
        0x07230203u, 0x00010000u, 0x00000000u, 0x00000011u, 0x00000000u,
        0x00020011u, 0x00000001u,
        0x0003000Eu, 0x00000000u, 0x00000001u,
        0x0006000Fu, 0x00000000u, 0x00000001u, 0x6E69616Du, 0x00000000u, 0x00000008u,
        0x00030047u, 0x00000006u, 0x00000002u,
        0x00050048u, 0x00000006u, 0x00000000u, 0x0000000Bu, 0x00000000u,
        0x00020013u, 0x00000002u,
        0x00030021u, 0x00000003u, 0x00000002u,
        0x00030016u, 0x00000004u, 0x00000020u,
        0x00040017u, 0x00000005u, 0x00000004u, 0x00000004u,
        0x0003001Eu, 0x00000006u, 0x00000005u,
        0x00040020u, 0x00000007u, 0x00000003u, 0x00000006u,
        0x0004003Bu, 0x00000007u, 0x00000008u, 0x00000003u,
        0x00040015u, 0x00000009u, 0x00000020u, 0x00000001u,
        0x0004002Bu, 0x00000009u, 0x0000000Au, 0x00000000u,
        0x00040020u, 0x0000000Bu, 0x00000003u, 0x00000005u,
        0x0004002Bu, 0x00000004u, 0x0000000Cu, 0x00000000u,
        0x0004002Bu, 0x00000004u, 0x0000000Du, 0x3F800000u,
        0x0007002Cu, 0x00000005u, 0x0000000Eu, 0x0000000Cu, 0x0000000Cu, 0x0000000Cu, 0x0000000Du,
        0x00050036u, 0x00000002u, 0x00000001u, 0x00000000u, 0x00000003u,
        0x000200F8u, 0x0000000Fu,
        0x00050041u, 0x0000000Bu, 0x00000010u, 0x00000008u, 0x0000000Au,
        0x0003003Eu, 0x00000010u, 0x0000000Eu,
        0x000100FDu,
        0x00010038u
    };
}

std::vector<uint32_t> buildSpirvSolidColorFragmentModule() {
    // Clean-room SPIR-V 1.0 fragment shader:
    // layout(location = 0) out vec4 outColor;
    // void main() { outColor = vec4(0.95, 0.62, 0.04, 1.0); }
    return {
        0x07230203u, 0x00010000u, 0x00000000u, 0x0000000Eu, 0x00000000u,
        0x00020011u, 0x00000001u,
        0x0003000Eu, 0x00000000u, 0x00000001u,
        0x0006000Fu, 0x00000004u, 0x00000001u, 0x6E69616Du, 0x00000000u, 0x00000007u,
        0x00030010u, 0x00000001u, 0x00000007u,
        0x00040047u, 0x00000007u, 0x0000001Eu, 0x00000000u,
        0x00020013u, 0x00000002u,
        0x00030021u, 0x00000003u, 0x00000002u,
        0x00030016u, 0x00000004u, 0x00000020u,
        0x00040017u, 0x00000005u, 0x00000004u, 0x00000004u,
        0x00040020u, 0x00000006u, 0x00000003u, 0x00000005u,
        0x0004003Bu, 0x00000006u, 0x00000007u, 0x00000003u,
        0x0004002Bu, 0x00000004u, 0x00000008u, 0x3F733333u,
        0x0004002Bu, 0x00000004u, 0x00000009u, 0x3F1EB852u,
        0x0004002Bu, 0x00000004u, 0x0000000Au, 0x3D23D70Au,
        0x0004002Bu, 0x00000004u, 0x0000000Bu, 0x3F800000u,
        0x0007002Cu, 0x00000005u, 0x0000000Cu, 0x00000008u, 0x00000009u, 0x0000000Au, 0x0000000Bu,
        0x00050036u, 0x00000002u, 0x00000001u, 0x00000000u, 0x00000003u,
        0x000200F8u, 0x0000000Du,
        0x0003003Eu, 0x00000007u, 0x0000000Cu,
        0x000100FDu,
        0x00010038u
    };
}

} // namespace loko2k
