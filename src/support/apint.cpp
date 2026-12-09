#include "alpine/support/apint.hpp"

#include <algorithm>
#include <bit>

namespace alpine {

namespace {

/// Full 64x64 -> 128 bit multiply without compiler extensions.
u64 multiply_wide(u64 a, u64 b, u64& high) {
    u64 a_lo = a & 0xffffffffu;
    u64 a_hi = a >> 32;
    u64 b_lo = b & 0xffffffffu;
    u64 b_hi = b >> 32;
    u64 lo_lo = a_lo * b_lo;
    u64 hi_lo = a_hi * b_lo;
    u64 lo_hi = a_lo * b_hi;
    u64 hi_hi = a_hi * b_hi;
    u64 cross = (lo_lo >> 32) + (hi_lo & 0xffffffffu) + lo_hi;
    high = hi_hi + (hi_lo >> 32) + (cross >> 32);
    return (cross << 32) | (lo_lo & 0xffffffffu);
}

int digit_value(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

} // namespace

apint::apint(u32 width, u64 value) : width_(width) {
    ALPINE_ASSERT(width >= 1);
    if (is_inline()) {
        inline_ = value;
    } else {
        heap_.assign(words_for(width), 0);
        heap_[0] = value;
    }
    clear_unused_bits();
}

apint apint::all_ones(u32 width) {
    apint result(width, 0);
    u64* words = result.data();
    for (usize i = 0; i < result.word_count(); ++i) {
        words[i] = ~u64{0};
    }
    result.clear_unused_bits();
    return result;
}

apint apint::signed_min(u32 width) {
    apint result(width, 0);
    result.set_bit(width - 1, true);
    return result;
}

apint apint::signed_max(u32 width) {
    apint result = all_ones(width);
    result.set_bit(width - 1, false);
    return result;
}

apint apint::from_i64(u32 width, i64 value) {
    if (width <= 64) {
        return {width, static_cast<u64>(value)};
    }
    return apint(64, static_cast<u64>(value)).sext(width);
}

apint apint::from_words(u32 width, std::span<const u64> words) {
    apint result(width, 0);
    u64* out = result.data();
    usize count = std::min(words.size(), result.word_count());
    for (usize i = 0; i < count; ++i) {
        out[i] = words[i];
    }
    result.clear_unused_bits();
    return result;
}

std::optional<apint> apint::parse(std::string_view text, u32 width, unsigned radix) {
    bool negative = false;
    if (!text.empty() && text.front() == '-') {
        negative = true;
        text.remove_prefix(1);
    }
    if (text.empty()) {
        return std::nullopt;
    }
    // Accumulate with headroom so overflow is detected before bits are lost.
    u32 work_width = width + 8;
    apint value(work_width, 0);
    for (char c : text) {
        if (c == '_') {
            continue;
        }
        int digit = digit_value(c);
        if (digit < 0 || static_cast<unsigned>(digit) >= radix) {
            return std::nullopt;
        }
        value.multiply_add_small(radix, static_cast<u32>(digit));
        if (value.active_bits() > width) {
            return std::nullopt;
        }
    }
    if (negative) {
        // The magnitude may be at most 2^(width - 1).
        if (value.ugt(signed_min(width).zext(work_width))) {
            return std::nullopt;
        }
        return value.trunc(width).neg();
    }
    return value.trunc(width);
}

bool apint::bit(u32 index) const {
    ALPINE_ASSERT(index < width_);
    return ((data()[index / 64] >> (index % 64)) & 1) != 0;
}

void apint::set_bit(u32 index, bool value) {
    ALPINE_ASSERT(index < width_);
    u64 mask = u64{1} << (index % 64);
    if (value) {
        data()[index / 64] |= mask;
    } else {
        data()[index / 64] &= ~mask;
    }
}

bool apint::is_zero() const {
    return std::ranges::all_of(words(), [](u64 w) { return w == 0; });
}

bool apint::is_one() const {
    std::span<const u64> w = words();
    return w[0] == 1 && std::all_of(w.begin() + 1, w.end(), [](u64 x) { return x == 0; });
}

bool apint::is_all_ones() const {
    return *this == all_ones(width_);
}
bool apint::is_signed_min() const {
    return *this == signed_min(width_);
}
bool apint::is_signed_max() const {
    return *this == signed_max(width_);
}
bool apint::is_power_of_two() const {
    return popcount() == 1;
}

u32 apint::count_leading_zeros() const {
    std::span<const u64> w = words();
    u32 unused = static_cast<u32>(w.size() * 64 - width_);
    u32 count = 0;
    for (usize i = w.size(); i-- > 0;) {
        if (w[i] != 0) {
            count += static_cast<u32>(std::countl_zero(w[i]));
            return count - unused;
        }
        count += 64;
    }
    return width_;
}

u32 apint::count_trailing_zeros() const {
    std::span<const u64> w = words();
    u32 count = 0;
    for (u64 word : w) {
        if (word != 0) {
            return std::min(count + static_cast<u32>(std::countr_zero(word)), width_);
        }
        count += 64;
    }
    return width_;
}

u32 apint::popcount() const {
    u32 count = 0;
    for (u64 word : words()) {
        count += static_cast<u32>(std::popcount(word));
    }
    return count;
}

i64 apint::low_i64() const {
    if (width_ >= 64) {
        return static_cast<i64>(data()[0]);
    }
    return static_cast<i64>(sext(64).data()[0]);
}

bool apint::fits_i64() const {
    if (width_ <= 64) {
        return true;
    }
    return *this == sext_or_trunc(64).sext(width_);
}

apint apint::add(const apint& rhs) const {
    ALPINE_ASSERT(width_ == rhs.width_);
    apint result(width_, 0);
    const u64* a = data();
    const u64* b = rhs.data();
    u64* r = result.data();
    u64 carry = 0;
    for (usize i = 0; i < word_count(); ++i) {
        u64 sum = a[i] + b[i];
        u64 carry_out = sum < a[i] ? 1 : 0;
        r[i] = sum + carry;
        carry_out += r[i] < sum ? 1 : 0;
        carry = carry_out;
    }
    result.clear_unused_bits();
    return result;
}

apint apint::sub(const apint& rhs) const {
    return add(rhs.neg());
}

apint apint::mul(const apint& rhs) const {
    ALPINE_ASSERT(width_ == rhs.width_);
    if (is_inline()) {
        return {width_, inline_ * rhs.inline_};
    }
    usize n = word_count();
    apint result(width_, 0);
    const u64* a = data();
    const u64* b = rhs.data();
    u64* r = result.data();
    for (usize i = 0; i < n; ++i) {
        if (a[i] == 0) {
            continue;
        }
        u64 carry = 0;
        for (usize j = 0; i + j < n; ++j) {
            u64 high = 0;
            u64 low = multiply_wide(a[i], b[j], high);
            low += carry;
            high += low < carry ? 1 : 0;
            u64 before = r[i + j];
            r[i + j] = before + low;
            high += r[i + j] < before ? 1 : 0;
            carry = high;
        }
    }
    result.clear_unused_bits();
    return result;
}

apint apint::udiv(const apint& rhs) const {
    ALPINE_ASSERT(width_ == rhs.width_ && !rhs.is_zero());
    if (is_inline()) {
        return {width_, inline_ / rhs.inline_};
    }
    apint quotient(width_, 0);
    apint remainder(width_, 0);
    for (u32 i = width_; i-- > 0;) {
        remainder = remainder.shl(1);
        remainder.set_bit(0, bit(i));
        if (remainder.uge(rhs)) {
            remainder = remainder.sub(rhs);
            quotient.set_bit(i, true);
        }
    }
    return quotient;
}

apint apint::urem(const apint& rhs) const {
    ALPINE_ASSERT(width_ == rhs.width_ && !rhs.is_zero());
    if (is_inline()) {
        return {width_, inline_ % rhs.inline_};
    }
    return sub(udiv(rhs).mul(rhs));
}

apint apint::sdiv(const apint& rhs) const {
    bool negate = is_negative() != rhs.is_negative();
    apint lhs_abs = is_negative() ? neg() : *this;
    apint rhs_abs = rhs.is_negative() ? rhs.neg() : rhs;
    apint quotient = lhs_abs.udiv(rhs_abs);
    return negate ? quotient.neg() : quotient;
}

apint apint::srem(const apint& rhs) const {
    apint lhs_abs = is_negative() ? neg() : *this;
    apint rhs_abs = rhs.is_negative() ? rhs.neg() : rhs;
    apint remainder = lhs_abs.urem(rhs_abs);
    return is_negative() ? remainder.neg() : remainder;
}

apint apint::neg() const {
    return bit_not().add(one(width_));
}

apint apint::bit_not() const {
    apint result = *this;
    u64* r = result.data();
    for (usize i = 0; i < word_count(); ++i) {
        r[i] = ~r[i];
    }
    result.clear_unused_bits();
    return result;
}

apint apint::bit_and(const apint& rhs) const {
    ALPINE_ASSERT(width_ == rhs.width_);
    apint result = *this;
    for (usize i = 0; i < word_count(); ++i) {
        result.data()[i] &= rhs.data()[i];
    }
    return result;
}

apint apint::bit_or(const apint& rhs) const {
    ALPINE_ASSERT(width_ == rhs.width_);
    apint result = *this;
    for (usize i = 0; i < word_count(); ++i) {
        result.data()[i] |= rhs.data()[i];
    }
    return result;
}

apint apint::bit_xor(const apint& rhs) const {
    ALPINE_ASSERT(width_ == rhs.width_);
    apint result = *this;
    for (usize i = 0; i < word_count(); ++i) {
        result.data()[i] ^= rhs.data()[i];
    }
    return result;
}

apint apint::shl(u32 amount) const {
    if (amount >= width_) {
        return zero(width_);
    }
    apint result(width_, 0);
    usize n = word_count();
    usize word_shift = amount / 64;
    u32 bit_shift = amount % 64;
    const u64* a = data();
    u64* r = result.data();
    for (usize i = n; i-- > word_shift;) {
        u64 value = a[i - word_shift] << bit_shift;
        if (bit_shift != 0 && i - word_shift > 0) {
            value |= a[i - word_shift - 1] >> (64 - bit_shift);
        }
        r[i] = value;
    }
    result.clear_unused_bits();
    return result;
}

apint apint::lshr(u32 amount) const {
    if (amount >= width_) {
        return zero(width_);
    }
    apint result(width_, 0);
    usize n = word_count();
    usize word_shift = amount / 64;
    u32 bit_shift = amount % 64;
    const u64* a = data();
    u64* r = result.data();
    for (usize i = 0; i + word_shift < n; ++i) {
        u64 value = a[i + word_shift] >> bit_shift;
        if (bit_shift != 0 && i + word_shift + 1 < n) {
            value |= a[i + word_shift + 1] << (64 - bit_shift);
        }
        r[i] = value;
    }
    return result;
}

apint apint::ashr(u32 amount) const {
    if (!is_negative()) {
        return lshr(amount);
    }
    if (amount >= width_) {
        return all_ones(width_);
    }
    apint shifted = lshr(amount);
    apint fill = all_ones(width_).shl(width_ - amount);
    return shifted.bit_or(fill);
}

bool apint::add_overflows_unsigned(const apint& rhs) const {
    return add(rhs).ult(*this);
}

bool apint::add_overflows_signed(const apint& rhs) const {
    apint result = add(rhs);
    return is_negative() == rhs.is_negative() && result.is_negative() != is_negative();
}

bool apint::sub_overflows_unsigned(const apint& rhs) const {
    return ult(rhs);
}

bool apint::sub_overflows_signed(const apint& rhs) const {
    apint result = sub(rhs);
    return is_negative() != rhs.is_negative() && result.is_negative() != is_negative();
}

bool apint::mul_overflows_unsigned(const apint& rhs) const {
    u32 wide = width_ * 2;
    apint product = zext(wide).mul(rhs.zext(wide));
    return product.active_bits() > width_;
}

bool apint::mul_overflows_signed(const apint& rhs) const {
    u32 wide = width_ * 2;
    apint product = sext(wide).mul(rhs.sext(wide));
    return !(product.trunc(width_).sext(wide) == product);
}

bool apint::shl_overflows_unsigned(u32 amount) const {
    if (amount >= width_) {
        return !is_zero();
    }
    return count_leading_zeros() < amount;
}

bool apint::shl_overflows_signed(u32 amount) const {
    if (amount >= width_) {
        return !is_zero();
    }
    return !(shl(amount).ashr(amount) == *this);
}

apint apint::trunc(u32 width) const {
    ALPINE_ASSERT(width <= width_);
    return from_words(width, words());
}

apint apint::zext(u32 width) const {
    ALPINE_ASSERT(width >= width_);
    return from_words(width, words());
}

apint apint::sext(u32 width) const {
    ALPINE_ASSERT(width >= width_);
    apint result = zext(width);
    if (is_negative()) {
        apint fill = all_ones(width).shl(width_);
        result = result.bit_or(fill);
    }
    return result;
}

apint apint::zext_or_trunc(u32 width) const {
    return width >= width_ ? zext(width) : trunc(width);
}

apint apint::sext_or_trunc(u32 width) const {
    return width >= width_ ? sext(width) : trunc(width);
}

bool apint::eq(const apint& rhs) const {
    ALPINE_ASSERT(width_ == rhs.width_);
    return std::ranges::equal(words(), rhs.words());
}

bool apint::ult(const apint& rhs) const {
    ALPINE_ASSERT(width_ == rhs.width_);
    for (usize i = word_count(); i-- > 0;) {
        if (data()[i] != rhs.data()[i]) {
            return data()[i] < rhs.data()[i];
        }
    }
    return false;
}

bool apint::slt(const apint& rhs) const {
    bool lhs_negative = is_negative();
    bool rhs_negative = rhs.is_negative();
    if (lhs_negative != rhs_negative) {
        return lhs_negative;
    }
    return ult(rhs);
}

std::string apint::to_string(unsigned radix, bool is_signed) const {
    ALPINE_ASSERT(radix == 2 || radix == 8 || radix == 10 || radix == 16);
    apint value = *this;
    bool negative = is_signed && is_negative();
    if (negative) {
        value = value.neg();
    }
    std::string digits;
    if (value.is_zero()) {
        digits = "0";
    }
    if (radix == 10) {
        while (!value.is_zero()) {
            u32 chunk = value.divide_small(1'000'000'000);
            bool more = !value.is_zero();
            for (int i = 0; i < 9 && (more || chunk != 0); ++i) {
                digits.push_back(static_cast<char>('0' + chunk % 10));
                chunk /= 10;
            }
        }
    } else {
        u32 bits_per_digit = radix == 2 ? 1 : (radix == 8 ? 3 : 4);
        while (!value.is_zero()) {
            u64 digit = value.low_u64() & (radix - 1);
            digits.push_back("0123456789abcdef"[digit]);
            value = value.lshr(bits_per_digit);
        }
    }
    if (negative) {
        digits.push_back('-');
    }
    std::ranges::reverse(digits);
    return digits;
}

u64 apint::hash() const {
    u64 h = 0xcbf29ce484222325ull ^ width_;
    for (u64 word : words()) {
        h ^= word;
        h *= 0x100000001b3ull;
        h ^= h >> 29;
    }
    return h;
}

void apint::clear_unused_bits() {
    u32 used = width_ % 64;
    if (used != 0) {
        data()[word_count() - 1] &= (u64{1} << used) - 1;
    }
}

u32 apint::divide_small(u32 divisor) {
    u64* w = data();
    u64 remainder = 0;
    for (usize i = word_count(); i-- > 0;) {
        u64 high = (remainder << 32) | (w[i] >> 32);
        u64 q_high = high / divisor;
        remainder = high % divisor;
        u64 low = (remainder << 32) | (w[i] & 0xffffffffu);
        u64 q_low = low / divisor;
        remainder = low % divisor;
        w[i] = (q_high << 32) | q_low;
    }
    return static_cast<u32>(remainder);
}

void apint::multiply_add_small(u32 factor, u32 addend) {
    u64* w = data();
    u64 carry = addend;
    for (usize i = 0; i < word_count(); ++i) {
        u64 low = (w[i] & 0xffffffffu) * factor + carry;
        carry = low >> 32;
        u64 high = (w[i] >> 32) * factor + carry;
        carry = high >> 32;
        w[i] = (high << 32) | (low & 0xffffffffu);
    }
    clear_unused_bits();
}

} // namespace alpine
