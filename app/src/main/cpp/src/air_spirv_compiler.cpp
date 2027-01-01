#include "loko2k_subsystems.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <map>
#include <set>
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

struct MdEntry {
    enum class Kind { String, Value, Node, Other };
    Kind kind = Kind::Other;
    std::string str;
    uint32_t tyId = 0u;
    uint32_t valId = 0u;
    std::vector<uint64_t> ops;
};

struct AirBindingInfo {
    std::string kind;     // pos, vout, rt, vin, fin, buf, tex, samp
    std::string name;
    std::string typeName;
    int32_t argIdx = -1;
    int32_t loc = -1;
    uint32_t vecWidth = 4u;
    uint32_t vkBinding = 0u;
    bool hasLoc = false;
};

struct AirModuleIr {
    bool parsedOk = false;
    std::string error;
    std::vector<AirType> types;
    std::vector<AirFnDecl> fns;
    std::vector<AirConst> globalConsts;
    std::vector<AirConst> fnConsts;
    uint32_t globalVarCount = 0u;
    uint32_t entryArgCount = 0u;
    std::vector<AirInst> fnInsts;
    std::vector<std::string> mdStrings;
    std::vector<MdEntry> mdTable;
    std::unordered_map<std::string, std::vector<uint64_t>> namedMds;
    std::vector<AirBindingInfo> bindings;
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
    uint32_t curFnConstTyId = 0u;
    std::vector<std::string> vstFnNames;
    std::string pendingNamedMd;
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
        } else if (blockId == 8u && code == 7u) { // MODULE_CODE_GLOBALVAR
            ir.globalVarCount++;
        } else if (blockId == 8u && code == 8u) { // MODULE_CODE_FUNCTION (defer STRTAB resolution until after parse)
            AirFnDecl fn;
            fn.rawOps = ops;
            ir.fns.push_back(std::move(fn));
        } else if (blockId == 14u && code == 1u && ops.size() >= 2u) { // VST_ENTRY
            vstFnNames.push_back(opsToAscii(ops, 1u, 64u));
        } else if (blockId == 11u) { // Module-level or function-local CONSTANTS_BLOCK
            uint32_t& tySlot = inFunctionBody ? curFnConstTyId : curConstTyId;
            std::vector<AirConst>& dst = inFunctionBody ? ir.fnConsts : ir.globalConsts;
            if (code == 1u) {
                tySlot = !ops.empty() ? static_cast<uint32_t>(ops[0]) : 0u;
            } else {
                AirConst c;
                c.tyId = tySlot;
                if (code == 2u || code == 3u) { // NULL / UNDEF
                    c.kind = AirConst::Kind::Null;
                } else if (code == 4u && !ops.empty()) { // INTEGER
                    c.kind = AirConst::Kind::Int;
                    c.intVal = decodeSignedVbr(ops[0]);
                } else if (code == 6u && !ops.empty()) { // FLOAT (16/32/64-bit)
                    c.kind = AirConst::Kind::Float;
                    const AirType::Kind tk = (c.tyId < ir.types.size()) ? ir.types[c.tyId].kind : AirType::Kind::Float;
                    if (tk == AirType::Kind::Double) {
                        const uint64_t bits = ops[0];
                        std::memcpy(&c.doubleVal, &bits, 8);
                        c.floatVal = static_cast<float>(c.doubleVal);
                    } else if (tk == AirType::Kind::Half) {
                        // IEEE-754 binary16 -> binary32
                        const uint16_t h = static_cast<uint16_t>(ops[0] & 0xFFFFu);
                        const uint32_t s = static_cast<uint32_t>(h >> 15) << 31;
                        const uint32_t e = (h >> 10) & 0x1Fu;
                        const uint32_t m = h & 0x3FFu;
                        uint32_t fBits = 0u;
                        if (e == 0u) {
                            fBits = s;
                        } else if (e == 31u) {
                            fBits = s | 0x7F800000u | (m << 13);
                        } else {
                            fBits = s | ((e + 112u) << 23) | (m << 13);
                        }
                        std::memcpy(&c.floatVal, &fBits, 4);
                        c.doubleVal = static_cast<double>(c.floatVal);
                    } else {
                        const uint32_t bits = static_cast<uint32_t>(ops[0] & 0xFFFFFFFFULL);
                        std::memcpy(&c.floatVal, &bits, 4);
                        c.doubleVal = static_cast<double>(c.floatVal);
                    }
                } else if (code == 7u && !ops.empty()) { // AGGREGATE
                    c.kind = AirConst::Kind::Aggregate;
                    for (uint64_t e : ops) c.elems.push_back(static_cast<uint32_t>(e));
                } else if (code == 12u && !ops.empty()) { // DATA
                    c.kind = AirConst::Kind::Aggregate;
                    for (uint64_t bits64 : ops) {
                        const uint32_t bits = static_cast<uint32_t>(bits64 & 0xFFFFFFFFULL);
                        float fv = 0.0f;
                        std::memcpy(&fv, &bits, 4);
                        c.floatVec.push_back(fv);
                    }
                }
                dst.push_back(std::move(c));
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
        } else if (blockId == 15u) { // Unified METADATA_BLOCK table (LLVM 9+ / Apple Metal)
            if (code == 4u) { // METADATA_NAME (does not allocate mdTable slot)
                pendingNamedMd = opsToAscii(ops, 0u, 128u);
                return;
            }
            if (code == 10u) { // METADATA_NAMED_NODE (indices directly into mdTable, no -1)
                if (!pendingNamedMd.empty()) {
                    ir.namedMds[pendingNamedMd] = ops;
                    pendingNamedMd.clear();
                }
                return;
            }
            if (code == 38u || code == 39u || code == 6u || code == 11u || code == 14u) {
                // INDEX_OFFSET, INDEX, KIND, ATTACHMENT, GLOBAL_DECL_ATTACHMENT do not allocate slots
                return;
            }
            if (hasBlob && !blob.empty()) {
                ir.mdBlobBytes += static_cast<uint32_t>(blob.size());
                if ((code == 35u || code == 22u) && ops.size() >= 2u) {
                    std::vector<std::string> decoded;
                    if (decodeMetadataStringsVbr6(blob, ops, decoded)) {
                        for (auto& s : decoded) {
                            if (ir.mdTable.size() < 8192u) {
                                MdEntry me;
                                me.kind = MdEntry::Kind::String;
                                me.str = s;
                                ir.mdTable.push_back(std::move(me));
                            }
                            if (!s.empty() && ir.mdStrings.size() < 256u) {
                                ir.mdStrings.push_back(std::move(s));
                            }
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
                return;
            }
            if (ir.mdTable.size() >= 8192u) return;
            if (code == 1u) { // METADATA_STRING_OLD
                MdEntry me;
                me.kind = MdEntry::Kind::String;
                me.str = opsToAscii(ops, 0u, 256u);
                if (!me.str.empty() && ir.mdStrings.size() < 256u) ir.mdStrings.push_back(me.str);
                ir.mdTable.push_back(std::move(me));
            } else if (code == 2u) { // METADATA_VALUE [tyId, valId]
                MdEntry me;
                me.kind = MdEntry::Kind::Value;
                if (ops.size() >= 2u) {
                    me.tyId = static_cast<uint32_t>(ops[0]);
                    me.valId = static_cast<uint32_t>(ops[1]);
                }
                ir.mdTable.push_back(std::move(me));
            } else if (code == 3u || code == 5u) { // METADATA_NODE / METADATA_DISTINCT_NODE
                MdEntry me;
                me.kind = MdEntry::Kind::Node;
                me.ops = ops;
                ir.mdTable.push_back(std::move(me));
            } else if (code == 7u || code == 12u) { // Slot-allocating placeholder records
                MdEntry me;
                me.kind = MdEntry::Kind::Other;
                ir.mdTable.push_back(std::move(me));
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

    // Detect stage & entry name from namedMds first (exact LLVM/Metal linkage)
    if (ir.namedMds.count("air.vertex")) ir.stage = "vertex";
    else if (ir.namedMds.count("air.fragment")) ir.stage = "fragment";
    else if (ir.namedMds.count("air.kernel")) ir.stage = "kernel";

    if (ir.stage.empty()) {
        for (const auto& s : ir.mdStrings) {
            if (s == "air.vertex") { ir.stage = "vertex"; break; }
            if (s == "air.fragment") { ir.stage = "fragment"; break; }
            if (s == "air.kernel") { ir.stage = "kernel"; break; }
        }
    }
    if (ir.stage.empty()) {
        for (const auto& s : ir.mdStrings) {
            if (s == "air.vertex_output" || s == "air.vertex_input") { ir.stage = "vertex"; break; }
            if (s == "air.fragment_input" || s == "air.color") { ir.stage = "fragment"; break; }
        }
    }
    if (ir.stage.empty()) {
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

    // Extract exact AIR bindings from unified mdTable + namedMds + globalConsts
    auto resolveMd = [&](uint64_t ref) -> const MdEntry* {
        if (ref == 0ULL) return nullptr;
        const size_t idx = static_cast<size_t>(ref - 1ULL);
        return (idx < ir.mdTable.size()) ? &ir.mdTable[idx] : nullptr;
    };
    auto resolveMdStr = [&](uint64_t ref, std::string& out) -> bool {
        const MdEntry* e = resolveMd(ref);
        if (!e || e->kind != MdEntry::Kind::String) return false;
        out = e->str;
        return true;
    };
    const size_t valBase = static_cast<size_t>(ir.globalVarCount) + ir.fns.size();
    auto resolveMdInt = [&](uint64_t ref, int32_t& out) -> bool {
        const MdEntry* e = resolveMd(ref);
        if (!e || e->kind != MdEntry::Kind::Value) return false;
        if (e->valId < valBase) return false;
        const size_t cstIdx = static_cast<size_t>(e->valId) - valBase;
        if (cstIdx >= ir.globalConsts.size()) return false;
        const AirConst& c = ir.globalConsts[cstIdx];
        if (c.kind == AirConst::Kind::Int) {
            out = static_cast<int32_t>(c.intVal);
            return true;
        }
        if (c.kind == AirConst::Kind::Null) {
            out = 0;
            return true;
        }
        return false;
    };
    auto vecWidthFromTypeName = [](const std::string& tn) -> uint32_t {
        if (tn.find("4") != std::string::npos) return 4u;
        if (tn.find("3") != std::string::npos) return 3u;
        if (tn.find("2") != std::string::npos) return 2u;
        return 1u;
    };
    auto parseBindingList = [&](const MdEntry* listNode, bool isOutput) {
        if (!listNode || listNode->kind != MdEntry::Kind::Node) return;
        for (uint64_t itemRef : listNode->ops) {
            const MdEntry* item = resolveMd(itemRef);
            if (!item || item->kind != MdEntry::Kind::Node || item->ops.empty()) continue;
            AirBindingInfo bi;
            size_t i = 0u;
            // Inputs commonly start with Value(argIdx)
            int32_t firstInt = -1;
            if (!isOutput && resolveMdInt(item->ops[0], firstInt)) {
                bi.argIdx = firstInt;
                i = 1u;
            }
            for (; i < item->ops.size(); ++i) {
                std::string tok;
                if (!resolveMdStr(item->ops[i], tok)) continue;
                if (tok == "air.position") {
                    bi.kind = "pos";
                } else if (tok == "air.vertex_output") {
                    bi.kind = "vout";
                } else if (tok == "air.render_target" || tok == "air.color") {
                    bi.kind = "rt";
                } else if (tok == "air.vertex_input") {
                    bi.kind = "vin";
                } else if (tok == "air.fragment_input") {
                    bi.kind = "fin";
                } else if (tok == "air.buffer") {
                    bi.kind = "buf";
                } else if (tok == "air.texture") {
                    bi.kind = "tex";
                } else if (tok == "air.sampler") {
                    bi.kind = "samp";
                } else if (tok == "air.location_index" || tok == "air.render_target_index" ||
                           tok == "air.buffer_index" || tok == "air.texture_index" ||
                           tok == "air.sampler_index") {
                    int32_t v = -1;
                    if (i + 1u < item->ops.size() && resolveMdInt(item->ops[i + 1u], v)) {
                        bi.loc = v;
                        bi.hasLoc = true;
                        i++;
                    }
                } else if (tok == "air.arg_index") {
                    int32_t v = -1;
                    if (i + 1u < item->ops.size() && resolveMdInt(item->ops[i + 1u], v)) {
                        bi.argIdx = v;
                        i++;
                    }
                } else if (tok == "air.arg_type_name") {
                    std::string tn;
                    if (i + 1u < item->ops.size() && resolveMdStr(item->ops[i + 1u], tn)) {
                        bi.typeName = std::move(tn);
                        i++;
                    }
                } else if (tok == "air.arg_name") {
                    std::string nm;
                    if (i + 1u < item->ops.size() && resolveMdStr(item->ops[i + 1u], nm)) {
                        bi.name = std::move(nm);
                        i++;
                    }
                }
            }
            if (!bi.kind.empty()) {
                bi.vecWidth = vecWidthFromTypeName(bi.typeName);
                if (bi.kind == "pos") {
                    bi.vecWidth = 4u;
                    if (!bi.hasLoc) { bi.loc = 0; bi.hasLoc = true; }
                } else if (bi.kind == "rt") {
                    bi.vecWidth = 4u;
                    if (!bi.hasLoc) { bi.loc = 0; bi.hasLoc = true; }
                }
                ir.bindings.push_back(std::move(bi));
            }
        }
    };

    const std::string stageKey = (ir.stage == "vertex") ? "air.vertex"
                               : (ir.stage == "fragment") ? "air.fragment"
                               : (ir.stage == "kernel") ? "air.kernel" : "";
    if (!stageKey.empty()) {
        auto nit = ir.namedMds.find(stageKey);
        if (nit != ir.namedMds.end() && !nit->second.empty()) {
            const uint64_t entryIdx = static_cast<uint64_t>(nit->second[0]);
            if (entryIdx < ir.mdTable.size() && ir.mdTable[static_cast<size_t>(entryIdx)].kind == MdEntry::Kind::Node) {
                const auto& entryOps = ir.mdTable[static_cast<size_t>(entryIdx)].ops;
                if (!entryOps.empty()) {
                    const MdEntry* fnRef = resolveMd(entryOps[0]);
                    if (fnRef && fnRef->kind == MdEntry::Kind::Value &&
                        fnRef->valId >= ir.globalVarCount &&
                        (fnRef->valId - ir.globalVarCount) < ir.fns.size()) {
                        const auto& fn = ir.fns[fnRef->valId - ir.globalVarCount];
                        if (!fn.name.empty()) ir.entryName = fn.name;
                    }
                }
                if (entryOps.size() >= 2u) parseBindingList(resolveMd(entryOps[1]), true);
                if (entryOps.size() >= 3u) parseBindingList(resolveMd(entryOps[2]), false);
            }
        }
    }

    if (ir.entryName.empty()) {
        for (const auto& fn : ir.fns) {
            if (!fn.isDeclaration && !fn.name.empty()) { ir.entryName = fn.name; break; }
        }
    }
    if (ir.entryName.empty()) ir.entryName = entryHint;

    for (const auto& fn : ir.fns) {
        if (!fn.isDeclaration && fn.tyId < ir.types.size()) {
            const auto& ft = ir.types[fn.tyId];
            if (ft.members.size() >= 1u) {
                ir.entryArgCount = static_cast<uint32_t>(ft.members.size() - 1u);
            }
            break;
        }
    }

    ir.parsedOk = ir.error.empty() && !ir.types.empty() && !ir.fns.empty();
    return ir;
}

// --- Human-readable LLVM/AIR FUNCTION_BLOCK Decoder ---

std::string formatAirConst(const AirConst& c, const std::vector<AirType>& types) {
    std::ostringstream ss;
    if (c.kind == AirConst::Kind::Null) return "null";
    if (c.kind == AirConst::Kind::Int) {
        ss << c.intVal;
        return ss.str();
    }
    if (c.kind == AirConst::Kind::Float) {
        ss << c.floatVal;
        return ss.str();
    }
    if (c.kind == AirConst::Kind::Aggregate) {
        if (!c.floatVec.empty()) {
            const AirType::Kind tk = (c.tyId < types.size()) ? types[c.tyId].kind : AirType::Kind::Vector;
            if (tk == AirType::Kind::Vector) ss << "<";
            else ss << "[";
            const size_t n = std::min<size_t>(c.floatVec.size(), 4u);
            for (size_t i = 0u; i < n; ++i) {
                if (i > 0u) ss << ",";
                ss << c.floatVec[i];
            }
            if (c.floatVec.size() > 4u) ss << ",..";
            ss << (tk == AirType::Kind::Vector ? ">" : "]");
            return ss.str();
        }
        ss << "{";
        const size_t n = std::min<size_t>(c.elems.size(), 4u);
        for (size_t i = 0u; i < n; ++i) {
            if (i > 0u) ss << ",";
            ss << "c" << c.elems[i];
        }
        if (c.elems.size() > 4u) ss << ",..";
        ss << "}";
        return ss.str();
    }
    return "?c";
}

std::string decodeAirBodyDump(const AirModuleIr& ir, uint32_t& outDecodedCount) {
    outDecodedCount = 0u;
    if (ir.fnInsts.empty()) return "";

    std::vector<std::string> valNames;
    valNames.reserve(static_cast<size_t>(ir.globalVarCount) + ir.fns.size() +
                     ir.globalConsts.size() + ir.entryArgCount + ir.fnConsts.size() + ir.fnInsts.size());
    for (uint32_t i = 0u; i < ir.globalVarCount; ++i) {
        valNames.push_back("@g" + std::to_string(i));
    }
    for (size_t i = 0u; i < ir.fns.size(); ++i) {
        const std::string& nm = ir.fns[i].name;
        valNames.push_back(nm.empty() ? ("@f" + std::to_string(i)) : ("@" + nm));
    }
    for (const auto& c : ir.globalConsts) {
        valNames.push_back(formatAirConst(c, ir.types));
    }
    for (uint32_t a = 0u; a < ir.entryArgCount; ++a) {
        std::string label = "%a" + std::to_string(a);
        for (const auto& bi : ir.bindings) {
            if (bi.argIdx == static_cast<int32_t>(a) && !bi.name.empty()) {
                label += "(" + bi.kind + ":" + bi.name + ")";
                break;
            }
        }
        valNames.push_back(std::move(label));
    }
    for (const auto& c : ir.fnConsts) {
        valNames.push_back(formatAirConst(c, ir.types));
    }

    auto relName = [&](uint64_t rel) -> std::string {
        const size_t cur = valNames.size();
        if (rel == 0ULL || rel > cur) return "?r" + std::to_string(rel);
        return valNames[cur - static_cast<size_t>(rel)];
    };
    auto phiName = [&](uint64_t enc) -> std::string {
        const int64_t delta = decodeSignedVbr(enc);
        const int64_t idx = static_cast<int64_t>(valNames.size()) - delta;
        if (idx < 0 || static_cast<size_t>(idx) >= valNames.size()) return "?p" + std::to_string(delta);
        return valNames[static_cast<size_t>(idx)];
    };
    auto fnIsVoid = [&](uint64_t relFn) -> bool {
        const size_t cur = valNames.size();
        if (relFn == 0ULL || relFn > cur) return false;
        const size_t absId = cur - static_cast<size_t>(relFn);
        if (absId < ir.globalVarCount || absId >= ir.globalVarCount + ir.fns.size()) return false;
        const auto& fn = ir.fns[absId - ir.globalVarCount];
        if (fn.tyId >= ir.types.size()) return false;
        const auto& ft = ir.types[fn.tyId];
        if (ft.members.empty() || ft.members[0] >= ir.types.size()) return false;
        return ir.types[ft.members[0]].kind == AirType::Kind::Void;
    };

    static const char* kBinOps[] = {"add", "sub", "mul", "udiv", "sdiv", "urem", "srem", "shl", "lshr", "ashr", "and", "or", "xor"};
    static const char* kCasts[] = {"trunc", "zext", "sext", "fptoui", "fptosi", "uitofp", "sitofp", "fptrunc", "fpext", "ptr2int", "int2ptr", "bitcast", "addrspace"};

    std::ostringstream out;
    out << "base(gv=" << ir.globalVarCount << ",fn=" << ir.fns.size()
        << ",gc=" << ir.globalConsts.size() << ",a=" << ir.entryArgCount
        << ",fc=" << ir.fnConsts.size() << ");";

    uint32_t nextRes = 0u;
    uint32_t curBb = 0u;
    auto allocRes = [&]() -> std::string {
        const std::string r = "%" + std::to_string(nextRes++);
        valNames.push_back(r);
        return r;
    };

    bool firstInst = true;
    for (const auto& inst : ir.fnInsts) {
        if (inst.code == 1u) continue; // DECLAREBLOCKS
        if (outDecodedCount >= 140u) {
            out << "..";
            break;
        }
        if (!firstInst) out << ";";
        firstInst = false;
        outDecodedCount++;

        const auto& ops = inst.ops;
        switch (inst.code) {
            case 2u: { // BINOP [lhs, rhs, op, (flags)]
                if (ops.size() >= 3u) {
                    const size_t s = (ops.size() >= 5u) ? 1u : 0u;
                    const std::string a = relName(ops[s]);
                    const std::string b = relName(ops[s + 1u]);
                    const uint64_t opc = ops[s + 2u];
                    const std::string r = allocRes();
                    out << r << "=" << (opc < 13u ? kBinOps[opc] : ("bin" + std::to_string(opc)))
                        << " " << a << "," << b;
                } else {
                    out << "BINOP?";
                }
                break;
            }
            case 3u: { // CAST [val, destTy, castOp]
                if (ops.size() >= 3u) {
                    const std::string v = relName(ops[0]);
                    const uint64_t ty = ops[ops.size() - 2u];
                    const uint64_t cop = ops[ops.size() - 1u];
                    const std::string r = allocRes();
                    out << r << "=" << (cop < 13u ? kCasts[cop] : ("cast" + std::to_string(cop)))
                        << " " << v << "->t" << ty;
                } else {
                    out << "CAST?";
                }
                break;
            }
            case 6u: { // EXTRACTELT [vec, idx]
                if (ops.size() >= 2u) {
                    const size_t s = (ops.size() >= 3u) ? 1u : 0u;
                    const std::string v = relName(ops[s]);
                    const std::string idx = relName(ops[s + 1u]);
                    const std::string r = allocRes();
                    out << r << "=extelt " << v << "[" << idx << "]";
                } else {
                    out << "EXTELT?";
                }
                break;
            }
            case 7u: { // INSERTELT [vec, elt, idx]
                if (ops.size() >= 3u) {
                    const size_t s = (ops.size() >= 4u) ? 1u : 0u;
                    const std::string v = relName(ops[s]);
                    const std::string e = relName(ops[s + 1u]);
                    const std::string idx = relName(ops[s + 2u]);
                    const std::string r = allocRes();
                    out << r << "=inselt " << v << "," << e << "[" << idx << "]";
                } else {
                    out << "INSELT?";
                }
                break;
            }
            case 8u: { // SHUFFLEVEC [v0, v1, mask]
                if (ops.size() >= 3u) {
                    const size_t s = (ops.size() >= 4u) ? 1u : 0u;
                    const std::string v0 = relName(ops[s]);
                    const std::string v1 = relName(ops[s + 1u]);
                    const std::string m = relName(ops[s + 2u]);
                    const std::string r = allocRes();
                    out << r << "=shuf " << v0 << "," << v1 << "," << m;
                } else {
                    out << "SHUF?";
                }
                break;
            }
            case 10u: { // RET
                if (ops.empty()) out << "ret void";
                else out << "ret " << relName(ops.back());
                curBb++;
                out << "|bb" << curBb << ":";
                break;
            }
            case 11u: { // BR
                if (ops.size() == 1u) out << "br bb" << ops[0];
                else if (ops.size() >= 3u) out << "br " << relName(ops[2]) << "?bb" << ops[0] << ":bb" << ops[1];
                else out << "br?";
                curBb++;
                out << "|bb" << curBb << ":";
                break;
            }
            case 16u: { // PHI [ty, val0, bb0, ...]
                if (ops.size() >= 3u) {
                    std::ostringstream ps;
                    for (size_t i = 1u; i + 1u < ops.size(); i += 2u) {
                        if (i > 1u) ps << ",";
                        ps << "[" << phiName(ops[i]) << ",bb" << ops[i + 1u] << "]";
                    }
                    const std::string r = allocRes();
                    out << r << "=phi " << ps.str();
                } else {
                    out << "PHI?";
                }
                break;
            }
            case 20u: { // LOAD [src, (ty), align, vol]
                if (!ops.empty()) {
                    const std::string p = relName(ops[0]);
                    const std::string r = allocRes();
                    out << r << "=load " << p;
                    if (ops.size() >= 4u) out << ":t" << ops[1];
                } else {
                    out << "LOAD?";
                }
                break;
            }
            case 26u: { // EXTRACTVAL [agg, idx...]
                if (ops.size() >= 2u) {
                    const std::string a = relName(ops[0]);
                    const std::string r = allocRes();
                    out << r << "=extval " << a;
                    for (size_t i = 1u; i < ops.size(); ++i) out << "." << ops[i];
                } else {
                    out << "EXTVAL?";
                }
                break;
            }
            case 27u: { // INSERTVAL [agg, elt, idx...]
                if (ops.size() >= 3u) {
                    const std::string a = relName(ops[0]);
                    const std::string e = relName(ops[1]);
                    const std::string r = allocRes();
                    out << r << "=insval " << a << "," << e;
                    for (size_t i = 2u; i < ops.size(); ++i) out << "." << ops[i];
                } else {
                    out << "INSVAL?";
                }
                break;
            }
            case 28u: { // CMP2 [lhs, rhs, pred, (flags)]
                if (ops.size() >= 3u) {
                    const size_t s = (ops.size() >= 5u) ? 1u : 0u;
                    const std::string a = relName(ops[s]);
                    const std::string b = relName(ops[s + 1u]);
                    const uint64_t pred = ops[s + 2u];
                    const std::string r = allocRes();
                    out << r << "=cmp(" << pred << ") " << a << "," << b;
                } else {
                    out << "CMP?";
                }
                break;
            }
            case 29u: { // VSELECT [tval, fval, cond]
                if (ops.size() >= 3u) {
                    const std::string tv = relName(ops[0]);
                    const std::string fv = relName(ops[1]);
                    const std::string cv = relName(ops[2]);
                    const std::string r = allocRes();
                    out << r << "=sel " << cv << "?" << tv << ":" << fv;
                } else {
                    out << "SEL?";
                }
                break;
            }
            case 34u: { // CALL [pal, ccInfo, (fmf), (fnTy), fnVal, args...]
                if (ops.size() >= 3u) {
                    const uint64_t ccInfo = ops[1];
                    size_t idx = 2u;
                    if ((ccInfo & (1ULL << 17)) != 0ULL && idx < ops.size()) idx++; // FMF
                    if ((ccInfo & (1ULL << 15)) != 0ULL && idx < ops.size()) idx++; // explicit fnTy
                    if (idx < ops.size()) {
                        const uint64_t fnRel = ops[idx++];
                        const bool isVoid = fnIsVoid(fnRel);
                        const std::string callee = relName(fnRel);
                        std::ostringstream args;
                        for (size_t i = idx; i < ops.size(); ++i) {
                            if (i > idx) args << ",";
                            args << relName(ops[i]);
                        }
                        if (!isVoid) {
                            const std::string r = allocRes();
                            out << r << "=call " << callee << "(" << args.str() << ")";
                        } else {
                            out << "call void " << callee << "(" << args.str() << ")";
                        }
                    } else {
                        out << "CALL?";
                    }
                } else {
                    out << "CALL?";
                }
                break;
            }
            case 43u: { // GEP [inbounds, srcElemTy, basePtr, idx...]
                if (ops.size() >= 4u) {
                    const std::string base = relName(ops[2]);
                    std::ostringstream idxs;
                    for (size_t i = 3u; i < ops.size(); ++i) {
                        if (i > 3u) idxs << ",";
                        idxs << relName(ops[i]);
                    }
                    const std::string r = allocRes();
                    out << r << "=gep(t" << ops[1] << ") " << base << "[" << idxs.str() << "]";
                } else {
                    out << "GEP?";
                }
                break;
            }
            case 50u: { // UNOP [val, op, (flags)]
                if (ops.size() >= 2u) {
                    const std::string v = relName(ops[0]);
                    const std::string r = allocRes();
                    out << r << "=fneg " << v;
                } else {
                    out << "UNOP?";
                }
                break;
            }
            default: {
                out << "op" << inst.code << "(";
                for (size_t i = 0u; i < std::min<size_t>(ops.size(), 4u); ++i) {
                    if (i > 0u) out << ",";
                    out << ops[i];
                }
                out << ")";
                break;
            }
        }
    }
    return out.str();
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

    uint32_t typeBool() {
        if (boolTy_ == 0u) {
            boolTy_ = nextId();
            emit(types_, 20u, {boolTy_}); // OpTypeBool
        }
        return boolTy_;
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

    uint32_t constU32(uint32_t v) {
        auto it = constU32_.find(v);
        if (it != constU32_.end()) return it->second;
        const uint32_t u32 = typeInt(32u, 0u);
        const uint32_t id = nextId();
        emit(types_, 43u, {u32, id, v}); // OpConstant
        constU32_[v] = id;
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

    uint32_t typeArray(uint32_t elemTy, uint32_t lenConstId) {
        const uint64_t key = (static_cast<uint64_t>(elemTy) << 32) | lenConstId;
        auto it = arrTys_.find(key);
        if (it != arrTys_.end()) return it->second;
        const uint32_t id = nextId();
        emit(types_, 28u, {id, elemTy, lenConstId}); // OpTypeArray
        arrTys_[key] = id;
        return id;
    }

    uint32_t typeImage2D(uint32_t sampledTy) {
        if (img2DTy_ == 0u) {
            img2DTy_ = nextId();
            // OpTypeImage sampledTy Dim=2D(1) Depth=0 Arrayed=0 MS=0 Sampled=1 Format=Unknown(0)
            emit(types_, 25u, {img2DTy_, sampledTy, 1u, 0u, 0u, 0u, 1u, 0u});
        }
        return img2DTy_;
    }

    uint32_t typeSampler() {
        if (samplerTy_ == 0u) {
            samplerTy_ = nextId();
            emit(types_, 26u, {samplerTy_}); // OpTypeSampler
        }
        return samplerTy_;
    }

    uint32_t typeSampledImage(uint32_t imgTy) {
        auto it = sampledImgTys_.find(imgTy);
        if (it != sampledImgTys_.end()) return it->second;
        const uint32_t id = nextId();
        emit(types_, 27u, {id, imgTy}); // OpTypeSampledImage
        sampledImgTys_[imgTy] = id;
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

    uint32_t constVec(uint32_t count, float x, float y, float z, float w) {
        if (count == 1u) return constF32(x);
        const uint32_t vt = typeVec(typeFloat(32u), count);
        std::vector<uint32_t> args = {vt, nextId(), constF32(x), constF32(y)};
        if (count >= 3u) args.push_back(constF32(z));
        if (count >= 4u) args.push_back(constF32(w));
        emit(types_, 44u, args); // OpConstantComposite
        return args[1];
    }

    uint32_t constVec4(float x, float y, float z, float w) {
        return constVec(4u, x, y, z, w);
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
        out.reserve(96u + annotations_.size() + types_.size() + body_.size());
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
    uint32_t boolTy_ = 0u;
    uint32_t img2DTy_ = 0u;
    uint32_t samplerTy_ = 0u;
    uint32_t extImportId_ = 0u;
    std::map<uint64_t, uint32_t> intTys_;
    std::map<uint32_t, uint32_t> constU32_;
    std::map<uint32_t, uint32_t> floatTys_;
    std::map<uint64_t, uint32_t> vecTys_;
    std::map<uint64_t, uint32_t> arrTys_;
    std::map<uint32_t, uint32_t> sampledImgTys_;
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

// Assign deterministic collision-free Vulkan DescriptorSet 0 binding slots matching Metal indices where possible
std::string assignVkBindingsAndFormat(AirModuleIr& ir) {
    std::set<uint32_t> usedBindings;
    auto claimBinding = [&](uint32_t preferred) -> uint32_t {
        uint32_t b = preferred;
        while (usedBindings.count(b) != 0u) b++;
        usedBindings.insert(b);
        return b;
    };
    for (auto& bi : ir.bindings) {
        if (bi.kind == "buf") {
            bi.vkBinding = claimBinding(bi.loc >= 0 ? static_cast<uint32_t>(bi.loc) : 10u);
        }
    }
    for (auto& bi : ir.bindings) {
        if (bi.kind == "tex") {
            bi.vkBinding = claimBinding(bi.loc >= 0 ? static_cast<uint32_t>(bi.loc) : 0u);
        }
    }
    for (auto& bi : ir.bindings) {
        if (bi.kind == "samp") {
            const uint32_t pref = (bi.loc >= 0 ? static_cast<uint32_t>(bi.loc) : 0u) + 16u;
            bi.vkBinding = claimBinding(pref);
        }
    }

    std::ostringstream ss;
    bool first = true;
    uint32_t nextInLoc = 0u;
    uint32_t nextOutLoc = 0u;
    for (auto& bi : ir.bindings) {
        if (bi.kind == "vin" || bi.kind == "fin") {
            if (!bi.hasLoc) { bi.loc = static_cast<int32_t>(nextInLoc); bi.hasLoc = true; }
            nextInLoc = std::max(nextInLoc, static_cast<uint32_t>(bi.loc) + 1u);
        } else if (bi.kind == "vout") {
            if (!bi.hasLoc) { bi.loc = static_cast<int32_t>(nextOutLoc); bi.hasLoc = true; }
            nextOutLoc = std::max(nextOutLoc, static_cast<uint32_t>(bi.loc) + 1u);
        }
        if (!first) ss << ",";
        first = false;
        ss << bi.kind;
        if (bi.kind == "buf" || bi.kind == "tex" || bi.kind == "samp") {
            ss << "(mtl=" << bi.loc << "->vk=" << bi.vkBinding << ")";
        } else if (bi.kind == "vin" || bi.kind == "fin" || bi.kind == "vout" || bi.kind == "rt") {
            ss << "(loc=" << bi.loc << ",f" << bi.vecWidth << ")";
        }
        if (!bi.name.empty()) ss << ":" << bi.name;
    }
    return ss.str();
}

// Emits a binding-accurate SPIR-V 1.0 diagnostic shader matching parsed AIR stage, I/O locations,
// vector widths, Uniform buffers, and texture/sampler descriptors.
// Fallback for shader profiles not yet covered by AIR->SPIR-V body lowering.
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
    const uint32_t tV2 = spv.typeVec(tF32, 2u);
    const uint32_t tV4 = spv.typeVec(tF32, 4u);
    const uint32_t tFn = spv.typeFn(tVoid);
    const uint32_t fnMain = spv.nextId();
    spv.addName(fnMain, "main");

    auto spvTypeForWidth = [&](uint32_t w) -> uint32_t {
        if (w <= 1u) return tF32;
        if (w == 2u) return tV2;
        if (w == 3u) return spv.typeVec(tF32, 3u);
        return tV4;
    };

    auto expandToVec4 = [&](std::vector<uint32_t>& b, uint32_t valId, uint32_t width) -> uint32_t {
        if (width >= 4u) return valId;
        const uint32_t c0 = spv.constF32(0.0f);
        const uint32_t c1 = spv.constF32(1.0f);
        if (width == 1u) {
            const uint32_t r = spv.nextId();
            spv.emit(b, 80u, {tV4, r, valId, c0, c0, c1}); // OpCompositeConstruct
            return r;
        }
        const uint32_t e0 = spv.nextId();
        const uint32_t e1 = spv.nextId();
        spv.emit(b, 81u, {tF32, e0, valId, 0u}); // OpCompositeExtract
        spv.emit(b, 81u, {tF32, e1, valId, 1u});
        uint32_t e2 = c0;
        if (width == 3u) {
            e2 = spv.nextId();
            spv.emit(b, 81u, {tF32, e2, valId, 2u});
        }
        const uint32_t r = spv.nextId();
        spv.emit(b, 80u, {tV4, r, e0, e1, e2, c1});
        return r;
    };

    auto narrowFromVec4 = [&](std::vector<uint32_t>& b, uint32_t v4Id, uint32_t width) -> uint32_t {
        if (width >= 4u) return v4Id;
        if (width == 1u) {
            const uint32_t r = spv.nextId();
            spv.emit(b, 81u, {tF32, r, v4Id, 0u});
            return r;
        }
        if (width == 2u) {
            const uint32_t r = spv.nextId();
            spv.emit(b, 79u, {tV2, r, v4Id, v4Id, 0u, 1u}); // OpVectorShuffle
            return r;
        }
        const uint32_t r = spv.nextId();
        spv.emit(b, 79u, {spv.typeVec(tF32, 3u), r, v4Id, v4Id, 0u, 1u, 2u});
        return r;
    };

    // Shared Uniform buffer block type (fixed vec4[16] for strict PowerVR Vulkan 1.0/1.1 compatibility)
    uint32_t uboStructTy = 0u;
    uint32_t ptrUniformStruct = 0u;
    uint32_t ptrUniformV4 = 0u;
    auto ensureUboTypes = [&]() {
        if (uboStructTy != 0u) return;
        const uint32_t arrLen = spv.constU32(16u);
        const uint32_t arrTy = spv.typeArray(tV4, arrLen);
        spv.decorate(arrTy, 6u, 16u); // ArrayStride 16
        uboStructTy = spv.typeStruct({arrTy});
        spv.decorateNoArg(uboStructTy, 2u); // Block
        spv.memberDecorate(uboStructTy, 0u, 35u, 0u); // Offset 0
        ptrUniformStruct = spv.typePtr(2u, uboStructTy); // Uniform
        ptrUniformV4 = spv.typePtr(2u, tV4);
    };

    std::vector<uint32_t> iface; // SPIR-V 1.0: ONLY Input (1) and Output (3) variables!
    std::vector<uint32_t> uboVars;
    for (const auto& bi : ir.bindings) {
        if (bi.kind == "buf") {
            ensureUboTypes();
            const uint32_t bv = spv.variable(ptrUniformStruct, 2u);
            spv.decorate(bv, 34u, 0u);           // DescriptorSet 0
            spv.decorate(bv, 33u, bi.vkBinding); // Binding
            if (!bi.name.empty()) spv.addName(bv, bi.name);
            uboVars.push_back(bv);
        }
    }

    if (ir.stage == "vertex") {
        // Strict Vulkan spec gl_PerVertex { vec4 gl_Position; }
        const uint32_t stPerVtx = spv.typeStruct({tV4});
        spv.decorateNoArg(stPerVtx, 2u);           // Block
        spv.memberDecorate(stPerVtx, 0u, 11u, 0u); // BuiltIn Position
        const uint32_t ptrOutStruct = spv.typePtr(3u, stPerVtx); // Output
        const uint32_t ptrOutV4 = spv.typePtr(3u, tV4);          // Output vec4
        const uint32_t varPerVtx = spv.variable(ptrOutStruct, 3u);
        iface.push_back(varPerVtx);

        struct StageVar { uint32_t varId; uint32_t width; int32_t loc; std::string name; };
        std::vector<StageVar> inVars;
        std::vector<StageVar> outVars;
        for (const auto& bi : ir.bindings) {
            if (bi.kind == "vin") {
                const uint32_t vt = spvTypeForWidth(bi.vecWidth);
                const uint32_t iv = spv.variable(spv.typePtr(1u, vt), 1u);
                spv.decorate(iv, 30u, static_cast<uint32_t>(std::max(0, bi.loc))); // Location
                if (!bi.name.empty()) spv.addName(iv, "in_" + bi.name);
                iface.push_back(iv);
                inVars.push_back({iv, bi.vecWidth, bi.loc, bi.name});
            } else if (bi.kind == "vout") {
                const uint32_t vt = spvTypeForWidth(bi.vecWidth);
                const uint32_t ov = spv.variable(spv.typePtr(3u, vt), 3u);
                spv.decorate(ov, 30u, static_cast<uint32_t>(std::max(0, bi.loc))); // Location
                if (!bi.name.empty()) spv.addName(ov, "out_" + bi.name);
                iface.push_back(ov);
                outVars.push_back({ov, bi.vecWidth, bi.loc, bi.name});
            }
        }
        // Fallback minimal input if metadata had no explicit vin nodes
        if (inVars.empty()) {
            const uint32_t iv = spv.variable(spv.typePtr(1u, tV4), 1u);
            spv.decorate(iv, 30u, 0u);
            iface.push_back(iv);
            inVars.push_back({iv, 4u, 0, "POSITION0"});
        }

        const uint32_t cZeroI = spv.constU32(0u);
        const uint32_t cZeroV4 = spv.constVec4(0.0f, 0.0f, 0.0f, 0.0f);
        spv.addEntryPoint(0u, fnMain, "main", iface); // Vertex

        auto& b = spv.body();
        spv.emit(b, 54u, {tVoid, fnMain, 0u, tFn}); // OpFunction
        const uint32_t lbl = spv.nextId();
        spv.emit(b, 248u, {lbl});                   // OpLabel

        // Pick position input (first named POSITION* or loc=0)
        size_t posIdx = 0u;
        for (size_t i = 0u; i < inVars.size(); ++i) {
            if (inVars[i].name.find("POSITION") != std::string::npos || inVars[i].loc == 0) {
                posIdx = i;
                break;
            }
        }
        std::vector<uint32_t> loadedInV4(inVars.size(), cZeroV4);
        for (size_t i = 0u; i < inVars.size(); ++i) {
            const uint32_t ld = spv.nextId();
            spv.emit(b, 61u, {spvTypeForWidth(inVars[i].width), ld, inVars[i].varId}); // OpLoad
            loadedInV4[i] = expandToVec4(b, ld, inVars[i].width);
        }

        uint32_t outPos = loadedInV4[posIdx];
        // Reference every uniform buffer slot cleanly with * 0.0 so PowerVR validates layouts
        for (uint32_t bv : uboVars) {
            const uint32_t bp = spv.nextId();
            spv.emit(b, 65u, {ptrUniformV4, bp, bv, cZeroI, cZeroI}); // OpAccessChain
            const uint32_t bvVal = spv.nextId();
            spv.emit(b, 61u, {tV4, bvVal, bp});
            const uint32_t z = spv.nextId();
            spv.emit(b, 133u, {tV4, z, bvVal, cZeroV4}); // OpFMul
            const uint32_t acc = spv.nextId();
            spv.emit(b, 129u, {tV4, acc, outPos, z});    // OpFAdd
            outPos = acc;
        }
        const uint32_t posPtr = spv.nextId();
        spv.emit(b, 65u, {ptrOutV4, posPtr, varPerVtx, cZeroI});
        spv.emit(b, 62u, {posPtr, outPos});

        // Write matching varyings from matching-named input (or fallback zero)
        for (const auto& ov : outVars) {
            uint32_t srcV4 = cZeroV4;
            for (size_t i = 0u; i < inVars.size(); ++i) {
                if (!ov.name.empty() && inVars[i].name == ov.name) {
                    srcV4 = loadedInV4[i];
                    break;
                }
            }
            const uint32_t narrowed = narrowFromVec4(b, srcV4, ov.width);
            spv.emit(b, 62u, {ov.varId, narrowed});
        }

        spv.emit(b, 253u, {}); // OpReturn
        spv.emit(b, 56u, {});  // OpFunctionEnd
        return spv.finalize();
    }

    if (ir.stage == "fragment") {
        const uint32_t glslExt = spv.importGlslStd450();
        const uint32_t outColor = spv.variable(spv.typePtr(3u, tV4), 3u);
        spv.decorate(outColor, 30u, 0u); // Location 0 (SV_TARGET0)
        spv.addName(outColor, "out_SV_TARGET0");
        iface.push_back(outColor);

        struct FragInVar { uint32_t varId; uint32_t width; std::string name; };
        std::vector<FragInVar> inVars;
        for (const auto& bi : ir.bindings) {
            if (bi.kind == "fin") {
                const uint32_t vt = spvTypeForWidth(bi.vecWidth);
                const uint32_t iv = spv.variable(spv.typePtr(1u, vt), 1u);
                spv.decorate(iv, 30u, static_cast<uint32_t>(std::max(0, bi.loc)));
                if (!bi.name.empty()) spv.addName(iv, "in_" + bi.name);
                iface.push_back(iv);
                inVars.push_back({iv, bi.vecWidth, bi.name});
            }
        }
        if (inVars.empty()) {
            const uint32_t iv = spv.variable(spv.typePtr(1u, tV4), 1u);
            spv.decorate(iv, 30u, 0u);
            iface.push_back(iv);
            inVars.push_back({iv, 4u, "COLOR0"});
        }

        std::vector<uint32_t> texVars;
        std::vector<uint32_t> sampVars;
        uint32_t img2DTy = 0u, samplerTy = 0u, sampledImgTy = 0u;
        uint32_t ptrImg = 0u, ptrSamp = 0u;
        for (const auto& bi : ir.bindings) {
            if (bi.kind == "tex") {
                if (img2DTy == 0u) {
                    img2DTy = spv.typeImage2D(tF32);
                    ptrImg = spv.typePtr(0u, img2DTy); // UniformConstant
                }
                const uint32_t tv = spv.variable(ptrImg, 0u);
                spv.decorate(tv, 34u, 0u);
                spv.decorate(tv, 33u, bi.vkBinding);
                if (!bi.name.empty()) spv.addName(tv, bi.name);
                texVars.push_back(tv);
            } else if (bi.kind == "samp") {
                if (samplerTy == 0u) {
                    samplerTy = spv.typeSampler();
                    ptrSamp = spv.typePtr(0u, samplerTy); // UniformConstant
                }
                const uint32_t sv = spv.variable(ptrSamp, 0u);
                spv.decorate(sv, 34u, 0u);
                spv.decorate(sv, 33u, bi.vkBinding);
                if (!bi.name.empty()) spv.addName(sv, bi.name);
                sampVars.push_back(sv);
            }
        }
        if (!texVars.empty() && !sampVars.empty()) {
            sampledImgTy = spv.typeSampledImage(img2DTy);
        }

        const uint32_t cZeroI = spv.constU32(0u);
        const uint32_t cZeroV4 = spv.constVec4(0.0f, 0.0f, 0.0f, 0.0f);
        const uint32_t cZeroV2 = spv.constVec(2u, 0.0f, 0.0f, 0.0f, 0.0f);
        spv.addEntryPoint(4u, fnMain, "main", iface); // Fragment
        spv.addExecutionMode(fnMain, 7u);             // OriginUpperLeft

        auto& b = spv.body();
        spv.emit(b, 54u, {tVoid, fnMain, 0u, tFn});
        const uint32_t lbl = spv.nextId();
        spv.emit(b, 248u, {lbl});

        uint32_t accCol = cZeroV4;
        uint32_t uvForSample = cZeroV2;
        bool gotUv = false;
        for (const auto& iv : inVars) {
            const uint32_t ld = spv.nextId();
            spv.emit(b, 61u, {spvTypeForWidth(iv.width), ld, iv.varId});
            if (!gotUv && iv.width == 2u) {
                uvForSample = ld;
                gotUv = true;
            }
            const uint32_t asV4 = expandToVec4(b, ld, iv.width);
            const uint32_t absV = spv.nextId();
            spv.emit(b, 12u, {tV4, absV, glslExt, 4u, asV4}); // GLSL.std.450 FAbs
            const uint32_t addV = spv.nextId();
            spv.emit(b, 129u, {tV4, addV, accCol, absV});
            accCol = addV;
        }
        for (uint32_t bv : uboVars) {
            const uint32_t bp = spv.nextId();
            spv.emit(b, 65u, {ptrUniformV4, bp, bv, cZeroI, cZeroI});
            const uint32_t bvVal = spv.nextId();
            spv.emit(b, 61u, {tV4, bvVal, bp});
            const uint32_t z = spv.nextId();
            spv.emit(b, 133u, {tV4, z, bvVal, cZeroV4});
            const uint32_t addV = spv.nextId();
            spv.emit(b, 129u, {tV4, addV, accCol, z});
            accCol = addV;
        }
        if (sampledImgTy != 0u) {
            for (size_t i = 0u; i < texVars.size(); ++i) {
                const uint32_t sv = sampVars[std::min(i, sampVars.size() - 1u)];
                const uint32_t ldImg = spv.nextId();
                const uint32_t ldSamp = spv.nextId();
                const uint32_t combined = spv.nextId();
                const uint32_t sampled = spv.nextId();
                spv.emit(b, 61u, {img2DTy, ldImg, texVars[i]});
                spv.emit(b, 61u, {samplerTy, ldSamp, sv});
                spv.emit(b, 86u, {sampledImgTy, combined, ldImg, ldSamp}); // OpSampledImage
                spv.emit(b, 87u, {tV4, sampled, combined, uvForSample});   // OpImageSampleImplicitLod
                const uint32_t z = spv.nextId();
                spv.emit(b, 133u, {tV4, z, sampled, cZeroV4});
                const uint32_t addV = spv.nextId();
                spv.emit(b, 129u, {tV4, addV, accCol, z});
                accCol = addV;
            }
        }
        spv.emit(b, 62u, {outColor, accCol});
        spv.emit(b, 253u, {});
        spv.emit(b, 56u, {});
        return spv.finalize();
    }

    return {};
}

// Lowers verified AIR shader binding profiles into spec-valid SPIR-V 1.0 with real
// matrix transforms, texture sampling, alpha discard, SDF font coverage, and sRGB decode.
// Returns non-empty SPIR-V and outLoweredOps > 0 ONLY when real shader math is emitted.
std::vector<uint32_t> tryBuildLoweredStageSpirv(
    const AirModuleIr& ir,
    uint32_t& outArgCount,
    uint32_t& outLoweredOps,
    std::string& outProfileName
) {
    outArgCount = 0u;
    outLoweredOps = 0u;
    outProfileName.clear();

    const AirType* entryFnTy = nullptr;
    for (const auto& fn : ir.fns) {
        if (!fn.isDeclaration && fn.tyId < ir.types.size()) {
            entryFnTy = &ir.types[fn.tyId];
            break;
        }
    }
    if (!entryFnTy || entryFnTy->members.empty()) return {};
    outArgCount = static_cast<uint32_t>(entryFnTy->members.size() - 1u);

    auto hasBufAt = [&](int32_t mtlSlot) -> bool {
        for (const auto& bi : ir.bindings) {
            if (bi.kind == "buf" && bi.loc == mtlSlot) return true;
        }
        return false;
    };
    auto countKind = [&](const char* k) -> uint32_t {
        uint32_t c = 0u;
        for (const auto& bi : ir.bindings) {
            if (bi.kind == k) c++;
        }
        return c;
    };
    auto findLoc = [&](const char* k, int32_t loc) -> const AirBindingInfo* {
        for (const auto& bi : ir.bindings) {
            if (bi.kind == k && bi.loc == loc) return &bi;
        }
        return nullptr;
    };

    SpirvBuilder spv;
    const uint32_t tVoid = spv.typeVoid();
    const uint32_t tBool = spv.typeBool();
    const uint32_t tU32 = spv.typeInt(32u, 0u);
    const uint32_t tF32 = spv.typeFloat(32u);
    const uint32_t tV2 = spv.typeVec(tF32, 2u);
    const uint32_t tV3 = spv.typeVec(tF32, 3u);
    const uint32_t tV4 = spv.typeVec(tF32, 4u);
    const uint32_t tFn = spv.typeFn(tVoid);
    const uint32_t glslExt = spv.importGlslStd450();
    const uint32_t fnMain = spv.nextId();
    spv.addName(fnMain, "main");

    auto spvTypeForWidth = [&](uint32_t w) -> uint32_t {
        if (w <= 1u) return tF32;
        if (w == 2u) return tV2;
        if (w == 3u) return tV3;
        return tV4;
    };

    const uint32_t arrLen16 = spv.constU32(16u);
    const uint32_t arrTy = spv.typeArray(tV4, arrLen16);
    spv.decorate(arrTy, 6u, 16u); // ArrayStride 16
    const uint32_t uboStructTy = spv.typeStruct({arrTy});
    spv.decorateNoArg(uboStructTy, 2u);            // Block
    spv.memberDecorate(uboStructTy, 0u, 35u, 0u);  // Offset 0
    const uint32_t ptrUniformStruct = spv.typePtr(2u, uboStructTy);
    const uint32_t ptrUniformV4 = spv.typePtr(2u, tV4);

    auto declUbo = [&](uint32_t vkBind, const char* nm) -> uint32_t {
        const uint32_t v = spv.variable(ptrUniformStruct, 2u);
        spv.decorate(v, 34u, 0u);
        spv.decorate(v, 33u, vkBind);
        spv.addName(v, nm);
        return v;
    };

    auto loadUboConst = [&](std::vector<uint32_t>& b, uint32_t uboVar, uint32_t vecIdx) -> uint32_t {
        const uint32_t ptr = spv.nextId();
        spv.emit(b, 65u, {ptrUniformV4, ptr, uboVar, spv.constU32(0u), spv.constU32(vecIdx)});
        const uint32_t val = spv.nextId();
        spv.emit(b, 61u, {tV4, val, ptr});
        outLoweredOps += 2u;
        return val;
    };
    auto loadUboDyn = [&](std::vector<uint32_t>& b, uint32_t uboVar, uint32_t idxId) -> uint32_t {
        const uint32_t ptr = spv.nextId();
        spv.emit(b, 65u, {ptrUniformV4, ptr, uboVar, spv.constU32(0u), idxId});
        const uint32_t val = spv.nextId();
        spv.emit(b, 61u, {tV4, val, ptr});
        outLoweredOps += 2u;
        return val;
    };
    auto extF = [&](std::vector<uint32_t>& b, uint32_t vecId, uint32_t comp) -> uint32_t {
        const uint32_t r = spv.nextId();
        spv.emit(b, 81u, {tF32, r, vecId, comp});
        outLoweredOps++;
        return r;
    };
    auto fAdd = [&](std::vector<uint32_t>& b, uint32_t ty, uint32_t a, uint32_t c) -> uint32_t {
        const uint32_t r = spv.nextId();
        spv.emit(b, 129u, {ty, r, a, c});
        outLoweredOps++;
        return r;
    };
    auto fSub = [&](std::vector<uint32_t>& b, uint32_t ty, uint32_t a, uint32_t c) -> uint32_t {
        const uint32_t r = spv.nextId();
        spv.emit(b, 131u, {ty, r, a, c});
        outLoweredOps++;
        return r;
    };
    auto fMul = [&](std::vector<uint32_t>& b, uint32_t ty, uint32_t a, uint32_t c) -> uint32_t {
        const uint32_t r = spv.nextId();
        spv.emit(b, 133u, {ty, r, a, c});
        outLoweredOps++;
        return r;
    };
    auto fDot = [&](std::vector<uint32_t>& b, uint32_t a, uint32_t c) -> uint32_t {
        const uint32_t r = spv.nextId();
        spv.emit(b, 148u, {tF32, r, a, c});
        outLoweredOps++;
        return r;
    };
    auto vScale = [&](std::vector<uint32_t>& b, uint32_t ty, uint32_t v, uint32_t s) -> uint32_t {
        const uint32_t r = spv.nextId();
        spv.emit(b, 142u, {ty, r, v, s});
        outLoweredOps++;
        return r;
    };
    auto fNeg = [&](std::vector<uint32_t>& b, uint32_t ty, uint32_t v) -> uint32_t {
        const uint32_t r = spv.nextId();
        spv.emit(b, 127u, {ty, r, v});
        outLoweredOps++;
        return r;
    };
    auto makeVec4 = [&](std::vector<uint32_t>& b, uint32_t x, uint32_t y, uint32_t z, uint32_t w) -> uint32_t {
        const uint32_t r = spv.nextId();
        spv.emit(b, 80u, {tV4, r, x, y, z, w});
        outLoweredOps++;
        return r;
    };
    auto emitClipDiscard = [&](std::vector<uint32_t>& b, uint32_t uVal, uint32_t vVal) {
        const uint32_t c0 = spv.constF32(0.0f);
        const uint32_t c1 = spv.constF32(1.0f);
        const uint32_t lt0 = spv.nextId();
        const uint32_t gt1 = spv.nextId();
        const uint32_t lt2 = spv.nextId();
        const uint32_t gt3 = spv.nextId();
        spv.emit(b, 184u, {tBool, lt0, uVal, c0});
        spv.emit(b, 186u, {tBool, gt1, uVal, c1});
        spv.emit(b, 184u, {tBool, lt2, vVal, c0});
        spv.emit(b, 186u, {tBool, gt3, vVal, c1});
        const uint32_t o1 = spv.nextId();
        const uint32_t o2 = spv.nextId();
        const uint32_t oAll = spv.nextId();
        spv.emit(b, 166u, {tBool, o1, lt0, gt1});
        spv.emit(b, 166u, {tBool, o2, lt2, gt3});
        spv.emit(b, 166u, {tBool, oAll, o1, o2});
        const uint32_t lblKill = spv.nextId();
        const uint32_t lblCont = spv.nextId();
        spv.emit(b, 247u, {lblCont, 0u});
        spv.emit(b, 250u, {oAll, lblKill, lblCont});
        spv.emit(b, 248u, {lblKill});
        spv.emit(b, 252u, {}); // OpKill
        spv.emit(b, 248u, {lblCont});
        outLoweredOps += 12u;
    };

    // --- VERTEX SHADERS (VCModel=10, VCView=11, VCMaterial=12, VCMatrixList=13) ---
    if (ir.stage == "vertex" &&
        hasBufAt(10) && hasBufAt(11) && hasBufAt(12) && hasBufAt(13)) {
        const uint32_t numOut = countKind("vout");
        const AirBindingInfo* vin1 = findLoc("vin", 1);
        const AirBindingInfo* vin2 = findLoc("vin", 2);
        if (!vin1 || !vin2) return {};

        const bool isFontVs = (numOut >= 3u && vin1->vecWidth == 4u && vin2->vecWidth == 2u);
        const bool isMaskedVs = (!isFontVs && numOut >= 3u && vin1->vecWidth == 2u && vin2->vecWidth == 4u);
        const bool isQuadVs = (!isFontVs && !isMaskedVs && numOut == 2u);
        if (!isFontVs && !isMaskedVs && !isQuadVs) return {};

        outProfileName = isFontVs ? "vs_font_sdf" : (isMaskedVs ? "vs_ui_masked" : "vs_quad_tex");

        std::vector<uint32_t> iface;
        const uint32_t uModel = declUbo(10u, "VCModelParameters");
        const uint32_t uView = declUbo(11u, "VCViewParameters");
        const uint32_t uMat = declUbo(12u, "VCMaterialParameters");
        const uint32_t uMtx = declUbo(13u, "VCMatrixListBuffer");

        const uint32_t stPerVtx = spv.typeStruct({tV4});
        spv.decorateNoArg(stPerVtx, 2u);
        spv.memberDecorate(stPerVtx, 0u, 11u, 0u);
        const uint32_t ptrOutStruct = spv.typePtr(3u, stPerVtx);
        const uint32_t ptrOutV4 = spv.typePtr(3u, tV4);
        const uint32_t varPerVtx = spv.variable(ptrOutStruct, 3u);
        iface.push_back(varPerVtx);

        const uint32_t inPosVar = spv.variable(spv.typePtr(1u, tV4), 1u);
        spv.decorate(inPosVar, 30u, 0u);
        iface.push_back(inPosVar);

        const uint32_t in1Ty = spvTypeForWidth(vin1->vecWidth);
        const uint32_t in1Var = spv.variable(spv.typePtr(1u, in1Ty), 1u);
        spv.decorate(in1Var, 30u, 1u);
        iface.push_back(in1Var);

        const uint32_t in2Ty = spvTypeForWidth(vin2->vecWidth);
        const uint32_t in2Var = spv.variable(spv.typePtr(1u, in2Ty), 1u);
        spv.decorate(in2Var, 30u, 2u);
        iface.push_back(in2Var);

        const uint32_t out0Var = spv.variable(spv.typePtr(3u, tV2), 3u);
        spv.decorate(out0Var, 30u, 0u);
        iface.push_back(out0Var);

        const uint32_t out1Ty = isQuadVs ? tV4 : (isMaskedVs ? tV2 : tV4);
        const uint32_t out1Var = spv.variable(spv.typePtr(3u, out1Ty), 3u);
        spv.decorate(out1Var, 30u, 1u);
        iface.push_back(out1Var);

        uint32_t out2Var = 0u;
        if (!isQuadVs) {
            out2Var = spv.variable(spv.typePtr(3u, tV4), 3u);
            spv.decorate(out2Var, 30u, 2u);
            iface.push_back(out2Var);
        }

        spv.addEntryPoint(0u, fnMain, "main", iface);
        auto& b = spv.body();
        spv.emit(b, 54u, {tVoid, fnMain, 0u, tFn});
        const uint32_t lblEntry = spv.nextId();
        spv.emit(b, 248u, {lblEntry});

        const uint32_t inPos = spv.nextId();
        const uint32_t in1 = spv.nextId();
        const uint32_t in2 = spv.nextId();
        spv.emit(b, 61u, {tV4, inPos, inPosVar});
        spv.emit(b, 61u, {in1Ty, in1, in1Var});
        spv.emit(b, 61u, {in2Ty, in2, in2Var});
        outLoweredOps += 3u;

        // pos = local transform; AIR#3 (font) and AIR#5 (masked) use scale=(m0.w,m0.w,1), add mat offset, and always multiply ViewProj
        const uint32_t m0 = loadUboConst(b, uModel, 0u);
        const uint32_t m0Scale = extF(b, m0, 3u);
        uint32_t lp0 = 0u, lp1 = 0u, lp2 = 0u;
        if (isQuadVs) {
            const uint32_t posXyz = spv.nextId();
            const uint32_t m0Xyz = spv.nextId();
            spv.emit(b, 79u, {tV3, posXyz, inPos, inPos, 0u, 1u, 2u});
            spv.emit(b, 79u, {tV3, m0Xyz, m0, m0, 0u, 1u, 2u});
            outLoweredOps += 2u;
            const uint32_t scaledPos = vScale(b, tV3, posXyz, m0Scale);
            const uint32_t localPos3 = fAdd(b, tV3, scaledPos, m0Xyz);
            lp0 = extF(b, localPos3, 0u);
            lp1 = extF(b, localPos3, 1u);
            lp2 = extF(b, localPos3, 2u);
        } else {
            lp0 = fAdd(b, tF32, fMul(b, tF32, extF(b, inPos, 0u), m0Scale), extF(b, m0, 0u));
            lp1 = fAdd(b, tF32, fMul(b, tF32, extF(b, inPos, 1u), m0Scale), extF(b, m0, 1u));
            const uint32_t matOff = loadUboConst(b, uMat, isFontVs ? 5u : 3u);
            lp0 = fAdd(b, tF32, lp0, extF(b, matOff, 0u));
            lp1 = fAdd(b, tF32, lp1, extF(b, matOff, 1u));
            lp2 = isFontVs ? spv.constF32(0.0f) : fAdd(b, tF32, extF(b, inPos, 2u), extF(b, m0, 2u));
        }
        const uint32_t localPos4 = makeVec4(b, lp0, lp1, lp2, spv.constF32(1.0f));

        // idx = min(bitcast<uint>(VCModelParameters[8].x), 4u)
        const uint32_t m8 = loadUboConst(b, uModel, 8u);
        const uint32_t m8x = extF(b, m8, 0u);
        const uint32_t rawIdx = spv.nextId();
        spv.emit(b, 124u, {tU32, rawIdx, m8x});
        const uint32_t clampedIdx = spv.nextId();
        spv.emit(b, 12u, {tU32, clampedIdx, glslExt, 38u, rawIdx, spv.constU32(4u)}); // UMin
        const uint32_t baseRow = spv.nextId();
        const uint32_t row1Idx = spv.nextId();
        const uint32_t row2Idx = spv.nextId();
        spv.emit(b, 132u, {tU32, baseRow, clampedIdx, spv.constU32(3u)});
        spv.emit(b, 128u, {tU32, row1Idx, baseRow, spv.constU32(1u)});
        spv.emit(b, 128u, {tU32, row2Idx, baseRow, spv.constU32(2u)});
        outLoweredOps += 5u;

        const uint32_t r0 = loadUboDyn(b, uMtx, baseRow);
        const uint32_t r1 = loadUboDyn(b, uMtx, row1Idx);
        const uint32_t r2 = loadUboDyn(b, uMtx, row2Idx);
        const uint32_t wx = fDot(b, localPos4, r0);
        const uint32_t wy = fDot(b, localPos4, r1);
        const uint32_t wz = fDot(b, localPos4, r2);
        const uint32_t worldPos = makeVec4(b, wx, wy, wz, spv.constF32(1.0f));

        uint32_t clipMetal = 0u;
        if (isQuadVs) {
            // Optional 4x4 ViewProjection when (u8(VCMaterialParameters[32]) != 0)
            const uint32_t mat2 = loadUboConst(b, uMat, 2u);
            const uint32_t mat2x = extF(b, mat2, 0u);
            const uint32_t flagWord = spv.nextId();
            const uint32_t flagByte = spv.nextId();
            const uint32_t useVp = spv.nextId();
            spv.emit(b, 124u, {tU32, flagWord, mat2x});
            spv.emit(b, 199u, {tU32, flagByte, flagWord, spv.constU32(0xFFu)});
            spv.emit(b, 171u, {tBool, useVp, flagByte, spv.constU32(0u)});
            outLoweredOps += 3u;

            const uint32_t lblVp = spv.nextId();
            const uint32_t lblNoVp = spv.nextId();
            const uint32_t lblMerge = spv.nextId();
            spv.emit(b, 247u, {lblMerge, 0u});
            spv.emit(b, 250u, {useVp, lblVp, lblNoVp});

            spv.emit(b, 248u, {lblVp});
            const uint32_t vp0 = loadUboConst(b, uView, 0u);
            const uint32_t vp1 = loadUboConst(b, uView, 1u);
            const uint32_t vp2 = loadUboConst(b, uView, 2u);
            const uint32_t vp3 = loadUboConst(b, uView, 3u);
            const uint32_t cx = fDot(b, worldPos, vp0);
            const uint32_t cy = fDot(b, worldPos, vp1);
            const uint32_t cz = fDot(b, worldPos, vp2);
            const uint32_t cw = fDot(b, worldPos, vp3);
            const uint32_t vpClip = makeVec4(b, cx, cy, cz, cw);
            spv.emit(b, 249u, {lblMerge});

            spv.emit(b, 248u, {lblNoVp});
            spv.emit(b, 249u, {lblMerge});

            spv.emit(b, 248u, {lblMerge});
            clipMetal = spv.nextId();
            spv.emit(b, 245u, {tV4, clipMetal, vpClip, lblVp, worldPos, lblNoVp});
            outLoweredOps++;
        } else {
            // AIR#3 (vs_font_sdf) and AIR#5 (vs_ui_masked) multiply ViewProj unconditionally
            const uint32_t vp0 = loadUboConst(b, uView, 0u);
            const uint32_t vp1 = loadUboConst(b, uView, 1u);
            const uint32_t vp2 = loadUboConst(b, uView, 2u);
            const uint32_t vp3 = loadUboConst(b, uView, 3u);
            const uint32_t cx = fDot(b, worldPos, vp0);
            const uint32_t cy = fDot(b, worldPos, vp1);
            const uint32_t cz = fDot(b, worldPos, vp2);
            const uint32_t cw = fDot(b, worldPos, vp3);
            clipMetal = makeVec4(b, cx, cy, cz, cw);
        }

        // Flip Y for Vulkan NDC (+Y down) so Metal ortho row1=(-1/360) aligns top-left with uv=(0,0)
        const uint32_t fx = extF(b, clipMetal, 0u);
        const uint32_t fy = fNeg(b, tF32, extF(b, clipMetal, 1u));
        const uint32_t fz = extF(b, clipMetal, 2u);
        const uint32_t fw = extF(b, clipMetal, 3u);
        const uint32_t clipVk = makeVec4(b, fx, fy, fz, fw);

        const uint32_t posPtr = spv.nextId();
        spv.emit(b, 65u, {ptrOutV4, posPtr, varPerVtx, spv.constU32(0u)});
        spv.emit(b, 62u, {posPtr, clipVk});
        outLoweredOps += 2u;

        // UV transform: AIR#3 (vs_font_sdf) uses m14 for UV (in2); quad/masked use m10 for UV (in1)
        const uint32_t uvVec = loadUboConst(b, uModel, isFontVs ? 14u : 10u);
        const uint32_t uvScale = spv.nextId();
        const uint32_t uvOff = spv.nextId();
        spv.emit(b, 79u, {tV2, uvScale, uvVec, uvVec, 0u, 1u});
        spv.emit(b, 79u, {tV2, uvOff, uvVec, uvVec, 2u, 3u});
        outLoweredOps += 2u;

        const uint32_t rawUv = isFontVs ? in2 : in1;
        const uint32_t uv0 = fAdd(b, tV2, fMul(b, tV2, rawUv, uvScale), uvOff);
        spv.emit(b, 62u, {out0Var, uv0});
        outLoweredOps++;

        if (isQuadVs) {
            spv.emit(b, 62u, {out1Var, in2});
            outLoweredOps++;
        } else if (isMaskedVs) {
            const uint32_t m12 = loadUboConst(b, uModel, 12u);
            const uint32_t uv1S = spv.nextId();
            const uint32_t uv1O = spv.nextId();
            spv.emit(b, 79u, {tV2, uv1S, m12, m12, 0u, 1u});
            spv.emit(b, 79u, {tV2, uv1O, m12, m12, 2u, 3u});
            outLoweredOps += 2u;
            const uint32_t uv1 = fAdd(b, tV2, fMul(b, tV2, rawUv, uv1S), uv1O);
            spv.emit(b, 62u, {out1Var, uv1});
            spv.emit(b, 62u, {out2Var, in2});
            outLoweredOps += 2u;
        } else { // isFontVs (AIR#3): out1=(mat1.xy*localPos.xy+mat1.zw, 0, 0), out2=vec4(m10.xy,m12.xy)*in1+vec4(m10.zw,m12.zw)
            const uint32_t mat1 = loadUboConst(b, uMat, 1u);
            const uint32_t p1x = fAdd(b, tF32, fMul(b, tF32, extF(b, mat1, 0u), lp0), extF(b, mat1, 2u));
            const uint32_t p1y = fAdd(b, tF32, fMul(b, tF32, extF(b, mat1, 1u), lp1), extF(b, mat1, 3u));
            const uint32_t c0 = spv.constF32(0.0f);
            const uint32_t out1Val = makeVec4(b, p1x, p1y, c0, c0);
            spv.emit(b, 62u, {out1Var, out1Val});

            const uint32_t m10 = loadUboConst(b, uModel, 10u);
            const uint32_t m12 = loadUboConst(b, uModel, 12u);
            const uint32_t maskS = makeVec4(b, extF(b, m10, 0u), extF(b, m10, 1u), extF(b, m12, 0u), extF(b, m12, 1u));
            const uint32_t maskO = makeVec4(b, extF(b, m10, 2u), extF(b, m10, 3u), extF(b, m12, 2u), extF(b, m12, 3u));
            const uint32_t out2Val = fAdd(b, tV4, fMul(b, tV4, in1, maskS), maskO);
            spv.emit(b, 62u, {out2Var, out2Val});
            outLoweredOps += 2u;
        }

        spv.emit(b, 253u, {});
        spv.emit(b, 56u, {});
        return spv.finalize();
    }

    // --- FRAGMENT SHADERS ---
    if (ir.stage == "fragment" && hasBufAt(12)) {
        const uint32_t numIn = countKind("fin");
        const uint32_t numTex = countKind("tex");
        const uint32_t numSamp = countKind("samp");
        const bool isQuadFs = (numIn == 2u && numTex == 1u && numSamp >= 1u);
        const bool isMaskedFs = (numIn == 3u && numTex == 1u && numSamp >= 1u);
        const bool isFontFs = (numIn == 3u && numTex >= 2u && numSamp >= 2u);
        if (!isQuadFs && !isMaskedFs && !isFontFs) return {};

        outProfileName = isFontFs ? "fs_font_sdf" : (isMaskedFs ? "fs_ui_masked" : "fs_quad_tex");

        std::vector<uint32_t> iface;
        const uint32_t uMat = declUbo(12u, "VCMaterialParameters");

        const uint32_t outColor = spv.variable(spv.typePtr(3u, tV4), 3u);
        spv.decorate(outColor, 30u, 0u);
        iface.push_back(outColor);

        const uint32_t in0Var = spv.variable(spv.typePtr(1u, tV2), 1u);
        spv.decorate(in0Var, 30u, 0u);
        iface.push_back(in0Var);

        const uint32_t in1Ty = isMaskedFs ? tV2 : tV4;
        const uint32_t in1Var = spv.variable(spv.typePtr(1u, in1Ty), 1u);
        spv.decorate(in1Var, 30u, 1u);
        iface.push_back(in1Var);

        uint32_t in2Var = 0u;
        if (!isQuadFs) {
            in2Var = spv.variable(spv.typePtr(1u, tV4), 1u);
            spv.decorate(in2Var, 30u, 2u);
            iface.push_back(in2Var);
        }

        const uint32_t img2DTy = spv.typeImage2D(tF32);
        const uint32_t samplerTy = spv.typeSampler();
        const uint32_t sampledImgTy = spv.typeSampledImage(img2DTy);
        const uint32_t ptrImg = spv.typePtr(0u, img2DTy);
        const uint32_t ptrSamp = spv.typePtr(0u, samplerTy);

        const uint32_t tex0Var = spv.variable(ptrImg, 0u);
        spv.decorate(tex0Var, 34u, 0u);
        spv.decorate(tex0Var, 33u, 0u);
        const uint32_t samp0Var = spv.variable(ptrSamp, 0u);
        spv.decorate(samp0Var, 34u, 0u);
        spv.decorate(samp0Var, 33u, 16u);

        uint32_t tex1Var = 0u, samp1Var = 0u;
        if (isFontFs) {
            tex1Var = spv.variable(ptrImg, 0u);
            spv.decorate(tex1Var, 34u, 0u);
            spv.decorate(tex1Var, 33u, 1u);
            samp1Var = spv.variable(ptrSamp, 0u);
            spv.decorate(samp1Var, 34u, 0u);
            spv.decorate(samp1Var, 33u, 17u);
        }

        spv.addEntryPoint(4u, fnMain, "main", iface);
        spv.addExecutionMode(fnMain, 7u); // OriginUpperLeft

        auto& b = spv.body();
        spv.emit(b, 54u, {tVoid, fnMain, 0u, tFn});
        const uint32_t lblEntry = spv.nextId();
        spv.emit(b, 248u, {lblEntry});

        const uint32_t uv0 = spv.nextId();
        const uint32_t in1 = spv.nextId();
        spv.emit(b, 61u, {tV2, uv0, in0Var});
        spv.emit(b, 61u, {in1Ty, in1, in1Var});
        outLoweredOps += 2u;

        uint32_t in2 = 0u;
        if (!isQuadFs) {
            in2 = spv.nextId();
            spv.emit(b, 61u, {tV4, in2, in2Var});
            outLoweredOps++;
        }

        auto sample2D = [&](uint32_t tv, uint32_t sv, uint32_t coord) -> uint32_t {
            const uint32_t ldImg = spv.nextId();
            const uint32_t ldSamp = spv.nextId();
            const uint32_t comb = spv.nextId();
            const uint32_t smp = spv.nextId();
            spv.emit(b, 61u, {img2DTy, ldImg, tv});
            spv.emit(b, 61u, {samplerTy, ldSamp, sv});
            spv.emit(b, 86u, {sampledImgTy, comb, ldImg, ldSamp});
            spv.emit(b, 87u, {tV4, smp, comb, coord});
            outLoweredOps += 4u;
            return smp;
        };

        if (isQuadFs) {
            // c = (mat[0] * COLOR0) * texture(Texture, samp0, TEXCOORD0) + mat[1]
            const uint32_t matCol = loadUboConst(b, uMat, 0u);
            const uint32_t matAdd = loadUboConst(b, uMat, 1u);
            const uint32_t mat2 = loadUboConst(b, uMat, 2u);
            const uint32_t texel = sample2D(tex0Var, samp0Var, uv0);
            const uint32_t tinted = fMul(b, tV4, matCol, in1);
            const uint32_t prod = fMul(b, tV4, tinted, texel);
            const uint32_t baseCol = fAdd(b, tV4, prod, matAdd);

            // Optional sRGB decode if (u8(VCMaterialParameters[36]) != 0)
            const uint32_t mat2y = extF(b, mat2, 1u);
            const uint32_t fWord = spv.nextId();
            const uint32_t fByte = spv.nextId();
            const uint32_t doSrgb = spv.nextId();
            spv.emit(b, 124u, {tU32, fWord, mat2y});
            spv.emit(b, 199u, {tU32, fByte, fWord, spv.constU32(0xFFu)});
            spv.emit(b, 171u, {tBool, doSrgb, fByte, spv.constU32(0u)});
            outLoweredOps += 3u;

            const uint32_t lblSrgb = spv.nextId();
            const uint32_t lblLin = spv.nextId();
            const uint32_t lblDone = spv.nextId();
            spv.emit(b, 247u, {lblDone, 0u});
            spv.emit(b, 250u, {doSrgb, lblSrgb, lblLin});

            spv.emit(b, 248u, {lblSrgb});
            const uint32_t rgb = spv.nextId();
            spv.emit(b, 79u, {tV3, rgb, baseCol, baseCol, 0u, 1u, 2u});
            const uint32_t shifted = fAdd(b, tV3, rgb, spv.constVec(3u, 0.055f, 0.055f, 0.055f, 0.0f));
            const uint32_t norm = fMul(b, tV3, shifted, spv.constVec(3u, 0.947867f, 0.947867f, 0.947867f, 0.0f));
            const uint32_t absN = spv.nextId();
            spv.emit(b, 12u, {tV3, absN, glslExt, 4u, norm}); // FAbs
            const uint32_t safeN = spv.nextId();
            spv.emit(b, 12u, {tV3, safeN, glslExt, 40u, absN, spv.constVec(3u, 1e-6f, 1e-6f, 1e-6f, 0.0f)}); // FMax
            const uint32_t decRgb = spv.nextId();
            spv.emit(b, 12u, {tV3, decRgb, glslExt, 26u, safeN, spv.constVec(3u, 2.4f, 2.4f, 2.4f, 0.0f)}); // Pow
            const uint32_t decCol = makeVec4(b, extF(b, decRgb, 0u), extF(b, decRgb, 1u), extF(b, decRgb, 2u), extF(b, baseCol, 3u));
            outLoweredOps += 4u;
            spv.emit(b, 249u, {lblDone});

            spv.emit(b, 248u, {lblLin});
            spv.emit(b, 249u, {lblDone});

            spv.emit(b, 248u, {lblDone});
            const uint32_t finalCol = spv.nextId();
            spv.emit(b, 245u, {tV4, finalCol, decCol, lblSrgb, baseCol, lblLin});
            spv.emit(b, 62u, {outColor, finalCol});
            outLoweredOps += 2u;
        } else if (isMaskedFs) {
            const uint32_t mat4 = loadUboConst(b, uMat, 4u);
            const uint32_t clipEn = spv.nextId();
            spv.emit(b, 186u, {tBool, clipEn, extF(b, mat4, 0u), spv.constF32(0.5f)});
            const uint32_t lblChk = spv.nextId();
            const uint32_t lblAfter = spv.nextId();
            spv.emit(b, 247u, {lblAfter, 0u});
            spv.emit(b, 250u, {clipEn, lblChk, lblAfter});
            spv.emit(b, 248u, {lblChk});
            emitClipDiscard(b, extF(b, in1, 0u), extF(b, in1, 1u));
            spv.emit(b, 249u, {lblAfter});
            spv.emit(b, 248u, {lblAfter});

            const uint32_t texel = sample2D(tex0Var, samp0Var, uv0);
            const uint32_t baseCol = fMul(b, tV4, texel, in2);
            const uint32_t mat1 = loadUboConst(b, uMat, 1u);
            const uint32_t usePow = spv.nextId();
            spv.emit(b, 186u, {tBool, usePow, extF(b, mat1, 0u), spv.constF32(0.001f)});
            const uint32_t lblPow = spv.nextId();
            const uint32_t lblRaw = spv.nextId();
            const uint32_t lblDone = spv.nextId();
            spv.emit(b, 247u, {lblDone, 0u});
            spv.emit(b, 250u, {usePow, lblPow, lblRaw});

            spv.emit(b, 248u, {lblPow});
            const uint32_t absC = spv.nextId();
            const uint32_t safeC = spv.nextId();
            const uint32_t powC = spv.nextId();
            spv.emit(b, 12u, {tV4, absC, glslExt, 4u, baseCol});
            spv.emit(b, 12u, {tV4, safeC, glslExt, 40u, absC, spv.constVec4(1e-6f, 1e-6f, 1e-6f, 1e-6f)});
            spv.emit(b, 12u, {tV4, powC, glslExt, 26u, safeC, mat1});
            outLoweredOps += 3u;
            spv.emit(b, 249u, {lblDone});

            spv.emit(b, 248u, {lblRaw});
            spv.emit(b, 249u, {lblDone});

            spv.emit(b, 248u, {lblDone});
            const uint32_t finalCol = spv.nextId();
            spv.emit(b, 245u, {tV4, finalCol, powC, lblPow, baseCol, lblRaw});
            spv.emit(b, 62u, {outColor, finalCol});
            outLoweredOps += 2u;
        } else { // isFontFs
            const uint32_t mat5 = loadUboConst(b, uMat, 5u);
            const uint32_t clipEn = spv.nextId();
            spv.emit(b, 186u, {tBool, clipEn, extF(b, mat5, 2u), spv.constF32(0.5f)});
            const uint32_t lblChk = spv.nextId();
            const uint32_t lblAfter = spv.nextId();
            spv.emit(b, 247u, {lblAfter, 0u});
            spv.emit(b, 250u, {clipEn, lblChk, lblAfter});
            spv.emit(b, 248u, {lblChk});
            emitClipDiscard(b, extF(b, in1, 2u), extF(b, in1, 3u));
            spv.emit(b, 249u, {lblAfter});
            spv.emit(b, 248u, {lblAfter});

            const uint32_t mat0 = loadUboConst(b, uMat, 0u);
            const uint32_t mat4 = loadUboConst(b, uMat, 4u);
            const uint32_t mat6 = loadUboConst(b, uMat, 6u);
            const uint32_t patUv = spv.nextId();
            spv.emit(b, 80u, {tV2, patUv, extF(b, in1, 0u), extF(b, in1, 1u)});
            outLoweredOps++;
            const uint32_t fTex = sample2D(tex0Var, samp0Var, uv0);
            const uint32_t pTex = sample2D(tex1Var, samp1Var, patUv);
            const uint32_t d = fDot(b, fTex, in2);
            const uint32_t d2 = fMul(b, tF32, d, spv.constF32(2.0f));
            const uint32_t tVal = spv.nextId();
            spv.emit(b, 12u, {tF32, tVal, glslExt, 43u, d2, spv.constF32(0.0f), spv.constF32(1.0f)}); // FClamp
            const uint32_t tSq = fMul(b, tF32, tVal, tVal);
            const uint32_t twoT = fMul(b, tF32, tVal, spv.constF32(2.0f));
            const uint32_t threeMinus2T = fSub(b, tF32, spv.constF32(3.0f), twoT);
            const uint32_t smAlpha = fMul(b, tF32, fMul(b, tF32, tSq, d), threeMinus2T);
            const uint32_t c1 = spv.constF32(1.0f);
            const uint32_t m0r = extF(b, mat0, 0u);
            const uint32_t m0g = extF(b, mat0, 1u);
            const uint32_t m0b = extF(b, mat0, 2u);
            const uint32_t mixR = fAdd(b, tF32, m0r, fMul(b, tF32, fSub(b, tF32, c1, m0r), d));
            const uint32_t mixG = fAdd(b, tF32, m0g, fMul(b, tF32, fSub(b, tF32, c1, m0g), d));
            const uint32_t mixB = fAdd(b, tF32, m0b, fMul(b, tF32, fSub(b, tF32, c1, m0b), d));
            const uint32_t baseCol = makeVec4(b, mixR, mixG, mixB, smAlpha);
            const uint32_t patCol = fMul(b, tV4, baseCol, pTex);
            const uint32_t mat4Col = fMul(b, tV4, patCol, mat4);
            const uint32_t m6y = extF(b, mat6, 1u);
            const uint32_t fadeCol = makeVec4(b, m6y, m6y, m6y, c1);
            const uint32_t finalCol = fMul(b, tV4, mat4Col, fadeCol);
            spv.emit(b, 62u, {outColor, finalCol});
            outLoweredOps += 2u;
        }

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
    AirModuleIr ir = parseAirModuleIr(bitcodeData, bitcodeSize, entryHint);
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

    // Assign collision-free Vulkan DescriptorSet 0 bindings and format compact summary
    if (!ir.bindings.empty()) {
        res.bindSummary = assignVkBindingsAndFormat(ir);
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

    res.decodedIrDump = decodeAirBodyDump(ir, res.decodedInstCount);

    std::string loweredProfile;
    if (ir.stage == "vertex" || ir.stage == "fragment") {
        res.spirvWords = tryBuildLoweredStageSpirv(ir, res.argCount, res.loweredInstCount, loweredProfile);
    }
    if (!res.spirvWords.empty() && res.loweredInstCount > 0u) {
        res.bindingsProvisional = ir.bindings.empty();
        res.bodyLowered = true;
        res.compiledOk = true;
        res.error = "lowered=" + loweredProfile;
        return res;
    }

    // Fallback: binding-accurate diagnostic module (honest bodyLowered=false)
    if (ir.stage == "vertex" || ir.stage == "fragment") {
        res.spirvWords = buildDiagnosticStageSpirv(ir, res.argCount);
    }

    res.bindingsProvisional = ir.bindings.empty();
    res.bodyLowered = false;
    res.compiledOk = false;
    if (res.spirvWords.empty()) {
        res.error = "unsupported AIR stage (" + res.stage + ") for SPIR-V emit";
    } else {
        res.error = "binding-accurate diag SPIR-V; unmatched shader profile";
    }
    return res;
}

} // namespace loko2k
