#include "loko2k_subsystems.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <sys/stat.h>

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
