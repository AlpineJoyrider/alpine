#pragma once

#include "alpine/support/common.hpp"

#include <cstring>
#include <memory>
#include <new>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace alpine {

/// A bump allocator. Memory is released all at once when the arena is destroyed.
/// Objects with non-trivial destructors are destroyed in reverse order of creation.
class arena {
public:
    explicit arena(usize chunk_size = 64 * 1024) : chunk_size_(chunk_size) {}
    arena(const arena&) = delete;
    arena& operator=(const arena&) = delete;
    ~arena();

    [[nodiscard]] void* allocate(usize size, usize alignment);

    template <typename T, typename... Args>
    T* make(Args&&... args) {
        void* memory = allocate(sizeof(T), alignof(T));
        T* object = ::new (memory) T(std::forward<Args>(args)...);
        if constexpr (!std::is_trivially_destructible_v<T>) {
            destructors_.push_back({object, [](void* p) { static_cast<T*>(p)->~T(); }});
        }
        return object;
    }

    /// Allocates an uninitialized array of trivially destructible elements.
    template <typename T>
    std::span<T> allocate_array(usize count) {
        static_assert(std::is_trivially_destructible_v<T>);
        if (count == 0) {
            return {};
        }
        T* memory = static_cast<T*>(allocate(sizeof(T) * count, alignof(T)));
        for (usize i = 0; i < count; ++i) {
            ::new (memory + i) T();
        }
        return {memory, count};
    }

    template <typename T>
    std::span<T> copy_array(std::span<const T> source) {
        std::span<T> result = allocate_array<T>(source.size());
        for (usize i = 0; i < source.size(); ++i) {
            result[i] = source[i];
        }
        return result;
    }

    std::string_view copy_string(std::string_view text);

    [[nodiscard]] usize bytes_allocated() const { return bytes_allocated_; }

private:
    struct destructor_entry {
        void* object;
        void (*destroy)(void*);
    };

    usize chunk_size_;
    std::vector<std::unique_ptr<std::byte[]>> chunks_;
    std::byte* cursor_ = nullptr;
    std::byte* end_ = nullptr;
    usize bytes_allocated_ = 0;
    std::vector<destructor_entry> destructors_;
};

} // namespace alpine
