#include "alpine/x86/x86.hpp"

#include <array>
#include <optional>

namespace alpine::x86 {

namespace {

constexpr std::array op_names{
#define ALPINE_X(name) #name,
    ALPINE_X86_OPS(ALPINE_X)
#undef ALPINE_X
};

constexpr std::array<std::string_view, 16> cond_names{"o", "no", "b", "ae", "e", "ne", "be", "a",
                                                      "s", "ns", "p", "np", "l", "ge", "le", "g"};

constexpr std::array<std::string_view, 16> names64{"rax", "rcx", "rdx", "rbx", "rsp", "rbp",
                                                   "rsi", "rdi", "r8",  "r9",  "r10", "r11",
                                                   "r12", "r13", "r14", "r15"};
constexpr std::array<std::string_view, 8> names32{"eax", "ecx", "edx", "ebx",
                                                  "esp", "ebp", "esi", "edi"};
constexpr std::array<std::string_view, 8> names16{"ax", "cx", "dx", "bx", "sp", "bp", "si", "di"};
constexpr std::array<std::string_view, 8> names8{"al",  "cl",  "dl",  "bl",
                                                 "spl", "bpl", "sil", "dil"};

std::string_view size_keyword(u8 size) {
    switch (size) {
    case 1:
        return "byte";
    case 2:
        return "word";
    case 4:
        return "dword";
    case 16:
        return "xmmword";
    case 32:
        return "ymmword";
    default:
        return "qword";
    }
}

} // namespace

std::string_view op_name(op o) {
    std::string_view name = op_names[static_cast<usize>(o)];
    if (name.ends_with('_')) {
        name.remove_suffix(1);
    }
    return name;
}

std::string_view cond_name(cond c) {
    return cond_names[static_cast<usize>(c)];
}

std::string register_name(mir::reg r, u8 size) {
    if (mir::is_virtual(r)) {
        return "%v" + std::to_string(r - mir::first_virtual) + ":" + std::to_string(size * 8);
    }
    if (is_xmm(r)) {
        return (size == 32 ? "ymm" : "xmm") + std::to_string(hw(r));
    }
    u8 n = hw(r);
    if (n < 8) {
        switch (size) {
        case 1:
            return std::string(names8[n]);
        case 2:
            return std::string(names16[n]);
        case 4:
            return std::string(names32[n]);
        default:
            return std::string(names64[n]);
        }
    }
    std::string name(names64[n]);
    switch (size) {
    case 1:
        return name + "b";
    case 2:
        return name + "w";
    case 4:
        return name + "d";
    default:
        return name;
    }
}

mir::instr make(op o, std::initializer_list<mir::operand> operands) {
    return mir::instr{static_cast<u16>(o), 0, operands, {}, {}};
}

mir::instr make_cond(op o, cond c, std::initializer_list<mir::operand> operands) {
    return mir::instr{static_cast<u16>(o), static_cast<u8>(c), operands, {}, {}};
}

namespace {

/// The real mnemonic of an SSE instruction, which depends on its operand sizes.
std::optional<std::string> sse_mnemonic(const mir::instr& i) {
    auto o = static_cast<op>(i.op);
    auto xmm_size = [&]() -> u8 {
        for (const mir::operand& operand : i.ops) {
            if (operand.kind == mir::operand_kind::reg_ref && is_xmm(operand.r)) {
                return operand.size;
            }
        }
        return 8;
    };
    std::string p = xmm_size() == 4 ? "ss" : "sd";
    switch (o) {
    case op::movq: {
        for (const mir::operand& operand : i.ops) {
            if (!(operand.kind == mir::operand_kind::reg_ref && is_xmm(operand.r))) {
                return operand.size == 4 ? "movd" : "movq";
            }
        }
        return "movq";
    }
    case op::addf:
        return "add" + p;
    case op::subf:
        return "sub" + p;
    case op::mulf:
        return "mul" + p;
    case op::divf:
        return "div" + p;
    case op::ucomif:
        return "ucomi" + p;
    case op::cvtsi2f:
        return "cvtsi2" + p;
    case op::cvttf2si:
        return "cvtt" + p + "2si";
    case op::cvtf2f:
        return i.ops.size() == 2 && i.ops[1].size == 4 ? "cvtss2sd" : "cvtsd2ss";
    default:
        return std::nullopt;
    }
}

} // namespace

std::string print(const mir::module& m, const mir::function& f) {
    std::string out = "func " + f.name() + (f.is_global() ? " global" : "") + "\n";
    for (usize b = 0; b < f.blocks().size(); ++b) {
        out += f.blocks()[b].name + ":\n";
        for (const mir::instr& i : f.blocks()[b].instrs) {
            auto o = static_cast<op>(i.op);
            std::string text(op_name(o));
            if (o == op::setcc || o == op::cmovcc || o == op::jcc) {
                text = text.substr(0, text.size() - 2) +
                       std::string(cond_name(static_cast<cond>(i.cond)));
            }
            text = sse_mnemonic(i).value_or(text);
            out += "    " + text;
            for (usize n = 0; n < i.ops.size(); ++n) {
                out += n == 0 ? std::string(text.size() < 8 ? 8 - text.size() : 1, ' ') : ", ";
                const mir::operand& operand = i.ops[n];
                switch (operand.kind) {
                case mir::operand_kind::reg_ref:
                    out += register_name(operand.r, operand.size);
                    break;
                case mir::operand_kind::imm:
                    out += std::to_string(operand.imm);
                    break;
                case mir::operand_kind::block:
                    out += f.blocks()[static_cast<usize>(operand.imm)].name;
                    break;
                case mir::operand_kind::symbol:
                    out += m.symbols()[static_cast<usize>(operand.imm)];
                    break;
                case mir::operand_kind::mem: {
                    const mir::memory& mem = operand.mem;
                    out += std::string(size_keyword(operand.size)) + " [";
                    bool first = true;
                    auto term = [&](const std::string& t) {
                        out += first ? t : " + " + t;
                        first = false;
                    };
                    if (mem.symbol >= 0) {
                        term(m.symbols()[static_cast<usize>(mem.symbol)] + (mem.got ? "@got" : ""));
                    }
                    if (mem.frame >= 0) {
                        term("frame" + std::to_string(mem.frame));
                    }
                    if (mem.base != mir::no_reg) {
                        term(register_name(mem.base, 8));
                    }
                    if (mem.index != mir::no_reg) {
                        term(register_name(mem.index, 8) + " * " + std::to_string(mem.scale));
                    }
                    if (mem.disp != 0 || first) {
                        if (first) {
                            out += std::to_string(mem.disp);
                        } else if (mem.disp < 0) {
                            out += " - " + std::to_string(-static_cast<i64>(mem.disp));
                        } else {
                            out += " + " + std::to_string(mem.disp);
                        }
                    }
                    out += "]";
                    break;
                }
                }
            }
            out += "\n";
        }
    }
    return out;
}

} // namespace alpine::x86
