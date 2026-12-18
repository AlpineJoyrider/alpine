#include "alpine/aarch64/aarch64.hpp"

#include <array>
#include <bit>
#include <vector>

namespace alpine::aarch64 {

namespace {

constexpr std::array op_names{
#define ALPINE_X(name) #name,
    ALPINE_AARCH64_OPS(ALPINE_X)
#undef ALPINE_X
};

constexpr std::array<std::string_view, 16> cond_names{
    "eq", "ne", "hs", "lo", "mi", "pl", "vs", "vc", "hi", "ls", "ge", "lt", "gt", "le", "al", "nv"};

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
    if (is_fpr(r)) {
        char prefix = size == 1 ? 'b' : size == 2 ? 'h' : size == 4 ? 's' : size == 8 ? 'd' : 'q';
        return prefix + std::to_string(hw(r));
    }
    if (r == sp) {
        return size == 4 ? "wsp" : "sp";
    }
    if (r == zr) {
        return size == 4 ? "wzr" : "xzr";
    }
    return (size == 4 ? "w" : "x") + std::to_string(hw(r));
}

mir::instr make(op o, std::initializer_list<mir::operand> operands) {
    return mir::instr{static_cast<u16>(o), 0, operands, {}, {}};
}

mir::instr make_cond(op o, cond c, std::initializer_list<mir::operand> operands) {
    return mir::instr{static_cast<u16>(o), static_cast<u8>(c), operands, {}, {}};
}

mir::instr make_lanes(op o, u32 lane_bytes, std::initializer_list<mir::operand> operands) {
    mir::instr i = make(o, operands);
    i.cond = static_cast<u8>(std::countr_zero(lane_bytes));
    return i;
}

std::string print(const mir::module& m, const mir::function& f) {
    std::string out = "func " + f.name() + (f.is_global() ? " global" : "") + "\n";
    for (usize b = 0; b < f.blocks().size(); ++b) {
        out += f.blocks()[b].name + ":\n";
        for (const mir::instr& i : f.blocks()[b].instrs) {
            auto o = static_cast<op>(i.op);
            std::string text(op_name(o));
            if (o == op::bcc) {
                text = "b." + std::string(cond_name(static_cast<cond>(i.cond)));
            } else if (o == op::stp_pre) {
                text = "stp";
            } else if (o == op::ldp_post) {
                text = "ldp";
            }
            if (text.starts_with("v")) {
                // A vector instruction: its lanes, as in vadd.4s.
                static constexpr std::array<std::string_view, 4> lanes = {".16b", ".8h", ".4s",
                                                                          ".2d"};
                text += lanes[i.cond & 3];
            }
            out += "    " + text;
            for (usize n = 0; n < i.ops.size(); ++n) {
                out += n == 0 ? std::string(text.size() < 8 ? 8 - text.size() : 1, ' ') : ", ";
                const mir::operand& operand = i.ops[n];
                switch (operand.kind) {
                case mir::operand_kind::reg_ref:
                    out += register_name(operand.r, operand.size);
                    break;
                case mir::operand_kind::imm:
                    if (o == op::mrs) {
                        out += operand.imm == id_aa64isar0_el1   ? "id_aa64isar0_el1"
                               : operand.imm == id_aa64isar1_el1 ? "id_aa64isar1_el1"
                               : operand.imm == id_aa64pfr0_el1  ? "id_aa64pfr0_el1"
                                                                : "#" + std::to_string(operand.imm);
                    } else {
                        out += "#" + std::to_string(operand.imm);
                    }
                    break;
                case mir::operand_kind::block:
                    out += f.blocks()[static_cast<usize>(operand.imm)].name;
                    break;
                case mir::operand_kind::symbol:
                    out += m.symbols()[static_cast<usize>(operand.imm)];
                    break;
                case mir::operand_kind::mem: {
                    const mir::memory& mem = operand.mem;
                    std::vector<std::string> terms;
                    if (mem.symbol >= 0) {
                        terms.push_back(m.symbols()[static_cast<usize>(mem.symbol)] +
                                        (mem.got ? "@got" : ""));
                    }
                    if (mem.frame >= 0) {
                        terms.push_back("frame" + std::to_string(mem.frame));
                    }
                    if (mem.base != mir::no_reg) {
                        terms.push_back(register_name(mem.base, 8));
                    }
                    out += "[";
                    for (usize t = 0; t < terms.size(); ++t) {
                        out += (t == 0 ? "" : ", ") + terms[t];
                    }
                    if (o == op::ldp_post) {
                        out += "], #" + std::to_string(mem.disp);
                        break;
                    }
                    if (mem.disp != 0 || terms.empty()) {
                        out += (terms.empty() ? "#" : ", #") + std::to_string(mem.disp);
                    }
                    out += o == op::stp_pre ? "]!" : "]";
                    break;
                }
                }
            }
            if (o == op::csel || o == op::cset || o == op::fcsel) {
                out += ", " + std::string(cond_name(static_cast<cond>(i.cond)));
            }
            out += "\n";
        }
    }
    return out;
}

} // namespace alpine::aarch64
