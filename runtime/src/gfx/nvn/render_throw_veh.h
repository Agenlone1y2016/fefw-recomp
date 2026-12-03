// SPDX-License-Identifier: GPL-3.0-or-later
// Render-thread C++ exception (0xE06D7363) vectored exception handler helpers.
// Filters out driver-internal / foreign-module C++ throws so they do not burn the per-session report budget, guards
// against VEH re-entrancy (which previously re-locked non-recursive mutexes inside crash_build_report/log on OOM and
// turned std::bad_alloc into std::errc::resource_deadlock_would_occur), and falls back to an allocation-free stack
// dump if building or logging the full report fails at low commit.
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

namespace nxrt::nvn::be::gpu {

constexpr DWORD kMscxxExceptionCode = 0xE06D7363u;
constexpr int kRenderThrowReportLimit = 3;

inline void* module_base_of(const void* addr) noexcept {
    if (!addr) return nullptr;
    void* base = nullptr;
    RtlPcToFileHeader(const_cast<void*>(addr), &base);
    return base;
}

// Walks the host stack described by *ctx without allocating heap memory.
inline size_t capture_host_frames(const CONTEXT* ctx, uint64_t* frames, size_t max) noexcept {
    if (!ctx || !frames || max == 0) return 0;
    CONTEXT c = *ctx;
    size_t n = 0;
    while (n < max && c.Rip) {
        frames[n++] = c.Rip;
        DWORD64 image_base = 0;
        RUNTIME_FUNCTION* rf = RtlLookupFunctionEntry(c.Rip, &image_base, nullptr);
        if (!rf) {
            if (c.Rsp < 0x10000 || (c.Rsp & 7) != 0) break;
            c.Rip = *reinterpret_cast<DWORD64*>(c.Rsp);
            c.Rsp += 8;
            if (n > 1) break;
            continue;
        }
        const DWORD64 prev_rip = c.Rip;
        const DWORD64 prev_rsp = c.Rsp;
        void* handler_data = nullptr;
        DWORD64 establisher = 0;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, c.Rip, rf, &c, &handler_data, &establisher, nullptr);
        if (c.Rip == prev_rip && c.Rsp == prev_rsp) break;
    }
    return n;
}

struct OwnModules {
    void* self = nullptr;
    void* exe = nullptr;
    void* kernelbase = nullptr;
    void* kernel32 = nullptr;
    void* ntdll = nullptr;
#ifdef _DLL
    void* vcrt = nullptr;
    void* vcrt_1 = nullptr;
    void* msvcp = nullptr;
    void* msvcp_1 = nullptr;
    void* msvcp_2 = nullptr;
#endif

    static OwnModules capture(const void* self_fn) noexcept {
        OwnModules m;
        m.self = module_base_of(self_fn);
        m.exe = GetModuleHandleW(nullptr);
        m.kernelbase = GetModuleHandleW(L"kernelbase.dll");
        m.kernel32 = GetModuleHandleW(L"kernel32.dll");
        m.ntdll = GetModuleHandleW(L"ntdll.dll");
#ifdef _DLL
#ifdef _DEBUG
        m.vcrt = GetModuleHandleW(L"vcruntime140d.dll");
        m.vcrt_1 = GetModuleHandleW(L"vcruntime140_1d.dll");
        m.msvcp = GetModuleHandleW(L"msvcp140d.dll");
        m.msvcp_1 = GetModuleHandleW(L"msvcp140_1d.dll");
        m.msvcp_2 = GetModuleHandleW(L"msvcp140_2d.dll");
#else
        m.vcrt = GetModuleHandleW(L"vcruntime140.dll");
        m.vcrt_1 = GetModuleHandleW(L"vcruntime140_1.dll");
        m.msvcp = GetModuleHandleW(L"msvcp140.dll");
        m.msvcp_1 = GetModuleHandleW(L"msvcp140_1.dll");
        m.msvcp_2 = GetModuleHandleW(L"msvcp140_2.dll");
#endif
#endif
        return m;
    }

    bool is_own(void* mod) const noexcept { return mod && (mod == self || mod == exe); }

    bool is_os_raise(void* mod) const noexcept {
        return mod && (mod == kernelbase || mod == kernel32 || mod == ntdll);
    }

    bool is_crt_dispatch(void* mod) const noexcept {
#ifdef _DLL
        return mod && (mod == vcrt || mod == vcrt_1 || mod == msvcp || mod == msvcp_1 || mod == msvcp_2);
#else
        (void)mod;
        return false;
#endif
    }
};

// True when a 0xE06D7363 MSVC C++ exception originated from our runtime DLL or main executable rather than a
// third-party DLL (such as a Vulkan/D3D driver throwing and catching internal C++ exceptions). Never allocates.
inline bool is_own_cxx_exception(const EXCEPTION_POINTERS* ep, const OwnModules& mods) noexcept {
    if (!ep || !ep->ExceptionRecord) return false;
    const EXCEPTION_RECORD* rec = ep->ExceptionRecord;
    if (rec->ExceptionCode != kMscxxExceptionCode) return false;

    // On x64 Windows, MSVC _CxxThrowException stores the throwing module's image base (RtlPcToFileHeader of
    // _ThrowInfo) in ExceptionInformation[3]. For a foreign DLL throw this points to that DLL, not ours.
    if (rec->NumberParameters >= 4 && rec->ExceptionInformation[3] != 0) {
        void* throw_mod = reinterpret_cast<void*>(rec->ExceptionInformation[3]);
        if (mods.is_own(throw_mod)) return true;
        if (!mods.is_crt_dispatch(throw_mod)) return false;
        // Dynamic CRT (/MD) helper throw: fall through to inspect the caller frame.
    }

    // Rethrow (`throw;`, where pThrowInfo == nullptr so ExceptionInformation[3] == 0) or dynamic-CRT throw:
    // inspect the innermost host frame outside OS/CRT throw-dispatch modules.
    if (!ep->ContextRecord) return false;
    uint64_t frames[12] = {};
    const size_t n = capture_host_frames(ep->ContextRecord, frames, 12);
    for (size_t i = 0; i < n; ++i) {
        void* mod = module_base_of(reinterpret_cast<const void*>(static_cast<uintptr_t>(frames[i])));
        if (mods.is_os_raise(mod) || mods.is_crt_dispatch(mod)) continue;
        return mods.is_own(mod);
    }
    return false;
}

// Formats a compact, symbolizable stack summary into caller-owned storage without heap allocation or mutexes.
inline size_t format_throw_fallback(const EXCEPTION_POINTERS* ep, const MEMORYSTATUSEX& ms, char* buf,
                                    size_t cap) noexcept {
    if (!buf || cap == 0) return 0;
    size_t n = 0;
    auto put = [&](int w) {
        if (w <= 0 || n + 1 >= cap) return;
        const size_t avail = cap - 1 - n;
        n += (static_cast<size_t>(w) < avail) ? static_cast<size_t>(w) : avail;
    };
    const DWORD code = (ep && ep->ExceptionRecord) ? ep->ExceptionRecord->ExceptionCode : 0;
    const uint64_t rip =
        (ep && ep->ExceptionRecord)
            ? static_cast<uint64_t>(reinterpret_cast<uintptr_t>(ep->ExceptionRecord->ExceptionAddress))
            : 0;
    put(std::snprintf(buf + n, cap - n,
                      "render thread C++ exception (low-memory fallback; system commit free %.1f GB of %.1f GB): "
                      "HOST EXCEPTION 0x%08lX at host address 0x%llx on thread nvn-render (tid %lu) "
                      "host call stack (innermost first):",
                      ms.ullAvailPageFile / 1073741824.0, ms.ullTotalPageFile / 1073741824.0,
                      static_cast<unsigned long>(code), static_cast<unsigned long long>(rip),
                      static_cast<unsigned long>(GetCurrentThreadId())));
    uint64_t frames[24] = {};
    const size_t nframes = (ep && ep->ContextRecord) ? capture_host_frames(ep->ContextRecord, frames, 24) : 0;
    if (nframes == 0) {
        put(std::snprintf(buf + n, cap - n, " (none)"));
    } else {
        for (size_t i = 0; i < nframes && n + 96 < cap; ++i) {
            void* base = module_base_of(reinterpret_cast<const void*>(static_cast<uintptr_t>(frames[i])));
            if (base) {
                char mod[MAX_PATH] = "?";
                const DWORD m = GetModuleFileNameA(static_cast<HMODULE>(base), mod, sizeof mod);
                const char* name = "?";
                if (m > 0 && m < sizeof mod) {
                    const char* slash = std::strrchr(mod, '\\');
                    const char* fslash = std::strrchr(mod, '/');
                    if (fslash && (!slash || fslash > slash)) slash = fslash;
                    name = slash ? slash + 1 : mod;
                }
                put(std::snprintf(buf + n, cap - n, " %s+0x%llx", name,
                                  static_cast<unsigned long long>(frames[i] - reinterpret_cast<uintptr_t>(base))));
            } else {
                put(std::snprintf(buf + n, cap - n, " 0x%llx", static_cast<unsigned long long>(frames[i])));
            }
        }
    }
    buf[n] = '\0';
    return n;
}

// Last-resort output when NXLOG_E itself throws (e.g. zero commit free or original throw occurred while holding the
// async log queue mutex): writes directly to stderr and coordinates with the open log stream via `write_raw` so
// subsequent log writes advance past this line instead of overwriting it. Only if the log stream is busy/unavailable
// does it fall back to a separate `<log_file_path>.oom.txt` sidecar file.
inline void write_raw_throw_fallback(const char* msg, size_t len, bool (*write_raw)(const char*, size_t),
                                     const char* log_file_path) noexcept {
    if (!msg || len == 0) return;
    char line[2304];
    const size_t clamped = len < 2048 ? len : 2048;
    const int wn = std::snprintf(line, sizeof line, "[  raw-oom E t%lu nvn-render] nvn.gpu: %.*s\n",
                                 static_cast<unsigned long>(GetCurrentThreadId()), static_cast<int>(clamped), msg);
    if (wn <= 0) return;
    const size_t wlen = static_cast<size_t>(wn) < sizeof line ? static_cast<size_t>(wn) : sizeof line - 1;
    std::fwrite(line, 1, wlen, stderr);
    std::fflush(stderr);
    bool wrote_log = false;
    if (write_raw) {
        try {
            wrote_log = write_raw(line, wlen);
        } catch (...) {
        }
    }
    if (!wrote_log && log_file_path && log_file_path[0]) {
        char oom_path[1024];
        const int pn = std::snprintf(oom_path, sizeof oom_path, "%s.oom.txt", log_file_path);
        if (pn > 0 && static_cast<size_t>(pn) < sizeof oom_path) {
            HANDLE h = CreateFileA(oom_path, FILE_APPEND_DATA,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS,
                                   FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h != INVALID_HANDLE_VALUE) {
                DWORD written = 0;
                WriteFile(h, line, static_cast<DWORD>(wlen), &written, nullptr);
                CloseHandle(h);
            }
        }
    }
}

struct RenderThrowCallbacks {
    std::string (*build_report)(void* ep) = nullptr;
    void (*log_error)(const char* prefix, const char* body) = nullptr;
    bool (*write_raw)(const char* data, size_t len) = nullptr;
    const char* (*get_log_path)() = nullptr;
};

struct RenderThrowState {
    std::atomic<int> reports{0};
    std::atomic<uint64_t> foreign_skipped{0};
    std::atomic<uint64_t> fallback_used{0};
    OwnModules mods{};
    std::atomic<bool> mods_ready{false};

    void init_modules(const void* self_fn) noexcept {
        if (mods_ready.load(std::memory_order_acquire)) return;
        mods = OwnModules::capture(self_fn);
        mods_ready.store(true, std::memory_order_release);
    }
};

inline LONG handle_render_throw(EXCEPTION_POINTERS* ep, bool on_render, bool& in_handler, RenderThrowState& state,
                                const RenderThrowCallbacks& cb) {
    if (!on_render || in_handler) return EXCEPTION_CONTINUE_SEARCH;
    if (!ep || !ep->ExceptionRecord || ep->ExceptionRecord->ExceptionCode != kMscxxExceptionCode)
        return EXCEPTION_CONTINUE_SEARCH;
    if (state.reports.load(std::memory_order_relaxed) >= kRenderThrowReportLimit)
        return EXCEPTION_CONTINUE_SEARCH;
    if (!state.mods_ready.load(std::memory_order_acquire)) return EXCEPTION_CONTINUE_SEARCH;

    if (!is_own_cxx_exception(ep, state.mods)) {
        state.foreign_skipped.fetch_add(1, std::memory_order_relaxed);
        return EXCEPTION_CONTINUE_SEARCH;
    }

    int cur = state.reports.load(std::memory_order_relaxed);
    for (;;) {
        if (cur >= kRenderThrowReportLimit) return EXCEPTION_CONTINUE_SEARCH;
        if (state.reports.compare_exchange_weak(cur, cur + 1, std::memory_order_relaxed)) break;
    }

    // Re-entrancy guard: vectored handlers run before stack unwinding releases any mutexes held at the throw site
    // (or inside crash_build_report / NXLOG_E). Never re-enter this handler or allow a C++ exception to escape it.
    in_handler = true;
    struct Reset {
        bool& flag;
        ~Reset() noexcept { flag = false; }
    } reset{in_handler};

    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    GlobalMemoryStatusEx(&ms);

    bool logged = false;
    try {
        if (cb.build_report && cb.log_error) {
            const std::string rep = cb.build_report(ep);
            char header[160];
            std::snprintf(header, sizeof header,
                          "render thread C++ exception (system commit free %.1f GB of %.1f GB): ",
                          ms.ullAvailPageFile / 1073741824.0, ms.ullTotalPageFile / 1073741824.0);
            cb.log_error(header, rep.c_str());
            logged = true;
        }
    } catch (...) {
    }

    if (!logged) {
        state.fallback_used.fetch_add(1, std::memory_order_relaxed);
        char buf[2048];
        const size_t n = format_throw_fallback(ep, ms, buf, sizeof buf);
        if (cb.log_error) {
            try {
                cb.log_error("", buf);
                logged = true;
            } catch (...) {
            }
        }
        if (!logged) {
            const char* lp = nullptr;
            if (cb.get_log_path) {
                try {
                    lp = cb.get_log_path();
                } catch (...) {
                }
            }
            write_raw_throw_fallback(buf, n, cb.write_raw, lp);
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

}  // namespace nxrt::nvn::be::gpu
