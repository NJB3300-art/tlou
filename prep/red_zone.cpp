// gow3_pc/scripts/red_zone.py and red_zone_table.py in C++, on Zydis instead of iced-x86
// (GPL-2.0-or-later, like the script: from HayatoG/tlou_pc 2bba8a6, after shadPS4's static guest
// red-zone protection, src/core/cpu_patches.cpp).
//
// PS4 code keeps data in the 128 bytes below rsp (the SysV red zone); Windows writes its exception
// frame right there when a guest thread faults on a tracked page. Every faultable instruction where
// the red zone is live moves out of line into a stub that runs it 128 bytes lower. The analysis,
// its order and its output format follow the script step by step (the comments there explain each
// rule); only the ISA emulation is left out (the console's Zen 2 has every instruction).
// The stubs are re-encoded by Zydis, then decoded again and compared with the original
// instructions: a stub that would not do the same thing is not used.
#include "tlou_prep.h"
#include "x86_facts.h"

#include <algorithm>
#include <bitset>
#include <cstring>
#include <map>
#include <set>

namespace tlouprep {
namespace {

using x86::Access;
using x86::Flow;
using x86::Insn;

constexpr int kRedZone = 128, kAbove = 4096, kBits = kRedZone + kAbove;
constexpr int kNear = 5, kShort = 2;
constexpr uint64_t kPage = 4096;
constexpr uint32_t kVersion = 1;
using Bits = std::bitset<kBits>;

const Bits& RzMask() {
    static const Bits m = [] {
        Bits b;
        for (int i = 0; i < kRedZone; i++) b.set(i);
        return b;
    }();
    return m;
}

Bits Mask(int64_t lo, int64_t hi) {
    lo = std::max<int64_t>(lo, -kRedZone), hi = std::min<int64_t>(hi, kAbove);
    Bits b;
    for (int64_t i = lo; i < hi; i++) b.set(size_t(i + kRedZone));
    return b;
}

Bits Translate(const Bits& mask, int64_t delta) {
    if (delta >= 0) return delta >= kBits ? Bits() : mask << size_t(delta);
    return -delta >= kBits ? Bits() : mask >> size_t(-delta);
}

bool Terminator(Flow f) {
    return f == Flow::UnconditionalBranch || f == Flow::IndirectBranch || f == Flow::Return || f == Flow::Interrupt ||
           f == Flow::Exception;
}

struct Op {
    Insn x;
    uint64_t ip = 0, end = 0;
    Bits use, dfn, live;
    bool faultable = false, uses_sp = false, sp_unknown = false, rz = false, unmodeled = false;
    bool has_delta = false;
    int64_t delta = 0;
    Flow flow = Flow::Next;
    uint64_t target = 0;
    std::vector<uint64_t> successors;
};

Op Describe(const Insn& x) {
    Op op;
    op.x = x, op.ip = x.ip, op.end = x.end();
    op.flow = x86::FlowOf(x);
    op.uses_sp = x86::UsesRsp(x);
    const bool writes_sp = x86::WritesReg(x, ZYDIS_REGISTER_RSP);
    op.faultable = x86::Faultable(x);
    if (x.ins.operand_count_visible &&
        (op.flow == Flow::UnconditionalBranch || op.flow == Flow::ConditionalBranch || op.flow == Flow::Call))
        op.target = x86::BranchTarget(x);
    const ZydisMnemonic m = x.ins.mnemonic;
    const int count = x86::OpCount(x);
    bool explicit_sp = false;
    for (int i = 0; i < count; i++)
        explicit_sp |= x.op[i].type == ZYDIS_OPERAND_TYPE_REGISTER && x86::Full(x.op[i].reg.value) == ZYDIS_REGISTER_RSP;
    const auto* mem = x86::MemoryOperand(x);
    const bool op0_rsp = count && x.op[0].type == ZYDIS_OPERAND_TYPE_REGISTER && x.op[0].reg.value == ZYDIS_REGISTER_RSP;
    if (op.flow == Flow::Call || op.flow == Flow::IndirectCall || op.flow == Flow::Return) {
        // a call returns with rsp unchanged; ret ends the path
    } else if ((m == ZYDIS_MNEMONIC_ADD || m == ZYDIS_MNEMONIC_SUB) && count == 2 && op0_rsp &&
               x.op[1].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) {
        const int64_t imm = x.op[1].imm.value.s;
        op.has_delta = true, op.delta = m == ZYDIS_MNEMONIC_ADD ? imm : -imm;
    } else if (m == ZYDIS_MNEMONIC_LEA && op0_rsp && mem && mem->mem.base == ZYDIS_REGISTER_RSP &&
               mem->mem.index == ZYDIS_REGISTER_NONE) {
        op.has_delta = true, op.delta = mem->mem.disp.value;
    } else if (const auto inc = x86::StackIncrement(x); inc && *inc && !explicit_sp && m != ZYDIS_MNEMONIC_ENTER &&
                                                        m != ZYDIS_MNEMONIC_LEAVE) {
        op.has_delta = true, op.delta = *inc;
    } else if (writes_sp) {
        op.sp_unknown = true;
    }
    for (int i = 0; i < count; i++) {
        const auto& o = x.op[i];
        if (o.type != ZYDIS_OPERAND_TYPE_MEMORY || x86::Full(o.mem.base) != ZYDIS_REGISTER_RSP) continue;
        const int64_t disp = o.mem.disp.value;
        if (m == ZYDIS_MNEMONIC_LEA) {
            if (!op.has_delta && disp < 0) op.rz = op.unmodeled = true;   // a pointer into the red zone
            continue;
        }
        if (disp < 0) op.rz = true;
        if (o.mem.index != ZYDIS_REGISTER_NONE) {
            op.unmodeled |= disp < kAbove;   // any byte near rsp
            continue;
        }
        const int size = std::max(o.size / 8, 1);
        const Bits bits = Mask(disp, disp + size);
        const Access a = x86::AccessOf(x, o);
        if (x86::Reads(a)) op.use |= bits;
        if (x86::Writes(a)) op.dfn |= bits;
    }
    return op;
}

struct Function {
    uint64_t start = 0, end = 0;
    std::map<uint64_t, Op> ops;
    std::set<uint64_t> targets;
    std::map<uint64_t, std::vector<uint64_t>> tables;
    std::set<uint64_t> indirect;
    bool uses_red_zone = false, conservative = false;

    const Op* Get(uint64_t ip) const {
        const auto it = ops.find(ip);
        return it == ops.end() ? nullptr : &it->second;
    }
    const Op* Previous(uint64_t ip) const {
        for (uint64_t length = 1; length < 16 && length <= ip; length++) {
            const Op* op = Get(ip - length);
            if (op && op->end == ip) return op;
        }
        return nullptr;
    }
    bool UnresolvedIndirect() const {
        for (uint64_t ip : indirect)
            if (!tables.count(ip)) return true;
        return false;
    }
};

bool Writes(const Op& op, ZydisRegister reg) { return x86::WritesReg(op.x, reg); }

std::optional<std::vector<uint64_t>> ResolveJumpTable(const Function& f, const Op& jmp, const Bytes& image) {
    const Insn& ins = jmp.x;
    if (x86::OpCount(ins) != 1 || ins.op[0].type != ZYDIS_OPERAND_TYPE_REGISTER) return std::nullopt;
    const ZydisRegister target_reg = x86::Full(ins.op[0].reg.value);
    const Op* cursor = &jmp;
    const Op* add = nullptr;
    for (int i = 0; i < 5; i++) {
        const Op* prev = f.Previous(cursor->ip);
        if (!prev) return std::nullopt;
        const Insn& p = prev->x;
        if (p.ins.mnemonic == ZYDIS_MNEMONIC_ADD && x86::OpCount(p) >= 2 && p.op[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
            x86::Full(p.op[0].reg.value) == target_reg && p.op[1].type == ZYDIS_OPERAND_TYPE_REGISTER) {
            add = prev;
            break;
        }
        if (Writes(*prev, target_reg) || Terminator(prev->flow)) return std::nullopt;
        cursor = prev;
    }
    if (!add) return std::nullopt;
    const ZydisRegister table_reg = x86::Full(add->x.op[1].reg.value);
    const Op* load = f.Previous(add->ip);
    if (!load) return std::nullopt;
    const Insn& li = load->x;
    const auto* lm = x86::MemoryOperand(li);
    if (li.ins.mnemonic != ZYDIS_MNEMONIC_MOVSXD || x86::OpCount(li) < 2 || li.op[0].type != ZYDIS_OPERAND_TYPE_REGISTER ||
        x86::Full(li.op[0].reg.value) != target_reg || li.op[1].type != ZYDIS_OPERAND_TYPE_MEMORY || !lm ||
        x86::Full(lm->mem.base) != table_reg || lm->mem.index == ZYDIS_REGISTER_NONE || lm->mem.scale != 4)
        return std::nullopt;
    const ZydisRegister index_reg = x86::Full(lm->mem.index);
    int64_t size = 0;
    uint64_t guarded = 0;
    bool have_size = false;
    cursor = load;
    for (int i = 0; i < 64; i++) {
        const Op* prev = f.Previous(cursor->ip);
        if (!prev) break;
        const Insn& p = prev->x;
        const auto imm = x86::CmpImmediate(p);
        if (p.ins.mnemonic == ZYDIS_MNEMONIC_CMP && p.op[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
            x86::Full(p.op[0].reg.value) == index_reg && imm) {
            const Op* branch = f.Get(prev->end);
            while (branch && branch->flow == Flow::Next && !x86::RflagsModified(branch->x)) branch = f.Get(branch->end);
            const int64_t bound = *imm;
            if (!branch || bound < 0) return std::nullopt;
            if (branch->x.ins.mnemonic == ZYDIS_MNEMONIC_JNBE) size = bound + 1;
            else if (branch->x.ins.mnemonic == ZYDIS_MNEMONIC_JNB) size = bound;
            else return std::nullopt;
            guarded = branch->end;
            have_size = true;
            break;
        }
        if (Writes(*prev, index_reg)) return std::nullopt;
        cursor = prev;
    }
    if (!have_size || !size || size > 4096) return std::nullopt;
    for (uint64_t t : f.targets)
        if (guarded <= t && t <= jmp.ip) return std::nullopt;
    std::set<uint64_t> candidates;
    cursor = load;
    for (int i = 0; i < 64; i++) {
        const Op* prev = f.Previous(cursor->ip);
        if (!prev) break;
        if (Writes(*prev, table_reg)) {
            if (prev->x.ins.mnemonic == ZYDIS_MNEMONIC_LEA)
                if (const auto a = x86::RipRelAddress(prev->x)) candidates.insert(*a);
            break;
        }
        cursor = prev;
    }
    if (candidates.empty()) {
        for (const auto& [ip, op] : f.ops) {
            const Insn& p = op.x;
            if (op.ip < jmp.ip && p.ins.mnemonic == ZYDIS_MNEMONIC_LEA && p.op[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
                x86::Full(p.op[0].reg.value) == table_reg)
                if (const auto a = x86::RipRelAddress(p)) candidates.insert(*a);
        }
    }
    std::optional<std::vector<uint64_t>> resolved;
    for (uint64_t table : candidates) {
        if (int64_t(table) < 0 || table + 4 * uint64_t(size) > image.size()) continue;
        std::set<uint64_t> targets;
        for (int64_t i = 0; i < size; i++) {
            int32_t e;
            std::memcpy(&e, image.data() + table + 4 * i, 4);
            targets.insert(uint64_t(int64_t(table) + e));
        }
        bool inside = true;
        for (uint64_t t : targets) inside &= f.start <= t && t < f.end;
        if (!inside) continue;
        if (resolved) return std::nullopt;
        resolved = std::vector<uint64_t>(targets.begin(), targets.end());
    }
    return resolved;
}

Function DecodeFunction(const Bytes& image, uint64_t start, uint64_t end) {
    Function f;
    f.start = start, f.end = end;
    std::vector<uint64_t> work = {start};
    while (true) {
        while (!work.empty()) {
            uint64_t ip = work.back();
            work.pop_back();
            while (start <= ip && ip < end && !f.ops.count(ip)) {
                Insn x;
                if (!x86::Decode(image.data() + ip, size_t(end - ip), ip, x)) {
                    f.conservative = true;
                    break;
                }
                Op& op = f.ops.emplace(ip, Describe(x)).first->second;
                f.uses_red_zone |= op.rz;
                f.conservative |= op.unmodeled;
                if (op.target && start <= op.target && op.target < end) f.targets.insert(op.target);
                if (op.flow == Flow::ConditionalBranch) {
                    if (op.target && start <= op.target && op.target < end) work.push_back(op.target);
                } else if (Terminator(op.flow)) {
                    if (op.flow == Flow::UnconditionalBranch && start <= op.target && op.target < end) work.push_back(op.target);
                    else if (op.flow == Flow::IndirectBranch) f.indirect.insert(ip);
                    break;
                }
                ip = op.end;
            }
        }
        bool found = false;
        std::vector<uint64_t> pending;
        for (uint64_t jmp : f.indirect)
            if (!f.tables.count(jmp)) pending.push_back(jmp);
        for (uint64_t jmp : pending) {
            const auto targets = ResolveJumpTable(f, f.ops.at(jmp), image);
            if (!targets) continue;
            f.tables[jmp] = *targets;
            for (uint64_t t : *targets) {
                f.targets.insert(t);
                if (!f.ops.count(t)) work.push_back(t), found = true;
            }
        }
        if (!found) break;
    }
    if (f.UnresolvedIndirect()) f.conservative = true;
    for (uint64_t t : f.targets)
        if (!f.ops.count(t)) f.conservative = true;   // a branch into the middle of an instruction
    return f;
}

void Liveness(Function& f) {
    if (f.conservative) {
        for (auto& [ip, op] : f.ops) op.live.set();
        return;
    }
    std::vector<Op*> ops;
    for (auto& [ip, op] : f.ops) {
        ops.push_back(&op);
        if (op.flow == Flow::ConditionalBranch) op.successors = {op.end, op.target};
        else if (op.flow == Flow::UnconditionalBranch) op.successors = {op.target};
        else if (op.flow == Flow::IndirectBranch) {
            const auto it = f.tables.find(op.ip);
            op.successors = it == f.tables.end() ? std::vector<uint64_t>{} : it->second;
        } else if (Terminator(op.flow)) op.successors.clear();
        else op.successors = {op.end};
    }
    bool changed = true;
    while (changed) {
        changed = false;
        for (auto it = ops.rbegin(); it != ops.rend(); ++it) {
            Op& op = **it;
            Bits out;
            for (uint64_t s : op.successors) {
                const auto found = f.ops.find(s);
                if (found != f.ops.end()) out |= found->second.live;
            }
            if (op.has_delta) out = Translate(out, op.delta);
            else if (op.sp_unknown && out.any()) out.set();   // rsp moves by an unknown amount
            const Bits now = op.use | (out & ~op.dfn);
            if (now != op.live) {
                op.live = now;
                changed = true;
            }
        }
    }
}

bool PlainNeighbour(const Op& op) {
    if (op.flow == Flow::Call || op.flow == Flow::IndirectCall || op.flow == Flow::XbeginXabortXend) return false;
    return !x86::FsGsPrefix(op.x);
}

// ---- re-encoding ----

bool SameOperand(const Insn& a, const ZydisDecodedOperand& p, const Insn& b, const ZydisDecodedOperand& q) {
    if (p.type != q.type) return false;
    switch (p.type) {
    case ZYDIS_OPERAND_TYPE_REGISTER:
        return p.reg.value == q.reg.value;
    case ZYDIS_OPERAND_TYPE_MEMORY: {
        if (p.mem.type != q.mem.type || p.mem.base != q.mem.base || p.mem.index != q.mem.index ||
            p.mem.segment != q.mem.segment || p.size != q.size)
            return false;
        if (p.mem.index != ZYDIS_REGISTER_NONE && p.mem.scale != q.mem.scale) return false;
        if (p.mem.base == ZYDIS_REGISTER_RIP || p.mem.base == ZYDIS_REGISTER_EIP) {
            ZyanU64 x = 0, y = 0;
            return ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&a.ins, &p, a.ip, &x)) &&
                   ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&b.ins, &q, b.ip, &y)) && x == y;
        }
        return p.mem.disp.value == q.mem.disp.value;
    }
    case ZYDIS_OPERAND_TYPE_IMMEDIATE:
        if (p.imm.is_relative != q.imm.is_relative) return false;
        if (p.imm.is_relative) {
            ZyanU64 x = 0, y = 0;
            return ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&a.ins, &p, a.ip, &x)) &&
                   ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&b.ins, &q, b.ip, &y)) && x == y;
        }
        return p.imm.value.u == q.imm.value.u;
    case ZYDIS_OPERAND_TYPE_POINTER:
        return p.ptr.segment == q.ptr.segment && p.ptr.offset == q.ptr.offset;
    default:
        return true;
    }
}

// The same instruction (mnemonic, prefixes that change what it does, visible operands).
bool SameInstruction(const Insn& a, const Insn& b) {
    constexpr ZydisInstructionAttributes kept = ZYDIS_ATTRIB_HAS_LOCK | ZYDIS_ATTRIB_HAS_REP | ZYDIS_ATTRIB_HAS_REPE |
                                                ZYDIS_ATTRIB_HAS_REPNE | ZYDIS_ATTRIB_HAS_SEGMENT_FS |
                                                ZYDIS_ATTRIB_HAS_SEGMENT_GS;
    if (a.ins.mnemonic != b.ins.mnemonic || a.ins.operand_count_visible != b.ins.operand_count_visible ||
        a.ins.operand_width != b.ins.operand_width || a.ins.address_width != b.ins.address_width ||
        (a.ins.attributes & kept) != (b.ins.attributes & kept))
        return false;
    if (a.ins.encoding == ZYDIS_INSTRUCTION_ENCODING_EVEX || b.ins.encoding == ZYDIS_INSTRUCTION_ENCODING_EVEX) {
        if (a.ins.avx.mask.mode != b.ins.avx.mask.mode || a.ins.avx.broadcast.mode != b.ins.avx.broadcast.mode ||
            a.ins.avx.rounding.mode != b.ins.avx.rounding.mode || a.ins.avx.has_sae != b.ins.avx.has_sae)
            return false;
    }
    for (int i = 0; i < a.ins.operand_count_visible; i++)
        if (!SameOperand(a, a.op[i], b, b.op[i])) return false;
    return true;
}

bool PositionDependent(const Insn& x) {
    for (int i = 0; i < x.ins.operand_count_visible; i++) {
        const auto& o = x.op[i];
        if (o.type == ZYDIS_OPERAND_TYPE_IMMEDIATE && o.imm.is_relative) return true;
        if (o.type == ZYDIS_OPERAND_TYPE_MEMORY && (o.mem.base == ZYDIS_REGISTER_RIP || o.mem.base == ZYDIS_REGISTER_EIP))
            return true;
    }
    return false;
}

// `x` (its original bytes `original`) for `at`: the same bytes when nothing in it depends on where
// it runs, else encoded again by Zydis with its targets kept; false when that cannot be done (or
// the result would not be the same instruction).
bool Encode(const Insn& x, const uint8_t* original, uint64_t at, Bytes& out) {
    if (!PositionDependent(x)) {
        out.insert(out.end(), original, original + x.ins.length);
        return true;
    }
    ZydisEncoderRequest req;
    if (!ZYAN_SUCCESS(ZydisEncoderDecodedInstructionToEncoderRequest(&x.ins, x.op, x.ins.operand_count_visible, &req)))
        return false;
    for (int i = 0; i < x.ins.operand_count_visible; i++) {
        const auto& o = x.op[i];
        auto& r = req.operands[i];
        if (o.type == ZYDIS_OPERAND_TYPE_IMMEDIATE && o.imm.is_relative) {
            ZyanU64 target = 0;
            if (!ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&x.ins, &o, x.ip, &target))) return false;
            r.imm.u = target;
            req.branch_type = ZYDIS_BRANCH_TYPE_NONE;
            req.branch_width = ZYDIS_BRANCH_WIDTH_NONE;
        } else if (o.type == ZYDIS_OPERAND_TYPE_MEMORY && (o.mem.base == ZYDIS_REGISTER_RIP || o.mem.base == ZYDIS_REGISTER_EIP)) {
            ZyanU64 address = 0;
            if (!ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&x.ins, &o, x.ip, &address))) return false;
            r.mem.displacement = ZyanI64(address);
        }
    }
    uint8_t buffer[ZYDIS_MAX_INSTRUCTION_LENGTH];
    ZyanUSize length = sizeof buffer;
    if (!ZYAN_SUCCESS(ZydisEncoderEncodeInstructionAbsolute(&req, buffer, &length, at))) return false;
    Insn check;
    if (!x86::Decode(buffer, length, at, check) || check.ins.length != length || !SameInstruction(x, check)) return false;
    out.insert(out.end(), buffer, buffer + length);
    return true;
}

void JmpTo(uint64_t at, uint64_t target, Bytes& out) {
    const int64_t short_rel = int64_t(target) - int64_t(at + kShort);
    if (short_rel >= -128 && short_rel <= 127) {   // iced's BlockEncoder shortens a branch that fits
        out.push_back(0xeb), out.push_back(uint8_t(short_rel & 0xff));
        return;
    }
    const int32_t rel = int32_t(int64_t(target) - int64_t(at + kNear));
    out.push_back(0xe9);
    out.insert(out.end(), reinterpret_cast<const uint8_t*>(&rel), reinterpret_cast<const uint8_t*>(&rel) + 4);
}

struct Group {
    uint64_t site;
    uint32_t stub_at, stub_len;
    uint16_t protected_count;
    struct Patch { uint64_t offset; Bytes original, replacement; };
    std::vector<Patch> patches;
};

struct Builder {
    const Bytes& image;
    uint64_t code_offset;
    Bytes code;
    std::vector<Group> groups;

    // ops encoded for the next free address: (offset, bytes) or none.
    std::optional<std::pair<uint32_t, uint32_t>> Stub(const std::vector<const Op*>& ops, const std::set<uint64_t>& protect,
                                                      uint64_t continuation) {
        static const uint8_t lea_down[] = {0x48, 0x8d, 0x64, 0x24, 0x80};                 // lea rsp, [rsp-0x80]
        static const uint8_t lea_up[] = {0x48, 0x8d, 0xa4, 0x24, 0x80, 0x00, 0x00, 0x00};  // lea rsp, [rsp+0x80]
        const uint64_t at = code_offset + code.size();
        Bytes out;
        for (const Op* op : ops) {
            const bool p = protect.count(op->ip) != 0;
            if (p) out.insert(out.end(), lea_down, lea_down + sizeof lea_down);
            if (!Encode(op->x, image.data() + op->ip, at + out.size(), out)) return std::nullopt;
            if (p) out.insert(out.end(), lea_up, lea_up + sizeof lea_up);
        }
        if (ops.empty() || !Terminator(ops.back()->flow)) {
            const int64_t rel = int64_t(continuation) - int64_t(at + out.size() + kNear);
            if (rel < INT32_MIN || rel > INT32_MAX) return std::nullopt;
            JmpTo(at + out.size(), continuation, out);
        }
        const uint32_t start = uint32_t(code.size());
        code.insert(code.end(), out.begin(), out.end());
        while (code.size() % 16) code.push_back(0xcc);
        return std::make_pair(start, uint32_t(out.size()));
    }

    Bytes Jmp(uint64_t at, uint64_t target, bool is_short = false) const {
        Bytes b;
        if (is_short) {
            const int64_t rel = int64_t(target) - int64_t(at + kShort);
            b = {0xeb, uint8_t(rel & 0xff)};
        } else {
            const int32_t rel = int32_t(int64_t(target) - int64_t(at + kNear));
            b = {0xe9};
            b.insert(b.end(), reinterpret_cast<const uint8_t*>(&rel), reinterpret_cast<const uint8_t*>(&rel) + 4);
        }
        return b;
    }
    Bytes Slice(uint64_t lo, uint64_t hi) const {
        return Bytes(image.begin() + static_cast<ptrdiff_t>(lo), image.begin() + static_cast<ptrdiff_t>(hi));
    }
};

struct Stats {
    uint32_t functions = 0, red_zone_functions = 0, conservative_functions = 0, candidates = 0, protected_count = 0,
             groups = 0, short_relays = 0, skipped_stack = 0, skipped_control = 0, skipped_isa = 0, skipped_unrelocatable = 0;
};

struct Used {
    std::vector<bool> bytes;
    bool Free(uint64_t lo, uint64_t hi) const {
        for (uint64_t b = lo; b < hi; b++)
            if (b < bytes.size() && bytes[b]) return false;
        return true;
    }
    void Mark(uint64_t lo, uint64_t hi) {
        for (uint64_t b = lo; b < hi && b < bytes.size(); b++) bytes[b] = true;
    }
};

void PlanFunction(const Function& f, Builder& builder, Used& used, std::set<uint64_t>& padding, Stats& stats) {
    const Bytes& image = builder.image;
    std::vector<const Op*> sites;
    for (const auto& [ip, op] : f.ops) {
        if (!op.faultable || (op.live & RzMask()).none()) continue;
        stats.candidates++;
        if (op.uses_sp) stats.skipped_stack++;   // push/pop [mem], call [mem], ... would see the moved rsp
        else if (op.flow != Flow::Next || x86::FsGsPrefix(op.x)) stats.skipped_control++;
        else sites.push_back(&op);
    }
    if (sites.empty()) return;
    std::set<uint64_t> site_ips;
    for (const Op* s : sites) site_ips.insert(s->ip);
    const bool neighbours_ok = !f.UnresolvedIndirect();
    uint64_t covered_until = f.start;
    std::vector<uint64_t> relays;   // free 5-byte slots inside earlier patches of this function
    std::vector<const Op*> unresolved;

    struct Made { uint32_t at, len; std::set<uint64_t> protect; };
    auto emit = [&](const std::vector<const Op*>& span, uint64_t continuation) -> std::optional<Made> {
        std::set<uint64_t> protect;
        for (const Op* op : span)
            if (site_ips.count(op->ip)) protect.insert(op->ip);
        const auto stub = builder.Stub(span, protect, continuation);
        if (!stub) return std::nullopt;
        return Made{stub->first, stub->second, protect};
    };
    auto forward = [&](const Op* site) -> std::optional<std::vector<const Op*>> {
        std::vector<const Op*> span;
        uint64_t size = 0, ip = site->ip;
        while (size < kNear) {
            const Op* op = f.Get(ip);
            if (!op || (ip != site->ip && (f.targets.count(ip) || !PlainNeighbour(*op)))) return std::nullopt;
            span.push_back(op);
            size += op->end - op->ip;
            ip = op->end;
            if (size < kNear && Terminator(op->flow)) return std::nullopt;
        }
        return span;
    };
    auto backward = [&](const Op* site) -> std::optional<std::vector<const Op*>> {
        std::vector<const Op*> span = {site};
        uint64_t start = site->ip, size = site->end - site->ip;
        while (size < kNear) {
            if (f.targets.count(start)) return std::nullopt;
            const Op* prev = f.Previous(start);
            if (!prev || prev->ip < covered_until || Terminator(prev->flow) || prev->flow == Flow::ConditionalBranch ||
                !PlainNeighbour(*prev))
                return std::nullopt;
            span.insert(span.begin(), prev);
            start = prev->ip;
            size += prev->end - prev->ip;
        }
        return span;
    };

    for (const Op* site : sites) {
        if (site->ip < covered_until) continue;
        std::optional<std::pair<std::vector<const Op*>, Made>> chosen;
        for (int pass = 0; pass < 2; pass++) {
            const bool is_backward = pass == 1;
            if (is_backward && !neighbours_ok) break;
            if (!is_backward && !neighbours_ok && site->end - site->ip < kNear) continue;
            const auto span = is_backward ? backward(site) : forward(site);
            if (!span || !used.Free(span->front()->ip, span->back()->end)) continue;
            const auto made = emit(*span, span->back()->end);
            if (made) {
                chosen.emplace(*span, *made);
                break;
            }
        }
        if (!chosen) {
            unresolved.push_back(site);
            continue;
        }
        const auto& [span, made] = *chosen;
        const uint64_t lo = span.front()->ip, hi = span.back()->end;
        Bytes replacement = builder.Jmp(lo, builder.code_offset + made.at);
        replacement.resize(hi - lo, 0x90);
        builder.groups.push_back({site->ip, made.at, made.len, uint16_t(made.protect.size()),
                                  {{lo, builder.Slice(lo, hi), replacement}}});
        used.Mark(lo, hi);
        if (hi - lo >= 2 * kNear) relays.push_back(lo + kNear);
        covered_until = hi;
        stats.protected_count += uint32_t(made.protect.size());
    }

    // shadPS4's last fallback: a nearby run of plain instructions (10+ bytes) moves to its own stub,
    // and its second 5 bytes become the relay `jmp near` of the site's `jmp short`.
    auto host_relay = [&](const Op* site) -> bool {
        for (const auto& [start, unused] : f.ops) {
            const uint64_t relay = start + kNear;
            const int64_t rel = int64_t(relay) - int64_t(site->ip + kShort);
            if (rel < -128 || rel > 127) continue;
            std::vector<const Op*> span;
            uint64_t size = 0, ip = start;
            bool ok = true;
            while (size < 2 * kNear) {
                const Op* op = f.Get(ip);
                if (!op || (ip != start && f.targets.count(ip)) || !PlainNeighbour(*op) ||
                    (size + (op->end - op->ip) < 2 * kNear && Terminator(op->flow))) {
                    ok = false;
                    break;
                }
                span.push_back(op);
                size += op->end - op->ip;
                ip = op->end;
            }
            if (!ok || span.empty()) continue;
            const uint64_t lo = span.front()->ip, hi = span.back()->end;
            if (!(hi <= site->ip || lo >= site->end) || !used.Free(lo, hi)) continue;
            const auto host = emit(span, hi);
            if (!host) continue;
            const auto own = emit({site}, site->end);
            if (!own) return false;
            Bytes first = builder.Jmp(lo, builder.code_offset + host->at);
            const Bytes second = builder.Jmp(relay, builder.code_offset + own->at);
            first.insert(first.end(), second.begin(), second.end());
            first.resize(hi - lo, 0x90);
            Bytes jump = builder.Jmp(site->ip, relay, true);
            jump.resize(site->end - site->ip, 0x90);
            std::vector<Group::Patch> patches = {{lo, builder.Slice(lo, hi), first},
                                                 {site->ip, builder.Slice(site->ip, site->end), jump}};
            std::sort(patches.begin(), patches.end(), [](const Group::Patch& a, const Group::Patch& b) {
                return std::tie(a.offset, a.original, a.replacement) < std::tie(b.offset, b.original, b.replacement);
            });
            // The group's stub range covers both stubs (emitted one after the other).
            builder.groups.push_back({site->ip, host->at, own->at + own->len - host->at,
                                      uint16_t(1 + host->protect.size()), patches});
            used.Mark(lo, hi);
            used.Mark(site->ip, site->end);
            if (hi - lo >= 3 * kNear) relays.push_back(lo + 2 * kNear);
            stats.protected_count += uint32_t(1 + host->protect.size());
            stats.short_relays++;
            return true;
        }
        return false;
    };

    // 2-byte jmp short to a relay (inter-function padding, or the nops of a patch above).
    for (const Op* site : unresolved) {
        if (!used.Free(site->ip, site->end)) continue;   // taken into a later span as a neighbour
        const uint64_t length = site->end - site->ip;
        std::optional<uint64_t> slot;
        bool from_relays = false;
        for (uint64_t candidate : relays) {
            const int64_t rel = int64_t(candidate) - int64_t(site->ip + kShort);
            if (rel >= -128 && rel <= 127 && used.Free(candidate, candidate + kNear)) {
                slot = candidate, from_relays = true;
                break;
            }
        }
        if (!slot) {
            const uint64_t low = site->ip + kShort >= 128 ? site->ip + kShort - 128 : 0;
            for (auto it = padding.lower_bound(low); it != padding.end() && int64_t(*it) - int64_t(site->ip + kShort) <= 127; ++it)
                if (used.Free(*it, *it + kNear)) {
                    slot = *it;
                    break;
                }
        }
        if (!slot) {
            if (neighbours_ok && host_relay(site)) continue;
            stats.skipped_unrelocatable++;
            continue;
        }
        const auto made = emit({site}, site->end);
        if (!made) {
            stats.skipped_unrelocatable++;
            continue;
        }
        Bytes jump = builder.Jmp(site->ip, *slot, true);
        jump.resize(length, 0x90);
        builder.groups.push_back({site->ip, made->at, made->len, 1,
                                  {{site->ip, builder.Slice(site->ip, site->end), jump},
                                   {*slot, builder.Slice(*slot, *slot + kNear), builder.Jmp(*slot, builder.code_offset + made->at)}}});
        used.Mark(site->ip, site->end);
        used.Mark(*slot, *slot + kNear);
        if (from_relays) relays.erase(std::find(relays.begin(), relays.end(), *slot));
        else padding.erase(*slot);
        stats.protected_count++;
        stats.short_relays++;
    }
}

// ---- function bounds (.eh_frame_hdr) ----

struct Reader {
    const Bytes& d;
    uint64_t Uleb(uint64_t& pos) const {
        uint64_t value = 0;
        int shift = 0;
        while (true) {
            if (pos >= d.size()) throw Error("eh_frame: out of bounds");
            const uint8_t b = d[pos++];
            if (shift < 64) value |= uint64_t(b & 0x7f) << shift;
            shift += 7;
            if (b < 0x80) return value;
        }
    }
    template <class T> T Get(uint64_t pos) const {
        if (pos + sizeof(T) > d.size()) throw Error("eh_frame: out of bounds");
        T v;
        std::memcpy(&v, d.data() + pos, sizeof v);
        return v;
    }
    // DW_EH_PE value at pos (absptr or pcrel); none for DW_EH_PE_omit.
    std::optional<int64_t> Encoded(uint64_t& pos, uint8_t encoding) const {
        if (encoding == 0xff) return std::nullopt;
        int64_t value;
        uint64_t size;
        switch (encoding & 0x0f) {
        case 0x00: case 0x04: value = int64_t(Get<uint64_t>(pos)), size = 8; break;
        case 0x02: value = Get<uint16_t>(pos), size = 2; break;
        case 0x03: value = Get<uint32_t>(pos), size = 4; break;
        case 0x0a: value = Get<int16_t>(pos), size = 2; break;
        case 0x0b: value = Get<int32_t>(pos), size = 4; break;
        case 0x0c: value = Get<int64_t>(pos), size = 8; break;
        default: throw Error("pointer encoding");
        }
        if ((encoding & 0x70) == 0x10) value += int64_t(pos);
        else if ((encoding & 0x70) != 0) throw Error("pointer encoding");
        pos += size;
        return value;
    }
    uint8_t FdeEncoding(uint64_t cie) const {
        uint64_t pos = cie + 8;
        const uint8_t version = Get<uint8_t>(pos);
        pos += 1;
        uint64_t end = pos;
        while (Get<uint8_t>(end) != 0) end++;
        const std::string augmentation(d.begin() + static_cast<ptrdiff_t>(pos), d.begin() + static_cast<ptrdiff_t>(end));
        pos = end + 1;
        Uleb(pos);   // code alignment
        Uleb(pos);   // data alignment (sleb, skipped as uleb bytes)
        if (version == 1) pos += 1;
        else Uleb(pos);
        uint8_t encoding = 0;
        if (!augmentation.empty() && augmentation[0] == 'z') {
            Uleb(pos);
            for (size_t i = 1; i < augmentation.size(); i++) {
                const char c = augmentation[i];
                if (c == 'R') encoding = Get<uint8_t>(pos), pos += 1;
                else if (c == 'P') {
                    const uint8_t enc = Get<uint8_t>(pos);
                    pos += 1;
                    Encoded(pos, enc);
                } else if (c == 'L') pos += 1;
                else if (c == 'S' || c == 'B') {
                } else break;
            }
        }
        return encoding;
    }
};

struct Segment { uint64_t address, size, flags; };

std::vector<std::pair<uint64_t, uint64_t>> FindFunctions(const Bytes& image, const std::vector<Segment>& segments) {
    std::vector<std::pair<uint64_t, uint64_t>> executable;
    for (const auto& s : segments)
        if (s.flags & 1) executable.emplace_back(s.address, s.address + s.size);
    auto in_code = [&](int64_t x) {
        for (const auto& [a, b] : executable)
            if (int64_t(a) <= x && x < int64_t(b)) return true;
        return false;
    };
    static const uint8_t pattern[4] = {0x01, 0x1b, 0x03, 0x3b};
    const Reader r{image};
    std::vector<std::pair<uint64_t, uint64_t>> functions;
    for (const auto& s : segments) {
        if (s.address >= image.size()) continue;
        const uint64_t seg_end = std::min<uint64_t>(s.address + s.size, image.size());
        auto it = image.begin() + static_cast<ptrdiff_t>(s.address);
        const auto stop = image.begin() + static_cast<ptrdiff_t>(seg_end);
        while ((it = std::search(it, stop, pattern, pattern + 4)) != stop) {
            const uint64_t hdr = uint64_t(it - image.begin());
            ++it;
            if (hdr + 12 > image.size()) continue;
            const uint32_t count = r.Get<uint32_t>(hdr + 8);
            if (!(0 < count && count < (1u << 22)) || hdr + 12 + 8ull * count > image.size()) continue;
            std::vector<int64_t> locations(count);
            bool ok = true;
            for (uint32_t i = 0; i < count && ok; i++) {
                locations[i] = int64_t(hdr) + r.Get<int32_t>(hdr + 12 + 8ull * i);
                ok = in_code(locations[i]) && (i == 0 || locations[i - 1] <= locations[i]);
            }
            if (!ok) continue;
            try {
                for (uint32_t i = 0; i < count; i++) {
                    const uint64_t fde = uint64_t(int64_t(hdr) + r.Get<int32_t>(hdr + 12 + 8ull * i + 4));
                    const uint32_t length = r.Get<uint32_t>(fde);
                    const int32_t cie_delta = r.Get<int32_t>(fde + 4);
                    if (length == 0 || length == 0xffffffff || cie_delta == 0) throw Error("bad FDE");
                    const uint8_t encoding = r.FdeEncoding(uint64_t(int64_t(fde) + 4 - cie_delta));
                    uint64_t pos = fde + 8;
                    const auto begin = r.Encoded(pos, encoding);
                    const auto span = r.Encoded(pos, encoding & 0x0f);
                    if (!begin || *begin != locations[i] || !span || !*span || !in_code(*begin))
                        throw Error("FDE does not match its table entry");
                    functions.emplace_back(uint64_t(*begin), uint64_t(*begin + *span));
                }
            } catch (const Error&) {
                continue;
            }
        }
    }
    std::sort(functions.begin(), functions.end());
    functions.erase(std::unique(functions.begin(), functions.end()), functions.end());
    // Overlapping entries (aliases) keep the first; a function ends at the next start at the latest.
    std::vector<std::pair<uint64_t, uint64_t>> bounded;
    for (size_t i = 0; i < functions.size(); i++) {
        auto [s, e] = functions[i];
        if (!bounded.empty() && s < bounded.back().second) continue;
        if (i + 1 < functions.size() && functions[i + 1].first > s) e = std::min(e, functions[i + 1].first);
        bounded.emplace_back(s, e);
    }
    return bounded;
}

std::set<uint64_t> PaddingSlots(const Bytes& image, const std::vector<std::pair<uint64_t, uint64_t>>& functions) {
    std::set<uint64_t> slots;
    for (size_t i = 0; i + 1 < functions.size(); i++) {
        const uint64_t e = functions[i].second, n = std::min<uint64_t>(functions[i + 1].first, image.size());
        if (n < e + kNear) continue;
        bool padding = true;
        for (uint64_t b = e; b < n && padding; b++) padding = image[b] == 0x90 || image[b] == 0xcc;
        if (!padding) continue;
        for (uint64_t at = e; at + kNear <= n; at += kNear) slots.insert(at);
    }
    return slots;
}

// Cheap filter: only functions with an explicit [rsp - k] operand (not lea rsp) use the red zone.
bool MayUseRedZone(const Bytes& image, uint64_t start, uint64_t end) {
    uint64_t ip = start;
    Insn x;
    while (ip < end) {
        if (!x86::Decode(image.data() + ip, size_t(end - ip), ip, x)) {
            ip++;
            continue;
        }
        const auto* m = x86::MemoryOperand(x);
        if (m && m->mem.base == ZYDIS_REGISTER_RSP && m->mem.disp.value < 0 &&
            !(x.ins.mnemonic == ZYDIS_MNEMONIC_LEA && x.op[0].type == ZYDIS_OPERAND_TYPE_REGISTER &&
              x.op[0].reg.value == ZYDIS_REGISTER_RSP))
            return true;
        ip += x.ins.length;
    }
    return false;
}

template <class T> void Append(Bytes& out, T v) {
    const auto* p = reinterpret_cast<const uint8_t*>(&v);
    out.insert(out.end(), p, p + sizeof(T));
}

uint32_t Crc32(const std::string& s) {
    uint32_t c = 0xffffffff;
    for (unsigned char ch : s) {
        c ^= ch;
        for (int k = 0; k < 8; k++) c = c & 1 ? (c >> 1) ^ 0xEDB88320u : c >> 1;
    }
    return ~c;
}

} // namespace

RedZoneResult RedZoneTable(const Bytes& data, const Log& log) {
    // read_boot_linked: the segments and the image of a G3PROBE5 file.
    auto get = [&](uint64_t at) {
        if (at + 8 > data.size()) throw Error("not a G3PROBE5 image");
        uint64_t v;
        std::memcpy(&v, data.data() + at, 8);
        return v;
    };
    if (data.size() < 56 || std::memcmp(data.data(), "G3PROBE5", 8) != 0) throw Error("not a G3PROBE5 image");
    const uint64_t size = get(8), ns = get(24), nr = get(32), ni = get(40);
    uint64_t pos = 56 + 8 + 32;
    pos += 8 + get(pos) * 56;
    pos += 8 + get(pos) * 24;
    std::vector<Segment> segments;
    for (uint64_t i = 0; i < ns; i++) segments.push_back({get(pos + i * 24), get(pos + i * 24 + 8), get(pos + i * 24 + 16)});
    pos += ns * 24 + ni * 128 + nr * 32;
    if (pos + size > data.size()) throw Error("G3PROBE5 image is truncated");
    const Bytes image(data.begin() + static_cast<ptrdiff_t>(pos), data.begin() + static_cast<ptrdiff_t>(pos + size));
    uint8_t digest[32];
    Sha256(image.data(), image.size(), digest);

    Stats stats;
    const auto functions = FindFunctions(image, segments);
    stats.functions = uint32_t(functions.size());
    if (functions.empty()) throw Error("no .eh_frame_hdr function table in the image");
    const uint64_t code_offset = (image.size() + kPage - 1) / kPage * kPage;   // code_offset_for(size, 0)
    Builder builder{image, code_offset, {}, {}};
    auto padding = PaddingSlots(image, functions);
    Used used{std::vector<bool>(image.size(), false)};
    for (const auto& [start, end] : functions) {
        if (!MayUseRedZone(image, start, end)) continue;
        Function f = DecodeFunction(image, start, end);
        if (!f.uses_red_zone) continue;
        stats.red_zone_functions++;
        stats.conservative_functions += f.conservative;
        Liveness(f);
        PlanFunction(f, builder, used, padding, stats);
    }
    stats.groups = uint32_t(builder.groups.size());

    Bytes groups;
    for (const auto& g : builder.groups) {
        Append(groups, g.site), Append(groups, g.stub_at), Append(groups, g.stub_len), Append(groups, g.protected_count);
        Append(groups, uint16_t(g.patches.size()));
        for (const auto& p : g.patches) {
            Append(groups, p.offset), Append(groups, uint16_t(p.original.size()));
            groups.insert(groups.end(), p.original.begin(), p.original.end());
            groups.insert(groups.end(), p.replacement.begin(), p.replacement.end());
        }
    }
    Bytes section = {'G', '3', 'R', 'Z', 'O', 'N', 'E', '1'};
    Append(section, code_offset);
    Append(section, uint32_t(builder.code.size()));
    Append(section, uint32_t(builder.groups.size()));
    Append(section, uint32_t(groups.size()));
    Append(section, kVersion);
    Append(section, Crc32("tlou-prep red_zone.cpp 1"));   // red_zone.py: the CRC of its sources
    for (uint32_t v : {stats.functions, stats.red_zone_functions, stats.conservative_functions, stats.candidates,
                       stats.protected_count, stats.groups, stats.short_relays, stats.skipped_stack, stats.skipped_control,
                       stats.skipped_isa, stats.skipped_unrelocatable})
        Append(section, v);
    section.insert(section.end(), builder.code.begin(), builder.code.end());
    section.insert(section.end(), groups.begin(), groups.end());

    RedZoneResult result;
    result.file = {'G', '3', 'R', 'Z', 'T', 'A', 'B', '1'};
    Append(result.file, uint64_t(image.size()));
    result.file.insert(result.file.end(), digest, digest + 32);
    Append(result.file, uint64_t(section.size()));
    result.file.insert(result.file.end(), section.begin(), section.end());
    auto n = [](uint32_t v) { return std::to_string(v); };
    result.summary = "Red zone: " + n(stats.protected_count) + " instructions protected in " + n(stats.groups) + " patches (" +
                     n(stats.short_relays) + " through short-jump relays) over " + n(stats.red_zone_functions) +
                     " red-zone functions (" + n(stats.conservative_functions) + " analysed conservatively) of " +
                     n(stats.functions) + "; " + n(stats.candidates) + " candidates (" + n(stats.skipped_isa) +
                     " also ISA-rewrite sites), not protected: " + n(stats.skipped_stack) + " use rsp, " +
                     n(stats.skipped_control) + " control flow, " + n(stats.skipped_unrelocatable) + " unrelocatable";
    (void)log;
    return result;
}

} // namespace tlouprep
