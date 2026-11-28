// The facts red_zone.py takes from iced-x86 (flow control, registers and memory used, stack pointer
// change, flags written, operand accesses), from Zydis. prep/tests/facts_vs_iced.cpp compares them
// with iced's own instruction info test data (InstructionInfoTest_64.txt).
#pragma once
#include <Zydis/Zydis.h>
#include <cstdint>
#include <optional>

namespace tlouprep::x86 {

enum class Flow { Next, UnconditionalBranch, IndirectBranch, ConditionalBranch, Return, Call, IndirectCall,
                  Interrupt, XbeginXabortXend, Exception };

// iced's OpAccess, as red_zone.py uses it.
enum class Access { None, Read, CondRead, Write, CondWrite, ReadWrite, ReadCondWrite, NoMemAccess };
inline bool Reads(Access a) {
    return a == Access::Read || a == Access::CondRead || a == Access::ReadWrite || a == Access::ReadCondWrite;
}
inline bool Writes(Access a) { return a == Access::Write || a == Access::ReadWrite; }
inline bool AnyWrite(Access a) {
    return a == Access::Write || a == Access::CondWrite || a == Access::ReadWrite || a == Access::ReadCondWrite;
}

struct Insn {
    ZydisDecodedInstruction ins;
    ZydisDecodedOperand op[ZYDIS_MAX_OPERAND_COUNT];
    uint64_t ip = 0;
    uint64_t end() const { return ip + ins.length; }
};

const ZydisDecoder& Decoder64();
// Decodes one instruction from `size` bytes at `data` (its address `ip`); false: invalid.
bool Decode(const uint8_t* data, size_t size, uint64_t ip, Insn& out);

ZydisRegister Full(ZydisRegister r);
Flow FlowOf(const Insn& x);
Access AccessOf(const Insn& x, const ZydisDecodedOperand& o);

// iced op_count: the explicit operands (Zydis' visible ones).
int OpCount(const Insn& x);
// The explicit memory operand (iced's memory_base & co.), or null.
const ZydisDecodedOperand* MemoryOperand(const Insn& x);
// The size in bytes of the explicit memory operand (iced MemorySize), 0 when unknown.
int MemorySize(const Insn& x);

bool UsesRsp(const Insn& x);              // RSP in iced's used_registers
bool WritesReg(const Insn& x, ZydisRegister full_reg);   // written in iced's used_registers
bool Faultable(const Insn& x);            // a memory access not based on rsp, no fs/gs
std::optional<int64_t> StackIncrement(const Insn& x);    // iced stack_pointer_increment (nonzero)
bool RflagsModified(const Insn& x);
bool FsGsPrefix(const Insn& x);           // iced segment_prefix in (FS, GS)
// The target of a direct near branch or call (iced near_branch_target), or 0.
uint64_t BranchTarget(const Insn& x);
// A RIP-relative explicit memory operand's address (iced ip_rel_memory_address).
std::optional<uint64_t> RipRelAddress(const Insn& x);
// iced immediate(1) after signed64 for the operand kinds resolve_jump_table accepts; none when
// op1 is not one of them.
std::optional<int64_t> CmpImmediate(const Insn& x);

} // namespace tlouprep::x86
