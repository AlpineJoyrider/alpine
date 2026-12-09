// Exhaustive checks of the optimizer's integer rules at small widths, using the interpreter as
// the reference:
//  - constant folding must agree with the interpreter on every input pair, poison included;
//  - every instcombine (and -O1 and -O2) rewrite of small functions must refine the original: for
//  every
//    input where the original returns a value that is not poison, the optimized function must
//    return the same value.

#include "../framework/test.hpp"

#include "alpine/context.hpp"
#include "alpine/lil/builder.hpp"
#include "alpine/lil/interpreter.hpp"
#include "alpine/lil/printer.hpp"
#include "alpine/opt/fold.hpp"
#include "alpine/opt/pass.hpp"

#include <functional>
#include <string>
#include <vector>

using namespace alpine;
using lil::opcode;

namespace {

struct binary_case {
    opcode op;
    u16 flags;
};

/// Every integer binary operation with every flag combination it accepts.
std::vector<binary_case> binary_cases() {
    using namespace lil::flag;
    std::vector<binary_case> cases;
    for (opcode op : {opcode::add, opcode::sub, opcode::mul, opcode::shl}) {
        for (u16 f : {u16{0}, nsw, nuw, static_cast<u16>(nsw | nuw)}) {
            cases.push_back({op, f});
        }
    }
    for (opcode op : {opcode::udiv, opcode::sdiv, opcode::lshr, opcode::ashr}) {
        for (u16 f : {u16{0}, exact}) {
            cases.push_back({op, f});
        }
    }
    for (opcode op : {opcode::urem, opcode::srem, opcode::and_, opcode::or_, opcode::xor_}) {
        cases.push_back({op, 0});
    }
    return cases;
}

constexpr lil::int_predicate all_predicates[] = {
    lil::int_predicate::eq,  lil::int_predicate::ne,  lil::int_predicate::ult,
    lil::int_predicate::ule, lil::int_predicate::ugt, lil::int_predicate::uge,
    lil::int_predicate::slt, lil::int_predicate::sle, lil::int_predicate::sgt,
    lil::int_predicate::sge,
};

/// Every value of a width, then poison.
std::vector<lil::rt_value> all_inputs(u32 width) {
    std::vector<lil::rt_value> inputs;
    for (u64 v = 0; v < (u64{1} << width); ++v) {
        inputs.push_back(lil::rt_value::of(apint(width, v)));
    }
    inputs.push_back(lil::rt_value::poisoned(width));
    return inputs;
}

std::string describe_value(const std::expected<lil::rt_value, std::string>& r) {
    if (!r) {
        return "error (" + r.error() + ")";
    }
    return r->poison ? "poison" : r->bits.to_string(10, true);
}

/// A function of one integer argument: built by `body` from the argument.
struct recipe {
    std::string label;
    u32 param_width;
    u32 result_width;
    std::function<lil::value*(lil::builder&, lil::value*)> body;
};

void build(lil::module& m, const std::vector<recipe>& recipes) {
    lil::type_table& t = m.types();
    lil::builder b(m);
    for (usize n = 0; n < recipes.size(); ++n) {
        const recipe& r = recipes[n];
        const lil::type* params[] = {t.integer(r.param_width)};
        lil::function* f = m.create_function("f" + std::to_string(n),
                                             t.function(t.integer(r.result_width), params),
                                             lil::linkage::external);
        b.set_insert_point(f->create_block("entry"));
        b.ret(r.body(b, f->arg(0)));
    }
}

/// Builds every recipe twice, optimizes one copy with `pipeline`, and compares the copies on
/// every input. Returns the number of mismatches (each is printed).
int check_refinement(const std::vector<recipe>& recipes, std::string_view pipeline) {
    context ctx;
    lil::module original(ctx, "original");
    lil::module optimized(ctx, "optimized");
    build(original, recipes);
    build(optimized, recipes);
    auto passes = opt::parse_pipeline(pipeline);
    if (!passes) {
        std::printf("    %s\n", passes.error().c_str());
        return 1;
    }
    passes->set_verify_each(true);
    if (auto r = passes->run(optimized); !r) {
        std::printf("    %s\n", r.error().c_str());
        return 1;
    }
    lil::interpreter before(original);
    lil::interpreter after(optimized);
    int failures = 0;
    for (usize n = 0; n < recipes.size() && failures < 10; ++n) {
        std::string name = "f" + std::to_string(n);
        const lil::function& f = *original.find_function(name);
        const lil::function& g = *optimized.find_function(name);
        for (const lil::rt_value& x : all_inputs(recipes[n].param_width)) {
            lil::rt_value args[] = {x};
            auto expected = before.call(f, args);
            if (!expected || expected->poison) {
                continue; // undefined behavior or poison: any result refines it
            }
            auto actual = after.call(g, args);
            if (!actual || actual->poison || !(actual->bits == expected->bits)) {
                std::printf("    %s with x = %s: expected %s, got %s\n%s\n",
                            recipes[n].label.c_str(), describe_value(x).c_str(),
                            describe_value(expected).c_str(), describe_value(actual).c_str(),
                            lil::print(g).c_str());
                ++failures;
                break;
            }
        }
    }
    return failures;
}

std::string describe_constant(const lil::value* v) {
    if (v == nullptr) {
        return "nothing";
    }
    if (v->kind() == lil::value_kind::constant_poison) {
        return "poison";
    }
    if (v->kind() == lil::value_kind::constant_int) {
        return static_cast<const lil::constant_int*>(v)->get().to_string(10, true);
    }
    return "another value";
}

std::string op_label(opcode op, u16 flags) {
    std::string s(lil::opcode_name(op));
    for (const lil::flag_name& f : lil::flag_names) {
        if ((flags & f.bit) != 0) {
            s += "." + std::string(f.text);
        }
    }
    return s;
}

} // namespace

ALPINE_TEST(opt_exhaustive, fold_matches_interpreter_i4) {
    constexpr u32 w = 4;
    context ctx;
    lil::module m(ctx, "fold");
    lil::type_table& t = m.types();
    lil::builder b(m);
    const lil::type* params[] = {t.integer(w), t.integer(w)};

    // Each function: f(x, y) = op x, y. The folder sees the same instruction with constants.
    struct item {
        lil::function* f;
        lil::instruction* inst;
        std::string label;
    };
    std::vector<item> items;
    auto make = [&](const lil::type* result, std::string label, auto emit) {
        lil::function* f = m.create_function("f" + std::to_string(items.size()),
                                             t.function(result, params), lil::linkage::external);
        b.set_insert_point(f->create_block("entry"));
        lil::instruction* i = emit(f->arg(0), f->arg(1));
        b.ret(i);
        items.push_back({f, i, std::move(label)});
    };
    for (const binary_case& c : binary_cases()) {
        make(t.integer(w), op_label(c.op, c.flags),
             [&](lil::value* x, lil::value* y) { return b.binary(c.op, x, y, c.flags); });
    }
    for (lil::int_predicate p : all_predicates) {
        make(t.i1(), "icmp", [&](lil::value* x, lil::value* y) { return b.icmp(p, x, y); });
    }
    make(t.integer(w), "select", [&](lil::value* x, lil::value* y) {
        lil::value* c = b.icmp(lil::int_predicate::ult, x, y);
        return b.select(c, x, y);
    });

    lil::interpreter interp(m);
    std::vector<lil::rt_value> inputs = all_inputs(w);
    int failures = 0;
    for (const item& it : items) {
        if (it.inst->op() == opcode::select) {
            continue; // its condition is an instruction; select is checked by refinement below
        }
        for (const lil::rt_value& x : inputs) {
            for (const lil::rt_value& y : inputs) {
                lil::rt_value args[] = {x, y};
                auto expected = interp.call(*it.f, args);
                auto constant = [&](const lil::rt_value& v) -> lil::value* {
                    return v.poison ? static_cast<lil::value*>(m.get_poison(t.integer(w)))
                                    : m.get_int(t.integer(w), v.bits);
                };
                lil::value* ops[] = {constant(x), constant(y)};
                lil::value* folded = opt::fold(*it.inst, ops, m);
                bool ok = false;
                if (!expected) {
                    ok = folded == nullptr;
                } else if (expected->poison) {
                    ok = folded != nullptr && folded->kind() == lil::value_kind::constant_poison;
                } else {
                    ok = folded != nullptr && folded->kind() == lil::value_kind::constant_int &&
                         static_cast<lil::constant_int*>(folded)->get() == expected->bits;
                }
                if (!ok && failures++ < 10) {
                    std::printf("    %s %s, %s: interpreter %s, folded %s\n", it.label.c_str(),
                                describe_value(x).c_str(), describe_value(y).c_str(),
                                describe_value(expected).c_str(),
                                describe_constant(folded).c_str());
                }
            }
        }
    }
    CHECK_EQ(failures, 0);
}

ALPINE_TEST(opt_exhaustive, binary_rewrites_i4) {
    constexpr u32 w = 4;
    std::vector<recipe> recipes;
    for (const binary_case& c : binary_cases()) {
        std::string label = op_label(c.op, c.flags);
        recipes.push_back({label + " x, x", w, w, [c](lil::builder& b, lil::value* x) {
                               return b.binary(c.op, x, x, c.flags);
                           }});
        for (u64 k = 0; k < (u64{1} << w); ++k) {
            std::string ks = std::to_string(k);
            recipes.push_back({label + " x, " + ks, w, w, [c, k](lil::builder& b, lil::value* x) {
                                   return b.binary(c.op, x, b.int_const(x->ty(), k), c.flags);
                               }});
            recipes.push_back(
                {label + " " + ks + ", x", w, w, [c, k](lil::builder& b, lil::value* x) {
                     return b.binary(c.op, b.int_const(x->ty(), k), x, c.flags);
                 }});
        }
    }
    CHECK_EQ(check_refinement(recipes, "instcombine"), 0);
    CHECK_EQ(check_refinement(recipes, "O1"), 0);
    CHECK_EQ(check_refinement(recipes, "O2"), 0);
}

ALPINE_TEST(opt_exhaustive, binary_rewrites_i8) {
    // Every input, with the constants where rules change behavior: small values, powers of
    // two and their neighbors, and the signed and unsigned extremes.
    constexpr u32 w = 8;
    std::vector<u64> constants;
    for (u64 k = 0; k <= 9; ++k) {
        constants.push_back(k);
    }
    for (u32 bit = 4; bit < w; ++bit) {
        constants.push_back((u64{1} << bit) - 1);
        constants.push_back(u64{1} << bit);
        constants.push_back((u64{1} << bit) + 1);
    }
    for (u64 k : {0x7eU, 0x81U, 0xfeU, 0xffU}) {
        constants.push_back(k);
    }
    std::vector<recipe> recipes;
    for (const binary_case& c : binary_cases()) {
        std::string label = op_label(c.op, c.flags);
        for (u64 k : constants) {
            recipes.push_back(
                {label + " x, " + std::to_string(k), w, w, [c, k](lil::builder& b, lil::value* x) {
                     return b.binary(c.op, x, b.int_const(x->ty(), k), c.flags);
                 }});
        }
    }
    CHECK_EQ(check_refinement(recipes, "instcombine"), 0);
}

ALPINE_TEST(opt_exhaustive, reassociation_i4) {
    constexpr u32 w = 4;
    std::vector<recipe> recipes;
    for (const binary_case& c : binary_cases()) {
        for (const binary_case& d : binary_cases()) {
            for (u64 k1 = 0; k1 < (u64{1} << w); ++k1) {
                for (u64 k2 = 0; k2 < (u64{1} << w); ++k2) {
                    // The same operation twice gets every constant pair; other pairs a sample.
                    bool same = c.op == d.op && c.flags == d.flags;
                    if (!same && (k1 % 5 != 0 || k2 % 5 != 0)) {
                        continue;
                    }
                    recipes.push_back(
                        {"(" + op_label(c.op, c.flags) + " x, " + std::to_string(k1) + ") " +
                             op_label(d.op, d.flags) + " " + std::to_string(k2),
                         w, w, [c, d, k1, k2](lil::builder& b, lil::value* x) {
                             lil::value* inner =
                                 b.binary(c.op, x, b.int_const(x->ty(), k1), c.flags);
                             return b.binary(d.op, inner, b.int_const(x->ty(), k2), d.flags);
                         }});
                }
            }
        }
    }
    CHECK_EQ(check_refinement(recipes, "instcombine"), 0);
}

ALPINE_TEST(opt_exhaustive, compares_casts_and_selects) {
    constexpr u32 w = 4;
    std::vector<recipe> recipes;
    for (lil::int_predicate p : all_predicates) {
        recipes.push_back(
            {"icmp x, x", w, 1, [p](lil::builder& b, lil::value* x) { return b.icmp(p, x, x); }});
        for (u64 k = 0; k < (u64{1} << w); ++k) {
            recipes.push_back({"icmp x, k", w, 1, [p, k](lil::builder& b, lil::value* x) {
                                   return b.icmp(p, x, b.int_const(x->ty(), k));
                               }});
            recipes.push_back({"icmp k, x", w, 1, [p, k](lil::builder& b, lil::value* x) {
                                   return b.icmp(p, b.int_const(x->ty(), k), x);
                               }});
        }
        for (u64 k = 0; k < 2; ++k) {
            recipes.push_back({"icmp i1 x, k", 1, 1, [p, k](lil::builder& b, lil::value* x) {
                                   return b.icmp(p, x, b.int_const(x->ty(), k));
                               }});
        }
    }
    for (opcode outer : {opcode::zext, opcode::sext}) {
        for (opcode inner : {opcode::zext, opcode::sext}) {
            recipes.push_back(
                {"ext ext then trunc", w, w, [outer, inner](lil::builder& b, lil::value* x) {
                     lil::type_table& t = b.types();
                     lil::value* wide = b.cast(inner, x, t.integer(6));
                     lil::value* wider = b.cast(outer, wide, t.integer(8));
                     return b.cast(opcode::trunc, wider, t.integer(4));
                 }});
            recipes.push_back({"ext ext", w, 8, [outer, inner](lil::builder& b, lil::value* x) {
                                   lil::type_table& t = b.types();
                                   return b.cast(outer, b.cast(inner, x, t.integer(6)),
                                                 t.integer(8));
                               }});
        }
    }
    recipes.push_back({"trunc trunc", 8, 2, [](lil::builder& b, lil::value* x) {
                           lil::type_table& t = b.types();
                           return b.cast(opcode::trunc, b.cast(opcode::trunc, x, t.integer(5)),
                                         t.integer(2));
                       }});
    for (u64 a = 0; a < 2; ++a) {
        for (u64 c = 0; c < 2; ++c) {
            recipes.push_back({"select i1 x, a, c", 1, 1, [a, c](lil::builder& b, lil::value* x) {
                                   return b.select(x, b.int_const(x->ty(), a),
                                                   b.int_const(x->ty(), c));
                               }});
        }
    }
    recipes.push_back(
        {"select x, x, x", 1, 1, [](lil::builder& b, lil::value* x) { return b.select(x, x, x); }});
    recipes.push_back({"select on a compare", w, w, [](lil::builder& b, lil::value* x) {
                           lil::value* k = b.int_const(x->ty(), 5);
                           lil::value* c = b.icmp(lil::int_predicate::slt, x, k);
                           return b.select(c, x, k);
                       }});
    CHECK_EQ(check_refinement(recipes, "instcombine"), 0);
    CHECK_EQ(check_refinement(recipes, "O1"), 0);
    CHECK_EQ(check_refinement(recipes, "O2"), 0);
}
