// Floating-point operations no instruction does, turned into calls to the float runtime
// (float_runtime.lil), and the runtime itself, compiled when an executable needs it.

#include "alpine/codegen/codegen.hpp"
#include "alpine/context.hpp"
#include "alpine/lil/builder.hpp"
#include "alpine/lil/parser.hpp"
#include "alpine/lil/verifier.hpp"

#include <string_view>
#include <vector>

namespace alpine::codegen {

extern const std::string_view float_runtime_text;

namespace {

/// The runtime functions the code generator calls.
constexpr std::string_view fmod_name = "alpine_rt_fmod";

bool is_runtime_function(std::string_view name) {
    return name == fmod_name;
}

} // namespace

usize lower_float_operations(lil::module& m) {
    std::vector<lil::instruction*> rems;
    for (const auto& f : m.functions()) {
        for (lil::basic_block& block : f->blocks()) {
            for (lil::instruction& i : block.instructions()) {
                if (i.op() == lil::opcode::frem) {
                    rems.push_back(&i);
                }
            }
        }
    }
    if (rems.empty()) {
        return 0;
    }
    lil::type_table& t = m.types();
    const lil::type* f64 = t.floating(float_format::f64);
    lil::function* fmod = m.find_function(fmod_name);
    if (fmod == nullptr) {
        const lil::type* params[] = {f64, f64};
        fmod = m.create_function(fmod_name, t.function(f64, params), lil::linkage::external);
    }
    lil::builder b(m);
    // The remainder is exact, so computing it in f64 and narrowing loses nothing.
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
    usize count = 0;
    for (lil::instruction* i : rems) {
        const lil::type* ty = i->ty();
        const lil::type* lane = ty->is_vector() ? ty->element() : ty;
        if (lane->float_kind() == float_format::f128) {
            continue; // the backend reports it
        }
        b.set_insert_point(i);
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
        ++count;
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
