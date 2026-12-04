#include <cstring>

#include "test.h"

int main(int argc, char** argv) {
    const char* filter = argc > 1 ? argv[1] : nullptr;
    int run = 0, failed = 0;
    for (auto& c : test::cases()) {
        if (filter && !std::strstr(c.name, filter)) continue;
        // manual_*: only when asked for by name (they write files to look at).
        if (std::strncmp(c.name, "manual_", 7) == 0 && !filter) continue;
        int before = test::failures();
        std::cerr << c.name << "\n";
        try {
            c.fn();
        } catch (const test::Abort&) {
        } catch (const std::exception& e) {
            test::fail(c.name, 0, std::string("exception: ") + e.what());
        }
        run++;
        if (test::failures() != before) {
            failed++;
            std::cerr << "  FAILED\n";
        }
    }
    std::cerr << std::format("{} tests, {} failed\n", run, failed);
    return failed ? 1 : 0;
}
