// Loop-invariant code motion: moves instructions whose operands the loop does not change to
// the loop's preheader, so they run once instead of on every iteration.
//
// - Pure instructions that cannot trap move unconditionally: running them when the loop
//   would not have is harmless.
// - A load moves when nothing in the loop may write its bytes (by alias analysis: stores that
//   may overlap, calls that may access them), and it is safe to run in the preheader: either
//   its address is inside a global or alloca at a constant offset, or it is in the loop
//   header before anything that may trap or not return, so it runs whenever the preheader
//   does.
//
// Loops are handled innermost first, so an instruction can move out of several loops.

#include "loop_utils.hpp"
#include "memory.hpp"

#include "alpine/opt/passes.hpp"

namespace alpine::opt {

namespace {

bool pure(const lil::instruction& i) {
    switch (lil::category(i.op())) {
    case lil::opcode_category::int_binary:
    case lil::opcode_category::float_binary:
    case lil::opcode_category::float_unary:
    case lil::opcode_category::int_compare:
    case lil::opcode_category::float_compare:
    case lil::opcode_category::cast:
    case lil::opcode_category::select:
        return !has_side_effects(i);
    default:
        return i.op() == lil::opcode::ptradd;
    }
}

/// Whether a load can run anywhere: it reads inside an object that always exists.
bool dereferenceable(const lil::instruction& load) {
    const lil::data_layout& layout = load.parent()->parent()->parent()->layout();
    decomposed_pointer d = alias_analysis::decompose(load.operand(0));
    if (!d.offset_known || d.offset < 0) {
        return false;
    }
    const lil::type* object = nullptr;
    if (d.base->kind() == lil::value_kind::global_variable) {
        object = static_cast<const lil::global_variable*>(d.base)->value_type();
    } else if (d.base->kind() == lil::value_kind::instruction &&
               static_cast<const lil::instruction*>(d.base)->op() == lil::opcode::alloca) {
        object = static_cast<const lil::instruction*>(d.base)->aux_type();
    }
    return object != nullptr && object->is_sized() &&
           static_cast<u64>(d.offset) + layout.store_size(load.ty()) <= layout.alloc_size(object);
}

class licm final : public function_pass {
public:
    [[nodiscard]] std::string_view name() const override { return "licm"; }

    preserved_analyses run(lil::function& f, analysis_manager&) override {
        bool cfg_changed = detail::canonicalize_loops(f);
        lil::dominator_tree dom(f);
        loop_info loops(f, dom);
        alias_analysis aa(f);
        bool moved = false;
        for (loop* l : loops.innermost_first()) {
            lil::basic_block* pre = l->preheader();
            if (pre == nullptr) {
                continue;
            }
            std::vector<const lil::instruction*> writers;
            for (lil::basic_block* b : l->blocks()) {
                for (const lil::instruction& i : b->instructions()) {
                    if (i.op() == lil::opcode::store || i.op() == lil::opcode::call) {
                        writers.push_back(&i);
                    }
                }
            }
            for (lil::basic_block* b : l->blocks()) {
                bool in_header_prefix = b == l->header();
                for (lil::instruction* i = b->instructions().front(); i != nullptr;) {
                    lil::instruction* next = i->next_node();
                    if (hoistable(*i, *l, writers, aa, in_header_prefix)) {
                        i->move_before(pre->terminator());
                        moved = true;
                    } else if (i->op() == lil::opcode::call ||
                               (i->op() != lil::opcode::store && has_side_effects(*i))) {
                        in_header_prefix = false;
                    }
                    i = next;
                }
            }
        }
        if (cfg_changed) {
            return preserved_analyses::none();
        }
        return moved ? preserved_analyses::none().preserve_cfg() : preserved_analyses::all();
    }

private:
    static bool hoistable(const lil::instruction& i, const loop& l,
                          const std::vector<const lil::instruction*>& writers,
                          const alias_analysis& aa, bool in_header_prefix) {
        for (const lil::use& u : i.operands()) {
            if (detail::defined_in(u.get(), l)) {
                return false;
            }
        }
        if (pure(i)) {
            return true;
        }
        if (i.op() != lil::opcode::load || i.has_flag(lil::flag::volatile_)) {
            return false;
        }
        if (!in_header_prefix && !dereferenceable(i)) {
            return false;
        }
        memory_location loc = alias_analysis::location_of(i);
        for (const lil::instruction* w : writers) {
            if (detail::may_write(*w, loc, aa)) {
                return false;
            }
        }
        return true;
    }
};

} // namespace

std::unique_ptr<function_pass> create_licm() {
    return std::make_unique<licm>();
}

} // namespace alpine::opt
