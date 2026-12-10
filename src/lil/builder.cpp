#include "alpine/lil/builder.hpp"

#include <vector>

namespace alpine::lil {

instruction* builder::insert(instruction* inst, std::string_view name) {
    ALPINE_ASSERT(block_ != nullptr);
    inst->set_name(module_.intern(name));
    inst->set_location(location_);
    if (before_ != nullptr) {
        block_->insert_before(before_, inst);
    } else {
        block_->append(inst);
    }
    return inst;
}

instruction* builder::binary(opcode op, value* lhs, value* rhs, u16 flags, std::string_view name) {
    instruction* inst = module_.create_instruction(op, lhs->ty(), 2, 0);
    inst->set_operand(0, lhs);
    inst->set_operand(1, rhs);
    inst->set_flags(flags);
    return insert(inst, name);
}

instruction* builder::fneg(value* v, u16 flags, std::string_view name) {
    instruction* inst = module_.create_instruction(opcode::fneg, v->ty(), 1, 0);
    inst->set_operand(0, v);
    inst->set_flags(flags);
    return insert(inst, name);
}

namespace {

const type* compare_result(type_table& types, const type* operand) {
    if (operand->is_vector()) {
        return types.vector(types.i1(), operand->count());
    }
    return types.i1();
}

} // namespace

instruction* builder::icmp(int_predicate p, value* lhs, value* rhs, std::string_view name) {
    instruction* inst =
        module_.create_instruction(opcode::icmp, compare_result(types(), lhs->ty()), 2, 0);
    inst->set_operand(0, lhs);
    inst->set_operand(1, rhs);
    inst->set_predicate(static_cast<u8>(p));
    return insert(inst, name);
}

instruction* builder::fcmp(float_predicate p, value* lhs, value* rhs, u16 flags,
                           std::string_view name) {
    instruction* inst =
        module_.create_instruction(opcode::fcmp, compare_result(types(), lhs->ty()), 2, 0);
    inst->set_operand(0, lhs);
    inst->set_operand(1, rhs);
    inst->set_predicate(static_cast<u8>(p));
    inst->set_flags(flags);
    return insert(inst, name);
}

instruction* builder::cast(opcode op, value* v, const type* to, std::string_view name) {
    ALPINE_ASSERT(category(op) == opcode_category::cast);
    instruction* inst = module_.create_instruction(op, to, 1, 0);
    inst->set_operand(0, v);
    return insert(inst, name);
}

instruction* builder::extract_element(value* v, value* index, std::string_view name) {
    instruction* inst =
        module_.create_instruction(opcode::extractelement, v->ty()->element(), 2, 0);
    inst->set_operand(0, v);
    inst->set_operand(1, index);
    return insert(inst, name);
}

instruction* builder::insert_element(value* v, value* element, value* index,
                                     std::string_view name) {
    instruction* inst = module_.create_instruction(opcode::insertelement, v->ty(), 3, 0);
    inst->set_operand(0, v);
    inst->set_operand(1, element);
    inst->set_operand(2, index);
    return insert(inst, name);
}

instruction* builder::shuffle_vector(value* a, value* b, value* mask, std::string_view name) {
    const type* result = types().vector(a->ty()->element(), mask->ty()->count());
    instruction* inst = module_.create_instruction(opcode::shufflevector, result, 3, 0);
    inst->set_operand(0, a);
    inst->set_operand(1, b);
    inst->set_operand(2, mask);
    return insert(inst, name);
}

instruction* builder::select(value* condition, value* if_true, value* if_false,
                             std::string_view name) {
    instruction* inst = module_.create_instruction(opcode::select, if_true->ty(), 3, 0);
    inst->set_operand(0, condition);
    inst->set_operand(1, if_true);
    inst->set_operand(2, if_false);
    return insert(inst, name);
}

instruction* builder::freeze(value* v, std::string_view name) {
    instruction* inst = module_.create_instruction(opcode::freeze, v->ty(), 1, 0);
    inst->set_operand(0, v);
    return insert(inst, name);
}

instruction* builder::alloca_(const type* t, u64 align, std::string_view name) {
    instruction* inst = module_.create_instruction(opcode::alloca, types().ptr(), 0, 0);
    inst->set_aux_type(t);
    inst->set_align(align);
    return insert(inst, name);
}

instruction* builder::load(const type* t, value* pointer, u64 align, u16 flags,
                           std::string_view name) {
    instruction* inst = module_.create_instruction(opcode::load, t, 1, 0);
    inst->set_operand(0, pointer);
    inst->set_aux_type(t);
    inst->set_align(align);
    inst->set_flags(flags);
    return insert(inst, name);
}

instruction* builder::store(value* v, value* pointer, u64 align, u16 flags) {
    instruction* inst = module_.create_instruction(opcode::store, types().void_type(), 2, 0);
    inst->set_operand(0, v);
    inst->set_operand(1, pointer);
    inst->set_aux_type(v->ty());
    inst->set_align(align);
    inst->set_flags(flags);
    return insert(inst, {});
}

instruction* builder::ptradd(value* pointer, value* offset, u16 flags, std::string_view name) {
    instruction* inst = module_.create_instruction(opcode::ptradd, types().ptr(), 2, 0);
    inst->set_operand(0, pointer);
    inst->set_operand(1, offset);
    inst->set_flags(flags);
    return insert(inst, name);
}

instruction* builder::call(const type* signature, value* callee, std::span<value* const> args,
                           u16 flags, std::string_view name) {
    instruction* inst =
        module_.create_instruction(opcode::call, signature->return_type(), 1 + args.size(), 0);
    inst->set_operand(0, callee);
    for (usize i = 0; i < args.size(); ++i) {
        inst->set_operand(1 + i, args[i]);
    }
    inst->set_aux_type(signature);
    inst->set_flags(flags);
    return insert(inst, name);
}

instruction* builder::terminator(opcode op, value* leading,
                                 std::span<const value* const> leading_extra,
                                 std::span<const jump_to> targets) {
    usize leading_count = (leading != nullptr ? 1 : 0) + leading_extra.size();
    usize operand_count = leading_count;
    for (const jump_to& t : targets) {
        operand_count += t.args.size();
    }
    instruction* inst =
        module_.create_instruction(op, types().void_type(), operand_count, targets.size());
    usize next = 0;
    if (leading != nullptr) {
        inst->set_operand(next++, leading);
    }
    for (const value* v : leading_extra) {
        inst->set_operand(next++, const_cast<value*>(v));
    }
    for (usize i = 0; i < targets.size(); ++i) {
        inst->targets_[i] = {targets[i].block, static_cast<u32>(next),
                             static_cast<u32>(targets[i].args.size())};
        for (value* arg : targets[i].args) {
            inst->set_operand(next++, arg);
        }
    }
    return insert(inst, {});
}

instruction* builder::ret(value* v) {
    return terminator(opcode::ret, v, {}, {});
}

instruction* builder::jmp(jump_to target) {
    return terminator(opcode::jmp, nullptr, {}, std::span<const jump_to>(&target, 1));
}

instruction* builder::br(value* condition, jump_to if_true, jump_to if_false) {
    jump_to targets[] = {if_true, if_false};
    return terminator(opcode::br, condition, {}, targets);
}

instruction* builder::switch_(value* v, jump_to default_target,
                              std::span<const switch_case> cases) {
    std::vector<const value*> case_values;
    std::vector<jump_to> targets{default_target};
    for (const switch_case& c : cases) {
        case_values.push_back(module_.get_int(v->ty(), c.value));
        targets.push_back(c.target);
    }
    return terminator(opcode::switch_, v, case_values, targets);
}

instruction* builder::unreachable() {
    return terminator(opcode::unreachable, nullptr, {}, {});
}

instruction* builder::trap() {
    return terminator(opcode::trap, nullptr, {}, {});
}

instruction* builder::clone(const instruction& i, const std::function<value*(value*)>& map_value,
                            const std::function<basic_block*(basic_block*)>& map_block) {
    instruction* copy =
        module_.create_instruction(i.op(), i.ty(), i.operand_count(), i.target_count());
    copy->flags_ = i.flags_;
    copy->predicate_ = i.predicate_;
    copy->aux_type_ = i.aux_type_;
    copy->align_ = i.align_;
    for (usize n = 0; n < i.operand_count(); ++n) {
        value* v = i.operand(n);
        copy->set_operand(n, v == nullptr ? nullptr : map_value(v));
    }
    for (usize t = 0; t < i.target_count(); ++t) {
        copy->targets_[t] = i.targets_[t];
        copy->targets_[t].block = map_block(i.targets_[t].block);
    }
    insert(copy, i.name());
    copy->set_location(i.location());
    return copy;
}

} // namespace alpine::lil
