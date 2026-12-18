// Floating-point operations no instruction does, turned into calls to the float runtime
// (float_runtime.lil), and the runtime itself, compiled when an executable needs it.

#include "alpine/codegen/codegen.hpp"
#include "alpine/context.hpp"
#include "alpine/lil/builder.hpp"
#include "alpine/lil/parser.hpp"
#include "alpine/lil/verifier.hpp"

#include <array>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace alpine::codegen {

extern const std::string_view float_runtime_text;

namespace {

/// The runtime functions the code generator calls.
constexpr std::string_view fmod_name = "alpine_rt_fmod";

bool is_runtime_function(std::string_view name) {
    return name == fmod_name || name.starts_with("alpine_rt_f128_");
}

bool is_f128(const lil::type* t) {
    const lil::type* lane = t->is_vector() ? t->element() : t;
    return lane->is_float() && lane->float_kind() == float_format::f128;
}

/// Whether i computes with f128 (as opposed to moving f128 values around).
bool computes_f128(const lil::instruction& i) {
    switch (lil::category(i.op())) {
    case lil::opcode_category::float_binary:
    case lil::opcode_category::float_unary:
        return is_f128(i.ty());
    case lil::opcode_category::float_compare:
        return is_f128(i.operand(0)->ty());
    case lil::opcode_category::cast:
        return i.op() != lil::opcode::bitcast && (is_f128(i.ty()) || is_f128(i.operand(0)->ty()));
    default:
        return false;
    }
}

/// The fraction and exponent bits of a binary format, as the f128 runtime takes them.
std::pair<i64, i64> format_fields(const lil::type* t) {
    switch (t->float_kind()) {
    case float_format::f16:
        return {10, 5};
    case float_format::bf16:
        return {7, 8};
    case float_format::f32:
        return {23, 8};
    case float_format::f64:
        return {52, 11};
    case float_format::f128:
        return {112, 15};
    }
    return {0, 0};
}

/// Which results of alpine_rt_f128_cmp (0 equal, 1 less, 2 greater, 3 unordered) make the
/// predicate true, one bit each.
u32 predicate_mask(lil::float_predicate p) {
    using fp = lil::float_predicate;
    switch (p) {
    case fp::oeq:
        return 0b0001;
    case fp::olt:
        return 0b0010;
    case fp::ogt:
        return 0b0100;
    case fp::ole:
        return 0b0011;
    case fp::oge:
        return 0b0101;
    case fp::one:
        return 0b0110;
    case fp::ord:
        return 0b0111;
    case fp::ueq:
        return 0b1001;
    case fp::ult:
        return 0b1010;
    case fp::ugt:
        return 0b1100;
    case fp::ule:
        return 0b1011;
    case fp::uge:
        return 0b1101;
    case fp::une:
        return 0b1110;
    case fp::uno:
        return 0b1000;
    }
    return 0;
}

/// Rewrites f128 arithmetic, compares and conversions into calls to the f128 runtime, which
/// works on the bits as i128. Values stay f128 in between, so that memory, calls and the C
/// calling convention see f128. Returns false (leaving i) for integers wider than 128 bits.
class f128_lowering {
public:
    explicit f128_lowering(lil::module& m) : m_(m), t_(m.types()), b_(m) {}

    bool lower(lil::instruction& i) {
        b_.set_insert_point(&i);
        b_.set_location(i.location());
        lil::value* r = rewrite(i);
        if (r == nullptr) {
            return false;
        }
        i.replace_all_uses_with(r);
        i.erase_from_parent();
        return true;
    }

private:
    const lil::type* f128() { return t_.floating(float_format::f128); }
    const lil::type* i128() { return t_.integer(128); }

    lil::function* runtime(std::string_view name, const lil::type* result,
                           std::initializer_list<const lil::type*> params) {
        std::string full = "alpine_rt_f128_" + std::string(name);
        if (lil::function* f = m_.find_function(full)) {
            return f;
        }
        std::vector<const lil::type*> list(params);
        return m_.create_function(full, t_.function(result, list), lil::linkage::external);
    }

    lil::value* bits(lil::value* v) { return b_.cast(lil::opcode::bitcast, v, i128()); }
    lil::value* value(lil::value* v) { return b_.cast(lil::opcode::bitcast, v, f128()); }
    lil::value* i64_const(i64 v) { return m_.get_int(t_.i64(), static_cast<u64>(v)); }

    lil::value* call(lil::function* f, std::initializer_list<lil::value*> args) {
        std::vector<lil::value*> list(args);
        return b_.call(f, list);
    }

    lil::value* rewrite(lil::instruction& i) {
        const lil::type* to = i.ty();
        switch (i.op()) {
        case lil::opcode::fadd:
        case lil::opcode::fsub:
        case lil::opcode::fmul:
        case lil::opcode::fdiv:
        case lil::opcode::frem: {
            std::string_view name = i.op() == lil::opcode::fadd   ? "add"
                                    : i.op() == lil::opcode::fsub ? "sub"
                                    : i.op() == lil::opcode::fmul ? "mul"
                                    : i.op() == lil::opcode::fdiv ? "div"
                                                                  : "rem";
            lil::function* f = runtime(name, i128(), {i128(), i128()});
            return value(call(f, {bits(i.operand(0)), bits(i.operand(1))}));
        }
        case lil::opcode::fneg: {
            // Only the sign bit changes, even for a NaN.
            lil::value* sign = m_.get_int(i128(), apint(128, 1).shl(127));
            return value(b_.binary(lil::opcode::xor_, bits(i.operand(0)), sign));
        }
        case lil::opcode::fcmp: {
            lil::function* f = runtime("cmp", t_.i32(), {i128(), i128()});
            lil::value* order = call(f, {bits(i.operand(0)), bits(i.operand(1))});
            lil::value* mask = m_.get_int(t_.i32(), predicate_mask(i.float_pred()));
            lil::value* shifted = b_.binary(lil::opcode::lshr, mask, order);
            return b_.cast(lil::opcode::trunc, shifted, t_.i1());
        }
        case lil::opcode::fpext: {
            const lil::type* from = i.operand(0)->ty();
            auto [fraction, exponent] = format_fields(from);
            lil::value* raw =
                b_.cast(lil::opcode::bitcast, i.operand(0), t_.integer(from->scalar_bits()));
            lil::value* wide = b_.cast(lil::opcode::zext, raw, i128());
            lil::function* f = runtime("extend", i128(), {i128(), t_.i64(), t_.i64()});
            return value(call(f, {wide, i64_const(fraction), i64_const(exponent)}));
        }
        case lil::opcode::fptrunc: {
            auto [fraction, exponent] = format_fields(to);
            lil::function* f = runtime("truncate", i128(), {i128(), t_.i64(), t_.i64()});
            lil::value* r = call(f, {bits(i.operand(0)), i64_const(fraction), i64_const(exponent)});
            lil::value* narrow = b_.cast(lil::opcode::trunc, r, t_.integer(to->scalar_bits()));
            return b_.cast(lil::opcode::bitcast, narrow, to);
        }
        case lil::opcode::sitofp:
        case lil::opcode::uitofp: {
            const lil::type* from = i.operand(0)->ty();
            if (from->integer_width() > 128) {
                return nullptr;
            }
            bool is_signed = i.op() == lil::opcode::sitofp;
            lil::value* x = i.operand(0);
            if (from->integer_width() < 128) {
                x = b_.cast(is_signed ? lil::opcode::sext : lil::opcode::zext, x, i128());
            }
            lil::function* f = runtime("from_int", i128(), {i128(), t_.i1()});
            return value(call(f, {x, m_.get_bool(is_signed)}));
        }
        case lil::opcode::fptosi:
        case lil::opcode::fptoui: {
            if (to->integer_width() > 128) {
                return nullptr;
            }
            bool is_signed = i.op() == lil::opcode::fptosi;
            lil::function* f = runtime("to_int", i128(), {i128(), t_.i1()});
            lil::value* r = call(f, {bits(i.operand(0)), m_.get_bool(is_signed)});
            return to->integer_width() < 128 ? b_.cast(lil::opcode::trunc, r, to) : r;
        }
        default:
            return nullptr;
        }
    }

    lil::module& m_;
    lil::type_table& t_;
    lil::builder b_;
};

/// frem of f16, bf16, f32 and f64 lane by lane through alpine_rt_fmod in f64: the remainder
/// is exact, so computing it in f64 and narrowing loses nothing.
usize lower_remainders(lil::module& m, const std::vector<lil::instruction*>& rems) {
    lil::type_table& t = m.types();
    const lil::type* f64 = t.floating(float_format::f64);
    lil::function* fmod = m.find_function(fmod_name);
    if (fmod == nullptr) {
        const lil::type* params[] = {f64, f64};
        fmod = m.create_function(fmod_name, t.function(f64, params), lil::linkage::external);
    }
    lil::builder b(m);
    auto scalar = [&](lil::value* x, lil::value* y, const lil::type* ty) -> lil::value* {
        bool wide = ty->float_kind() == float_format::f64;
        if (!wide) {
            x = b.cast(lil::opcode::fpext, x, f64);
            y = b.cast(lil::opcode::fpext, y, f64);
        }
        std::array<lil::value*, 2> args{x, y};
        lil::value* r = b.call(fmod, args);
        return wide ? r : b.cast(lil::opcode::fptrunc, r, ty);
    };
    for (lil::instruction* i : rems) {
        const lil::type* ty = i->ty();
        const lil::type* lane = ty->is_vector() ? ty->element() : ty;
        b.set_insert_point(i);
        b.set_location(i->location());
        lil::value* result = nullptr;
        if (ty->is_vector()) {
            result = m.get_poison(ty);
            for (u64 n = 0; n < ty->count(); ++n) {
                lil::value* index = m.get_int(t.i32(), n);
                lil::value* x = b.extract_element(i->operand(0), index);
                lil::value* y = b.extract_element(i->operand(1), index);
                result = b.insert_element(result, scalar(x, y, lane), index);
            }
        } else {
            result = scalar(i->operand(0), i->operand(1), ty);
        }
        i->replace_all_uses_with(result);
        i->erase_from_parent();
    }
    return rems.size();
}

} // namespace

usize lower_float_operations(lil::module& m) {
    auto collect = [&](auto&& wanted) {
        std::vector<lil::instruction*> found;
        for (const auto& f : m.functions()) {
            for (lil::basic_block& block : f->blocks()) {
                for (lil::instruction& i : block.instructions()) {
                    if (wanted(i)) {
                        found.push_back(&i);
                    }
                }
            }
        }
        return found;
    };
    // f128 lanes are computed one at a time.
    usize count = 0;
    for (lil::instruction* i : collect([](const lil::instruction& i) {
             return computes_f128(i) && (i.ty()->is_vector() || i.operand(0)->ty()->is_vector());
         })) {
        scalarize_lanes(m, *i);
        ++count;
    }
    count += lower_remainders(m, collect([](const lil::instruction& i) {
                                  return i.op() == lil::opcode::frem && !is_f128(i.ty());
                              }));
    f128_lowering f128(m);
    for (lil::instruction* i : collect(computes_f128)) {
        count += f128.lower(*i) ? 1 : 0;
    }
    return count;
}

bool needs_float_runtime(std::span<const obj::object_file> objects) {
    for (const obj::object_file& o : objects) {
        for (const obj::symbol& s : o.symbols) {
            if (!s.defined() && is_runtime_function(s.name)) {
                return true;
            }
        }
    }
    return false;
}

std::expected<obj::object_file, std::string>
float_runtime(std::span<const obj::object_file> objects) {
    context ctx;
    source_manager sources;
    diagnostic_engine diags(&sources);
    u32 file = sources.add_buffer("alpine-rt-float.lil", std::string(float_runtime_text));
    std::unique_ptr<lil::module> m = lil::parse(ctx, sources, file, diags);
    if (m == nullptr || !lil::verify(*m, diags)) {
        return std::unexpected("the float runtime does not compile:\n" + diags.render());
    }
    m->set_name("alpine-rt-float");
    if (!objects.empty()) {
        triple target = m->target();
        target.arch = objects.front().arch;
        m->set_target(target);
    }
    options opts;
    opts.opt = opt_level::o1;
    return compile(*m, opts);
}

} // namespace alpine::codegen
