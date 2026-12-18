#include "alpine/hil/lower.hpp"

#include "alpine/hil/checker.hpp"
#include "alpine/hil/parser.hpp"
#include "alpine/lil/builder.hpp"
#include "alpine/lil/dominators.hpp"
#include "alpine/lil/verifier.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

namespace alpine::hil {

namespace {

using lil::opcode;

/// Copies and zeroing of arrays up to this many elements are unrolled; longer ones loop.
constexpr u64 unroll_limit = 16;

u32 float_bits(float_format f) {
    switch (f) {
    case float_format::f16:
    case float_format::bf16:
        return 16;
    case float_format::f32:
        return 32;
    case float_format::f64:
        return 64;
    case float_format::f128:
        return 128;
    }
    ALPINE_UNREACHABLE("bad float format");
}

class lowering {
public:
    lowering(const module& h, lil::module& m, const lower_options& options)
        : h_(h), m_(m), t_(m.types()), b_(m), entry_b_(m), options_(options) {}

    void run() {
        for (const decl* d : h_.decls) {
            if (d->kind == decl_kind::function) {
                declare_function(static_cast<const function_decl*>(d));
            } else if (d->kind == decl_kind::variable) {
                declare_global(static_cast<const variable_decl*>(d));
            }
        }
        for (const decl* d : h_.decls) {
            if (d->kind == decl_kind::variable) {
                define_global(static_cast<const variable_decl*>(d));
            }
        }
        for (const decl* d : h_.decls) {
            if (d->kind == decl_kind::function &&
                static_cast<const function_decl*>(d)->body != nullptr) {
                define_function(static_cast<const function_decl*>(d));
            }
        }
    }

private:
    // -- Types --------------------------------------------------------------------------------

    const lil::type* lil_type(const type* t) {
        switch (t->kind()) {
        case type_kind::void_type:
        case type_kind::never:
            return t_.void_type();
        case type_kind::boolean:
            return t_.i1();
        case type_kind::integer:
            return t_.integer(t->width());
        case type_kind::va_list: {
            if (aarch64()) {
                // AAPCS64: { void* stack; void* gr_top; void* vr_top; i32 gr_offs;
                // i32 vr_offs; }.
                const lil::type* fields[] = {t_.ptr(), t_.ptr(), t_.ptr(), t_.i32(), t_.i32()};
                return t_.structure(fields);
            }
            // SysV x86-64: { u32 gp_offset; u32 fp_offset; void* overflow_arg_area;
            // void* reg_save_area; }.
            const lil::type* fields[] = {t_.i32(), t_.i32(), t_.ptr(), t_.ptr()};
            return t_.structure(fields);
        }
        case type_kind::floating:
            return t_.floating(t->format());
        case type_kind::pointer:
            return t_.ptr();
        case type_kind::array:
            return t_.array(lil_type(t->element()), t->count());
        case type_kind::vector:
            if (t->element()->is_bool()) {
                return t_.vector(t_.integer(bool_lane_bits(t->count())), t->count());
            }
            return t_.vector(lil_type(t->element()), t->count());
        case type_kind::slice: {
            // Like the C struct { T* ptr; size_t len; }.
            const lil::type* fields[] = {t_.ptr(), index_type()};
            return t_.structure(fields);
        }
        case type_kind::structure: {
            if (t->is_packed()) {
                return t_.integer(t->decl()->bit_width);
            }
            std::vector<const lil::type*> fields;
            for (const field_decl& f : t->decl()->fields) {
                fields.push_back(lil_type(f.ty));
            }
            return t->is_union() ? t_.union_(fields) : t_.structure(fields);
        }
        case type_kind::enumeration:
            return lil_type(t->backing());
        case type_kind::function:
            return lil_signature(t);
        case type_kind::error:
            break;
        }
        ALPINE_UNREACHABLE("lowering an unchecked type");
    }

    /// The LIL signature of a HIL function type. Aggregates travel by value, and each backend
    /// passes them as its target's C ABI says.
    const lil::type* lil_signature(const type* f) {
        std::vector<const lil::type*> params;
        for (const type* p : f->params()) {
            params.push_back(lil_type(p));
        }
        return t_.function(lil_type(f->return_type()), params, f->is_variadic());
    }

    /// Enums act as their backing integer type in arithmetic, comparisons and casts.
    static const type* representation(const type* t) { return t->is_enum() ? t->backing() : t; }

    lil::value* enum_constant(const field_expr& f) {
        const enum_decl* e = f.ty->enumeration();
        return m_.get_int(lil_type(f.ty), e->members[f.field_index].resolved);
    }

    u64 size_of(const type* t) { return m_.layout().alloc_size(lil_type(t)); }
    u64 align_of(const type* t) { return m_.layout().alignment(lil_type(t)); }
    u64 field_offset(const type* s, u32 index) {
        return m_.layout().field_offsets(lil_type(s))[index];
    }
    const lil::type* index_type() { return t_.integer(m_.layout().pointer_bits()); }

    // -- Declarations -------------------------------------------------------------------------

    void declare_function(const function_decl* f) {
        lil::linkage l =
            f->is_export || f->is_extern ? lil::linkage::external : lil::linkage::internal;
        lil::function* fn = m_.create_function(f->name, lil_signature(f->ty), l);
        fn->set_location(f->location);
        functions_[f] = fn;
    }

    void declare_global(const variable_decl* v) {
        lil::linkage l =
            v->is_export || v->is_extern ? lil::linkage::external : lil::linkage::internal;
        lil::global_variable* g = m_.create_global(v->name, lil_type(v->ty), l, v->is_const);
        variables_[v] = g;
    }

    void define_global(const variable_decl* v) {
        if (v->is_extern) {
            return;
        }
        auto* g = static_cast<lil::global_variable*>(variables_.at(v));
        lil::initializer init;
        if (v->init == nullptr) {
            init.which = lil::initializer::kind::zero;
        } else if (v->ty->is_aggregate() || v->ty->is_vector() ||
                   (v->ty->is_pointer() && has_addend(v->init))) {
            // Bytes, with the pointers inside them filled in by the linker.
            std::string bytes(size_of(v->ty), '\0');
            fixups_.clear();
            encode(bytes, 0, v->ty, v->init);
            init.which = lil::initializer::kind::bytes;
            init.bytes = m_.intern(bytes);
            std::ranges::sort(fixups_, {}, &lil::pointer_fixup::offset);
            init.pointers = m_.memory().copy_array<lil::pointer_fixup>(fixups_);
        } else {
            init.which = lil::initializer::kind::constant;
            init.constant = constant(v->init, v->ty);
        }
        g->set_initializer(init);
    }

    /// The global a constant pointer expression points into, and the byte offset into it;
    /// null for a null pointer.
    lil::global_value* pointer_target(const expr* e, i64& addend) {
        addend = 0;
        switch (e->kind) {
        case expr_kind::null_literal:
            return nullptr;
        case expr_kind::string_literal:
            return string_global(e->as<string_literal_expr>().value);
        case expr_kind::name:
            return functions_.at(static_cast<const function_decl*>(e->as<name_expr>().target));
        case expr_kind::unary:
            return place_target(e->as<unary_expr>().operand, addend);
        default:
            break;
        }
        ALPINE_UNREACHABLE("not a constant pointer");
    }

    /// A global place (a global, or a field or constant element of one) as a global and offset.
    lil::global_value* place_target(const expr* e, i64& addend) {
        switch (e->kind) {
        case expr_kind::name:
            return static_cast<lil::global_value*>(
                variables_.at(static_cast<const variable_decl*>(e->as<name_expr>().target)));
        case expr_kind::field: {
            const auto& f = e->as<field_expr>();
            lil::global_value* g = place_target(f.base, addend);
            addend += static_cast<i64>(field_offset(f.base->ty, f.field_index));
            return g;
        }
        case expr_kind::index: {
            const auto& ix = e->as<index_expr>();
            lil::global_value* g = place_target(ix.base, addend);
            u64 i = ix.index->as<int_literal_expr>().value.low_u64();
            addend += static_cast<i64>(i * size_of(e->ty));
            return g;
        }
        default:
            break;
        }
        ALPINE_UNREACHABLE("not a constant place");
    }

    bool has_addend(const expr* e) {
        i64 addend = 0;
        return pointer_target(e, addend) != nullptr && addend != 0;
    }

    /// The value of a constant scalar expression (the checker allows only these in globals).
    lil::value* constant(const expr* e, const type* t) {
        switch (e->kind) {
        case expr_kind::int_literal:
            return int_literal(e->as<int_literal_expr>(), t);
        case expr_kind::float_literal:
            return m_.get_float(lil_type(t), e->as<float_literal_expr>().value);
        case expr_kind::bool_literal:
            return m_.get_bool(e->as<bool_literal_expr>().value);
        case expr_kind::null_literal:
            return m_.get_null();
        case expr_kind::string_literal:
            return string_global(e->as<string_literal_expr>().value);
        case expr_kind::name:
            return functions_.at(static_cast<const function_decl*>(e->as<name_expr>().target));
        case expr_kind::unary: {
            const auto& u = e->as<unary_expr>();
            if (u.op == unary_op::address_of) {
                i64 addend = 0;
                lil::global_value* g = place_target(u.operand, addend);
                ALPINE_ASSERT(addend == 0); // pointers with offsets are encoded as bytes
                return g;
            }
            if (u.operand->kind == expr_kind::int_literal) {
                return int_literal(u.operand->as<int_literal_expr>(), t);
            }
            return m_.get_float(lil_type(t), -u.operand->as<float_literal_expr>().value);
        }
        case expr_kind::intrinsic:
            return intrinsic_constant(e->as<intrinsic_expr>());
        case expr_kind::field:
            return enum_constant(e->as<field_expr>());
        case expr_kind::aggregate:
            return m_.get_int(lil_type(t), packed_constant(e->as<aggregate_expr>()));
        default:
            break;
        }
        ALPINE_UNREACHABLE("not a constant expression");
    }

    /// The bits of a constant packed struct literal.
    apint packed_constant(const aggregate_expr& a) {
        const struct_decl* d = a.ty->decl();
        apint bits = apint::zero(d->bit_width);
        for (const auto& element : a.elements) {
            const field_decl& f = d->fields[element.index];
            lil::value* v = constant(element.value, f.ty);
            apint field = static_cast<lil::constant_int*>(v)->get();
            bits = bits.bit_or(field.zext(d->bit_width).shl(f.bit_offset));
        }
        return bits;
    }

    lil::value* intrinsic_constant(const intrinsic_expr& i) {
        const type* arg = i.type_arg->resolved;
        u64 v = i.which == intrinsic_kind::size_of ? size_of(arg) : align_of(arg);
        return m_.get_int(index_type(), v);
    }

    /// Writes the bytes of a constant into a global's initializer.
    void encode(std::string& out, u64 offset, const type* t, const expr* e) {
        if (e->kind == expr_kind::aggregate && !t->is_packed()) {
            const auto& a = e->as<aggregate_expr>();
            for (const auto& element : a.elements) {
                if (t->is_vector()) {
                    // Lanes are packed. A bool lane is wider than a byte, and its 0 or 1 is in the
                    // first byte.
                    const lil::type* lane = lil_type(t)->element();
                    u64 stride = lane->scalar_bits() / 8;
                    encode(out, offset + element.index * stride, t->element(), element.value);
                } else if (t->is_array()) {
                    encode(out, offset + element.index * size_of(t->element()), t->element(),
                           element.value);
                } else {
                    const type* field = t->decl()->fields[element.index].ty;
                    encode(out, offset + field_offset(t, element.index), field, element.value);
                }
            }
            return;
        }
        if (t->is_pointer()) {
            i64 addend = 0;
            if (lil::global_value* g = pointer_target(e, addend)) {
                fixups_.push_back({offset, g, addend});
            }
            return; // the bytes stay zero
        }
        if (t->is_slice()) {
            lil::global_value* g = nullptr;
            i64 addend = 0;
            u64 length = 0;
            if (e->kind == expr_kind::string_literal) {
                std::string_view text = e->as<string_literal_expr>().value;
                g = string_global(text);
                length = text.size();
            } else {
                const auto& sl = e->as<slice_expr>();
                g = place_target(sl.base, addend);
                u64 low = sl.low == nullptr ? 0 : sl.low->as<int_literal_expr>().value.low_u64();
                u64 high = sl.high == nullptr ? sl.base->ty->count()
                                              : sl.high->as<int_literal_expr>().value.low_u64();
                addend += static_cast<i64>(low * size_of(t->element()));
                length = high - low;
            }
            fixups_.push_back({offset, g, addend});
            for (u64 i = 0; i < pointer_bytes(); ++i) {
                out[offset + pointer_bytes() + i] = static_cast<char>((length >> (8 * i)) & 0xff);
            }
            return;
        }
        lil::value* v = constant(e, t);
        apint bits = apint::zero(1);
        if (v->kind() == lil::value_kind::constant_int) {
            bits = static_cast<lil::constant_int*>(v)->get();
        } else if (v->kind() == lil::value_kind::constant_float) {
            bits = static_cast<lil::constant_float*>(v)->bits();
        } else {
            return; // null: already zero
        }
        u64 store = m_.layout().store_size(lil_type(t));
        for (u64 i = 0; i < store && i * 8 < bits.width(); ++i) {
            out[offset + i] =
                static_cast<char>(bits.lshr(static_cast<u32>(i * 8)).low_u64() & 0xff);
        }
    }

    lil::global_variable* string_global(std::string_view text) {
        auto found = strings_.find(std::string(text));
        if (found != strings_.end()) {
            return found->second;
        }
        std::string bytes(text);
        bytes.push_back('\0');
        std::string name = ".str." + std::to_string(strings_.size());
        lil::global_variable* g =
            m_.create_global(name, t_.array(t_.i8(), bytes.size()), lil::linkage::internal, true);
        lil::initializer init;
        init.which = lil::initializer::kind::bytes;
        init.bytes = m_.intern(bytes);
        g->set_initializer(init);
        strings_.emplace(std::string(text), g);
        return g;
    }

    lil::value* int_literal(const int_literal_expr& lit, const type* t) {
        if (t->is_float()) {
            double v = lit.value.fits_u64() ? static_cast<double>(lit.value.low_u64())
                                            : std::strtod(lit.value.to_string(10).c_str(), nullptr);
            return m_.get_float(lil_type(t), lit.negative ? -v : v);
        }
        u32 width = t->is_bool() ? 1 : t->width();
        apint v = lit.value.zext_or_trunc(width);
        return m_.get_int(lil_type(t), lit.negative ? v.neg() : v);
    }

    // -- Function bodies ----------------------------------------------------------------------

    void define_function(const function_decl* f) {
        fn_ = functions_.at(f);
        current_ = f;
        trap_block_ = nullptr;
        lil::basic_block* entry = fn_->create_block("entry");
        entry_b_.set_insert_point(entry);
        b_.set_insert_point(entry);
        u32 arg = 0;
        for (const variable_decl* p : f->params) {
            lil::argument* a = fn_->arg(arg++);
            a->set_name(p->name);
            lil::value* slot = entry_b_.alloca_(lil_type(p->ty), 0, p->name);
            entry_b_.store(a, slot);
            variables_[p] = slot;
        }
        lil::basic_block* body = fn_->create_block("body");
        start(body);
        lower_stmt(f->body);
        // Falling off the end: the checker allows this only in void functions.
        if (f->ty->return_type()->is_void()) {
            b_.ret();
        } else {
            b_.unreachable();
        }
        entry_b_.jmp({body});
        remove_unreachable_blocks();
        fn_ = nullptr;
    }

    /// Code after return, break, continue and never calls lands in blocks that nothing reaches.
    /// Values from those blocks are used only by other unreachable blocks, so drop every operand
    /// first, then the blocks.
    void remove_unreachable_blocks() {
        lil::dominator_tree dom(*fn_);
        std::vector<lil::basic_block*> dead;
        for (lil::basic_block& block : fn_->blocks()) {
            if (!dom.reachable(&block)) {
                dead.push_back(&block);
            }
        }
        for (lil::basic_block* block : dead) {
            for (lil::instruction& inst : block->instructions()) {
                for (usize i = 0; i < inst.operand_count(); ++i) {
                    inst.set_operand(i, nullptr);
                }
            }
        }
        for (lil::basic_block* block : dead) {
            while (lil::instruction* inst = block->instructions().back()) {
                inst->erase_from_parent();
            }
            fn_->blocks().remove(block);
        }
    }

    void start(lil::basic_block* block) { b_.set_insert_point(block); }

    /// After a terminator, later code goes into a fresh block that nothing branches to.
    void start_dead() { start(fn_->create_block("dead")); }

    lil::value* temporary(const type* t, std::string_view name = "tmp") {
        return entry_b_.alloca_(lil_type(t), 0, name);
    }

    // -- Statements ---------------------------------------------------------------------------

    void lower_stmt(const stmt* s) {
        switch (s->kind) {
        case stmt_kind::block:
            for (const stmt* inner : s->as<block_stmt>().stmts) {
                lower_stmt(inner);
            }
            return;
        case stmt_kind::declaration: {
            const variable_decl* v = s->as<declaration_stmt>().variable;
            lil::value* slot = temporary(v->ty, v->name);
            variables_[v] = slot;
            if (v->init == nullptr) {
                zero(slot, v->ty);
            } else {
                store_value(slot, v->ty, v->init, false);
            }
            return;
        }
        case stmt_kind::expression: {
            const expr* e = s->as<expression_stmt>().value;
            if (e->ty->is_aggregate()) {
                aggregate_address(e);
            } else {
                value(e);
            }
            return;
        }
        case stmt_kind::assign:
            lower_assign(s->as<assign_stmt>());
            return;
        case stmt_kind::if_: {
            const auto& i = s->as<if_stmt>();
            lil::value* c = value(i.condition);
            lil::basic_block* then_block = fn_->create_block("if.then");
            lil::basic_block* else_block =
                i.else_branch != nullptr ? fn_->create_block("if.else") : nullptr;
            lil::basic_block* done = fn_->create_block("if.end");
            b_.br(c, {then_block}, {else_block != nullptr ? else_block : done});
            start(then_block);
            lower_stmt(i.then_branch);
            b_.jmp({done});
            if (else_block != nullptr) {
                start(else_block);
                lower_stmt(i.else_branch);
                b_.jmp({done});
            }
            start(done);
            return;
        }
        case stmt_kind::while_: {
            const auto& w = s->as<while_stmt>();
            lower_loop(nullptr, w.condition, nullptr, w.body, "while");
            return;
        }
        case stmt_kind::for_: {
            const auto& f = s->as<for_stmt>();
            lower_loop(f.init, f.condition, f.step, f.body, "for");
            return;
        }
        case stmt_kind::break_:
            b_.jmp({loops_.back().break_to});
            start_dead();
            return;
        case stmt_kind::continue_:
            b_.jmp({loops_.back().continue_to});
            start_dead();
            return;
        case stmt_kind::return_: {
            const auto& r = s->as<return_stmt>();
            const type* result = current_->ty->return_type();
            if (r.value == nullptr) {
                b_.ret();
            } else if (result->is_aggregate()) {
                lil::value* slot = temporary(result, "result");
                store_value(slot, result, r.value, false);
                if (r.value->ty->is_never()) {
                    return;
                }
                b_.ret(b_.load(lil_type(result), slot));
            } else {
                lil::value* v = value_as(r.value, result);
                if (r.value->ty->is_never()) {
                    return;
                }
                b_.ret(v);
            }
            start_dead();
            return;
        }
        }
        ALPINE_UNREACHABLE("bad statement kind");
    }

    void lower_loop(const stmt* init, const expr* condition, const stmt* step, const stmt* body,
                    std::string_view name) {
        std::string n(name);
        if (init != nullptr) {
            lower_stmt(init);
        }
        lil::basic_block* cond_block = fn_->create_block(m_.intern(n + ".cond"));
        lil::basic_block* body_block = fn_->create_block(m_.intern(n + ".body"));
        lil::basic_block* step_block =
            step != nullptr ? fn_->create_block(m_.intern(n + ".step")) : nullptr;
        lil::basic_block* done = fn_->create_block(m_.intern(n + ".end"));
        b_.jmp({cond_block});
        start(cond_block);
        if (condition != nullptr) {
            b_.br(value(condition), {body_block}, {done});
        } else {
            b_.jmp({body_block});
        }
        loops_.push_back({done, step_block != nullptr ? step_block : cond_block});
        start(body_block);
        lower_stmt(body);
        loops_.pop_back();
        if (step_block != nullptr) {
            b_.jmp({step_block});
            start(step_block);
            lower_stmt(step);
        }
        b_.jmp({cond_block});
        start(done);
    }

    void lower_assign(const assign_stmt& a) {
        const type* t = a.target->ty;
        if (is_packed_field(a.target)) {
            if (!a.compound) {
                lil::value* v = value_as(a.value, t);
                if (!a.value->ty->is_never()) {
                    write_packed(read_packed(a.target->as<field_expr>()), v);
                }
                return;
            }
            packed_place p = read_packed(a.target->as<field_expr>());
            lil::value* rhs = a.op == binary_op::shl || a.op == binary_op::shr
                                  ? value(a.value)
                                  : value_as(a.value, t);
            write_packed(p, arithmetic(a.op, p.values.back(), rhs, t, a.value->ty));
            return;
        }
        if (a.target->kind == expr_kind::index &&
            a.target->as<index_expr>().base->ty->is_vector()) {
            assign_lane(a);
            return;
        }
        lil::value* target = address(a.target);
        if (!a.compound) {
            store_value(target, t, a.value, true);
            return;
        }
        lil::value* old = b_.load(lil_type(t), target);
        lil::value* rhs = a.op == binary_op::shl || a.op == binary_op::shr ? value(a.value)
                                                                           : value_as(a.value, t);
        lil::value* result = arithmetic(a.op, old, rhs, t, a.value->ty);
        b_.store(result, target);
    }

    /// Stores the value of e (of type t) at address. may_alias: the destination may be read by
    /// e itself, so aggregate literals are built in a temporary first.
    void store_value(lil::value* address, const type* t, const expr* e, bool may_alias) {
        if (t->is_aggregate()) {
            if (e->kind == expr_kind::aggregate && !may_alias) {
                fill(address, e->as<aggregate_expr>());
            } else if (e->kind == expr_kind::call) {
                if (may_alias) {
                    copy(address, call(e->as<call_expr>(), nullptr), t);
                } else {
                    call(e->as<call_expr>(), address);
                }
            } else {
                copy(address, aggregate_address(e), t);
            }
            return;
        }
        lil::value* v = value_as(e, t);
        if (!e->ty->is_never()) {
            b_.store(v, address);
        }
    }

    // -- Aggregates ---------------------------------------------------------------------------

    lil::value* offset(lil::value* base, u64 bytes) {
        if (bytes == 0) {
            return base;
        }
        return b_.ptradd(base, m_.get_int(index_type(), bytes));
    }

    /// Runs body(element_address) for each element of an array: unrolled when short, a loop
    /// when long.
    template <typename Body>
    void for_each_element(lil::value* base, const type* array, Body body) {
        u64 stride = size_of(array->element());
        if (array->count() <= unroll_limit) {
            for (u64 i = 0; i < array->count(); ++i) {
                body(offset(base, i * stride));
            }
            return;
        }
        const lil::type* it = index_type();
        lil::basic_block* loop = fn_->create_block("elements");
        lil::block_param* i = loop->add_param(it, "i");
        lil::basic_block* done = fn_->create_block("elements.end");
        std::array<lil::value*, 1> first{m_.get_int(it, 0)};
        b_.jmp({loop, first});
        start(loop);
        lil::value* element = b_.ptradd(base, b_.mul(i, m_.get_int(it, stride)));
        body(element);
        lil::value* next = b_.add(i, m_.get_int(it, 1));
        lil::value* more = b_.icmp(lil::int_predicate::ult, next, m_.get_int(it, array->count()));
        std::array<lil::value*, 1> next_args{next};
        b_.br(more, {loop, next_args}, {done});
        start(done);
    }

    void copy(lil::value* to, lil::value* from, const type* t) {
        if (t->is_union() || t->is_slice()) {
            // The whole union as one value: copying its fields one by one could change the
            // bytes of the field that is not in use (a bool keeps only its lowest bit).
            b_.store(b_.load(lil_type(t), from), to);
        } else if (t->is_struct()) {
            const auto& fields = t->decl()->fields;
            for (u32 i = 0; i < fields.size(); ++i) {
                u64 at = field_offset(t, i);
                copy(offset(to, at), offset(from, at), fields[i].ty);
            }
        } else if (t->is_array()) {
            u64 stride = size_of(t->element());
            if (t->count() <= unroll_limit) {
                for (u64 i = 0; i < t->count(); ++i) {
                    copy(offset(to, i * stride), offset(from, i * stride), t->element());
                }
                return;
            }
            // Walk both arrays with one index.
            lil::value* delta = b_.cast(opcode::ptrtoint, from, index_type());
            lil::value* base = b_.cast(opcode::ptrtoint, to, index_type());
            lil::value* distance = b_.sub(delta, base);
            for_each_element(to, t, [&](lil::value* element) {
                copy(element, b_.ptradd(element, distance), t->element());
            });
        } else {
            b_.store(b_.load(lil_type(t), from), to);
        }
    }

    lil::value* zero_value(const type* t) {
        if (t->is_bool()) {
            return m_.get_bool(false);
        }
        if (t->is_integer() || t->is_enum() || t->is_packed()) {
            return m_.get_int(lil_type(t), 0);
        }
        if (t->is_vector()) {
            const lil::type* v = lil_type(t);
            lil::value* lane = v->element()->is_float()
                                   ? static_cast<lil::value*>(m_.get_float(v->element(), 0.0))
                                   : m_.get_int(v->element(), 0);
            return m_.get_splat(v, lane);
        }
        if (t->is_float()) {
            return m_.get_float(lil_type(t), 0.0);
        }
        return m_.get_null();
    }

    void zero(lil::value* to, const type* t) {
        if (t->is_slice()) {
            b_.store(m_.get_null(), to);
            b_.store(m_.get_int(index_type(), 0), offset(to, pointer_bytes()));
        } else if (t->is_va_list()) {
            b_.store(m_.get_int(t_.i64(), 0), to);
            b_.store(m_.get_null(), offset(to, 8));
            b_.store(m_.get_null(), offset(to, 16));
            if (aarch64()) {
                b_.store(m_.get_int(t_.i64(), 0), offset(to, 24));
            }
        } else if (t->is_struct()) {
            const auto& fields = t->decl()->fields;
            for (u32 i = 0; i < fields.size(); ++i) {
                zero(offset(to, field_offset(t, i)), fields[i].ty);
            }
        } else if (t->is_array()) {
            for_each_element(to, t, [&](lil::value* element) { zero(element, t->element()); });
        } else {
            b_.store(zero_value(t), to);
        }
    }

    /// Writes an aggregate literal into memory; missing fields and elements become zero.
    void fill(lil::value* to, const aggregate_expr& a) {
        const type* t = a.ty;
        if (t->is_union()) {
            zero(to, t);
            for (const auto& element : a.elements) {
                store_value(to, t->decl()->fields[element.index].ty, element.value, false);
            }
            return;
        }
        if (t->is_struct()) {
            const auto& fields = t->decl()->fields;
            std::vector<const expr*> given(fields.size(), nullptr);
            for (const auto& element : a.elements) {
                given[element.index] = element.value;
            }
            for (u32 i = 0; i < fields.size(); ++i) {
                lil::value* at = offset(to, field_offset(t, i));
                if (given[i] != nullptr) {
                    store_value(at, fields[i].ty, given[i], false);
                } else {
                    zero(at, fields[i].ty);
                }
            }
            return;
        }
        if (a.elements.size() < t->count()) {
            zero(to, t);
        }
        u64 stride = size_of(t->element());
        for (const auto& element : a.elements) {
            store_value(offset(to, element.index * stride), t->element(), element.value, false);
        }
    }

    /// The address of an aggregate value: the object itself for places, otherwise a temporary.
    lil::value* aggregate_address(const expr* e) {
        switch (e->kind) {
        case expr_kind::aggregate: {
            lil::value* slot = temporary(e->ty);
            fill(slot, e->as<aggregate_expr>());
            return slot;
        }
        case expr_kind::call:
            return call(e->as<call_expr>(), nullptr);
        case expr_kind::slice:
            return make_slice_value(e->as<slice_expr>());
        case expr_kind::string_literal: {
            // A string as []const u8: its bytes, without the terminating zero.
            std::string_view text = e->as<string_literal_expr>().value;
            return slice_temporary(e->ty, string_global(text),
                                   m_.get_int(index_type(), text.size()));
        }
        default:
            return address(e);
        }
    }

    // -- Safety checks ------------------------------------------------------------------------

    [[nodiscard]] bool checks() const { return options_.safety != safety::none; }

    /// Traps when failed is true; code continues in a new block otherwise. Every check in a
    /// function shares one trap block.
    void trap_if(lil::value* failed) {
        if (trap_block_ == nullptr) {
            lil::basic_block* here = b_.insert_block();
            trap_block_ = fn_->create_block("check.fail");
            start(trap_block_);
            b_.trap();
            start(here);
        }
        lil::basic_block* ok = fn_->create_block("check.ok");
        b_.br(failed, {trap_block_}, {ok});
        start(ok);
    }

    lil::value* int_const(const lil::type* t, const apint& v) { return m_.get_int(t, v); }

    /// + - * that trap when the exact result does not fit the type.
    lil::value* checked_arithmetic(binary_op op, lil::value* l, lil::value* r, bool is_signed) {
        const lil::type* t = l->ty();
        u32 w = t->integer_width();
        using ip = lil::int_predicate;
        lil::value* zero = m_.get_int(t, 0);
        if (op == binary_op::add || op == binary_op::sub) {
            bool add = op == binary_op::add;
            lil::value* result = add ? b_.add(l, r) : b_.sub(l, r);
            lil::value* overflow = nullptr;
            if (!is_signed) {
                // a + b < a, or a - b with b > a.
                overflow = add ? b_.icmp(ip::ult, result, l) : b_.icmp(ip::ult, l, r);
            } else {
                // The sign of the result differs from both operands' (add), or from l when
                // the operands' signs differ (sub).
                lil::value* x = b_.binary(opcode::xor_, l, result);
                lil::value* y =
                    add ? b_.binary(opcode::xor_, r, result) : b_.binary(opcode::xor_, l, r);
                overflow = b_.icmp(ip::slt, b_.binary(opcode::and_, x, y), zero);
            }
            trap_if(overflow);
            return result;
        }
        lil::value* result = b_.mul(l, r);
        if (w <= 64) {
            // Multiply at twice the width and see whether the result fits.
            const lil::type* wide = t_.integer(2 * w);
            opcode ext = is_signed ? opcode::sext : opcode::zext;
            lil::value* exact = b_.mul(b_.cast(ext, l, wide), b_.cast(ext, r, wide));
            lil::value* back = b_.cast(ext, result, wide);
            trap_if(b_.icmp(ip::ne, exact, back));
            return result;
        }
        // Wider: result / l == r unless l is 0 (or -1, whose only overflow is MIN * -1).
        lil::value* one = m_.get_int(t, 1);
        lil::value* l_zero = b_.icmp(ip::eq, l, zero);
        if (!is_signed) {
            lil::value* divisor = b_.select(l_zero, one, l);
            lil::value* differs = b_.icmp(ip::ne, b_.binary(opcode::udiv, result, divisor), r);
            trap_if(b_.select(l_zero, m_.get_bool(false), differs));
            return result;
        }
        lil::value* minus_one = int_const(t, apint::all_ones(w));
        lil::value* l_minus_one = b_.icmp(ip::eq, l, minus_one);
        lil::value* trivial = b_.binary(opcode::or_, l_zero, l_minus_one);
        lil::value* divisor = b_.select(trivial, one, l);
        lil::value* differs = b_.icmp(ip::ne, b_.binary(opcode::sdiv, result, divisor), r);
        lil::value* min_times_minus_one = b_.binary(
            opcode::and_, l_minus_one, b_.icmp(ip::eq, r, int_const(t, apint::signed_min(w))));
        trap_if(b_.select(trivial, min_times_minus_one, differs));
        return result;
    }

    /// An index of any integer type as a pointer-sized index, trapping unless 0 <= i < limit
    /// (limit is pointer-sized) when checks are on.
    lil::value* checked_index(const expr* index, lil::value* limit) {
        if (!checks()) {
            return widen_index(index);
        }
        using ip = lil::int_predicate;
        lil::value* i = value(index);
        u32 width = index->ty->width();
        u32 bits = m_.layout().pointer_bits();
        if (index->ty->is_signed()) {
            trap_if(b_.icmp(ip::slt, i, m_.get_int(i->ty(), 0)));
        }
        if (width > bits) {
            trap_if(b_.icmp(ip::uge, i, b_.cast(opcode::zext, limit, i->ty())));
            return b_.cast(opcode::trunc, i, index_type());
        }
        lil::value* wide = width == bits ? i : b_.cast(opcode::zext, i, index_type());
        trap_if(b_.icmp(ip::uge, wide, limit));
        return wide;
    }

    /// Under safety=checks, traps if a pointer of type t (which may be nullable) is null.
    lil::value* non_null(lil::value* p, const type* t) {
        if (checks() && t->is_pointer() && t->is_nullable()) {
            trap_if(b_.icmp(lil::int_predicate::eq, p, m_.get_null()));
        }
        return p;
    }

    // -- Slices -------------------------------------------------------------------------------

    u64 pointer_bytes() { return m_.layout().pointer_bytes(); }

    lil::value* slice_temporary(const type* t, lil::value* ptr, lil::value* len) {
        lil::value* slot = temporary(t, "slice");
        b_.store(ptr, slot);
        b_.store(len, offset(slot, pointer_bytes()));
        return slot;
    }

    /// The pointer and length of a slice value at address.
    std::pair<lil::value*, lil::value*> slice_parts(lil::value* address) {
        return {b_.load(t_.ptr(), address),
                b_.load(index_type(), offset(address, pointer_bytes()))};
    }

    /// base[low..high] in a temporary.
    lil::value* make_slice_value(const slice_expr& sl) {
        const type* base = sl.base->ty;
        lil::value* ptr = nullptr;
        lil::value* len = nullptr;
        if (base->is_array()) {
            ptr = address(sl.base);
            len = m_.get_int(index_type(), base->count());
        } else if (base->is_slice()) {
            std::tie(ptr, len) = slice_parts(aggregate_address(sl.base));
        } else {
            ptr = non_null(value(sl.base), sl.base->ty);
        }
        lil::value* low = sl.low != nullptr ? widen_index(sl.low) : m_.get_int(index_type(), 0);
        lil::value* high = sl.high != nullptr ? widen_index(sl.high) : len;
        if (checks()) {
            // 0 <= low <= high <= len; a negative bound becomes a huge index and fails too.
            using ip = lil::int_predicate;
            trap_if(b_.icmp(ip::ugt, low, high));
            if (len != nullptr && sl.high != nullptr) {
                trap_if(b_.icmp(ip::ugt, high, len));
            }
        }
        u64 stride = size_of(sl.ty->element());
        lil::value* bytes = stride == 1 ? low : b_.mul(low, m_.get_int(index_type(), stride));
        return slice_temporary(sl.ty, b_.ptradd(ptr, bytes), b_.sub(high, low));
    }

    // -- CPU features -------------------------------------------------------------------------

    /// A built-in function of LIL, declared on first use.
    lil::function* builtin(std::string_view name, const lil::type* result,
                           std::span<const lil::type* const> params) {
        if (lil::function* f = m_.find_function(name)) {
            return f;
        }
        return m_.create_function(name, t_.function(result, params), lil::linkage::external);
    }

    /// True when the module's CPU level guarantees the feature (which the optimizer folds),
    /// and otherwise the feature's bit in the runtime feature mask.
    lil::value* cpu_has(std::string_view name) {
        if (aarch64()) {
            return aarch64_cpu_has(name);
        }
        auto features = cpu_features();
        usize index = 0;
        while (features[index].name != name) {
            ++index;
        }
        const cpu_feature& f = features[index];
        lil::basic_block* check = fn_->create_block("cpu.check");
        lil::basic_block* done = fn_->create_block("cpu.end");
        lil::block_param* result = done->add_param(t_.i1());
        std::array<lil::value*, 1> yes{m_.get_bool(true)};
        if (f.level != 0) {
            const lil::type* params[] = {t_.i32()};
            std::array<lil::value*, 1> level{m_.get_int(t_.i32(), f.level)};
            lil::value* known = b_.call(builtin(lil::cpu_at_least_name, t_.i1(), params), level);
            b_.br(known, {done, yes}, {check});
        } else {
            b_.jmp({check});
        }
        start(check);
        lil::value* mask = b_.call(cpu_features_function(), {});
        lil::value* bit = b_.binary(opcode::and_, mask, m_.get_int(t_.i64(), u64{1} << index));
        std::array<lil::value*, 1> found{
            b_.icmp(lil::int_predicate::ne, bit, m_.get_int(t_.i64(), 0))};
        b_.jmp({done, found});
        start(done);
        return result;
    }

    /// `i64 @alpine.cpu_features()`: the features of the CPU the program runs on, one bit per
    /// cpu_features() entry, with bit 63 set. The first call reads cpuid (and XCR0, for the
    /// state the OS saves) and caches the mask in a global.
    lil::function* cpu_features_function() {
        if (lil::function* f = m_.find_function("alpine.cpu_features")) {
            return f;
        }
        lil::function* f = m_.create_function("alpine.cpu_features", t_.function(t_.i64(), {}),
                                              lil::linkage::internal);
        lil::global_variable* cache =
            m_.create_global("alpine.cpu_features.cache", t_.i64(), lil::linkage::internal, false);
        lil::initializer zero;
        zero.which = lil::initializer::kind::zero;
        cache->set_initializer(zero);

        lil::builder b(m_);
        const lil::type* cpuid_params[] = {t_.i32(), t_.i32(), t_.i32()};
        lil::function* cpuid = builtin(lil::cpuid_name, t_.i32(), cpuid_params);
        const lil::type* xgetbv_params[] = {t_.i32()};
        lil::function* xgetbv = builtin(lil::xgetbv_name, t_.i64(), xgetbv_params);
        auto i32 = [&](u64 v) { return m_.get_int(t_.i32(), v); };
        auto i64 = [&](u64 v) { return m_.get_int(t_.i64(), v); };
        auto read = [&](u32 leaf, u32 reg) {
            std::array<lil::value*, 3> args{i32(leaf), i32(0), i32(reg)};
            return b.call(cpuid, args);
        };

        lil::basic_block* entry = f->create_block("entry");
        lil::basic_block* compute = f->create_block("compute");
        lil::basic_block* read_xcr0 = f->create_block("xcr0");
        lil::basic_block* join = f->create_block("join");
        lil::block_param* xcr0 = join->add_param(t_.i64());
        b.set_insert_point(entry);
        lil::value* cached = b.load(t_.i64(), cache);
        lil::basic_block* hit = f->create_block("hit");
        b.br(b.icmp(lil::int_predicate::ne, cached, i64(0)), {hit}, {compute});
        b.set_insert_point(hit);
        b.ret(cached);

        // Leaves past the highest one the CPU has give other leaves' data, so they count as
        // zero.
        b.set_insert_point(compute);
        lil::value* max_leaf = read(0, 0);
        lil::value* max_extended = read(0x80000000, 0);
        lil::value* leaf1[4] = {nullptr, nullptr, read(1, 2), read(1, 3)};
        lil::value* has7 = b.icmp(lil::int_predicate::uge, max_leaf, i32(7));
        lil::value* leaf7_ebx = b.select(has7, read(7, 1), i32(0));
        lil::value* has_ext = b.icmp(lil::int_predicate::uge, max_extended, i32(0x80000001));
        lil::value* ext_ecx = b.select(has_ext, read(0x80000001, 2), i32(0));
        lil::value* osxsave =
            b.icmp(lil::int_predicate::ne, b.binary(opcode::and_, leaf1[2], i32(1u << 27)), i32(0));
        std::array<lil::value*, 1> no_state{i64(0)};
        b.br(osxsave, {read_xcr0}, {join, no_state});
        b.set_insert_point(read_xcr0);
        std::array<lil::value*, 1> xcr_index{i32(0)};
        std::array<lil::value*, 1> xcr{b.call(xgetbv, xcr_index)};
        b.jmp({join, xcr});

        b.set_insert_point(join);
        auto all_set = [&](u64 bits) {
            return b.icmp(lil::int_predicate::eq, b.binary(opcode::and_, xcr0, i64(bits)),
                          i64(bits));
        };
        lil::value* avx_state = all_set(0x6);     // xmm and ymm
        lil::value* avx512_state = all_set(0xe6); // and opmask, zmm
        lil::value* mask = i64(u64{1} << 63);
        auto features = cpu_features();
        for (usize k = 0; k < features.size(); ++k) {
            const cpu_feature& c = features[k];
            lil::value* word = c.leaf == 1 ? leaf1[c.reg] : c.leaf == 7 ? leaf7_ebx : ext_ecx;
            lil::value* on = b.icmp(lil::int_predicate::ne,
                                    b.binary(opcode::and_, word, i32(u64{1} << c.bit)), i32(0));
            if (c.os_state != 0) {
                on = b.binary(opcode::and_, on, c.os_state == 1 ? avx_state : avx512_state);
            }
            lil::value* bit = b.binary(opcode::shl, b.cast(opcode::zext, on, t_.i64()), i64(k));
            mask = b.binary(opcode::or_, mask, bit);
        }
        b.store(mask, cache);
        b.ret(mask);
        return f;
    }

    /// @cpu_has on AArch64: true for the baseline features, and otherwise the feature's bit
    /// in the mask that `@alpine.cpu_features()` builds from the ID registers.
    lil::value* aarch64_cpu_has(std::string_view name) {
        auto features = aarch64_cpu_features();
        usize index = 0;
        while (features[index].name != name) {
            ++index;
        }
        if (features[index].baseline) {
            return m_.get_bool(true);
        }
        lil::value* mask = b_.call(aarch64_cpu_features_function(), {});
        lil::value* bit = b_.binary(opcode::and_, mask, m_.get_int(t_.i64(), u64{1} << index));
        return b_.icmp(lil::int_predicate::ne, bit, m_.get_int(t_.i64(), 0));
    }

    /// `i64 @alpine.cpu_features()` for AArch64: one bit per aarch64_cpu_features() entry,
    /// with bit 63 set, read from the ID registers on the first call and cached.
    lil::function* aarch64_cpu_features_function() {
        if (lil::function* f = m_.find_function("alpine.cpu_features")) {
            return f;
        }
        lil::function* f = m_.create_function("alpine.cpu_features", t_.function(t_.i64(), {}),
                                              lil::linkage::internal);
        lil::global_variable* cache =
            m_.create_global("alpine.cpu_features.cache", t_.i64(), lil::linkage::internal, false);
        lil::initializer zero;
        zero.which = lil::initializer::kind::zero;
        cache->set_initializer(zero);

        lil::builder b(m_);
        const lil::type* params[] = {t_.i32()};
        lil::function* id_reg = builtin(lil::aarch64_id_reg_name, t_.i64(), params);
        auto i64 = [&](u64 v) { return m_.get_int(t_.i64(), v); };

        lil::basic_block* entry = f->create_block("entry");
        lil::basic_block* hit = f->create_block("hit");
        lil::basic_block* compute = f->create_block("compute");
        b.set_insert_point(entry);
        lil::value* cached = b.load(t_.i64(), cache);
        b.br(b.icmp(lil::int_predicate::ne, cached, i64(0)), {hit}, {compute});
        b.set_insert_point(hit);
        b.ret(cached);

        b.set_insert_point(compute);
        std::array<lil::value*, 3> registers{};
        for (u32 n = 0; n < 3; ++n) {
            std::array<lil::value*, 1> which{m_.get_int(t_.i32(), n)};
            registers[n] = b.call(id_reg, which);
        }
        lil::value* mask = i64(u64{1} << 63);
        auto features = aarch64_cpu_features();
        for (usize k = 0; k < features.size(); ++k) {
            const aarch64_cpu_feature& c = features[k];
            lil::value* field = b.binary(
                opcode::and_, b.binary(opcode::lshr, registers[c.reg], i64(c.shift)), i64(0xf));
            lil::value* on = b.icmp(lil::int_predicate::uge, field, i64(c.min));
            if (c.signed_field) {
                // 8 to 15 are negative: not implemented.
                on = b.binary(opcode::and_, on, b.icmp(lil::int_predicate::ult, field, i64(8)));
            }
            lil::value* bit = b.binary(opcode::shl, b.cast(opcode::zext, on, t_.i64()), i64(k));
            mask = b.binary(opcode::or_, mask, bit);
        }
        b.store(mask, cache);
        b.ret(mask);
        return f;
    }

    // -- Variadic functions -------------------------------------------------------------------

    lil::function* va_start_function() {
        if (va_start_ == nullptr) {
            const lil::type* params[] = {t_.ptr()};
            va_start_ = m_.create_function(lil::va_start_name, t_.function(t_.void_type(), params),
                                           lil::linkage::external);
        }
        return va_start_;
    }

    /// @va_arg(T, list), as the SysV x86-64 ABI reads the next argument: from the register
    /// save area while integer (or float) registers remain, then from the overflow area.
    /// Arguments were promoted when passed, so a narrow integer reads its i32 and an f32 its
    /// f64.
    lil::value* lower_va_arg(const intrinsic_expr& i) {
        const type* t = representation(i.ty);
        if (aarch64()) {
            return lower_va_arg_aapcs64(i, t);
        }
        lil::value* list = address(i.args[0]);
        bool is_float = t->is_float();
        lil::value* offset_at = is_float ? offset(list, 4) : list;
        lil::value* used = b_.load(t_.i32(), offset_at);
        lil::basic_block* in_registers = fn_->create_block("va.register");
        lil::basic_block* in_memory = fn_->create_block("va.memory");
        lil::basic_block* done = fn_->create_block("va.end");
        lil::block_param* slot = done->add_param(t_.ptr());
        lil::value* limit = m_.get_int(t_.i32(), is_float ? 176 : 48);
        b_.br(b_.icmp(lil::int_predicate::ult, used, limit), {in_registers}, {in_memory});

        start(in_registers);
        lil::value* save_area = b_.load(t_.ptr(), offset(list, 16));
        std::array<lil::value*, 1> register_slot{
            b_.ptradd(save_area, b_.cast(opcode::zext, used, index_type()))};
        b_.store(b_.add(used, m_.get_int(t_.i32(), is_float ? 16 : 8)), offset_at);
        b_.jmp({done, register_slot});

        start(in_memory);
        lil::value* overflow_at = offset(list, 8);
        std::array<lil::value*, 1> memory_slot{b_.load(t_.ptr(), overflow_at)};
        b_.store(b_.ptradd(memory_slot[0], m_.get_int(index_type(), 8)), overflow_at);
        b_.jmp({done, memory_slot});

        start(done);
        if (is_float && t->format() == float_format::f32) {
            lil::value* wide = b_.load(t_.floating(float_format::f64), slot);
            return b_.cast(opcode::fptrunc, wide, lil_type(t));
        }
        if (t->is_bool() || (t->is_integer() && t->width() < 32)) {
            lil::value* promoted = b_.load(t_.i32(), slot);
            return b_.cast(opcode::trunc, promoted, lil_type(t));
        }
        return b_.load(lil_type(t), slot);
    }

    /// @va_arg(T, list) as AAPCS64 reads the next argument: while gr_offs (or vr_offs for
    /// floats) is negative, from that far below gr_top (vr_top), 8 bytes (16 for vector
    /// registers) at a time; then from the stack area, 8 bytes at a time.
    lil::value* lower_va_arg_aapcs64(const intrinsic_expr& i, const type* t) {
        lil::value* list = address(i.args[0]);
        bool is_float = t->is_float();
        lil::value* offset_at = offset(list, is_float ? 28 : 24);
        lil::value* top_at = offset(list, is_float ? 16 : 8);
        lil::value* used = b_.load(t_.i32(), offset_at);
        lil::value* zero = m_.get_int(t_.i32(), 0);
        lil::basic_block* maybe_registers = fn_->create_block("va.register.check");
        lil::basic_block* in_registers = fn_->create_block("va.register");
        lil::basic_block* in_memory = fn_->create_block("va.memory");
        lil::basic_block* done = fn_->create_block("va.end");
        lil::block_param* slot = done->add_param(t_.ptr());
        b_.br(b_.icmp(lil::int_predicate::slt, used, zero), {maybe_registers}, {in_memory});

        start(maybe_registers);
        lil::value* next = b_.add(used, m_.get_int(t_.i32(), is_float ? 16 : 8));
        b_.store(next, offset_at);
        b_.br(b_.icmp(lil::int_predicate::sle, next, zero), {in_registers}, {in_memory});

        start(in_registers);
        lil::value* top = b_.load(t_.ptr(), top_at);
        std::array<lil::value*, 1> register_slot{
            b_.ptradd(top, b_.cast(opcode::sext, used, index_type()))};
        b_.jmp({done, register_slot});

        start(in_memory);
        lil::value* stack_at = list;
        std::array<lil::value*, 1> memory_slot{b_.load(t_.ptr(), stack_at)};
        b_.store(b_.ptradd(memory_slot[0], m_.get_int(index_type(), 8)), stack_at);
        b_.jmp({done, memory_slot});

        start(done);
        if (is_float && t->format() == float_format::f32) {
            lil::value* wide = b_.load(t_.floating(float_format::f64), slot);
            return b_.cast(opcode::fptrunc, wide, lil_type(t));
        }
        if (t->is_bool() || (t->is_integer() && t->width() < 32)) {
            lil::value* promoted = b_.load(t_.i32(), slot);
            return b_.cast(opcode::trunc, promoted, lil_type(t));
        }
        return b_.load(lil_type(t), slot);
    }

    [[nodiscard]] bool aarch64() const { return m_.target().arch == arch::aarch64; }

    // -- Vectors ------------------------------------------------------------------------------

    /// Bool lanes are integers holding 0 or 1, as wide as the lanes of the compare masks the
    /// backend makes for that many lanes (a 4-lane compare fills 32-bit lanes, for example).
    static u32 bool_lane_bits(u64 count) {
        switch (count) {
        case 2:
            return 64;
        case 4:
            return 32;
        case 8:
            return 16;
        default:
            return 8;
        }
    }

    /// A constant of the scalar type of t, or that constant in every lane when t is a vector.
    lil::value* lanewise_constant(const lil::type* t, lil::value* scalar) {
        return t->is_vector() ? static_cast<lil::value*>(m_.get_splat(t, scalar)) : scalar;
    }

    const lil::type* lane_type(const lil::type* t) { return t->is_vector() ? t->element() : t; }

    /// The same number of lanes as t (when t is a vector), of type lane.
    const lil::type* with_lanes(const lil::type* t, const lil::type* lane) {
        return t->is_vector() ? t_.vector(lane, t->count()) : lane;
    }

    /// scalar in every lane of a vector of type t.
    lil::value* splat(lil::value* scalar, const lil::type* t) {
        if (scalar->kind() == lil::value_kind::constant_int ||
            scalar->kind() == lil::value_kind::constant_float) {
            return m_.get_splat(t, scalar);
        }
        lil::value* first = b_.insert_element(m_.get_poison(t), scalar, m_.get_int(t_.i32(), 0));
        lil::value* zeros = m_.get_splat(t_.vector(t_.i32(), t->count()), m_.get_int(t_.i32(), 0));
        return b_.shuffle_vector(first, m_.get_poison(t), zeros);
    }

    /// The i1 mask of a bool vector.
    lil::value* mask_from_bools(lil::value* v) {
        return b_.icmp(lil::int_predicate::ne, v,
                       m_.get_splat(v->ty(), m_.get_int(lane_type(v->ty()), 0)));
    }

    /// The bool vector (of HIL type t) of an i1 mask.
    lil::value* bools_from_mask(lil::value* mask, const type* t) {
        return b_.cast(opcode::zext, mask, lil_type(t));
    }

    /// A lane read from a vector, as a value of the lane type t.
    lil::value* lane_value(lil::value* lane, const type* t) {
        return t->is_bool() ? b_.cast(opcode::trunc, lane, t_.i1()) : lane;
    }

    /// A value of lane type t, as stored in a vector of type vt.
    lil::value* lane_bits(lil::value* v, const type* vt) {
        return vt->element()->is_bool() ? b_.cast(opcode::zext, v, lil_type(vt)->element()) : v;
    }

    /// The lane index of ix, checked against the lane count.
    lil::value* lane_index(const index_expr& ix) {
        if (ix.index->kind == expr_kind::int_literal) {
            // The checker has made sure a literal lane exists.
            return m_.get_int(t_.i32(), ix.index->as<int_literal_expr>().value.low_u64());
        }
        return checked_index(ix.index, m_.get_int(index_type(), ix.base->ty->count()));
    }

    lil::value* vector_literal(const aggregate_expr& a) {
        lil::value* v = zero_value(a.ty);
        for (const auto& element : a.elements) {
            lil::value* lane = value_as(element.value, a.ty->element());
            v = b_.insert_element(v, lane_bits(lane, a.ty), m_.get_int(t_.i32(), element.index));
        }
        return v;
    }

    /// v[i] = value, and the compound forms, on a vector held in a place.
    void assign_lane(const assign_stmt& a) {
        const auto& ix = a.target->as<index_expr>();
        const type* vt = ix.base->ty;
        const type* lane = vt->element();
        lil::value* place = address(ix.base);
        lil::value* i = lane_index(ix);
        lil::value* rhs = a.compound && (a.op == binary_op::shl || a.op == binary_op::shr)
                              ? value(a.value)
                              : value_as(a.value, lane);
        if (a.value->ty->is_never()) {
            return;
        }
        lil::value* v = b_.load(lil_type(vt), place);
        if (a.compound) {
            lil::value* old = lane_value(b_.extract_element(v, i), lane);
            rhs = arithmetic(a.op, old, rhs, lane, a.value->ty);
            v = b_.load(lil_type(vt), place); // the operand may have written to the vector
        }
        b_.store(b_.insert_element(v, lane_bits(rhs, vt), i), place);
    }

    /// Shifts every lane of l by the integer amount, which must be below the lane width.
    lil::value* vector_shift(binary_op op, lil::value* l, lil::value* amount, const type* t,
                             const type* amount_type) {
        const type* lane = t->element();
        lil::value* lanes = splat(shift_amount(amount, lane, amount_type), lil_type(t));
        opcode o = op == binary_op::shl ? opcode::shl
                   : lane->is_signed()  ? opcode::ashr
                                        : opcode::lshr;
        return b_.binary(o, l, lanes);
    }

    lil::value* vector_intrinsic(const intrinsic_expr& i) {
        switch (i.which) {
        case intrinsic_kind::splat: {
            const type* t = i.ty;
            lil::value* lane = value_as(i.args[0], t->element());
            return splat(lane_bits(lane, t), lil_type(t));
        }
        case intrinsic_kind::select: {
            lil::value* mask = mask_from_bools(value(i.args[0]));
            lil::value* a = value_as(i.args[1], i.ty);
            lil::value* b = value_as(i.args[2], i.ty);
            return b_.select(mask, a, b);
        }
        case intrinsic_kind::shuffle: {
            lil::value* a = value(i.args[0]);
            lil::value* b = value_as(i.args[1], i.args[0]->ty);
            std::vector<lil::value*> lanes;
            for (usize n = 2; n < i.args.size(); ++n) {
                lanes.push_back(
                    m_.get_int(t_.i32(), i.args[n]->as<int_literal_expr>().value.low_u64()));
            }
            return b_.shuffle_vector(a, b, m_.get_vector(t_.vector(t_.i32(), lanes.size()), lanes));
        }
        case intrinsic_kind::any:
        case intrinsic_kind::all: {
            lil::value* v = value(i.args[0]);
            bool any = i.which == intrinsic_kind::any;
            lil::value* r = reduce(any ? binary_op::bit_or : binary_op::bit_and, v, i.ty);
            return b_.cast(opcode::trunc, r, t_.i1());
        }
        default: {
            binary_op op = binary_op::add;
            switch (i.which) {
            case intrinsic_kind::reduce_add:
                op = binary_op::add_wrap;
                break;
            case intrinsic_kind::reduce_mul:
                op = binary_op::mul_wrap;
                break;
            case intrinsic_kind::reduce_min:
                op = binary_op::lt;
                break;
            case intrinsic_kind::reduce_max:
                op = binary_op::gt;
                break;
            case intrinsic_kind::reduce_and:
                op = binary_op::bit_and;
                break;
            case intrinsic_kind::reduce_or:
                op = binary_op::bit_or;
                break;
            case intrinsic_kind::reduce_xor:
                op = binary_op::bit_xor;
                break;
            default:
                ALPINE_UNREACHABLE("not a vector intrinsic");
            }
            return reduce(op, value(i.args[0]), i.ty);
        }
        }
    }

    /// One step of a reduction: l op r, where op lt and gt keep the smaller and the larger.
    lil::value* combine(binary_op op, lil::value* l, lil::value* r, const type* lane) {
        if (op == binary_op::lt || op == binary_op::gt) {
            return b_.select(compare(op, l, r, lane), l, r);
        }
        if (lane->is_bool()) {
            return b_.binary(op == binary_op::bit_and ? opcode::and_ : opcode::or_, l, r);
        }
        return arithmetic(op, l, r, lane, lane);
    }

    /// Combines the lanes of v with op. A power-of-two vector folds its upper half onto its
    /// lower half until one lane is left (so float sums add in that tree order); other vectors
    /// combine their lanes from first to last. lane is the result type; for bools it is the
    /// lane integer, which the caller truncates.
    lil::value* reduce(binary_op op, lil::value* v, const type* lane) {
        u64 n = v->ty()->count();
        if (std::has_single_bit(n)) {
            const lil::type* vt = v->ty();
            while (n > 1) {
                u64 half = n / 2;
                std::vector<lil::value*> mask;
                for (u64 k = 0; k < vt->count(); ++k) {
                    mask.push_back(k < half
                                       ? static_cast<lil::value*>(m_.get_int(t_.i32(), k + half))
                                       : m_.get_poison(t_.i32()));
                }
                lil::value* high = b_.shuffle_vector(
                    v, m_.get_poison(vt), m_.get_vector(t_.vector(t_.i32(), mask.size()), mask));
                v = combine(op, v, high, lane);
                n = half;
            }
            return b_.extract_element(v, m_.get_int(t_.i32(), 0));
        }
        lil::value* r = b_.extract_element(v, m_.get_int(t_.i32(), 0));
        for (u64 k = 1; k < n; ++k) {
            r = combine(op, r, b_.extract_element(v, m_.get_int(t_.i32(), k)), lane);
        }
        return r;
    }

    // -- Packed structs -----------------------------------------------------------------------

    /// The struct or union a field belongs to.
    static const type* container(const field_expr& f) {
        return f.through_pointer ? f.base->ty->pointee() : f.base->ty;
    }

    /// Field `index` of a packed struct value: its bits, shifted down and truncated.
    lil::value* extract(lil::value* whole, const type* s, u32 index) {
        const struct_decl* d = s->decl();
        const field_decl& f = d->fields[index];
        if (f.bit_offset != 0) {
            whole = b_.binary(opcode::lshr, whole, m_.get_int(lil_type(s), f.bit_offset));
        }
        const lil::type* ft = lil_type(f.ty);
        return ft == lil_type(s) ? whole : b_.cast(opcode::trunc, whole, ft);
    }

    /// A packed struct value with field `index` replaced by v.
    lil::value* insert(lil::value* whole, const type* s, u32 index, lil::value* v) {
        const struct_decl* d = s->decl();
        const field_decl& f = d->fields[index];
        const lil::type* st = lil_type(s);
        u32 bits = d->bit_width;
        u32 field_bits = lil_type(f.ty)->integer_width();
        if (field_bits == bits) {
            return v;
        }
        apint mask = apint::all_ones(field_bits).zext(bits).shl(f.bit_offset).bit_not();
        lil::value* kept = b_.binary(opcode::and_, whole, m_.get_int(st, mask));
        lil::value* wide = b_.cast(opcode::zext, v, st);
        if (f.bit_offset != 0) {
            wide = b_.binary(opcode::shl, wide, m_.get_int(st, f.bit_offset));
        }
        return b_.binary(opcode::or_, kept, wide);
    }

    /// A field of a packed struct as a place: the address of the integer that holds it, and
    /// the fields from that integer's struct down to this one (packed structs may nest).
    struct packed_place {
        lil::value* address = nullptr;
        const type* root = nullptr;
        std::vector<const field_expr*> chain;
        std::vector<lil::value*> values; ///< The root's value, then each field's value in turn.
    };

    static bool is_packed_field(const expr* e) {
        return e->kind == expr_kind::field && !e->as<field_expr>().enum_member &&
               container(e->as<field_expr>())->is_packed();
    }

    /// Finds the stored integer (evaluating the base expression once) and reads it.
    packed_place read_packed(const field_expr& f) {
        packed_place p;
        const field_expr* cur = &f;
        while (true) {
            p.chain.push_back(cur);
            if (cur->through_pointer) {
                p.address = non_null(value(cur->base), cur->base->ty);
                p.root = container(*cur);
                break;
            }
            if (is_packed_field(cur->base)) {
                cur = &cur->base->as<field_expr>();
                continue;
            }
            p.address = address(cur->base);
            p.root = cur->base->ty;
            break;
        }
        std::ranges::reverse(p.chain);
        p.values.push_back(b_.load(lil_type(p.root), p.address));
        for (const field_expr* field : p.chain) {
            p.values.push_back(extract(p.values.back(), container(*field), field->field_index));
        }
        return p;
    }

    /// Writes v as the innermost field of a place read by read_packed.
    void write_packed(const packed_place& p, lil::value* v) {
        for (usize i = p.chain.size(); i-- > 0;) {
            v = insert(p.values[i], container(*p.chain[i]), p.chain[i]->field_index, v);
        }
        b_.store(v, p.address);
    }

    lil::value* packed_literal(const aggregate_expr& a) {
        lil::value* result = m_.get_int(lil_type(a.ty), 0);
        for (const auto& element : a.elements) {
            const type* ft = a.ty->decl()->fields[element.index].ty;
            lil::value* v = value_as(element.value, ft);
            result = insert(result, a.ty, element.index, v);
        }
        return result;
    }

    // -- Places -------------------------------------------------------------------------------

    /// Converts an index of any integer type to the pointer-sized index type.
    lil::value* widen_index(const expr* index) {
        lil::value* i = value(index);
        u32 from = index->ty->width();
        u32 to = m_.layout().pointer_bits();
        if (from == to) {
            return i;
        }
        if (from > to) {
            return b_.cast(opcode::trunc, i, index_type());
        }
        return b_.cast(index->ty->is_signed() ? opcode::sext : opcode::zext, i, index_type());
    }

    lil::value* address(const expr* e) {
        switch (e->kind) {
        case expr_kind::name:
            return variables_.at(static_cast<const variable_decl*>(e->as<name_expr>().target));
        case expr_kind::deref: {
            const expr* p = e->as<deref_expr>().pointer;
            return non_null(value(p), p->ty);
        }
        case expr_kind::index: {
            const auto& ix = e->as<index_expr>();
            lil::value* base = nullptr;
            lil::value* i = nullptr;
            if (ix.base->ty->is_pointer()) {
                base = non_null(value(ix.base), ix.base->ty);
                i = widen_index(ix.index);
            } else if (ix.base->ty->is_slice()) {
                auto [ptr, len] = slice_parts(aggregate_address(ix.base));
                base = ptr;
                i = checked_index(ix.index, len);
            } else {
                base = aggregate_address(ix.base);
                i = checked_index(ix.index, m_.get_int(index_type(), ix.base->ty->count()));
            }
            u64 stride = size_of(e->ty);
            lil::value* bytes = stride == 1 ? i : b_.mul(i, m_.get_int(index_type(), stride));
            return b_.ptradd(base, bytes);
        }
        case expr_kind::field: {
            const auto& f = e->as<field_expr>();
            lil::value* base =
                f.through_pointer ? non_null(value(f.base), f.base->ty) : aggregate_address(f.base);
            const type* s = f.through_pointer ? f.base->ty->pointee() : f.base->ty;
            return offset(base, field_offset(s, f.field_index));
        }
        default:
            return aggregate_address(e);
        }
    }

    // -- Values -------------------------------------------------------------------------------

    /// The value of e, which has type t or never. A never value lowers to its side effects and
    /// stands in as poison in the dead code after it.
    lil::value* value_as(const expr* e, const type* t) {
        lil::value* v = value(e);
        if (e->ty->is_never()) {
            return m_.get_poison(lil_type(t));
        }
        return v;
    }

    lil::value* value(const expr* e) {
        b_.set_location(e->location);
        switch (e->kind) {
        case expr_kind::int_literal:
            return int_literal(e->as<int_literal_expr>(), e->ty);
        case expr_kind::float_literal:
            return m_.get_float(lil_type(e->ty), e->as<float_literal_expr>().value);
        case expr_kind::bool_literal:
            return m_.get_bool(e->as<bool_literal_expr>().value);
        case expr_kind::null_literal:
            return m_.get_null();
        case expr_kind::string_literal:
            if (e->ty->is_slice()) {
                return aggregate_address(e);
            }
            return string_global(e->as<string_literal_expr>().value);
        case expr_kind::name: {
            const decl* d = e->as<name_expr>().target;
            if (d->kind == decl_kind::function) {
                return functions_.at(static_cast<const function_decl*>(d));
            }
            return b_.load(lil_type(e->ty), address(e));
        }
        case expr_kind::unary:
            return unary(e->as<unary_expr>());
        case expr_kind::binary:
            return binary(e->as<binary_expr>());
        case expr_kind::call:
            return call(e->as<call_expr>(), nullptr);
        case expr_kind::field: {
            const auto& f = e->as<field_expr>();
            if (f.enum_member) {
                return enum_constant(f);
            }
            if (f.slice_field) {
                lil::value* s = f.through_pointer ? non_null(value(f.base), f.base->ty)
                                                  : aggregate_address(f.base);
                return f.field_index == 0 ? b_.load(t_.ptr(), s)
                                          : b_.load(index_type(), offset(s, pointer_bytes()));
            }
            if (const type* s = container(f); s->is_packed()) {
                lil::value* whole = f.through_pointer
                                        ? b_.load(lil_type(s), non_null(value(f.base), f.base->ty))
                                        : value(f.base);
                return extract(whole, s, f.field_index);
            }
            return b_.load(lil_type(e->ty), address(e));
        }
        case expr_kind::index:
            if (e->as<index_expr>().base->ty->is_vector()) {
                const auto& ix = e->as<index_expr>();
                lil::value* v = value(ix.base);
                return lane_value(b_.extract_element(v, lane_index(ix)), e->ty);
            }
            return b_.load(lil_type(e->ty), address(e));
        case expr_kind::deref:
            return b_.load(lil_type(e->ty), address(e));
        case expr_kind::slice:
            return aggregate_address(e);
        case expr_kind::cast:
            return cast(e->as<cast_expr>());
        case expr_kind::aggregate:
            if (e->ty->is_packed()) {
                return packed_literal(e->as<aggregate_expr>());
            }
            if (e->ty->is_vector()) {
                return vector_literal(e->as<aggregate_expr>());
            }
            return aggregate_address(e);
        case expr_kind::intrinsic: {
            const auto& i = e->as<intrinsic_expr>();
            if (i.which == intrinsic_kind::trap) {
                b_.trap();
                start_dead();
                return nullptr;
            }
            switch (i.which) {
            case intrinsic_kind::size_of:
            case intrinsic_kind::align_of:
                return intrinsic_constant(i);
            case intrinsic_kind::va_start: {
                std::array<lil::value*, 1> list{address(i.args[0])};
                b_.call(va_start_function(), list);
                return nullptr;
            }
            case intrinsic_kind::va_end:
                address(i.args[0]); // nothing to release on SysV x86-64
                return nullptr;
            case intrinsic_kind::va_arg:
                return lower_va_arg(i);
            case intrinsic_kind::cpu_has:
                return cpu_has(i.args[0]->as<name_expr>().name);
            default:
                return vector_intrinsic(i);
            }
            return intrinsic_constant(i);
        }
        }
        ALPINE_UNREACHABLE("bad expression kind");
    }

    lil::value* unary(const unary_expr& u) {
        switch (u.op) {
        case unary_op::neg:
            if (u.operand->kind == expr_kind::int_literal) {
                return value(u.operand); // the literal carries the sign
            }
            if (u.ty->is_float()) {
                return b_.fneg(value(u.operand));
            }
            if (u.ty->is_vector() && u.ty->element()->is_float()) {
                return b_.fneg(value(u.operand));
            }
            return arithmetic(binary_op::sub, zero_value(u.ty), value(u.operand), u.ty, u.ty);
        case unary_op::bit_not: {
            const lil::type* t = lil_type(u.ty);
            const lil::type* lane = lane_type(t);
            return b_.binary(
                opcode::xor_, value(u.operand),
                lanewise_constant(t, m_.get_int(lane, apint::all_ones(lane->integer_width()))));
        }
        case unary_op::logical_not: {
            // Bool lanes hold 0 or 1, so only their low bit flips.
            const lil::type* t = lil_type(u.ty);
            return b_.binary(opcode::xor_, value(u.operand),
                             lanewise_constant(t, m_.get_int(lane_type(t), 1)));
        }
        case unary_op::address_of:
            return address(u.operand);
        }
        ALPINE_UNREACHABLE("bad unary operator");
    }

    lil::value* binary(const binary_expr& e) {
        if (e.op == binary_op::logical_and || e.op == binary_op::logical_or) {
            return logical(e);
        }
        // The operands share a type, except that one may be never.
        const type* operand_type = e.lhs->ty->is_never() ? e.rhs->ty : e.lhs->ty;
        if (e.op == binary_op::shl || e.op == binary_op::shr) {
            lil::value* l = value(e.lhs);
            lil::value* r = value(e.rhs);
            return arithmetic(e.op, l, r, e.lhs->ty, e.rhs->ty);
        }
        lil::value* l = value_as(e.lhs, operand_type);
        lil::value* r = value_as(e.rhs, operand_type);
        if (is_comparison(e.op)) {
            if (operand_type->is_vector()) {
                return bools_from_mask(compare(e.op, l, r, operand_type->element()), e.ty);
            }
            return compare(e.op, l, r, representation(operand_type));
        }
        return arithmetic(e.op, l, r, operand_type, operand_type);
    }

    lil::value* logical(const binary_expr& e) {
        bool is_and = e.op == binary_op::logical_and;
        lil::value* l = value(e.lhs);
        lil::basic_block* rhs_block = fn_->create_block(is_and ? "and.rhs" : "or.rhs");
        lil::basic_block* done = fn_->create_block(is_and ? "and.end" : "or.end");
        lil::block_param* result = done->add_param(t_.i1());
        std::array<lil::value*, 1> short_value{m_.get_bool(!is_and)};
        if (is_and) {
            b_.br(l, {rhs_block}, {done, short_value});
        } else {
            b_.br(l, {done, short_value}, {rhs_block});
        }
        start(rhs_block);
        std::array<lil::value*, 1> r{value_as(e.rhs, e.ty)};
        b_.jmp({done, r});
        start(done);
        return result;
    }

    lil::value* compare(binary_op op, lil::value* l, lil::value* r, const type* t) {
        if (t->is_float()) {
            lil::float_predicate p = lil::float_predicate::oeq;
            switch (op) {
            case binary_op::eq:
                p = lil::float_predicate::oeq;
                break;
            case binary_op::ne:
                p = lil::float_predicate::une;
                break;
            case binary_op::lt:
                p = lil::float_predicate::olt;
                break;
            case binary_op::le:
                p = lil::float_predicate::ole;
                break;
            case binary_op::gt:
                p = lil::float_predicate::ogt;
                break;
            case binary_op::ge:
                p = lil::float_predicate::oge;
                break;
            default:
                ALPINE_UNREACHABLE("not a comparison");
            }
            return b_.fcmp(p, l, r);
        }
        bool is_signed = t->is_integer() && t->is_signed();
        using ip = lil::int_predicate;
        ip p = ip::eq;
        switch (op) {
        case binary_op::eq:
            p = ip::eq;
            break;
        case binary_op::ne:
            p = ip::ne;
            break;
        case binary_op::lt:
            p = is_signed ? ip::slt : ip::ult;
            break;
        case binary_op::le:
            p = is_signed ? ip::sle : ip::ule;
            break;
        case binary_op::gt:
            p = is_signed ? ip::sgt : ip::ugt;
            break;
        case binary_op::ge:
            p = is_signed ? ip::sge : ip::uge;
            break;
        default:
            ALPINE_UNREACHABLE("not a comparison");
        }
        return b_.icmp(p, l, r);
    }

    /// l op r, where l has type t; for shifts r has its own integer type amount_type.
    lil::value* arithmetic(binary_op op, lil::value* l, lil::value* r, const type* t,
                           const type* amount_type) {
        // Vectors work lane by lane, and their integer + - * always wrap.
        bool vector = t->is_vector();
        if (vector && (op == binary_op::shl || op == binary_op::shr)) {
            return vector_shift(op, l, r, t, amount_type);
        }
        if (vector) {
            t = t->element();
        }
        if (t->is_float()) {
            opcode o = opcode::fadd;
            switch (op) {
            case binary_op::add:
            case binary_op::add_wrap: // from reductions
                o = opcode::fadd;
                break;
            case binary_op::sub:
                o = opcode::fsub;
                break;
            case binary_op::mul:
            case binary_op::mul_wrap:
                o = opcode::fmul;
                break;
            case binary_op::div:
                o = opcode::fdiv;
                break;
            case binary_op::rem:
                o = opcode::frem;
                break;
            default:
                ALPINE_UNREACHABLE("not a float operator");
            }
            return b_.binary(o, l, r);
        }
        bool is_signed = t->is_signed();
        switch (op) {
        case binary_op::add:
        case binary_op::sub:
        case binary_op::mul:
            if (checks() && !vector) {
                return checked_arithmetic(op, l, r, is_signed);
            }
            [[fallthrough]];
        case binary_op::add_wrap:
        case binary_op::sub_wrap:
        case binary_op::mul_wrap:
            return op == binary_op::add || op == binary_op::add_wrap   ? b_.add(l, r)
                   : op == binary_op::sub || op == binary_op::sub_wrap ? b_.sub(l, r)
                                                                       : b_.mul(l, r);
        case binary_op::div:
            return b_.binary(is_signed ? opcode::sdiv : opcode::udiv, l, r);
        case binary_op::rem:
            return b_.binary(is_signed ? opcode::srem : opcode::urem, l, r);
        case binary_op::bit_and:
            return b_.binary(opcode::and_, l, r);
        case binary_op::bit_or:
            return b_.binary(opcode::or_, l, r);
        case binary_op::bit_xor:
            return b_.binary(opcode::xor_, l, r);
        case binary_op::shl:
        case binary_op::shr:
            return shift(op, l, r, t, amount_type);
        default:
            ALPINE_UNREACHABLE("not an arithmetic operator");
        }
    }

    /// Shifting by the width or more traps, so every HIL shift is defined.
    lil::value* shift(binary_op op, lil::value* l, lil::value* amount, const type* t,
                      const type* amount_type) {
        amount = shift_amount(amount, t, amount_type);
        opcode o = op == binary_op::shl ? opcode::shl
                   : t->is_signed()     ? opcode::ashr
                                        : opcode::lshr;
        return b_.binary(o, l, amount);
    }

    /// A shift amount (of type amount_type) for a value of integer type t: trapping when it is
    /// t's width or more, and then converted to t.
    lil::value* shift_amount(lil::value* amount, const type* t, const type* amount_type) {
        u32 width = t->width();
        u32 amount_width = amount_type->width();
        bool can_overflow = amount_width >= 32 || (u64{1} << amount_width) > width;
        if (can_overflow) {
            lil::value* limit = m_.get_int(lil_type(amount_type), width);
            lil::value* too_far = b_.icmp(lil::int_predicate::uge, amount, limit);
            lil::basic_block* trap = fn_->create_block("shift.trap");
            lil::basic_block* ok = fn_->create_block("shift.ok");
            b_.br(too_far, {trap}, {ok});
            start(trap);
            b_.trap();
            start(ok);
        }
        if (amount_width > width) {
            amount = b_.cast(opcode::trunc, amount, lil_type(t));
        } else if (amount_width < width) {
            amount = b_.cast(opcode::zext, amount, lil_type(t));
        }
        return amount;
    }

    lil::value* call(const call_expr& c, lil::value* result_slot) {
        const type* f = c.callee->ty->pointee();
        lil::value* callee = nullptr;
        if (c.callee->kind == expr_kind::name &&
            c.callee->as<name_expr>().target->kind == decl_kind::function) {
            callee =
                functions_.at(static_cast<const function_decl*>(c.callee->as<name_expr>().target));
        } else {
            callee = non_null(value(c.callee), c.callee->ty);
        }
        std::vector<lil::value*> args;
        const type* result = f->return_type();
        for (usize i = 0; i < c.args.size(); ++i) {
            if (i >= f->params().size()) {
                args.push_back(promote_variadic(c.args[i]));
                continue;
            }
            const type* p = f->params()[i];
            if (p->is_aggregate()) {
                lil::value* copy_slot = temporary(p, "arg");
                store_value(copy_slot, p, c.args[i], false);
                args.push_back(b_.load(lil_type(p), copy_slot));
            } else {
                args.push_back(value_as(c.args[i], p));
            }
        }
        b_.set_location(c.location);
        const lil::type* signature = lil_signature(f);
        if (f->is_variadic()) {
            // The call site lists the type of every argument it passes.
            std::vector<const lil::type*> types;
            for (lil::value* a : args) {
                types.push_back(a->ty());
            }
            signature = t_.function(lil_type(result), types);
        }
        lil::instruction* inst = b_.call(signature, callee, args);
        if (result->is_never()) {
            b_.unreachable();
            start_dead();
            return nullptr;
        }
        if (result->is_aggregate()) {
            if (result_slot == nullptr) {
                result_slot = temporary(result, "call.result");
            }
            b_.store(inst, result_slot);
            return result_slot;
        }
        return inst;
    }

    /// An argument passed to '...', after C's default argument promotions: integers narrower
    /// than 32 bits (and bools) become i32, keeping their value, and f32 becomes f64.
    lil::value* promote_variadic(const expr* e) {
        const type* t = representation(e->ty);
        lil::value* v = value(e);
        if (e->ty->is_never()) {
            return m_.get_poison(t_.i32());
        }
        if (t->is_bool()) {
            return b_.cast(opcode::zext, v, t_.i32());
        }
        if (t->is_integer() && t->width() < 32) {
            return b_.cast(t->is_signed() ? opcode::sext : opcode::zext, v, t_.i32());
        }
        if (t->is_float() && t->format() == float_format::f32) {
            return b_.cast(opcode::fpext, v, t_.floating(float_format::f64));
        }
        return v;
    }

    lil::value* cast(const cast_expr& c) {
        const type* from = representation(c.operand->ty);
        const type* to = representation(c.ty);
        lil::value* v = value_as(c.operand, from->is_never() ? to : from);
        if (from->is_never() || lil_type(from) == lil_type(to)) {
            return v;
        }
        // Vectors convert lane by lane; target is the whole result type.
        const lil::type* target = lil_type(to);
        if (to->is_vector()) {
            from = from->element();
            to = to->element();
        }
        if (to->is_integer() && (from->is_integer() || from->is_bool())) {
            u32 from_width = lane_type(v->ty())->integer_width();
            if (from_width == to->width()) {
                return v; // bool lanes as wide as the result
            }
            if (from_width > to->width()) {
                return b_.cast(opcode::trunc, v, target);
            }
            bool sign = from->is_integer() && from->is_signed();
            return b_.cast(sign ? opcode::sext : opcode::zext, v, target);
        }
        if (to->is_float() && from->is_integer()) {
            return b_.cast(from->is_signed() ? opcode::sitofp : opcode::uitofp, v, target);
        }
        if (to->is_integer() && from->is_float()) {
            return float_to_int(v, from, to, target);
        }
        if (to->is_float() && from->is_float()) {
            u32 a = float_bits(from->format());
            u32 b = float_bits(to->format());
            if (a < b) {
                return b_.cast(opcode::fpext, v, target);
            }
            if (a > b) {
                return b_.cast(opcode::fptrunc, v, target);
            }
            // f16 <-> bf16: through f32, which holds both exactly.
            lil::value* wide =
                b_.cast(opcode::fpext, v, with_lanes(target, t_.floating(float_format::f32)));
            return b_.cast(opcode::fptrunc, wide, target);
        }
        if (to->is_integer() && from->is_pointer()) {
            return b_.cast(opcode::ptrtoint, v, lil_type(to));
        }
        if (to->is_pointer() && from->is_integer()) {
            return b_.cast(opcode::inttoptr, v, lil_type(to));
        }
        return v; // pointer to pointer
    }

    /// Float to integer saturates: NaN becomes 0, and values out of range become the nearest
    /// end of the range.
    lil::value* float_to_int(lil::value* x, const type* from, const type* to,
                             const lil::type* target) {
        const lil::type* ft = lil_type(from);
        const lil::type* it = lil_type(to);
        auto lanes = [&](lil::value* c) { return lanewise_constant(x->ty(), c); };
        auto int_lanes = [&](lil::value* c) { return lanewise_constant(target, c); };
        u32 w = to->width();
        bool is_signed = to->is_signed();
        lil::value* converted = b_.cast(is_signed ? opcode::fptosi : opcode::fptoui, x, target);
        lil::value* low =
            lanes(m_.get_float(ft, is_signed ? -std::ldexp(1.0, static_cast<int>(w - 1)) : 0.0));
        lil::value* high =
            lanes(m_.get_float(ft, std::ldexp(1.0, static_cast<int>(is_signed ? w - 1 : w))));
        lil::value* min =
            int_lanes(m_.get_int(it, is_signed ? apint::signed_min(w) : apint::zero(w)));
        lil::value* max =
            int_lanes(m_.get_int(it, is_signed ? apint::signed_max(w) : apint::all_ones(w)));
        lil::value* r = b_.select(b_.fcmp(lil::float_predicate::oge, x, high), max, converted);
        r = b_.select(b_.fcmp(lil::float_predicate::olt, x, low), min, r);
        return b_.select(b_.fcmp(lil::float_predicate::uno, x, x), int_lanes(m_.get_int(it, 0)), r);
    }

    struct loop_targets {
        lil::basic_block* break_to;
        lil::basic_block* continue_to;
    };

    const module& h_;
    lil::module& m_;
    lil::type_table& t_;
    lil::builder b_;
    lil::builder entry_b_; ///< Appends stack slots to the entry block.
    std::unordered_map<const function_decl*, lil::function*> functions_;
    std::unordered_map<const variable_decl*, lil::value*> variables_;
    std::map<std::string, lil::global_variable*> strings_;
    std::vector<lil::pointer_fixup> fixups_; ///< The pointers in the global being encoded.
    std::vector<loop_targets> loops_;
    lil::function* fn_ = nullptr;
    const function_decl* current_ = nullptr;
    lower_options options_;
    lil::function* va_start_ = nullptr;      ///< @alpine.va_start, declared when first used.
    lil::basic_block* trap_block_ = nullptr; ///< The function's shared target of failed checks.
};

} // namespace

std::unique_ptr<lil::module> lower(const module& m, context& ctx, const lower_options& options) {
    auto result = std::make_unique<lil::module>(ctx, m.name(), options.target.value_or(m.target()));
    lowering(m, *result, options).run();
    return result;
}

std::unique_ptr<lil::module> compile(context& ctx, const source_manager& sources, u32 file,
                                     diagnostic_engine& diags, const lower_options& options) {
    std::unique_ptr<module> m = parse(sources, file, diags);
    if (m != nullptr && options.target) {
        m->set_target(*options.target); // @cpu_has names the target's features
    }
    if (m == nullptr || !check(*m, diags)) {
        return nullptr;
    }
    std::unique_ptr<lil::module> result = lower(*m, ctx, options);
    if (!lil::verify(*result, diags)) {
        return nullptr;
    }
    return result;
}

} // namespace alpine::hil
