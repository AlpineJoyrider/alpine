#include "alpine/hil/type.hpp"

#include "alpine/hil/ast.hpp"

namespace alpine::hil {

std::string type::to_string() const {
    switch (kind_) {
    case type_kind::error:
        return "<error>";
    case type_kind::void_type:
        return "void";
    case type_kind::va_list:
        return "va_list";
    case type_kind::never:
        return "never";
    case type_kind::boolean:
        return "bool";
    case type_kind::integer:
        if (pointer_sized_) {
            return signed_ ? "isize" : "usize";
        }
        return (signed_ ? "i" : "u") + std::to_string(width_);
    case type_kind::floating:
        switch (format_) {
        case float_format::f16:
            return "f16";
        case float_format::bf16:
            return "bf16";
        case float_format::f32:
            return "f32";
        case float_format::f64:
            return "f64";
        case float_format::f128:
            return "f128";
        }
        ALPINE_UNREACHABLE("bad float format");
    case type_kind::pointer: {
        std::string s = nullable_ ? "?^" : "^";
        if (const_) {
            s += "const ";
        }
        return s + element_->to_string();
    }
    case type_kind::array:
        return "[" + std::to_string(count_) + "]" + element_->to_string();
    case type_kind::slice:
        return std::string(const_ ? "[]const " : "[]") + element_->to_string();
    case type_kind::vector:
        return "<" + std::to_string(count_) + ">" + element_->to_string();
    case type_kind::structure:
        return std::string(decl_->name);
    case type_kind::enumeration:
        return std::string(enum_->name);
    case type_kind::function: {
        std::string s = "fun(";
        for (usize i = 0; i < params_.size(); ++i) {
            s += (i == 0 ? "" : ", ") + params_[i]->to_string();
        }
        if (variadic_) {
            s += params_.empty() ? "..." : ", ...";
        }
        s += ")";
        if (!element_->is_void()) {
            s += " -> " + element_->to_string();
        }
        return s;
    }
    }
    ALPINE_UNREACHABLE("bad type kind");
}

bool type::is_union() const {
    return kind_ == type_kind::structure && decl_->is_union;
}

bool type::is_packed() const {
    return kind_ == type_kind::structure && decl_->is_packed;
}

type* type_table::make(type_kind kind) {
    type* t = arena_.make<type>(type());
    t->kind_ = kind;
    return t;
}

type_table::type_table(u32 pointer_bits) : pointer_bits_(pointer_bits) {
    error_ = make(type_kind::error);
    void_ = make(type_kind::void_type);
    never_ = make(type_kind::never);
    bool_ = make(type_kind::boolean);
    va_list_ = make(type_kind::va_list);
    auto pointer_sized = [&](bool is_signed) {
        type* t = make(type_kind::integer);
        t->width_ = pointer_bits;
        t->signed_ = is_signed;
        t->pointer_sized_ = true;
        return t;
    };
    usize_ = pointer_sized(false);
    isize_ = pointer_sized(true);
    const float_format formats[] = {float_format::f16, float_format::bf16, float_format::f32,
                                    float_format::f64, float_format::f128};
    for (alpine::usize i = 0; i < 5; ++i) {
        type* t = make(type_kind::floating);
        t->format_ = formats[i];
        floats_[i] = t;
    }
}

const type* type_table::integer(u32 width, bool is_signed) {
    ALPINE_ASSERT(width >= 1 && width <= 65535);
    auto [it, inserted] = integers_.try_emplace({width, is_signed}, nullptr);
    if (inserted) {
        type* t = make(type_kind::integer);
        t->width_ = width;
        t->signed_ = is_signed;
        it->second = t;
    }
    return it->second;
}

const type* type_table::floating(float_format format) const {
    return floats_[static_cast<alpine::usize>(format)];
}

const type* type_table::pointer(const type* pointee, bool nullable, bool is_const) {
    auto [it, inserted] = pointers_.try_emplace({pointee, nullable, is_const}, nullptr);
    if (inserted) {
        type* t = make(type_kind::pointer);
        t->element_ = pointee;
        t->nullable_ = nullable;
        t->const_ = is_const;
        it->second = t;
    }
    return it->second;
}

const type* type_table::array(const type* element, u64 count) {
    auto [it, inserted] = arrays_.try_emplace({element, count}, nullptr);
    if (inserted) {
        type* t = make(type_kind::array);
        t->element_ = element;
        t->count_ = count;
        it->second = t;
    }
    return it->second;
}

const type* type_table::slice(const type* element, bool is_const) {
    auto [it, inserted] = slices_.try_emplace({element, is_const}, nullptr);
    if (inserted) {
        type* t = make(type_kind::slice);
        t->element_ = element;
        t->const_ = is_const;
        it->second = t;
    }
    return it->second;
}

const type* type_table::vector(const type* element, u64 count) {
    auto [it, inserted] = vectors_.try_emplace({element, count}, nullptr);
    if (inserted) {
        type* t = make(type_kind::vector);
        t->element_ = element;
        t->count_ = count;
        it->second = t;
    }
    return it->second;
}

const type* type_table::structure(struct_decl* decl) {
    auto [it, inserted] = structs_.try_emplace(decl, nullptr);
    if (inserted) {
        type* t = make(type_kind::structure);
        t->decl_ = decl;
        it->second = t;
    }
    return it->second;
}

const type* type_table::function(const type* return_type, std::span<const type* const> params,
                                 bool variadic) {
    std::vector<const type*> key{return_type};
    key.insert(key.end(), params.begin(), params.end());
    if (variadic) {
        key.push_back(nullptr);
    }
    auto [it, inserted] = functions_.try_emplace(key, nullptr);
    if (inserted) {
        type* t = make(type_kind::function);
        t->element_ = return_type;
        t->params_.assign(params.begin(), params.end());
        t->variadic_ = variadic;
        it->second = t;
    }
    return it->second;
}

std::string_view spelling(unary_op op) {
    switch (op) {
    case unary_op::neg:
        return "-";
    case unary_op::bit_not:
        return "~";
    case unary_op::logical_not:
        return "!";
    case unary_op::address_of:
        return "&";
    }
    ALPINE_UNREACHABLE("bad unary operator");
}

std::string_view intrinsic_name(intrinsic_kind k) {
    switch (k) {
    case intrinsic_kind::size_of:
        return "sizeof";
    case intrinsic_kind::align_of:
        return "alignof";
    case intrinsic_kind::trap:
        return "trap";
    case intrinsic_kind::splat:
        return "splat";
    case intrinsic_kind::select:
        return "select";
    case intrinsic_kind::shuffle:
        return "shuffle";
    case intrinsic_kind::reduce_add:
        return "reduce_add";
    case intrinsic_kind::reduce_mul:
        return "reduce_mul";
    case intrinsic_kind::reduce_min:
        return "reduce_min";
    case intrinsic_kind::reduce_max:
        return "reduce_max";
    case intrinsic_kind::reduce_and:
        return "reduce_and";
    case intrinsic_kind::reduce_or:
        return "reduce_or";
    case intrinsic_kind::reduce_xor:
        return "reduce_xor";
    case intrinsic_kind::any:
        return "any";
    case intrinsic_kind::all:
        return "all";
    case intrinsic_kind::va_start:
        return "va_start";
    case intrinsic_kind::va_arg:
        return "va_arg";
    case intrinsic_kind::va_end:
        return "va_end";
    case intrinsic_kind::cpu_has:
        return "cpu_has";
    }
    ALPINE_UNREACHABLE("bad intrinsic");
}

bool intrinsic_takes_type(intrinsic_kind k) {
    return k == intrinsic_kind::size_of || k == intrinsic_kind::align_of ||
           k == intrinsic_kind::splat || k == intrinsic_kind::va_arg;
}

std::span<const cpu_feature> cpu_features() {
    static constexpr cpu_feature table[] = {
        {"sse2", 1, 1, 3, 26, 0},     {"sse3", 2, 1, 2, 0, 0},
        {"ssse3", 2, 1, 2, 9, 0},     {"sse4_1", 2, 1, 2, 19, 0},
        {"sse4_2", 2, 1, 2, 20, 0},   {"popcnt", 2, 1, 2, 23, 0},
        {"cx16", 2, 1, 2, 13, 0},     {"avx", 3, 1, 2, 28, 1},
        {"avx2", 3, 7, 1, 5, 1},      {"fma", 3, 1, 2, 12, 1},
        {"f16c", 3, 1, 2, 29, 1},     {"bmi1", 3, 7, 1, 3, 0},
        {"bmi2", 3, 7, 1, 8, 0},      {"lzcnt", 3, 0x80000001, 2, 5, 0},
        {"movbe", 3, 1, 2, 22, 0},    {"avx512f", 4, 7, 1, 16, 2},
        {"avx512bw", 4, 7, 1, 30, 2}, {"avx512cd", 4, 7, 1, 28, 2},
        {"avx512dq", 4, 7, 1, 17, 2}, {"avx512vl", 4, 7, 1, 31, 2},
        {"aes", 0, 1, 2, 25, 0},      {"pclmul", 0, 1, 2, 1, 0},
        {"rdrand", 0, 1, 2, 30, 0},   {"sha", 0, 7, 1, 29, 0},
    };
    return table;
}

std::span<const aarch64_cpu_feature> aarch64_cpu_features() {
    // name, register, shift, min, signed field, baseline
    static constexpr aarch64_cpu_feature table[] = {
        {"fp", 2, 16, 0, true, true},         {"asimd", 2, 20, 0, true, true},
        {"fp16", 2, 16, 1, true, false},      {"sve", 2, 32, 1, false, false},
        {"aes", 0, 4, 1, false, false},       {"pmull", 0, 4, 2, false, false},
        {"sha1", 0, 8, 1, false, false},      {"sha2", 0, 12, 1, false, false},
        {"sha512", 0, 12, 2, false, false},   {"crc32", 0, 16, 1, false, false},
        {"lse", 0, 20, 2, false, false},      {"rdm", 0, 28, 1, false, false},
        {"sha3", 0, 32, 1, false, false},     {"sm4", 0, 40, 1, false, false},
        {"dotprod", 0, 44, 1, false, false},  {"fhm", 0, 48, 1, false, false},
        {"rng", 0, 60, 1, false, false},      {"jscvt", 1, 12, 1, false, false},
        {"fcma", 1, 16, 1, false, false},     {"lrcpc", 1, 20, 1, false, false},
        {"bfloat16", 1, 44, 1, false, false}, {"i8mm", 1, 52, 1, false, false},
    };
    return table;
}

std::vector<std::string_view> cpu_feature_names(const triple& target) {
    std::vector<std::string_view> names;
    if (target.arch == arch::aarch64) {
        for (const aarch64_cpu_feature& f : aarch64_cpu_features()) {
            names.push_back(f.name);
        }
    } else {
        for (const cpu_feature& f : cpu_features()) {
            names.push_back(f.name);
        }
    }
    return names;
}

std::string_view spelling(binary_op op) {
    switch (op) {
    case binary_op::add:
        return "+";
    case binary_op::sub:
        return "-";
    case binary_op::mul:
        return "*";
    case binary_op::add_wrap:
        return "+%";
    case binary_op::sub_wrap:
        return "-%";
    case binary_op::mul_wrap:
        return "*%";
    case binary_op::div:
        return "/";
    case binary_op::rem:
        return "%";
    case binary_op::shl:
        return "<<";
    case binary_op::shr:
        return ">>";
    case binary_op::bit_and:
        return "&";
    case binary_op::bit_or:
        return "|";
    case binary_op::bit_xor:
        return "~";
    case binary_op::eq:
        return "==";
    case binary_op::ne:
        return "!=";
    case binary_op::lt:
        return "<";
    case binary_op::le:
        return "<=";
    case binary_op::gt:
        return ">";
    case binary_op::ge:
        return ">=";
    case binary_op::logical_and:
        return "&&";
    case binary_op::logical_or:
        return "||";
    }
    ALPINE_UNREACHABLE("bad binary operator");
}

bool is_comparison(binary_op op) {
    switch (op) {
    case binary_op::eq:
    case binary_op::ne:
    case binary_op::lt:
    case binary_op::le:
    case binary_op::gt:
    case binary_op::ge:
        return true;
    default:
        return false;
    }
}

module::module(std::string_view name, triple target) :target_(target),
    types_(target.pointer_bits()) {
    name_ = arena_.copy_string(name);
}

const type* type_table::enumeration(enum_decl* decl, const type* backing) {
    auto [it, inserted] = enums_.try_emplace(decl, nullptr);
    if (inserted) {
        type* t = make(type_kind::enumeration);
        t->enum_ = decl;
        t->element_ = backing;
        it->second = t;
    }
    return it->second;
}

} // namespace alpine::hil
