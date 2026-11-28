// Compares prep/x86_facts.cpp (Zydis) with iced-x86's own instruction info test data, the facts
// red_zone.py takes from iced: flow control, rsp read/written, a faultable memory access, the
// stack pointer change, flags written and the explicit memory operand's access.
//
// Usage: facts_vs_iced <iced>/src/UnitTests/Intel/InstructionInfo/InstructionInfoTest_64.txt
// Exit status 1 when an instruction of the PS4 game code's kinds (legacy, VEX) differs.
#include "../x86_facts.h"

#include <cstdio>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using namespace tlouprep::x86;

namespace {

std::string Trim(std::string s) {
    while (!s.empty() && (s.back() == ' ' || s.back() == '\r')) s.pop_back();
    while (!s.empty() && s.front() == ' ') s.erase(s.begin());
    return s;
}

bool IsSp(const std::string& r) { return r == "rsp" || r == "esp" || r == "sp" || r == "spl" || r == "xsp"; }

const char* FlowName(Flow f) {
    switch (f) {
    case Flow::Next: return "Next";
    case Flow::UnconditionalBranch: return "UnconditionalBranch";
    case Flow::IndirectBranch: return "IndirectBranch";
    case Flow::ConditionalBranch: return "ConditionalBranch";
    case Flow::Return: return "Return";
    case Flow::Call: return "Call";
    case Flow::IndirectCall: return "IndirectCall";
    case Flow::Interrupt: return "Interrupt";
    case Flow::XbeginXabortXend: return "XbeginXabortXend";
    case Flow::Exception: return "Exception";
    }
    return "?";
}

const char* AccessName(Access a) {
    switch (a) {
    case Access::None: return "n";
    case Access::Read: return "r";
    case Access::CondRead: return "cr";
    case Access::Write: return "w";
    case Access::CondWrite: return "cw";
    case Access::ReadWrite: return "rw";
    case Access::ReadCondWrite: return "rcw";
    case Access::NoMemAccess: return "nma";
    }
    return "?";
}

std::vector<std::string> Split(const std::string& s, char c) {
    std::vector<std::string> out;
    std::string cur;
    for (char ch : s) {
        if (ch == c) out.push_back(cur), cur.clear();
        else cur += ch;
    }
    out.push_back(cur);
    return out;
}

// Known differences that do not matter for game code: privileged and system instructions,
// enter (clang does not emit it), ud0/ud1 (a fault either way), and the flags of a shift or
// rotate by an immediate 0 (iced: unchanged), only read by the jump-table guard search.
bool Accepted(const std::string& check, const std::string& code) {
    static const char* prefixes[] = {"Vm", "Seam", "Tdcall", "Skinit", "Rsm", "Uiret", "Encl", "Mov_cr", "Mov_dr",
                                     "Mov_r64_cr", "Mov_r64_dr", "Mov_r32_cr", "Mov_r32_dr", "Rdpru", "Rmp", "Clui",
                                     "Clrssbsy", "Rstorssp", "Pbndkb", "Rdmsrlist", "Wrmsrlist", "Umonitor", "Enter",
                                     "Ud0", "Ud1", "XOP_", "DeclareDword", "Stui", "Testui", "Senduipi", "Wrssd",
                                     "Wrssq", "Wrussd", "Wrussq", "Setssbsy", "Saveprevssp", "Rstorssp", "Incssp",
                                     "Rdssp", "Endbr", "Hreset", "Serialize", "Tpause", "Umwait", "Wrmsrns",
                                     "Lkgs", "Erets", "Eretu", "Wrmsr", "Rdmsr", "Pconfig", "Clac", "Stac"};
    for (const char* p : prefixes)
        if (code.rfind(p, 0) == 0) return true;
    // Zydis decodes fwait (9B) apart from the x87 instruction after it (iced: one instruction, as
    // a disassembler shows fstcw); the rest are VIA PadLock, data and instructions newer than Zen 2.
    if (check == "decode") {
        for (const char* p : {"Fstenv", "Fstcw", "Feni", "Fdisi", "Fclex", "Finit", "Fsetpm", "Fsave", "Fstsw", "Declare",
                              "Ccs_", "Via_", "Xsha", "Xstore", "Zero_bytes", "VEX_Cmp", "VEX_Tcmm"})
            if (code.rfind(p, 0) == 0) return true;
    }
    if (check == "rflags_modified") {
        for (const char* p : {"Shld_", "Shrd_", "Rcl_", "Rcr_", "Rol_", "Ror_", "Sal_", "Sar_", "Shl_", "Shr_", "Int3", "Int_imm8", "Int1"})
            if (code.rfind(p, 0) == 0) return true;
    }
    return false;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: facts_vs_iced InstructionInfoTest_64.txt\n");
        return 2;
    }
    std::ifstream in(argv[1]);
    std::string line;
    std::map<std::string, std::set<std::string>> bad;   // check -> codes
    std::map<std::string, std::string> example;
    size_t lines = 0, compared = 0, important = 0;
    auto fail = [&](const std::string& check, const std::string& code, const std::string& detail, bool counts) {
        if (bad[check].insert(code).second && counts && !Accepted(check, code)) {
            important++;
            std::printf("DIFFERS %s %s: %s\n", check.c_str(), code.c_str(), detail.c_str());
        }
        if (!example.count(check + code)) example[check + code] = detail;
    };
    while (std::getline(in, line)) {
        line = Trim(line);
        if (line.empty() || line[0] == '#') continue;
        const auto parts = Split(line, ',');
        if (parts.size() < 4) continue;
        lines++;
        const std::string hex = Trim(parts[0]), code = Trim(parts[1]), encoding = Trim(parts[2]);
        std::string rest;
        for (size_t i = 4; i < parts.size(); i++) rest += (i > 4 ? "," : "") + parts[i];
        rest = Trim(parts.size() > 4 ? rest : "");
        if (code == "INVALID" || rest.find("decopt=") != std::string::npos) continue;
        std::vector<uint8_t> bytes;
        std::string h;
        for (char c : hex)
            if (c != ' ') h += c;
        for (size_t i = 0; i + 1 < h.size(); i += 2) bytes.push_back(uint8_t(std::stoul(h.substr(i, 2), nullptr, 16)));
        Insn x;
        if (!Decode(bytes.data(), bytes.size(), 0x10000000, x) || x.ins.length != bytes.size()) {
            fail("decode", code, hex, encoding == "Legacy" || encoding == "VEX");
            continue;
        }
        compared++;
        std::string flow = "Next";
        bool uses_sp = false, writes_sp = false, faultable = false, flags = false;
        long long stack = 0;
        std::map<int, std::string> ops;
        std::istringstream fields(rest);
        std::string field;
        while (fields >> field) {
            const auto eq = field.find('=');
            if (eq == std::string::npos) continue;
            const std::string key = field.substr(0, eq), value = field.substr(eq + 1);
            if (key == "flow") flow = value;
            else if (key == "stack") stack = std::stoll(value, nullptr, 0);
            else if (key == "fw" || key == "fc" || key == "fs" || key == "fu") flags = true;
            else if (key.size() == 3 && key[0] == 'o' && key[1] == 'p' && isdigit(key[2])) ops[key[2] - '0'] = value;
            else if (key == "r" || key == "w" || key == "rw" || key == "cr" || key == "cw" || key == "rcw") {
                for (const auto& r : Split(value, ';'))
                    if (IsSp(r)) {
                        uses_sp = true;
                        if (key != "r" && key != "cr") writes_sp = true;
                    }
            } else if (key == "rm" || key == "wm" || key == "rwm" || key == "cwm" || key == "crm" || key == "rcwm") {
                const std::string address = Split(value, ';')[0];
                const auto colon = address.find(':');
                const std::string segment = colon == std::string::npos ? "" : address.substr(0, colon);
                const std::string regs = colon == std::string::npos ? address : address.substr(colon + 1);
                bool sp = false;
                for (auto term : Split(regs, '+')) {
                    term = Split(term, '*')[0];
                    if (IsSp(term)) sp = true;
                }
                if (sp) uses_sp = true;
                if (!sp && segment != "fs" && segment != "gs") faultable = true;
            }
        }
        const bool counts = encoding == "Legacy" || encoding == "VEX";
        const Flow f = FlowOf(x);
        if (flow != FlowName(f)) fail("flow", code, hex + " iced " + flow + " zydis " + FlowName(f), counts);
        if (uses_sp != UsesRsp(x)) fail("uses_sp", code, hex + (uses_sp ? " iced yes" : " iced no"), counts);
        if (writes_sp != WritesReg(x, ZYDIS_REGISTER_RSP)) fail("writes_sp", code, hex + (writes_sp ? " iced yes" : " iced no"), counts);
        if (faultable != Faultable(x)) fail("faultable", code, hex + (faultable ? " iced yes" : " iced no"), counts);
        if (flags != RflagsModified(x)) fail("rflags_modified", code, hex + (flags ? " iced yes" : " iced no"), counts);
        if (f != Flow::Call && f != Flow::IndirectCall && f != Flow::Return && x.ins.mnemonic != ZYDIS_MNEMONIC_ENTER &&
            x.ins.mnemonic != ZYDIS_MNEMONIC_LEAVE && f != Flow::Interrupt) {
            const auto mine = StackIncrement(x);
            if ((mine ? *mine : 0) != stack)
                fail("stack", code, hex + " iced " + std::to_string(stack) + " zydis " + std::to_string(mine ? *mine : 0), counts);
        }
        if (int(ops.size()) == OpCount(x)) {
            for (int i = 0; i < OpCount(x); i++)
                if (x.op[i].type == ZYDIS_OPERAND_TYPE_MEMORY && ops[i] != AccessName(AccessOf(x, x.op[i])))
                    fail("mem_access", code, hex + " iced " + ops[i] + " zydis " + AccessName(AccessOf(x, x.op[i])), counts);
        } else {
            fail("op_count", code, hex + " iced " + std::to_string(ops.size()) + " zydis " + std::to_string(OpCount(x)), false);
        }
    }
    std::printf("%zu lines, %zu compared\n", lines, compared);
    for (const auto& [check, codes] : bad) {
        std::printf("%-16s %zu codes differ:", check.c_str(), codes.size());
        int n = 0;
        for (const auto& c : codes) {
            if (n++ == 40) { std::printf(" ..."); break; }
            std::printf(" %s[%s]", c.c_str(), example[check + c].c_str());
        }
        std::printf("\n");
    }
    std::printf("%zu legacy/VEX differences\n", important);
    return important ? 1 : 0;
}
