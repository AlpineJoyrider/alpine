#include "alpine/x86/encoder.hpp"

#include "alpine/x86/x86.hpp"

#include <algorithm>
#include <optional>

namespace alpine::x86 {

namespace {

using mir::operand;
using mir::operand_kind;

std::unexpected<std::string> fail(std::string message) {
    return std::unexpected(std::move(message));
}

/// A packed SSE2 instruction of the form "xmm, xmm/m128": mandatory prefix and opcode.
struct packed_info {
    u8 prefix;
    u8 opcode;
    /// One source (the r/m operand): VEX encodes no first source for it.
    bool unary = false;
};

std::optional<packed_info> packed(op o) {
    switch (o) {
    case op::paddb:
        return packed_info{0x66, 0xfc};
    case op::paddw:
        return packed_info{0x66, 0xfd};
    case op::paddd:
        return packed_info{0x66, 0xfe};
    case op::paddq:
        return packed_info{0x66, 0xd4};
    case op::psubb:
        return packed_info{0x66, 0xf8};
    case op::psubw:
        return packed_info{0x66, 0xf9};
    case op::psubd:
        return packed_info{0x66, 0xfa};
    case op::psubq:
        return packed_info{0x66, 0xfb};
    case op::pmullw:
        return packed_info{0x66, 0xd5};
    case op::pmuludq:
        return packed_info{0x66, 0xf4};
    case op::pand:
        return packed_info{0x66, 0xdb};
    case op::pandn:
        return packed_info{0x66, 0xdf};
    case op::por:
        return packed_info{0x66, 0xeb};
    case op::pxor:
        return packed_info{0x66, 0xef};
    case op::pcmpeqb:
        return packed_info{0x66, 0x74};
    case op::pcmpeqw:
        return packed_info{0x66, 0x75};
    case op::pcmpeqd:
        return packed_info{0x66, 0x76};
    case op::pcmpgtb:
        return packed_info{0x66, 0x64};
    case op::pcmpgtw:
        return packed_info{0x66, 0x65};
    case op::pcmpgtd:
        return packed_info{0x66, 0x66};
    case op::punpcklqdq:
        return packed_info{0x66, 0x6c};
    case op::punpckhqdq:
        return packed_info{0x66, 0x6d};
    case op::addps:
        return packed_info{0, 0x58};
    case op::addpd:
        return packed_info{0x66, 0x58};
    case op::subps:
        return packed_info{0, 0x5c};
    case op::subpd:
        return packed_info{0x66, 0x5c};
    case op::mulps:
        return packed_info{0, 0x59};
    case op::mulpd:
        return packed_info{0x66, 0x59};
    case op::divps:
        return packed_info{0, 0x5e};
    case op::divpd:
        return packed_info{0x66, 0x5e};
    case op::cvtdq2ps:
        return packed_info{0, 0x5b, true};
    case op::cvttps2dq:
        return packed_info{0xf3, 0x5b, true};
    default:
        return std::nullopt;
    }
}

/// Packed shifts by an immediate: opcode (66 0F op /digit ib).
struct shift_info {
    u8 opcode;
    u8 digit;
};

std::optional<shift_info> packed_shift(op o) {
    switch (o) {
    case op::psllw:
        return shift_info{0x71, 6};
    case op::psrlw:
        return shift_info{0x71, 2};
    case op::psraw:
        return shift_info{0x71, 4};
    case op::pslld:
        return shift_info{0x72, 6};
    case op::psrld:
        return shift_info{0x72, 2};
    case op::psrad:
        return shift_info{0x72, 4};
    case op::psllq:
        return shift_info{0x73, 6};
    case op::psrlq:
        return shift_info{0x73, 2};
    default:
        return std::nullopt;
    }
}

bool fits_i8(i64 v) {
    return v >= -128 && v <= 127;
}
bool fits_i32(i64 v) {
    return v >= INT32_MIN && v <= INT32_MAX;
}

/// Encoding of the ALU group: opcode base for "r/m, r" and the /digit for the immediate forms.
struct alu_info {
    u8 base;
    u8 digit;
};

std::optional<alu_info> alu(op o) {
    switch (o) {
    case op::add:
        return alu_info{0x00, 0};
    case op::or_:
        return alu_info{0x08, 1};
    case op::adc:
        return alu_info{0x10, 2};
    case op::sbb:
        return alu_info{0x18, 3};
    case op::and_:
        return alu_info{0x20, 4};
    case op::sub:
        return alu_info{0x28, 5};
    case op::xor_:
        return alu_info{0x30, 6};
    case op::cmp:
        return alu_info{0x38, 7};
    default:
        return std::nullopt;
    }
}

class emitter {
public:
    std::vector<u8> code;
    std::vector<obj::relocation> relocs;
    struct block_fixup {
        usize position; ///< Offset of the rel32 field.
        u32 block;
    };
    std::vector<block_fixup> block_fixups;

    std::expected<void, std::string> instruction(const mir::instr& i) {
        usize start = code.size();
        pending_pc_ = std::nullopt;
        wide_ = std::ranges::any_of(i.ops, [](const operand& o) {
            return (o.kind == operand_kind::reg_ref || o.kind == operand_kind::mem) && o.size == 32;
        });
        auto result = dispatch(i);
        if (!result) {
            code.resize(start);
            return result;
        }
        if (pending_pc_) {
            // pc-relative fields are relative to the end of the instruction.
            relocs[*pending_pc_].addend -=
                static_cast<i64>(code.size() - relocs[*pending_pc_].offset);
        }
        return {};
    }

    /// Encode SSE instructions with VEX prefixes (set for functions that use ymm registers).
    bool vex = false;

private:
    std::optional<usize> pending_pc_;
    /// Whether the instruction being encoded has a 32-byte operand: VEX.L = 1.
    bool wide_ = false;

    void byte(u8 b) { code.push_back(b); }
    void imm(i64 v, u8 size) {
        for (u8 n = 0; n < size; ++n) {
            byte(static_cast<u8>(static_cast<u64>(v) >> (8 * n)));
        }
    }

    static bool needs_rex_for_byte(const operand& o) {
        return o.kind == operand_kind::reg_ref && o.size == 1 && hw(o.r) >= 4 && hw(o.r) <= 7;
    }

    /// Emits prefixes, REX and opcode bytes, then ModRM for reg_field and the r/m operand.
    std::expected<void, std::string> rm(std::initializer_list<u8> opcode, u8 reg_field,
                                        bool reg_field_is_reg, const operand& rm_op, u8 size,
                                        bool force_rex = false, bool no_w = false) {
        if (size == 2) {
            byte(0x66);
        }
        auto bits = rex_bits(reg_field, reg_field_is_reg, rm_op);
        if (!bits) {
            return std::unexpected(bits.error());
        }
        u8 rex = *bits;
        if (size == 8 && !no_w) {
            rex |= 0x08;
        }
        if (rex != 0 || force_rex || needs_rex_for_byte(rm_op)) {
            byte(0x40 | rex);
        }
        for (u8 b : opcode) {
            byte(b);
        }
        return modrm(reg_field, rm_op);
    }

    /// The REX.R, REX.X and REX.B bits for reg_field and the r/m operand.
    static std::expected<u8, std::string> rex_bits(u8 reg_field, bool reg_field_is_reg,
                                                   const operand& rm_op) {
        u8 rex = 0;
        if (reg_field_is_reg && reg_field >= 8) {
            rex |= 0x04;
        }
        if (rm_op.kind == operand_kind::reg_ref) {
            if (!mir::is_physical(rm_op.r)) {
                return fail("register allocation left a virtual register");
            }
            if (hw(rm_op.r) >= 8) {
                rex |= 0x01;
            }
        } else if (rm_op.kind == operand_kind::mem) {
            const mir::memory& m = rm_op.mem;
            if (m.frame >= 0) {
                return fail("frame object was not lowered");
            }
            if (m.base != mir::no_reg && hw(m.base) >= 8) {
                rex |= 0x01;
            }
            if (m.index != mir::no_reg && hw(m.index) >= 8) {
                rex |= 0x02;
            }
        } else {
            return fail("expected a register or memory operand");
        }
        return rex;
    }

    std::expected<void, std::string> modrm(u8 reg_field, const operand& rm_op) {
        u8 r = reg_field & 7;
        if (rm_op.kind == operand_kind::reg_ref) {
            byte(static_cast<u8>(0xc0 | (r << 3) | (hw(rm_op.r) & 7)));
            return {};
        }
        return memory_operand(r, rm_op.mem);
    }

    std::expected<void, std::string> memory_operand(u8 r, const mir::memory& m) {
        if (m.symbol >= 0) {
            if (m.base != mir::no_reg || m.index != mir::no_reg) {
                return fail("a symbol reference cannot have a base or index register");
            }
            byte(static_cast<u8>((r << 3) | 5)); // [rip + disp32]
            relocs.push_back({code.size(), static_cast<u32>(m.symbol),
                              m.got ? obj::reloc_kind::gotpc32 : obj::reloc_kind::pc32, m.disp});
            pending_pc_ = relocs.size() - 1;
            imm(0, 4);
            return {};
        }
        if (m.base == mir::no_reg) {
            // [index * scale + disp32] or [disp32] through a SIB byte with no base.
            byte(static_cast<u8>((r << 3) | 4));
            u8 index = m.index == mir::no_reg ? 4 : (hw(m.index) & 7);
            byte(static_cast<u8>((scale_bits(m.scale) << 6) | (index << 3) | 5));
            imm(m.disp, 4);
            return {};
        }
        u8 base = hw(m.base) & 7;
        u8 mod = 0;
        if (m.disp != 0 || base == 5) { // rbp and r13 have no disp0 form
            mod = fits_i8(m.disp) ? 1 : 2;
        }
        bool sib = m.index != mir::no_reg || base == 4; // rsp and r12 need a SIB byte
        byte(static_cast<u8>((mod << 6) | (r << 3) | (sib ? 4 : base)));
        if (sib) {
            u8 index = m.index == mir::no_reg ? 4 : (hw(m.index) & 7);
            if (m.index != mir::no_reg && hw(m.index) == 4) {
                return fail("rsp cannot be an index register");
            }
            byte(static_cast<u8>((scale_bits(m.scale) << 6) | (index << 3) | base));
        }
        if (mod == 1) {
            imm(m.disp, 1);
        } else if (mod == 2) {
            imm(m.disp, 4);
        }
        return {};
    }

    static u8 scale_bits(u8 scale) {
        switch (scale) {
        case 2:
            return 1;
        case 4:
            return 2;
        case 8:
            return 3;
        default:
            return 0;
        }
    }

    /// The opcode maps: 0F, 0F 38 and 0F 3A, numbered as VEX numbers them.
    static constexpr u8 map_0f = 1;
    static constexpr u8 map_0f38 = 2;
    static constexpr u8 map_0f3a = 3;
    /// No first source register: VEX.vvvv is 1111.
    static constexpr u8 no_source = 0xff;

    /// An SSE instruction: mandatory prefix (0 for none), REX, the opcode in its map, ModRM.
    /// With VEX (in a function that uses ymm registers, or for a 32-byte operand) the prefix,
    /// REX bits and map go into a VEX prefix, and source (a register number, or no_source)
    /// into VEX.vvvv: for the two-operand forms it is the destination, which is also the
    /// first source.
    std::expected<void, std::string> sse(u8 prefix, u8 opcode, u8 reg_field, const operand& rm_op,
                                         bool w, u8 source = no_source, u8 map = map_0f,
                                         bool reg_field_is_reg = true) {
        if (vex || wide_) {
            return vex_rm(prefix, map, opcode, reg_field, reg_field_is_reg, rm_op, w, source);
        }
        if (prefix != 0) {
            byte(prefix);
        }
        if (map == map_0f38) {
            return rm({0x0f, 0x38, opcode}, reg_field, reg_field_is_reg, rm_op, w ? 8 : 4);
        }
        if (map == map_0f3a) {
            return rm({0x0f, 0x3a, opcode}, reg_field, reg_field_is_reg, rm_op, w ? 8 : 4);
        }
        return rm({0x0f, opcode}, reg_field, reg_field_is_reg, rm_op, w ? 8 : 4);
    }

    /// A VEX-encoded instruction: the two-byte form (C5) where it can say everything, else
    /// the three-byte form (C4). VEX.L is set for a 32-byte operand.
    std::expected<void, std::string> vex_rm(u8 prefix, u8 map, u8 opcode, u8 reg_field,
                                            bool reg_field_is_reg, const operand& rm_op, bool w,
                                            u8 source) {
        auto bits = rex_bits(reg_field, reg_field_is_reg, rm_op);
        if (!bits) {
            return std::unexpected(bits.error());
        }
        u8 pp = prefix == 0x66 ? 1 : prefix == 0xf3 ? 2 : prefix == 0xf2 ? 3 : 0;
        u8 vvvv = static_cast<u8>(~(source == no_source ? 0 : source) & 15);
        u8 tail = static_cast<u8>((vvvv << 3) | (wide_ ? 4 : 0) | pp);
        bool r = (*bits & 0x04) != 0;
        bool x = (*bits & 0x02) != 0;
        bool b = (*bits & 0x01) != 0;
        if (map == map_0f && !w && !x && !b) {
            byte(0xc5);
            byte(static_cast<u8>((r ? 0 : 0x80) | tail));
        } else {
            byte(0xc4);
            byte(static_cast<u8>((r ? 0 : 0x80) | (x ? 0 : 0x40) | (b ? 0 : 0x20) | map));
            byte(static_cast<u8>((w ? 0x80 : 0) | tail));
        }
        byte(opcode);
        return modrm(reg_field, rm_op);
    }

    std::expected<void, std::string> expect_xmm_dst(const mir::instr& i) {
        if (auto r = expect_ops(i, 2); !r) {
            return r;
        }
        if (i.ops[0].kind != operand_kind::reg_ref || !is_xmm(i.ops[0].r)) {
            return fail("this SSE instruction needs an xmm destination register");
        }
        return {};
    }

    /// movd/movq between xmm and general-purpose registers or memory, or xmm to xmm.
    std::expected<void, std::string> sse_move(const mir::instr& i) {
        if (auto r = expect_ops(i, 2); !r) {
            return r;
        }
        const operand& dst = i.ops[0];
        const operand& src = i.ops[1];
        bool dst_xmm = dst.kind == operand_kind::reg_ref && is_xmm(dst.r);
        bool src_xmm = src.kind == operand_kind::reg_ref && is_xmm(src.r);
        if (dst_xmm && src_xmm) {
            return sse(0xf3, 0x7e, hw(dst.r), src, false);
        }
        if (dst_xmm) {
            return sse(0x66, 0x6e, hw(dst.r), src, src.size == 8);
        }
        if (src_xmm) {
            return sse(0x66, 0x7e, hw(src.r), dst, dst.size == 8);
        }
        return fail("movq needs an xmm operand");
    }

    std::expected<void, std::string> expect_ops(const mir::instr& i, usize n) {
        if (i.ops.size() != n) {
            return fail(std::string(op_name(static_cast<op>(i.op))) + " takes " +
                        std::to_string(n) + " operands");
        }
        return {};
    }

    std::expected<void, std::string> dispatch(const mir::instr& i) {
        auto o = static_cast<op>(i.op);
        if (auto info = alu(o)) {
            return alu_instruction(i, *info);
        }
        switch (o) {
        case op::mov:
            return mov(i);
        case op::movzx:
        case op::movsx:
            return extend(i, o == op::movsx);
        case op::lea: {
            if (auto r = expect_ops(i, 2); !r) {
                return r;
            }
            const operand& dst = i.ops[0];
            if (dst.kind != operand_kind::reg_ref || i.ops[1].kind != operand_kind::mem) {
                return fail("lea needs a register and a memory operand");
            }
            return rm({0x8d}, hw(dst.r), true, i.ops[1], dst.size);
        }
        case op::test: {
            if (auto r = expect_ops(i, 2); !r) {
                return r;
            }
            const operand& a = i.ops[0];
            const operand& b = i.ops[1];
            if (b.kind == operand_kind::reg_ref) {
                bool force = needs_rex_for_byte(b);
                return rm({static_cast<u8>(a.size == 1 ? 0x84 : 0x85)}, hw(b.r), true, a, a.size,
                          force);
            }
            if (b.kind == operand_kind::imm) {
                if (auto r = rm({static_cast<u8>(a.size == 1 ? 0xf6 : 0xf7)}, 0, false, a, a.size);
                    !r) {
                    return r;
                }
                imm(b.imm, a.size == 8 ? 4 : a.size);
                return {};
            }
            return fail("test needs a register or immediate second operand");
        }
        case op::imul: {
            const operand& dst = i.ops.empty() ? operand{} : i.ops[0];
            if (dst.kind != operand_kind::reg_ref || dst.size == 1) {
                return fail("imul needs a 16, 32 or 64-bit destination register");
            }
            if (i.ops.size() == 3 && i.ops[2].kind == operand_kind::imm) {
                // imul r, r/m, imm: imm8 when it fits, else imm16 or imm32.
                i64 k = i.ops[2].imm;
                bool small = k >= -128 && k <= 127;
                if (auto r = rm({static_cast<u8>(small ? 0x6b : 0x69)}, hw(dst.r), true, i.ops[1],
                                dst.size);
                    !r) {
                    return r;
                }
                imm(k, small ? 1 : dst.size == 2 ? 2 : 4);
                return {};
            }
            if (auto r = expect_ops(i, 2); !r) {
                return r;
            }
            return rm({0x0f, 0xaf}, hw(dst.r), true, i.ops[1], dst.size);
        }
        case op::shld:
        case op::shrd: {
            if (auto r = expect_ops(i, 3); !r) {
                return r;
            }
            const operand& src = i.ops[1];
            if (src.kind != operand_kind::reg_ref || i.ops[2].kind != operand_kind::reg_ref ||
                i.ops[2].r != rcx) {
                return fail("shld and shrd need a register source and cl");
            }
            return rm({0x0f, static_cast<u8>(o == op::shld ? 0xa5 : 0xad)}, hw(src.r), true,
                      i.ops[0], i.ops[0].size);
        }
        case op::neg:
        case op::not_:
        case op::mul:
        case op::div:
        case op::idiv: {
            if (auto r = expect_ops(i, 1); !r) {
                return r;
            }
            u8 digit = o == op::neg    ? 3
                       : o == op::not_ ? 2
                       : o == op::mul  ? 4
                       : o == op::div  ? 6
                                       : 7;
            const operand& a = i.ops[0];
            return rm({static_cast<u8>(a.size == 1 ? 0xf6 : 0xf7)}, digit, false, a, a.size);
        }
        case op::shl:
        case op::shr:
        case op::sar: {
            if (auto r = expect_ops(i, 2); !r) {
                return r;
            }
            u8 digit = o == op::shl ? 4 : o == op::shr ? 5 : 7;
            const operand& a = i.ops[0];
            const operand& amount = i.ops[1];
            if (amount.kind == operand_kind::imm) {
                if (auto r =
                        rm({static_cast<u8>(a.size == 1 ? 0xc0 : 0xc1)}, digit, false, a, a.size);
                    !r) {
                    return r;
                }
                imm(amount.imm, 1);
                return {};
            }
            if (amount.kind == operand_kind::reg_ref && amount.r == rcx) {
                return rm({static_cast<u8>(a.size == 1 ? 0xd2 : 0xd3)}, digit, false, a, a.size);
            }
            return fail("shift amounts must be an immediate or cl");
        }
        case op::cqo:
            byte(0x48);
            byte(0x99);
            return {};
        case op::setcc: {
            if (auto r = expect_ops(i, 1); !r) {
                return r;
            }
            return rm({0x0f, static_cast<u8>(0x90 | i.cond)}, 0, false, i.ops[0], 1);
        }
        case op::cmovcc: {
            if (auto r = expect_ops(i, 2); !r) {
                return r;
            }
            const operand& dst = i.ops[0];
            if (dst.kind != operand_kind::reg_ref || dst.size == 1) {
                return fail("cmov needs a 16, 32 or 64-bit destination register");
            }
            return rm({0x0f, static_cast<u8>(0x40 | i.cond)}, hw(dst.r), true, i.ops[1], dst.size);
        }
        case op::jmp:
        case op::jcc: {
            if (auto r = expect_ops(i, 1); !r) {
                return r;
            }
            if (o == op::jmp && i.ops[0].kind == operand_kind::symbol) {
                // A tail jump to another function.
                byte(0xe9);
                relocs.push_back(
                    {code.size(), static_cast<u32>(i.ops[0].imm), obj::reloc_kind::plt32, 0});
                pending_pc_ = relocs.size() - 1;
                imm(0, 4);
                return {};
            }
            if (i.ops[0].kind != operand_kind::block) {
                return fail("branches need a block operand");
            }
            if (o == op::jmp) {
                byte(0xe9);
            } else {
                byte(0x0f);
                byte(static_cast<u8>(0x80 | i.cond));
            }
            block_fixups.push_back({code.size(), static_cast<u32>(i.ops[0].imm)});
            imm(0, 4);
            return {};
        }
        case op::call: {
            if (auto r = expect_ops(i, 1); !r) {
                return r;
            }
            const operand& target = i.ops[0];
            if (target.kind == operand_kind::symbol) {
                byte(0xe8);
                relocs.push_back(
                    {code.size(), static_cast<u32>(target.imm), obj::reloc_kind::plt32, 0});
                pending_pc_ = relocs.size() - 1;
                imm(0, 4);
                return {};
            }
            return rm({0xff}, 2, false, target, 8, false, true);
        }
        case op::ret:
            byte(0xc3);
            return {};
        case op::push:
        case op::pop: {
            if (auto r = expect_ops(i, 1); !r) {
                return r;
            }
            const operand& a = i.ops[0];
            if (o == op::push && a.kind == operand_kind::imm) {
                // push imm8 or imm32, sign-extended to 64 bits.
                if (fits_i8(a.imm)) {
                    byte(0x6a);
                    imm(a.imm, 1);
                    return {};
                }
                if (fits_i32(a.imm)) {
                    byte(0x68);
                    imm(a.imm, 4);
                    return {};
                }
                return fail("push takes at most a 32-bit immediate");
            }
            if (a.kind != operand_kind::reg_ref) {
                return fail("push and pop need a register");
            }
            if (hw(a.r) >= 8) {
                byte(0x41);
            }
            byte(static_cast<u8>((o == op::push ? 0x50 : 0x58) | (hw(a.r) & 7)));
            return {};
        }
        case op::syscall:
            byte(0x0f);
            byte(0x05);
            return {};
        case op::ud2:
            byte(0x0f);
            byte(0x0b);
            return {};
        case op::cpuid:
            byte(0x0f);
            byte(0xa2);
            return {};
        case op::xgetbv:
            byte(0x0f);
            byte(0x01);
            byte(0xd0);
            return {};
        case op::nop:
            byte(0x90);
            return {};
        case op::movups: {
            if (auto r = expect_ops(i, 2); !r) {
                return r;
            }
            const operand& dst = i.ops[0];
            const operand& src = i.ops[1];
            if (dst.kind == operand_kind::reg_ref && is_xmm(dst.r)) {
                return sse(0, 0x10, hw(dst.r), src, false);
            }
            if (src.kind == operand_kind::reg_ref && is_xmm(src.r)) {
                return sse(0, 0x11, hw(src.r), dst, false);
            }
            return fail("movups needs an xmm operand");
        }
        case op::pshufd:
        case op::cmpps:
        case op::cmppd: {
            if (auto r = expect_ops(i, 3); !r) {
                return r;
            }
            if (i.ops[0].kind != operand_kind::reg_ref || !is_xmm(i.ops[0].r) ||
                i.ops[2].kind != operand_kind::imm) {
                return fail(std::string(op_name(o)) + " needs xmm, xmm/m128, imm8");
            }
            u8 prefix = o == op::cmpps ? 0 : 0x66;
            u8 opcode = o == op::pshufd ? 0x70 : 0xc2;
            u8 source = o == op::pshufd ? no_source : hw(i.ops[0].r);
            if (auto r = sse(prefix, opcode, hw(i.ops[0].r), i.ops[1], false, source); !r) {
                return r;
            }
            imm(i.ops[2].imm, 1);
            return {};
        }
        case op::psllw:
        case op::pslld:
        case op::psllq:
        case op::psrlw:
        case op::psrld:
        case op::psrlq:
        case op::psraw:
        case op::psrad: {
            if (auto r = expect_ops(i, 2); !r) {
                return r;
            }
            if (i.ops[0].kind != operand_kind::reg_ref || !is_xmm(i.ops[0].r) ||
                i.ops[1].kind != operand_kind::imm) {
                return fail(std::string(op_name(o)) + " needs xmm, imm8");
            }
            // VEX puts the destination in vvvv and shifts the r/m operand: the same register.
            shift_info s = *packed_shift(o);
            if (auto r =
                    sse(0x66, s.opcode, s.digit, i.ops[0], false, hw(i.ops[0].r), map_0f, false);
                !r) {
                return r;
            }
            imm(i.ops[1].imm, 1);
            return {};
        }
        case op::pextrw: {
            if (auto r = expect_ops(i, 3); !r) {
                return r;
            }
            const operand& dst = i.ops[0];
            const operand& src = i.ops[1];
            if (dst.kind != operand_kind::reg_ref || is_xmm(dst.r) ||
                src.kind != operand_kind::reg_ref || !is_xmm(src.r) ||
                i.ops[2].kind != operand_kind::imm) {
                return fail("pextrw needs r32, xmm, imm8");
            }
            if (auto r = sse(0x66, 0xc5, hw(dst.r), src, false); !r) {
                return r;
            }
            imm(i.ops[2].imm, 1);
            return {};
        }
        case op::pmulld:
            if (auto r = expect_xmm_dst(i); !r) {
                return r;
            }
            return sse(0x66, 0x40, hw(i.ops[0].r), i.ops[1], false, hw(i.ops[0].r), map_0f38);
        case op::vpbroadcastb:
        case op::vpbroadcastw:
        case op::vpbroadcastd:
        case op::vpbroadcastq: {
            if (auto r = expect_xmm_dst(i); !r) {
                return r;
            }
            u8 opcode = o == op::vpbroadcastb   ? 0x78
                        : o == op::vpbroadcastw ? 0x79
                        : o == op::vpbroadcastd ? 0x58
                                                : 0x59;
            return vex_rm(0x66, map_0f38, opcode, hw(i.ops[0].r), true, i.ops[1], false, no_source);
        }
        case op::vextracti128: {
            // vextracti128 xmm/m128, ymm, imm8: the source in ModRM.reg.
            if (auto r = expect_ops(i, 3); !r) {
                return r;
            }
            const operand& src = i.ops[1];
            if (src.kind != operand_kind::reg_ref || !is_xmm(src.r) ||
                i.ops[2].kind != operand_kind::imm) {
                return fail("vextracti128 needs xmm/m128, ymm, imm8");
            }
            wide_ = true;
            if (auto r = vex_rm(0x66, map_0f3a, 0x39, hw(src.r), true, i.ops[0], false, no_source);
                !r) {
                return r;
            }
            imm(i.ops[2].imm, 1);
            return {};
        }
        case op::vinserti128: {
            // vinserti128 ymm, ymm, xmm/m128, imm8 with the destination as the first source.
            if (auto r = expect_ops(i, 3); !r) {
                return r;
            }
            if (i.ops[0].kind != operand_kind::reg_ref || !is_xmm(i.ops[0].r) ||
                i.ops[2].kind != operand_kind::imm) {
                return fail("vinserti128 needs ymm, xmm/m128, imm8");
            }
            wide_ = true;
            if (auto r = vex_rm(0x66, map_0f3a, 0x38, hw(i.ops[0].r), true, i.ops[1], false,
                                hw(i.ops[0].r));
                !r) {
                return r;
            }
            imm(i.ops[2].imm, 1);
            return {};
        }
        case op::vzeroupper:
            byte(0xc5);
            byte(0xf8);
            byte(0x77);
            return {};
        case op::movq:
            return sse_move(i);
        case op::addf:
        case op::subf:
        case op::mulf:
        case op::divf: {
            if (auto r = expect_xmm_dst(i); !r) {
                return r;
            }
            u8 opcode = o == op::addf ? 0x58 : o == op::subf ? 0x5c : o == op::mulf ? 0x59 : 0x5e;
            return sse(i.ops[0].size == 4 ? 0xf3 : 0xf2, opcode, hw(i.ops[0].r), i.ops[1], false,
                       hw(i.ops[0].r));
        }
        case op::ucomif:
            if (auto r = expect_xmm_dst(i); !r) {
                return r;
            }
            return sse(i.ops[0].size == 4 ? 0 : 0x66, 0x2e, hw(i.ops[0].r), i.ops[1], false);
        case op::cvtsi2f:
            if (auto r = expect_xmm_dst(i); !r) {
                return r;
            }
            return sse(i.ops[0].size == 4 ? 0xf3 : 0xf2, 0x2a, hw(i.ops[0].r), i.ops[1],
                       i.ops[1].size == 8, hw(i.ops[0].r));
        case op::cvttf2si: {
            if (auto r = expect_ops(i, 2); !r) {
                return r;
            }
            const operand& dst = i.ops[0];
            if (dst.kind != operand_kind::reg_ref || is_xmm(dst.r)) {
                return fail("cvttf2si needs a general-purpose destination register");
            }
            return sse(i.ops[1].size == 4 ? 0xf3 : 0xf2, 0x2c, hw(dst.r), i.ops[1], dst.size == 8);
        }
        case op::cvtf2f:
            if (auto r = expect_xmm_dst(i); !r) {
                return r;
            }
            return sse(i.ops[1].size == 4 ? 0xf3 : 0xf2, 0x5a, hw(i.ops[0].r), i.ops[1], false,
                       hw(i.ops[0].r));
        default:
            if (auto p = packed(o)) {
                if (auto r = expect_xmm_dst(i); !r) {
                    return r;
                }
                return sse(p->prefix, p->opcode, hw(i.ops[0].r), i.ops[1], false,
                           p->unary ? no_source : hw(i.ops[0].r));
            }
            return fail("cannot encode " + std::string(op_name(o)));
        }
    }

    std::expected<void, std::string> alu_instruction(const mir::instr& i, alu_info info) {
        if (auto r = expect_ops(i, 2); !r) {
            return r;
        }
        const operand& dst = i.ops[0];
        const operand& src = i.ops[1];
        u8 size = dst.size;
        bool byte_op = size == 1;
        if (src.kind == operand_kind::imm) {
            if (byte_op) {
                if (auto r = rm({0x80}, info.digit, false, dst, size); !r) {
                    return r;
                }
                imm(src.imm, 1);
                return {};
            }
            if (fits_i8(src.imm)) {
                if (auto r = rm({0x83}, info.digit, false, dst, size); !r) {
                    return r;
                }
                imm(src.imm, 1);
                return {};
            }
            if (size == 8 && !fits_i32(src.imm)) {
                return fail("64-bit immediates do not fit in an arithmetic instruction");
            }
            if (auto r = rm({0x81}, info.digit, false, dst, size); !r) {
                return r;
            }
            imm(src.imm, size == 2 ? 2 : 4);
            return {};
        }
        if (src.kind == operand_kind::reg_ref) {
            bool force = needs_rex_for_byte(src);
            return rm({static_cast<u8>(info.base + (byte_op ? 0 : 1))}, hw(src.r), true, dst, size,
                      force);
        }
        if (src.kind == operand_kind::mem && dst.kind == operand_kind::reg_ref) {
            bool force = needs_rex_for_byte(dst);
            return rm({static_cast<u8>(info.base + (byte_op ? 2 : 3))}, hw(dst.r), true, src, size,
                      force);
        }
        return fail("unsupported operands for " + std::string(op_name(static_cast<op>(i.op))));
    }

    std::expected<void, std::string> mov(const mir::instr& i) {
        if (auto r = expect_ops(i, 2); !r) {
            return r;
        }
        const operand& dst = i.ops[0];
        const operand& src = i.ops[1];
        u8 size = dst.size;
        bool byte_op = size == 1;
        if (src.kind == operand_kind::imm) {
            if (dst.kind == operand_kind::reg_ref) {
                u8 low = hw(dst.r) & 7;
                bool high = hw(dst.r) >= 8;
                if (size == 4 || (size == 8 && src.imm >= 0 && src.imm <= UINT32_MAX)) {
                    // mov r32, imm32; it zero-extends into the full register.
                    if (high) {
                        byte(0x41);
                    }
                    byte(static_cast<u8>(0xb8 | low));
                    imm(src.imm, 4);
                    return {};
                }
                if (size == 8 && !fits_i32(src.imm)) {
                    byte(static_cast<u8>(0x48 | (high ? 1 : 0)));
                    byte(static_cast<u8>(0xb8 | low));
                    imm(src.imm, 8);
                    return {};
                }
            }
            if (byte_op) {
                if (auto r = rm({0xc6}, 0, false, dst, size); !r) {
                    return r;
                }
                imm(src.imm, 1);
                return {};
            }
            if (auto r = rm({0xc7}, 0, false, dst, size); !r) {
                return r;
            }
            imm(src.imm, size == 2 ? 2 : 4);
            return {};
        }
        if (src.kind == operand_kind::reg_ref) {
            bool force = needs_rex_for_byte(src);
            return rm({static_cast<u8>(byte_op ? 0x88 : 0x89)}, hw(src.r), true, dst, size, force);
        }
        if (src.kind == operand_kind::mem && dst.kind == operand_kind::reg_ref) {
            bool force = needs_rex_for_byte(dst);
            return rm({static_cast<u8>(byte_op ? 0x8a : 0x8b)}, hw(dst.r), true, src, size, force);
        }
        return fail("unsupported operands for mov");
    }

    std::expected<void, std::string> extend(const mir::instr& i, bool sign) {
        if (auto r = expect_ops(i, 2); !r) {
            return r;
        }
        const operand& dst = i.ops[0];
        const operand& src = i.ops[1];
        if (dst.kind != operand_kind::reg_ref || dst.size < 2) {
            return fail("extensions need a 16, 32 or 64-bit destination register");
        }
        bool force = needs_rex_for_byte(src);
        if (src.size == 1 || src.size == 2) {
            u8 opcode = static_cast<u8>((sign ? 0xbe : 0xb6) + (src.size == 2 ? 1 : 0));
            return rm({0x0f, opcode}, hw(dst.r), true, src, dst.size, force);
        }
        if (src.size == 4 && dst.size == 8) {
            if (sign) {
                return rm({0x63}, hw(dst.r), true, src, 8);
            }
            return rm({0x8b}, hw(dst.r), true, src, 4); // writing a 32-bit register zero-extends
        }
        return fail("unsupported extension sizes");
    }
};

} // namespace

std::expected<encoded_function, std::string> encode(const mir::function& f) {
    // Every instruction but the branches to blocks is encoded once, back to back. Branches
    // start short (rel8) and grow to rel32 when their target is out of reach; growing one can
    // push another out of reach, so layout repeats until nothing grows (sizes only grow).
    struct item {
        usize begin = 0; ///< Bytes of a non-branch in the emitter's code.
        usize end = 0;
        usize reloc_begin = 0;
        usize reloc_end = 0;
        bool branch = false;
        bool jmp = false;
        u8 cond = 0;
        u32 block = 0;
        bool long_form = false;
    };
    emitter e;
    // A function that uses ymm registers is all VEX: legacy SSE code after 256-bit AVX code
    // pays for the upper halves it must keep.
    for (const mir::block& b : f.blocks()) {
        for (const mir::instr& i : b.instrs) {
            e.vex = e.vex || std::ranges::any_of(i.ops, [](const operand& o) {
                        return (o.kind == operand_kind::reg_ref || o.kind == operand_kind::mem) &&
                               o.size == 32;
                    });
        }
    }
    std::vector<item> items;
    std::vector<usize> block_first(f.blocks().size() + 1, 0);
    for (usize b = 0; b < f.blocks().size(); ++b) {
        block_first[b] = items.size();
        for (const mir::instr& i : f.blocks()[b].instrs) {
            auto o = static_cast<op>(i.op);
            if ((o == op::jmp || o == op::jcc) && i.ops.size() == 1 &&
                i.ops[0].kind == operand_kind::block) {
                if (i.ops[0].imm < 0 || static_cast<usize>(i.ops[0].imm) >= f.blocks().size()) {
                    return fail("in " + f.name() + ": branch to a missing block");
                }
                item it;
                it.branch = true;
                it.jmp = o == op::jmp;
                it.cond = i.cond;
                it.block = static_cast<u32>(i.ops[0].imm);
                items.push_back(it);
                continue;
            }
            item it;
            it.begin = e.code.size();
            it.reloc_begin = e.relocs.size();
            if (auto r = e.instruction(i); !r) {
                return fail("in " + f.name() + ": " + r.error());
            }
            it.end = e.code.size();
            it.reloc_end = e.relocs.size();
            items.push_back(it);
        }
    }
    block_first[f.blocks().size()] = items.size();
    auto size_of = [](const item& it) -> usize {
        if (!it.branch) {
            return it.end - it.begin;
        }
        return it.long_form ? (it.jmp ? 5 : 6) : 2;
    };
    std::vector<i64> address(items.size() + 1, 0);
    for (bool grew = true; grew;) {
        for (usize n = 0; n < items.size(); ++n) {
            address[n + 1] = address[n] + static_cast<i64>(size_of(items[n]));
        }
        grew = false;
        for (usize n = 0; n < items.size(); ++n) {
            item& it = items[n];
            if (it.branch && !it.long_form &&
                !fits_i8(address[block_first[it.block]] - address[n + 1])) {
                it.long_form = true;
                grew = true;
            }
        }
    }
    encoded_function out;
    out.code.reserve(static_cast<usize>(address.back()));
    for (usize n = 0; n < items.size(); ++n) {
        const item& it = items[n];
        if (!it.branch) {
            out.code.insert(out.code.end(), e.code.begin() + static_cast<std::ptrdiff_t>(it.begin),
                            e.code.begin() + static_cast<std::ptrdiff_t>(it.end));
            for (usize r = it.reloc_begin; r < it.reloc_end; ++r) {
                obj::relocation reloc = e.relocs[r];
                reloc.offset = reloc.offset - it.begin + static_cast<u64>(address[n]);
                out.relocs.push_back(reloc);
            }
            continue;
        }
        i64 rel = address[block_first[it.block]] - address[n + 1];
        if (!it.long_form) {
            out.code.push_back(it.jmp ? 0xeb : static_cast<u8>(0x70 | it.cond));
            out.code.push_back(static_cast<u8>(rel));
            continue;
        }
        if (it.jmp) {
            out.code.push_back(0xe9);
        } else {
            out.code.push_back(0x0f);
            out.code.push_back(static_cast<u8>(0x80 | it.cond));
        }
        for (int k = 0; k < 4; ++k) {
            out.code.push_back(static_cast<u8>(static_cast<u64>(rel) >> (8 * k)));
        }
    }
    return out;
}

std::expected<encoded_function, std::string> encode(const mir::instr& i) {
    emitter e;
    if (auto r = e.instruction(i); !r) {
        return std::unexpected(r.error());
    }
    if (!e.block_fixups.empty()) {
        return fail("cannot encode a branch to a block on its own");
    }
    return encoded_function{std::move(e.code), std::move(e.relocs)};
}

} // namespace alpine::x86
