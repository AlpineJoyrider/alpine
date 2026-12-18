#include "alpine/aarch64/encoder.hpp"

#include "alpine/aarch64/aarch64.hpp"

#include <bit>
#include <optional>
#include <unordered_map>
#include <unordered_set>

namespace alpine::aarch64 {

namespace {

using mir::operand;
using mir::operand_kind;

std::unexpected<std::string> fail(std::string message) {
    return std::unexpected(std::move(message));
}

bool is_mask(u64 v) {
    return v != 0 && ((v + 1) & v) == 0;
}
bool is_shifted_mask(u64 v) {
    return v != 0 && is_mask((v - 1) | v);
}

class encoder {
public:
    std::vector<u32> words;
    std::vector<obj::relocation> relocs;
    struct block_fixup {
        usize word;
        u32 block;
    };
    std::vector<block_fixup> block_fixups;
    /// The tbz and tbnz instructions, by the index of their block fixup.
    std::unordered_map<usize, const mir::instr*> tests;
    /// tbz and tbnz instructions to encode as tst and b.cond, which reach further.
    const std::unordered_set<const mir::instr*>* long_tests = nullptr;

    std::expected<void, std::string> encode(const mir::instr& i) {
        for (const operand& o : i.ops) {
            if (o.kind == operand_kind::reg_ref && !mir::is_physical(o.r)) {
                return fail("virtual register left after register allocation");
            }
            if (o.kind == operand_kind::mem &&
                (o.mem.frame >= 0 || mir::is_virtual(o.mem.base) || o.mem.index != mir::no_reg)) {
                return fail("memory operand not lowered: frame object, virtual or index register");
            }
        }
        auto o = static_cast<op>(i.op);
        auto c = static_cast<u32>(i.cond);
        u32 lanes = c & 3; // the lane size of vector instructions
        switch (o) {
        case op::mov:
            return mov(i);
        case op::add:
        case op::sub:
        case op::adds:
        case op::subs:
            return arithmetic(o == op::sub || o == op::subs, o == op::adds || o == op::subs,
                              i.ops[0], i.ops[1], i.ops[2]);
        case op::cmp:
        case op::cmn:
            return arithmetic(o == op::cmp, true, operand::def_reg(zr, i.ops[0].size), i.ops[0],
                              i.ops[1]);
        case op::adc:
        case op::adcs:
        case op::sbc:
        case op::sbcs: {
            u32 sub = o == op::sbc || o == op::sbcs ? 1 : 0;
            u32 s = o == op::adcs || o == op::sbcs ? 1 : 0;
            emit(sf(i.ops[0]) | sub << 30 | s << 29 | 0x1A000000 | r(i.ops[2]) << 16 |
                 r(i.ops[1]) << 5 | r(i.ops[0]));
            return {};
        }
        case op::neg:
            return arithmetic(true, false, i.ops[0], operand::use_reg(zr, i.ops[0].size), i.ops[1]);
        case op::and_:
        case op::orr:
        case op::eor:
        case op::ands:
            return logical(o == op::and_  ? 0
                           : o == op::orr ? 1
                           : o == op::eor ? 2
                                          : 3,
                           i.ops[0], i.ops[1], i.ops[2]);
        case op::tst:
            return logical(3, operand::def_reg(zr, i.ops[0].size), i.ops[0], i.ops[1]);
        case op::mvn: // orn rd, zr, rm
            emit(sf(i.ops[0]) | 1u << 29 | 0x0A000000 | 1u << 21 | r(i.ops[1]) << 16 | 31u << 5 |
                 r(i.ops[0]));
            return {};
        case op::lsl:
        case op::lsr:
        case op::asr:
            return shift(o, i);
        case op::ubfx:
        case op::sbfx: {
            u32 bits = width(i.ops[0]);
            auto lsb = static_cast<u32>(i.ops[2].imm);
            auto w = static_cast<u32>(i.ops[3].imm);
            if (w == 0 || lsb + w > bits) {
                return fail("bit field out of range");
            }
            bitfield(o == op::sbfx, i.ops[0], i.ops[1], lsb, lsb + w - 1);
            return {};
        }
        case op::mul: // madd rd, rn, rm, zr
            emit(sf(i.ops[0]) | 0x1B000000 | r(i.ops[2]) << 16 | 31u << 10 | r(i.ops[1]) << 5 |
                 r(i.ops[0]));
            return {};
        case op::umulh:
        case op::smulh:
            emit((o == op::umulh ? 0x9BC07C00u : 0x9B407C00u) | r(i.ops[2]) << 16 |
                 r(i.ops[1]) << 5 | r(i.ops[0]));
            return {};
        case op::udiv:
        case op::sdiv:
            emit(sf(i.ops[0]) | (o == op::udiv ? 0x1AC00800u : 0x1AC00C00u) | r(i.ops[2]) << 16 |
                 r(i.ops[1]) << 5 | r(i.ops[0]));
            return {};
        case op::csel:
            emit(sf(i.ops[0]) | 0x1A800000 | r(i.ops[2]) << 16 | c << 12 | r(i.ops[1]) << 5 |
                 r(i.ops[0]));
            return {};
        case op::cset: // csinc rd, zr, zr, !cond
            emit(sf(i.ops[0]) | 0x1A800400 | 31u << 16 | (c ^ 1) << 12 | 31u << 5 | r(i.ops[0]));
            return {};
        case op::fadd:
        case op::fsub:
        case op::fmul:
        case op::fdiv: {
            u32 opcode = o == op::fmul ? 0 : o == op::fdiv ? 1 : o == op::fadd ? 2 : 3;
            emit(0x1E200800 | ftype(i.ops[0]) << 22 | r(i.ops[2]) << 16 | opcode << 12 |
                 r(i.ops[1]) << 5 | r(i.ops[0]));
            return {};
        }
        case op::fneg:
            emit(0x1E214000 | ftype(i.ops[0]) << 22 | r(i.ops[1]) << 5 | r(i.ops[0]));
            return {};
        case op::fcvt: {
            // The type field: 0 single, 1 double, 3 half.
            auto type = [](u8 size) -> std::optional<u32> {
                return size == 4 ? 0u : size == 8 ? 1u : size == 2 ? 3u : std::optional<u32>();
            };
            auto to = type(i.ops[0].size);
            auto from = type(i.ops[1].size);
            if (!to || !from || *to == *from) {
                return fail("fcvt between these sizes is not supported");
            }
            emit(0x1E224000 | *from << 22 | *to << 15 | r(i.ops[1]) << 5 | r(i.ops[0]));
            return {};
        }
        case op::fcvtxn:
            emit(0x7E616800 | r(i.ops[1]) << 5 | r(i.ops[0]));
            return {};
        case op::clz:
            emit(sf(i.ops[0]) | 0x5AC01000 | r(i.ops[1]) << 5 | r(i.ops[0]));
            return {};
        case op::fcmp:
            emit(0x1E202000 | ftype(i.ops[0]) << 22 | r(i.ops[1]) << 16 | r(i.ops[0]) << 5);
            return {};
        case op::fcsel:
            emit(0x1E200C00 | ftype(i.ops[0]) << 22 | r(i.ops[2]) << 16 | c << 12 |
                 r(i.ops[1]) << 5 | r(i.ops[0]));
            return {};
        case op::scvtf:
        case op::ucvtf:
            emit(sf(i.ops[1]) | (o == op::scvtf ? 0x1E220000u : 0x1E230000u) |
                 ftype(i.ops[0]) << 22 | r(i.ops[1]) << 5 | r(i.ops[0]));
            return {};
        case op::fcvtzs:
        case op::fcvtzu:
            emit(sf(i.ops[0]) | (o == op::fcvtzs ? 0x1E380000u : 0x1E390000u) |
                 ftype(i.ops[1]) << 22 | r(i.ops[1]) << 5 | r(i.ops[0]));
            return {};
        case op::ldr:
        case op::str:
            return load_store(o == op::ldr, i.ops[0], i.ops[1]);
        case op::stp_pre:
        case op::ldp_post:
        case op::stp:
        case op::ldp: {
            const operand& m = i.ops[2];
            u8 size = i.ops[0].size;
            if (m.kind != operand_kind::mem || m.mem.symbol >= 0 || (size != 8 && size != 16) ||
                m.mem.disp % size != 0 || m.mem.disp / size < -64 || m.mem.disp / size > 63) {
                return fail("bad register pair access");
            }
            bool fpr = is_fpr(i.ops[0].r);
            // opc: 10 for x registers and q registers, 01 for d registers.
            u32 opc = !fpr ? 2 : size == 16 ? 2 : 1;
            u32 base = o == op::stp_pre    ? 0x29800000
                       : o == op::ldp_post ? 0x28C00000
                       : o == op::stp      ? 0x29000000
                                           : 0x29400000;
            auto imm7 = static_cast<u32>(m.mem.disp / size) & 0x7f;
            emit(opc << 30 | base | (fpr ? 1u << 26 : 0) | imm7 << 15 | r(i.ops[1]) << 10 |
                 hw(m.mem.base) << 5 | r(i.ops[0]));
            return {};
        }
        case op::addr:
            return address(i.ops[0], i.ops[1]);
        case op::b:
            if (i.ops[0].kind == operand_kind::symbol) {
                relocs.push_back({4 * words.size(), static_cast<u32>(i.ops[0].imm),
                                  obj::reloc_kind::branch26, 0});
                emit(0x14000000);
                return {};
            }
            branch(i.ops[0], 0x14000000);
            return {};
        case op::bcc:
            branch(i.ops[0], 0x54000000 | c);
            return {};
        case op::cbz:
        case op::cbnz:
            branch(i.ops[1],
                   sf(i.ops[0]) | (o == op::cbz ? 0x34000000u : 0x35000000u) | r(i.ops[0]));
            return {};
        case op::tbz:
        case op::tbnz: {
            auto bit = static_cast<u32>(i.ops[1].imm);
            if (bit >= 8u * i.ops[0].size) {
                return fail("bit number out of range");
            }
            if (long_tests != nullptr && long_tests->contains(&i)) {
                // Out of reach: tst and b.cond, which reach 1 MiB (the flags are dead here,
                // as the peephole that made the tbz checked).
                operand mask = operand::immediate(i64{1} << bit, i.ops[0].size);
                if (auto e = encode(make(op::tst, {i.ops[0], mask})); !e) {
                    return e;
                }
                branch(i.ops[2], 0x54000000 | static_cast<u32>(o == op::tbz ? cond::eq : cond::ne));
                return {};
            }
            tests.emplace(block_fixups.size(), &i);
            branch(i.ops[2], (bit >> 5) << 31 | (o == op::tbz ? 0x36000000u : 0x37000000u) |
                                 (bit & 31) << 19 | r(i.ops[0]));
            return {};
        }
        case op::bl:
            relocs.push_back(
                {4 * words.size(), static_cast<u32>(i.ops[0].imm), obj::reloc_kind::call26, 0});
            emit(0x94000000);
            return {};
        case op::blr:
            emit(0xD63F0000 | r(i.ops[0]) << 5);
            return {};
        case op::ret:
            emit(0xD65F03C0);
            return {};
        case op::svc:
            emit(0xD4000001 | static_cast<u32>(i.ops[0].imm & 0xffff) << 5);
            return {};
        case op::brk:
            emit(0xD4200000 | static_cast<u32>(i.ops[0].imm & 0xffff) << 5);
            return {};
        case op::vadd:
        case op::vsub:
        case op::vmul:
        case op::vushl:
        case op::vsshl:
        case op::vcmeq:
        case op::vcmgt:
        case op::vcmge:
        case op::vcmhi:
        case op::vcmhs: {
            u32 base = o == op::vadd    ? 0x4E208400
                       : o == op::vsub  ? 0x6E208400
                       : o == op::vmul  ? 0x4E209C00
                       : o == op::vushl ? 0x6E204400
                       : o == op::vsshl ? 0x4E204400
                       : o == op::vcmeq ? 0x6E208C00
                       : o == op::vcmgt ? 0x4E203400
                       : o == op::vcmge ? 0x4E203C00
                       : o == op::vcmhi ? 0x6E203400
                                        : 0x6E203C00;
            emit(base | lanes << 22 | r(i.ops[2]) << 16 | r(i.ops[1]) << 5 | r(i.ops[0]));
            return {};
        }
        case op::vand:
        case op::vorr:
        case op::veor:
        case op::vbsl: {
            u32 base = o == op::vand   ? 0x4E201C00
                       : o == op::vorr ? 0x4EA01C00
                       : o == op::veor ? 0x6E201C00
                                       : 0x6E601C00;
            emit(base | r(i.ops[2]) << 16 | r(i.ops[1]) << 5 | r(i.ops[0]));
            return {};
        }
        case op::vnot:
            emit(0x6E205800 | r(i.ops[1]) << 5 | r(i.ops[0]));
            return {};
        case op::vneg:
            emit(0x6E20B800 | lanes << 22 | r(i.ops[1]) << 5 | r(i.ops[0]));
            return {};
        case op::vshl:
        case op::vushr:
        case op::vsshr: {
            // immh:immb is the lane width plus the amount for shl, twice the width minus it
            // for right shifts.
            u32 width = 8u << lanes;
            auto amount = static_cast<u32>(i.ops[2].imm);
            if (o == op::vshl ? amount >= width : amount == 0 || amount > width) {
                return fail("vector shift amount out of range");
            }
            u32 field = o == op::vshl ? width + amount : 2 * width - amount;
            u32 base = o == op::vshl ? 0x4F005400 : o == op::vushr ? 0x6F000400 : 0x4F000400;
            emit(base | field << 16 | r(i.ops[1]) << 5 | r(i.ops[0]));
            return {};
        }
        case op::vfadd:
        case op::vfsub:
        case op::vfmul:
        case op::vfdiv:
        case op::vfcmeq:
        case op::vfcmge:
        case op::vfcmgt: {
            u32 base = o == op::vfadd    ? 0x4E20D400
                       : o == op::vfsub  ? 0x4EA0D400
                       : o == op::vfmul  ? 0x6E20DC00
                       : o == op::vfdiv  ? 0x6E20FC00
                       : o == op::vfcmeq ? 0x4E20E400
                       : o == op::vfcmge ? 0x6E20E400
                                         : 0x6EA0E400;
            emit(base | (lanes & 1) << 22 | r(i.ops[2]) << 16 | r(i.ops[1]) << 5 | r(i.ops[0]));
            return {};
        }
        case op::vfneg:
        case op::vscvtf:
        case op::vucvtf:
        case op::vfcvtzs:
        case op::vfcvtzu: {
            u32 base = o == op::vfneg     ? 0x6EA0F800
                       : o == op::vscvtf  ? 0x4E21D800
                       : o == op::vucvtf  ? 0x6E21D800
                       : o == op::vfcvtzs ? 0x4EA1B800
                                          : 0x6EA1B800;
            emit(base | (lanes & 1) << 22 | r(i.ops[1]) << 5 | r(i.ops[0]));
            return {};
        }
        case op::vdup:
            emit(0x4E000C00 | (1u << lanes) << 16 | r(i.ops[1]) << 5 | r(i.ops[0]));
            return {};
        case op::vins: {
            auto lane = static_cast<u32>(i.ops[2].imm);
            u32 imm5 = lane << (lanes + 1) | 1u << lanes;
            emit(0x4E001C00 | imm5 << 16 | r(i.ops[1]) << 5 | r(i.ops[0]));
            return {};
        }
        case op::vinsel: {
            auto lane = static_cast<u32>(i.ops[2].imm);
            auto from = static_cast<u32>(i.ops[3].imm);
            u32 imm5 = lane << (lanes + 1) | 1u << lanes;
            emit(0x6E000400 | imm5 << 16 | (from << lanes) << 11 | r(i.ops[1]) << 5 | r(i.ops[0]));
            return {};
        }
        case op::vumov: {
            auto lane = static_cast<u32>(i.ops[2].imm);
            u32 imm5 = lane << (lanes + 1) | 1u << lanes;
            emit((lanes == 3 ? 0x4E003C00u : 0x0E003C00u) | imm5 << 16 | r(i.ops[1]) << 5 |
                 r(i.ops[0]));
            return {};
        }
        case op::vduplane: {
            auto lane = static_cast<u32>(i.ops[2].imm);
            u32 imm5 = lane << (lanes + 1) | 1u << lanes;
            emit(0x4E000400 | imm5 << 16 | r(i.ops[1]) << 5 | r(i.ops[0]));
            return {};
        }
        case op::vdupel: {
            auto lane = static_cast<u32>(i.ops[2].imm);
            u32 imm5 = lane << (lanes + 1) | 1u << lanes;
            emit(0x5E000400 | imm5 << 16 | r(i.ops[1]) << 5 | r(i.ops[0]));
            return {};
        }
        case op::vmovi0:
            emit(0x6F00E400 | r(i.ops[0]));
            return {};
        case op::mrs:
            emit(0xD5300000 | static_cast<u32>(i.ops[1].imm & 0x7fff) << 5 | r(i.ops[0]));
            return {};
        case op::nop:
            emit(0xD503201F);
            return {};
        }
        return fail("cannot encode '" + std::string(op_name(o)) + "'");
    }

private:
    void emit(u32 w) { words.push_back(w); }

    static u32 r(const operand& o) { return hw(o.r); }
    /// The sf bit: 64-bit operation.
    static u32 sf(const operand& o) { return o.size == 8 ? 1u << 31 : 0; }
    static u32 width(const operand& o) { return o.size == 8 ? 64 : 32; }
    /// The ftype field: 0 single, 1 double.
    static u32 ftype(const operand& o) { return o.size == 8 ? 1 : 0; }

    std::expected<void, std::string> mov(const mir::instr& i) {
        const operand& d = i.ops[0];
        const operand& s = i.ops[1];
        if (s.kind == operand_kind::imm) {
            if (!is_gpr(d.r)) {
                return fail("mov of an immediate to a floating-point register");
            }
            move_immediate(d, static_cast<u64>(s.imm));
            return {};
        }
        bool df = is_fpr(d.r);
        bool sf_ = is_fpr(s.r);
        if (!df && !sf_) {
            if (d.r == sp || s.r == sp) { // add rd, rn, #0
                emit(sf(d) | 0x11000000 | r(s) << 5 | r(d));
            } else { // orr rd, zr, rm
                emit(sf(d) | 0x2A000000 | r(s) << 16 | 31u << 5 | r(d));
            }
            return {};
        }
        if (df && sf_) {
            if (d.size == 16) { // orr vd.16b, vn.16b, vn.16b
                emit(0x4EA01C00 | r(s) << 16 | r(s) << 5 | r(d));
            } else {
                emit(0x1E204000 | ftype(d) << 22 | r(s) << 5 | r(d));
            }
            return {};
        }
        // fmov between a general-purpose and a floating-point register, of the same size.
        u32 size = df ? s.size : d.size;
        u32 to_fpr = df ? 1 : 0;
        if (size == 8) {
            emit(0x9E660000 | to_fpr << 16 | r(s) << 5 | r(d));
        } else {
            emit(0x1E260000 | to_fpr << 16 | r(s) << 5 | r(d));
        }
        return {};
    }

    void move_immediate(const operand& d, u64 v) {
        u32 bits = width(d);
        if (bits == 32) {
            v &= 0xffffffff;
        }
        u32 halves = bits / 16;
        auto half = [&](u32 n) { return static_cast<u32>(v >> (16 * n)) & 0xffff; };
        u32 zeros = 0;
        u32 ones = 0;
        for (u32 n = 0; n < halves; ++n) {
            zeros += half(n) == 0 ? 1 : 0;
            ones += half(n) == 0xffff ? 1 : 0;
        }
        // One movz or movn when that is enough, else an orr of a bitmask, else movz or movn
        // (whichever leaves fewer halves to fix) and a movk for each other half.
        bool inverted = ones > zeros;
        if (zeros < halves - 1 && ones < halves - 1) {
            if (auto l = logical_immediate(v, bits)) {
                emit(sf(d) | 1u << 29 | 0x12000000 | *l << 10 | 31u << 5 | r(d));
                return;
            }
        }
        u32 skip = inverted ? 0xffff : 0;
        bool first = true;
        for (u32 n = 0; n < halves; ++n) {
            if (half(n) == skip) {
                continue;
            }
            if (first) {
                u32 imm = inverted ? ~half(n) & 0xffff : half(n);
                emit(sf(d) | (inverted ? 0x12800000u : 0x52800000u) | n << 21 | imm << 5 | r(d));
                first = false;
            } else {
                emit(sf(d) | 0x72800000 | n << 21 | half(n) << 5 | r(d));
            }
        }
        if (first) { // all halves zero (or all ones)
            emit(sf(d) | (inverted ? 0x12800000u : 0x52800000u) | r(d));
        }
    }

    std::expected<void, std::string> arithmetic(bool sub, bool set_flags, const operand& d,
                                                const operand& n, const operand& m) {
        u32 s = set_flags ? 1 : 0;
        if (m.kind == operand_kind::imm) {
            i64 k = m.imm;
            if (k < 0) {
                k = -k;
                sub = !sub;
            }
            if (!arithmetic_immediate(k)) {
                return fail("immediate " + std::to_string(m.imm) + " does not fit add or sub");
            }
            u32 shifted = k >= 4096 ? 1 : 0;
            auto imm12 = static_cast<u32>(shifted ? k >> 12 : k);
            emit(sf(d) | (sub ? 1u : 0u) << 30 | s << 29 | 0x11000000 | shifted << 22 |
                 imm12 << 10 | r(n) << 5 | r(d));
            return {};
        }
        if (d.r == sp || n.r == sp) { // extended register form, uxtx
            u32 option = d.size == 8 ? 3 : 2;
            emit(sf(d) | (sub ? 1u : 0u) << 30 | s << 29 | 0x0B200000 | r(m) << 16 | option << 13 |
                 r(n) << 5 | r(d));
            return {};
        }
        emit(sf(d) | (sub ? 1u : 0u) << 30 | s << 29 | 0x0B000000 | r(m) << 16 | r(n) << 5 | r(d));
        return {};
    }

    std::expected<void, std::string> logical(u32 opc, const operand& d, const operand& n,
                                             const operand& m) {
        if (m.kind == operand_kind::imm) {
            auto l = logical_immediate(static_cast<u64>(m.imm), width(d));
            if (!l) {
                return fail("immediate " + std::to_string(m.imm) + " is not a bitmask");
            }
            emit(sf(d) | opc << 29 | 0x12000000 | *l << 10 | r(n) << 5 | r(d));
            return {};
        }
        emit(sf(d) | opc << 29 | 0x0A000000 | r(m) << 16 | r(n) << 5 | r(d));
        return {};
    }

    void bitfield(bool sign, const operand& d, const operand& n, u32 immr, u32 imms) {
        u32 is64 = d.size == 8 ? 1 : 0;
        emit(sf(d) | (sign ? 0x13000000u : 0x53000000u) | is64 << 22 | immr << 16 | imms << 10 |
             r(n) << 5 | r(d));
    }

    std::expected<void, std::string> shift(op o, const mir::instr& i) {
        const operand& d = i.ops[0];
        if (i.ops[2].kind == operand_kind::imm) {
            u32 bits = width(d);
            auto amount = static_cast<u32>(i.ops[2].imm);
            if (amount >= bits) {
                return fail("shift amount out of range");
            }
            if (o == op::lsl) {
                bitfield(false, d, i.ops[1], (bits - amount) % bits, bits - 1 - amount);
            } else {
                bitfield(o == op::asr, d, i.ops[1], amount, bits - 1);
            }
            return {};
        }
        u32 op2 = o == op::lsl ? 0 : o == op::lsr ? 1 : 2;
        emit(sf(d) | 0x1AC02000 | r(i.ops[2]) << 16 | op2 << 10 | r(i.ops[1]) << 5 | r(d));
        return {};
    }

    std::expected<void, std::string> load_store(bool load, const operand& t, const operand& m) {
        if (m.kind != operand_kind::mem || m.mem.symbol >= 0) {
            return fail("ldr and str take a [base + offset] operand");
        }
        u8 size = t.size;
        bool fpr = is_fpr(t.r);
        u32 scale = static_cast<u32>(std::countr_zero(static_cast<u32>(size)));
        u32 size_field = 0;
        u32 opc = 0;
        if (fpr) {
            // b h s d: size 0 to 3 with opc 0 (store) or 1 (load); q: size 0, opc 2 or 3.
            size_field = size == 16 ? 0 : scale;
            opc = (size == 16 ? 2u : 0u) | (load ? 1u : 0u);
        } else {
            size_field = scale;
            opc = load ? 1 : 0;
        }
        i64 disp = m.mem.disp;
        u32 base = hw(m.mem.base);
        u32 v_bit = fpr ? 1u << 26 : 0;
        if (disp >= 0 && disp % size == 0 && disp / size < 4096) {
            emit(size_field << 30 | 0x39000000 | v_bit | opc << 22 |
                 static_cast<u32>(disp / size) << 10 | base << 5 | r(t));
            return {};
        }
        if (disp >= -256 && disp < 256) {
            emit(size_field << 30 | 0x38000000 | v_bit | opc << 22 |
                 (static_cast<u32>(disp) & 0x1ff) << 12 | base << 5 | r(t));
            return {};
        }
        return fail("memory offset " + std::to_string(disp) + " out of range");
    }

    std::expected<void, std::string> address(const operand& d, const operand& m) {
        if (m.kind != operand_kind::mem) {
            return fail("addr takes a memory operand");
        }
        u32 rd = r(d);
        if (m.mem.symbol >= 0) {
            auto symbol = static_cast<u32>(m.mem.symbol);
            if (m.mem.got) {
                relocs.push_back({4 * words.size(), symbol, obj::reloc_kind::got_page21, 0});
                emit(0x90000000 | rd);
                relocs.push_back({4 * words.size(), symbol, obj::reloc_kind::got_lo12, 0});
                emit(0xF9400000 | rd << 5 | rd); // ldr rd, [rd]
                if (m.mem.disp != 0) {
                    return fail("an offset from a GOT address");
                }
                return {};
            }
            relocs.push_back({4 * words.size(), symbol, obj::reloc_kind::page21, m.mem.disp});
            emit(0x90000000 | rd);
            relocs.push_back({4 * words.size(), symbol, obj::reloc_kind::lo12, m.mem.disp});
            emit(0x91000000 | rd << 5 | rd); // add rd, rd, #0
            return {};
        }
        // base + disp: one add, or two for offsets up to 24 bits.
        i64 k = m.mem.disp;
        bool negative = k < 0;
        u64 magnitude = negative ? static_cast<u64>(-k) : static_cast<u64>(k);
        if (magnitude >= (u64{1} << 24)) {
            return fail("address offset " + std::to_string(k) + " out of range");
        }
        operand dst = operand::def_reg(d.r, 8);
        operand base = operand::use_reg(m.mem.base, 8);
        u64 high = magnitude & 0xfff000;
        u64 low = magnitude & 0xfff;
        if (high == 0 || low == 0) {
            return arithmetic(negative, false, dst, base,
                              operand::immediate(static_cast<i64>(magnitude), 8));
        }
        if (auto e = arithmetic(negative, false, dst, base,
                                operand::immediate(static_cast<i64>(high), 8));
            !e) {
            return e;
        }
        return arithmetic(negative, false, dst, operand::use_reg(d.r, 8),
                          operand::immediate(static_cast<i64>(low), 8));
    }

    void branch(const operand& target, u32 word) {
        block_fixups.push_back({words.size(), static_cast<u32>(target.imm)});
        emit(word);
    }
};

std::vector<u8> bytes_of(const std::vector<u32>& words) {
    std::vector<u8> out;
    out.reserve(4 * words.size());
    for (u32 w : words) {
        for (u32 n = 0; n < 4; ++n) {
            out.push_back(static_cast<u8>(w >> (8 * n)));
        }
    }
    return out;
}

} // namespace

std::optional<u32> logical_immediate(u64 value, u32 bits) {
    if (bits == 32) {
        value &= 0xffffffff;
        value |= value << 32;
    }
    if (value == 0 || value == ~u64{0}) {
        return std::nullopt;
    }
    // The smallest element size (2 to 64 bits) whose copies make up the value.
    u32 size = 64;
    while (size > 2) {
        u32 half = size / 2;
        u64 mask = (u64{1} << half) - 1;
        if ((value & mask) != ((value >> half) & mask)) {
            break;
        }
        size = half;
    }
    u64 mask = size == 64 ? ~u64{0} : (u64{1} << size) - 1;
    u64 element = value & mask;
    // The element must be a rotated run of ones: find the rotation and the run's length.
    u32 rotation = 0;
    u32 ones = 0;
    if (is_shifted_mask(element)) {
        rotation = static_cast<u32>(std::countr_zero(element));
        ones = static_cast<u32>(std::countr_one(element >> rotation));
    } else {
        u64 extended = element | ~mask;
        if (!is_shifted_mask(~extended)) {
            return std::nullopt;
        }
        u32 leading = static_cast<u32>(std::countl_one(extended));
        rotation = 64 - leading;
        ones = leading + static_cast<u32>(std::countr_one(extended)) - (64 - size);
    }
    u32 immr = (size - rotation) & (size - 1);
    u64 nimms = ~(u64{size} - 1) << 1;
    nimms |= ones - 1;
    u32 n = static_cast<u32>((nimms >> 6) & 1) ^ 1;
    return n << 12 | immr << 6 | static_cast<u32>(nimms & 0x3f);
}

bool arithmetic_immediate(i64 value) {
    return (value >= 0 && value < 4096) || (value > 0 && (value & 0xfff) == 0 && value < (1 << 24));
}

bool memory_offset(i64 disp, u8 size) {
    return (disp >= 0 && disp % size == 0 && disp / size < 4096) || (disp >= -256 && disp < 256);
}

std::expected<encoded_function, std::string> encode(const mir::function& f) {
    // tbz and tbnz reach 32 KiB; one that cannot reach becomes tst and b.cond, and the function
    // is encoded again (which only moves later code further away, so this ends).
    std::unordered_set<const mir::instr*> long_tests;
    for (;;) {
        encoder e;
        e.long_tests = &long_tests;
        std::vector<usize> block_start;
        for (const mir::block& b : f.blocks()) {
            block_start.push_back(e.words.size());
            for (const mir::instr& i : b.instrs) {
                if (auto r = e.encode(i); !r) {
                    return fail("in function '" + f.name() + "': " + r.error());
                }
            }
        }
        usize lengthened = long_tests.size();
        for (usize n = 0; n < e.block_fixups.size(); ++n) {
            const auto& fix = e.block_fixups[n];
            auto delta = static_cast<i64>(block_start[fix.block]) - static_cast<i64>(fix.word);
            u32& w = e.words[fix.word];
            if (auto test = e.tests.find(n); test != e.tests.end()) { // tbz, tbnz: 14 bits
                if (delta < -(i64{1} << 13) || delta >= (i64{1} << 13)) {
                    long_tests.insert(test->second);
                    continue;
                }
                w |= (static_cast<u32>(delta) & 0x3fff) << 5;
            } else if ((w & 0xfc000000) == 0x14000000) { // b: 26 bits
                if (delta < -(i64{1} << 25) || delta >= (i64{1} << 25)) {
                    return fail("in function '" + f.name() + "': branch out of range");
                }
                w |= static_cast<u32>(delta) & 0x3ffffff;
            } else { // b.cond, cbz and cbnz: 19 bits
                if (delta < -(i64{1} << 18) || delta >= (i64{1} << 18)) {
                    return fail("in function '" + f.name() + "': conditional branch out of range");
                }
                w |= (static_cast<u32>(delta) & 0x7ffff) << 5;
            }
        }
        if (long_tests.size() == lengthened) {
            return encoded_function{bytes_of(e.words), std::move(e.relocs)};
        }
    }
}

std::expected<encoded_function, std::string> encode(const mir::instr& i) {
    encoder e;
    if (auto r = e.encode(i); !r) {
        return std::unexpected(r.error());
    }
    if (!e.block_fixups.empty()) {
        return fail("a branch to a block needs a function");
    }
    return encoded_function{bytes_of(e.words), std::move(e.relocs)};
}

} // namespace alpine::aarch64
