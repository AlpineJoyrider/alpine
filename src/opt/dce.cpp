#include "alpine/opt/passes.hpp"

#include <unordered_set>
#include <vector>

namespace alpine::opt {

namespace {

class dce final : public function_pass {
public:
    [[nodiscard]] std::string_view name() const override { return "dce"; }

    preserved_analyses run(lil::function& f, analysis_manager&) override {
        std::vector<lil::instruction*> worklist;
        for (lil::basic_block& b : f.blocks()) {
            for (lil::instruction& i : b.instructions()) {
                worklist.push_back(&i);
            }
        }
        std::unordered_set<lil::instruction*> erased;
        bool changed = false;
        while (!worklist.empty()) {
            lil::instruction* i = worklist.back();
            worklist.pop_back();
            if (erased.contains(i) || i->has_uses() || has_side_effects(*i)) {
                continue;
            }
            // Its operands may become dead too.
            for (usize n = 0; n < i->operand_count(); ++n) {
                lil::value* v = i->operand(n);
                if (v != nullptr && v->kind() == lil::value_kind::instruction) {
                    worklist.push_back(static_cast<lil::instruction*>(v));
                }
            }
            i->erase_from_parent();
            erased.insert(i);
            changed = true;
        }
        return changed ? preserved_analyses::none().preserve_cfg() : preserved_analyses::all();
    }
};

} // namespace

std::unique_ptr<function_pass> create_dce() {
    return std::make_unique<dce>();
}

} // namespace alpine::opt
