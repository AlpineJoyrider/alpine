#include "alpine/lil/verifier.hpp"

#include "alpine/lil/dominators.hpp"

#include <algorithm>
#include <unordered_map>
#include <unordered_set>

namespace alpine::lil {

namespace {

bool is_power_of_two(u64 v) {
    return v != 0 && (v & (v - 1)) == 0;
}

/// The element type of a vector, or the type itself.
const type* scalar_of(const type* t) {
    return t->is_vector() ? t->element() : t;
}

/// True when a and b are both scalars or both vectors with the same lane count.
bool same_shape(const type* a, const type* b) {
    if (a->is_vector() != b->is_vector()) {
        return false;
    }
    return !a->is_vector() || a->count() == b->count();
}

class verifier {
public:
    explicit verifier(diagnostic_engine& diags) : diags_(diags) {}

    bool run(const module& m) {
        for (const global_variable* g : m.globals()) {
            check_global(m, *g);
        }
        for (const function* f : m.functions()) {
            check_function(*f);
        }
        return ok_;
    }

    bool run_function(const function& f) {
        check_function(f);
        return ok_;
    }

private:
    void fail(source_location where, std::string message) {
        if (function_ != nullptr) {
            message = "in function '@" + std::string(function_->name()) + "': " + message;
        }
        diags_.error(where, std::move(message));
        ok_ = false;
    }

    void fail(const instruction& i, const std::string& message) {
        fail(i.location(), "'" + std::string(opcode_name(i.op())) + "': " + message);
    }

    void check_global(const module& m, const global_variable& g) {
        function_ = nullptr;
        std::string where = "global '@" + std::string(g.name()) + "': ";
        if (g.is_declaration() && g.linkage() != linkage::external) {
            fail({}, where + "a declaration must have external linkage");
        }
        if (g.align() != 0 && !is_power_of_two(g.align())) {
            fail({}, where + "alignment must be a power of two");
        }
        const initializer& init = g.init();
        switch (init.which) {
        case initializer::kind::none:
        case initializer::kind::zero:
            break;
        case initializer::kind::constant:
            if (init.constant == nullptr) {
                fail({}, where + "missing initializer value");
            } else if (init.constant->ty() != g.value_type()) {
                fail({}, where + "initializer has type " + init.constant->ty()->to_string() +
                             ", but the global holds " + g.value_type()->to_string());
            } else if (!init.constant->is_constant() && !init.constant->is_global()) {
                fail({}, where + "initializer must be a constant or the address of a global");
            }
            break;
        case initializer::kind::bytes: {
            if (init.bytes.size() != m.layout().alloc_size(g.value_type())) {
                fail({}, where + "byte initializer has " + std::to_string(init.bytes.size()) +
                             " bytes, but the global is " +
                             std::to_string(m.layout().alloc_size(g.value_type())) + " bytes");
                break;
            }
            u64 pointer_bytes = m.layout().pointer_bytes();
            u64 end = 0;
            for (const pointer_fixup& p : init.pointers) {
                if (p.target == nullptr) {
                    fail({}, where + "a pointer in the initializer has no target");
                } else if (p.offset < end || p.offset + pointer_bytes > init.bytes.size()) {
                    fail({}, where + "pointers in the initializer must be in order, must not "
                                     "overlap and must lie inside the global");
                } else if (p.offset % pointer_bytes != 0) {
                    fail({}, where + "a pointer in the initializer must be aligned");
                } else if (init.bytes.substr(p.offset, pointer_bytes).find_first_not_of('\0') !=
                           std::string_view::npos) {
                    fail({}, where + "the bytes under a pointer in the initializer must be zero");
                }
                end = p.offset + pointer_bytes;
            }
            break;
        }
        }
    }

    void check_function(const function& f) {
        function_ = &f;
        const type* sig = f.signature();
        if (!sig->is_function()) {
            fail(f.location(), "signature is not a function type");
            return;
        }
        if (f.is_declaration()) {
            if (f.linkage() != linkage::external) {
                fail(f.location(), "a declaration must have external linkage");
            }
            function_ = nullptr;
            return;
        }
        if (!f.entry()->params().empty()) {
            fail(f.entry()->location(), "the entry block cannot have parameters");
        }

        // Record where every local value is defined.
        positions_.clear();
        local_blocks_.clear();
        for (const basic_block& b : f.blocks()) {
            local_blocks_.insert(&b);
            if (b.parent() != &f) {
                fail(b.location(), "block '" + std::string(b.name()) + "' has the wrong parent");
            }
            u32 index = 0;
            for (const instruction& i : b.instructions()) {
                positions_.emplace(&i, position{&b, index++});
            }
        }

        dominator_tree dom(f);
        for (const basic_block& b : f.blocks()) {
            check_block(f, b, dom);
        }
        function_ = nullptr;
    }

    struct position {
        const basic_block* block;
        u32 index;
    };

    void check_block(const function& f, const basic_block& b, const dominator_tree& dom) {
        if (b.empty()) {
            fail(b.location(), "block '" + std::string(b.name()) + "' is empty");
            return;
        }
        for (const block_param* p : b.params()) {
            if (!p->ty()->is_first_class()) {
                fail(b.location(),
                     "block parameters must be integers, floats, pointers or vectors");
            }
        }
        for (const instruction& i : b.instructions()) {
            if (i.parent() != &b) {
                fail(i, "instruction has the wrong parent block");
            }
            bool last = &i == b.instructions().back();
            if (i.is_terminator() && !last) {
                fail(i, "a terminator must be the last instruction in its block");
            }
            if (!i.is_terminator() && last) {
                fail(i, "block '" + std::string(b.name()) + "' does not end with a terminator");
            }
            check_operands(f, i, dom);
            check_instruction(f, i);
        }
    }

    void check_operands(const function& f, const instruction& i, const dominator_tree& dom) {
        const basic_block* use_block = i.parent();
        for (usize n = 0; n < i.operand_count(); ++n) {
            const value* v = i.operand(n);
            if (v == nullptr) {
                fail(i, "operand " + std::to_string(n) + " is missing");
                continue;
            }
            switch (v->kind()) {
            case value_kind::argument:
                if (static_cast<const argument*>(v)->parent() != &f) {
                    fail(i, "uses an argument of another function");
                }
                break;
            case value_kind::block_param: {
                const basic_block* def = static_cast<const block_param*>(v)->parent();
                if (!local_blocks_.contains(def)) {
                    fail(i, "uses a block parameter of another function");
                } else if (dom.reachable(use_block) && !dom.dominates(def, use_block)) {
                    fail(i, "block parameter '%" + std::string(v->name()) +
                                "' does not dominate this use");
                }
                break;
            }
            case value_kind::instruction: {
                auto it = positions_.find(static_cast<const instruction*>(v));
                if (it == positions_.end()) {
                    fail(i, "uses an instruction that is not in this function");
                    break;
                }
                if (v == &i) {
                    fail(i, "an instruction cannot use itself");
                    break;
                }
                if (!dom.reachable(use_block)) {
                    break;
                }
                const position& def = it->second;
                bool dominated = def.block == use_block ? def.index < positions_.at(&i).index
                                                        : dom.dominates(def.block, use_block);
                if (!dominated) {
                    fail(i, "'%" + std::string(v->name()) + "' does not dominate this use");
                }
                break;
            }
            case value_kind::global_variable:
            case value_kind::function:
                if (static_cast<const global_value*>(v)->parent() != f.parent()) {
                    fail(i, "uses a global from another module");
                }
                break;
            default:
                break;
            }
        }
    }

    void expect_type(const instruction& i, const value* v, const type* t, std::string_view what) {
        if (v != nullptr && v->ty() != t) {
            fail(i, std::string(what) + " has type " + v->ty()->to_string() + ", expected " +
                        t->to_string());
        }
    }

    void check_cast(const instruction& i) {
        const type* from = i.operand(0)->ty();
        const type* to = i.ty();
        // bitcast only keeps the total size; every other cast works lane by lane.
        if (i.op() != opcode::bitcast && !same_shape(from, to)) {
            fail(i, "cannot cast between a vector and a scalar, or vectors of different lengths");
            return;
        }
        const type* sf = scalar_of(from);
        const type* st = scalar_of(to);
        auto bad = [&] { fail(i, "cannot cast " + from->to_string() + " to " + to->to_string()); };
        switch (i.op()) {
        case opcode::trunc:
            if (!sf->is_integer() || !st->is_integer() ||
                st->integer_width() >= sf->integer_width()) {
                bad();
            }
            break;
        case opcode::zext:
        case opcode::sext:
            if (!sf->is_integer() || !st->is_integer() ||
                st->integer_width() <= sf->integer_width()) {
                bad();
            }
            break;
        case opcode::fptrunc:
            if (!sf->is_float() || !st->is_float() || st->scalar_bits() >= sf->scalar_bits()) {
                bad();
            }
            break;
        case opcode::fpext:
            if (!sf->is_float() || !st->is_float() || st->scalar_bits() <= sf->scalar_bits()) {
                bad();
            }
            break;
        case opcode::fptoui:
        case opcode::fptosi:
            if (!sf->is_float() || !st->is_integer()) {
                bad();
            }
            break;
        case opcode::uitofp:
        case opcode::sitofp:
            if (!sf->is_integer() || !st->is_float()) {
                bad();
            }
            break;
        case opcode::ptrtoint:
            if (!sf->is_pointer() || !st->is_integer()) {
                bad();
            }
            break;
        case opcode::inttoptr:
            if (!sf->is_integer() || !st->is_pointer()) {
                bad();
            }
            break;
        case opcode::bitcast: {
            if (from == to || sf->is_pointer() || st->is_pointer()) {
                bad();
                break;
            }
            u64 from_bits = sf->scalar_bits() * (from->is_vector() ? from->count() : 1);
            u64 to_bits = st->scalar_bits() * (to->is_vector() ? to->count() : 1);
            if (from_bits != to_bits) {
                bad();
            }
            break;
        }
        default:
            break;
        }
    }

    void check_targets(const instruction& i) {
        for (usize t = 0; t < i.target_count(); ++t) {
            const basic_block* target = i.target(t);
            if (target == nullptr || !local_blocks_.contains(target)) {
                fail(i, "branches to a block outside this function");
                continue;
            }
            if (target == function_->entry()) {
                fail(i, "cannot branch to the entry block");
            }
            std::span<const use> args = i.target_args(t);
            if (args.size() != target->params().size()) {
                fail(i, "block '" + std::string(target->name()) + "' takes " +
                            std::to_string(target->params().size()) + " arguments, but " +
                            std::to_string(args.size()) + " were given");
                continue;
            }
            for (usize a = 0; a < args.size(); ++a) {
                expect_type(i, args[a].get(), target->param(a)->ty(),
                            "argument " + std::to_string(a) + " to '" +
                                std::string(target->name()) + "'");
            }
        }
    }

    /// The signatures and constant arguments of @alpine.cpuid, @alpine.xgetbv and
    /// @alpine.cpu_at_least.
    void check_cpu_builtin(const instruction& i, const type* sig) {
        std::string_view name = i.callee()->name();
        auto i32_params = [&](usize n) {
            if (sig->params().size() != n) {
                return false;
            }
            for (const type* p : sig->params()) {
                if (!p->is_integer(32)) {
                    return false;
                }
            }
            return true;
        };
        auto constant_below = [&](usize arg, u64 limit) {
            const value* v = i.call_arg(arg);
            return v->kind() == value_kind::constant_int &&
                   static_cast<const constant_int*>(v)->get().ult(apint(32, limit));
        };
        if (name == cpuid_name) {
            if (!i32_params(3) || !sig->return_type()->is_integer(32)) {
                fail(i, "'@" + std::string(name) + "' takes three i32 and returns i32");
            } else if (!constant_below(2, 4)) {
                fail(i,
                     "the register of '@" + std::string(name) + "' must be a constant from 0 to 3");
            }
        } else if (name == xgetbv_name) {
            if (!i32_params(1) || !sig->return_type()->is_integer(64)) {
                fail(i, "'@" + std::string(name) + "' takes an i32 and returns i64");
            }
        } else if (name == aarch64_id_reg_name) {
            if (!i32_params(1) || !sig->return_type()->is_integer(64)) {
                fail(i, "'@" + std::string(name) + "' takes an i32 and returns i64");
            } else if (!constant_below(0, 3)) {
                fail(i,
                     "the register of '@" + std::string(name) + "' must be a constant from 0 to 2");
            }
        } else if (name == cpu_at_least_name) {
            if (!i32_params(1) || !sig->return_type()->is_bool()) {
                fail(i, "'@" + std::string(name) + "' takes an i32 and returns i1");
            } else if (i.call_arg(0)->kind() != value_kind::constant_int) {
                fail(i, "the level of '@" + std::string(name) + "' must be a constant");
            }
        }
    }

    void check_call(const function& f, const instruction& i) {
        const type* sig = i.aux_type();
        if (sig == nullptr || !sig->is_function()) {
            fail(i, "missing call signature");
            return;
        }
        expect_type(i, i.callee(), f.parent()->types().ptr(), "callee");
        if (i.ty() != sig->return_type()) {
            fail(i, "result type does not match the call signature");
        }
        if (sig->is_variadic()) {
            fail(i, "a call-site signature lists every argument, so it cannot be variadic");
        }
        if (i.call_arg_count() != sig->params().size()) {
            fail(i, "the signature has " + std::to_string(sig->params().size()) +
                        " parameters, but " + std::to_string(i.call_arg_count()) +
                        " arguments were given");
            return;
        }
        for (usize a = 0; a < i.call_arg_count(); ++a) {
            expect_type(i, i.call_arg(a), sig->params()[a], "argument " + std::to_string(a));
        }
        if (i.callee() != nullptr && i.callee()->kind() == value_kind::function &&
            i.callee()->name() == va_start_name) {
            if (!f.signature()->is_variadic()) {
                fail(i, "'@" + std::string(va_start_name) +
                            "' can only be called in a variadic function");
            }
            if (sig->params().size() != 1 || !sig->params()[0]->is_pointer() ||
                !sig->return_type()->is_void()) {
                fail(i, "'@" + std::string(va_start_name) + "' takes one ptr and returns void");
            }
        }
        if (i.callee() != nullptr && i.callee()->kind() == value_kind::function) {
            check_cpu_builtin(i, sig);
        }
        if (i.callee() != nullptr && i.callee()->kind() == value_kind::function) {
            const type* declared = static_cast<const function*>(i.callee())->signature();
            bool matches = declared == sig;
            if (!matches && declared->is_variadic() &&
                declared->return_type() == sig->return_type() &&
                sig->params().size() >= declared->params().size()) {
                matches = std::equal(declared->params().begin(), declared->params().end(),
                                     sig->params().begin());
            }
            if (!matches) {
                fail(i, "call signature " + sig->to_string() + " does not match '@" +
                            std::string(i.callee()->name()) + "' of type " + declared->to_string());
            }
        }
        if (i.has_flag(flag::tail)) {
            const instruction* next = i.next_node();
            bool returns_result =
                next != nullptr && next->op() == opcode::ret &&
                (next->operand_count() == 0 ? i.ty()->is_void() : next->operand(0) == &i);
            if (!returns_result || sig->return_type() != f.return_type()) {
                fail(i, "a tail call must be followed by a return of its result");
            }
        }
    }

    void check_instruction(const function& f, const instruction& i) {
        for (usize n = 0; n < i.operand_count(); ++n) {
            if (i.operand(n) == nullptr) {
                return; // already reported
            }
        }
        if ((i.flags() & ~allowed_flags(i.op())) != 0) {
            fail(i, "has flags this opcode does not accept");
        }
        type_table& types = f.parent()->types();
        const type* t = i.ty();
        // Aggregate values only move between memory, calls and returns.
        if (t->is_aggregate() && i.op() != opcode::load && i.op() != opcode::call) {
            fail(i, "only load and call produce aggregate values");
        }
        for (usize n = 0; n < i.operand_count(); ++n) {
            bool allowed = (i.op() == opcode::store && n == 0) ||
                           (i.op() == opcode::call && n > 0) || i.op() == opcode::ret;
            if (i.operand(n)->ty()->is_aggregate() && !allowed) {
                fail(i, "aggregate values can only be stored, passed to calls or returned");
            }
        }
        switch (category(i.op())) {
        case opcode_category::int_binary:
            if (!scalar_of(t)->is_integer()) {
                fail(i, "needs integer operands, not " + t->to_string());
            }
            expect_type(i, i.operand(0), t, "left operand");
            expect_type(i, i.operand(1), t, "right operand");
            break;
        case opcode_category::float_binary:
            if (!scalar_of(t)->is_float()) {
                fail(i, "needs float operands, not " + t->to_string());
            }
            expect_type(i, i.operand(0), t, "left operand");
            expect_type(i, i.operand(1), t, "right operand");
            break;
        case opcode_category::float_unary:
            if (!scalar_of(t)->is_float()) {
                fail(i, "needs a float operand, not " + t->to_string());
            }
            expect_type(i, i.operand(0), t, "operand");
            break;
        case opcode_category::int_compare:
        case opcode_category::float_compare: {
            const type* operand = i.operand(0)->ty();
            bool int_like = scalar_of(operand)->is_integer() || scalar_of(operand)->is_pointer();
            if (i.op() == opcode::icmp ? !int_like : !scalar_of(operand)->is_float()) {
                fail(i, "cannot compare values of type " + operand->to_string());
            }
            expect_type(i, i.operand(1), operand, "right operand");
            const type* expected =
                operand->is_vector() ? types.vector(types.i1(), operand->count()) : types.i1();
            if (t != expected) {
                fail(i, "result must be " + expected->to_string());
            }
            if (i.op() == opcode::icmp ? i.int_pred() > int_predicate::sge
                                       : i.float_pred() > float_predicate::uno) {
                fail(i, "invalid predicate");
            }
            break;
        }
        case opcode_category::cast:
            check_cast(i);
            break;
        case opcode_category::select: {
            const type* condition = i.operand(0)->ty();
            bool valid = condition->is_bool() ||
                         (condition->is_vector() && condition->element()->is_bool() &&
                          same_shape(condition, t));
            if (!valid) {
                fail(i, "condition must be i1, or a vector of i1 matching the operands");
            }
            if (!t->is_first_class()) {
                fail(i, "cannot select values of type " + t->to_string());
            }
            expect_type(i, i.operand(1), t, "true value");
            expect_type(i, i.operand(2), t, "false value");
            break;
        }
        case opcode_category::freeze:
            expect_type(i, i.operand(0), t, "operand");
            break;
        case opcode_category::vector:
            check_vector(i, types);
            break;
        case opcode_category::memory:
            check_memory(i, types);
            break;
        case opcode_category::call:
            check_call(f, i);
            break;
        case opcode_category::terminator:
            check_terminator(f, i);
            break;
        }
    }

    void check_vector(const instruction& i, type_table& types) {
        const type* v = i.operand(0)->ty();
        if (!v->is_vector()) {
            fail(i, "needs a vector operand, not " + v->to_string());
            return;
        }
        switch (i.op()) {
        case opcode::extractelement:
            if (i.ty() != v->element()) {
                fail(i, "result must be the element type " + v->element()->to_string());
            }
            if (!i.operand(1)->ty()->is_integer()) {
                fail(i, "index must be an integer");
            }
            break;
        case opcode::insertelement:
            expect_type(i, &i, v, "result");
            expect_type(i, i.operand(1), v->element(), "element");
            if (!i.operand(2)->ty()->is_integer()) {
                fail(i, "index must be an integer");
            }
            break;
        case opcode::shufflevector: {
            expect_type(i, i.operand(1), v, "second operand");
            const value* mask = i.operand(2);
            const type* mt = mask->ty();
            if (!mt->is_vector() || mt->element() != types.i32()) {
                fail(i, "mask must be a vector of i32");
                return;
            }
            if (mask->kind() == value_kind::constant_vector) {
                const auto* c = static_cast<const constant_vector*>(mask);
                for (const value* lane : c->elements()) {
                    bool ok = lane->kind() == value_kind::constant_poison ||
                              (lane->kind() == value_kind::constant_int &&
                               static_cast<const constant_int*>(lane)->get().ult(
                                   apint(32, 2 * v->count())));
                    if (!ok) {
                        fail(i, "mask lanes must be constants below " +
                                    std::to_string(2 * v->count()) + ", or poison");
                        return;
                    }
                }
            } else if (mask->kind() != value_kind::constant_poison) {
                fail(i, "mask must be a constant");
            }
            if (i.ty() != types.vector(v->element(), mt->count())) {
                fail(i, "result must have one lane per mask lane");
            }
            break;
        }
        default:
            ALPINE_UNREACHABLE("not a vector opcode");
        }
    }

    void check_memory(const instruction& i, type_table& types) {
        if (i.align() != 0 && !is_power_of_two(i.align())) {
            fail(i, "alignment must be a power of two");
        }
        switch (i.op()) {
        case opcode::alloca:
            if (i.aux_type() == nullptr || !i.aux_type()->is_sized()) {
                fail(i, "must allocate a sized type");
            }
            if (i.ty() != types.ptr()) {
                fail(i, "result must be ptr");
            }
            break;
        case opcode::load:
            expect_type(i, i.operand(0), types.ptr(), "address");
            if (!i.ty()->is_sized() || i.aux_type() != i.ty()) {
                fail(i, "must load a sized type");
            }
            break;
        case opcode::store:
            expect_type(i, i.operand(1), types.ptr(), "address");
            if (!i.operand(0)->ty()->is_sized() || i.aux_type() != i.operand(0)->ty()) {
                fail(i, "must store a sized type");
            }
            break;
        case opcode::ptradd: {
            expect_type(i, i.operand(0), types.ptr(), "address");
            u32 bits = i.parent()->parent()->parent()->layout().pointer_bits();
            expect_type(i, i.operand(1), types.integer(bits), "offset");
            if (i.ty() != types.ptr()) {
                fail(i, "result must be ptr");
            }
            break;
        }
        default:
            break;
        }
    }

    void check_terminator(const function& f, const instruction& i) {
        switch (i.op()) {
        case opcode::ret:
            if (f.return_type()->is_void()) {
                if (i.operand_count() != 0) {
                    fail(i, "a void function returns no value");
                }
            } else if (i.operand_count() != 1) {
                fail(i, "must return a " + f.return_type()->to_string());
            } else {
                expect_type(i, i.operand(0), f.return_type(), "return value");
            }
            break;
        case opcode::jmp:
            if (i.target_count() != 1) {
                fail(i, "needs exactly one target");
            }
            check_targets(i);
            break;
        case opcode::br:
            if (i.target_count() != 2) {
                fail(i, "needs exactly two targets");
            }
            expect_type(i, i.operand(0), f.parent()->types().i1(), "condition");
            check_targets(i);
            break;
        case opcode::switch_: {
            const type* t = i.operand(0)->ty();
            if (!t->is_integer()) {
                fail(i, "needs an integer value");
                break;
            }
            for (usize c = 0; c < i.case_count(); ++c) {
                const value* v = i.operand(1 + c);
                if (v->kind() != value_kind::constant_int || v->ty() != t) {
                    fail(i, "case values must be integer constants of type " + t->to_string());
                    continue;
                }
                for (usize d = 0; d < c; ++d) {
                    if (i.operand(1 + d) == v) {
                        fail(i, "duplicate case value");
                    }
                }
            }
            check_targets(i);
            break;
        }
        default:
            break;
        }
    }

    diagnostic_engine& diags_;
    bool ok_ = true;
    const function* function_ = nullptr;
    std::unordered_map<const instruction*, position> positions_;
    std::unordered_set<const basic_block*> local_blocks_;
};

} // namespace

bool verify(const module& m, diagnostic_engine& diags) {
    return verifier(diags).run(m);
}

bool verify(const function& f, diagnostic_engine& diags) {
    return verifier(diags).run_function(f);
}

} // namespace alpine::lil
