// Tail recursion elimination: a function that calls itself and returns the call's result
// right away (`%r = call @f(args)` then `ret %r`, or a void call then `ret`) jumps back to its
// start with the new arguments instead. The body moves to a loop header whose parameters
// replace the function's arguments; the entry block keeps the allocas and jumps there.
//
// Functions with allocas are left alone: a callee could be passed the address of its
// caller's slot, and after the transformation both would be the same slot.

#include "alpine/lil/builder.hpp"
#include "alpine/opt/passes.hpp"

#include <vector>

namespace alpine::opt {

namespace {

class tailcallelim final : public function_pass {
public:
    [[nodiscard]] std::string_view name() const override { return "tailcallelim"; }

    preserved_analyses run(lil::function& f, analysis_manager&) override {
        if (f.signature()->is_variadic()) {
            return preserved_analyses::all();
        }
        std::vector<lil::instruction*> tail_calls;
        for (lil::basic_block& b : f.blocks()) {
            for (lil::instruction& i : b.instructions()) {
                if (i.op() == lil::opcode::alloca) {
                    return preserved_analyses::all();
                }
                if (is_tail_recursion(f, i)) {
                    tail_calls.push_back(&i);
                }
            }
        }
        if (tail_calls.empty()) {
            return preserved_analyses::all();
        }
        lil::module& m = *f.parent();
        lil::basic_block* entry = f.entry();
        lil::basic_block* head = f.create_block("tailrecurse");
        f.blocks().remove(head);
        f.blocks().insert_after(entry, head);
        head->set_location(entry->location());
        std::vector<lil::value*> args;
        for (lil::argument* a : f.args()) {
            lil::block_param* p = head->add_param(a->ty(), a->name());
            a->replace_all_uses_with(p);
            args.push_back(a);
        }
        entry->move_tail_to(entry->instructions().front(), *head);
        lil::builder b(m);
        b.set_insert_point(entry);
        b.set_location(entry->location());
        b.jmp({head, args});

        for (lil::instruction* call : tail_calls) {
            lil::instruction* ret = call->next_node();
            std::vector<lil::value*> next;
            for (usize a = 0; a < call->call_arg_count(); ++a) {
                next.push_back(call->call_arg(a));
            }
            b.set_insert_point(ret);
            b.set_location(call->location());
            b.jmp({head, next});
            ret->erase_from_parent();
            call->erase_from_parent();
        }
        return preserved_analyses::none();
    }

private:
    static bool is_tail_recursion(const lil::function& f, const lil::instruction& i) {
        if (i.op() != lil::opcode::call || i.callee() != &f || i.aux_type() != f.signature()) {
            return false;
        }
        const lil::instruction* next = i.next_node();
        if (next == nullptr || next->op() != lil::opcode::ret) {
            return false;
        }
        if (f.return_type()->is_void()) {
            return true;
        }
        return next->operand_count() == 1 && next->operand(0) == &i && i.use_count() == 1;
    }
};

} // namespace

std::unique_ptr<function_pass> create_tailcallelim() {
    return std::make_unique<tailcallelim>();
}

} // namespace alpine::opt
