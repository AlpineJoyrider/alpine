#pragma once

#include "alpine/lil/ir.hpp"

#include <expected>
#include <functional>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace alpine::lil {

/// A runtime value: the bits of an integer, float or pointer, or poison. Aggregates hold their
/// bytes in memory order, with one poison flag per byte, since padding is usually poison.
struct rt_value {
    apint bits;
    bool poison = false;
    std::vector<u8> byte_poison; ///< Aggregates only: 1 for each byte that holds poison.
    std::vector<rt_value> lanes; ///< Vectors only: one value per lane (bits and poison unused).

    static rt_value of(const apint& v) { return {v, false, {}, {}}; }
    static rt_value poisoned(u32 width) { return {apint::zero(width), true, {}, {}}; }
};

struct interpreter_options {
    u64 max_steps = 100'000'000; ///< Instructions to execute before giving up.
    u64 max_memory = u64{1} << 30;
    u32 max_call_depth = 4096;
};

/// Executes LIL directly, checking for undefined behavior as it goes: out-of-bounds,
/// misaligned and use-after-free accesses, branching on poison, division by zero, and
/// reaching 'trap' or 'unreachable' all stop execution with an error.
///
/// Supports integers of any width, pointers, every float format, and vectors of them. f128
/// arithmetic runs the code generator's f128 runtime (float_runtime.lil) in a nested
/// interpreter, so it gives the same bits as compiled code.
class interpreter {
public:
    using external_function = std::function<std::expected<rt_value, std::string>(
        interpreter&, std::span<const rt_value>)>;

    explicit interpreter(const module& m, interpreter_options options = {});
    ~interpreter();
    interpreter(const interpreter&) = delete;
    interpreter& operator=(const interpreter&) = delete;

    /// Provides the behavior of an external function declaration.
    void register_external(std::string_view name, external_function fn);

    /// Calls f with the given arguments. Returns the result (a zero-width-1 value for void
    /// functions) or a description of the error that stopped execution.
    [[nodiscard]] std::expected<rt_value, std::string> call(const function& f,
                                                            std::span<const rt_value> args);

    [[nodiscard]] u64 address_of(const global_value& g) const;
    /// Reads bytes of live memory; fails if the range is not inside one allocation.
    [[nodiscard]] std::expected<std::vector<u8>, std::string> read_memory(u64 address,
                                                                          u64 size) const;
    [[nodiscard]] u64 steps_executed() const { return steps_; }

private:
    struct allocation;
    struct frame;
    struct f128_runtime;

    /// Calls alpine_rt_f128_<name> of the float runtime, parsed on first use.
    std::expected<apint, std::string> call_f128(std::string_view name, std::vector<rt_value> args);
    /// An f128 operation done as the code generator lowers it (lower_float_operations).
    std::expected<rt_value, std::string> compute_f128(const instruction& i, const type* t,
                                                      const type* from,
                                                      const std::vector<rt_value>& ops);

    /// call_signature: the call site's signature, which gives the types of a variadic
    /// function's extra arguments.
    std::expected<rt_value, std::string> run(const function& f, std::span<const rt_value> args,
                                             u32 depth, const type* call_signature = nullptr);
    /// @alpine.va_start: lays out the frame's variadic arguments as the SysV x86-64 C ABI
    /// does and fills the va_list at list.
    std::expected<rt_value, std::string> start_varargs(frame& fr, const rt_value& list);
    std::expected<rt_value, std::string> evaluate(frame& fr, const value* v);
    std::expected<rt_value, std::string> execute(frame& fr, const instruction& i, u32 depth);
    /// An element-wise operation on scalars: t is the result type, from the first operand's.
    std::expected<rt_value, std::string> compute(const instruction& i, const type* t,
                                                 const type* from,
                                                 const std::vector<rt_value>& ops);
    /// An element-wise operation, lane by lane for vectors.
    std::expected<rt_value, std::string> compute_lanes(const instruction& i,
                                                       const std::vector<rt_value>& ops);
    std::expected<rt_value, std::string> execute_vector(const instruction& i,
                                                        const std::vector<rt_value>& ops);

    u64 allocate(u64 size, u64 align, bool read_only, bool stack);
    std::expected<allocation*, std::string> find(u64 address, u64 size, bool for_write);
    std::expected<rt_value, std::string> load(const type* t, u64 address, u64 align);
    std::expected<void, std::string> store(const type* t, const rt_value& v, u64 address,
                                           u64 align);
    void write_bytes(allocation& a, u64 offset, const apint& bits, u64 size, bool poison);

    const module& module_;
    interpreter_options options_;
    std::map<u64, std::unique_ptr<allocation>> memory_;
    u64 next_address_ = 0x10000;
    u64 memory_used_ = 0;
    u64 steps_ = 0;
    std::unordered_map<const global_value*, u64> addresses_;
    std::unordered_map<u64, const function*> functions_by_address_;
    std::unordered_map<std::string, external_function> externals_;
    std::unique_ptr<f128_runtime> f128_;
};

} // namespace alpine::lil
