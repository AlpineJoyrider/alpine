#pragma once

#include "alpine/lil/type.hpp"
#include "alpine/target/triple.hpp"

#include <vector>

namespace alpine::lil {

/// Size and alignment rules for a target.
///
/// Integers occupy their width rounded up to whole bytes, aligned to the next power of two
/// of that byte count (at most 16), with the size rounded up to the alignment. For example
/// i5 is 1 byte, i24 is 4 bytes and i80 is 16 bytes.
class data_layout {
public:
    data_layout() = default;
    explicit data_layout(const triple& target)
        : pointer_bits_(target.pointer_bits()), big_endian_(target.big_endian()),
          wide_integer_align_(target.arch == arch::x86_64 ? 8 : 16) {}

    [[nodiscard]] u32 pointer_bits() const { return pointer_bits_; }
    [[nodiscard]] u32 pointer_bytes() const { return pointer_bits_ / 8; }
    [[nodiscard]] bool big_endian() const { return big_endian_; }

    /// Bytes a load or store of t touches: the width in whole bytes, without padding.
    [[nodiscard]] u64 store_size(const type* t) const;
    /// Distance between consecutive array elements of type t.
    [[nodiscard]] u64 alloc_size(const type* t) const;
    [[nodiscard]] u64 alignment(const type* t) const;
    /// Byte offset of each field of a struct type.
    [[nodiscard]] std::vector<u64> field_offsets(const type* t) const;

private:
    u32 pointer_bits_ = 64;
    bool big_endian_ = false;
    /// Alignment of integers wider than 128 bits, as C gives _BitInt(N): 8 on x86-64, whose
    /// psABI makes them arrays of 64-bit limbs, and 16 elsewhere.
    u64 wide_integer_align_ = 16;
};

} // namespace alpine::lil
