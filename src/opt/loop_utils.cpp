#include "loop_utils.hpp"

#include "edges.hpp"

#include "alpine/lil/builder.hpp"
#include "alpine/opt/passes.hpp"

#include <algorithm>
#include <map>
#include <string>

namespace alpine::opt::detail {

void redirect_edges(lil::basic_block* from, lil::basic_block* old_target,
                    lil::basic_block* new_target) {
    std::vector<edge> edges = edges_of(*from->terminator());
    bool any = false;
    for (edge& e : edges) {
        if (e.block == old_target) {
            e.block = new_target;
            any = true;
        }
    }
    if (any) {
        replace_terminator(from->terminator(), edges);
    }
}

lil::basic_block* split_in_front(lil::basic_block* target,
                                 const std::vector<lil::basic_block*>& preds,
                                 std::string_view name) {
    lil::function& f = *target->parent();
    lil::basic_block* b = f.create_block(name);
    f.blocks().remove(b);
    f.blocks().insert_before(target, b);
    std::vector<lil::value*> args;
    for (lil::block_param* p : target->params()) {
        args.push_back(b->add_param(p->ty(), p->name()));
    }
    lil::builder bld(*f.parent());
    bld.set_insert_point(b);
    bld.set_location(target->location());
    bld.jmp({target, args});
    for (lil::basic_block* p : preds) {
        redirect_edges(p, target, b);
    }
    return b;
}

bool simplify_loops(lil::function& f, const loop_info& loops) {
    predecessor_map preds = lil::predecessors(f);
    bool changed = false;
    for (loop* l : loops.all()) {
        if (l->preheader() == nullptr) {
            std::vector<lil::basic_block*> outside;
            for (lil::basic_block* p : preds[l->header()]) {
                if (!l->contains(p) &&
                    std::find(outside.begin(), outside.end(), p) == outside.end()) {
                    outside.push_back(p);
                }
            }
            if (!outside.empty() && l->header() != f.entry()) {
                split_in_front(l->header(), outside,
                               std::string(l->header()->name()) + ".preheader");
                changed = true;
            }
        }
        for (lil::basic_block* e : l->exits()) {
            std::vector<lil::basic_block*> inside;
            bool shared = false;
            for (lil::basic_block* p : preds[e]) {
                if (l->contains(p)) {
                    if (std::find(inside.begin(), inside.end(), p) == inside.end()) {
                        inside.push_back(p);
                    }
                } else {
                    shared = true;
                }
            }
            if (shared) {
                split_in_front(e, inside, std::string(e->name()) + ".exit");
                changed = true;
            }
        }
        if (changed) {
            return true; // the loop nest is out of date
        }
    }
    return false;
}

bool canonicalize_loops(lil::function& f) {
    bool changed = false;
    for (usize round = 0; round < 10000; ++round) {
        lil::dominator_tree dom(f);
        loop_info loops(f, dom);
        if (!simplify_loops(f, loops)) {
            break;
        }
        changed = true;
    }
    return changed;
}

bool defined_in(const lil::value* v, const loop& l) {
    if (v->kind() == lil::value_kind::instruction) {
        return l.contains(static_cast<const lil::instruction*>(v)->parent());
    }
    if (v->kind() == lil::value_kind::block_param) {
        return l.contains(static_cast<const lil::block_param*>(v)->parent());
    }
    return false;
}

bool form_lcssa(const loop& l, const lil::dominator_tree& dom) {
    lil::function& f = *l.header()->parent();
    predecessor_map preds = lil::predecessors(f);
    // Every value of the loop used outside it, with the exit that dominates each use.
    struct outside_use {
        lil::use* u;
        lil::basic_block* exit;
    };
    std::vector<std::pair<lil::value*, std::vector<outside_use>>> values;
    auto collect = [&](lil::value* v, lil::basic_block* def) {
        std::vector<outside_use> uses;
        for (lil::use* u = v->first_use(); u != nullptr; u = u->next_use()) {
            lil::basic_block* user = u->user()->parent();
            if (l.contains(user)) {
                continue;
            }
            lil::basic_block* exit = nullptr;
            for (lil::basic_block* e : l.exits()) {
                if (dom.dominates(e, user)) {
                    exit = e;
                }
            }
            if (exit == nullptr) {
                return false;
            }
            for (lil::basic_block* p : preds[exit]) {
                if (!dom.dominates(def, p)) {
                    return false;
                }
            }
            uses.push_back({u, exit});
        }
        if (!uses.empty()) {
            values.emplace_back(v, std::move(uses));
        }
        return true;
    };
    for (lil::basic_block* b : l.blocks()) {
        for (lil::block_param* p : b->params()) {
            if (!collect(p, b)) {
                return false;
            }
        }
        for (lil::instruction& i : b->instructions()) {
            if (!collect(&i, b)) {
                return false;
            }
        }
    }
    for (auto& [v, uses] : values) {
        std::map<lil::basic_block*, lil::block_param*> params;
        for (const outside_use& ou : uses) {
            lil::block_param*& p = params[ou.exit];
            if (p == nullptr) {
                p = ou.exit->add_param(v->ty(), v->name());
                for (lil::basic_block* pred : preds[ou.exit]) {
                    std::vector<edge> edges = edges_of(*pred->terminator());
                    for (edge& e : edges) {
                        if (e.block == ou.exit) {
                            e.args.push_back(v);
                        }
                    }
                    replace_terminator(pred->terminator(), edges);
                }
            }
        }
        for (const outside_use& ou : uses) {
            ou.u->set(params[ou.exit]);
        }
    }
    return true;
}

loop_copy clone_loop(const loop& l, std::string_view suffix) {
    lil::function& f = *l.header()->parent();
    lil::module& m = *f.parent();
    loop_copy copy;
    for (lil::basic_block* b : l.blocks()) {
        lil::basic_block* c = f.create_block(std::string(b->name()) + std::string(suffix));
        copy.blocks[b] = c;
        for (lil::block_param* p : b->params()) {
            copy.values[p] = c->add_param(p->ty(), p->name());
        }
    }
    auto map_value = [&](lil::value* v) {
        auto it = copy.values.find(v);
        return it == copy.values.end() ? v : it->second;
    };
    auto map_block = [&](lil::basic_block* b) {
        auto it = copy.blocks.find(b);
        return it == copy.blocks.end() ? b : it->second;
    };
    lil::builder bld(m);
    // Reverse post-order: definitions are copied before their uses.
    for (lil::basic_block* b : l.blocks()) {
        bld.set_insert_point(copy.blocks[b]);
        for (lil::instruction& i : b->instructions()) {
            copy.values[&i] = bld.clone(i, map_value, map_block);
        }
    }
    return copy;
}

void delete_block(lil::basic_block* b) {
    for (lil::instruction& i : b->instructions()) {
        for (usize n = 0; n < i.operand_count(); ++n) {
            i.set_operand(n, nullptr);
        }
    }
    while (lil::instruction* i = b->instructions().back()) {
        i->erase_from_parent();
    }
    b->parent()->blocks().remove(b);
}

} // namespace alpine::opt::detail

namespace alpine::opt {

namespace {

class loop_simplify final : public function_pass {
public:
    [[nodiscard]] std::string_view name() const override { return "loop-simplify"; }

    preserved_analyses run(lil::function& f, analysis_manager&) override {
        return detail::canonicalize_loops(f) ? preserved_analyses::none()
                                             : preserved_analyses::all();
    }
};

} // namespace

std::unique_ptr<function_pass> create_loop_simplify() {
    return std::make_unique<loop_simplify>();
}

} // namespace alpine::opt
