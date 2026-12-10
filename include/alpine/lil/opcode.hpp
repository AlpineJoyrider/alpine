#pragma once

#include "alpine/support/common.hpp"

#include <optional>
#include <string_view>

namespace alpine::lil {

/// Every LIL opcode: X(enumerator, text, category).
#define ALPINE_LIL_OPCODES(X)                                                                      \
    X(add, "add", int_binary)                                                                      \
    X(sub, "sub", int_binary)                                                                      \
    X(mul, "mul", int_binary)                                                                      \
    X(udiv, "udiv", int_binary)                                                                    \
    X(sdiv, "sdiv", int_binary)                                                                    \
    X(urem, "urem", int_binary)                                                                    \
    X(srem, "srem", int_binary)                                                                    \
    X(shl, "shl", int_binary)                                                                      \
    X(lshr, "lshr", int_binary)                                                                    \
    X(ashr, "ashr", int_binary)                                                                    \
    X(and_, "and", int_binary)                                                                     \
    X(or_, "or", int_binary)                                                                       \
    X(xor_, "xor", int_binary)                                                                     \
    X(fadd, "fadd", float_binary)                                                                  \
    X(fsub, "fsub", float_binary)                                                                  \
    X(fmul, "fmul", float_binary)                                                                  \
    X(fdiv, "fdiv", float_binary)                                                                  \
    X(frem, "frem", float_binary)                                                                  \
    X(fneg, "fneg", float_unary)                                                                   \
    X(icmp, "icmp", int_compare)                                                                   \
    X(fcmp, "fcmp", float_compare)                                                                 \
    X(trunc, "trunc", cast)                                                                        \
    X(zext, "zext", cast)                                                                          \
    X(sext, "sext", cast)                                                                          \
    X(fptrunc, "fptrunc", cast)                                                                    \
    X(fpext, "fpext", cast)                                                                        \
    X(fptoui, "fptoui", cast)                                                                      \
    X(fptosi, "fptosi", cast)                                                                      \
    X(uitofp, "uitofp", cast)                                                                      \
    X(sitofp, "sitofp", cast)                                                                      \
    X(ptrtoint, "ptrtoint", cast)                                                                  \
    X(inttoptr, "inttoptr", cast)                                                                  \
    X(bitcast, "bitcast", cast)                                                                    \
    X(select, "select", select)                                                                    \
    X(freeze, "freeze", freeze)                                                                    \
    X(extractelement, "extractelement", vector)                                                    \
    X(insertelement, "insertelement", vector)                                                      \
    X(shufflevector, "shufflevector", vector)                                                      \
    X(alloca, "alloca", memory)                                                                    \
    X(load, "load", memory)                                                                        \
    X(store, "store", memory)                                                                      \
    X(ptradd, "ptradd", memory)                                                                    \
    X(call, "call", call)                                                                          \
    X(ret, "ret", terminator)                                                                      \
    X(jmp, "jmp", terminator)                                                                      \
    X(br, "br", terminator)                                                                        \
    X(switch_, "switch", terminator)                                                               \
    X(unreachable, "unreachable", terminator)                                                      \
    X(trap, "trap", terminator)

enum class opcode : u8 {
#define ALPINE_X(name, text, category) name,
    ALPINE_LIL_OPCODES(ALPINE_X)
#undef ALPINE_X
};

enum class opcode_category : u8 {
    int_binary,
    float_binary,
    float_unary,
    int_compare,
    float_compare,
    cast,
    select,
    freeze,
    vector,
    memory,
    call,
    terminator,
};

[[nodiscard]] std::string_view opcode_name(opcode op);
[[nodiscard]] opcode_category category(opcode op);
[[nodiscard]] std::optional<opcode> parse_opcode(std::string_view text);
[[nodiscard]] inline bool is_terminator(opcode op) {
    return category(op) == opcode_category::terminator;
}

/// Instruction flags. Which flags are legal depends on the opcode.
namespace flag {
inline constexpr u16 nsw = 1 << 0;       ///< add, sub, mul, shl: signed overflow is poison.
inline constexpr u16 nuw = 1 << 1;       ///< add, sub, mul, shl: unsigned overflow is poison.
inline constexpr u16 exact = 1 << 2;     ///< udiv, sdiv, lshr, ashr: a nonzero remainder is poison.
inline constexpr u16 inbounds = 1 << 3;  ///< ptradd: leaving the allocation is poison.
inline constexpr u16 volatile_ = 1 << 4; ///< load, store: may not be removed or reordered.
inline constexpr u16 reassoc = 1 << 5;   ///< Float ops: may reassociate.
inline constexpr u16 nnan = 1 << 6;      ///< Float ops: NaN operands or results are poison.
inline constexpr u16 ninf = 1 << 7;      ///< Float ops: infinite operands or results are poison.
inline constexpr u16 nsz = 1 << 8;       ///< Float ops: the sign of zero does not matter.
inline constexpr u16 arcp = 1 << 9;      ///< Float ops: may use a reciprocal.
inline constexpr u16 contract = 1 << 10; ///< Float ops: may fuse, e.g. into fma.
inline constexpr u16 tail = 1 << 11;     ///< call: guaranteed tail call.
} // namespace flag

struct flag_name {
    u16 bit;
    std::string_view text;
};

/// Flag spellings in printing order.
inline constexpr flag_name flag_names[] = {
    {flag::nsw, "nsw"},
    {flag::nuw, "nuw"},
    {flag::exact, "exact"},
    {flag::inbounds, "inbounds"},
    {flag::volatile_, "volatile"},
    {flag::reassoc, "reassoc"},
    {flag::nnan, "nnan"},
    {flag::ninf, "ninf"},
    {flag::nsz, "nsz"},
    {flag::arcp, "arcp"},
    {flag::contract, "contract"},
    {flag::tail, "tail"},
};

/// Flags an opcode accepts.
[[nodiscard]] u16 allowed_flags(opcode op);

enum class int_predicate : u8 { eq, ne, ult, ule, ugt, uge, slt, sle, sgt, sge };
enum class float_predicate : u8 {
    oeq,
    one,
    olt,
    ole,
    ogt,
    oge,
    ord,
    ueq,
    une,
    ult,
    ule,
    ugt,
    uge,
    uno
};

[[nodiscard]] std::string_view predicate_name(int_predicate p);
[[nodiscard]] std::string_view predicate_name(float_predicate p);
[[nodiscard]] std::optional<int_predicate> parse_int_predicate(std::string_view text);
[[nodiscard]] std::optional<float_predicate> parse_float_predicate(std::string_view text);

} // namespace alpine::lil
