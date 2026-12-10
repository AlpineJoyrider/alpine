#include "call_graph.hpp"

#include "alpine/lil/builder.hpp"

#include <unordered_map>

namespace alpine::opt::detail {

lil::function*
clone_function(lil::module& m, const lil::function& f, const std::string& name,
               const std::vector<std::pair<const lil::argument*, lil::value*>>& substitutions) {
    std::string unique = name;
    for (usize s = 1; m.find_global(unique) != nullptr; ++s) {
        unique = name + "." + std::to_string(s);
    }
    lil::function* g = m.create_function(m.intern(unique), f.signature(), lil::linkage::internal);
    g->set_noinline(f.is_noinline());
    g->set_location(f.location());
    std::unordered_map<const lil::value*, lil::value*> values;
    for (lil::argument* a : f.args()) {
        values.emplace(a, g->arg(a->index()));
        g->arg(a->index())->set_name(a->name());
    }
    for (const auto& [a, v] : substitutions) {
        values[a] = v;
    }
    std::unordered_map<const lil::basic_block*, lil::basic_block*> blocks;
    for (const lil::basic_block& b : f.blocks()) {
        lil::basic_block* copy = g->create_block(b.name());
        copy->set_location(b.location());
        for (lil::block_param* p : b.params()) {
            values.emplace(p, copy->add_param(p->ty(), p->name()));
        }
        blocks.emplace(&b, copy);
    }
    lil::builder bld(m);
    std::vector<lil::instruction*> made;
    for (const lil::basic_block& b : f.blocks()) {
        bld.set_insert_point(blocks.at(&b));
        for (const lil::instruction& i : b.instructions()) {
            lil::instruction* c = bld.clone(
                i, [](lil::value* v) { return v; },
                [&](lil::basic_block* t) { return blocks.at(t); });
            c->set_name(i.name());
            values.emplace(&i, c);
            made.push_back(c);
        }
    }
    // Operands, now that every value has its copy.
    for (lil::instruction* c : made) {
        for (usize o = 0; o < c->operand_count(); ++o) {
            lil::value* v = c->operand(o);
            if (v == nullptr) {
                continue;
            }
            if (auto it = values.find(v); it != values.end()) {
                c->set_operand(o, it->second);
            }
        }
    }
    return g;
}

} // namespace alpine::opt::detail
