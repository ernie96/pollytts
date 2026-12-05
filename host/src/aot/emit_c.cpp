// Dynarmic A32 IR to C. Semantics follow Dynarmic's x64 backend (see aot_rt.h for the helpers).
#include "emit_c.h"

#include <cstdio>
#include <functional>
#include <optional>
#include <unordered_map>
#include <vector>

#include "dynarmic/frontend/A32/a32_location_descriptor.h"
#include "dynarmic/frontend/A32/a32_types.h"
#include "dynarmic/ir/basic_block.h"
#include "dynarmic/ir/cond.h"
#include "dynarmic/ir/microinstruction.h"
#include "dynarmic/ir/opcodes.h"
#include "dynarmic/ir/terminal.h"
#include "dynarmic/ir/type.h"
#include "dynarmic/ir/value.h"

namespace aotgen {
namespace {

using namespace Dynarmic;
using IR::Opcode;

std::string hexs(uint64_t v) {
    char b[32];
    std::snprintf(b, sizeof(b), "0x%llx", static_cast<unsigned long long>(v));
    return b;
}

const char* ctype(IR::Type t) {
    switch (t) {
        case IR::Type::U1: return "uint32_t";
        case IR::Type::U8: return "uint8_t";
        case IR::Type::U16: return "uint16_t";
        case IR::Type::U32: return "uint32_t";
        case IR::Type::U64: return "uint64_t";
        case IR::Type::U128: return "V128";
        case IR::Type::NZCVFlags: return "uint32_t";
        default: return nullptr;
    }
}

struct Unsupported {
    std::string what;
};

class Emitter {
public:
    Emitter(IR::Block& block, const RelocMask& relocs, const BlockKey& key, size_t lib_size)
        : block_(block), relocs_(relocs), key_(key), lib_size_(lib_size) {
        size_t n = 0;
        for (auto& inst : block_) index_[&inst] = n++;
        fz_ = (key.upper >> 24) & 1;
        dn_ = (key.upper >> 25) & 1;
        if ((key.upper >> 22) & 3) throw Unsupported{"FPSCR rounding mode other than nearest"};
        if (key.upper & 4) throw Unsupported{"single-step location"};
    }

    std::string run() {
        for (auto& inst : block_) {
            if (inst.GetOpcode() == Opcode::PushRSB) {
                const uint64_t loc = inst.GetArg(0).GetU64();
                call_return_ = loc;
            }
        }
        out_ += "    uint32_t chk = 0;\n    (void)chk;\n";
        if (block_.GetCondition() != IR::Cond::AL) {
            out_ += "    if (!COND(nzcv, " + std::to_string(static_cast<int>(block_.GetCondition())) + ")) {\n";
            out_ += "        ic += " + std::to_string(block_.ConditionFailedCycleCount()) + "u;\n";
            emit_link(block_.ConditionFailedLocation(), "        ", false);
            out_ += "    }\n";
        }
        out_ += "    ic += " + std::to_string(block_.CycleCount()) + "u;\n";
        size_t pos = 0;
        for (auto& inst : block_) {
            emit_inst(inst, pos++);
        }
        emit_terminal(block_.GetTerminal(), "    ", true);
        return out_;
    }

    uint32_t regs_written() const { return regs_written_; }
    uint32_t ext_written() const { return ext_written_; }

    // Whether the block can change the upper location descriptor itself (CPSR.T/IT/E, FPSCR mode).
    bool modifies_upper() const {
        for (const auto& inst : block_) {
            switch (inst.GetOpcode()) {
                case Opcode::A32SetCpsr:
                case Opcode::A32SetFpscr:
                case Opcode::A32BXWritePC:
                case Opcode::A32UpdateUpperLocationDescriptor:
                    return true;
                default:
                    break;
            }
        }
        return false;
    }

private:
    std::string var(const IR::Inst* i) const { return "v" + std::to_string(index_.at(i)); }
    std::string sfx(const IR::Inst* i, const char* s) const { return s + std::to_string(index_.at(i)); }

    // Code address immediates become B + offset (B: guest address of file offset 0 at run time).
    std::string pc_expr(uint32_t pc) const {
        const uint32_t off = pc - kBase1;
        if (pc >= kBase1 && off < lib_size_) return "(B + " + hexs(off) + "u)";
        return hexs(pc) + "u";
    }

    std::string arg(const IR::Inst& inst, size_t pos, size_t a) const {
        const IR::Value v = inst.GetArg(a);
        if (!v.IsImmediate()) return var(v.GetInst());
        const bool rel = pos < relocs_.size() && (relocs_[pos] >> a) & 1;
        switch (v.GetType()) {
            case IR::Type::U1: return v.GetU1() ? "1u" : "0u";
            case IR::Type::U8: return "(uint8_t)" + hexs(v.GetU8());
            case IR::Type::U16: return "(uint16_t)" + hexs(v.GetU16());
            case IR::Type::U32:
                if (rel) return "(B + " + hexs(v.GetU32() - kBase1) + "u)";
                return hexs(v.GetU32()) + "u";
            case IR::Type::U64: return hexs(v.GetU64()) + "ull";
            case IR::Type::NZCVFlags: throw Unsupported{"immediate NZCV argument"};
            default: throw Unsupported{"immediate of unexpected type"};
        }
    }
    uint64_t imm(const IR::Inst& inst, size_t a) const {
        const IR::Value v = inst.GetArg(a);
        if (!v.IsImmediate()) throw Unsupported{IR::GetNameOf(inst.GetOpcode()) + " with a non-constant operand"};
        return v.GetImmediateAsU64();
    }

    void line(const std::string& s) { out_ += "    " + s + "\n"; }
    void def(IR::Inst& inst, const std::string& expr) {
        // Kept only for a side effect (for example setting FPSCR.QC): evaluate, no variable.
        if (!inst.HasUses()) return line("(void)(" + expr + ");");
        line(std::string(ctype(inst.GetType())) + " " + var(&inst) + " = " + expr + ";");
    }

    bool has_pseudo(IR::Inst& inst, Opcode op) { return inst.GetAssociatedPseudoOperation(op) != nullptr; }

    // Markers the driver resolves once it knows which blocks share a C function:
    //   AOT_LINK(off,upper)      direct branch (goto inside the function, else leave it)
    //   AOT_CALL(off,upper,roff,rupper)  direct call returning to roff/rupper
    //   AOT_ICALL(roff,rupper)   indirect call
    //   AOT_IND                  indirect branch (jump-table switch, else leave)
    void emit_link(const IR::LocationDescriptor& loc, const std::string& ind, bool top) {
        const uint32_t pc = static_cast<uint32_t>(loc.Value());
        const uint32_t upper = static_cast<uint32_t>(loc.Value() >> 32);
        const uint32_t off = pc - kBase1;
        if (!(pc >= kBase1 && off < lib_size_)) {
            out_ += ind + "r15 = " + pc_expr(pc) + "; c->upper = " + hexs(upper) + "u;\n";
            out_ += ind + "AOT_EXIT(0);\n";
            return;
        }
        // The driver writes r15 and c->upper only where the target needs them (see write_c.cpp).
        if (top && call_return_) {
            const uint32_t rpc = static_cast<uint32_t>(*call_return_) - kBase1;
            const uint32_t rup = static_cast<uint32_t>(*call_return_ >> 32);
            out_ += ind + "AOT_CALL(" + hexs(off) + "u," + hexs(upper) + "u," + hexs(rpc) + "u," + hexs(rup) + "u);\n";
            return;
        }
        out_ += ind + "AOT_LINK(" + hexs(off) + "u," + hexs(upper) + "u);\n";
    }

    void emit_terminal(const IR::Terminal& t, const std::string& ind, bool top) {
        using namespace IR::Term;
        if (auto* x = boost::get<LinkBlock>(&t)) return emit_link(x->next, ind, top);
        if (auto* x = boost::get<LinkBlockFast>(&t)) return emit_link(x->next, ind, top);
        if (boost::get<ReturnToDispatch>(&t) || boost::get<PopRSBHint>(&t) || boost::get<FastDispatchHint>(&t)) {
            if (top && call_return_) {
                const uint32_t rpc = static_cast<uint32_t>(*call_return_) - kBase1;
                const uint32_t rup = static_cast<uint32_t>(*call_return_ >> 32);
                out_ += ind + "AOT_ICALL(" + hexs(rpc) + "u," + hexs(rup) + "u);\n";
                return;
            }
            out_ += ind + "AOT_IND;\n";
            return;
        }
        if (auto* x = boost::get<If>(&t)) {
            out_ += ind + "if (COND(nzcv, " + std::to_string(static_cast<int>(x->if_)) + ")) {\n";
            emit_terminal(x->then_, ind + "    ", false);
            out_ += ind + "} else {\n";
            emit_terminal(x->else_, ind + "    ", false);
            out_ += ind + "}\n";
            return;
        }
        if (auto* x = boost::get<CheckBit>(&t)) {
            out_ += ind + "if (chk) {\n";
            emit_terminal(x->then_, ind + "    ", false);
            out_ += ind + "} else {\n";
            emit_terminal(x->else_, ind + "    ", false);
            out_ += ind + "}\n";
            return;
        }
        if (auto* x = boost::get<CheckHalt>(&t)) {
            out_ += ind + "if (c->halt) AOT_EXIT(0);\n";
            return emit_terminal(x->else_, ind, false);
        }
        if (boost::get<Interpret>(&t)) throw Unsupported{"Interpret terminal"};
        throw Unsupported{"invalid terminal"};
    }

    void emit_inst(IR::Inst& inst, size_t pos) {
        const Opcode op = inst.GetOpcode();
        auto A = [&](size_t a) { return arg(inst, pos, a); };
        const std::string v = var(&inst);
        switch (op) {
            case Opcode::Void:
            case Opcode::Identity:
            case Opcode::PushRSB:
            case Opcode::A32DataSynchronizationBarrier:
            case Opcode::A32DataMemoryBarrier:
            case Opcode::A32InstructionSynchronizationBarrier:
                return;

            // ---- pseudo-operations: values computed with their parent
            case Opcode::GetCarryFromOp:
                if (inst.GetArg(0).IsImmediate()) throw Unsupported{"flag of a constant"};
                return def(inst, sfx(inst.GetArg(0).GetInst(), "c"));
            case Opcode::GetOverflowFromOp:
                if (inst.GetArg(0).IsImmediate()) throw Unsupported{"flag of a constant"};
                return def(inst, sfx(inst.GetArg(0).GetInst(), "o"));
            case Opcode::GetGEFromOp:
                if (inst.GetArg(0).IsImmediate()) throw Unsupported{"flag of a constant"};
                return def(inst, sfx(inst.GetArg(0).GetInst(), "g"));
            case Opcode::GetNZCVFromOp: {
                if (inst.GetArg(0).IsImmediate()) return def(inst, nz_imm(inst.GetArg(0)));
                IR::Inst* p = inst.GetArg(0).GetInst();
                const Opcode po = p->GetOpcode();
                if (po == Opcode::Add32 || po == Opcode::Sub32) {
                    return def(inst, "FLAGS4(NZ32(" + var(p) + "), " + sfx(p, "c") + ", " + sfx(p, "o") + ")");
                }
                if (po == Opcode::Add64 || po == Opcode::Sub64) {
                    return def(inst, "FLAGS4(NZ64(" + var(p) + "), " + sfx(p, "c") + ", " + sfx(p, "o") + ")");
                }
                return def(inst, nz_of(*p));
            }
            case Opcode::GetNZFromOp:
                if (inst.GetArg(0).IsImmediate()) return def(inst, nz_imm(inst.GetArg(0)));
                return def(inst, nz_of(*inst.GetArg(0).GetInst()));
            case Opcode::GetCFlagFromNZCV: return def(inst, "((" + A(0) + " >> 29) & 1u)");
            case Opcode::NZCVFromPackedFlags: return def(inst, "(" + A(0) + " & 0xF0000000u)");

            // ---- A32 state
            case Opcode::A32SetCheckBit: return line("chk = " + A(0) + ";");
            case Opcode::A32GetRegister:
                return def(inst, "r" + std::to_string(A32::RegNumber(inst.GetArg(0).GetA32RegRef())));
            case Opcode::A32SetRegister: {
                const size_t n = A32::RegNumber(inst.GetArg(0).GetA32RegRef());
                regs_written_ |= 1u << n;
                return line("r" + std::to_string(n) + " = " + A(1) + ";");
            }
            // Extension registers are C locals d0-d31 (S2n is the low half of Dn, Qn is D2n:D2n+1).
            case Opcode::A32GetExtendedRegister32: {
                const size_t n = A32::RegNumber(inst.GetArg(0).GetA32ExtRegRef());
                const std::string d = "d" + std::to_string(n / 2);
                return def(inst, n % 2 ? "(uint32_t)(" + d + " >> 32)" : "(uint32_t)" + d);
            }
            case Opcode::A32SetExtendedRegister32: {
                const size_t n = A32::RegNumber(inst.GetArg(0).GetA32ExtRegRef());
                const std::string d = "d" + std::to_string(n / 2);
                ext_written_ |= 1u << (n / 2);
                if (n % 2) return line(d + " = (" + d + " & 0xFFFFFFFFull) | ((uint64_t)" + A(1) + " << 32);");
                return line(d + " = (" + d + " & 0xFFFFFFFF00000000ull) | " + A(1) + ";");
            }
            case Opcode::A32GetExtendedRegister64:
                return def(inst, "d" + std::to_string(A32::RegNumber(inst.GetArg(0).GetA32ExtRegRef())));
            case Opcode::A32SetExtendedRegister64: {
                const size_t n = A32::RegNumber(inst.GetArg(0).GetA32ExtRegRef());
                ext_written_ |= 1u << n;
                return line("d" + std::to_string(n) + " = " + A(1) + ";");
            }
            case Opcode::A32GetVector: {
                const auto r = inst.GetArg(0).GetA32ExtRegRef();
                const size_t n = A32::RegNumber(r);
                if (A32::IsDoubleExtReg(r)) return def(inst, "VMAKE(d" + std::to_string(n) + ", 0)");
                return def(inst, "VMAKE(d" + std::to_string(2 * n) + ", d" + std::to_string(2 * n + 1) + ")");
            }
            case Opcode::A32SetVector: {
                const auto r = inst.GetArg(0).GetA32ExtRegRef();
                const size_t n = A32::RegNumber(r);
                if (A32::IsDoubleExtReg(r)) {
                    ext_written_ |= 1u << n;
                    return line("d" + std::to_string(n) + " = " + A(1) + ".lo;");
                }
                ext_written_ |= 3u << (2 * n);
                return line("{ const V128 q_ = " + A(1) + "; d" + std::to_string(2 * n) + " = q_.lo; d" +
                            std::to_string(2 * n + 1) + " = q_.hi; }");
            }
            case Opcode::A32GetCpsr: line("c->nzcv = nzcv;"); return def(inst, "GETCPSR(c)");
            case Opcode::A32SetCpsr: return line("SETCPSR(c, " + A(0) + "); nzcv = c->nzcv;");
            case Opcode::A32SetCpsrNZCV: return line("nzcv = " + A(0) + ";");
            case Opcode::A32SetCpsrNZCVRaw: return line("nzcv = " + A(0) + " & 0xF0000000u;");
            case Opcode::A32SetCpsrNZCVQ:
                return line("nzcv = " + A(0) + " & 0xF0000000u; c->q = (" + A(0) + " >> 27) & 1u;");
            case Opcode::A32SetCpsrNZ:
                return line("nzcv = (nzcv & 0x30000000u) | (" + A(0) + " & 0xC0000000u);");
            case Opcode::A32SetCpsrNZC: {
                const std::string nz = inst.GetArg(0).IsImmediate() ? "0u" : A(0) + " & 0xC0000000u";
                return line("nzcv = (nzcv & 0x10000000u) | (" + nz + ") | (" + A(1) + " << 29);");
            }
            case Opcode::A32GetCFlag: return def(inst, "((nzcv >> 29) & 1u)");
            case Opcode::A32OrQFlag: return line("c->q |= " + A(0) + ";");
            case Opcode::A32GetGEFlags: return def(inst, "c->ge");
            case Opcode::A32SetGEFlags: return line("c->ge = " + A(0) + ";");
            case Opcode::A32SetGEFlagsCompressed: return line("c->ge = GE_EXPAND(" + A(0) + ");");
            case Opcode::A32BXWritePC: {
                const uint32_t upper_wo_t =
                    static_cast<uint32_t>(A32::LocationDescriptor{block_.EndLocation()}.SetSingleStepping(false).UniqueHash() >> 32) &
                    0xFFFFFFFEu;
                return line("{ const uint32_t t_ = " + A(0) + " & 1u; r15 = " + A(0) +
                            " & (t_ ? 0xFFFFFFFEu : 0xFFFFFFFCu); c->upper = " + hexs(upper_wo_t) + "u | t_; }");
            }
            case Opcode::A32UpdateUpperLocationDescriptor: {
                for (auto& i : block_) {
                    if (i.GetOpcode() == Opcode::A32BXWritePC) return;
                }
                const uint32_t end_upper = static_cast<uint32_t>(block_.EndLocation().Value() >> 32);
                const uint32_t start_upper = static_cast<uint32_t>(block_.Location().Value() >> 32);
                if (end_upper != start_upper) line("c->upper = " + hexs(end_upper) + "u;");
                return;
            }
            case Opcode::A32CallSupervisor: return line("AOT_SYNC; c->svc(c, " + A(0) + "); AOT_RELOAD;");
            case Opcode::A32ExceptionRaised:
                return line("AOT_SYNC; c->exception(c, " + A(0) + ", " + hexs(imm(inst, 1)) + "u); AOT_RELOAD;");
            case Opcode::A32GetFpscr: return def(inst, "GETFPSCR(c)");
            case Opcode::A32SetFpscr: return line("SETFPSCR(c, " + A(0) + ");");
            case Opcode::A32GetFpscrNZCV: return def(inst, "c->fpsr_nzcv");
            case Opcode::A32SetFpscrNZCV: return line("c->fpsr_nzcv = " + A(0) + " & 0xF0000000u;");
            case Opcode::A32ClearExclusive: return line("c->exclusive_state = 0;");
            case Opcode::A32CoprocGetOneWord: {
                const auto ci = inst.GetArg(0).GetCoprocInfo();
                if (ci[0] == 15 && ci[1] == 0 && ci[2] == 0 && ci[3] == 13 && ci[4] == 0 && ci[5] == 3) return def(inst, "c->tpidruro");
                if (ci[0] == 15 && ci[1] == 0 && ci[2] == 0 && ci[3] == 13 && ci[4] == 0 && ci[5] == 2) return def(inst, "c->tpidrurw");
                throw Unsupported{"coprocessor read"};
            }
            case Opcode::A32CoprocSendOneWord: {
                const auto ci = inst.GetArg(0).GetCoprocInfo();
                if (ci[0] == 15 && ci[1] == 0 && ci[2] == 0 && ci[3] == 7 && (ci[4] == 5 || ci[4] == 10)) return;
                if (ci[0] == 15 && ci[1] == 0 && ci[2] == 0 && ci[3] == 13 && ci[4] == 0 && ci[5] == 2) {
                    return line("c->tpidrurw = " + A(1) + ";");
                }
                throw Unsupported{"coprocessor write"};
            }

            // ---- memory
            case Opcode::A32ReadMemory8: return def(inst, "RD8(M, " + A(1) + ")");
            case Opcode::A32ReadMemory16: return def(inst, "RD16(M, " + A(1) + ")");
            case Opcode::A32ReadMemory32: return def(inst, "RD32(M, " + A(1) + ")");
            case Opcode::A32ReadMemory64: return def(inst, "RD64(M, " + A(1) + ")");
            case Opcode::A32WriteMemory8: return line("WR8(M, " + A(1) + ", " + A(2) + ");");
            case Opcode::A32WriteMemory16: return line("WR16(M, " + A(1) + ", " + A(2) + ");");
            case Opcode::A32WriteMemory32: return line("WR32(M, " + A(1) + ", " + A(2) + ");");
            case Opcode::A32WriteMemory64: return line("WR64(M, " + A(1) + ", " + A(2) + ");");
            case Opcode::A32ExclusiveReadMemory8: return def(inst, "(uint8_t)EXRD(c, M, " + A(1) + ", 1)");
            case Opcode::A32ExclusiveReadMemory16: return def(inst, "(uint16_t)EXRD(c, M, " + A(1) + ", 2)");
            case Opcode::A32ExclusiveReadMemory32: return def(inst, "(uint32_t)EXRD(c, M, " + A(1) + ", 4)");
            case Opcode::A32ExclusiveReadMemory64: return def(inst, "EXRD(c, M, " + A(1) + ", 8)");
            case Opcode::A32ExclusiveWriteMemory8: return def(inst, "EXWR(c, M, " + A(1) + ", " + A(2) + ", 1)");
            case Opcode::A32ExclusiveWriteMemory16: return def(inst, "EXWR(c, M, " + A(1) + ", " + A(2) + ", 2)");
            case Opcode::A32ExclusiveWriteMemory32: return def(inst, "EXWR(c, M, " + A(1) + ", " + A(2) + ", 4)");
            case Opcode::A32ExclusiveWriteMemory64: return def(inst, "EXWR(c, M, " + A(1) + ", " + A(2) + ", 8)");

            // ---- integer with flag outputs
            case Opcode::Add32:
            case Opcode::Sub32:
            case Opcode::Add64:
            case Opcode::Sub64: {
                const bool is64 = op == Opcode::Add64 || op == Opcode::Sub64;
                const bool sub = op == Opcode::Sub32 || op == Opcode::Sub64;
                const std::string b = sub ? "~" + A(1) : A(1);
                line("uint32_t " + sfx(&inst, "c") + ", " + sfx(&inst, "o") + ";");
                def(inst, std::string(is64 ? "ADD64F(" : "ADD32F(") + A(0) + ", " + b + ", " + A(2) + ", &" +
                              sfx(&inst, "c") + ", &" + sfx(&inst, "o") + ")");
                line("(void)" + sfx(&inst, "c") + "; (void)" + sfx(&inst, "o") + ";");
                return;
            }
            case Opcode::LogicalShiftLeft32: return shift_with_carry(inst, "LSL32", A(0), A(1), A(2));
            case Opcode::LogicalShiftRight32: return shift_with_carry(inst, "LSR32", A(0), A(1), A(2));
            case Opcode::ArithmeticShiftRight32: return shift_with_carry(inst, "ASR32", A(0), A(1), A(2));
            case Opcode::RotateRight32: return shift_with_carry(inst, "ROR32", A(0), A(1), A(2));
            case Opcode::RotateRightExtended: {
                line("uint32_t " + sfx(&inst, "c") + ";");
                def(inst, "RRX32(" + A(0) + ", " + A(1) + ", &" + sfx(&inst, "c") + ")");
                line("(void)" + sfx(&inst, "c") + ";");
                return;
            }
            case Opcode::MostSignificantWord:
                line("const uint32_t " + sfx(&inst, "c") + " = (uint32_t)(" + A(0) + " >> 31) & 1u; (void)" + sfx(&inst, "c") + ";");
                return def(inst, "(uint32_t)(" + A(0) + " >> 32)");
            case Opcode::SignedSaturation:
            case Opcode::UnsignedSaturation:
                line("uint32_t " + sfx(&inst, "o") + ";");
                def(inst, std::string(op == Opcode::SignedSaturation ? "SSATN(" : "USATN(") + A(0) + ", " + A(1) + ", &" +
                              sfx(&inst, "o") + ")");
                line("(void)" + sfx(&inst, "o") + ";");
                return;
            case Opcode::PackedAddU8: return packed_ge(inst, "PADDU8", A(0), A(1));
            case Opcode::PackedSubU8: return packed_ge(inst, "PSUBU8", A(0), A(1));
            case Opcode::PackedAddS8: return packed_ge(inst, "PADDS8", A(0), A(1));
            case Opcode::PackedSubS8: return packed_ge(inst, "PSUBS8", A(0), A(1));
            case Opcode::PackedAddU16: return packed_ge(inst, "PADDU16", A(0), A(1));
            case Opcode::PackedSubU16: return packed_ge(inst, "PSUBU16", A(0), A(1));
            case Opcode::PackedAddS16: return packed_ge(inst, "PADDS16", A(0), A(1));
            case Opcode::PackedSubS16: return packed_ge(inst, "PSUBS16", A(0), A(1));

            // VTBL/VTBX: the table is not a value of its own; the lookup reads its operands.
            case Opcode::VectorTable:
                if (inst.UseCount() != 1) throw Unsupported{"VectorTable used more than once"};
                return;
            case Opcode::VectorTableLookup64: {
                if (inst.GetArg(1).IsImmediate() || inst.GetArg(1).GetInst()->GetOpcode() != Opcode::VectorTable) {
                    throw Unsupported{"VectorTableLookup64 without a VectorTable"};
                }
                const IR::Inst& table = *inst.GetArg(1).GetInst();
                const size_t table_pos = index_.at(&table);
                std::string parts;
                int n = 0;
                for (size_t k = 0; k < 4; ++k) {
                    if (table.GetArg(k).IsEmpty()) {
                        parts += ", 0ull";
                    } else {
                        parts += ", " + arg(table, table_pos, k);
                        n = static_cast<int>(k) + 1;
                    }
                }
                return def(inst, "VTBL64(" + A(0) + ", " + A(2) + ", " + std::to_string(n) + parts + ")");
            }

            default: break;
        }
        if (fp_width(op)) return emit_fp_typed(inst, pos);
        const std::string e = simple(inst, pos);
        if (e.empty()) throw Unsupported{IR::GetNameOf(op)};
        def(inst, e);
    }

    // Floating-point arithmetic kept as float/double values (fN) so that chains of operations do
    // not move through integer registers; the bit pattern vN is made only if something else uses it.
    static int fp_width(Opcode op) {
        switch (op) {
            case Opcode::FPAdd32: case Opcode::FPSub32: case Opcode::FPMul32: case Opcode::FPDiv32:
            case Opcode::FPMulAdd32: case Opcode::FPMulSub32: case Opcode::FPSqrt32: case Opcode::FPNeg32:
            case Opcode::FPAbs32:
                return 32;
            case Opcode::FPAdd64: case Opcode::FPSub64: case Opcode::FPMul64: case Opcode::FPDiv64:
            case Opcode::FPMulAdd64: case Opcode::FPMulSub64: case Opcode::FPSqrt64: case Opcode::FPNeg64:
            case Opcode::FPAbs64:
                return 64;
            default:
                return 0;
        }
    }

    std::string fpd(const IR::Inst& inst, size_t pos, size_t a, int width) const {
        const IR::Value v = inst.GetArg(a);
        if (!v.IsImmediate() && fp_width(v.GetInst()->GetOpcode()) == width) return "f" + std::to_string(index_.at(v.GetInst()));
        return std::string(width == 64 ? "F64(" : "F32(") + arg(inst, pos, a) + ")";
    }

    void emit_fp_typed(IR::Inst& inst, size_t pos) {
        const Opcode op = inst.GetOpcode();
        const int w = fp_width(op);
        const std::string sfx_t = w == 64 ? "64D(" : "32F(";
        std::string name;
        switch (op) {
            case Opcode::FPAdd32: case Opcode::FPAdd64: name = "FADD"; break;
            case Opcode::FPSub32: case Opcode::FPSub64: name = "FSUB"; break;
            case Opcode::FPMul32: case Opcode::FPMul64: name = "FMUL"; break;
            case Opcode::FPDiv32: case Opcode::FPDiv64: name = "FDIV"; break;
            case Opcode::FPMulAdd32: case Opcode::FPMulAdd64: name = "FMULADD"; break;
            case Opcode::FPMulSub32: case Opcode::FPMulSub64: name = "FMULSUB"; break;
            case Opcode::FPSqrt32: case Opcode::FPSqrt64: name = "FSQRT"; break;
            case Opcode::FPNeg32: case Opcode::FPNeg64: name = "FNEG"; break;
            default: name = "FABS"; break;
        }
        std::string e = name + sfx_t;
        const size_t nargs = (name == "FMULADD" || name == "FMULSUB") ? 3 : (name == "FNEG" || name == "FABS" || name == "FSQRT") ? 1 : 2;
        for (size_t a = 0; a < nargs; ++a) e += (a ? ", " : "") + fpd(inst, pos, a, w);
        if (name != "FNEG" && name != "FABS") e += fpflags();
        e += ")";
        const std::string f = "f" + std::to_string(index_.at(&inst));
        line(std::string(w == 64 ? "double " : "float ") + f + " = " + e + ";");
        bool bits_needed = false;
        for (const auto& user : block_) {
            for (size_t a = 0; a < user.NumArgs(); ++a) {
                const IR::Value v = user.GetArg(a);
                if (!v.IsImmediate() && v.GetInst() == &inst && fp_width(user.GetOpcode()) != w) bits_needed = true;
            }
        }
        if (bits_needed) line(std::string(w == 64 ? "uint64_t " : "uint32_t ") + var(&inst) + " = " + (w == 64 ? "U64F(" : "U32F(") + f + ");");
        else line("(void)" + f + ";");
    }

    static std::string nz_imm(const IR::Value& v) {
        const uint64_t x = v.GetImmediateAsU64();
        const int bits = v.GetType() == IR::Type::U64 ? 64 : v.GetType() == IR::Type::U32 ? 32 : v.GetType() == IR::Type::U16 ? 16 : 8;
        const bool n = (x >> (bits - 1)) & 1;
        const bool z = (bits == 64 ? x : (x & ((uint64_t(1) << bits) - 1))) == 0;
        return hexs((n ? 0x80000000u : 0u) | (z ? 0x40000000u : 0u)) + "u";
    }

    std::string nz_of(IR::Inst& p) {
        switch (p.GetType()) {
            case IR::Type::U64: return "NZ64(" + var(&p) + ")";
            case IR::Type::U32: return "NZ32(" + var(&p) + ")";
            case IR::Type::U8: return "NZ32((uint32_t)(int32_t)(int8_t)" + var(&p) + ")";
            case IR::Type::U16: return "NZ32((uint32_t)(int32_t)(int16_t)" + var(&p) + ")";
            default: throw Unsupported{"NZ of unexpected type"};
        }
    }

    void shift_with_carry(IR::Inst& inst, const char* fn, const std::string& a, const std::string& s, const std::string& cin) {
        line("uint32_t " + sfx(&inst, "c") + ";");
        def(inst, std::string(fn) + "(" + a + ", " + s + ", " + cin + ", &" + sfx(&inst, "c") + ")");
        line("(void)" + sfx(&inst, "c") + ";");
    }
    void packed_ge(IR::Inst& inst, const char* fn, const std::string& a, const std::string& b) {
        line("uint32_t " + sfx(&inst, "g") + ";");
        def(inst, std::string(fn) + "(" + a + ", " + b + ", &" + sfx(&inst, "g") + ")");
        line("(void)" + sfx(&inst, "g") + ";");
    }

    std::string fpflags() const { return ", " + std::to_string(fz_) + ", " + std::to_string(dn_); }

    // ASIMD floating point uses the standard FPSCR value (flush to zero, default NaN) unless the
    // instruction is FPSCR-controlled.
    std::string vflags(IR::Inst& inst, size_t a) {
        if (imm(inst, a)) return fpflags();
        return ", 1, 1";
    }
    std::string vfz(IR::Inst& inst, size_t a) {
        if (imm(inst, a)) return ", " + std::to_string(fz_);
        return ", 1";
    }

    void require_nearest(IR::Inst& inst, size_t a) {
        if (imm(inst, a) != 0) throw Unsupported{IR::GetNameOf(inst.GetOpcode()) + " with non-nearest rounding"};
    }
    void require_standard_fpscr(IR::Inst& inst, size_t a) {
        if (imm(inst, a) != 0) throw Unsupported{IR::GetNameOf(inst.GetOpcode()) + " controlled by FPSCR"};
    }

    // Opcodes that are a single expression of their arguments.
    std::string simple(IR::Inst& inst, size_t pos) {
        auto A = [&](size_t a) { return arg(inst, pos, a); };
        const std::string fz = std::to_string(fz_);
        switch (inst.GetOpcode()) {
            case Opcode::Pack2x32To1x64: return "(((uint64_t)" + A(1) + " << 32) | " + A(0) + ")";
            case Opcode::LeastSignificantWord: return "(uint32_t)" + A(0);
            case Opcode::LeastSignificantHalf: return "(uint16_t)" + A(0);
            case Opcode::LeastSignificantByte: return "(uint8_t)" + A(0);
            case Opcode::MostSignificantBit: return "(" + A(0) + " >> 31)";
            case Opcode::IsZero32: return "(" + A(0) + " == 0)";
            case Opcode::IsZero64: return "(uint32_t)(" + A(0) + " == 0)";
            case Opcode::TestBit: return "(uint32_t)((" + A(0) + " >> " + A(1) + ") & 1u)";
            case Opcode::ConditionalSelect32:
            case Opcode::ConditionalSelect64:
                return "(COND(nzcv, " + std::to_string(static_cast<int>(inst.GetArg(0).GetCond())) + ") ? " + A(1) + " : " + A(2) + ")";
            case Opcode::LogicalShiftLeft64: return "LSL64(" + A(0) + ", " + A(1) + ")";
            case Opcode::LogicalShiftRight64: return "LSR64(" + A(0) + ", " + A(1) + ")";
            case Opcode::ArithmeticShiftRight64: return "ASR64(" + A(0) + ", " + A(1) + ")";
            case Opcode::RotateRight64: return "ROR64(" + A(0) + ", " + A(1) + ")";
            case Opcode::LogicalShiftLeftMasked32: return "LSLM32(" + A(0) + ", (uint8_t)" + A(1) + ")";
            case Opcode::LogicalShiftRightMasked32: return "LSRM32(" + A(0) + ", (uint8_t)" + A(1) + ")";
            case Opcode::ArithmeticShiftRightMasked32: return "ASRM32(" + A(0) + ", (uint8_t)" + A(1) + ")";
            case Opcode::RotateRightMasked32: return "RORM32(" + A(0) + ", (uint8_t)" + A(1) + ")";
            case Opcode::Mul32: return "(" + A(0) + " * " + A(1) + ")";
            case Opcode::Mul64: return "(" + A(0) + " * " + A(1) + ")";
            case Opcode::SignedMultiplyHigh64:
            case Opcode::UnsignedMultiplyHigh64: return "";
            case Opcode::UnsignedDiv32: return "UDIV32(" + A(0) + ", " + A(1) + ")";
            case Opcode::SignedDiv32: return "SDIV32(" + A(0) + ", " + A(1) + ")";
            case Opcode::And32:
            case Opcode::And64: return "(" + A(0) + " & " + A(1) + ")";
            case Opcode::AndNot32:
            case Opcode::AndNot64: return "(" + A(0) + " & ~" + A(1) + ")";
            case Opcode::Eor32:
            case Opcode::Eor64: return "(" + A(0) + " ^ " + A(1) + ")";
            case Opcode::Or32:
            case Opcode::Or64: return "(" + A(0) + " | " + A(1) + ")";
            case Opcode::Not32:
            case Opcode::Not64: return "~" + A(0);
            case Opcode::SignExtendByteToWord: return "(uint32_t)(int32_t)(int8_t)" + A(0);
            case Opcode::SignExtendHalfToWord: return "(uint32_t)(int32_t)(int16_t)" + A(0);
            case Opcode::SignExtendByteToLong: return "(uint64_t)(int64_t)(int8_t)" + A(0);
            case Opcode::SignExtendHalfToLong: return "(uint64_t)(int64_t)(int16_t)" + A(0);
            case Opcode::SignExtendWordToLong: return "(uint64_t)(int64_t)(int32_t)" + A(0);
            case Opcode::ZeroExtendByteToWord: return "(uint32_t)" + A(0);
            case Opcode::ZeroExtendHalfToWord: return "(uint32_t)" + A(0);
            case Opcode::ZeroExtendByteToLong: return "(uint64_t)" + A(0);
            case Opcode::ZeroExtendHalfToLong: return "(uint64_t)" + A(0);
            case Opcode::ZeroExtendWordToLong: return "(uint64_t)" + A(0);
            case Opcode::ByteReverseWord: return "BSWAP32(" + A(0) + ")";
            case Opcode::ByteReverseHalf: return "BSWAP16(" + A(0) + ")";
            case Opcode::ByteReverseDual: return "BSWAP64(" + A(0) + ")";
            case Opcode::CountLeadingZeros32: return "CLZ32(" + A(0) + ")";
            case Opcode::CountLeadingZeros64: return "CLZ64(" + A(0) + ")";
            case Opcode::PackedSelect: return "PSEL(" + A(0) + ", " + A(1) + ", " + A(2) + ")";
            case Opcode::PackedSaturatedSubU8: return "PSATSUBU8(" + A(0) + ", " + A(1) + ")";
            case Opcode::PackedSaturatedAddU8: return "PSATADDU8(" + A(0) + ", " + A(1) + ")";
            case Opcode::PackedSaturatedAddS16: return "PSATADDS16(" + A(0) + ", " + A(1) + ")";
            case Opcode::PackedSaturatedSubS16: return "PSATSUBS16(" + A(0) + ", " + A(1) + ")";
            case Opcode::PackedAbsDiffSumU8: return "PABSDIFFSUMU8(" + A(0) + ", " + A(1) + ")";

            // Scalar floating point (FPSCR-controlled).
            case Opcode::FPAdd32: return "FADD32(" + A(0) + ", " + A(1) + fpflags() + ")";
            case Opcode::FPAdd64: return "FADD64(" + A(0) + ", " + A(1) + fpflags() + ")";
            case Opcode::FPSub32: return "FSUB32(" + A(0) + ", " + A(1) + fpflags() + ")";
            case Opcode::FPSub64: return "FSUB64(" + A(0) + ", " + A(1) + fpflags() + ")";
            case Opcode::FPMul32: return "FMUL32(" + A(0) + ", " + A(1) + fpflags() + ")";
            case Opcode::FPMul64: return "FMUL64(" + A(0) + ", " + A(1) + fpflags() + ")";
            case Opcode::FPDiv32: return "FDIV32(" + A(0) + ", " + A(1) + fpflags() + ")";
            case Opcode::FPDiv64: return "FDIV64(" + A(0) + ", " + A(1) + fpflags() + ")";
            case Opcode::FPMulAdd32: return "FMULADD32(" + A(0) + ", " + A(1) + ", " + A(2) + fpflags() + ")";
            case Opcode::FPMulAdd64: return "FMULADD64(" + A(0) + ", " + A(1) + ", " + A(2) + fpflags() + ")";
            case Opcode::FPMulSub32: return "FMULSUB32(" + A(0) + ", " + A(1) + ", " + A(2) + fpflags() + ")";
            case Opcode::FPMulSub64: return "FMULSUB64(" + A(0) + ", " + A(1) + ", " + A(2) + fpflags() + ")";
            case Opcode::FPSqrt32: return "FSQRT32(" + A(0) + fpflags() + ")";
            case Opcode::FPSqrt64: return "FSQRT64(" + A(0) + fpflags() + ")";
            case Opcode::FPAbs32: return "FABS32(" + A(0) + ")";
            case Opcode::FPAbs64: return "FABS64(" + A(0) + ")";
            case Opcode::FPNeg32: return "FNEG32(" + A(0) + ")";
            case Opcode::FPNeg64: return "FNEG64(" + A(0) + ")";
            case Opcode::FPCompare32: return "FCMP32(" + A(0) + ", " + A(1) + ", " + fz + ")";
            case Opcode::FPCompare64: return "FCMP64(" + A(0) + ", " + A(1) + ", " + fz + ")";
            case Opcode::FPSingleToDouble: return "FS2D(" + A(0) + fpflags() + ")";
            case Opcode::FPDoubleToSingle: require_nearest(inst, 1); return "FD2S(" + A(0) + fpflags() + ")";
            case Opcode::FPSingleToFixedS32:
                return "FS2FIXS32(" + A(0) + ", " + std::to_string(imm(inst, 1)) + ", " + std::to_string(imm(inst, 2)) + ", " + fz + ")";
            case Opcode::FPSingleToFixedU32:
                return "FS2FIXU32(" + A(0) + ", " + std::to_string(imm(inst, 1)) + ", " + std::to_string(imm(inst, 2)) + ", " + fz + ")";
            case Opcode::FPDoubleToFixedS32:
                return "FD2FIXS32(" + A(0) + ", " + std::to_string(imm(inst, 1)) + ", " + std::to_string(imm(inst, 2)) + ", " + fz + ")";
            case Opcode::FPDoubleToFixedU32:
                return "FD2FIXU32(" + A(0) + ", " + std::to_string(imm(inst, 1)) + ", " + std::to_string(imm(inst, 2)) + ", " + fz + ")";
            case Opcode::FPFixedS32ToSingle:
                require_nearest(inst, 2);
                return "FFIXS2S(" + A(0) + ", " + std::to_string(imm(inst, 1)) + ", " + fz + ")";
            case Opcode::FPFixedU32ToSingle:
                require_nearest(inst, 2);
                return "FFIXU2S(" + A(0) + ", " + std::to_string(imm(inst, 1)) + ", " + fz + ")";
            case Opcode::FPFixedS32ToDouble:
                require_nearest(inst, 2);
                return "FFIXS2D(" + A(0) + ", " + std::to_string(imm(inst, 1)) + ")";
            case Opcode::FPFixedU32ToDouble:
                require_nearest(inst, 2);
                return "FFIXU2D(" + A(0) + ", " + std::to_string(imm(inst, 1)) + ")";

            // Vectors.
            case Opcode::ZeroVector: return "VZERO()";
            case Opcode::VectorAnd: return "VAND(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorAndNot: return "VANDNOT(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorOr: return "VOR(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorEor: return "VEOR(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorNot: return "VNOT(" + A(0) + ")";
            case Opcode::VectorZeroUpper: return "VZEROUPPER(" + A(0) + ")";
            case Opcode::VectorBroadcast8: return "VBCAST8(" + A(0) + ")";
            case Opcode::VectorBroadcast16: return "VBCAST16(" + A(0) + ")";
            case Opcode::VectorBroadcast32: return "VBCAST32(" + A(0) + ")";
            case Opcode::VectorBroadcast64: return "VBCAST64(" + A(0) + ")";
            case Opcode::VectorBroadcastLower8: return "VBCASTLO8(" + A(0) + ")";
            case Opcode::VectorBroadcastLower16: return "VBCASTLO16(" + A(0) + ")";
            case Opcode::VectorBroadcastLower32: return "VBCASTLO32(" + A(0) + ")";
            case Opcode::VectorGetElement8: return "VGET8(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorGetElement16: return "VGET16(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorGetElement32: return "VGET32(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorGetElement64: return "VGET64(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorSetElement8: return "VSET8(" + A(0) + ", " + A(1) + ", " + A(2) + ")";
            case Opcode::VectorSetElement16: return "VSET16(" + A(0) + ", " + A(1) + ", " + A(2) + ")";
            case Opcode::VectorSetElement32: return "VSET32(" + A(0) + ", " + A(1) + ", " + A(2) + ")";
            case Opcode::VectorSetElement64: return "VSET64(" + A(0) + ", " + A(1) + ", " + A(2) + ")";
            case Opcode::VectorAdd8: return "VADD8(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorAdd16: return "VADD16(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorAdd32: return "VADD32(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorAdd64: return "VADD64(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorSub8: return "VSUB8(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorSub16: return "VSUB16(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorSub32: return "VSUB32(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorSub64: return "VSUB64(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorEqual8: return "VEQ8(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorZeroExtend8: return "VZEXT8(" + A(0) + ")";
            case Opcode::VectorZeroExtend16: return "VZEXT16(" + A(0) + ")";
            case Opcode::VectorZeroExtend32: return "VZEXT32(" + A(0) + ")";
            case Opcode::VectorLogicalShiftLeft64: return "VSHL64(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorLogicalShiftRight64: return "VSHR64(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorLogicalShiftLeft32: return "VSHL32(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorLogicalShiftRight32: return "VSHR32(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorPairedAddLower8: return "VPADDLO8(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorGreaterS8: return "VGTS8(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorGreaterS16: return "VGTS16(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorGreaterS32: return "VGTS32(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorGreaterS64: return "VGTS64(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorLogicalVShift8: return "VUSHL8(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorLogicalVShift16: return "VUSHL16(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorLogicalVShift32: return "VUSHL32(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorLogicalVShift64: return "VUSHL64(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorAbs8: return "VABS8(" + A(0) + ")";
            case Opcode::VectorAbs16: return "VABS16(" + A(0) + ")";
            case Opcode::VectorAbs32: return "VABS32(" + A(0) + ")";
            case Opcode::VectorAbs64: return "VABS64(" + A(0) + ")";
            case Opcode::VectorPairedAddSignedWiden8: return "VPADDLS8(" + A(0) + ")";
            case Opcode::VectorPairedAddSignedWiden16: return "VPADDLS16(" + A(0) + ")";
            case Opcode::VectorPairedAddSignedWiden32: return "VPADDLS32(" + A(0) + ")";
            case Opcode::VectorPairedAddUnsignedWiden8: return "VPADDLU8(" + A(0) + ")";
            case Opcode::VectorPairedAddUnsignedWiden16: return "VPADDLU16(" + A(0) + ")";
            case Opcode::VectorPairedAddUnsignedWiden32: return "VPADDLU32(" + A(0) + ")";
            case Opcode::VectorArithmeticVShift8: return "VSSHL8(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorArithmeticVShift16: return "VSSHL16(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorArithmeticVShift32: return "VSSHL32(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorArithmeticVShift64: return "VSSHL64(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorSignedSaturatedNarrowToSigned16: return "VQMOVNS16(" + A(0) + ", &c->fpsr_qc)";
            case Opcode::VectorSignedSaturatedNarrowToSigned32: return "VQMOVNS32(" + A(0) + ", &c->fpsr_qc)";
            case Opcode::VectorSignedSaturatedNarrowToSigned64: return "VQMOVNS64(" + A(0) + ", &c->fpsr_qc)";
            case Opcode::VectorSignedSaturatedNarrowToUnsigned16: return "VQMOVUNS16(" + A(0) + ", &c->fpsr_qc)";
            case Opcode::VectorSignedSaturatedNarrowToUnsigned32: return "VQMOVUNS32(" + A(0) + ", &c->fpsr_qc)";
            case Opcode::VectorSignedSaturatedNarrowToUnsigned64: return "VQMOVUNS64(" + A(0) + ", &c->fpsr_qc)";
            case Opcode::VectorUnsignedSaturatedNarrow16: return "VQMOVNU16(" + A(0) + ", &c->fpsr_qc)";
            case Opcode::VectorUnsignedSaturatedNarrow32: return "VQMOVNU32(" + A(0) + ", &c->fpsr_qc)";
            case Opcode::VectorUnsignedSaturatedNarrow64: return "VQMOVNU64(" + A(0) + ", &c->fpsr_qc)";
            case Opcode::FPVectorAdd32: return "FVADD32(" + A(0) + ", " + A(1) + vflags(inst, 2) + ")";
            case Opcode::FPVectorSub32: return "FVSUB32(" + A(0) + ", " + A(1) + vflags(inst, 2) + ")";
            case Opcode::FPVectorMul32: return "FVMUL32(" + A(0) + ", " + A(1) + vflags(inst, 2) + ")";
            case Opcode::FPVectorMax32: return "FVMAX32(" + A(0) + ", " + A(1) + vflags(inst, 2) + ")";
            case Opcode::FPVectorMin32: return "FVMIN32(" + A(0) + ", " + A(1) + vflags(inst, 2) + ")";
            case Opcode::FPVectorFromSignedFixed32: require_nearest(inst, 2); return "FVFIXS2S(" + A(0) + ", " + std::to_string(imm(inst, 1)) + vfz(inst, 3) + ")";
            case Opcode::FPVectorFromUnsignedFixed32: require_nearest(inst, 2); return "FVFIXU2S(" + A(0) + ", " + std::to_string(imm(inst, 1)) + vfz(inst, 3) + ")";
            case Opcode::FPVectorToSignedFixed32:
                return "FVTOFIXS32(" + A(0) + ", " + std::to_string(imm(inst, 1)) + ", " + std::to_string(imm(inst, 2)) + vfz(inst, 3) + ")";
            case Opcode::FPVectorToUnsignedFixed32:
                return "FVTOFIXU32(" + A(0) + ", " + std::to_string(imm(inst, 1)) + ", " + std::to_string(imm(inst, 2)) + vfz(inst, 3) + ")";
            // Only the A32 forms (standard FPSCR) are implemented; A64 ones follow the FPCR.
            case Opcode::FPVectorRecipEstimate32: require_standard_fpscr(inst, 1); return "FVRECPE32(" + A(0) + ")";
            case Opcode::FPVectorRSqrtEstimate32: require_standard_fpscr(inst, 1); return "FVRSQRTE32(" + A(0) + ")";
            case Opcode::FPVectorRecipStepFused32: require_standard_fpscr(inst, 2); return "FVRECPS32(" + A(0) + ", " + A(1) + ")";
            case Opcode::FPVectorGreater32: return "FVGT32(" + A(0) + ", " + A(1) + vfz(inst, 2) + ")";
            case Opcode::FPVectorMaxNumeric32: return "FVMAXNUM32(" + A(0) + ", " + A(1) + vflags(inst, 2) + ")";
            case Opcode::VectorRoundingShiftLeftS8: return "VRSHLS8(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorRoundingShiftLeftS16: return "VRSHLS16(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorRoundingShiftLeftS32: return "VRSHLS32(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorRoundingShiftLeftS64: return "VRSHLS64(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorRoundingShiftLeftU8: return "VRSHLU8(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorRoundingShiftLeftU16: return "VRSHLU16(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorRoundingShiftLeftU32: return "VRSHLU32(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorRoundingShiftLeftU64: return "VRSHLU64(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorUnsignedSaturatedShiftLeft8: return "VUQSHL8(" + A(0) + ", " + A(1) + ", &c->fpsr_qc)";
            case Opcode::VectorUnsignedSaturatedShiftLeft16: return "VUQSHL16(" + A(0) + ", " + A(1) + ", &c->fpsr_qc)";
            case Opcode::VectorUnsignedSaturatedShiftLeft32: return "VUQSHL32(" + A(0) + ", " + A(1) + ", &c->fpsr_qc)";
            case Opcode::VectorUnsignedSaturatedShiftLeft64: return "VUQSHL64(" + A(0) + ", " + A(1) + ", &c->fpsr_qc)";
            case Opcode::VectorSignedSaturatedShiftLeft8: return "VSQSHL8(" + A(0) + ", " + A(1) + ", &c->fpsr_qc)";
            case Opcode::VectorSignedSaturatedShiftLeft16: return "VSQSHL16(" + A(0) + ", " + A(1) + ", &c->fpsr_qc)";
            case Opcode::VectorSignedSaturatedShiftLeft32: return "VSQSHL32(" + A(0) + ", " + A(1) + ", &c->fpsr_qc)";
            case Opcode::VectorSignedSaturatedShiftLeft64: return "VSQSHL64(" + A(0) + ", " + A(1) + ", &c->fpsr_qc)";
            case Opcode::VectorSignedSaturatedShiftLeftUnsigned8: return "VSQSHLU8(" + A(0) + ", " + A(1) + ", &c->fpsr_qc)";
            case Opcode::VectorSignedSaturatedShiftLeftUnsigned16: return "VSQSHLU16(" + A(0) + ", " + A(1) + ", &c->fpsr_qc)";
            case Opcode::VectorSignedSaturatedShiftLeftUnsigned32: return "VSQSHLU32(" + A(0) + ", " + A(1) + ", &c->fpsr_qc)";
            case Opcode::VectorSignedSaturatedShiftLeftUnsigned64: return "VSQSHLU64(" + A(0) + ", " + A(1) + ", &c->fpsr_qc)";
            case Opcode::VectorSignedSaturatedDoublingMultiplyHigh16: return "VSQDMULH16(" + A(0) + ", " + A(1) + ", &c->fpsr_qc)";
            case Opcode::VectorSignedSaturatedDoublingMultiplyHigh32: return "VSQDMULH32(" + A(0) + ", " + A(1) + ", &c->fpsr_qc)";
            case Opcode::VectorSignedSaturatedDoublingMultiplyHighRounding16: return "VSQRDMULH16(" + A(0) + ", " + A(1) + ", &c->fpsr_qc)";
            case Opcode::VectorSignedSaturatedDoublingMultiplyHighRounding32: return "VSQRDMULH32(" + A(0) + ", " + A(1) + ", &c->fpsr_qc)";
            case Opcode::VectorPairedAddLower16: return "VPADDLO16(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorPairedAddLower32: return "VPADDLO32(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorReverseElementsInHalfGroups8: return "VREVHALF8(" + A(0) + ")";
            case Opcode::VectorReverseElementsInWordGroups8: return "VREVWORD8(" + A(0) + ")";
            case Opcode::VectorReverseElementsInWordGroups16: return "VREVWORD16(" + A(0) + ")";
            case Opcode::VectorReverseElementsInLongGroups8: return "VREVLONG8(" + A(0) + ")";
            case Opcode::VectorReverseElementsInLongGroups16: return "VREVLONG16(" + A(0) + ")";
            case Opcode::VectorEqual16: return "VEQ16(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorEqual32: return "VEQ32(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorEqual64: return "VEQ64(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorMultiply8: return "VMUL8(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorMultiply16: return "VMUL16(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorMultiply32: return "VMUL32(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorMultiply64: return "VMUL64(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorHalvingAddS8: return "VHADDS8(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorHalvingAddS16: return "VHADDS16(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorHalvingAddS32: return "VHADDS32(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorHalvingAddU8: return "VHADDU8(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorHalvingAddU16: return "VHADDU16(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorHalvingAddU32: return "VHADDU32(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorRoundingHalvingAddU8: return "VRHADDU8(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorRoundingHalvingAddU16: return "VRHADDU16(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorRoundingHalvingAddU32: return "VRHADDU32(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorRoundingHalvingAddS8: return "VRHADDS8(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorRoundingHalvingAddS16: return "VRHADDS16(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorRoundingHalvingAddS32: return "VRHADDS32(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorMaxS8: return "VMAXS8(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorMaxS16: return "VMAXS16(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorMaxS32: return "VMAXS32(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorMaxU8: return "VMAXU8(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorMaxU16: return "VMAXU16(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorMaxU32: return "VMAXU32(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorMinS8: return "VMINS8(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorMinS16: return "VMINS16(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorMinS32: return "VMINS32(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorMinU8: return "VMINU8(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorMinU16: return "VMINU16(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorMinU32: return "VMINU32(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorUnsignedAbsoluteDifference8: return "VABDU8(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorUnsignedAbsoluteDifference16: return "VABDU16(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorUnsignedAbsoluteDifference32: return "VABDU32(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorSignedAbsoluteDifference8: return "VABDS8(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorSignedAbsoluteDifference16: return "VABDS16(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorSignedAbsoluteDifference32: return "VABDS32(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorUnsignedSaturatedAdd8: return "VUQADD8(" + A(0) + ", " + A(1) + ", &c->fpsr_qc)";
            case Opcode::VectorUnsignedSaturatedAdd16: return "VUQADD16(" + A(0) + ", " + A(1) + ", &c->fpsr_qc)";
            case Opcode::VectorUnsignedSaturatedAdd32: return "VUQADD32(" + A(0) + ", " + A(1) + ", &c->fpsr_qc)";
            case Opcode::VectorUnsignedSaturatedSub8: return "VUQSUB8(" + A(0) + ", " + A(1) + ", &c->fpsr_qc)";
            case Opcode::VectorUnsignedSaturatedSub16: return "VUQSUB16(" + A(0) + ", " + A(1) + ", &c->fpsr_qc)";
            case Opcode::VectorUnsignedSaturatedSub32: return "VUQSUB32(" + A(0) + ", " + A(1) + ", &c->fpsr_qc)";
            case Opcode::VectorSignedSaturatedAdd8: return "VSQADD8(" + A(0) + ", " + A(1) + ", &c->fpsr_qc)";
            case Opcode::VectorSignedSaturatedAdd16: return "VSQADD16(" + A(0) + ", " + A(1) + ", &c->fpsr_qc)";
            case Opcode::VectorSignedSaturatedAdd32: return "VSQADD32(" + A(0) + ", " + A(1) + ", &c->fpsr_qc)";
            case Opcode::VectorSignedSaturatedSub8: return "VSQSUB8(" + A(0) + ", " + A(1) + ", &c->fpsr_qc)";
            case Opcode::VectorSignedSaturatedSub16: return "VSQSUB16(" + A(0) + ", " + A(1) + ", &c->fpsr_qc)";
            case Opcode::VectorSignedSaturatedSub32: return "VSQSUB32(" + A(0) + ", " + A(1) + ", &c->fpsr_qc)";
            case Opcode::VectorLogicalShiftLeft8: return "VSHL8(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorLogicalShiftRight8: return "VSHR8(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorLogicalShiftLeft16: return "VSHL16(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorLogicalShiftRight16: return "VSHR16(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorArithmeticShiftRight8: return "VSAR8(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorArithmeticShiftRight16: return "VSAR16(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorArithmeticShiftRight32: return "VSAR32(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorArithmeticShiftRight64: return "VSAR64(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorBroadcastElement8: return "VBCASTEL8(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorBroadcastElement16: return "VBCASTEL16(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorBroadcastElement32: return "VBCASTEL32(" + A(0) + ", " + A(1) + ")";
            case Opcode::VectorSignExtend8: return "VSEXT8(" + A(0) + ")";
            case Opcode::VectorSignExtend16: return "VSEXT16(" + A(0) + ")";
            case Opcode::VectorSignExtend32: return "VSEXT32(" + A(0) + ")";
            case Opcode::VectorNarrow16: return "VNARROW16(" + A(0) + ")";
            case Opcode::VectorNarrow32: return "VNARROW32(" + A(0) + ")";
            case Opcode::VectorNarrow64: return "VNARROW64(" + A(0) + ")";
            case Opcode::VectorReverseElementsInLongGroups32: return "VREVLONG32(" + A(0) + ")";
            case Opcode::VectorExtract: return "VEXTRACT(" + A(0) + ", " + A(1) + ", " + A(2) + ")";
            case Opcode::VectorExtractLower: return "VEXTRACTLO(" + A(0) + ", " + A(1) + ", " + A(2) + ")";
            case Opcode::ZeroExtendLongToQuad: return "VMAKE(" + A(0) + ", 0)";
            default: return "";
        }
    }

    IR::Block& block_;
    const RelocMask& relocs_;
    BlockKey key_;
    size_t lib_size_;
    int fz_ = 0, dn_ = 0;
    std::unordered_map<const IR::Inst*, size_t> index_;
    std::string out_;
    std::optional<uint64_t> call_return_;  // PushRSB location: the block ends in a call
    uint32_t regs_written_ = 0;
    uint32_t ext_written_ = 0;  // bit n: Dn written
};

}  // namespace

EmitResult emit_block(Dynarmic::IR::Block& block, const RelocMask& relocs, const BlockKey& key, size_t lib_size,
                      EmitStats& stats) {
    EmitResult r;
    try {
        Emitter e(block, relocs, key, lib_size);
        r.code = e.run();
        r.regs_written = e.regs_written();
        r.ext_written = e.ext_written();
        r.modifies_upper = e.modifies_upper();
        for (const auto& inst : block) {
            if (inst.IsExclusiveMemoryRead() || inst.IsExclusiveMemoryWrite()) r.uses_exclusive = true;
        }
        r.ok = true;
        stats.blocks++;
        stats.bytes += r.code.size();
    } catch (const Unsupported& u) {
        r.error = "unsupported: " + u.what;
        stats.unsupported[u.what]++;
    }
    return r;
}

void print_emit_stats(const EmitStats& stats) {
    std::fprintf(stderr, "aotgen: emitted %zu blocks, %.1f MB of C\n", stats.blocks, stats.bytes / 1048576.0);
    for (const auto& [what, n] : stats.unsupported) std::fprintf(stderr, "aotgen:   not translated (%s): %zu blocks\n", what.c_str(), n);
}

}  // namespace aotgen
