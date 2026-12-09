#include "alpine/support/arena.hpp"

#include <algorithm>

namespace alpine {

arena::~arena() {
    for (auto it = destructors_.rbegin(); it != destructors_.rend(); ++it) {
        it->destroy(it->object);
    }
}

void* arena::allocate(usize size, usize alignment) {
    ALPINE_ASSERT(alignment != 0 && (alignment & (alignment - 1)) == 0);
    auto address = reinterpret_cast<std::uintptr_t>(cursor_);
    std::uintptr_t aligned = (address + alignment - 1) & ~(std::uintptr_t{alignment} - 1);
    if (cursor_ == nullptr || aligned + size > reinterpret_cast<std::uintptr_t>(end_)) {
        usize needed = size + alignment;
        usize chunk = std::max(chunk_size_, needed);
        chunks_.push_back(std::make_unique<std::byte[]>(chunk));
        cursor_ = chunks_.back().get();
        end_ = cursor_ + chunk;
        address = reinterpret_cast<std::uintptr_t>(cursor_);
        aligned = (address + alignment - 1) & ~(std::uintptr_t{alignment} - 1);
    }
    cursor_ = reinterpret_cast<std::byte*>(aligned + size);
    bytes_allocated_ += size;
    return reinterpret_cast<void*>(aligned);
}

std::string_view arena::copy_string(std::string_view text) {
    if (text.empty()) {
        return {};
    }
    auto* memory = static_cast<char*>(allocate(text.size(), 1));
    std::memcpy(memory, text.data(), text.size());
    return {memory, text.size()};
}

} // namespace alpine
