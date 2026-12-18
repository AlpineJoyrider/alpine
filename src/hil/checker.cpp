#include "alpine/hil/checker.hpp"

#include "alpine/hil/parser.hpp"

#include <algorithm>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace alpine::hil {

namespace {

std::string quote(const type* t) {
    return "'" + t->to_string() + "'";
}

/// Is an expression's type still open, to be decided by its context?
bool is_untyped(const expr* e) {
    switch (e->kind) {
    case expr_kind::int_literal:
    case expr_kind::float_literal:
    case expr_kind::null_literal:
        return true;
    case expr_kind::unary: {
        const auto& u = e->as<unary_expr>();
        return (u.op == unary_op::neg || u.op == unary_op::bit_not) && is_untyped(u.operand);
    }
    case expr_kind::binary: {
        const auto& b = e->as<binary_expr>();
        if (is_comparison(b.op) || b.op == binary_op::logical_and ||
            b.op == binary_op::logical_or) {
            return false;
        }
        if (b.op == binary_op::shl || b.op == binary_op::shr) {
            return is_untyped(b.lhs);
        }
        return is_untyped(b.lhs) && is_untyped(b.rhs);
    }
    default:
        return false;
    }
}

class checker {
public:
    checker(module& m, diagnostic_engine& diags) : m_(m), t_(m.types()), diags_(diags) {}

    bool run() {
        collect();
        for (decl* d : m_.decls) {
            if (d->kind == decl_kind::enumeration) {
                resolve_enum(static_cast<enum_decl*>(d));
            }
        }
        for (decl* d : m_.decls) {
            if (d->kind == decl_kind::structure) {
                resolve_struct(static_cast<struct_decl*>(d));
            }
        }
        for (decl* d : m_.decls) {
            if (d->kind == decl_kind::function) {
                check_signature(static_cast<function_decl*>(d));
            } else if (d->kind == decl_kind::variable) {
                check_global_type(static_cast<variable_decl*>(d));
            }
        }
        for (decl* d : m_.decls) {
            if (d->kind == decl_kind::function) {
                check_body(static_cast<function_decl*>(d));
            } else if (d->kind == decl_kind::variable) {
                check_global_init(static_cast<variable_decl*>(d));
            }
        }
        return !failed_;
    }

private:
    void error(source_location at, std::string message) {
        diags_.error(at, std::move(message));
        failed_ = true;
    }

    // -- Names --------------------------------------------------------------------------------

    void collect() {
        for (decl* d : m_.decls) {
            if (is_keyword(d->name) || is_primitive_type_name(d->name)) {
                error(d->location,
                      "'" + std::string(d->name) + "' is reserved and cannot be a name");
                continue;
            }
            auto [it, inserted] = globals_.try_emplace(d->name, d);
            if (!inserted) {
                error(d->location, "'" + std::string(d->name) + "' is already declared");
            }
        }
    }

    decl* lookup(std::string_view name) {
        for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
            auto found = it->find(name);
            if (found != it->end()) {
                return found->second;
            }
        }
        auto found = globals_.find(name);
        return found == globals_.end() ? nullptr : found->second;
    }

    void declare_local(variable_decl* v) {
        if (is_keyword(v->name) || is_primitive_type_name(v->name)) {
            error(v->location, "'" + std::string(v->name) + "' is reserved and cannot be a name");
            return;
        }
        auto [it, inserted] = scopes_.back().try_emplace(v->name, v);
        if (!inserted) {
            error(v->location, "'" + std::string(v->name) + "' is already declared in this scope");
        }
    }

    // -- Types --------------------------------------------------------------------------------

    const type* primitive(std::string_view name) {
        if (name == "void") {
            return t_.void_type();
        }
        if (name == "never") {
            return t_.never();
        }
        if (name == "bool") {
            return t_.boolean();
        }
        if (name == "va_list") {
            return t_.va_list();
        }
        if (name == "usize") {
            return t_.usize();
        }
        if (name == "isize") {
            return t_.isize();
        }
        static constexpr std::pair<std::string_view, float_format> floats[] = {
            {"f16", float_format::f16},
            {"bf16", float_format::bf16},
            {"f32", float_format::f32},
            {"f64", float_format::f64},
            {"f128", float_format::f128}};
        for (auto [text, format] : floats) {
            if (name == text) {
                return t_.floating(format);
            }
        }
        u32 width = 0;
        for (char c : name.substr(1)) {
            width = width * 10 + static_cast<u32>(c - '0');
        }
        return t_.integer(width, name[0] == 'i');
    }

    /// Resolves type syntax. Value types (fields, elements, variables) must be complete, which
    /// resolves the fields of the structs they contain and finds structs that contain themselves.
    const type* resolve(type_expr* te) {
        te->resolved = resolve_inner(te);
        return te->resolved;
    }

    const type* resolve_inner(type_expr* te) {
        switch (te->kind) {
        case type_expr_kind::named: {
            if (is_primitive_type_name(te->name)) {
                return primitive(te->name);
            }
            auto found = globals_.find(te->name);
            if (found == globals_.end()) {
                error(te->location, "unknown type '" + std::string(te->name) + "'");
                return t_.error();
            }
            if (found->second->kind == decl_kind::enumeration) {
                auto* e = static_cast<enum_decl*>(found->second);
                resolve_enum(e);
                return e->ty;
            }
            if (found->second->kind != decl_kind::structure) {
                error(te->location, "'" + std::string(te->name) + "' is not a type");
                return t_.error();
            }
            return t_.structure(static_cast<struct_decl*>(found->second));
        }
        case type_expr_kind::pointer: {
            const type* pointee = resolve(te->element);
            if (pointee->is_error()) {
                return pointee;
            }
            if (pointee->is_never()) {
                error(te->location, "a pointer cannot point to 'never'");
                return t_.error();
            }
            return t_.pointer(pointee, te->nullable, te->is_const);
        }
        case type_expr_kind::array: {
            const type* element = resolve(te->element);
            if (element->is_error()) {
                return element;
            }
            if (!element->is_object()) {
                error(te->element->location, "an array cannot hold " + quote(element));
                return t_.error();
            }
            if (te->count == 0) {
                error(te->location, "an array needs at least one element");
                return t_.error();
            }
            return t_.array(element, te->count);
        }
        case type_expr_kind::slice: {
            const type* element = resolve(te->element);
            if (element->is_error()) {
                return element;
            }
            if (!element->is_object()) {
                error(te->element->location, "a slice cannot hold " + quote(element));
                return t_.error();
            }
            return t_.slice(element, te->is_const);
        }
        case type_expr_kind::vector: {
            const type* element = resolve(te->element);
            if (element->is_error()) {
                return element;
            }
            if (!element->is_integer() && !element->is_float() && !element->is_bool()) {
                error(te->element->location,
                      "vector lanes must be integers, floats or bools, not " + quote(element));
                return t_.error();
            }
            if (te->count == 0 || te->count > 65535) {
                error(te->location, "a vector needs 1 to 65535 lanes");
                return t_.error();
            }
            return t_.vector(element, te->count);
        }
        case type_expr_kind::function: {
            const type* result = te->element == nullptr ? t_.void_type() : resolve(te->element);
            std::vector<const type*> params;
            bool bad = result->is_error();
            for (type_expr* p : te->params) {
                const type* pt = resolve(p);
                if (!pt->is_error() && !pt->is_object()) {
                    error(p->location, "a parameter cannot have type " + quote(pt));
                    pt = t_.error();
                }
                bad = bad || pt->is_error();
                params.push_back(pt);
            }
            return bad ? t_.error() : t_.function(result, params, te->variadic);
        }
        }
        ALPINE_UNREACHABLE("bad type syntax");
    }

    /// Resolves a type that is stored by value and makes sure it is complete.
    const type* resolve_value(type_expr* te, std::string_view what) {
        const type* t = resolve(te);
        if (t->is_error()) {
            return t;
        }
        if (!t->is_object()) {
            error(te->location, std::string(what) + " cannot have type " + quote(t));
            return t_.error();
        }
        if (!complete(t, te->location)) {
            return t_.error();
        }
        return t;
    }

    bool complete(const type* t, source_location at) {
        while (t->is_array()) {
            t = t->element();
        }
        if (!t->is_struct()) {
            return true;
        }
        struct_decl* s = t->decl();
        if (s->status == struct_decl::state::resolving) {
            error(at,
                  "struct '" + std::string(s->name) + "' contains itself; use a pointer instead");
            return false;
        }
        resolve_struct(s);
        return s->ty != nullptr && !s->ty->is_error();
    }

    void resolve_struct(struct_decl* s) {
        if (s->status != struct_decl::state::unresolved) {
            return;
        }
        s->status = struct_decl::state::resolving;
        bool ok = true;
        for (usize i = 0; i < s->fields.size(); ++i) {
            field_decl& f = s->fields[i];
            for (usize j = 0; j < i; ++j) {
                if (s->fields[j].name == f.name) {
                    error(f.location, "field '" + std::string(f.name) + "' is already declared");
                }
            }
            f.ty = resolve_value(f.type_syntax, "a field");
            ok = ok && !f.ty->is_error();
        }
        if (ok && s->is_packed) {
            ok = lay_out_packed(s);
        }
        s->status = struct_decl::state::resolved;
        s->ty = ok ? t_.structure(s) : t_.error();
    }

    /// The bits a value of t takes in a packed struct, or 0 if it cannot be a packed field.
    static u32 packed_bits(const type* t) {
        if (t->is_integer()) {
            return t->width();
        }
        if (t->is_bool()) {
            return 1;
        }
        if (t->is_enum()) {
            return t->backing()->width();
        }
        if (t->is_packed()) {
            return t->decl()->bit_width;
        }
        return 0;
    }

    /// Gives each field of a packed struct its bits, the first field in the lowest ones.
    bool lay_out_packed(struct_decl* s) {
        u64 offset = 0;
        bool ok = true;
        for (field_decl& f : s->fields) {
            u32 bits = packed_bits(f.ty);
            if (bits == 0) {
                error(
                    f.type_syntax->location,
                    "a packed struct field must be an integer, bool, enum or packed struct, not " +
                        quote(f.ty));
                ok = false;
                continue;
            }
            f.bit_offset = static_cast<u32>(std::min<u64>(offset, 65535));
            offset += bits;
        }
        if (ok && offset > 65535) {
            error(s->location, "packed struct '" + std::string(s->name) + "' has " +
                                   std::to_string(offset) + " bits; the limit is 65535");
            ok = false;
        }
        s->bit_width = static_cast<u32>(offset);
        return ok;
    }

    /// Resolves an enum's backing type and the values of its members.
    void resolve_enum(enum_decl* e) {
        if (e->ty != nullptr) {
            return;
        }
        e->ty = t_.error(); // until resolved; an enum cannot refer to itself
        const type* backing = t_.integer(32, true);
        if (e->backing_syntax != nullptr) {
            backing = resolve(e->backing_syntax);
            if (backing->is_error()) {
                return;
            }
            if (!backing->is_integer()) {
                error(e->backing_syntax->location,
                      "an enum is stored as an integer type, not " + quote(backing));
                return;
            }
        }
        u32 width = backing->width();
        bool ok = true;
        for (usize i = 0; i < e->members.size(); ++i) {
            enum_member& m = e->members[i];
            for (usize j = 0; j < i; ++j) {
                if (e->members[j].name == m.name) {
                    error(m.location, "member '" + std::string(m.name) + "' is already declared");
                    ok = false;
                }
            }
            if (m.value != nullptr) {
                const expr* v = m.value;
                bool negative = false;
                if (v->kind == expr_kind::unary && v->as<unary_expr>().op == unary_op::neg) {
                    negative = true;
                    v = v->as<unary_expr>().operand;
                }
                if (v->kind != expr_kind::int_literal) {
                    error(m.value->location, "an enum member's value must be an integer literal");
                    ok = false;
                    continue;
                }
                auto& lit = const_cast<int_literal_expr&>(v->as<int_literal_expr>());
                lit.negative = negative;
                const type* t = check_int_literal(lit, backing);
                m.value->ty = t;
                lit.ty = t;
                apint value = lit.value.zext_or_trunc(width);
                m.resolved = negative ? value.neg() : value;
                continue;
            }
            if (i == 0) {
                m.resolved = apint(width, 0);
                continue;
            }
            const apint& previous = e->members[i - 1].resolved;
            bool at_max = backing->is_signed() ? previous.is_signed_max() : previous.is_all_ones();
            if (at_max) {
                error(m.location, "member '" + std::string(m.name) +
                                      "' is one more than the largest " + quote(backing));
                ok = false;
                continue;
            }
            m.resolved = previous.add(apint(width, 1));
        }
        if (ok) {
            e->ty = t_.enumeration(e, backing);
        }
    }

    void check_signature(function_decl* f) {
        const type* result = resolve(f->return_syntax);
        bool bad = result->is_error();
        if (!bad && result->is_function()) {
            error(f->return_syntax->location,
                  "a function cannot return a function; return a pointer");
            bad = true;
        }
        if (!bad && result->is_aggregate() && !complete(result, f->return_syntax->location)) {
            bad = true;
        }
        std::vector<const type*> params;
        for (variable_decl* p : f->params) {
            p->ty = resolve_value(p->type_syntax, "a parameter");
            bad = bad || p->ty->is_error();
            params.push_back(p->ty);
        }
        if (bad) {
            f->ty = t_.error();
            return;
        }
        f->ty = t_.function(result, params, f->is_variadic);
    }

    void check_global_type(variable_decl* v) {
        v->ty = resolve_value(v->type_syntax, "a global");
        if (v->is_const && v->init == nullptr && !v->is_extern) {
            error(v->location, "constant '" + std::string(v->name) + "' needs an initializer");
        }
    }

    void check_global_init(variable_decl* v) {
        if (v->init == nullptr || v->ty->is_error()) {
            return;
        }
        coerce(v->init, v->ty, "the initializer");
        if (!v->init->ty->is_error()) {
            check_constant(v->init);
        }
    }

    /// A place whose address is known when the program is linked: a global variable, or a
    /// field or constant-index element of one.
    static bool is_constant_place(const expr* e) {
        switch (e->kind) {
        case expr_kind::name: {
            const decl* d = e->as<name_expr>().target;
            return d != nullptr && d->kind == decl_kind::variable &&
                   static_cast<const variable_decl*>(d)->which == variable_kind::global;
        }
        case expr_kind::field: {
            const auto& f = e->as<field_expr>();
            return !f.through_pointer && !f.enum_member && !f.slice_field &&
                   !f.base->ty->is_packed() && is_constant_place(f.base);
        }
        case expr_kind::index: {
            const auto& ix = e->as<index_expr>();
            return ix.base->ty->is_array() && ix.index->kind == expr_kind::int_literal &&
                   is_constant_place(ix.base);
        }
        default:
            return false;
        }
    }

    static u64 literal_u64(const expr* e) {
        const apint& v = e->as<int_literal_expr>().value;
        return v.fits_u64() ? v.low_u64() : ~u64{0};
    }

    /// Global initializers must be known when the program is linked.
    void check_constant(const expr* e) {
        switch (e->kind) {
        case expr_kind::int_literal:
        case expr_kind::float_literal:
        case expr_kind::bool_literal:
        case expr_kind::null_literal:
        case expr_kind::string_literal:
            return;
        case expr_kind::intrinsic:
            if (e->as<intrinsic_expr>().which == intrinsic_kind::size_of ||
                e->as<intrinsic_expr>().which == intrinsic_kind::align_of) {
                return;
            }
            break;
        case expr_kind::unary: {
            const auto& u = e->as<unary_expr>();
            if (u.op == unary_op::neg && (u.operand->kind == expr_kind::int_literal ||
                                          u.operand->kind == expr_kind::float_literal)) {
                return;
            }
            if (u.op == unary_op::address_of && is_constant_place(u.operand)) {
                if (u.operand->kind == expr_kind::index) {
                    const auto& ix = u.operand->as<index_expr>();
                    const auto& lit = ix.index->as<int_literal_expr>();
                    if (!lit.value.fits_u64() || lit.value.low_u64() >= ix.base->ty->count()) {
                        error(ix.index->location,
                              "the index is past the end of " + quote(ix.base->ty));
                    }
                }
                return;
            }
            break;
        }
        case expr_kind::name:
            if (e->as<name_expr>().target != nullptr &&
                e->as<name_expr>().target->kind == decl_kind::function) {
                return;
            }
            break;
        case expr_kind::field:
            if (e->as<field_expr>().enum_member) {
                return;
            }
            break;
        case expr_kind::aggregate:
            for (const auto& element : e->as<aggregate_expr>().elements) {
                check_constant(element.value);
            }
            return;
        case expr_kind::slice: {
            // A slice of a global array with literal bounds.
            const auto& sl = e->as<slice_expr>();
            bool literal_bounds = (sl.low == nullptr || sl.low->kind == expr_kind::int_literal) &&
                                  (sl.high == nullptr || sl.high->kind == expr_kind::int_literal);
            if (sl.base->ty->is_array() && is_constant_place(sl.base) && literal_bounds) {
                u64 count = sl.base->ty->count();
                u64 low = sl.low == nullptr ? 0 : literal_u64(sl.low);
                u64 high = sl.high == nullptr ? count : literal_u64(sl.high);
                if (low > high || high > count) {
                    error(sl.location, "the bounds are outside " + quote(sl.base->ty));
                }
                return;
            }
            break;
        }
        default:
            break;
        }
        error(e->location, "a global's initializer must be a constant");
    }

    // -- Conversions --------------------------------------------------------------------------

    /// The implicit conversions: adding const or nullability to a pointer, and from never.
    static bool assignable(const type* from, const type* to) {
        if (from == to || from->is_error() || to->is_error() || from->is_never()) {
            return true;
        }
        if (from->is_pointer() && to->is_pointer() && from->pointee() == to->pointee()) {
            return (!from->is_nullable() || to->is_nullable()) &&
                   (!from->is_const() || to->is_const());
        }
        if (from->is_slice() && to->is_slice() && from->element() == to->element()) {
            return !from->is_const() || to->is_const();
        }
        return false;
    }

    /// Checks e against an expected type and reports a mismatch.
    const type* coerce(expr* e, const type* to, std::string_view what) {
        const type* from = check_expr(e, to);
        if (!assignable(from, to)) {
            error(e->location, std::string(what) + " has type " + quote(from) + ", but " +
                                   quote(to) + " is expected");
        }
        return to;
    }

    // -- Expressions --------------------------------------------------------------------------

    const type* check_expr(expr* e, const type* expected) {
        e->ty = check_expr_inner(e, expected);
        return e->ty;
    }

    const type* check_int_literal(int_literal_expr& lit, const type* expected) {
        if (expected != nullptr && expected->is_float()) {
            return expected;
        }
        const type* t =
            expected != nullptr && expected->is_integer() ? expected : t_.integer(32, true);
        u32 bits = lit.value.active_bits();
        bool fits = false;
        if (!t->is_signed()) {
            fits = (!lit.negative || lit.value.is_zero()) && bits <= t->width();
        } else if (!lit.negative) {
            fits = bits <= t->width() - 1;
        } else {
            fits = bits <= t->width() - 1 || (bits == t->width() && lit.value.is_power_of_two());
        }
        if (!fits) {
            error(lit.location, "the literal " + std::string(lit.negative ? "-" : "") +
                                    lit.value.to_string(10) + " does not fit in " + quote(t));
        }
        return t;
    }

    const type* check_expr_inner(expr* e, const type* expected) {
        switch (e->kind) {
        case expr_kind::int_literal:
            return check_int_literal(e->as<int_literal_expr>(), expected);
        case expr_kind::float_literal:
            return expected != nullptr && expected->is_float() ? expected
                                                               : t_.floating(float_format::f64);
        case expr_kind::bool_literal:
            return t_.boolean();
        case expr_kind::null_literal:
            if (expected != nullptr && expected->is_pointer() && expected->is_nullable()) {
                return expected;
            }
            if (expected != nullptr && expected->is_pointer()) {
                error(e->location, "null is not a valid " + quote(expected) +
                                       "; only nullable pointers (?^T) can be null");
                return t_.error();
            }
            error(e->location, "null needs a nullable pointer type from its context");
            return t_.error();
        case expr_kind::string_literal:
            // Like other literals, a string adapts to its context: []const u8 or ^const u8.
            if (expected != nullptr && expected == t_.slice(t_.integer(8, false), true)) {
                return expected;
            }
            return t_.pointer(t_.integer(8, false), false, true);
        case expr_kind::name:
            return check_name(e->as<name_expr>());
        case expr_kind::unary:
            return check_unary(e->as<unary_expr>(), expected);
        case expr_kind::binary:
            return check_binary(e->as<binary_expr>(), expected);
        case expr_kind::call:
            return check_call(e->as<call_expr>());
        case expr_kind::index:
            return check_index(e->as<index_expr>());
        case expr_kind::slice:
            return check_slice(e->as<slice_expr>());
        case expr_kind::field:
            return check_field(e->as<field_expr>());
        case expr_kind::deref: {
            auto& d = e->as<deref_expr>();
            const type* p = check_expr(d.pointer, nullptr);
            if (p->is_error()) {
                return p;
            }
            if (!p->is_pointer()) {
                error(d.location, "only pointers can be dereferenced, not " + quote(p));
                return t_.error();
            }
            if (!p->pointee()->is_object()) {
                error(d.location, "cannot dereference " + quote(p));
                return t_.error();
            }
            return p->pointee();
        }
        case expr_kind::cast:
            return check_cast(e->as<cast_expr>());
        case expr_kind::aggregate:
            return check_aggregate(e->as<aggregate_expr>());
        case expr_kind::intrinsic:
            return check_intrinsic(e->as<intrinsic_expr>());
        }
        ALPINE_UNREACHABLE("bad expression kind");
    }

    bool expect_args(intrinsic_expr& i, usize count) {
        if (i.args.size() == count) {
            return true;
        }
        error(i.location, "@" + std::string(intrinsic_name(i.which)) + " takes " +
                              std::to_string(count) + " argument" + (count == 1 ? "" : "s") +
                              (intrinsic_takes_type(i.which) ? " after the type" : ""));
        for (expr* a : i.args) {
            check_expr(a, nullptr);
        }
        return false;
    }

    /// Checks an argument that must be a vector; with integers_or_bools, of integers or bools.
    const type* vector_arg(intrinsic_expr& i, expr* a, const type* expected = nullptr) {
        const type* t = check_expr(a, expected);
        if (t->is_error()) {
            return t;
        }
        if (!t->is_vector()) {
            error(a->location,
                  "@" + std::string(intrinsic_name(i.which)) + " needs a vector, not " + quote(t));
            return t_.error();
        }
        return t;
    }

    const type* check_intrinsic(intrinsic_expr& i) {
        switch (i.which) {
        case intrinsic_kind::trap:
            expect_args(i, 0);
            return t_.never();
        case intrinsic_kind::size_of:
        case intrinsic_kind::align_of: {
            const type* t = resolve_value(i.type_arg, "@sizeof and @alignof");
            if (!expect_args(i, 0)) {
                return t_.error();
            }
            return t->is_error() ? t : t_.usize();
        }
        case intrinsic_kind::splat: {
            const type* t = resolve(i.type_arg);
            if (!expect_args(i, 1) || t->is_error()) {
                return t_.error();
            }
            if (!t->is_vector()) {
                error(i.type_arg->location, "@splat makes a vector, not " + quote(t));
                check_expr(i.args[0], nullptr);
                return t_.error();
            }
            coerce(i.args[0], t->element(), "the lane value");
            return t;
        }
        case intrinsic_kind::select: {
            if (!expect_args(i, 3)) {
                return t_.error();
            }
            const type* mask = vector_arg(i, i.args[0]);
            const type* a = vector_arg(i, i.args[1]);
            if (mask->is_error() || a->is_error()) {
                check_expr(i.args[2], nullptr);
                return t_.error();
            }
            coerce(i.args[2], a, "the third argument");
            if (!mask->element()->is_bool() || mask->count() != a->count()) {
                error(i.args[0]->location, "the mask of @select must be <" +
                                               std::to_string(a->count()) + ">bool, not " +
                                               quote(mask));
                return t_.error();
            }
            return a;
        }
        case intrinsic_kind::shuffle: {
            if (i.args.size() < 3) {
                error(i.location, "@shuffle takes two vectors and at least one lane index");
                for (expr* a : i.args) {
                    check_expr(a, nullptr);
                }
                return t_.error();
            }
            const type* a = vector_arg(i, i.args[0]);
            if (a->is_error()) {
                return a;
            }
            coerce(i.args[1], a, "the second vector");
            u64 lanes_in = 2 * a->count();
            bool ok = true;
            for (usize n = 2; n < i.args.size(); ++n) {
                expr* index = i.args[n];
                check_expr(index, t_.integer(32, false));
                if (index->kind != expr_kind::int_literal ||
                    !index->as<int_literal_expr>().value.fits_u64() ||
                    index->as<int_literal_expr>().value.low_u64() >= lanes_in) {
                    error(index->location, "a lane index of @shuffle must be a literal from 0 to " +
                                               std::to_string(lanes_in - 1));
                    ok = false;
                }
            }
            return ok ? t_.vector(a->element(), i.args.size() - 2) : t_.error();
        }
        case intrinsic_kind::va_start:
        case intrinsic_kind::va_end: {
            if (!expect_args(i, 1)) {
                return t_.error();
            }
            va_list_arg(i);
            if (i.which == intrinsic_kind::va_start &&
                (current_ == nullptr || !current_->is_variadic)) {
                error(i.location, "@va_start can only be used in a function that ends with '...'");
            }
            return t_.void_type();
        }
        case intrinsic_kind::cpu_has: {
            // The argument is a feature name, not an expression.
            if (i.args.size() != 1 || i.args[0]->kind != expr_kind::name) {
                error(i.location, "@cpu_has takes one feature name, as in @cpu_has(avx2)");
                return t_.error();
            }
            std::string_view name = i.args[0]->as<name_expr>().name;
            std::vector<std::string_view> names = cpu_feature_names(m_.target());
            if (std::ranges::find(names, name) != names.end()) {
                i.args[0]->ty = t_.boolean();
                return t_.boolean();
            }
            std::string known;
            for (std::string_view n : names) {
                known += (known.empty() ? "" : ", ") + std::string(n);
            }
            error(i.args[0]->location, "unknown CPU feature '" + std::string(name) + "' for " +
                                           m_.target().to_string() + "; @cpu_has knows " + known);
            return t_.error();
        }
        case intrinsic_kind::va_arg: {
            const type* t = resolve_value(i.type_arg, "@va_arg");
            if (!expect_args(i, 1)) {
                return t_.error();
            }
            va_list_arg(i);
            if (t->is_error()) {
                return t;
            }
            if (!passes_to_variadic(t)) {
                error(i.type_arg->location,
                      "@va_arg cannot read " + quote(t) + "; " + std::string(variadic_types));
                return t_.error();
            }
            return t;
        }
        case intrinsic_kind::reduce_add:
        case intrinsic_kind::reduce_mul:
        case intrinsic_kind::reduce_min:
        case intrinsic_kind::reduce_max:
        case intrinsic_kind::reduce_and:
        case intrinsic_kind::reduce_or:
        case intrinsic_kind::reduce_xor:
        case intrinsic_kind::any:
        case intrinsic_kind::all: {
            if (!expect_args(i, 1)) {
                return t_.error();
            }
            const type* v = vector_arg(i, i.args[0]);
            if (v->is_error()) {
                return v;
            }
            const type* lane = v->element();
            bool ok = false;
            switch (i.which) {
            case intrinsic_kind::reduce_add:
            case intrinsic_kind::reduce_mul:
            case intrinsic_kind::reduce_min:
            case intrinsic_kind::reduce_max:
                ok = lane->is_numeric();
                break;
            case intrinsic_kind::any:
            case intrinsic_kind::all:
                ok = lane->is_bool();
                break;
            default:
                ok = lane->is_integer();
                break;
            }
            if (!ok) {
                error(i.args[0]->location,
                      "@" + std::string(intrinsic_name(i.which)) + " cannot reduce " + quote(v));
                return t_.error();
            }
            return lane;
        }
        }
        ALPINE_UNREACHABLE("bad intrinsic");
    }

    const type* check_name(name_expr& n) {
        decl* d = lookup(n.name);
        if (d == nullptr) {
            error(n.location, "unknown name '" + std::string(n.name) + "'");
            return t_.error();
        }
        n.target = d;
        switch (d->kind) {
        case decl_kind::variable: {
            const type* t = static_cast<variable_decl*>(d)->ty;
            return t == nullptr ? t_.error() : t;
        }
        case decl_kind::function: {
            const type* f = static_cast<function_decl*>(d)->ty;
            return f == nullptr || f->is_error() ? t_.error() : t_.pointer(f);
        }
        case decl_kind::structure:
        case decl_kind::enumeration:
            error(n.location, "'" + std::string(n.name) + "' is a type, not a value");
            return t_.error();
        }
        ALPINE_UNREACHABLE("bad declaration kind");
    }

    struct place_info {
        bool is_place = false;
        bool writable = false;
    };

    /// Can e be assigned to or have its address taken?
    place_info place_of(const expr* e) const {
        switch (e->kind) {
        case expr_kind::name: {
            const decl* d = e->as<name_expr>().target;
            if (d != nullptr && d->kind == decl_kind::variable) {
                return {true, !static_cast<const variable_decl*>(d)->is_const};
            }
            return {};
        }
        case expr_kind::deref: {
            const type* p = e->as<deref_expr>().pointer->ty;
            return {true, p != nullptr && p->is_pointer() && !p->is_const()};
        }
        case expr_kind::index: {
            const expr* base = e->as<index_expr>().base;
            if (base->ty->is_pointer() || base->ty->is_slice()) {
                return {true, !base->ty->is_const()};
            }
            return place_of(base);
        }
        case expr_kind::field: {
            const auto& f = e->as<field_expr>();
            if (f.slice_field || f.enum_member) {
                return {}; // .ptr and .len are read-only
            }
            if (f.through_pointer) {
                return {true, !f.base->ty->is_const()};
            }
            return place_of(f.base);
        }
        default:
            return {};
        }
    }

    static bool is_packed_field(const field_expr& f) {
        if (f.enum_member || f.base->ty == nullptr) {
            return false;
        }
        const type* s = f.through_pointer ? f.base->ty->pointee() : f.base->ty;
        return s->is_packed();
    }

    const type* check_unary(unary_expr& u, const type* expected) {
        if (u.op == unary_op::neg && u.operand->kind == expr_kind::int_literal) {
            auto& lit = u.operand->as<int_literal_expr>();
            lit.negative = true;
            return check_expr(u.operand, expected);
        }
        if (u.op == unary_op::address_of) {
            const type* t = check_expr(u.operand, nullptr);
            if (t->is_error()) {
                return t;
            }
            place_info p = place_of(u.operand);
            if (u.operand->kind == expr_kind::field &&
                is_packed_field(u.operand->as<field_expr>())) {
                error(u.location, "cannot take the address of a field of a packed struct");
                return t_.error();
            }
            if (u.operand->kind == expr_kind::index &&
                u.operand->as<index_expr>().base->ty->is_vector()) {
                error(u.location, "cannot take the address of a vector lane");
                return t_.error();
            }
            if (!p.is_place && u.operand->kind == expr_kind::name) {
                error(u.location,
                      "'" + std::string(u.operand->as<name_expr>().name) +
                          "' is a function, which is already a pointer; leave out the '&'");
                return t_.error();
            }
            if (!p.is_place) {
                error(u.location, "can only take the address of a variable, field, element or p^");
                return t_.error();
            }
            return t_.pointer(t, false, !p.writable);
        }
        const type* hint = expected != nullptr && expected->is_numeric() ? expected : nullptr;
        const type* t = check_expr(u.operand, hint);
        if (t->is_error()) {
            return t;
        }
        const type* lane = lanes(t); // vectors work lane by lane
        switch (u.op) {
        case unary_op::neg:
            if (!lane->is_numeric()) {
                error(u.location, "'-' needs an integer or float operand, not " + quote(t));
                return t_.error();
            }
            return t;
        case unary_op::bit_not:
            if (!lane->is_integer()) {
                error(u.location, "'~' needs an integer operand, not " + quote(t));
                return t_.error();
            }
            return t;
        case unary_op::logical_not:
            if (!lane->is_bool()) {
                error(u.location, "'!' needs a bool operand, not " + quote(t));
                return t_.error();
            }
            return t;
        case unary_op::address_of:
            break;
        }
        ALPINE_UNREACHABLE("bad unary operator");
    }

    /// The type of each lane of a vector, or t itself.
    static const type* lanes(const type* t) { return t->is_vector() ? t->element() : t; }

    /// Bitwise and wrapping operators work on integers only.
    static bool integer_only(binary_op op) {
        return op == binary_op::bit_and || op == binary_op::bit_or || op == binary_op::bit_xor ||
               op == binary_op::add_wrap || op == binary_op::sub_wrap || op == binary_op::mul_wrap;
    }

    const type* check_binary(binary_expr& b, const type* expected) {
        if (b.op == binary_op::logical_and || b.op == binary_op::logical_or) {
            coerce(b.lhs, t_.boolean(),
                   "the left operand of '" + std::string(spelling(b.op)) + "'");
            coerce(b.rhs, t_.boolean(),
                   "the right operand of '" + std::string(spelling(b.op)) + "'");
            return t_.boolean();
        }
        bool comparison = is_comparison(b.op);
        const type* hint =
            comparison || expected == nullptr || !expected->is_numeric() ? nullptr : expected;
        if (b.op == binary_op::shl || b.op == binary_op::shr) {
            const type* lt = check_expr(b.lhs, hint);
            const type* rt = check_expr(b.rhs, lt->is_integer() ? lt : nullptr);
            if (lt->is_error() || rt->is_error()) {
                return t_.error();
            }
            // A vector shifts every lane by one integer amount.
            if (!lanes(lt)->is_integer() || !rt->is_integer()) {
                error(b.location, "'" + std::string(spelling(b.op)) +
                                      "' needs integer operands, not " + quote(lt) + " and " +
                                      quote(rt));
                return t_.error();
            }
            return lt;
        }
        const type* lt = nullptr;
        const type* rt = nullptr;
        if (is_untyped(b.lhs) && !is_untyped(b.rhs)) {
            rt = check_expr(b.rhs, hint);
            lt = check_expr(b.lhs, rt);
        } else {
            lt = check_expr(b.lhs, hint);
            rt = check_expr(b.rhs, lt);
        }
        if (lt->is_error() || rt->is_error()) {
            return t_.error();
        }
        const type* common = lt;
        if (lt != rt) {
            if (assignable(rt, lt)) {
                common = lt;
            } else if (assignable(lt, rt)) {
                common = rt;
            } else {
                error(b.location, "the operands of '" + std::string(spelling(b.op)) +
                                      "' have different types, " + quote(lt) + " and " + quote(rt));
                return t_.error();
            }
        }
        if (comparison) {
            bool ordered = b.op != binary_op::eq && b.op != binary_op::ne;
            if (common->is_vector()) {
                // Lane by lane, giving a vector of bools.
                const type* lane = common->element();
                if (lane->is_numeric() || (!ordered && lane->is_bool())) {
                    return t_.vector(t_.boolean(), common->count());
                }
            } else if (common->is_numeric() || common->is_pointer() || common->is_enum() ||
                       (!ordered && (common->is_bool() || common->is_packed()))) {
                return t_.boolean();
            }
            error(b.location, "values of type " + quote(common) + " cannot be compared with '" +
                                  std::string(spelling(b.op)) + "'");
            return t_.error();
        }
        bool bitwise = integer_only(b.op);
        const type* lane = lanes(common);
        bool bool_lanes =
            common->is_vector() && lane->is_bool() &&
            (b.op == binary_op::bit_and || b.op == binary_op::bit_or || b.op == binary_op::bit_xor);
        if (!bool_lanes && (bitwise ? !lane->is_integer() : !lane->is_numeric())) {
            error(b.location, "'" + std::string(spelling(b.op)) + "' needs " +
                                  (bitwise ? "integer" : "integer or float") + " operands, not " +
                                  quote(common));
            return t_.error();
        }
        return common;
    }

    const type* check_call(call_expr& c) {
        const type* callee = check_expr(c.callee, nullptr);
        if (callee->is_error()) {
            for (expr* a : c.args) {
                check_expr(a, nullptr);
            }
            return callee;
        }
        if (!callee->is_pointer() || !callee->pointee()->is_function()) {
            error(c.location, "cannot call a value of type " + quote(callee));
            for (expr* a : c.args) {
                check_expr(a, nullptr);
            }
            return t_.error();
        }
        const type* f = callee->pointee();
        bool count_ok = f->is_variadic() ? c.args.size() >= f->params().size()
                                         : c.args.size() == f->params().size();
        if (!count_ok) {
            error(c.location, "the call passes " + std::to_string(c.args.size()) + " argument" +
                                  (c.args.size() == 1 ? "" : "s") + ", but the function takes " +
                                  (f->is_variadic() ? "at least " : "") +
                                  std::to_string(f->params().size()));
            for (expr* a : c.args) {
                check_expr(a, nullptr);
            }
            return f->return_type();
        }
        for (usize i = 0; i < f->params().size(); ++i) {
            coerce(c.args[i], f->params()[i], "argument " + std::to_string(i + 1));
        }
        for (usize i = f->params().size(); i < c.args.size(); ++i) {
            check_variadic_arg(c.args[i]);
        }
        return f->return_type();
    }

    static constexpr std::string_view variadic_types =
        "variadic arguments are integers up to 64 bits, f32, f64, bools, enums or pointers";

    /// Whether values of type t can be passed to '...' and read with @va_arg.
    static bool passes_to_variadic(const type* t) {
        const type* r = t->is_enum() ? t->backing() : t;
        return r->is_bool() || r->is_pointer() || (r->is_integer() && r->width() <= 64) ||
               (r->is_float() &&
                (r->format() == float_format::f32 || r->format() == float_format::f64));
    }

    /// The va_list argument of @va_start, @va_arg or @va_end: a variable (or other writable
    /// place) of type va_list.
    void va_list_arg(intrinsic_expr& i) {
        expr* a = i.args[0];
        const type* t = check_expr(a, nullptr);
        if (t->is_error()) {
            return;
        }
        if (!t->is_va_list()) {
            error(a->location,
                  "@" + std::string(intrinsic_name(i.which)) + " needs a va_list, not " + quote(t));
        } else if (!place_of(a).writable) {
            error(a->location, "@" + std::string(intrinsic_name(i.which)) +
                                   " needs a va_list variable it can update");
        }
    }

    /// An argument passed to '...'. Literals get their default types (i32 and f64), and
    /// lowering applies C's default argument promotions.
    void check_variadic_arg(expr* a) {
        const type* t = check_expr(a, nullptr);
        if (t->is_error() || t->is_never()) {
            return;
        }
        if (!passes_to_variadic(t)) {
            error(a->location,
                  "cannot pass " + quote(t) + " to '...'; " + std::string(variadic_types));
        }
    }

    const type* check_index(index_expr& ix) {
        const type* base = check_expr(ix.base, nullptr);
        const type* index = check_expr(ix.index, t_.usize());
        if (base->is_error() || index->is_error()) {
            return t_.error();
        }
        if (!index->is_integer()) {
            error(ix.index->location, "an index must be an integer, not " + quote(index));
            return t_.error();
        }
        if (base->is_array() || base->is_slice() || base->is_vector()) {
            if (base->is_vector() && ix.index->kind == expr_kind::int_literal &&
                (!ix.index->as<int_literal_expr>().value.fits_u64() ||
                 ix.index->as<int_literal_expr>().value.low_u64() >= base->count())) {
                error(ix.index->location, "lane index out of range for " + quote(base));
            }
            return base->element();
        }
        if (base->is_pointer() && base->pointee()->is_object()) {
            return base->pointee();
        }
        error(ix.location, "cannot index a value of type " + quote(base));
        return t_.error();
    }

    const type* check_slice(slice_expr& sl) {
        const type* base = check_expr(sl.base, nullptr);
        bool bad = base->is_error();
        for (expr* bound : {sl.low, sl.high}) {
            if (bound == nullptr) {
                continue;
            }
            const type* t = check_expr(bound, t_.usize());
            if (!t->is_error() && !t->is_integer()) {
                error(bound->location, "a slice bound must be an integer, not " + quote(t));
                bad = true;
            }
            bad = bad || t->is_error();
        }
        if (bad) {
            return t_.error();
        }
        if (base->is_slice()) {
            return base;
        }
        if (base->is_array()) {
            place_info p = place_of(sl.base);
            if (!p.is_place) {
                error(sl.base->location,
                      "only an array variable, field or element can be sliced; store the "
                      "array in a variable first");
                return t_.error();
            }
            return t_.slice(base->element(), !p.writable);
        }
        if (base->is_pointer() && base->pointee()->is_object()) {
            if (sl.high == nullptr) {
                error(sl.location, "slicing a pointer needs an end, as in p[0..n]");
                return t_.error();
            }
            return t_.slice(base->pointee(), base->is_const());
        }
        error(sl.location, "cannot slice a value of type " + quote(base));
        return t_.error();
    }

    /// Name.member, where Name is an enum: the member's constant value.
    std::optional<const type*> check_enum_member(field_expr& f) {
        if (f.base->kind != expr_kind::name) {
            return std::nullopt;
        }
        auto& n = f.base->as<name_expr>();
        decl* d = lookup(n.name);
        if (d == nullptr || d->kind != decl_kind::enumeration) {
            return std::nullopt;
        }
        auto* e = static_cast<enum_decl*>(d);
        n.target = d;
        resolve_enum(e);
        n.ty = e->ty;
        if (e->ty->is_error()) {
            return e->ty;
        }
        for (u32 i = 0; i < e->members.size(); ++i) {
            if (e->members[i].name == f.name) {
                f.enum_member = true;
                f.field_index = i;
                return e->ty;
            }
        }
        error(f.location,
              "enum '" + std::string(e->name) + "' has no member '" + std::string(f.name) + "'");
        return t_.error();
    }

    const type* check_field(field_expr& f) {
        if (auto member = check_enum_member(f)) {
            return *member;
        }
        const type* base = check_expr(f.base, nullptr);
        if (base->is_error()) {
            return base;
        }
        const type* s = base;
        if (base->is_pointer() && (base->pointee()->is_struct() || base->pointee()->is_slice())) {
            s = base->pointee();
            f.through_pointer = true;
        }
        if (s->is_slice()) {
            f.slice_field = true;
            if (f.name == "ptr") {
                f.field_index = 0;
                return t_.pointer(s->element(), true, s->is_const());
            }
            if (f.name == "len") {
                f.field_index = 1;
                return t_.usize();
            }
            error(f.location,
                  "a slice has the fields 'ptr' and 'len', not '" + std::string(f.name) + "'");
            return t_.error();
        }
        if (!s->is_struct()) {
            error(f.location, "a value of type " + quote(base) + " has no fields");
            return t_.error();
        }
        struct_decl* d = s->decl();
        for (u32 i = 0; i < d->fields.size(); ++i) {
            if (d->fields[i].name == f.name) {
                f.field_index = i;
                return d->fields[i].ty == nullptr ? t_.error() : d->fields[i].ty;
            }
        }
        error(f.location, std::string(d->is_union ? "union '" : "struct '") + std::string(d->name) +
                              "' has no field '" + std::string(f.name) + "'");
        return t_.error();
    }

    const type* check_cast(cast_expr& c) {
        const type* to = resolve(c.target);
        const type* from = check_expr(c.operand, nullptr);
        if (to->is_error() || from->is_error()) {
            return t_.error();
        }
        bool ok = false;
        if (from->is_vector() || to->is_vector()) {
            // Lane by lane, between vectors with the same number of lanes.
            if (from->is_vector() && to->is_vector() && from->count() == to->count()) {
                const type* f = from->element();
                const type* t = to->element();
                ok = f == t ||
                     (t->is_integer() && (f->is_integer() || f->is_bool() || f->is_float())) ||
                     (t->is_float() && (f->is_integer() || f->is_float()));
            }
        } else if (from == to) {
            ok = true;
        } else if (to->is_integer()) {
            ok = from->is_integer() || from->is_bool() || from->is_float() || from->is_pointer() ||
                 from->is_enum();
        } else if (to->is_enum()) {
            ok = from->is_integer();
        }
        // A packed struct and an integer of the same width convert bit for bit.
        if (to->is_packed() && from->is_integer()) {
            ok = from->width() == to->decl()->bit_width;
        } else if (from->is_packed() && to->is_integer()) {
            ok = to->width() == from->decl()->bit_width;
        } else if (to->is_float()) {
            ok = from->is_integer() || from->is_float();
        } else if (to->is_pointer()) {
            ok = from->is_pointer() || from->is_integer();
        }
        if (!ok && (from->is_packed() || to->is_packed())) {
            const type* packed = from->is_packed() ? from : to;
            error(c.location, "cannot cast " + quote(from) + " to " + quote(to) + "; " +
                                  quote(packed) + " converts only to and from integers of its " +
                                  std::to_string(packed->decl()->bit_width) + " bits");
            return t_.error();
        }
        if (!ok) {
            error(c.location, "cannot cast " + quote(from) + " to " + quote(to));
            return t_.error();
        }
        return to;
    }

    const type* check_aggregate(aggregate_expr& a) {
        const type* t = resolve_value(a.type_syntax, "a literal");
        if (t->is_error()) {
            for (auto& element : a.elements) {
                check_expr(element.value, nullptr);
            }
            return t;
        }
        if (t->is_vector()) {
            if (a.elements.size() > t->count()) {
                error(a.location, "too many lanes for " + quote(t));
            }
            for (usize n = 0; n < a.elements.size(); ++n) {
                auto& element = a.elements[n];
                if (!element.field.empty()) {
                    error(element.location, "vector lanes cannot be named");
                }
                element.index = static_cast<u32>(n);
                coerce(element.value, t->element(), "lane " + std::to_string(n));
            }
            return t;
        }
        if ((!t->is_aggregate() && !t->is_packed()) || t->is_va_list() || t->is_slice()) {
            error(a.location, "only structs, unions and arrays can be written as literals with "
                              "'{', not " +
                                  quote(t));
            return t_.error();
        }
        if (t->is_union() && a.elements.size() > 1) {
            error(a.elements[1].location, "a union literal sets one field, as in " +
                                              t->to_string() + "{" +
                                              std::string(t->decl()->fields[0].name) + ": ...}");
        }
        std::vector<bool> seen;
        if (t->is_array()) {
            if (a.elements.size() > t->count()) {
                error(a.location, "too many elements for " + quote(t));
            }
            for (usize i = 0; i < a.elements.size(); ++i) {
                auto& element = a.elements[i];
                if (!element.field.empty()) {
                    error(element.location, "array elements cannot be named");
                }
                element.index = static_cast<u32>(i);
                coerce(element.value, t->element(), "element " + std::to_string(i));
            }
            return t;
        }
        struct_decl* d = t->decl();
        seen.assign(d->fields.size(), false);
        bool named = !a.elements.empty() && !a.elements[0].field.empty();
        for (usize i = 0; i < a.elements.size(); ++i) {
            auto& element = a.elements[i];
            if (element.field.empty() == named) {
                error(element.location, "use either names for every field or for none");
                check_expr(element.value, nullptr);
                continue;
            }
            std::optional<u32> index;
            if (named) {
                for (u32 f = 0; f < d->fields.size(); ++f) {
                    if (d->fields[f].name == element.field) {
                        index = f;
                    }
                }
                if (!index) {
                    error(element.location, "struct '" + std::string(d->name) + "' has no field '" +
                                                std::string(element.field) + "'");
                    check_expr(element.value, nullptr);
                    continue;
                }
            } else if (i < d->fields.size()) {
                index = static_cast<u32>(i);
            } else {
                error(element.location,
                      "too many fields for struct '" + std::string(d->name) + "'");
                check_expr(element.value, nullptr);
                continue;
            }
            if (seen[*index]) {
                error(element.location,
                      "field '" + std::string(d->fields[*index].name) + "' is given twice");
            }
            seen[*index] = true;
            element.index = *index;
            coerce(element.value, d->fields[*index].ty,
                   "field '" + std::string(d->fields[*index].name) + "'");
        }
        return t;
    }

    // -- Statements ---------------------------------------------------------------------------

    struct loop_info {
        bool has_break = false;
    };

    void check_body(function_decl* f) {
        if (f->body == nullptr || f->ty == nullptr || f->ty->is_error()) {
            return;
        }
        current_ = f;
        scopes_.emplace_back();
        for (variable_decl* p : f->params) {
            declare_local(p);
        }
        bool diverges = check_stmt(f->body);
        scopes_.pop_back();
        const type* result = f->ty->return_type();
        if (!diverges && !result->is_void()) {
            if (result->is_never()) {
                error(f->location, "function '" + std::string(f->name) +
                                       "' returns 'never' but can reach the end of its body");
            } else {
                error(f->location, "function '" + std::string(f->name) +
                                       "' can reach the end of its body without returning a value");
            }
        }
        current_ = nullptr;
    }

    /// Checks a statement; returns true if control never continues after it.
    bool check_stmt(stmt* s) {
        switch (s->kind) {
        case stmt_kind::block: {
            scopes_.emplace_back();
            bool diverges = false;
            for (stmt* inner : s->as<block_stmt>().stmts) {
                diverges = check_stmt(inner) || diverges;
            }
            scopes_.pop_back();
            return diverges;
        }
        case stmt_kind::declaration: {
            variable_decl* v = s->as<declaration_stmt>().variable;
            v->ty = resolve_value(v->type_syntax, "a variable");
            if (v->init != nullptr) {
                if (v->ty->is_error()) {
                    check_expr(v->init, nullptr);
                } else {
                    coerce(v->init, v->ty, "the initializer");
                }
            } else if (v->is_const) {
                error(v->location, "constant '" + std::string(v->name) + "' needs an initializer");
            }
            declare_local(v);
            return v->init != nullptr && v->init->ty != nullptr && v->init->ty->is_never();
        }
        case stmt_kind::expression: {
            expr* e = s->as<expression_stmt>().value;
            const type* t = check_expr(e, nullptr);
            bool effect = e->kind == expr_kind::call ||
                          (e->kind == expr_kind::intrinsic &&
                           (e->as<intrinsic_expr>().which == intrinsic_kind::trap ||
                            e->as<intrinsic_expr>().which == intrinsic_kind::va_start ||
                            e->as<intrinsic_expr>().which == intrinsic_kind::va_arg ||
                            e->as<intrinsic_expr>().which == intrinsic_kind::va_end));
            if (!effect && !t->is_error()) {
                error(e->location, "this expression has no effect");
            }
            return t->is_never();
        }
        case stmt_kind::assign:
            return check_assign(s->as<assign_stmt>());
        case stmt_kind::if_: {
            auto& i = s->as<if_stmt>();
            coerce(i.condition, t_.boolean(), "the condition");
            bool then_diverges = check_stmt(i.then_branch);
            bool else_diverges = i.else_branch != nullptr && check_stmt(i.else_branch);
            return then_diverges && else_diverges;
        }
        case stmt_kind::while_: {
            auto& w = s->as<while_stmt>();
            coerce(w.condition, t_.boolean(), "the condition");
            return check_loop(w.body, w.condition);
        }
        case stmt_kind::for_: {
            auto& f = s->as<for_stmt>();
            scopes_.emplace_back();
            if (f.init != nullptr) {
                check_stmt(f.init);
            }
            if (f.condition != nullptr) {
                coerce(f.condition, t_.boolean(), "the condition");
            }
            if (f.step != nullptr) {
                check_stmt(f.step);
            }
            bool diverges = check_loop(f.body, f.condition);
            scopes_.pop_back();
            return diverges;
        }
        case stmt_kind::break_:
        case stmt_kind::continue_:
            if (loops_.empty()) {
                error(s->location,
                      std::string(s->kind == stmt_kind::break_ ? "'break'" : "'continue'") +
                          " is only allowed inside a loop");
            } else if (s->kind == stmt_kind::break_) {
                loops_.back().has_break = true;
            }
            return true;
        case stmt_kind::return_: {
            auto& r = s->as<return_stmt>();
            const type* result = current_->ty->return_type();
            if (result->is_never()) {
                error(r.location, "function '" + std::string(current_->name) +
                                      "' returns 'never' and cannot return");
                if (r.value != nullptr) {
                    check_expr(r.value, nullptr);
                }
            } else if (r.value == nullptr) {
                if (!result->is_void()) {
                    error(r.location, "this function must return a value of type " + quote(result));
                }
            } else if (result->is_void()) {
                error(r.value->location, "a void function cannot return a value");
                check_expr(r.value, nullptr);
            } else {
                coerce(r.value, result, "the returned value");
            }
            return true;
        }
        }
        ALPINE_UNREACHABLE("bad statement kind");
    }

    /// A loop diverges when its condition is missing or 'true' and nothing breaks out of it.
    bool check_loop(stmt* body, const expr* condition) {
        loops_.emplace_back();
        check_stmt(body);
        bool has_break = loops_.back().has_break;
        loops_.pop_back();
        bool forever = condition == nullptr || (condition->kind == expr_kind::bool_literal &&
                                                condition->as<bool_literal_expr>().value);
        return forever && !has_break;
    }

    bool check_assign(assign_stmt& a) {
        const type* target = check_expr(a.target, nullptr);
        if (target->is_error()) {
            check_expr(a.value, nullptr);
            return false;
        }
        place_info p = place_of(a.target);
        if (!p.is_place) {
            error(a.target->location, "cannot assign to this expression");
        } else if (!p.writable) {
            if (a.target->kind == expr_kind::name) {
                error(a.target->location, "cannot assign to constant '" +
                                              std::string(a.target->as<name_expr>().name) + "'");
            } else if (a.target->kind == expr_kind::index &&
                       a.target->as<index_expr>().base->ty->is_slice()) {
                error(a.target->location, "cannot assign to an element of a const slice");
            } else {
                error(a.target->location, "cannot assign through a pointer to const");
            }
        }
        if (!a.compound) {
            coerce(a.value, target, "the assigned value");
            return a.value->ty != nullptr && a.value->ty->is_never();
        }
        std::string op = std::string(spelling(a.op)) + "=";
        if (a.op == binary_op::shl || a.op == binary_op::shr) {
            const type* amount = check_expr(a.value, target->is_integer() ? target : nullptr);
            if (!amount->is_error() && (!lanes(target)->is_integer() || !amount->is_integer())) {
                error(a.location, "'" + op + "' needs integer operands");
            }
            return false;
        }
        bool bitwise = integer_only(a.op);
        const type* lane = lanes(target);
        bool bool_lanes =
            target->is_vector() && lane->is_bool() &&
            (a.op == binary_op::bit_and || a.op == binary_op::bit_or || a.op == binary_op::bit_xor);
        if (!bool_lanes && (bitwise ? !lane->is_integer() : !lane->is_numeric())) {
            error(a.location, "'" + op + "' cannot be used on " + quote(target));
            check_expr(a.value, nullptr);
            return false;
        }
        coerce(a.value, target, "the right side of '" + op + "'");
        return false;
    }

    module& m_;
    type_table& t_;
    diagnostic_engine& diags_;
    bool failed_ = false;
    std::unordered_map<std::string_view, decl*> globals_;
    std::vector<std::unordered_map<std::string_view, variable_decl*>> scopes_;
    std::vector<loop_info> loops_;
    function_decl* current_ = nullptr;
};

} // namespace

bool check(module& m, diagnostic_engine& diags) {
    return checker(m, diags).run();
}

} // namespace alpine::hil
