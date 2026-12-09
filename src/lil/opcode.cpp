#include "alpine/lil/opcode.hpp"

#include <array>

namespace alpine::lil {

namespace {

struct opcode_info {
    std::string_view text;
    opcode_category category;
};

constexpr opcode_info opcode_table[] = {
#define ALPINE_X(name, text, category) {text, opcode_category::category},
    ALPINE_LIL_OPCODES(ALPINE_X)
#undef ALPINE_X
};

constexpr std::array<std::string_view, 10> int_predicate_names{"eq",  "ne",  "ult", "ule", "ugt",
                                                               "uge", "slt", "sle", "sgt", "sge"};
constexpr std::array<std::string_view, 14> float_predicate_names{"oeq", "one", "olt", "ole", "ogt",
                                                                 "oge", "ord", "ueq", "une", "ult",
                                                                 "ule", "ugt", "uge", "uno"};

constexpr u16 fast_math_flags =
    flag::reassoc | flag::nnan | flag::ninf | flag::nsz | flag::arcp | flag::contract;

} // namespace

std::string_view opcode_name(opcode op) {
    return opcode_table[static_cast<usize>(op)].text;
}

opcode_category category(opcode op) {
    return opcode_table[static_cast<usize>(op)].category;
}

std::optional<opcode> parse_opcode(std::string_view text) {
    for (usize i = 0; i < std::size(opcode_table); ++i) {
        if (opcode_table[i].text == text) {
            return static_cast<opcode>(i);
        }
    }
    return std::nullopt;
}

u16 allowed_flags(opcode op) {
    switch (op) {
    case opcode::add:
    case opcode::sub:
    case opcode::mul:
    case opcode::shl:
        return flag::nsw | flag::nuw;
    case opcode::udiv:
    case opcode::sdiv:
    case opcode::lshr:
    case opcode::ashr:
        return flag::exact;
    case opcode::ptradd:
        return flag::inbounds;
    case opcode::load:
    case opcode::store:
        return flag::volatile_;
    case opcode::call:
        return flag::tail | fast_math_flags;
    case opcode::fcmp:
        return fast_math_flags;
    default:
        break;
    }
    if (category(op) == opcode_category::float_binary ||
        category(op) == opcode_category::float_unary) {
        return fast_math_flags;
    }
    return 0;
}

std::string_view predicate_name(int_predicate p) {
    return int_predicate_names[static_cast<usize>(p)];
}

std::string_view predicate_name(float_predicate p) {
    return float_predicate_names[static_cast<usize>(p)];
}

std::optional<int_predicate> parse_int_predicate(std::string_view text) {
    for (usize i = 0; i < int_predicate_names.size(); ++i) {
        if (int_predicate_names[i] == text) {
            return static_cast<int_predicate>(i);
        }
    }
    return std::nullopt;
}

std::optional<float_predicate> parse_float_predicate(std::string_view text) {
    for (usize i = 0; i < float_predicate_names.size(); ++i) {
        if (float_predicate_names[i] == text) {
            return static_cast<float_predicate>(i);
        }
    }
    return std::nullopt;
}

} // namespace alpine::lil
