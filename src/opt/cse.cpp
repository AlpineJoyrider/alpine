// Common subexpression elimination over the dominator tree: an instruction that computes the
// same pure operation on the same operands as one that dominates it reuses that result.

#include "alpine/opt/passes.hpp"

#include <map>
#include <tuple>
#include <unordered_map>
#include <vector>

namespace alpine::opt {

namespace {

/// Everything that determines a pure instruction's result.
using expression_key =
    std::tuple<lil::opcode, const lil::type*, u16, u8, const lil::type*, std::vector<lil::value*>>;

/// Pure operations whose result depends only on their operands. Divisions qualify: a
/// dominating identical division has already run, so it did not trap.
bool candidate(const lil::instruction& i) {
    switch (lil::category(i.op())) {
    case lil::opcode_category::int_binary:
    case lil::opcode_category::float_binary:
    case lil::opcode_category::float_unary:
    case lil::opcode_category::int_compare:
    case lil::opcode_category::float_compare:
    case lil::opcode_category::cast:
    case lil::opcode_category::select:
        return true;
    default:
        return i.op() == lil::opcode::ptradd;
    }
}

bool commutative(lil::opcode op) {
    switch (op) {
    case lil::opcode::add:
    case lil::opcode::mul:
    case lil::opcode::and_:
    case lil::opcode::or_:
    case lil::opcode::xor_:
    case lil::opcode::fadd:
    case lil::opcode::fmul:
        return true;
    default:
        return false;
    }
}

expression_key key_of(const lil::instruction& i) {
    std::vector<lil::value*> ops;
    for (usize n = 0; n < i.operand_count(); ++n) {
        ops.push_back(i.operand(n));
    }
    if (commutative(i.op()) && ops.size() == 2 && std::less<>{}(ops[1], ops[0])) {
        std::swap(ops[0], ops[1]);
    }
    u8 predicate = i.op() == lil::opcode::icmp   ? static_cast<u8>(i.int_pred())
                   : i.op() == lil::opcode::fcmp ? static_cast<u8>(i.float_pred())
                                                 : 0;
    return {i.op(), i.ty(), i.flags(), predicate, i.aux_type(), std::move(ops)};
}

class cse final : public function_pass {
public:
    [[nodiscard]] std::string_view name() const override { return "cse"; }

    preserved_analyses run(lil::function& f, analysis_manager& am) override {
        const lil::dominator_tree& dom = am.get<dominators>(f);
        std::unordered_map<lil::basic_block*, std::vector<lil::basic_block*>> children;
        for (lil::basic_block* b : dom.reverse_post_order()) {
            if (lil::basic_block* parent = dom.idom(b)) {
                children[parent].push_back(b);
            }
        }
        // Scoped table: entries added in a block are removed when its subtree is done.
        std::map<expression_key, lil::instruction*> available;
        struct frame {
            lil::basic_block* block;
            bool leaving;
            std::vector<expression_key> added;
        };
        std::vector<frame> stack{{f.entry(), false, {}}};
        std::vector<lil::instruction*> dead;
        while (!stack.empty()) {
            frame& top = stack.back();
            if (top.leaving) {
                for (const expression_key& k : top.added) {
                    available.erase(k);
                }
                stack.pop_back();
                continue;
            }
            top.leaving = true;
            lil::basic_block* b = top.block;
            std::vector<expression_key> added;
            for (lil::instruction& i : b->instructions()) {
                if (!candidate(i)) {
                    continue;
                }
                expression_key k = key_of(i);
                auto [it, inserted] = available.emplace(k, &i);
                if (inserted) {
                    added.push_back(std::move(k));
                } else {
                    i.replace_all_uses_with(it->second);
                    dead.push_back(&i);
                }
            }
            stack.back().added = std::move(added);
            for (lil::basic_block* child : children[b]) {
                stack.push_back({child, false, {}});
            }
        }
        for (lil::instruction* i : dead) {
            i->erase_from_parent();
        }
        return dead.empty() ? preserved_analyses::all() : preserved_analyses::none().preserve_cfg();
    }
};

} // namespace

std::unique_ptr<function_pass> create_cse() {
    return std::make_unique<cse>();
}

} // namespace alpine::opt
