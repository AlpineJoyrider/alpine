#pragma once

// Helpers for passes that reason about memory. Private to src/opt.

#include "alpine/opt/alias.hpp"

namespace alpine::opt::detail {

/// Whether i may change the bytes at loc: a store that may overlap them, or a call that may
/// access them.
[[nodiscard]] inline bool may_write(const lil::instruction& i, const memory_location& loc,
                                    const alias_analysis& aa) {
    switch (i.op()) {
    case lil::opcode::store:
        return aa.alias(alias_analysis::location_of(i), loc) != alias_result::no;
    case lil::opcode::call:
        return aa.call_may_access(i, loc);
    default:
        return false;
    }
}

/// Whether i may read the bytes at loc: a load that may overlap them, or a call that may
/// access them.
[[nodiscard]] inline bool may_read(const lil::instruction& i, const memory_location& loc,
                                   const alias_analysis& aa) {
    switch (i.op()) {
    case lil::opcode::load:
        return aa.alias(alias_analysis::location_of(i), loc) != alias_result::no;
    case lil::opcode::call:
        return aa.call_may_access(i, loc);
    default:
        return false;
    }
}

} // namespace alpine::opt::detail
