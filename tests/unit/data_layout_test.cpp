#include "../framework/test.hpp"

#include "alpine/context.hpp"
#include "alpine/lil/data_layout.hpp"

using namespace alpine;
using namespace alpine::lil;

ALPINE_TEST(data_layout, integer_sizes) {
    context ctx;
    type_table& t = ctx.lil_types();
    data_layout layout;
    CHECK_EQ(layout.alloc_size(t.integer(1)), u64{1});
    CHECK_EQ(layout.alloc_size(t.integer(5)), u64{1});
    CHECK_EQ(layout.alloc_size(t.integer(24)), u64{4});
    CHECK_EQ(layout.store_size(t.integer(24)), u64{3});
    CHECK_EQ(layout.alloc_size(t.integer(80)), u64{16});
    CHECK_EQ(layout.alignment(t.integer(80)), u64{16});
    CHECK_EQ(layout.alloc_size(t.integer(200)), u64{32});
    CHECK_EQ(layout.alignment(t.integer(200)), u64{16});
    CHECK_EQ(layout.alloc_size(t.ptr()), u64{8});
    CHECK_EQ(layout.alloc_size(t.floating(float_format::f128)), u64{16});
}

ALPINE_TEST(data_layout, aggregates) {
    context ctx;
    type_table& t = ctx.lil_types();
    data_layout layout;
    const type* fields[] = {t.i8(), t.i32(), t.i8()};
    const type* s = t.structure(fields);
    CHECK_EQ(layout.alloc_size(s), u64{12});
    CHECK_EQ(layout.alignment(s), u64{4});
    std::vector<u64> offsets = layout.field_offsets(s);
    CHECK_EQ(offsets[1], u64{4});
    CHECK_EQ(offsets[2], u64{8});

    const type* packed = t.structure(fields, true);
    CHECK_EQ(layout.alloc_size(packed), u64{6});
    CHECK_EQ(layout.field_offsets(packed)[2], u64{5});

    CHECK_EQ(layout.alloc_size(t.array(s, 3)), u64{36});
    CHECK_EQ(layout.alloc_size(t.vector(t.f32(), 4)), u64{16});
}

ALPINE_TEST(types, uniquing_and_printing) {
    context ctx;
    type_table& t = ctx.lil_types();
    CHECK(t.integer(37) == t.integer(37));
    const type* fields[] = {t.i32(), t.ptr()};
    CHECK(t.structure(fields) == t.structure(fields));
    CHECK(t.structure(fields) != t.structure(fields, true));
    CHECK_EQ(t.structure(fields, true)->to_string(), std::string("<{i32, ptr}>"));
    CHECK_EQ(t.array(t.vector(t.f32(), 4), 2)->to_string(), std::string("[2 x <4 x f32>]"));
    const type* params[] = {t.ptr()};
    CHECK_EQ(t.function(t.i32(), params, true)->to_string(), std::string("fun(ptr, ...) -> i32"));
}

ALPINE_TEST(data_layout, unions) {
    context ctx;
    type_table& t = ctx.lil_types();
    data_layout layout;
    const type* members[] = {t.i8(), t.array(t.i8(), 5), t.i32()};
    const type* u = t.union_(members);
    CHECK(u->is_union());
    CHECK(u->is_aggregate());
    CHECK_EQ(layout.alignment(u), u64{4});
    CHECK_EQ(layout.alloc_size(u), u64{8}); // 5 bytes, rounded up to the alignment
    CHECK_EQ(layout.store_size(u), u64{8});
    for (u64 offset : layout.field_offsets(u)) {
        CHECK_EQ(offset, u64{0});
    }
    CHECK_EQ(u->to_string(), std::string("union {i8, [5 x i8], i32}"));
}
