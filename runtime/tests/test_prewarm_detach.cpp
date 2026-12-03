// SPDX-License-Identifier: GPL-3.0-or-later
// Process teardown tests for pipeline prewarm background threads (src/gfx/nvn/nvn_prewarm.cpp):
// exiting via CRT teardown / DLL_PROCESS_DETACH while prewarm workers and the cache-saver thread
// are still running (without prewarm_shutdown) must not call std::terminate() or deadlock, while
// explicit prewarm_init / prewarm_shutdown cycles still join threads and reset state cleanly.
#include "test_framework.h"

#include <windows.h>

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "nxrt/config.h"
#include "nxrt/diag.h"
#include "nxrt/gauge.h"
#include "../src/gfx/nvn/nvn_pipeline.h"

NXTEST_GROUP(prewarm_detach)

namespace {

namespace fs = std::filesystem;
namespace gpu = nxrt::nvn::be::gpu;
using namespace std::chrono_literals;

constexpr DWORD kCrashExitCode = 4;

struct TempDir {
    fs::path path;
    TempDir() {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() / ("nxrt_prewarm_detach_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(stamp));
        std::error_code ec;
        fs::create_directories(path, ec);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

struct PrewarmConfigGuard {
    std::string prewarm, keys, threads, boot;
    PrewarmConfigGuard(const fs::path& keys_path, const char* enabled = "1", const char* nthreads = "2", const char* boot_val = "0")
        : prewarm(nxrt::config_get_str("nvn", "prewarm", "1")),
          keys(nxrt::config_get_str("nvn", "pipeline_keys", "pipeline_keys.bin")),
          threads(nxrt::config_get_str("nvn", "prewarm_threads", "2")),
          boot(nxrt::config_get_str("nvn", "prewarm_boot", "1")) {
        const std::string ks = keys_path.string();
        nxrt::config_set("nvn", "pipeline_keys", ks.c_str());
        nxrt::config_set("nvn", "prewarm", enabled);
        nxrt::config_set("nvn", "prewarm_threads", nthreads);
        nxrt::config_set("nvn", "prewarm_boot", boot_val);
    }
    ~PrewarmConfigGuard() {
        nxrt::config_set("nvn", "prewarm", prewarm.c_str());
        nxrt::config_set("nvn", "pipeline_keys", keys.c_str());
        nxrt::config_set("nvn", "prewarm_threads", threads.c_str());
        nxrt::config_set("nvn", "prewarm_boot", boot.c_str());
    }
};

bool find_gauge(const char* name, int64_t* out) {
    for (const auto& [k, v] : nxrt::gauge_read_all()) {
        if (k == name) {
            if (out) *out = v;
            return true;
        }
    }
    return false;
}

std::string read_file(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

bool run_child(const char* mode, const fs::path& report, const fs::path& keys, DWORD& exit_code) {
    char exe[MAX_PATH * 4] = {};
    GetModuleFileNameA(nullptr, exe, sizeof exe);
    std::string cmd = std::string("\"") + exe + "\" --child " + mode + " \"" + report.string() + "\" \"" + keys.string() + "\"";
    std::vector<char> cmdline(cmd.begin(), cmd.end());
    cmdline.push_back('\0');
    STARTUPINFOA si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessA(exe, cmdline.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi);
    if (!ok) return false;
    const bool finished = WaitForSingleObject(pi.hProcess, 15000) == WAIT_OBJECT_0;
    if (!finished) TerminateProcess(pi.hProcess, 99);
    else GetExitCodeProcess(pi.hProcess, &exit_code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return finished;
}

void install_child_crash_handler(const char* report_path) {
    nxrt::CrashOptions o;
    o.report_path = report_path;
    o.terminate = true;
    o.exit_code = kCrashExitCode;
    nxrt::crash_install(o);
}

}  // namespace

// Child starts prewarm workers + cache saver and exits through CRT static teardown without prewarm_shutdown().
NXTEST_CHILD(prewarm_exit_active) {
    if (argc < 2) return 91;
    install_child_crash_handler(argv[0]);
    nxrt::config_set("nvn", "pipeline_keys", argv[1]);
    nxrt::config_set("nvn", "prewarm", "1");
    nxrt::config_set("nvn", "prewarm_threads", "2");
    nxrt::config_set("nvn", "prewarm_boot", "0");
    gpu::prewarm_init();
    std::this_thread::sleep_for(50ms);
    std::exit(0);
}

// Child cycles init/shutdown once, re-initializes prewarm, then triggers CRT exit from a background thread while workers and saver are live.
NXTEST_CHILD(prewarm_exit_bg_thread) {
    if (argc < 2) return 91;
    install_child_crash_handler(argv[0]);
    nxrt::config_set("nvn", "pipeline_keys", argv[1]);
    nxrt::config_set("nvn", "prewarm", "1");
    nxrt::config_set("nvn", "prewarm_threads", "2");
    nxrt::config_set("nvn", "prewarm_boot", "0");
    gpu::prewarm_init();
    std::this_thread::sleep_for(20ms);
    gpu::prewarm_shutdown();

    gpu::prewarm_init();
    std::this_thread::sleep_for(50ms);
    std::thread([] { std::exit(0); }).detach();
    for (;;) std::this_thread::sleep_for(1s);
}

NXTEST(init_shutdown_reinit_cycles) {
    TempDir td;
    const fs::path keys = td.path / "pipeline_keys.bin";
    PrewarmConfigGuard cfg(keys, "1", "2", "0");

    gpu::prewarm_init();
    // Idempotent second init.
    gpu::prewarm_init();

    int64_t recs = -1, digests = -1, queue = -1, jobs = -1, bytes = -1;
    CHECK(find_gauge("nvn.prewarm.records", &recs));
    CHECK(find_gauge("nvn.prewarm.records.bytes", &bytes));
    CHECK(find_gauge("nvn.prewarm.digests", &digests));
    CHECK(find_gauge("nvn.prewarm.queue", &queue));
    CHECK(find_gauge("nvn.prewarm.jobs", &jobs));
    CHECK_EQ(recs, 0ll);
    CHECK_EQ(bytes, 0ll);
    CHECK_EQ(digests, 0ll);
    CHECK_EQ(queue, 0ll);
    CHECK_EQ(jobs, 0ll);

    // Record one synthetic graphics key and verify it persists across shutdown + re-init.
    nxrt::nvn::be::ShaderInfo vs{};
    vs.hash = "0123456789abcdef";
    gpu::GraphicsKey key{};
    key.stage[0] = &vs;
    gpu::prewarm_record(key);
    CHECK_EQ(gpu::prewarm_stats().recorded, 1ull);
    CHECK(find_gauge("nvn.prewarm.records", &recs));
    CHECK_EQ(recs, 1ll);

    gpu::prewarm_shutdown();
    CHECK_EQ(gpu::prewarm_stats().recorded, 0ull);
    CHECK(find_gauge("nvn.prewarm.records", &recs));
    CHECK_EQ(recs, 0ll);

    // Re-init reads the recorded key back cleanly (prewarm_boot=0 keeps it CPU-only without needing Vulkan).
    gpu::prewarm_init();
    CHECK_EQ(gpu::prewarm_stats().loaded, 1ull);
    CHECK(find_gauge("nvn.prewarm.records", &recs));
    CHECK(find_gauge("nvn.prewarm.jobs", &jobs));
    CHECK_EQ(recs, 1ll);
    CHECK_EQ(jobs, 1ll);
    gpu::prewarm_shutdown();
    // Idempotent second shutdown.
    gpu::prewarm_shutdown();

    // Disabled config starts and shuts down cleanly without spawning workers.
    nxrt::config_set("nvn", "prewarm", "0");
    gpu::prewarm_init();
    CHECK_EQ(gpu::prewarm_stats().loaded, 0ull);
    gpu::prewarm_shutdown();

    // GPL gauges and idle shutdown/stats are safe before Vulkan init.
    int64_t gpl_parts = -1, gpl_pred = -1;
    CHECK(find_gauge("nvn.gpl.parts", &gpl_parts));
    CHECK(find_gauge("nvn.gpl.pred_cache", &gpl_pred));
    CHECK_EQ(gpl_parts, 0ll);
    CHECK_EQ(gpl_pred, 0ll);
    CHECK_EQ(gpu::gpl_stats().jobs_pending, 0ull);
    gpu::gpl_stop();
    gpu::gpl_shutdown();
}

NXTEST(exit_while_prewarm_active_does_not_terminate) {
    TempDir td;
    const fs::path report = td.path / "crash.txt";
    const fs::path keys = td.path / "pipeline_keys.bin";
    DWORD code = 999;
    REQUIRE(run_child("prewarm_exit_active", report, keys, code));
    std::error_code ec;
    const bool has_report = fs::exists(report, ec) && fs::file_size(report, ec) > 0;
    CHECK_MSG(code == 0, "expected exit code 0, got " + std::to_string(code) + (has_report ? ("\n" + read_file(report)) : ""));
    CHECK(!has_report);
}

NXTEST(exit_from_background_thread_while_prewarm_active) {
    TempDir td;
    const fs::path report = td.path / "crash.txt";
    const fs::path keys = td.path / "pipeline_keys.bin";
    DWORD code = 999;
    REQUIRE(run_child("prewarm_exit_bg_thread", report, keys, code));
    std::error_code ec;
    const bool has_report = fs::exists(report, ec) && fs::file_size(report, ec) > 0;
    CHECK_MSG(code == 0, "expected exit code 0, got " + std::to_string(code) + (has_report ? ("\n" + read_file(report)) : ""));
    CHECK(!has_report);
}
