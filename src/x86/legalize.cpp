// Vector legalization for the x86-64 backend.
//
// The backend keeps 128-bit vectors in xmm registers and selects SSE2 instructions for them. A
// vector of N i1 lanes is a mask of N lanes of 128/N bits, each all ones or all zeros, which is
// what the SSE2 compares produce. Operations on legal vectors that SSE2 has no instruction for
// (division, 64-bit multiplication, most 64-bit compares, shifts by varying amounts) are
// rewritten here, before instruction selection, into one scalar operation per lane between
// extractelement and insertelement, which the selector does handle.
//
// With AVX2 (a module CPU of x86-64-v3 or later), 256-bit vectors are legal too, in ymm
// registers, for arithmetic, conversions between i32 and f32, memory and lane moves. Masks keep
// their 128-bit form, so compares, selects by a mask and mask conversions on 256-bit vectors
// are rewritten per lane; the vectorizers leave such loops at 128 bits.

#include "alpine/lil/builder.hpp"
#include "alpine/codegen/codegen.hpp"
#include "alpine/x86/codegen.hpp"

#include <vector>

namespace alpine::x86 {

namespace {

/// Bits per lane in an xmm register: the element's width, or 128/N for a mask.
u32 lane_bits(const lil::type* t) {
    if (t->element()->is_bool()) {
        return static_cast<u32>(128 / t->count());
    }
    return t->element()->is_pointer() ? 64 : t->element()->scalar_bits();
}

/// The constant every lane of v holds, if v is such a splat of integers.
const lil::constant_int* splat_of(const lil::value* v) {
    if (v->kind() != lil::value_kind::constant_vector) {
        return nullptr;
    }
    const auto* c = static_cast<const lil::constant_vector*>(v);
    const lil::value* first = c->element(0);
    if (first->kind() != lil::value_kind::constant_int) {
        return nullptr;
    }
    for (const lil::value* lane : c->elements()) {
        if (lane != first) {
            return nullptr;
        }
    }
    return static_cast<const lil::constant_int*>(first);
}

bool native_int_binary(const lil::instruction& i) {
    const lil::type* t = i.ty();
    u32 w = lane_bits(t);
    bool mask = t->element()->is_bool();
    switch (i.op()) {
    case lil::opcode::and_:
    case lil::opcode::or_:
    case lil::opcode::xor_:
        return true;
    case lil::opcode::add:
    case lil::opcode::sub:
        return !mask;
    case lil::opcode::mul:
        return !mask && (w == 16 || w == 32);
    case lil::opcode::shl:
    case lil::opcode::lshr:
    case lil::opcode::ashr: {
        const lil::constant_int* k = splat_of(i.operand(1));
        bool supported = i.op() == lil::opcode::ashr ? (w == 16 || w == 32) : w >= 16;
        return !mask && supported && k != nullptr && k->get().ult(apint(k->get().width(), w));
    }
    default:
        return false;
    }
}

/// Whether t is a 256-bit vector (whose lanes are twice as wide as a mask's).
bool ymm_vector(const lil::type* t) {
    return t->is_vector() && !t->element()->is_bool() && lane_bits(t) * t->count() == 256;
}

bool native_compare(const lil::instruction& i) {
    const lil::type* operand = i.operand(0)->ty();
    if (operand->element()->is_bool() || ymm_vector(operand)) {
        return false;
    }
    if (i.op() == lil::opcode::fcmp) {
        auto p = i.float_pred();
        return p != lil::float_predicate::one && p != lil::float_predicate::ueq;
    }
    u32 w = lane_bits(operand);
    if (w == 64) {
        auto p = i.int_pred();
        return p == lil::int_predicate::eq || p == lil::int_predicate::ne;
    }
    return true;
}

bool native_cast(const lil::instruction& i) {
    const lil::type* from = i.operand(0)->ty();
    const lil::type* to = i.ty();
    if (!from->is_vector() || !to->is_vector()) {
        return false; // bitcasts between vectors and scalars
    }
    const lil::type* fe = from->element();
    const lil::type* te = to->element();
    switch (i.op()) {
    case lil::opcode::bitcast:
        return !fe->is_bool() && !te->is_bool();
    case lil::opcode::sitofp:
        return fe->is_integer(32) && te->is_float() && te->scalar_bits() == 32;
    case lil::opcode::fptosi:
        return fe->is_float() && fe->scalar_bits() == 32 && te->is_integer(32);
    case lil::opcode::sext:
    case lil::opcode::zext:
        // A mask widened to lanes of its own width.
        return fe->is_bool() && te->is_integer() && te->scalar_bits() == lane_bits(from);
    case lil::opcode::trunc:
        // Lanes of 16 or 32 bits to a mask of the same lanes.
        return te->is_bool() && fe->is_integer() && fe->scalar_bits() == lane_bits(to) &&
               (fe->scalar_bits() == 16 || fe->scalar_bits() == 32);
    default:
        return false;
    }
}

/// Whether every vector type the instruction uses is legal.
bool legal_types(const lil::instruction& i, bool avx2) {
    if (i.ty()->is_vector() && !is_legal_vector(i.ty(), avx2)) {
        return false;
    }
    for (usize n = 0; n < i.operand_count(); ++n) {
        if (i.op() == lil::opcode::shufflevector && n == 2) {
            break; // the mask is a constant, read at selection
        }
        const lil::type* t = i.operand(n)->ty();
        if (t->is_vector() && !is_legal_vector(t, avx2)) {
            return false;
        }
    }
    return true;
}

/// An element-wise instruction on legal vectors that SSE2 cannot do in one go.
bool scalarizable(const lil::instruction& i, bool avx2) {
    if (!legal_types(i, avx2) || selects_natively(i, avx2)) {
        return false;
    }
    switch (lil::category(i.op())) {
    case lil::opcode_category::int_binary:
    case lil::opcode_category::float_binary:
    case lil::opcode_category::float_unary:
    case lil::opcode_category::int_compare:
    case lil::opcode_category::float_compare:
        return i.operand(0)->ty()->is_vector();
    case lil::opcode_category::select:
        return i.operand(0)->ty()->is_vector();
    case lil::opcode_category::cast:
        return i.ty()->is_vector() && i.operand(0)->ty()->is_vector() &&
               i.ty()->count() == i.operand(0)->ty()->count();
    default:
        return false;
    }
}

void scalarize(lil::module& m, lil::instruction& i) {
    lil::builder b(m);
    b.set_insert_point(&i);
    lil::type_table& types = m.types();
    const lil::type* result = i.ty();
    usize count = result->count();
    lil::value* r = m.get_poison(result);
    for (usize n = 0; n < count; ++n) {
        lil::value* index = m.get_int(types.i64(), n);
        std::vector<lil::value*> lanes;
        for (usize k = 0; k < i.operand_count(); ++k) {
            lil::value* v = i.operand(k);
            lanes.push_back(v->ty()->is_vector() ? b.extract_element(v, index) : v);
        }
        lil::value* lane = nullptr;
        switch (lil::category(i.op())) {
        case lil::opcode_category::int_binary:
        case lil::opcode_category::float_binary:
            lane = b.binary(i.op(), lanes[0], lanes[1], i.flags());
            break;
        case lil::opcode_category::float_unary:
            lane = b.fneg(lanes[0], i.flags());
            break;
        case lil::opcode_category::int_compare:
            lane = b.icmp(i.int_pred(), lanes[0], lanes[1]);
            break;
        case lil::opcode_category::float_compare:
            lane = b.fcmp(i.float_pred(), lanes[0], lanes[1], i.flags());
            break;
        case lil::opcode_category::cast:
            lane = b.cast(i.op(), lanes[0], result->element());
            break;
        case lil::opcode_category::select:
            lane = b.select(lanes[0], lanes[1], lanes[2]);
            break;
        default:
            ALPINE_UNREACHABLE("not a scalarizable opcode");
        }
        r = b.insert_element(r, lane, index);
    }
    i.replace_all_uses_with(r);
    i.erase_from_parent();
}

} // namespace

bool is_legal_vector(const lil::type* t, bool avx2) {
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
    return lane && (bits * t->count() == 128 || (avx2 && bits * t->count() == 256));
}

bool selects_natively(const lil::instruction& i, bool avx2) {
    bool vectors = i.ty()->is_vector();
    for (usize n = 0; n < i.operand_count(); ++n) {
        vectors = vectors || i.operand(n)->ty()->is_vector();
    }
    if (!vectors) {
        return true;
    }
    if (!legal_types(i, avx2)) {
        return false;
    }
    switch (lil::category(i.op())) {
    case lil::opcode_category::int_binary:
        return native_int_binary(i);
    case lil::opcode_category::float_binary:
        return i.op() != lil::opcode::frem;
    case lil::opcode_category::float_unary:
        return true;
    case lil::opcode_category::int_compare:
    case lil::opcode_category::float_compare:
        return native_compare(i);
    case lil::opcode_category::cast:
        return native_cast(i);
    case lil::opcode_category::select:
        // A mask has 128-bit lanes: it cannot pick between 256-bit vectors.
        return !i.operand(0)->ty()->is_vector() || !ymm_vector(i.ty());
    case lil::opcode_category::freeze:
    case lil::opcode_category::vector:
        return true;
    default:
        return true; // memory, calls and terminators move whole vectors
    }
}

usize legalize_vectors(lil::module& m) {
    bool avx2 = m.cpu().avx2();
    usize rewritten = 0;
    for (lil::function* f : m.functions()) {
        std::vector<lil::instruction*> work;
        for (lil::basic_block& b : f->blocks()) {
            for (lil::instruction& i : b.instructions()) {
                if (scalarizable(i, avx2)) {
                    work.push_back(&i);
                }
            }
        }
        for (lil::instruction* i : work) {
            scalarize(m, *i);
            ++rewritten;
        }
    }
    return rewritten;
}

} // namespace alpine::x86

namespace alpine::x86 {

std::expected<usize, std::string> scalarize_vectors(lil::module& m) {
    bool avx2 = m.cpu().avx2();
    codegen::vector_rules rules{
        "x86-64",
        [avx2](const lil::type* t) { return is_legal_vector(t, avx2); },
        // 256-bit vectors are not passed in registers (see scalarize_vectors).
        [](const lil::type* t) { return is_legal_vector(t, false); },
    };
    return codegen::scalarize_vectors(m, rules);
}

} // namespace alpine::x86
