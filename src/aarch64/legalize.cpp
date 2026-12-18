// Vector legalization for the AArch64 backend.
//
// The backend keeps 128-bit vectors in the q registers and selects Advanced SIMD (NEON)
// instructions for them. A vector of N i1 lanes is a mask of N lanes of 128/N bits, each all
// ones or all zeros, which is what the NEON compares produce (and the same form as on x86-64).
// Operations on legal vectors that NEON has no instruction for (division, 64-bit
// multiplication, conversions that change the lane width) are rewritten here, before
// instruction selection, into one scalar operation per lane. Masks in memory are packed one
// bit a lane, so their loads and stores become an integer load or store and lane moves.

#include "alpine/aarch64/codegen.hpp"
#include "alpine/codegen/codegen.hpp"

#include <vector>

namespace alpine::aarch64 {

u32 lane_bits(const lil::type* t) {
    if (t->element()->is_bool()) {
        return static_cast<u32>(128 / t->count());
    }
    return t->element()->is_pointer() ? 64 : t->element()->scalar_bits();
}

bool is_legal_vector(const lil::type* t) {
    if (!t->is_vector()) {
        return false;
    }
    const lil::type* e = t->element();
    if (e->is_bool()) {
        usize n = t->count();
        return n == 2 || n == 4 || n == 8 || n == 16;
    }
    u32 bits = e->is_pointer() ? 64 : e->scalar_bits();
    bool lane = (e->is_integer() && (bits == 8 || bits == 16 || bits == 32 || bits == 64)) ||
                (e->is_float() && (bits == 32 || bits == 64)) || e->is_pointer();
    return lane && bits * t->count() == 128;
}

namespace {

bool is_mask(const lil::type* t) {
    return t->is_vector() && t->element()->is_bool();
}

bool native_cast(const lil::instruction& i) {
    const lil::type* from = i.operand(0)->ty();
    const lil::type* to = i.ty();
    if (!from->is_vector() || !to->is_vector()) {
        return false; // bitcasts between vectors and scalars
    }
    const lil::type* fe = from->element();
    const lil::type* te = to->element();
    bool same_width = lane_bits(from) == lane_bits(to);
    switch (i.op()) {
    case lil::opcode::bitcast:
        return !fe->is_bool() && !te->is_bool();
    case lil::opcode::sitofp:
    case lil::opcode::uitofp:
        return fe->is_integer() && !fe->is_bool() && te->is_float() && same_width;
    case lil::opcode::fptosi:
    case lil::opcode::fptoui:
        return fe->is_float() && te->is_integer() && !te->is_bool() && same_width;
    case lil::opcode::sext:
    case lil::opcode::zext:
        // A mask widened to lanes of its own width.
        return fe->is_bool() && te->is_integer() && same_width;
    case lil::opcode::trunc:
        // Lanes to a mask of the same lanes: their lowest bit.
        return te->is_bool() && fe->is_integer() && same_width;
    default:
        return false;
    }
}

/// Whether instruction selection handles i on its own (as opposed to lane by lane).
bool selects_natively(const lil::instruction& i) {
    bool vectors = i.ty()->is_vector();
    for (usize n = 0; n < i.operand_count(); ++n) {
        vectors = vectors || i.operand(n)->ty()->is_vector();
    }
    if (!vectors) {
        return true;
    }
    switch (lil::category(i.op())) {
    case lil::opcode_category::int_binary: {
        bool mask = is_mask(i.ty());
        switch (i.op()) {
        case lil::opcode::and_:
        case lil::opcode::or_:
        case lil::opcode::xor_:
            return true;
        case lil::opcode::add:
        case lil::opcode::sub:
        case lil::opcode::shl:
        case lil::opcode::lshr:
        case lil::opcode::ashr:
            return !mask;
        case lil::opcode::mul:
            return !mask && lane_bits(i.ty()) <= 32;
        default:
            return false; // division and remainders
        }
    }
    case lil::opcode_category::float_binary:
        return i.op() != lil::opcode::frem;
    case lil::opcode_category::int_compare:
        return !is_mask(i.operand(0)->ty());
    case lil::opcode_category::cast:
        return native_cast(i);
    default:
        return true;
    }
}

/// Whether i is element-wise and can go lane by lane.
bool scalarizable(const lil::instruction& i) {
    switch (lil::category(i.op())) {
    case lil::opcode_category::int_binary:
    case lil::opcode_category::float_binary:
    case lil::opcode_category::float_unary:
    case lil::opcode_category::int_compare:
    case lil::opcode_category::float_compare:
    case lil::opcode_category::select:
        return i.operand(0)->ty()->is_vector() || i.ty()->is_vector();
    case lil::opcode_category::cast:
        return i.ty()->is_vector() && i.operand(0)->ty()->is_vector() &&
               i.ty()->count() == i.operand(0)->ty()->count();
    default:
        return false;
    }
}

} // namespace

usize legalize_vectors(lil::module& m) {
    usize rewritten = 0;
    for (lil::function* f : m.functions()) {
        std::vector<lil::instruction*> lanes;
        for (lil::basic_block& block : f->blocks()) {
            for (lil::instruction& i : block.instructions()) {
                if (scalarizable(i) && !selects_natively(i)) {
                    lanes.push_back(&i);
                }
            }
        }
        for (lil::instruction* i : lanes) {
            codegen::scalarize_lanes(m, *i);
        }
        rewritten += lanes.size();
    }
    return rewritten + codegen::legalize_mask_memory(m);
}

} // namespace alpine::aarch64
