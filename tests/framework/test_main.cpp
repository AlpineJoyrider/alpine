#include "test.hpp"

#include <cstdio>
#include <string>
#include <vector>

namespace alpine::test {

namespace {

struct test_case {
    const char* suite;
    const char* name;
    test_function fn;
};

std::vector<test_case>& registry() {
    static std::vector<test_case> tests;
    return tests;
}

int failures_in_current = 0;

} // namespace

registrar::registrar(const char* suite, const char* name, test_function fn) {
    registry().push_back({suite, name, fn});
}

void report_failure(const char* file, int line, const std::string& message) {
    ++failures_in_current;
    std::fprintf(stderr, "    %s:%d: %s\n", file, line, message.c_str());
}

} // namespace alpine::test

int main(int argc, char** argv) {
    using namespace alpine::test;
    std::string filter = argc > 1 ? argv[1] : "";
    int passed = 0;
    int failed = 0;
    for (const test_case& t : registry()) {
        std::string full = std::string(t.suite) + "." + t.name;
        if (!filter.empty() && full.find(filter) == std::string::npos) {
            continue;
        }
        failures_in_current = 0;
        t.fn();
        if (failures_in_current == 0) {
            ++passed;
        } else {
            ++failed;
            std::fprintf(stderr, "FAIL %s\n", full.c_str());
        }
    }
    std::printf("%d passed, %d failed\n", passed, failed);
    return failed == 0 ? 0 : 1;
}
