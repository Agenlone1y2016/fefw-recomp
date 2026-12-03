// SPDX-License-Identifier: GPL-3.0-or-later
// Unit tests for render-thread C++ exception vectored handler hardening (src/gfx/nvn/render_throw_veh.h).
#include "test_framework.h"

#include "../src/gfx/nvn/render_throw_veh.h"
#include "nxrt/diag.h"
#include "nxrt/log.h"

#include <windows.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <new>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

NXTEST_GROUP(render_throw_veh)

namespace {

using namespace nxrt::nvn::be::gpu;

struct Harness {
    RenderThrowState state{};
    RenderThrowCallbacks cb{};
    bool on_render = false;
    bool in_handler = false;
    std::vector<std::string> logs;
    std::string raw_log_path;
    std::mutex report_mu;
    bool build_throws_under_mutex = false;
    bool log_throws_deadlock = false;
    bool log_throws_bad_alloc = false;
    int build_calls = 0;
    int log_calls = 0;
};

Harness* g_h = nullptr;

std::string harness_build_report(void* ep) {
    Harness& h = *g_h;
    ++h.build_calls;
    if (h.build_throws_under_mutex) {
        // Mirrors crash_build_report -> diag_threads() / diag_recent_files() locking a non-recursive std::mutex
        // and throwing std::bad_alloc before stack unwinding releases the lock.
        std::lock_guard<std::mutex> lk(h.report_mu);
        throw std::bad_alloc();
    }
    return nxrt::crash_build_report(ep);
}

void harness_log_error(const char* prefix, const char* body) {
    Harness& h = *g_h;
    ++h.log_calls;
    if (h.log_throws_deadlock) {
        throw std::system_error(std::make_error_code(std::errc::resource_deadlock_would_occur),
                                "resource deadlock would occur");
    }
    if (h.log_throws_bad_alloc) throw std::bad_alloc();
    std::string line;
    if (prefix) line += prefix;
    if (body) line += body;
    h.logs.push_back(std::move(line));
}

const char* harness_log_path() { return g_h ? g_h->raw_log_path.c_str() : ""; }

LONG WINAPI harness_veh(EXCEPTION_POINTERS* ep) {
    if (!g_h) return EXCEPTION_CONTINUE_SEARCH;
    return handle_render_throw(ep, g_h->on_render, g_h->in_handler, g_h->state, g_h->cb);
}

struct ScopedHarness {
    Harness h;
    void* veh = nullptr;

    ScopedHarness() {
        h.cb.build_report = &harness_build_report;
        h.cb.log_error = &harness_log_error;
        h.cb.get_log_path = &harness_log_path;
        h.state.init_modules(reinterpret_cast<const void*>(&harness_veh));
        g_h = &h;
        veh = AddVectoredExceptionHandler(1, harness_veh);
    }

    ~ScopedHarness() {
        if (veh) RemoveVectoredExceptionHandler(veh);
        g_h = nullptr;
    }
};

__declspec(noinline) void raise_non_cxx_seh() {
    __try {
        RaiseException(0xE0000042u, 0, 0, nullptr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

__declspec(noinline) void raise_synthetic_foreign_cxx(HMODULE foreign_mod) {
    ULONG_PTR params[4] = {0x19930520u, 0, 0, reinterpret_cast<ULONG_PTR>(foreign_mod)};
    __try {
        RaiseException(kMscxxExceptionCode, 0, 4, params);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

bool contains(const std::string& s, const char* needle) { return s.find(needle) != std::string::npos; }

std::string read_text(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

}  // namespace

NXTEST(foreign_dll_throws_and_rethrows_do_not_consume_budget) {
    ScopedHarness sh;
    sh.h.on_render = true;

#ifdef NXRT_TEST_MOD_PATH
    HMODULE dll = LoadLibraryA(NXRT_TEST_MOD_PATH);
    REQUIRE(dll != nullptr);
    using ThrowFn = int (*)();
    const auto fn = reinterpret_cast<ThrowFn>(GetProcAddress(dll, "nxmod_test_cxx_throw_and_rethrow"));
    REQUIRE(fn != nullptr);

    // Each call performs a throw (ExceptionInformation[3] == dll) and a rethrow (ExceptionInformation[3] == 0,
    // innermost non-OS frame inside dll). Five iterations = 10 foreign C++ throws.
    for (int i = 0; i < 5; ++i) CHECK_EQ(fn(), 2);
    FreeLibrary(dll);

    CHECK_EQ(sh.h.state.reports.load(), 0);
    CHECK_MSG(sh.h.state.foreign_skipped.load() >= 10u, "expected both foreign throws and rethrows to be skipped");
    CHECK_EQ(sh.h.logs.size(), 0u);
#endif
    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    REQUIRE(k32 != nullptr);
    const uint64_t before_synth = sh.h.state.foreign_skipped.load();
    for (int i = 0; i < 3; ++i) raise_synthetic_foreign_cxx(k32);
    CHECK_EQ(sh.h.state.reports.load(), 0);
    CHECK_EQ(sh.h.state.foreign_skipped.load(), before_synth + 3u);
    CHECK_EQ(sh.h.logs.size(), 0u);

    // All 3 budget slots must still be available for genuine throws from our own binary.
    for (int i = 0; i < 4; ++i) {
        try {
            throw std::bad_alloc();
        } catch (const std::bad_alloc&) {
        }
    }
    CHECK_EQ(sh.h.state.reports.load(), kRenderThrowReportLimit);
    CHECK_EQ(sh.h.logs.size(), static_cast<size_t>(kRenderThrowReportLimit));
}

NXTEST(own_module_throw_and_rethrow_reported_up_to_limit) {
    ScopedHarness sh;
    sh.h.on_render = true;

    // 1. Direct throw (ExceptionInformation[3] == own module).
    bool caught_direct = false;
    try {
        throw std::bad_alloc();
    } catch (const std::bad_alloc&) {
        caught_direct = true;
    }
    CHECK(caught_direct);
    CHECK_EQ(sh.h.state.reports.load(), 1);
    REQUIRE(sh.h.logs.size() == 1u);
    CHECK(contains(sh.h.logs[0], "render thread C++ exception"));
    CHECK(contains(sh.h.logs[0], "HOST EXCEPTION 0xE06D7363"));

    // 2. Throw + rethrow (`throw;`, where ExceptionInformation[3] == 0 and stack walk identifies our module).
    bool caught_rethrow = false;
    try {
        try {
            throw std::runtime_error("rethrow probe");
        } catch (...) {
            throw;
        }
    } catch (const std::runtime_error&) {
        caught_rethrow = true;
    }
    CHECK(caught_rethrow);
    CHECK_EQ(sh.h.state.reports.load(), 3);
    CHECK_EQ(sh.h.logs.size(), 3u);

    // 3. Further throws must stop consuming budget or logging once the limit is reached.
    for (int i = 0; i < 5; ++i) {
        try {
            throw std::bad_alloc();
        } catch (const std::bad_alloc&) {
        }
    }
    CHECK_EQ(sh.h.state.reports.load(), kRenderThrowReportLimit);
    CHECK_EQ(sh.h.logs.size(), static_cast<size_t>(kRenderThrowReportLimit));
}

NXTEST(oom_inside_report_builder_does_not_deadlock_or_replace_exception) {
    ScopedHarness sh;
    sh.h.on_render = true;
    sh.h.build_throws_under_mutex = true;

    bool caught_bad_alloc = false;
    std::string caught_what;
    try {
        throw std::bad_alloc();
    } catch (const std::bad_alloc& e) {
        caught_bad_alloc = true;
        caught_what = e.what();
    } catch (const std::exception& e) {
        caught_what = e.what();
    }

    CHECK_MSG(caught_bad_alloc, caught_what.c_str());
    CHECK_MSG(!contains(caught_what, "deadlock"), "VEH must not turn bad_alloc into resource_deadlock_would_occur");
    CHECK_EQ(sh.h.state.reports.load(), 1);
    CHECK_EQ(sh.h.state.fallback_used.load(), 1u);
    CHECK_EQ(sh.h.build_calls, 1);
    CHECK(!sh.h.in_handler);
    REQUIRE(sh.h.logs.size() == 1u);
    CHECK(contains(sh.h.logs[0], "low-memory fallback"));
    CHECK(contains(sh.h.logs[0], "HOST EXCEPTION 0xE06D7363"));
    CHECK(contains(sh.h.logs[0], "+0x"));

    // The mutex held when build_report threw must have unwound cleanly.
    CHECK(sh.h.report_mu.try_lock());
    sh.h.report_mu.unlock();
}

NXTEST(double_failure_writes_raw_fallback_to_open_log_file) {
    namespace fs = std::filesystem;
    const std::string tmp_path = (fs::temp_directory_path() / "nxrt_render_throw_veh_raw_test.log").string();
    std::remove(tmp_path.c_str());
    {
        std::ofstream seed(tmp_path, std::ios::binary);
        seed << "[  0.000000 I t0 test] seed line\n";
    }
    // Keep the log file open via C stdio fopen (just like nxrt::log_init) while verifying CreateFileA append works.
    FILE* open_fp = std::fopen(tmp_path.c_str(), "a");
    REQUIRE(open_fp != nullptr);

    {
        ScopedHarness sh;
        sh.h.on_render = true;
        sh.h.build_throws_under_mutex = true;
        sh.h.log_throws_deadlock = true;
        sh.h.raw_log_path = tmp_path;

        bool caught_bad_alloc = false;
        try {
            throw std::bad_alloc();
        } catch (const std::bad_alloc&) {
            caught_bad_alloc = true;
        } catch (const std::exception&) {
        }
        CHECK(caught_bad_alloc);
        CHECK_EQ(sh.h.state.reports.load(), 1);
        CHECK_EQ(sh.h.state.fallback_used.load(), 1u);
        CHECK_EQ(sh.h.logs.size(), 0u);
        CHECK(!sh.h.in_handler);
    }

    std::fclose(open_fp);
    const std::string content = read_text(tmp_path);
    std::remove(tmp_path.c_str());

    CHECK(contains(content, "raw-oom E"));
    CHECK(contains(content, "low-memory fallback"));
    CHECK(contains(content, "HOST EXCEPTION 0xE06D7363"));
    CHECK(contains(content, "+0x"));
}

NXTEST(non_render_thread_and_non_cxx_exceptions_are_ignored) {
    ScopedHarness sh;

    // Not on render thread: own C++ throw is ignored.
    sh.h.on_render = false;
    try {
        throw std::bad_alloc();
    } catch (const std::bad_alloc&) {
    }
    CHECK_EQ(sh.h.state.reports.load(), 0);
    CHECK_EQ(sh.h.state.foreign_skipped.load(), 0u);

    // On render thread, non-0xE06D7363 SEH exception is ignored.
    sh.h.on_render = true;
    raise_non_cxx_seh();
    CHECK_EQ(sh.h.state.reports.load(), 0);
    CHECK_EQ(sh.h.state.foreign_skipped.load(), 0u);
    CHECK_EQ(sh.h.logs.size(), 0u);
}
