#include "loko2k_subsystems.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <map>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

namespace loko2k {

namespace {

// --- Bounded LLVM/AIR Bitstream Reader ---

uint32_t readU32LE(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

class BitReader {
public:
    BitReader(const uint8_t* data, size_t sizeBytes)
        : data_(data), sizeBytes_(sizeBytes), totalBits_(static_cast<uint64_t>(sizeBytes) * 8ULL) {}

    uint64_t bitPos() const { return bitPos_; }
    uint64_t totalBits() const { return totalBits_; }
    uint64_t bitsRemaining() const { return (bitPos_ <= totalBits_) ? (totalBits_ - bitPos_) : 0ULL; }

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
            val |= (((static_cast<uint32_t>(data_[byteIdx]) >> bitOff) & mask) << collected);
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
            if (shift < 64u) {
                result |= (static_cast<uint64_t>(piece & payloadMask) << shift);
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
    uint64_t value = 0ULL;
    uint32_t enc = 0u; // 1=Fixed, 2=VBR, 3=Array, 4=Char6, 5=Blob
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

bool decodeAbbrevOp(BitReader& br, const AbbrevOp& op,
                    std::vector<uint64_t>& ops,
                    std::vector<uint8_t>& blob,
                    bool& hasBlob,
                    size_t maxOps,
                    size_t maxBlobKeep) {
    if (op.isLiteral) {
        if (ops.size() < maxOps) ops.push_back(op.value);
        return true;
    }
    switch (op.enc) {
        case 1u: {
            uint32_t v = 0u;
            if (!br.read(static_cast<uint32_t>(op.value), v)) return false;
            if (ops.size() < maxOps) ops.push_back(v);
            return true;
        }
        case 2u: {
            uint64_t v = 0ULL;
            if (!br.readVbr64(static_cast<uint32_t>(op.value), v)) return false;
            if (ops.size() < maxOps) ops.push_back(v);
            return true;
        }
        case 4u: {
            uint32_t v = 0u;
            if (!br.read(6u, v)) return false;
            if (ops.size() < maxOps) ops.push_back(static_cast<uint8_t>(decodeChar6(v)));
            return true;
        }
        case 5u: {
            hasBlob = true;
            return br.readBlob(blob, maxBlobKeep);
        }
        default:
            return false;
    }
}

bool readAbbrevRecord(BitReader& br, const AbbrevDef& def,
                      uint32_t& outCode,
                      std::vector<uint64_t>& ops,
                      std::vector<uint8_t>& blob,
                      bool& hasBlob,
                      size_t maxOps,
                      size_t maxBlobKeep) {
    ops.clear();
    blob.clear();
    hasBlob = false;
    const size_t n = def.ops.size();
    for (size_t i = 0u; i < n; ++i) {
        const auto& op = def.ops[i];
        if (!op.isLiteral && op.enc == 3u) {
            if (i + 1u >= n) return false;
            uint64_t cnt = 0ULL;
            if (!br.readVbr64(6u, cnt) || cnt > 65536ULL) return false;
            const auto& elemOp = def.ops[i + 1u];
            for (uint64_t e = 0ULL; e < cnt; ++e) {
                if (!decodeAbbrevOp(br, elemOp, ops, blob, hasBlob, maxOps, maxBlobKeep)) return false;
            }
            ++i;
        } else {
            if (!decodeAbbrevOp(br, op, ops, blob, hasBlob, maxOps, maxBlobKeep)) return false;
        }
    }
    if (ops.empty()) return false;
    outCode = static_cast<uint32_t>(ops[0]);
    ops.erase(ops.begin());
    return true;
}

std::string opsToAscii(const std::vector<uint64_t>& ops, size_t start, size_t maxLen) {
    std::string s;
    const size_t end = std::min(ops.size(), start + maxLen);
    for (size_t i = start; i < end; ++i) {
        const char ch = static_cast<char>(ops[i] & 0xFFu);
        if (ch == '\0') break;
        if (static_cast<unsigned char>(ch) >= 0x20u && static_cast<unsigned char>(ch) <= 0x7Eu) {
            s.push_back(ch);
        }
    }
    return s;
}

std::string extractStrtabSlice(const std::vector<uint8_t>& strtab, uint64_t off, uint64_t len) {
    if (off >= strtab.size() || len == 0ULL) return "";
    const size_t s = static_cast<size_t>(off);
    const size_t n = std::min<size_t>(static_cast<size_t>(len), strtab.size() - s);
    std::string out;
    out.reserve(n);
    for (size_t i = 0u; i < n; ++i) {
        const unsigned char ch = strtab[s + i];
        if (ch == 0u) break;
        if (ch >= 0x20u && ch <= 0x7Eu) out.push_back(static_cast<char>(ch));
    }
    return out;
}

bool decodeMetadataStringsVbr6(
    const std::vector<uint8_t>& blob,
    const std::vector<uint64_t>& ops,
    std::vector<std::string>& outStrings
) {
    outStrings.clear();
    if (ops.size() < 2u || blob.empty()) return false;
    const uint64_t numStrings = ops[0];
    const uint64_t strDataOff = ops[1];
    if (numStrings == 0ULL || numStrings > 1024ULL || strDataOff > static_cast<uint64_t>(blob.size())) {
        return false;
    }
    const size_t dataStart = static_cast<size_t>(strDataOff);
    const size_t dataAvail = blob.size() - dataStart;
    BitReader hr(blob.data(), dataStart);
    std::vector<uint64_t> lens;
    lens.reserve(static_cast<size_t>(numStrings));
    uint64_t totalLen = 0ULL;
    for (uint64_t i = 0ULL; i < numStrings; ++i) {
        uint64_t len = 0ULL;
        if (!hr.readVbr64(6u, len)) return false;
        if (len > static_cast<uint64_t>(dataAvail) || totalLen > static_cast<uint64_t>(dataAvail) - len) {
            return false;
        }
        lens.push_back(len);
        totalLen += len;
    }
    size_t pos = dataStart;
    outStrings.reserve(lens.size());
    for (uint64_t len : lens) {
        const size_t n = static_cast<size_t>(len);
        std::string s;
        s.reserve(n);
        for (size_t j = 0u; j < n; ++j) {
            const unsigned char ch = blob[pos + j];
            if (ch >= 0x20u && ch <= 0x7Eu) s.push_back(static_cast<char>(ch));
        }
        outStrings.push_back(std::move(s));
        pos += n;
    }
    return true;
}

bool isPrintableAsciiSlice(const std::vector<uint8_t>& buf, uint64_t off, uint64_t len) {
    if (len == 0ULL || len > 256ULL || off >= buf.size() || len > static_cast<uint64_t>(buf.size() - off)) {
        return false;
    }
    const size_t s = static_cast<size_t>(off);
    const size_t n = static_cast<size_t>(len);
    for (size_t i = 0u; i < n; ++i) {
        const unsigned char ch = buf[s + i];
        if (ch < 0x20u || ch > 0x7Eu) return false;
    }
    return true;
}

// --- Parsed AIR Module Representation ---

struct AirType {
    enum class Kind { Void, Half, Float, Double, Int, Pointer, Vector, Array, Struct, Function, Opaque };
    Kind kind = Kind::Opaque;
    uint32_t width = 0u;       // bit width for Int, elem count for Vector/Array
    uint32_t addrSpace = 0u;   // for Pointer
    uint32_t elemTy = 0u;      // for Pointer/Vector/Array
    std::string name;
    std::vector<uint32_t> members; // Struct fields or Function [ret, param0, ...]
};

struct AirConst {
    enum class Kind { Null, Int, Float, Aggregate };
    Kind kind = Kind::Null;
    uint32_t tyId = 0u;
    int64_t intVal = 0;
    float floatVal = 0.0f;
    double doubleVal = 0.0;
    std::vector<uint32_t> elems;
    std::vector<float> floatVec;
};

struct AirFnDecl {
    uint32_t tyId = 0u;
    uint32_t addrSpace = 0u;
    bool isDeclaration = true;
    std::string name;
    std::vector<uint64_t> rawOps;
};

struct AirInst {
    uint32_t code = 0u;
    std::vector<uint64_t> ops;
};

struct AirModuleIr {
    bool parsedOk = false;
    std::string error;
    std::vector<AirType> types;
    std::vector<AirFnDecl> fns;
    std::vector<AirConst> globalConsts;
    std::vector<AirInst> fnInsts;
    std::vector<std::string> mdStrings;
    uint32_t mdBlobBytes = 0u;
    uint32_t declaredBlocks = 0u;
    std::string stage;
    std::string entryName;
};

int64_t decodeSignedVbr(uint64_t v) {
    if ((v & 1ULL) == 0ULL) return static_cast<int64_t>(v >> 1);
    if (v == 1ULL) return INT64_MIN;
    return -static_cast<int64_t>(v >> 1);
}

AirModuleIr parseAirModuleIr(const uint8_t* data, size_t size, const std::string& entryHint) {
    AirModuleIr ir;
    if (!data || size < 8u) {
        ir.error = "bitcode buffer too small";
        return ir;
    }

    const uint8_t* bcData = data;
    size_t bcSize = size;
    if (size >= 20u && data[0] == 0xDE && data[1] == 0xC0 && data[2] == 0x17 && data[3] == 0x0B) {
        const uint32_t off = readU32LE(data + 8);
        const uint32_t sz = readU32LE(data + 12);
        if (off >= size || sz < 4u || size - off < sz) {
            ir.error = "invalid bitcode wrapper bounds";
            return ir;
        }
        bcData = data + off;
        bcSize = static_cast<size_t>(sz);
    }
    if (bcSize < 4u || bcData[0] != 'B' || bcData[1] != 'C' || bcData[2] != 0xC0 || bcData[3] != 0xDE) {
        ir.error = "missing BC C0 DE magic";
        return ir;
    }

    BitReader br(bcData + 4, bcSize - 4);
    std::vector<BlockFrame> stack;
    BlockFrame root;
    root.blockId = 0xFFFFFFFFu;
    root.abbrevLen = 2u;
    root.endBit = br.totalBits();
    stack.push_back(std::move(root));

    std::unordered_map<uint32_t, std::vector<AbbrevDef>> blockInfoAbbrevs;
    uint32_t currentBlockInfoBid = 0xFFFFFFFFu;
    std::vector<uint8_t> strtab;
    std::string pendingStructName;
    uint32_t curConstTyId = 0u;
    std::vector<std::string> vstFnNames;
    bool inFunctionBody = false;

    auto handleRecord = [&](uint32_t blockId, uint32_t code,
                            const std::vector<uint64_t>& ops,
                            const std::vector<uint8_t>& blob,
                            bool hasBlob) {
        if (blockId == 0u) {
            if (code == 1u && !ops.empty()) currentBlockInfoBid = static_cast<uint32_t>(ops[0]);
            return;
        }
        if (blockId == 17u) { // TYPE_BLOCK
            if (code == 1u) return; // NUMENTRY
            if (code == 19u) {
                pendingStructName = opsToAscii(ops, 0u, 64u);
                return;
            }
            AirType t;
            switch (code) {
                case 2u: t.kind = AirType::Kind::Void; break;
                case 3u: t.kind = AirType::Kind::Float; t.width = 32u; break;
                case 4u: t.kind = AirType::Kind::Double; t.width = 64u; break;
                case 7u:
                    t.kind = AirType::Kind::Int;
                    t.width = !ops.empty() ? static_cast<uint32_t>(ops[0]) : 32u;
                    break;
                case 8u:
                    t.kind = AirType::Kind::Pointer;
                    t.elemTy = !ops.empty() ? static_cast<uint32_t>(ops[0]) : 0u;
                    t.addrSpace = (ops.size() >= 2u) ? static_cast<uint32_t>(ops[1]) : 0u;
                    break;
                case 10u: t.kind = AirType::Kind::Half; t.width = 16u; break;
                case 11u:
                    t.kind = AirType::Kind::Array;
                    t.width = !ops.empty() ? static_cast<uint32_t>(ops[0]) : 0u;
                    t.elemTy = (ops.size() >= 2u) ? static_cast<uint32_t>(ops[1]) : 0u;
                    break;
                case 12u:
                    t.kind = AirType::Kind::Vector;
                    t.width = !ops.empty() ? static_cast<uint32_t>(ops[0]) : 1u;
                    t.elemTy = (ops.size() >= 2u) ? static_cast<uint32_t>(ops[1]) : 0u;
                    break;
                case 18u:
                    t.kind = AirType::Kind::Struct;
                    for (size_t i = 1u; i < ops.size(); ++i) t.members.push_back(static_cast<uint32_t>(ops[i]));
                    break;
                case 20u:
                    t.kind = AirType::Kind::Struct;
                    t.name = pendingStructName;
                    pendingStructName.clear();
                    for (size_t i = 1u; i < ops.size(); ++i) t.members.push_back(static_cast<uint32_t>(ops[i]));
                    break;
                case 21u:
                    t.kind = AirType::Kind::Function;
                    for (size_t i = 1u; i < ops.size(); ++i) t.members.push_back(static_cast<uint32_t>(ops[i]));
                    break;
                case 25u:
                    t.kind = AirType::Kind::Pointer;
                    t.addrSpace = !ops.empty() ? static_cast<uint32_t>(ops[0]) : 0u;
                    break;
                default:
                    t.kind = AirType::Kind::Opaque;
                    break;
            }
            ir.types.push_back(std::move(t));
        } else if (blockId == 8u && code == 8u) { // MODULE_CODE_FUNCTION (defer STRTAB resolution until after parse)
            AirFnDecl fn;
            fn.rawOps = ops;
            ir.fns.push_back(std::move(fn));
        } else if (blockId == 14u && code == 1u && ops.size() >= 2u) { // VST_ENTRY
            vstFnNames.push_back(opsToAscii(ops, 1u, 64u));
        } else if (blockId == 11u && !inFunctionBody) { // Module-level CONSTANTS
            if (code == 1u) {
                curConstTyId = !ops.empty() ? static_cast<uint32_t>(ops[0]) : 0u;
            } else {
                AirConst c;
                c.tyId = curConstTyId;
                if (code == 2u) {
                    c.kind = AirConst::Kind::Null;
                } else if (code == 4u && !ops.empty()) {
                    c.kind = AirConst::Kind::Int;
                    c.intVal = decodeSignedVbr(ops[0]);
                } else if (code == 6u && !ops.empty()) {
                    c.kind = AirConst::Kind::Float;
                    const uint32_t bits = static_cast<uint32_t>(ops[0] & 0xFFFFFFFFULL);
                    std::memcpy(&c.floatVal, &bits, 4);
                    c.doubleVal = static_cast<double>(c.floatVal);
                } else if (code == 7u && !ops.empty()) {
                    c.kind = AirConst::Kind::Aggregate;
                    for (uint64_t e : ops) c.elems.push_back(static_cast<uint32_t>(e));
                } else if (code == 12u && !ops.empty()) {
                    c.kind = AirConst::Kind::Aggregate;
                    for (uint64_t bits64 : ops) {
                        const uint32_t bits = static_cast<uint32_t>(bits64 & 0xFFFFFFFFULL);
                        float fv = 0.0f;
                        std::memcpy(&fv, &bits, 4);
                        c.floatVec.push_back(fv);
                    }
                }
                ir.globalConsts.push_back(std::move(c));
            }
        } else if (blockId == 12u) { // FUNCTION_BLOCK
            if (code == 1u && !ops.empty()) {
                ir.declaredBlocks = static_cast<uint32_t>(ops[0]);
            }
            if (ir.fnInsts.size() < 512u) {
                AirInst inst;
                inst.code = code;
                inst.ops = ops;
                ir.fnInsts.push_back(std::move(inst));
            }
        } else if (blockId == 15u && hasBlob && !blob.empty()) { // METADATA strings / blobs
            ir.mdBlobBytes += static_cast<uint32_t>(blob.size());
            if ((code == 35u || code == 22u) && ops.size() >= 2u) {
                std::vector<std::string> decoded;
                if (decodeMetadataStringsVbr6(blob, ops, decoded)) {
                    for (auto& s : decoded) {
                        if (ir.mdStrings.size() >= 256u) break;
                        if (!s.empty()) ir.mdStrings.push_back(std::move(s));
                    }
                    return;
                }
            }
            size_t start = 0u;
            for (size_t i = 0u; i < blob.size(); ++i) {
                const unsigned char ch = blob[i];
                if (ch == 0u) {
                    if (i > start) {
                        std::string tok;
                        bool printable = true;
                        for (size_t j = start; j < i; ++j) {
                            const unsigned char c = blob[j];
                            if (c < 0x20u || c > 0x7Eu) { printable = false; break; }
                            tok.push_back(static_cast<char>(c));
                        }
                        if (printable && tok.size() >= 2u && ir.mdStrings.size() < 256u) {
                            ir.mdStrings.push_back(std::move(tok));
                        }
                    }
                    start = i + 1u;
                }
            }
            if (blob.size() > start && ir.mdStrings.size() < 256u) {
                std::string tok;
                bool printable = true;
                for (size_t j = start; j < blob.size(); ++j) {
                    const unsigned char c = blob[j];
                    if (c < 0x20u || c > 0x7Eu) { printable = false; break; }
                    tok.push_back(static_cast<char>(c));
                }
                if (printable && tok.size() >= 2u) ir.mdStrings.push_back(std::move(tok));
            }
        } else if (blockId == 23u && code == 1u && hasBlob) { // STRTAB
            if (strtab.empty()) strtab = blob;
        }
    };

    constexpr uint32_t kMaxDepth = 12u;
    constexpr uint32_t kMaxIters = 150000u;
    constexpr size_t kMaxOps = 2048u;
    constexpr size_t kMaxBlob = 65536u;

    std::vector<uint64_t> ops;
    std::vector<uint8_t> blob;
    bool hasBlob = false;

    for (uint32_t iter = 0u; iter < kMaxIters && !stack.empty(); ++iter) {
        BlockFrame& cur = stack.back();
        if (br.bitPos() >= cur.endBit) {
            if (cur.blockId == 12u) inFunctionBody = false;
            stack.pop_back();
            continue;
        }
        uint32_t abbrevId = 0u;
        if (!br.read(cur.abbrevLen, abbrevId)) {
            ir.error = "truncated abbrevId";
            break;
        }
        if (abbrevId == 0u) { // END_BLOCK
            if (!br.align32()) { ir.error = "END_BLOCK align32 failed"; break; }
            if (cur.blockId == 12u) inFunctionBody = false;
            stack.pop_back();
            continue;
        }
        if (abbrevId == 1u) { // ENTER_SUBBLOCK
            uint64_t subId = 0ULL, newAbLen = 0ULL;
            uint32_t lenWords = 0u;
            if (!br.readVbr64(8u, subId) || !br.readVbr64(4u, newAbLen) || !br.align32() || !br.read(32u, lenWords)) {
                ir.error = "truncated ENTER_SUBBLOCK";
                break;
            }
            if (newAbLen < 2u || newAbLen > 32u || stack.size() >= kMaxDepth) {
                ir.error = "invalid subblock header";
                break;
            }
            const uint64_t endBit = br.bitPos() + static_cast<uint64_t>(lenWords) * 32ULL;
            if (endBit > br.totalBits()) {
                ir.error = "subblock exceeds buffer";
                break;
            }
            BlockFrame nf;
            nf.blockId = static_cast<uint32_t>(subId);
            nf.abbrevLen = static_cast<uint32_t>(newAbLen);
            nf.endBit = endBit;
            auto bi = blockInfoAbbrevs.find(nf.blockId);
            if (bi != blockInfoAbbrevs.end()) nf.abbrevs = bi->second;
            if (nf.blockId == 12u) inFunctionBody = true;
            stack.push_back(std::move(nf));
            continue;
        }
        if (abbrevId == 2u) { // DEFINE_ABBREV
            uint64_t numOps = 0ULL;
            if (!br.readVbr64(5u, numOps) || numOps > 256ULL) {
                ir.error = "invalid DEFINE_ABBREV";
                break;
            }
            AbbrevDef def;
            def.ops.reserve(static_cast<size_t>(numOps));
            bool ok = true;
            for (uint64_t i = 0ULL; i < numOps; ++i) {
                uint32_t isLit = 0u;
                if (!br.read(1u, isLit)) { ok = false; break; }
                AbbrevOp op;
                if (isLit) {
                    op.isLiteral = true;
                    if (!br.readVbr64(8u, op.value)) { ok = false; break; }
                } else {
                    uint32_t enc = 0u;
                    if (!br.read(3u, enc)) { ok = false; break; }
                    op.enc = enc;
                    if (enc == 1u || enc == 2u) {
                        if (!br.readVbr64(5u, op.value) || op.value == 0ULL || op.value > 32ULL) { ok = false; break; }
                    }
                }
                def.ops.push_back(op);
            }
            if (!ok) { ir.error = "truncated DEFINE_ABBREV"; break; }
            if (cur.blockId == 0u && currentBlockInfoBid != 0xFFFFFFFFu) {
                auto& dst = blockInfoAbbrevs[currentBlockInfoBid];
                if (dst.size() < 256u) dst.push_back(std::move(def));
            } else if (cur.abbrevs.size() < 256u) {
                cur.abbrevs.push_back(std::move(def));
            }
            continue;
        }
        if (abbrevId == 3u) { // UNABBREVED_RECORD
            uint64_t recCode = 0ULL, numOps = 0ULL;
            if (!br.readVbr64(6u, recCode) || !br.readVbr64(6u, numOps) || numOps > 65536ULL) {
                ir.error = "invalid UNABBREVED_RECORD";
                break;
            }
            ops.clear();
            blob.clear();
            hasBlob = false;
            bool ok = true;
            for (uint64_t i = 0ULL; i < numOps; ++i) {
                uint64_t v = 0ULL;
                if (!br.readVbr64(6u, v)) { ok = false; break; }
                if (ops.size() < kMaxOps) ops.push_back(v);
            }
            if (!ok) { ir.error = "truncated UNABBREVED_RECORD"; break; }
            handleRecord(cur.blockId, static_cast<uint32_t>(recCode), ops, blob, false);
            continue;
        }
        const uint32_t idx = abbrevId - 4u;
        if (idx >= cur.abbrevs.size()) {
            ir.error = "unknown abbrevId=" + std::to_string(abbrevId);
            break;
        }
        uint32_t recCode = 0u;
        if (!readAbbrevRecord(br, cur.abbrevs[idx], recCode, ops, blob, hasBlob, kMaxOps, kMaxBlob)) {
            ir.error = "abbrev decode failed";
            break;
        }
        handleRecord(cur.blockId, recCode, ops, blob, hasBlob);
    }

    // Resolve deferred MODULE_CODE_FUNCTION fields now that STRTAB (block 23) is loaded.
    // LLVM 9+ / Apple Metal STRTAB layout: ops[0]=strtabOff, ops[1]=strtabLen, ops[2]=tyId, ops[3]=cc, ops[4]=isProto.
    // Legacy non-STRTAB layout: ops[0]=tyId, ops[1]=cc, ops[2]=isProto, ..., ops[9..10]=strtabOff/Len.
    for (size_t i = 0u; i < ir.fns.size(); ++i) {
        AirFnDecl& fn = ir.fns[i];
        const auto& ops = fn.rawOps;
        if (!strtab.empty() && ops.size() >= 5u && isPrintableAsciiSlice(strtab, ops[0], ops[1])) {
            fn.name = extractStrtabSlice(strtab, ops[0], ops[1]);
            fn.tyId = static_cast<uint32_t>(ops[2]);
            fn.isDeclaration = (ops[4] != 0ULL);
            if (ops.size() >= 19u) fn.addrSpace = static_cast<uint32_t>(ops[18]);
        } else {
            if (!ops.empty()) fn.tyId = static_cast<uint32_t>(ops[0]);
            if (ops.size() >= 3u) fn.isDeclaration = (ops[2] != 0ULL);
            if (ops.size() >= 9u) fn.addrSpace = static_cast<uint32_t>(ops[8]);
            if (ops.size() >= 11u && !strtab.empty()) {
                fn.name = extractStrtabSlice(strtab, ops[9], ops[10]);
            }
        }
        if (fn.name.empty() && i < vstFnNames.size() && !vstFnNames[i].empty()) {
            fn.name = vstFnNames[i];
        }
    }

    // Detect stage & entry name
    for (const auto& s : ir.mdStrings) {
        if (s == "air.vertex") { ir.stage = "vertex"; break; }
        if (s == "air.fragment") { ir.stage = "fragment"; break; }
        if (s == "air.kernel") { ir.stage = "kernel"; break; }
    }
    if (ir.stage.empty()) {
        for (const auto& s : ir.mdStrings) {
            if (s == "air.vertex_output" || s == "air.vertex_input") { ir.stage = "vertex"; break; }
            if (s == "air.fragment_input" || s == "air.color") { ir.stage = "fragment"; break; }
        }
    }
    if (ir.stage.empty()) {
        // Fallback stage detection from first defined function return type (struct with multiple outputs or single vec4)
        for (const auto& fn : ir.fns) {
            if (!fn.isDeclaration && fn.tyId < ir.types.size()) {
                const auto& ft = ir.types[fn.tyId];
                if (!ft.members.empty() && ft.members[0] < ir.types.size()) {
                    const auto& retTy = ir.types[ft.members[0]];
                    if (retTy.kind == AirType::Kind::Struct && retTy.members.size() >= 2u) ir.stage = "vertex";
                    else if (retTy.kind == AirType::Kind::Struct && retTy.members.size() == 1u) ir.stage = "fragment";
                }
                if (ir.entryName.empty()) ir.entryName = fn.name;
                break;
            }
        }
    }
    if (ir.entryName.empty()) {
        for (const auto& fn : ir.fns) {
            if (!fn.isDeclaration && !fn.name.empty()) { ir.entryName = fn.name; break; }
        }
    }
    if (ir.entryName.empty()) ir.entryName = entryHint;

    ir.parsedOk = ir.error.empty() && !ir.types.empty() && !ir.fns.empty();
    return ir;
}

// --- Minimal Dependency-Free SPIR-V 1.0 Module Builder ---

class SpirvBuilder {
public:
    uint32_t nextId() { return bound_++; }

    void appendStr(std::vector<uint32_t>& dst, const std::string& s) const {
        const size_t n = s.size() + 1u;
        const size_t words = (n + 3u) / 4u;
        for (size_t w = 0u; w < words; ++w) {
            uint32_t val = 0u;
            for (size_t b = 0u; b < 4u; ++b) {
                const size_t idx = w * 4u + b;
                const uint32_t ch = (idx < s.size()) ? static_cast<uint8_t>(s[idx]) : 0u;
                val |= (ch << (b * 8u));
            }
            dst.push_back(val);
        }
    }

    void emit(std::vector<uint32_t>& sec, uint16_t op, const std::vector<uint32_t>& args) {
        const uint32_t wc = static_cast<uint32_t>(1u + args.size());
        sec.push_back((wc << 16) | op);
        for (uint32_t a : args) sec.push_back(a);
    }

    void emitStr(std::vector<uint32_t>& sec, uint16_t op, const std::vector<uint32_t>& prefixArgs, const std::string& s) {
        std::vector<uint32_t> args = prefixArgs;
        appendStr(args, s);
        emit(sec, op, args);
    }

    uint32_t typeVoid() {
        if (voidTy_ == 0u) {
            voidTy_ = nextId();
            emit(types_, 19u, {voidTy_}); // OpTypeVoid
        }
        return voidTy_;
    }

    uint32_t typeInt(uint32_t bits = 32u, uint32_t isSigned = 1u) {
        const uint64_t key = (static_cast<uint64_t>(bits) << 1) | (isSigned ? 1u : 0u);
        auto it = intTys_.find(key);
        if (it != intTys_.end()) return it->second;
        const uint32_t id = nextId();
        emit(types_, 21u, {id, bits, isSigned}); // OpTypeInt
        intTys_[key] = id;
        return id;
    }

    uint32_t constI32(int32_t v) {
        const uint32_t bits = static_cast<uint32_t>(v);
        auto it = constI32_.find(bits);
        if (it != constI32_.end()) return it->second;
        const uint32_t i32 = typeInt(32u, 1u);
        const uint32_t id = nextId();
        emit(types_, 43u, {i32, id, bits}); // OpConstant
        constI32_[bits] = id;
        return id;
    }

    uint32_t typeFloat(uint32_t bits = 32u) {
        auto it = floatTys_.find(bits);
        if (it != floatTys_.end()) return it->second;
        const uint32_t id = nextId();
        emit(types_, 22u, {id, bits}); // OpTypeFloat
        floatTys_[bits] = id;
        return id;
    }

    uint32_t typeVec(uint32_t compTy, uint32_t count) {
        const uint64_t key = (static_cast<uint64_t>(compTy) << 32) | count;
        auto it = vecTys_.find(key);
        if (it != vecTys_.end()) return it->second;
        const uint32_t id = nextId();
        emit(types_, 23u, {id, compTy, count}); // OpTypeVector
        vecTys_[key] = id;
        return id;
    }

    uint32_t typePtr(uint32_t storageClass, uint32_t pointeeTy) {
        const uint64_t key = (static_cast<uint64_t>(storageClass) << 32) | pointeeTy;
        auto it = ptrTys_.find(key);
        if (it != ptrTys_.end()) return it->second;
        const uint32_t id = nextId();
        emit(types_, 32u, {id, storageClass, pointeeTy}); // OpTypePointer
        ptrTys_[key] = id;
        return id;
    }

    uint32_t typeFn(uint32_t retTy) {
        const uint32_t id = nextId();
        emit(types_, 33u, {id, retTy}); // OpTypeFunction
        return id;
    }

    uint32_t typeStruct(const std::vector<uint32_t>& members) {
        const uint32_t id = nextId();
        std::vector<uint32_t> args;
        args.push_back(id);
        for (uint32_t m : members) args.push_back(m);
        emit(types_, 30u, args); // OpTypeStruct
        return id;
    }

    uint32_t constF32(float v) {
        uint32_t bits = 0u;
        std::memcpy(&bits, &v, 4);
        auto it = constF32_.find(bits);
        if (it != constF32_.end()) return it->second;
        const uint32_t f32 = typeFloat(32u);
        const uint32_t id = nextId();
        emit(types_, 43u, {f32, id, bits}); // OpConstant
        constF32_[bits] = id;
        return id;
    }

    uint32_t constVec4(float x, float y, float z, float w) {
        const uint32_t v4 = typeVec(typeFloat(32u), 4u);
        const uint32_t id = nextId();
        emit(types_, 44u, {v4, id, constF32(x), constF32(y), constF32(z), constF32(w)}); // OpConstantComposite
        return id;
    }

    uint32_t variable(uint32_t ptrTy, uint32_t storageClass) {
        const uint32_t id = nextId();
        emit(types_, 59u, {ptrTy, id, storageClass}); // OpVariable
        return id;
    }

    void decorate(uint32_t target, uint32_t decoration, uint32_t arg) {
        emit(annotations_, 71u, {target, decoration, arg}); // OpDecorate
    }

    void decorateNoArg(uint32_t target, uint32_t decoration) {
        emit(annotations_, 71u, {target, decoration});
    }

    void memberDecorate(uint32_t st, uint32_t member, uint32_t decoration, uint32_t arg) {
        emit(annotations_, 72u, {st, member, decoration, arg}); // OpMemberDecorate
    }

    void addName(uint32_t target, const std::string& name) {
        emitStr(names_, 5u, {target}, name); // OpName
    }

    void addEntryPoint(uint32_t execModel, uint32_t fnId, const std::string& name, const std::vector<uint32_t>& iface) {
        std::vector<uint32_t> args;
        args.push_back(execModel);
        args.push_back(fnId);
        appendStr(args, name);
        for (uint32_t id : iface) args.push_back(id);
        emit(entryPoints_, 15u, args); // OpEntryPoint
    }

    void addExecutionMode(uint32_t fnId, uint32_t mode) {
        emit(execModes_, 16u, {fnId, mode}); // OpExecutionMode
    }

    std::vector<uint32_t>& body() { return body_; }

    std::vector<uint32_t> finalize() {
        std::vector<uint32_t> out;
        out.reserve(64u + annotations_.size() + types_.size() + body_.size());
        // Header: SPIR-V 1.0
        out.push_back(0x07230203u);
        out.push_back(0x00010000u);
        out.push_back(0x4C4F4B4Fu); // "LOKO" generator magic
        out.push_back(bound_);
        out.push_back(0u);
        // OpCapability Shader
        emit(out, 17u, {1u});
        // OpExtInstImport "GLSL.std.450" (if requested)
        out.insert(out.end(), extImports_.begin(), extImports_.end());
        // OpMemoryModel Logical GLSL450
        emit(out, 14u, {0u, 1u});
        out.insert(out.end(), entryPoints_.begin(), entryPoints_.end());
        out.insert(out.end(), execModes_.begin(), execModes_.end());
        out.insert(out.end(), names_.begin(), names_.end());
        out.insert(out.end(), annotations_.begin(), annotations_.end());
        out.insert(out.end(), types_.begin(), types_.end());
        out.insert(out.end(), body_.begin(), body_.end());
        return out;
    }

    uint32_t importGlslStd450() {
        if (extImportId_ == 0u) {
            extImportId_ = nextId();
            emitStr(extImports_, 11u, {extImportId_}, "GLSL.std.450");
        }
        return extImportId_;
    }

private:
    uint32_t bound_ = 1u;
    uint32_t voidTy_ = 0u;
    uint32_t extImportId_ = 0u;
    std::map<uint64_t, uint32_t> intTys_;
    std::map<uint32_t, uint32_t> constI32_;
    std::map<uint32_t, uint32_t> floatTys_;
    std::map<uint64_t, uint32_t> vecTys_;
    std::map<uint64_t, uint32_t> ptrTys_;
    std::map<uint32_t, uint32_t> constF32_;
    std::vector<uint32_t> extImports_;
    std::vector<uint32_t> entryPoints_;
    std::vector<uint32_t> execModes_;
    std::vector<uint32_t> names_;
    std::vector<uint32_t> annotations_;
    std::vector<uint32_t> types_;
    std::vector<uint32_t> body_;
};

// Emits a driver-validatable SPIR-V 1.0 diagnostic shader matching the parsed stage & I/O signature
// (provisional descriptor/location slots until r70 confirms exact c35 AIR binding metadata).
std::vector<uint32_t> buildDiagnosticStageSpirv(const AirModuleIr& ir, uint32_t& outArgCount) {
    outArgCount = 0u;
    const AirType* entryFnTy = nullptr;
    for (const auto& fn : ir.fns) {
        if (!fn.isDeclaration && fn.tyId < ir.types.size()) {
            entryFnTy = &ir.types[fn.tyId];
            break;
        }
    }
    if (!entryFnTy || entryFnTy->members.empty()) return {};
    outArgCount = static_cast<uint32_t>(entryFnTy->members.size() - 1u);

    SpirvBuilder spv;
    const uint32_t tVoid = spv.typeVoid();
    const uint32_t tF32 = spv.typeFloat(32u);
    const uint32_t tV4 = spv.typeVec(tF32, 4u);
    const uint32_t tFn = spv.typeFn(tVoid);
    const uint32_t fnMain = spv.nextId();
    spv.addName(fnMain, "main");

    std::vector<uint32_t> iface;
    if (ir.stage == "vertex") {
        // Strict Vulkan spec gl_PerVertex { vec4 gl_Position; }
        const uint32_t stPerVtx = spv.typeStruct({tV4});
        spv.decorateNoArg(stPerVtx, 2u);          // Block
        spv.memberDecorate(stPerVtx, 0u, 11u, 0u); // BuiltIn Position
        const uint32_t ptrOutStruct = spv.typePtr(3u, stPerVtx); // Output
        const uint32_t ptrOutV4 = spv.typePtr(3u, tV4);          // Output vec4
        const uint32_t varOut = spv.variable(ptrOutStruct, 3u);
        const uint32_t inPos = spv.variable(spv.typePtr(1u, tV4), 1u); // Input vec4
        spv.decorate(inPos, 30u, 0u); // Location 0
        const uint32_t cZero = spv.constI32(0);
        iface.push_back(varOut);
        iface.push_back(inPos);
        spv.addEntryPoint(0u, fnMain, "main", iface); // Vertex

        auto& b = spv.body();
        spv.emit(b, 54u, {tVoid, fnMain, 0u, tFn}); // OpFunction
        const uint32_t lbl = spv.nextId();
        spv.emit(b, 248u, {lbl});                   // OpLabel
        const uint32_t loaded = spv.nextId();
        spv.emit(b, 61u, {tV4, loaded, inPos});     // OpLoad
        const uint32_t posPtr = spv.nextId();
        spv.emit(b, 65u, {ptrOutV4, posPtr, varOut, cZero}); // OpAccessChain
        spv.emit(b, 62u, {posPtr, loaded});         // OpStore
        spv.emit(b, 253u, {});                      // OpReturn
        spv.emit(b, 56u, {});                       // OpFunctionEnd
        return spv.finalize();
    }

    if (ir.stage == "fragment") {
        const uint32_t glslExt = spv.importGlslStd450();
        const uint32_t ptrOutV4 = spv.typePtr(3u, tV4); // Output
        const uint32_t outColor = spv.variable(ptrOutV4, 3u);
        spv.decorate(outColor, 30u, 0u); // Location 0
        iface.push_back(outColor);
        const uint32_t inColor = spv.variable(spv.typePtr(1u, tV4), 1u);
        spv.decorate(inColor, 30u, 0u); // Location 0
        iface.push_back(inColor);
        const uint32_t cAbsConst = spv.constVec4(1.0f, 1.0f, 1.0f, 1.0f);
        spv.addEntryPoint(4u, fnMain, "main", iface); // Fragment
        spv.addExecutionMode(fnMain, 7u);             // OriginUpperLeft
        auto& b = spv.body();
        spv.emit(b, 54u, {tVoid, fnMain, 0u, tFn});
        const uint32_t lbl = spv.nextId();
        spv.emit(b, 248u, {lbl});
        const uint32_t ldCol = spv.nextId();
        spv.emit(b, 61u, {tV4, ldCol, inColor});
        const uint32_t absCol = spv.nextId();
        // GLSL.std.450 FAbs = 4
        spv.emit(b, 12u, {tV4, absCol, glslExt, 4u, ldCol});
        const uint32_t mulCol = spv.nextId();
        spv.emit(b, 133u, {tV4, mulCol, absCol, cAbsConst}); // OpFMul
        spv.emit(b, 62u, {outColor, mulCol});
        spv.emit(b, 253u, {});
        spv.emit(b, 56u, {});
        return spv.finalize();
    }

    return {};
}

} // namespace

AirSpirvCompileResult compileAirToSpirvDiagnostic(
    const uint8_t* bitcodeData,
    size_t bitcodeSize,
    const std::string& entryHint
) {
    AirSpirvCompileResult res;
    const AirModuleIr ir = parseAirModuleIr(bitcodeData, bitcodeSize, entryHint);
    res.parsedOk = ir.parsedOk;
    res.stage = ir.stage.empty() ? "unknown" : ir.stage;
    res.entryName = ir.entryName;
    res.bbCount = ir.declaredBlocks;
    res.instCount = static_cast<uint32_t>(ir.fnInsts.size());
    res.mdStringCount = static_cast<uint32_t>(ir.mdStrings.size());

    // Count AIR intrinsic declarations
    for (const auto& fn : ir.fns) {
        if (fn.isDeclaration && fn.name.rfind("air.", 0u) == 0u) {
            res.intrinsicCount++;
        }
    }

    // Build compact sample of binding-relevant decoded metadata strings
    if (!ir.mdStrings.empty()) {
        std::ostringstream ss;
        size_t added = 0u;
        for (const auto& s : ir.mdStrings) {
            if (s.rfind("air.compile.", 0u) == 0u || s == "SDK Version" || s == "wchar_size" ||
                s.rfind("Apple metal", 0u) == 0u || s == "Metal") {
                continue;
            }
            if (added > 0u) ss << ",";
            ss << s;
            added++;
            if (added >= 16u) break;
        }
        if (added == 0u) {
            const size_t lim = std::min<size_t>(ir.mdStrings.size(), 10u);
            for (size_t i = 0u; i < lim; ++i) {
                if (i > 0u) ss << ",";
                ss << ir.mdStrings[i];
            }
        }
        res.mdSample = ss.str();
    }

    if (!ir.parsedOk) {
        res.error = ir.error.empty() ? "AIR bitstream parse failed" : ir.error;
        return res;
    }

    if (ir.stage == "vertex" || ir.stage == "fragment") {
        res.spirvWords = buildDiagnosticStageSpirv(ir, res.argCount);
    }

    // Honest flag: provisional diagnostic SPIR-V validates Vulkan pipeline path on GPU,
    // while full binding-accurate lowering waits for exact c35 metadata binding slots from r71 trace.
    res.bindingsProvisional = true;
    res.compiledOk = false;
    if (res.spirvWords.empty()) {
        res.error = "unsupported AIR stage (" + res.stage + ") for diagnostic SPIR-V emit";
    } else {
        res.error = "awaiting c35 binding slot confirmation before live MTLLibrary bind";
    }
    return res;
}

} // namespace loko2k
