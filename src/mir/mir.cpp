#include "alpine/mir/mir.hpp"

namespace alpine::mir {

u32 module::symbol(std::string_view name) {
    auto [it, inserted] =
        symbol_index_.try_emplace(std::string(name), static_cast<u32>(symbols_.size()));
    if (inserted) {
        symbols_.emplace_back(name);
    }
    return it->second;
}

} // namespace alpine::mir
