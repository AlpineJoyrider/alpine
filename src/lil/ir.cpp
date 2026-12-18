#include "alpine/lil/ir.hpp"

#include "alpine/context.hpp"

#include <algorithm>

namespace alpine::lil {

void use::set(value* v) {
    if (value_ != nullptr) {
        if (prev_ != nullptr) {
            prev_->next_ = next_;
        } else {
            value_->first_use_ = next_;
        }
        if (next_ != nullptr) {
            next_->prev_ = prev_;
        }
    }
    value_ = v;
    prev_ = nullptr;
    next_ = nullptr;
    if (v != nullptr) {
        next_ = v->first_use_;
        if (next_ != nullptr) {
            next_->prev_ = this;
        }
        v->first_use_ = this;
    }
}

usize value::use_count() const {
    usize count = 0;
    for (use* u = first_use_; u != nullptr; u = u->next_use()) {
        ++count;
    }
    return count;
}

void value::replace_all_uses_with(value* replacement) {
    ALPINE_ASSERT(replacement != this);
    while (first_use_ != nullptr) {
        first_use_->set(replacement);
    }
}

const constant_int* instruction::case_value(usize i) const {
    ALPINE_ASSERT(op_ == opcode::switch_ && i < case_count());
    return static_cast<const constant_int*>(operand(1 + i));
}

void instruction::erase_from_parent() {
    ALPINE_ASSERT(!has_uses());
    for (use& u : operands_) {
        u.set(nullptr);
    }
    if (parent_ != nullptr) {
        parent_->instructions().remove(this);
        parent_ = nullptr;
    }
}

void instruction::move_before(instruction* position) {
    ALPINE_ASSERT(parent_ != nullptr && position != this);
    parent_->instructions().remove(this);
    parent_ = nullptr;
    position->parent()->insert_before(position, this);
}

block_param* basic_block::add_param(const type* t, std::string_view name) {
    module* m = parent_->parent();
    auto* p = m->memory().make<block_param>(t, this, static_cast<u32>(params_.size()));
    p->set_name(m->intern(name));
    params_.push_back(p);
    return p;
}

void basic_block::erase_param(usize i) {
    ALPINE_ASSERT(i < params_.size() && !params_[i]->has_uses());
    params_.erase(params_.begin() + static_cast<std::ptrdiff_t>(i));
    for (usize n = i; n < params_.size(); ++n) {
        params_[n]->index_ = static_cast<u32>(n);
    }
}

instruction* basic_block::terminator() const {
    instruction* last = instructions_.back();
    return last != nullptr && last->is_terminator() ? last : nullptr;
}

void basic_block::append(instruction* inst) {
    ALPINE_ASSERT(inst->parent_ == nullptr);
    inst->parent_ = this;
    instructions_.push_back(inst);
}

void basic_block::splice_from(basic_block& other) {
    while (instruction* inst = other.instructions_.front()) {
        other.instructions_.remove(inst);
        inst->parent_ = this;
        instructions_.push_back(inst);
    }
}

void basic_block::move_tail_to(instruction* first, basic_block& dest) {
    ALPINE_ASSERT(first->parent_ == this);
    std::vector<instruction*> moving;
    bool found = false;
    for (instruction& inst : instructions_) {
        found = found || &inst == first;
        if (found) {
            moving.push_back(&inst);
        }
    }
    for (instruction* inst : moving) {
        instructions_.remove(inst);
        inst->parent_ = &dest;
        dest.instructions_.push_back(inst);
    }
}

void basic_block::insert_before(instruction* position, instruction* inst) {
    ALPINE_ASSERT(inst->parent_ == nullptr);
    inst->parent_ = this;
    instructions_.insert_before(position, inst);
}

function::function(const type* ptr_type, module* parent, lil::linkage l, const type* signature)
    : global_value(value_kind::function, ptr_type, parent, l), signature_(signature) {}

basic_block* function::create_block(std::string_view name) {
    module* m = parent();
    auto* block = m->memory().make<basic_block>(this, m->intern(name));
    blocks_.push_back(block);
    return block;
}

void function::change_signature(const type* signature, std::span<const usize> keep) {
    ALPINE_ASSERT(signature->is_function() && signature->params().size() == keep.size());
    std::vector<argument*> args;
    for (usize i : keep) {
        argument* a = args_[i];
        ALPINE_ASSERT(a->ty() == signature->params()[args.size()]);
        a->index_ = static_cast<u32>(args.size());
        args.push_back(a);
    }
    for (argument* a : args_) {
        ALPINE_ASSERT(std::ranges::find(args, a) != args.end() || !a->has_uses());
    }
    args_ = std::move(args);
    signature_ = signature;
}

std::vector<argument*> function::replace_signature(const type* signature) {
    ALPINE_ASSERT(signature->is_function());
    std::vector<argument*> old = std::move(args_);
    args_.clear();
    signature_ = signature;
    std::span<const type* const> params = signature->params();
    for (u32 i = 0; i < params.size(); ++i) {
        args_.push_back(parent()->memory().make<argument>(params[i], this, i));
    }
    return old;
}

module::module(alpine::context& ctx, std::string_view name, triple target) :ctx_(ctx),
    target_(target), layout_(target) {
    name_ = intern(name);
    null_ = arena_.make<constant_null>(types().ptr());
}

module::~module() = default;

type_table& module::types() const {
    return ctx_.lil_types();
}

void module::set_target(const triple& t) {
    target_ = t;
    layout_ = data_layout(t);
}

constant_int* module::get_int(const type* t, const apint& v) {
    ALPINE_ASSERT(t->is_integer() && t->integer_width() == v.width());
    apint_key key{t, v};
    auto it = ints_.find(key);
    if (it != ints_.end()) {
        return it->second;
    }
    auto* c = arena_.make<constant_int>(t, v);
    ints_.emplace(std::move(key), c);
    return c;
}

constant_int* module::get_int(const type* t, u64 v) {
    return get_int(t, apint(t->integer_width(), v));
}

constant_float* module::get_float_bits(const type* t, const apint& bits) {
    ALPINE_ASSERT(t->is_float() && bits.width() == t->scalar_bits());
    apint_key key{t, bits};
    auto it = floats_.find(key);
    if (it != floats_.end()) {
        return it->second;
    }
    auto* c = arena_.make<constant_float>(t, bits);
    floats_.emplace(std::move(key), c);
    return c;
}

constant_float* module::get_float(const type* t, double v) {
    return get_float_bits(t, encode_float(t->float_kind(), v));
}

constant_poison* module::get_poison(const type* t) {
    auto it = poisons_.find(t);
    if (it != poisons_.end()) {
        return it->second;
    }
    auto* c = arena_.make<constant_poison>(t);
    poisons_.emplace(t, c);
    return c;
}

constant_vector* module::get_vector(const type* t, std::span<value* const> elements) {
    ALPINE_ASSERT(t->is_vector() && elements.size() == t->count());
    std::pair<const type*, std::vector<value*>> key{t, {elements.begin(), elements.end()}};
    auto it = vectors_.find(key);
    if (it != vectors_.end()) {
        return it->second;
    }
    auto* c = arena_.make<constant_vector>(t, key.second);
    vectors_.emplace(std::move(key), c);
    return c;
}

constant_vector* module::get_splat(const type* t, value* element) {
    std::vector<value*> elements(t->count(), element);
    return get_vector(t, elements);
}

function* module::create_function(std::string_view name, const type* signature, lil::linkage l) {
    ALPINE_ASSERT(signature->is_function() && !name.empty() && !symbols_.contains(name));
    auto* f = arena_.make<function>(types().ptr(), this, l, signature);
    f->set_name(intern(name));
    std::span<const type* const> params = signature->params();
    for (u32 i = 0; i < params.size(); ++i) {
        f->args_.push_back(arena_.make<argument>(params[i], f, i));
    }
    symbols_.emplace(f->name(), f);
    functions_.push_back(f);
    return f;
}

void module::erase_global(global_variable* g) {
    ALPINE_ASSERT(!g->has_uses());
    symbols_.erase(g->name());
    std::erase(globals_, g);
}

void module::erase_function(function* f) {
    ALPINE_ASSERT(!f->has_uses());
    for (basic_block& block : f->blocks()) {
        for (instruction& inst : block.instructions()) {
            for (usize i = 0; i < inst.operand_count(); ++i) {
                inst.set_operand(i, nullptr);
            }
        }
    }
    symbols_.erase(f->name());
    std::erase(functions_, f);
}

global_variable* module::create_global(std::string_view name, const type* value_type,
                                       lil::linkage l, bool is_const) {
    ALPINE_ASSERT(value_type->is_sized() && !name.empty() && !symbols_.contains(name));
    auto* g = arena_.make<global_variable>(types().ptr(), this, l, value_type, is_const);
    g->set_name(intern(name));
    symbols_.emplace(g->name(), g);
    globals_.push_back(g);
    return g;
}

global_value* module::find_global(std::string_view name) const {
    auto it = symbols_.find(name);
    return it == symbols_.end() ? nullptr : it->second;
}

function* module::find_function(std::string_view name) const {
    global_value* g = find_global(name);
    return g != nullptr && g->kind() == value_kind::function ? static_cast<function*>(g) : nullptr;
}

instruction* module::create_instruction(opcode op, const type* result_type, usize operand_count,
                                        usize target_count) {
    auto* inst = arena_.make<instruction>(op, result_type);
    inst->operands_ = arena_.allocate_array<use>(operand_count);
    for (use& u : inst->operands_) {
        u.user_ = inst;
    }
    inst->targets_ = arena_.allocate_array<branch_target>(target_count);
    return inst;
}

} // namespace alpine::lil
