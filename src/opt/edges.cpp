#include "edges.hpp"

#include "alpine/lil/builder.hpp"

namespace alpine::opt::detail {

std::vector<edge> edges_of(const lil::instruction& term) {
    std::vector<edge> edges;
    for (usize t = 0; t < term.target_count(); ++t) {
        edge e{term.target(t), {}};
        for (const lil::use& u : term.target_args(t)) {
            e.args.push_back(u.get());
        }
        edges.push_back(std::move(e));
    }
    return edges;
}

lil::instruction* replace_terminator(lil::instruction* term, const std::vector<edge>& edges) {
    lil::builder b(*term->parent()->parent()->parent());
    b.set_location(term->location());
    b.set_insert_point(term);
    auto jump = [](const edge& e) { return lil::jump_to{e.block, e.args}; };
    lil::instruction* next = nullptr;
    if (edges.size() == 1) {
        next = b.jmp(jump(edges[0]));
    } else if (term->op() == lil::opcode::br) {
        next = b.br(term->operand(0), jump(edges[0]), jump(edges[1]));
    } else {
        std::vector<lil::switch_case> cases;
        for (usize c = 0; c < term->case_count(); ++c) {
            cases.push_back({term->case_value(c)->get(), jump(edges[c + 1])});
        }
        next = b.switch_(term->operand(0), jump(edges[0]), cases);
    }
    next->set_location(term->location());
    term->erase_from_parent();
    return next;
}

} // namespace alpine::opt::detail
