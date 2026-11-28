#include "x86_facts.h"

namespace tlouprep::x86 {

const ZydisDecoder& Decoder64() {
    static const ZydisDecoder decoder = [] {
        ZydisDecoder d;
        ZydisDecoderInit(&d, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64);
        return d;
    }();
    return decoder;
}

bool Decode(const uint8_t* data, size_t size, uint64_t ip, Insn& out) {
    out.ip = ip;
    return ZYAN_SUCCESS(ZydisDecoderDecodeFull(&Decoder64(), data, size, &out.ins, out.op));
}

ZydisRegister Full(ZydisRegister r) {
    if (r == ZYDIS_REGISTER_NONE) return r;
    const ZydisRegister f = ZydisRegisterGetLargestEnclosing(ZYDIS_MACHINE_MODE_LONG_64, r);
    return f == ZYDIS_REGISTER_NONE ? r : f;
}

namespace {

bool IsImmRelative(const ZydisDecodedOperand& o) { return o.type == ZYDIS_OPERAND_TYPE_IMMEDIATE && o.imm.is_relative; }

bool NoMemAccessMnemonic(ZydisMnemonic m) {
    switch (m) {
    case ZYDIS_MNEMONIC_NOP:
    case ZYDIS_MNEMONIC_PREFETCH:
    case ZYDIS_MNEMONIC_PREFETCHNTA:
    case ZYDIS_MNEMONIC_PREFETCHT0:
    case ZYDIS_MNEMONIC_PREFETCHT1:
    case ZYDIS_MNEMONIC_PREFETCHT2:
    case ZYDIS_MNEMONIC_PREFETCHW:
    case ZYDIS_MNEMONIC_PREFETCHWT1:
    case ZYDIS_MNEMONIC_PREFETCHIT0:
    case ZYDIS_MNEMONIC_PREFETCHIT1:
    case ZYDIS_MNEMONIC_CLDEMOTE:
    case ZYDIS_MNEMONIC_INVLPG:
    case ZYDIS_MNEMONIC_UD0:
    case ZYDIS_MNEMONIC_UD1:
    case ZYDIS_MNEMONIC_LEA:
        return true;
    default:
        return false;
    }
}

} // namespace

Flow FlowOf(const Insn& x) {
    const ZydisMnemonic m = x.ins.mnemonic;
    switch (m) {
    case ZYDIS_MNEMONIC_UD0:
    case ZYDIS_MNEMONIC_UD1:
    case ZYDIS_MNEMONIC_UD2:
        return Flow::Exception;
    case ZYDIS_MNEMONIC_XBEGIN:
        return Flow::XbeginXabortXend;
    case ZYDIS_MNEMONIC_XABORT:
    case ZYDIS_MNEMONIC_XEND:
        return Flow::Next;
    case ZYDIS_MNEMONIC_IRET:
    case ZYDIS_MNEMONIC_IRETD:
    case ZYDIS_MNEMONIC_IRETQ:
    case ZYDIS_MNEMONIC_RET:
    case ZYDIS_MNEMONIC_SYSRET:
    case ZYDIS_MNEMONIC_SYSEXIT:
        return Flow::Return;
    case ZYDIS_MNEMONIC_SYSCALL:
    case ZYDIS_MNEMONIC_SYSENTER:
        return Flow::Call;
    case ZYDIS_MNEMONIC_INT:
    case ZYDIS_MNEMONIC_INT1:
    case ZYDIS_MNEMONIC_INT3:
    case ZYDIS_MNEMONIC_INTO:
        return Flow::Interrupt;
    default:
        break;
    }
    switch (x.ins.meta.category) {
    case ZYDIS_CATEGORY_COND_BR:
        return Flow::ConditionalBranch;
    case ZYDIS_CATEGORY_UNCOND_BR:
        return IsImmRelative(x.op[0]) ? Flow::UnconditionalBranch : Flow::IndirectBranch;
    case ZYDIS_CATEGORY_CALL:
        return IsImmRelative(x.op[0]) ? Flow::Call : Flow::IndirectCall;
    case ZYDIS_CATEGORY_RET:
        return Flow::Return;
    case ZYDIS_CATEGORY_INTERRUPT:
        return Flow::Interrupt;
    default:
        return Flow::Next;
    }
}

Access AccessOf(const Insn& x, const ZydisDecodedOperand& o) {
    if (o.type == ZYDIS_OPERAND_TYPE_MEMORY &&
        (o.mem.type == ZYDIS_MEMOP_TYPE_AGEN || o.mem.type == ZYDIS_MEMOP_TYPE_MIB || NoMemAccessMnemonic(x.ins.mnemonic)))
        return Access::NoMemAccess;
    unsigned a = o.actions;
    // iced: the destination of shld/shrd is always written (Zydis: only when the count is not 0).
    if ((x.ins.mnemonic == ZYDIS_MNEMONIC_SHLD || x.ins.mnemonic == ZYDIS_MNEMONIC_SHRD) && (a & ZYDIS_OPERAND_ACTION_CONDWRITE))
        a = (a & ~unsigned(ZYDIS_OPERAND_ACTION_CONDWRITE)) | ZYDIS_OPERAND_ACTION_WRITE;
    const bool r = a & ZYDIS_OPERAND_ACTION_READ, w = a & ZYDIS_OPERAND_ACTION_WRITE;
    const bool cr = a & ZYDIS_OPERAND_ACTION_CONDREAD, cw = a & ZYDIS_OPERAND_ACTION_CONDWRITE;
    if (r && w) return Access::ReadWrite;
    if (r && cw) return Access::ReadCondWrite;
    if (cr && w) return Access::ReadWrite;
    if (r) return Access::Read;
    if (w) return Access::Write;
    if (cr && cw) return Access::ReadCondWrite;
    if (cr) return Access::CondRead;
    if (cw) return Access::CondWrite;
    return o.type == ZYDIS_OPERAND_TYPE_MEMORY ? Access::NoMemAccess : Access::None;
}

int OpCount(const Insn& x) { return x.ins.operand_count_visible; }

const ZydisDecodedOperand* MemoryOperand(const Insn& x) {
    for (int i = 0; i < x.ins.operand_count_visible; i++)
        if (x.op[i].type == ZYDIS_OPERAND_TYPE_MEMORY) return &x.op[i];
    return nullptr;
}

int MemorySize(const Insn& x) {
    const auto* m = MemoryOperand(x);
    return m ? m->size / 8 : 0;
}

bool UsesRsp(const Insn& x) {
    for (int i = 0; i < x.ins.operand_count; i++) {
        const auto& o = x.op[i];
        if (o.type == ZYDIS_OPERAND_TYPE_REGISTER && Full(o.reg.value) == ZYDIS_REGISTER_RSP) return true;
        if (o.type == ZYDIS_OPERAND_TYPE_MEMORY &&
            (Full(o.mem.base) == ZYDIS_REGISTER_RSP || Full(o.mem.index) == ZYDIS_REGISTER_RSP))
            return true;
    }
    return false;
}

bool WritesReg(const Insn& x, ZydisRegister full_reg) {
    for (int i = 0; i < x.ins.operand_count; i++) {
        const auto& o = x.op[i];
        if (o.type == ZYDIS_OPERAND_TYPE_REGISTER && Full(o.reg.value) == full_reg &&
            (o.actions & (ZYDIS_OPERAND_ACTION_WRITE | ZYDIS_OPERAND_ACTION_CONDWRITE)))
            return true;
    }
    return false;
}

bool Faultable(const Insn& x) {
    for (int i = 0; i < x.ins.operand_count; i++) {
        const auto& o = x.op[i];
        if (o.type != ZYDIS_OPERAND_TYPE_MEMORY) continue;
        const Access a = AccessOf(x, o);
        if (a == Access::NoMemAccess || a == Access::None) continue;
        if (Full(o.mem.base) == ZYDIS_REGISTER_RSP || Full(o.mem.index) == ZYDIS_REGISTER_RSP) continue;
        if (o.mem.segment == ZYDIS_REGISTER_FS || o.mem.segment == ZYDIS_REGISTER_GS) continue;
        return true;
    }
    return false;
}

std::optional<int64_t> StackIncrement(const Insn& x) {
    int sign = 0;
    switch (x.ins.mnemonic) {
    case ZYDIS_MNEMONIC_PUSH:
    case ZYDIS_MNEMONIC_PUSHF:
    case ZYDIS_MNEMONIC_PUSHFD:
    case ZYDIS_MNEMONIC_PUSHFQ:
    case ZYDIS_MNEMONIC_CALL:
        sign = -1;
        break;
    case ZYDIS_MNEMONIC_POP:
    case ZYDIS_MNEMONIC_POPF:
    case ZYDIS_MNEMONIC_POPFD:
    case ZYDIS_MNEMONIC_POPFQ:
        sign = 1;
        break;
    case ZYDIS_MNEMONIC_RET: {
        int64_t n = 8;
        if (x.ins.operand_count_visible && x.op[0].type == ZYDIS_OPERAND_TYPE_IMMEDIATE) n += int64_t(x.op[0].imm.value.u);
        return n;
    }
    default:
        return std::nullopt;
    }
    // The size of the stack slot: the hidden memory operand at [rsp].
    for (int i = 0; i < x.ins.operand_count; i++) {
        const auto& o = x.op[i];
        if (o.type == ZYDIS_OPERAND_TYPE_MEMORY && o.visibility == ZYDIS_OPERAND_VISIBILITY_HIDDEN &&
            Full(o.mem.base) == ZYDIS_REGISTER_RSP)
            return sign * int64_t(o.size / 8);
    }
    return sign * 8;
}

bool RflagsModified(const Insn& x) {
    // iced counts the x87 condition codes (C0-C3) among the flags.
    for (const auto* f : {x.ins.cpu_flags, x.ins.fpu_flags})
        if (f && (f->modified | f->set_0 | f->set_1 | f->undefined) != 0) return true;
    return false;
}

bool FsGsPrefix(const Insn& x) {
    return (x.ins.attributes & (ZYDIS_ATTRIB_HAS_SEGMENT_FS | ZYDIS_ATTRIB_HAS_SEGMENT_GS)) != 0;
}

uint64_t BranchTarget(const Insn& x) {
    const Flow f = FlowOf(x);
    if (f != Flow::UnconditionalBranch && f != Flow::ConditionalBranch && f != Flow::Call) return 0;
    if (!x.ins.operand_count_visible || !IsImmRelative(x.op[0])) return 0;
    ZyanU64 target = 0;
    if (!ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&x.ins, &x.op[0], x.ip, &target))) return 0;
    return target;
}

std::optional<uint64_t> RipRelAddress(const Insn& x) {
    const auto* m = MemoryOperand(x);
    if (!m || (m->mem.base != ZYDIS_REGISTER_RIP && m->mem.base != ZYDIS_REGISTER_EIP)) return std::nullopt;
    ZyanU64 address = 0;
    if (!ZYAN_SUCCESS(ZydisCalcAbsoluteAddress(&x.ins, m, x.ip, &address))) return std::nullopt;
    return address;
}

std::optional<int64_t> CmpImmediate(const Insn& x) {
    if (x.ins.operand_count_visible < 2 || x.op[1].type != ZYDIS_OPERAND_TYPE_IMMEDIATE || x.op[0].type != ZYDIS_OPERAND_TYPE_REGISTER)
        return std::nullopt;
    const int width = x.op[0].size;
    const uint64_t v = x.op[1].imm.value.u;
    // iced: Immediate8 (8-bit operand) and Immediate8to32/Immediate32 are zero-extended to 64 bits,
    // Immediate8to64/Immediate32to64 sign-extended; 16-bit compares are not accepted.
    switch (width) {
    case 8: return int64_t(v & 0xff);
    case 32: return int64_t(v & 0xffffffffull);
    case 64: return int64_t(v);
    default: return std::nullopt;
    }
}

} // namespace tlouprep::x86
