#include <unistd.h>
#include <vector>

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <string>

#include "testing.h"

namespace testing {

namespace {
int g_failures = 0;
std::mutex g_mu;
std::vector<std::string> g_temp_dirs;
}  // namespace

std::vector<Case>& registry() {
    static std::vector<Case> r;
    return r;
}

void fail(const char* file, int line, const std::string& msg) {
    std::lock_guard<std::mutex> lk(g_mu);
    ++g_failures;
    std::cerr << "    FAIL " << file << ":" << line << ": " << msg << "\n";
}

std::string data_dir() {
#ifdef TARN_TEST_DATA_DIR
    return TARN_TEST_DATA_DIR;
#else
    return "tests/data";
#endif
}

std::string temp_dir(const std::string& tag) {
    static int counter = 0;
    std::lock_guard<std::mutex> lk(g_mu);
    auto base = std::filesystem::temp_directory_path();
    std::string name = "tarn-test-" + std::to_string(::getpid()) + "-" + std::to_string(counter++) + "-" + tag;
    auto p = base / name;
    std::filesystem::remove_all(p);
    std::filesystem::create_directories(p);
    g_temp_dirs.push_back(p.string());
    return p.string();
}

}  // namespace testing

int main(int argc, char** argv) {
    std::string filter;
    bool list = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--list") == 0)
            list = true;
        else
            filter = argv[i];
    }
    auto& cases = testing::registry();
    if (list) {
        for (auto& c : cases) std::cout << c.group << "." << c.name << "\n";
        return 0;
    }
    int run = 0;
    int failed_cases = 0;
    auto t0 = std::chrono::steady_clock::now();
    for (auto& c : cases) {
        std::string full = std::string(c.group) + "." + c.name;
        if (!filter.empty() && full.rfind(filter, 0) != 0 && std::string(c.group) != filter) continue;
        ++run;
        int before = testing::g_failures;
        auto s0 = std::chrono::steady_clock::now();
        try {
            c.fn();
        } catch (const testing::RequireFailed&) {
        } catch (const std::exception& e) {
            testing::fail(__FILE__, __LINE__, std::string("unexpected exception: ") + e.what());
        } catch (...) {
            testing::fail(__FILE__, __LINE__, "unexpected non-standard exception");
        }
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - s0).count();
        bool ok = testing::g_failures == before;
        if (!ok) ++failed_cases;
        std::cout << (ok ? "[ ok ] " : "[FAIL] ") << full << " (" << ms << " ms)\n";
    }
    auto total = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    if (!std::getenv("TARN_KEEP_TEMP"))
        for (auto& d : testing::g_temp_dirs) {
            std::error_code ec;
            std::filesystem::remove_all(d, ec);
        }
    std::cout << run << " tests, " << failed_cases << " failed, " << total << " ms\n";
    if (run == 0) {
        std::cerr << "no tests matched filter '" << filter << "'\n";
        return 1;
    }
    return failed_cases == 0 ? 0 : 1;
}
