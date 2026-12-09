#pragma once

#include "alpine/lil/ir.hpp"

#include <unordered_map>

namespace alpine::opt {

enum class alias_result : u8 {
    no,   ///< The locations never overlap.
    may,  ///< They might overlap.
    must, ///< They are the same bytes.
};

/// The bytes a load or store touches: size bytes from pointer. A size of 0 means unknown.
struct memory_location {
    const lil::value* pointer = nullptr;
    u64 size = 0;
};

/// A pointer as an object plus an offset: walks through ptradds.
struct decomposed_pointer {
    const lil::value* base = nullptr;
    i64 offset = 0;
    bool offset_known = true;
};

/// Basic alias analysis: decides from the pointers themselves, without types.
///
/// - Two pointers into the same object alias when their constant offset ranges overlap.
/// - Different allocas, globals and functions are different objects.
/// - An alloca never aliases an argument, because arguments exist before it does.
/// - An alloca whose address never escapes (it is only loaded from, stored to, offset and
///   compared) can only be reached through pointers derived from it, and no call touches it.
class alias_analysis {
public:
    explicit alias_analysis(const lil::function& f);

    [[nodiscard]] alias_result alias(const memory_location& a, const memory_location& b) const;
    /// Whether a call may read or write the location.
    [[nodiscard]] bool call_may_access(const lil::instruction& call,
                                       const memory_location& loc) const;
    /// Whether the address of an alloca may be seen by code that does not derive it from
    /// the alloca itself.
    [[nodiscard]] bool escapes(const lil::value* alloca) const;

    /// The location a load or store accesses.
    [[nodiscard]] static memory_location location_of(const lil::instruction& access);
    [[nodiscard]] static decomposed_pointer decompose(const lil::value* pointer);

private:
    std::unordered_map<const lil::value*, bool> escapes_;
};

} // namespace alpine::opt
