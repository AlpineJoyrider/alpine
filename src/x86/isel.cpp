#include "alpine/x86/codegen.hpp"
#include "alpine/x86/x86.hpp"

#include <algorithm>
#include <unordered_map>

namespace alpine::x86 {

namespace {

using mir::operand;
using mir::reg;

std::unexpected<std::string> fail(std::string message) {
    return std::unexpected(std::move(message));
}

operand use(reg r, u8 size = 8) {
    return operand::use_reg(r, size);
}
operand def(reg r, u8 size = 8) {
    return operand::def_reg(r, size);
}
operand use_def(reg r, u8 size = 8) {
    return operand::use_def_reg(r, size);
}
operand imm(i64 v, u8 size = 8) {
    return operand::immediate(v, size);
}
operand mem(reg base, i32 disp, u8 size) {
    mir::memory m;
    m.base = base;
    m.disp = disp;
    return operand::mem_ref(m, size);
}

/// Bits of a scalar LIL value as held in a 64-bit register.
u32 value_width(const lil::type* t) {
    if (t->is_float()) {
        return t->float_kind() == float_format::f32 ? 32 : 64;
    }
    return t->is_pointer() ? 64 : t->integer_width();
}

/// f32 and f64 live in SSE registers; other float formats need a soft-float runtime.
bool is_sse_float(const lil::type* t) {
    return t->is_float() &&
           (t->float_kind() == float_format::f32 || t->float_kind() == float_format::f64);
}

/// The size of an SSE value in bytes.
u8 float_size(const lil::type* t) {
    return t->float_kind() == float_format::f32 ? 4 : 8;
}

class selector {
public:
    selector(const lil::module& m, mir::module& out) : module_(m), out_(out) {}

    std::expected<void, std::string> run() {
        for (const lil::function* f : module_.functions()) {
            if (f->is_declaration()) {
                continue;
            }
            if (auto r = select_function(*f); !r) {
                return fail("in function '@" + std::string(f->name()) + "': " + r.error());
            }
        }
        for (const lil::global_variable* g : module_.globals()) {
            if (auto r = select_global(*g); !r) {
                return fail("in global '@" + std::string(g->name()) + "': " + r.error());
            }
        }
        return {};
    }

private:
    // ---- Helpers ---------------------------------------------------------------------------

    void emit(mir::instr i) { fn_->blocks()[block_].instrs.push_back(std::move(i)); }
    reg fresh() { return fn_->new_vreg(8); }

    std::expected<void, std::string> check_type(const lil::type* t) {
        if (t->is_pointer() || (t->is_integer() && t->integer_width() <= 64) || is_sse_float(t)) {
            return {};
        }
        return fail("the O0 x86-64 backend does not support " + t->to_string() + " values yet");
    }

    /// A register holding v. Constants and globals are materialized into a new register.
    std::expected<reg, std::string> value_reg(const lil::value* v) {
        switch (v->kind()) {
        case lil::value_kind::constant_int: {
            if (auto r = check_type(v->ty()); !r) {
                return std::unexpected(r.error());
            }
            reg r = fresh();
            auto bits = static_cast<i64>(static_cast<const lil::constant_int*>(v)->get().low_u64());
            emit(make(op::mov, {def(r), imm(bits)}));
            return r;
        }
        case lil::value_kind::constant_null:
        case lil::value_kind::constant_poison: {
            if (auto r = check_type(v->ty()); !r) {
                return std::unexpected(r.error());
            }
            reg r = fresh();
            emit(make(op::mov, {def(r), imm(0)}));
            return r;
        }
        case lil::value_kind::global_variable:
        case lil::value_kind::function: {
            reg r = fresh();
            mir::memory m;
            m.symbol = static_cast<i32>(out_.symbol(v->name()));
            emit(make(op::lea, {def(r), operand::mem_ref(m, 8)}));
            return r;
        }
        case lil::value_kind::constant_float: {
            if (auto r = check_type(v->ty()); !r) {
                return std::unexpected(r.error());
            }
            reg r = fresh();
            auto bits =
                static_cast<i64>(static_cast<const lil::constant_float*>(v)->bits().low_u64());
            emit(make(op::mov, {def(r), imm(bits)}));
            return r;
        }
        default: {
            auto it = values_.find(v);
            if (it == values_.end()) {
                return fail("value used before it was selected");
            }
            return it->second;
        }
        }
    }

    reg copy(reg src) {
        reg r = fresh();
        emit(make(op::mov, {def(r), use(src)}));
        return r;
    }

    /// The low width bits of src, zero- or sign-extended to 64 bits.
    reg extend(reg src, u32 width, bool sign) {
        if (width >= 64) {
            return src;
        }
        reg r = fresh();
        if (width == 32 && !sign) {
            emit(make(op::mov, {def(r, 4), use(src, 4)}));
            return r;
        }
        if ((width == 8 || width == 16 || width == 32) && sign) {
            emit(make(op::movsx, {def(r), use(src, static_cast<u8>(width / 8))}));
            return r;
        }
        if ((width == 8 || width == 16) && !sign) {
            emit(make(op::movzx, {def(r), use(src, static_cast<u8>(width / 8))}));
            return r;
        }
        emit(make(op::mov, {def(r), use(src)}));
        emit(make(op::shl, {use_def(r), imm(64 - width, 1)}));
        emit(make(sign ? op::sar : op::shr, {use_def(r), imm(64 - width, 1)}));
        return r;
    }

    // ---- Functions -------------------------------------------------------------------------

    std::expected<void, std::string> select_function(const lil::function& f) {
        out_.functions.push_back(std::make_unique<mir::function>(std::string(f.name())));
        fn_ = out_.functions.back().get();
        fn_->set_global(f.linkage() == lil::linkage::external);
        values_.clear();
        blocks_.clear();

        for (const lil::basic_block& b : f.blocks()) {
            blocks_[&b] = fn_->add_block(b.name().empty() ? "bb" + std::to_string(blocks_.size())
                                                          : std::string(b.name()));
            for (const lil::block_param* p : b.params()) {
                if (auto r = check_type(p->ty()); !r) {
                    return r;
                }
                values_[p] = fresh();
            }
        }

        // Arguments arrive in registers (integers and floats counted separately), then on the
        // stack above the return address and the saved rbp.
        block_ = blocks_.at(f.entry());
        usize next_int = 0;
        usize next_float = 0;
        usize next_stack = 0;
        for (usize i = 0; i < f.args().size(); ++i) {
            const lil::argument* a = f.arg(i);
            if (auto r = check_type(a->ty()); !r) {
                return r;
            }
            reg v = fresh();
            if (is_sse_float(a->ty()) && next_float < std::size(float_argument_registers)) {
                u8 size = float_size(a->ty());
                emit(make(op::movq,
                          {def(v, size),
                           operand::use_reg(float_argument_registers[next_float++], size)}));
            } else if (!a->ty()->is_float() && next_int < std::size(argument_registers)) {
                emit(make(op::mov, {def(v), use(argument_registers[next_int++])}));
            } else {
                emit(make(op::mov, {def(v), mem(rbp, static_cast<i32>(16 + 8 * next_stack++), 8)}));
            }
            values_[a] = v;
        }

        for (const lil::basic_block& b : f.blocks()) {
            if (&b != f.entry()) {
                block_ = blocks_.at(&b);
            }
            for (const lil::instruction& i : b.instructions()) {
                if (auto r = select(i); !r) {
                    return r;
                }
            }
        }
        return {};
    }

    std::expected<void, std::string> select(const lil::instruction& i) {
        if (!i.ty()->is_void() && i.op() != lil::opcode::icmp && i.op() != lil::opcode::fcmp) {
            if (auto r = check_type(i.ty()); !r) {
                return r;
            }
        }
        switch (lil::category(i.op())) {
        case lil::opcode_category::int_binary:
            return select_binary(i);
        case lil::opcode_category::int_compare:
            return select_compare(i);
        case lil::opcode_category::float_binary:
            return select_float_binary(i);
        case lil::opcode_category::float_unary:
            return select_fneg(i);
        case lil::opcode_category::float_compare:
            return select_float_compare(i);
        case lil::opcode_category::cast:
            return select_cast(i);
        case lil::opcode_category::select: {
            auto c = value_reg(i.operand(0));
            auto a = value_reg(i.operand(1));
            auto b = value_reg(i.operand(2));
            if (!c || !a || !b) {
                return fail(!c ? c.error() : !a ? a.error() : b.error());
            }
            reg r = copy(*b);
            emit(make(op::test, {use(*c, 1), imm(1, 1)}));
            emit(make_cond(op::cmovcc, cond::ne, {use_def(r), use(*a)}));
            values_[&i] = r;
            return {};
        }
        case lil::opcode_category::freeze: {
            auto v = value_reg(i.operand(0));
            if (!v) {
                return std::unexpected(v.error());
            }
            values_[&i] = copy(*v);
            return {};
        }
        case lil::opcode_category::memory:
            return select_memory(i);
        case lil::opcode_category::call:
            return select_call(i);
        case lil::opcode_category::terminator:
            return select_terminator(i);
        default:
            return fail("the O0 x86-64 backend does not support '" +
                        std::string(lil::opcode_name(i.op())) + "' yet");
        }
    }

    std::expected<void, std::string> select_binary(const lil::instruction& i) {
        auto a = value_reg(i.operand(0));
        auto b = value_reg(i.operand(1));
        if (!a || !b) {
            return fail(!a ? a.error() : b.error());
        }
        u32 width = value_width(i.ty());
        reg r = fresh();
        switch (i.op()) {
        case lil::opcode::add:
        case lil::opcode::sub:
        case lil::opcode::and_:
        case lil::opcode::or_:
        case lil::opcode::xor_:
        case lil::opcode::mul: {
            op o = i.op() == lil::opcode::add    ? op::add
                   : i.op() == lil::opcode::sub  ? op::sub
                   : i.op() == lil::opcode::and_ ? op::and_
                   : i.op() == lil::opcode::or_  ? op::or_
                   : i.op() == lil::opcode::xor_ ? op::xor_
                                                 : op::imul;
            emit(make(op::mov, {def(r), use(*a)}));
            emit(make(o, {use_def(r), use(*b)}));
            break;
        }
        case lil::opcode::shl:
        case lil::opcode::lshr:
        case lil::opcode::ashr: {
            reg source = *a;
            if (i.op() != lil::opcode::shl) {
                source = extend(*a, width, i.op() == lil::opcode::ashr);
            }
            emit(make(op::mov, {def(rcx), use(*b)}));
            emit(make(op::mov, {def(r), use(source)}));
            op o = i.op() == lil::opcode::shl    ? op::shl
                   : i.op() == lil::opcode::lshr ? op::shr
                                                 : op::sar;
            mir::instr shift = make(o, {use_def(r), use(rcx, 1)});
            emit(std::move(shift));
            break;
        }
        case lil::opcode::udiv:
        case lil::opcode::urem:
        case lil::opcode::sdiv:
        case lil::opcode::srem: {
            bool sign = i.op() == lil::opcode::sdiv || i.op() == lil::opcode::srem;
            reg x = extend(*a, width, sign);
            reg y = extend(*b, width, sign);
            if (sign && width < 64) {
                // In 64 bits the minimum divided by -1 does not fault, but LIL says it traps.
                u32 ok = fn_->add_block(fn_->blocks()[block_].name + ".div");
                u32 check = fn_->add_block(fn_->blocks()[block_].name + ".min");
                u32 trap = fn_->add_block(fn_->blocks()[block_].name + ".overflow");
                emit(make(op::cmp, {use(y), imm(-1)}));
                emit(make_cond(op::jcc, cond::ne, {operand::block_ref(ok)}));
                emit(make(op::jmp, {operand::block_ref(check)}));
                block_ = check;
                reg minimum = fresh();
                emit(make(op::mov, {def(minimum), imm(static_cast<i64>(~u64{0} << (width - 1)))}));
                emit(make(op::cmp, {use(x), use(minimum)}));
                emit(make_cond(op::jcc, cond::ne, {operand::block_ref(ok)}));
                emit(make(op::jmp, {operand::block_ref(trap)}));
                block_ = trap;
                emit(make(op::ud2, {}));
                block_ = ok;
            }
            emit(make(op::mov, {def(rax), use(x)}));
            if (sign) {
                mir::instr cqo = make(op::cqo, {});
                cqo.implicit_uses = {rax};
                cqo.implicit_defs = {rdx};
                emit(std::move(cqo));
            } else {
                emit(make(op::mov, {def(rdx), imm(0)}));
            }
            mir::instr division = make(sign ? op::idiv : op::div, {use(y)});
            division.implicit_uses = {rax, rdx};
            division.implicit_defs = {rax, rdx};
            emit(std::move(division));
            bool remainder = i.op() == lil::opcode::urem || i.op() == lil::opcode::srem;
            emit(make(op::mov, {def(r), use(remainder ? rdx : rax)}));
            break;
        }
        default:
            return fail("unsupported integer operation");
        }
        values_[&i] = r;
        return {};
    }

    // ---- Floats ----------------------------------------------------------------------------
    //
    // Float values live in general-purpose virtual registers as their bit patterns, so loads,
    // stores, copies and select need nothing special. Arithmetic moves them into xmm0 and
    // xmm1, works there, and moves the result back.

    void to_xmm(u8 n, reg v, u8 size) {
        emit(make(op::movq, {operand::def_reg(xmm(n), size), use(v, size)}));
    }

    reg from_xmm(u8 n, u8 size) {
        reg r = fresh();
        emit(make(op::movq, {def(r, size), operand::use_reg(xmm(n), size)}));
        return r;
    }

    std::expected<void, std::string> select_float_binary(const lil::instruction& i) {
        if (i.op() == lil::opcode::frem) {
            return fail("the O0 x86-64 backend does not support 'frem' yet");
        }
        auto a = value_reg(i.operand(0));
        auto b = value_reg(i.operand(1));
        if (!a || !b) {
            return fail(!a ? a.error() : b.error());
        }
        u8 size = float_size(i.ty());
        to_xmm(0, *a, size);
        to_xmm(1, *b, size);
        op o = i.op() == lil::opcode::fadd   ? op::addf
               : i.op() == lil::opcode::fsub ? op::subf
               : i.op() == lil::opcode::fmul ? op::mulf
                                             : op::divf;
        emit(make(o, {operand::use_def_reg(xmm(0), size), operand::use_reg(xmm(1), size)}));
        values_[&i] = from_xmm(0, size);
        return {};
    }

    /// fneg flips the sign bit, which works on the bit pattern in a general-purpose register.
    std::expected<void, std::string> select_fneg(const lil::instruction& i) {
        auto a = value_reg(i.operand(0));
        if (!a) {
            return std::unexpected(a.error());
        }
        reg r = copy(*a);
        reg mask = fresh();
        i64 sign = float_size(i.ty()) == 4 ? i64{0x80000000} : static_cast<i64>(u64{1} << 63);
        emit(make(op::mov, {def(mask), imm(sign)}));
        emit(make(op::xor_, {use_def(r), use(mask)}));
        values_[&i] = r;
        return {};
    }

    /// ucomis sets ZF, PF and CF; unordered sets all three. Each predicate is one or two
    /// conditions, with the operands swapped where that turns "less" into "above".
    std::expected<void, std::string> select_float_compare(const lil::instruction& i) {
        const lil::type* t = i.operand(0)->ty();
        if (auto r = check_type(t); !r) {
            return r;
        }
        auto a = value_reg(i.operand(0));
        auto b = value_reg(i.operand(1));
        if (!a || !b) {
            return fail(!a ? a.error() : b.error());
        }
        using fp = lil::float_predicate;
        fp p = i.float_pred();
        bool swap = p == fp::olt || p == fp::ole || p == fp::ugt || p == fp::uge;
        u8 size = float_size(t);
        to_xmm(0, swap ? *b : *a, size);
        to_xmm(1, swap ? *a : *b, size);
        emit(make(op::ucomif, {operand::use_reg(xmm(0), size), operand::use_reg(xmm(1), size)}));
        reg r = fresh();
        auto set = [&](reg target, cond c) { emit(make_cond(op::setcc, c, {def(target, 1)})); };
        switch (p) {
        case fp::oeq:
        case fp::une: {
            bool eq = p == fp::oeq;
            set(r, eq ? cond::e : cond::ne);
            reg parity = fresh();
            set(parity, eq ? cond::np : cond::p);
            emit(make(eq ? op::and_ : op::or_, {use_def(r, 1), use(parity, 1)}));
            break;
        }
        case fp::one:
            set(r, cond::ne);
            break;
        case fp::ueq:
            set(r, cond::e);
            break;
        case fp::ogt:
        case fp::olt:
            set(r, cond::a);
            break;
        case fp::oge:
        case fp::ole:
            set(r, cond::ae);
            break;
        case fp::ult:
        case fp::ugt:
            set(r, cond::b);
            break;
        case fp::ule:
        case fp::uge:
            set(r, cond::be);
            break;
        case fp::ord:
            set(r, cond::np);
            break;
        case fp::uno:
            set(r, cond::p);
            break;
        }
        values_[&i] = r;
        return {};
    }

    /// Starts a new block and returns its index.
    u32 new_block(const std::string& suffix) {
        return fn_->add_block(fn_->blocks()[block_].name + "." + suffix);
    }

    std::expected<void, std::string> select_float_cast(const lil::instruction& i, reg v) {
        const lil::type* from = i.operand(0)->ty();
        const lil::type* to = i.ty();
        switch (i.op()) {
        case lil::opcode::fpext:
        case lil::opcode::fptrunc: {
            to_xmm(1, v, float_size(from));
            emit(make(op::cvtf2f, {operand::def_reg(xmm(0), float_size(to)),
                                   operand::use_reg(xmm(1), float_size(from))}));
            values_[&i] = from_xmm(0, float_size(to));
            return {};
        }
        case lil::opcode::sitofp:
        case lil::opcode::uitofp: {
            bool sign = i.op() == lil::opcode::sitofp;
            u32 width = value_width(from);
            reg x = extend(v, width, sign);
            u8 size = float_size(to);
            if (sign || width < 64) {
                // Zero-extended values below 64 bits are non-negative as signed numbers.
                emit(make(op::cvtsi2f, {operand::def_reg(xmm(0), size), use(x)}));
                values_[&i] = from_xmm(0, size);
                return {};
            }
            // u64 with the top bit set: halve it (keeping the low bit for rounding), convert,
            // and double.
            reg r = fresh();
            u32 small = new_block("small");
            u32 big = new_block("big");
            u32 done = new_block("converted");
            emit(make(op::test, {use(x), use(x)}));
            emit(make_cond(op::jcc, cond::s, {operand::block_ref(big)}));
            emit(make(op::jmp, {operand::block_ref(small)}));
            block_ = small;
            emit(make(op::cvtsi2f, {operand::def_reg(xmm(0), size), use(x)}));
            emit(make(op::movq, {def(r, size), operand::use_reg(xmm(0), size)}));
            emit(make(op::jmp, {operand::block_ref(done)}));
            block_ = big;
            reg half = copy(x);
            emit(make(op::shr, {use_def(half), imm(1, 1)}));
            reg low = copy(x);
            emit(make(op::and_, {use_def(low), imm(1)}));
            emit(make(op::or_, {use_def(half), use(low)}));
            emit(make(op::cvtsi2f, {operand::def_reg(xmm(0), size), use(half)}));
            emit(make(op::addf,
                      {operand::use_def_reg(xmm(0), size), operand::use_reg(xmm(0), size)}));
            emit(make(op::movq, {def(r, size), operand::use_reg(xmm(0), size)}));
            emit(make(op::jmp, {operand::block_ref(done)}));
            block_ = done;
            values_[&i] = r;
            return {};
        }
        case lil::opcode::fptosi:
        case lil::opcode::fptoui: {
            u8 size = float_size(from);
            to_xmm(1, v, size);
            u32 width = value_width(to);
            if (i.op() == lil::opcode::fptosi || width < 64) {
                // In-range results fit in a signed 64-bit conversion; others are poison.
                reg r = fresh();
                emit(make(op::cvttf2si, {def(r), operand::use_reg(xmm(1), size)}));
                values_[&i] = r;
                return {};
            }
            // u64 at or above 2^63: subtract 2^63 first, then set the top bit.
            reg r = fresh();
            reg limit_bits = fresh();
            i64 limit = size == 4 ? i64{0x5f000000} : i64{0x43e0000000000000};
            emit(make(op::mov, {def(limit_bits), imm(limit)}));
            to_xmm(2, limit_bits, size);
            u32 small = new_block("small");
            u32 big = new_block("big");
            u32 done = new_block("converted");
            emit(
                make(op::ucomif, {operand::use_reg(xmm(1), size), operand::use_reg(xmm(2), size)}));
            emit(make_cond(op::jcc, cond::ae, {operand::block_ref(big)}));
            emit(make(op::jmp, {operand::block_ref(small)}));
            block_ = small;
            emit(make(op::cvttf2si, {def(r), operand::use_reg(xmm(1), size)}));
            emit(make(op::jmp, {operand::block_ref(done)}));
            block_ = big;
            emit(make(op::subf,
                      {operand::use_def_reg(xmm(1), size), operand::use_reg(xmm(2), size)}));
            emit(make(op::cvttf2si, {def(r), operand::use_reg(xmm(1), size)}));
            reg top = fresh();
            emit(make(op::mov, {def(top), imm(static_cast<i64>(u64{1} << 63))}));
            emit(make(op::xor_, {use_def(r), use(top)}));
            emit(make(op::jmp, {operand::block_ref(done)}));
            block_ = done;
            values_[&i] = r;
            return {};
        }
        default:
            return fail("unsupported float cast");
        }
    }

    static cond condition(lil::int_predicate p) {
        switch (p) {
        case lil::int_predicate::eq:
            return cond::e;
        case lil::int_predicate::ne:
            return cond::ne;
        case lil::int_predicate::ult:
            return cond::b;
        case lil::int_predicate::ule:
            return cond::be;
        case lil::int_predicate::ugt:
            return cond::a;
        case lil::int_predicate::uge:
            return cond::ae;
        case lil::int_predicate::slt:
            return cond::l;
        case lil::int_predicate::sle:
            return cond::le;
        case lil::int_predicate::sgt:
            return cond::g;
        case lil::int_predicate::sge:
            return cond::ge;
        }
        return cond::e;
    }

    std::expected<void, std::string> select_compare(const lil::instruction& i) {
        const lil::type* t = i.operand(0)->ty();
        if (auto r = check_type(t); !r) {
            return r;
        }
        auto a = value_reg(i.operand(0));
        auto b = value_reg(i.operand(1));
        if (!a || !b) {
            return fail(!a ? a.error() : b.error());
        }
        lil::int_predicate p = i.int_pred();
        bool sign = p == lil::int_predicate::slt || p == lil::int_predicate::sle ||
                    p == lil::int_predicate::sgt || p == lil::int_predicate::sge;
        u32 width = value_width(t);
        reg x = extend(*a, width, sign);
        reg y = extend(*b, width, sign);
        emit(make(op::cmp, {use(x), use(y)}));
        reg r = fresh();
        emit(make_cond(op::setcc, condition(p), {def(r, 1)}));
        values_[&i] = r;
        return {};
    }

    std::expected<void, std::string> select_cast(const lil::instruction& i) {
        const lil::type* from = i.operand(0)->ty();
        if (auto r = check_type(from); !r) {
            return r;
        }
        auto v = value_reg(i.operand(0));
        if (!v) {
            return std::unexpected(v.error());
        }
        switch (i.op()) {
        case lil::opcode::trunc:
        case lil::opcode::ptrtoint:
        case lil::opcode::bitcast:
            values_[&i] = copy(*v);
            return {};
        case lil::opcode::zext:
        case lil::opcode::inttoptr:
            values_[&i] = copy(extend(*v, value_width(from), false));
            return {};
        case lil::opcode::sext:
            values_[&i] = copy(extend(*v, value_width(from), true));
            return {};
        case lil::opcode::fpext:
        case lil::opcode::fptrunc:
        case lil::opcode::sitofp:
        case lil::opcode::uitofp:
        case lil::opcode::fptosi:
        case lil::opcode::fptoui:
            if (auto r = check_type(i.ty()); !r) {
                return r;
            }
            return select_float_cast(i, *v);
        default:
            return fail("the O0 x86-64 backend does not support '" +
                        std::string(lil::opcode_name(i.op())) + "' yet");
        }
    }

    std::expected<u8, std::string> access_size(const lil::type* t) {
        if (auto r = check_type(t); !r) {
            return std::unexpected(r.error());
        }
        u64 size = module_.layout().store_size(t);
        if (size != 1 && size != 2 && size != 4 && size != 8) {
            return fail("the O0 x86-64 backend cannot load or store " + t->to_string() + " yet");
        }
        return static_cast<u8>(size);
    }

    std::expected<void, std::string> select_memory(const lil::instruction& i) {
        switch (i.op()) {
        case lil::opcode::alloca: {
            const lil::data_layout& layout = module_.layout();
            u64 align = std::max(i.align(), layout.alignment(i.aux_type()));
            i32 frame =
                fn_->add_frame_object(std::max<u64>(layout.alloc_size(i.aux_type()), 1), align);
            mir::memory m;
            m.frame = frame;
            reg r = fresh();
            emit(make(op::lea, {def(r), operand::mem_ref(m, 8)}));
            values_[&i] = r;
            return {};
        }
        case lil::opcode::load: {
            auto size = access_size(i.ty());
            auto p = value_reg(i.operand(0));
            if (!size || !p) {
                return fail(!size ? size.error() : p.error());
            }
            reg r = fresh();
            mir::memory m;
            m.base = *p;
            if (*size == 8) {
                emit(make(op::mov, {def(r), operand::mem_ref(m, 8)}));
            } else if (*size == 4) {
                emit(make(op::mov, {def(r, 4), operand::mem_ref(m, 4)}));
            } else {
                emit(make(op::movzx, {def(r), operand::mem_ref(m, *size)}));
            }
            values_[&i] = r;
            return {};
        }
        case lil::opcode::store: {
            auto size = access_size(i.operand(0)->ty());
            auto v = value_reg(i.operand(0));
            auto p = value_reg(i.operand(1));
            if (!size || !v || !p) {
                return fail(!size ? size.error() : !v ? v.error() : p.error());
            }
            mir::memory m;
            m.base = *p;
            emit(make(op::mov, {operand::mem_ref(m, *size), use(*v, *size)}));
            return {};
        }
        case lil::opcode::ptradd: {
            auto p = value_reg(i.operand(0));
            auto offset = value_reg(i.operand(1));
            if (!p || !offset) {
                return fail(!p ? p.error() : offset.error());
            }
            reg r = copy(*p);
            emit(make(op::add, {use_def(r), use(*offset)}));
            values_[&i] = r;
            return {};
        }
        default:
            return fail("unsupported memory operation");
        }
    }

    std::expected<void, std::string> select_call(const lil::instruction& i) {
        std::vector<reg> args;
        for (usize a = 0; a < i.call_arg_count(); ++a) {
            if (auto r = check_type(i.call_arg(a)->ty()); !r) {
                return r;
            }
            auto v = value_reg(i.call_arg(a));
            if (!v) {
                return std::unexpected(v.error());
            }
            args.push_back(*v);
        }
        std::optional<reg> target;
        const lil::value* callee = i.callee();
        if (callee->kind() != lil::value_kind::function) {
            auto v = value_reg(callee);
            if (!v) {
                return std::unexpected(v.error());
            }
            target = *v;
        }
        mir::instr call = target
                              ? make(op::call, {use(*target)})
                              : make(op::call, {operand::symbol_ref(out_.symbol(callee->name()))});
        usize next_int = 0;
        usize next_float = 0;
        usize next_stack = 0;
        for (usize a = 0; a < args.size(); ++a) {
            const lil::type* t = i.call_arg(a)->ty();
            if (is_sse_float(t) && next_float < std::size(float_argument_registers)) {
                reg x = float_argument_registers[next_float++];
                u8 size = float_size(t);
                emit(make(op::movq, {operand::def_reg(x, size), use(args[a], size)}));
                call.implicit_uses.push_back(x);
            } else if (!t->is_float() && next_int < std::size(argument_registers)) {
                reg r = argument_registers[next_int++];
                emit(make(op::mov, {def(r), use(args[a])}));
                call.implicit_uses.push_back(r);
            } else {
                emit(
                    make(op::mov, {mem(rsp, static_cast<i32>(8 * next_stack++), 8), use(args[a])}));
            }
        }
        fn_->reserve_outgoing_args(8 * next_stack);
        // al holds the number of vector registers a variadic callee may have to save.
        emit(make(op::mov, {def(rax, 4), imm(static_cast<i64>(next_float), 4)}));
        call.implicit_uses.push_back(rax);
        call.implicit_defs = {rax, rcx, rdx, rsi, rdi, r8, r9, r10, r11};
        for (u8 n = 0; n < 16; ++n) {
            call.implicit_defs.push_back(xmm(n));
        }
        emit(std::move(call));
        if (!i.ty()->is_void()) {
            if (is_sse_float(i.ty())) {
                values_[&i] = from_xmm(0, float_size(i.ty()));
            } else {
                reg r = fresh();
                emit(make(op::mov, {def(r), use(rax)}));
                values_[&i] = r;
            }
        }
        return {};
    }

    /// Emits the block argument copies for an edge and a jump to its destination.
    std::expected<void, std::string> edge(const lil::instruction& i, usize target) {
        const lil::basic_block* dest = i.target(target);
        std::vector<reg> temporaries;
        for (const lil::use& arg : i.target_args(target)) {
            auto v = value_reg(arg.get());
            if (!v) {
                return std::unexpected(v.error());
            }
            temporaries.push_back(copy(*v)); // parallel copy: read every argument first
        }
        for (usize p = 0; p < temporaries.size(); ++p) {
            emit(make(op::mov, {def(values_.at(dest->param(p))), use(temporaries[p])}));
        }
        emit(make(op::jmp, {operand::block_ref(blocks_.at(dest))}));
        return {};
    }

    /// A block that performs one edge, for conditional branches that pass arguments.
    std::expected<u32, std::string> edge_block(const lil::instruction& i, usize target) {
        if (i.target_args(target).empty()) {
            return blocks_.at(i.target(target));
        }
        u32 saved = block_;
        block_ = fn_->add_block(fn_->blocks()[saved].name + ".to." +
                                fn_->blocks()[blocks_.at(i.target(target))].name);
        u32 created = block_;
        auto r = edge(i, target);
        block_ = saved;
        if (!r) {
            return std::unexpected(r.error());
        }
        return created;
    }

    std::expected<void, std::string> select_terminator(const lil::instruction& i) {
        switch (i.op()) {
        case lil::opcode::ret: {
            mir::instr ret = make(op::ret, {});
            if (i.operand_count() == 1) {
                auto v = value_reg(i.operand(0));
                if (!v) {
                    return std::unexpected(v.error());
                }
                const lil::type* t = i.operand(0)->ty();
                if (is_sse_float(t)) {
                    to_xmm(0, *v, float_size(t));
                    ret.implicit_uses.push_back(xmm(0));
                } else {
                    emit(make(op::mov, {def(rax), use(*v)}));
                    ret.implicit_uses.push_back(rax);
                }
            }
            emit(std::move(ret));
            return {};
        }
        case lil::opcode::jmp:
            return edge(i, 0);
        case lil::opcode::br: {
            auto c = value_reg(i.operand(0));
            if (!c) {
                return std::unexpected(c.error());
            }
            auto if_true = edge_block(i, 0);
            auto if_false = edge_block(i, 1);
            if (!if_true || !if_false) {
                return fail(!if_true ? if_true.error() : if_false.error());
            }
            emit(make(op::test, {use(*c, 1), imm(1, 1)}));
            emit(make_cond(op::jcc, cond::ne, {operand::block_ref(*if_true)}));
            emit(make(op::jmp, {operand::block_ref(*if_false)}));
            return {};
        }
        case lil::opcode::switch_: {
            const lil::type* t = i.operand(0)->ty();
            if (auto r = check_type(t); !r) {
                return r;
            }
            auto v = value_reg(i.operand(0));
            if (!v) {
                return std::unexpected(v.error());
            }
            u32 width = value_width(t);
            reg x = extend(*v, width, false);
            std::vector<u32> targets;
            for (usize c = 0; c <= i.case_count(); ++c) {
                auto b = edge_block(i, c);
                if (!b) {
                    return std::unexpected(b.error());
                }
                targets.push_back(*b);
            }
            for (usize c = 0; c < i.case_count(); ++c) {
                auto value = static_cast<i64>(i.case_value(c)->get().zext_or_trunc(64).low_u64());
                if (value >= INT32_MIN && value <= INT32_MAX) {
                    emit(make(op::cmp, {use(x), imm(value)}));
                } else {
                    reg k = fresh();
                    emit(make(op::mov, {def(k), imm(value)}));
                    emit(make(op::cmp, {use(x), use(k)}));
                }
                emit(make_cond(op::jcc, cond::e, {operand::block_ref(targets[c + 1])}));
            }
            emit(make(op::jmp, {operand::block_ref(targets[0])}));
            return {};
        }
        case lil::opcode::unreachable:
        case lil::opcode::trap:
            emit(make(op::ud2, {}));
            return {};
        default:
            return fail("unsupported terminator");
        }
    }

    // ---- Data ------------------------------------------------------------------------------

    std::expected<void, std::string> select_global(const lil::global_variable& g) {
        if (g.is_declaration()) {
            out_.symbol(g.name());
            return {};
        }
        const lil::data_layout& layout = module_.layout();
        mir::data_object d;
        d.name = std::string(g.name());
        d.global = g.linkage() == lil::linkage::external;
        d.align = std::max(g.align(), layout.alignment(g.value_type()));
        d.size = layout.alloc_size(g.value_type());
        const lil::initializer& init = g.init();
        d.section = g.is_const() ? mir::data_object::kind::rodata : mir::data_object::kind::data;
        if (init.which == lil::initializer::kind::zero && !g.is_const()) {
            d.section = mir::data_object::kind::bss;
        } else {
            d.bytes.assign(d.size, 0);
        }
        if (init.which == lil::initializer::kind::bytes) {
            std::copy(init.bytes.begin(), init.bytes.end(), d.bytes.begin());
        } else if (init.which == lil::initializer::kind::constant) {
            const lil::value* c = init.constant;
            if (c->is_global()) {
                d.pointers.push_back({0, out_.symbol(c->name()), 0});
            } else if (c->kind() == lil::value_kind::constant_int ||
                       c->kind() == lil::value_kind::constant_float) {
                const apint& bits = c->kind() == lil::value_kind::constant_int
                                        ? static_cast<const lil::constant_int*>(c)->get()
                                        : static_cast<const lil::constant_float*>(c)->bits();
                u64 size = layout.store_size(c->ty());
                for (u64 n = 0; n < size; ++n) {
                    u32 shift = static_cast<u32>(n * 8);
                    d.bytes[n] =
                        shift < bits.width() ? static_cast<u8>(bits.lshr(shift).low_u64()) : 0;
                }
            }
        }
        out_.symbol(g.name());
        out_.data.push_back(std::move(d));
        return {};
    }

    const lil::module& module_;
    mir::module& out_;
    mir::function* fn_ = nullptr;
    u32 block_ = 0;
    std::unordered_map<const lil::value*, reg> values_;
    std::unordered_map<const lil::basic_block*, u32> blocks_;
};

} // namespace

std::expected<mir::module, std::string> select_instructions(const lil::module& m) {
    if (m.target().arch != arch::x86_64) {
        return fail("the x86-64 backend cannot compile for " + m.target().to_string());
    }
    mir::module out;
    selector s(m, out);
    if (auto r = s.run(); !r) {
        return std::unexpected(r.error());
    }
    for (const lil::function* f : m.functions()) {
        out.symbol(f->name());
    }
    return out;
}

} // namespace alpine::x86
