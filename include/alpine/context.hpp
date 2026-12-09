#pragma once

#include "alpine/lil/type.hpp"

namespace alpine {

/// Shared state for everything Alpine creates: uniqued types today, and later the thread pool,
/// target registry and options. A context must outlive every module created with it.
/// A context may be used from one thread at a time.
class context {
public:
    context() = default;
    context(const context&) = delete;
    context& operator=(const context&) = delete;

    [[nodiscard]] lil::type_table& lil_types() { return lil_types_; }

private:
    lil::type_table lil_types_;
};

} // namespace alpine
