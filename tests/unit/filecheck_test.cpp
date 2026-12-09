#include "../framework/filecheck.hpp"
#include "../framework/test.hpp"

using alpine::test::filecheck;

ALPINE_TEST(filecheck, matches_in_order) {
    std::string_view output = "alpha\nbeta\ngamma\n";
    CHECK(filecheck("; CHECK: alpha\n; CHECK: gamma\n", output).empty());
    CHECK(!filecheck("; CHECK: gamma\n; CHECK: alpha\n", output).empty());
    CHECK(filecheck("; CHECK: alpha\n; CHECK-NEXT: beta\n", output).empty());
    CHECK(!filecheck("; CHECK: alpha\n; CHECK-NEXT: gamma\n", output).empty());
    CHECK(filecheck("; CHECK: alpha\n; CHECK-NOT: delta\n; CHECK: gamma\n", output).empty());
    CHECK(!filecheck("; CHECK: alpha\n; CHECK-NOT: beta\n; CHECK: gamma\n", output).empty());
    CHECK(!filecheck("; CHECK-NOT: gamma\n", output).empty());
}
