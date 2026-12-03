// SPDX-License-Identifier: GPL-3.0-or-later
// Pipeline prewarm (S10). A graphics pipeline is created the first time a draw needs its combination of shaders and baked state,
// and on the real GPU that costs from a few to a few hundred milliseconds on the render thread. Two things keep it off the frame:
//
//  * Recording. Every key a draw asks for is appended to the key file ([nvn] pipeline_keys, default pipeline_keys.bin), whether it was built,
//    linked or had to wait for its parts: the hashes of its shaders (the cache's code hashes, stable between runs) and the rest of the key
//    (formats, blend, topology ...) as plain bytes. The file is in the order the keys were first used, so the ones boot needs come first.
//  * Prewarming. At start every recorded key is queued in that order. Worker threads build each one whole with the on-disk VkPipelineCache,
//    from stand-in shaders of the shader cache (ShaderCache::load_stub: the same SPIR-V and reflection the game's own ShaderInfo gets, and the
//    same shared pipeline layout), so nothing waits for the game to set a program's shaders. The four shader parts of each key are also queued
//    for the pipeline-library threads (nvn_gpl.cpp, gpl_prebuild). When the game sets a program's shaders, the keys that use them go first.
//    A draw finds its pipeline by content (shader hashes and key bytes): it takes the finished one, links one from the parts while the whole
//    one is still being built (the whole one then replaces it), or builds it itself.
//
// The VkPipelineCache is also written to disk here: a background thread saves it while new pipelines appear, because a window that is
// closed ends the process without running the shutdown path. The same thread logs a summary line every 30 s.
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "nxrt/config.h"
#include "nxrt/ftrace.h"
#include "nxrt/gauge.h"
#include "nxrt/log.h"
#include "nvn_gpu_internal.h"
#include "nvn_pipeline.h"

namespace nxrt::nvn::be::gpu {
namespace {

constexpr const char* kTag = "nvn.prewarm";
constexpr char kMagic[8] = {'N', 'X', 'P', 'K', 'E', 'Y', 'S', '1'};
constexpr size_t kStageBytes = sizeof(const ShaderInfo*) * 3;
constexpr size_t kRestBytes = offsetof(GraphicsKey, tess) - kStageBytes;   // the tessellation stages are not recorded (tessellated keys never are)
static_assert(offsetof(GraphicsKey, stage) == 0, "the shader pointers come first in GraphicsKey");
static_assert(offsetof(GraphicsKey, color_format) == kStageBytes, "the plain key bytes follow the shader pointers");
constexpr size_t kMaxRecords = 400000;

struct Rec {
    uint64_t h[3];                          // code hashes of vertex, fragment, geometry (0 = stage absent)
    uint8_t rest[kRestBytes];               // the key after the shader pointers, byte for byte
};

// One recorded key being built ahead. Guarded by g_mu.
struct Job {
    Rec rec;
    uint64_t digest = 0;
    int state = 0;                          // 0 queued, 1 building, 2 done, 3 taken over by a draw (the worker skips it)
    bool in_queue = false, promoted = false;
    VkPipeline pipe = VK_NULL_HANDLE;
    std::shared_ptr<PipeUpgrade> up;        // a draw linked the key from parts meanwhile: the whole pipeline goes here and replaces that one
};

// Never destroyed: prewarm workers and the cache saver can still be active if the process exits through
// ExitProcess / DLL_PROCESS_DETACH without calling prewarm_shutdown(). Destroying a joinable std::thread
// there calls std::terminate(), while joining or locking under the loader lock can deadlock.
struct State {
    std::mutex mu;
    std::condition_variable cv;
    bool inited = false, enabled = true, stop = false;
    std::string path;
    std::vector<Rec> recs;
    std::vector<std::shared_ptr<Job>> rec_jobs;                // by index in recs (null: recorded this session, built at its draw)
    // Programs of one stage each (Pokopia binds a vertex program and a fragment program separately): a record is found by any of its stages.
    std::unordered_multimap<uint64_t, size_t> by_any;          // any stage's hash -> index in recs
    std::unordered_set<uint64_t> digests;                      // recorded keys
    std::deque<std::shared_ptr<Job>> queue;                    // a job can sit in it twice (moved ahead): the second visit skips it
    std::unordered_map<uint64_t, std::vector<std::shared_ptr<Job>>> jobs;   // by digest; a job leaves when a draw takes it or takes it over
    std::vector<std::thread> workers;
    std::thread saver;
    PrewarmStats stats;
};

State& S() {
    static State* s = new State();
    return *s;
}

uint64_t parse_hash(const std::string& hex) {
    uint64_t v = 0;
    for (char ch : hex) {
        uint64_t d;
        if (ch >= '0' && ch <= '9') d = static_cast<uint64_t>(ch - '0');
        else if (ch >= 'a' && ch <= 'f') d = static_cast<uint64_t>(ch - 'a' + 10);
        else if (ch >= 'A' && ch <= 'F') d = static_cast<uint64_t>(ch - 'A' + 10);
        else return 0;
        v = (v << 4) | d;
    }
    return v;
}

std::string hex16(uint64_t h) {
    char b[20];
    std::snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(h));
    return b;
}

uint64_t digest_of(const uint64_t h[3], const uint8_t* rest) {
    uint64_t d = 1469598103934665603ull;
    auto mix = [&d](uint8_t b) { d = (d ^ b) * 1099511628211ull; };
    for (int i = 0; i < 3; ++i)
        for (int k = 0; k < 8; ++k) mix(static_cast<uint8_t>(h[i] >> (8 * k)));
    for (size_t i = 0; i < kRestBytes; ++i) mix(rest[i]);
    return d;
}

// The record of a key; false when it cannot be recorded (tessellation, a stage the cache has no hash for).
bool rec_of(const GraphicsKey& key, Rec* r) {
    if (key.tess[0] || key.tess[1]) return false;
    // The record stops at the tessellation stages, so the fields after them (the alpha test's function and layout, the HDR scene gain of
    // [hdr] ui_nits) are not in it: such a key would take the plain key's pipeline (the unpatched fragment shader, the other layout).
    if (key.alpha_func || key.alpha_layout || key.scene_gain) return false;
    std::memset(r, 0, sizeof *r);
    for (int i = 0; i < 3; ++i) r->h[i] = key.stage[i] ? parse_hash(key.stage[i]->hash) : 0;
    if (!r->h[0]) return false;
    std::memcpy(r->rest, reinterpret_cast<const uint8_t*>(&key) + kStageBytes, kRestBytes);
    return true;
}

// The key of a record with stand-in shaders from the shader cache, and its layout (the shared one of the same descriptors, so the same
// VkPipelineLayout the game's program gets). Any thread; takes no lock of this file.
bool stub_key(const Rec& r, GraphicsKey& k, const ProgLayout*& pl) {
    if (!shader_cache().is_open()) return false;
    std::memset(&k, 0, sizeof k);
    for (int i = 0; i < 3; ++i) {
        if (!r.h[i]) continue;
        k.stage[i] = shader_cache().load_stub(hex16(r.h[i]));
        if (!k.stage[i]) return false;
    }
    std::memcpy(reinterpret_cast<uint8_t*>(&k) + kStageBytes, r.rest, kRestBytes);
    const ShaderInfo* st6[6] = {k.stage[0], k.stage[1], k.stage[2], nullptr, nullptr, nullptr};
    pl = prog_layout(st6);
    return pl != nullptr;
}

// The parts of a record, for the pipeline-library threads.
void queue_parts(const Rec& r, bool front) {
    gpl_prebuild([r](GraphicsKey& k, const ProgLayout*& pl) { return stub_key(r, k, pl); }, front);
}

void erase_job_locked(State& s, const std::shared_ptr<Job>& j) {
    auto it = s.jobs.find(j->digest);
    if (it == s.jobs.end()) return;
    auto& vec = it->second;
    vec.erase(std::remove(vec.begin(), vec.end(), j), vec.end());
    if (vec.empty()) s.jobs.erase(it);
}

void load_file(State& s) {
    std::ifstream f(s.path, std::ios::binary);
    if (!f) return;
    char magic[8];
    uint32_t size = 0, pad = 0;
    f.read(magic, 8);
    f.read(reinterpret_cast<char*>(&size), 4);
    f.read(reinterpret_cast<char*>(&pad), 4);
    if (!f || std::memcmp(magic, kMagic, 8) != 0 || size != kRestBytes) {
        NXLOG_W(kTag, "%s is not a key file of this build (the record layout changed): ignored, a new one is started", s.path.c_str());
        f.close();
        std::error_code ec;
        std::filesystem::remove(s.path, ec);                 // so the next record writes a fresh header
        return;
    }
    Rec r;
    while (s.recs.size() < kMaxRecords && f.read(reinterpret_cast<char*>(&r), sizeof r)) {
        if (!s.digests.insert(digest_of(r.h, r.rest)).second) continue;
        for (uint64_t h : r.h)
            if (h) s.by_any.emplace(h, s.recs.size());
        s.recs.push_back(r);
    }
    s.stats.loaded = s.recs.size();
}

void append_record(const State& s, const Rec& r) {
    bool fresh = false;
    {
        std::ifstream t(s.path, std::ios::binary | std::ios::ate);
        fresh = !t || t.tellg() < 16;
    }
    std::ofstream f(s.path, std::ios::binary | std::ios::app);
    if (!f) return;
    if (fresh) {
        const uint32_t size = static_cast<uint32_t>(kRestBytes), pad = 0;
        f.write(kMagic, 8);
        f.write(reinterpret_cast<const char*>(&size), 4);
        f.write(reinterpret_cast<const char*>(&pad), 4);
    }
    f.write(reinterpret_cast<const char*>(&r), sizeof r);
}

void worker_main() {
    log_set_thread_name("nvn-prewarm");
    set_compile_thread_priority();
    State& s = S();
    for (;;) {
        std::shared_ptr<Job> j;
        bool urgent = false;                   // moved ahead: the game set one of its programs, a draw is near
        {
            std::unique_lock<std::mutex> lk(s.mu);
            s.cv.wait(lk, [&] { return s.stop || !s.queue.empty(); });
            if (s.stop) return;
            j = std::move(s.queue.front());
            s.queue.pop_front();
            if (j->state != 0) continue;       // built already (it was moved ahead) or a draw took it over
            j->state = 1;
            urgent = j->promoted;
        }
        VkPipeline p = VK_NULL_HANDLE;
        {
            NXFT("prewarm.build");
            GraphicsKey k;
            const ProgLayout* pl = nullptr;
            if (stub_key(j->rec, k, pl)) p = build_graphics_pipeline(k, *pl);
        }
        bool next_urgent = false;
        {
            std::lock_guard<std::mutex> lk(s.mu);
            j->state = 2;
            for (const auto& n : s.queue) {    // the next job this thread would take: no sleep before one a draw is near
                if (n->state != 0) continue;
                next_urgent = n->promoted;
                break;
            }
            if (p) ++s.stats.built; else ++s.stats.failed;
            if (j->up) {                       // a draw linked it meanwhile: this one replaces the linked one (gpl_take_upgrade)
                j->up->pipe = p;
                j->up->state.store(1, std::memory_order_release);
                j->up.reset();
            } else {
                j->pipe = p;
            }
        }
        s.cv.notify_all();
        if (!urgent && !next_urgent) pace_shader_work();   // a key-file pipeline built ahead: nothing waits for it yet
    }
}

// The summary line every 30 s: what was deferred, built at the draw and built in the background since the last one (session totals in brackets).
void log_summary_locked(const State& s) {
    struct Snap { uint64_t deferred = 0, linked = 0, whole_draw = 0, whole_bg = 0, parts_bg = 0, upgrades = 0; };
    static Snap last;
    const GplStats g = gpl_stats();
    Snap now;
    now.deferred = g.draws_deferred;
    now.linked = g.linked;
    now.whole_draw = pipelines_built_at_draw();
    now.whole_bg = s.stats.built;
    now.parts_bg = g.parts_ahead;
    now.upgrades = g.upgrades_done;
    size_t waiting = 0;
    for (const auto& j : s.rec_jobs)
        if (j && j->state <= 1) ++waiting;
    auto d = [](uint64_t a, uint64_t b) { return static_cast<unsigned long long>(a - b); };
    auto u = [](uint64_t a) { return static_cast<unsigned long long>(a); };
    NXLOG_I("nvn.pipe", "pipelines, last 30 s (session): draws deferred %llu (%llu), linked at the draw %llu (%llu), built whole at the draw %llu (%llu); "
                        "background builds %llu (%llu): whole %llu, parts %llu, upgrades %llu; keys known %zu (%llu from the file, %llu new), %zu still to build",
            d(now.deferred, last.deferred), u(now.deferred), d(now.linked, last.linked), u(now.linked), d(now.whole_draw, last.whole_draw), u(now.whole_draw),
            d(now.whole_bg + now.parts_bg + now.upgrades, last.whole_bg + last.parts_bg + last.upgrades), u(now.whole_bg + now.parts_bg + now.upgrades),
            d(now.whole_bg, last.whole_bg), d(now.parts_bg, last.parts_bg), d(now.upgrades, last.upgrades), s.recs.size(), u(s.stats.loaded), u(s.stats.recorded),
            waiting);
    last = now;
}

void saver_main() {
    log_set_thread_name("nvn-cache-save");
    State& s = S();
    std::unique_lock<std::mutex> lk(s.mu);
    uint64_t logged = 0;
    auto next_summary = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (!s.stop) {
        s.cv.wait_for(lk, std::chrono::seconds(2), [&] { return s.stop; });
        if (s.stop) break;
        const uint64_t sig = s.stats.recorded + s.stats.queued * 3 + s.stats.built * 5 + s.stats.taken * 7 + s.stats.waited * 11 + s.stats.claimed * 13 +
                             s.stats.linked_meanwhile * 17 + s.stats.promoted * 19 + s.stats.skipped_busy * 23;
        if (sig != logged) {                       // the process may end without a shutdown: say what the prewarm did while it runs
            logged = sig;
            NXLOG_I(kTag, "prewarm so far: %llu recorded, %llu loaded, %llu queued (%llu moved ahead), %llu built ahead (%llu failed), %llu taken by draws (%llu waited %.1f ms), "
                          "%llu linked from parts while building, %llu built by the draw itself, %llu draws skipped while their build ran",
                    static_cast<unsigned long long>(s.stats.recorded), static_cast<unsigned long long>(s.stats.loaded), static_cast<unsigned long long>(s.stats.queued),
                    static_cast<unsigned long long>(s.stats.promoted), static_cast<unsigned long long>(s.stats.built), static_cast<unsigned long long>(s.stats.failed),
                    static_cast<unsigned long long>(s.stats.taken), static_cast<unsigned long long>(s.stats.waited), s.stats.wait_ms,
                    static_cast<unsigned long long>(s.stats.linked_meanwhile), static_cast<unsigned long long>(s.stats.claimed),
                    static_cast<unsigned long long>(s.stats.skipped_busy));
        }
        gpl_progress_log();
        compute_progress_log();
        if (std::chrono::steady_clock::now() >= next_summary) {
            next_summary += std::chrono::seconds(30);
            log_summary_locked(s);
        }
        if (pipeline_cache_dirty()) {
            lk.unlock();
            pipeline_cache_save();
            lk.lock();
        }
    }
}

}  // namespace

void prewarm_init() {
    State& s = S();
    std::vector<Rec> parts;
    {
        std::lock_guard<std::mutex> lk(s.mu);
        if (s.inited) return;
        s.inited = true;
        s.stop = false;
        s.enabled = config_get_bool("nvn", "prewarm", true);
        s.path = config_get_str("nvn", "pipeline_keys", "pipeline_keys.bin");
        if (!s.enabled || s.path.empty()) {
            s.enabled = false;
            return;
        }
        load_file(s);
        // [nvn] prewarm_boot = false: a key waits until the game sets one of its shaders (the old behaviour)
        const bool boot = config_get_bool("nvn", "prewarm_boot", true);
        s.rec_jobs.resize(s.recs.size());
        for (size_t i = 0; i < s.recs.size(); ++i) {
            auto j = std::make_shared<Job>();
            j->rec = s.recs[i];
            j->digest = digest_of(j->rec.h, j->rec.rest);
            s.rec_jobs[i] = j;
            s.jobs[j->digest].push_back(j);
            if (boot) {
                j->in_queue = true;
                s.queue.push_back(j);
                parts.push_back(j->rec);
            }
        }
        s.stats.queued = boot ? s.recs.size() : 0;
        const unsigned hw = std::max(1u, std::thread::hardware_concurrency());
        const int64_t want = config_get_int("nvn", "prewarm_threads", std::clamp<int64_t>(hw / 4, 1, 6));   // was hw / 6, 1 to 4 (2 on 16 threads)
        for (int64_t i = 0; i < want; ++i) s.workers.emplace_back(worker_main);
        s.saver = std::thread(saver_main);
        NXLOG_I(kTag, "prewarm: %zu recorded pipelines from %s, %zu worker threads; %s", s.recs.size(), s.path.c_str(), s.workers.size(),
                boot ? "all queued from boot, in the order they were first used" : "each queued when the game sets one of its shaders ([nvn] prewarm_boot is false)");
    }
    for (const Rec& r : parts) queue_parts(r, false);           // outside s.mu: the pipeline-library side takes its own lock
}

void prewarm_record(const GraphicsKey& key) {
    Rec r;
    if (!rec_of(key, &r)) return;                               // the record has no room for tessellation stages
    State& s = S();
    std::lock_guard<std::mutex> lk(s.mu);
    if (!s.enabled) return;
    if (s.recs.size() >= kMaxRecords || !s.digests.insert(digest_of(r.h, r.rest)).second) return;
    s.recs.push_back(r);
    s.rec_jobs.push_back(nullptr);                              // built or linked at its draw this session
    ++s.stats.recorded;
    append_record(s, r);
}

size_t prewarm_program(const ShaderInfo* const stages[6]) {
    if (!stages || stages[3] || stages[4]) return 0;            // tessellated programs are not recorded
    prewarm_init();
    State& s = S();
    std::vector<Rec> ahead;
    {
        std::lock_guard<std::mutex> lk(s.mu);
        if (!s.enabled || s.stop) return 0;
        // The game is about to draw with these shaders: every recorded key that has one of them goes first in line.
        for (int i = 0; i < 3; ++i) {
            if (!stages[i]) continue;
            auto range = s.by_any.equal_range(parse_hash(stages[i]->hash));
            for (auto it = range.first; it != range.second; ++it) {
                const std::shared_ptr<Job>& j = s.rec_jobs[it->second];
                if (!j || j->state != 0 || j->promoted) continue;
                j->promoted = true;
                if (!j->in_queue) {
                    j->in_queue = true;
                    ++s.stats.queued;
                }
                s.queue.push_front(j);
                ++s.stats.promoted;
                ahead.push_back(j->rec);
            }
        }
    }
    if (ahead.empty()) return 0;
    s.cv.notify_all();
    for (const Rec& r : ahead) queue_parts(r, true);
    return ahead.size();
}

bool prewarm_take(const GraphicsKey& key, VkPipeline* out, const std::function<bool()>& can_link, std::shared_ptr<PipeUpgrade>* later, bool* busy) {
    if (busy) *busy = false;
    Rec want;
    if (!rec_of(key, &want)) return false;
    const uint64_t digest = digest_of(want.h, want.rest);
    State& s = S();
    std::unique_lock<std::mutex> lk(s.mu);
    if (!s.enabled) return false;
    std::shared_ptr<Job> j;
    {
        auto it = s.jobs.find(digest);
        if (it == s.jobs.end()) return false;
        for (const auto& e : it->second)
            if (std::memcmp(&e->rec, &want, sizeof want) == 0) { j = e; break; }
    }
    if (!j) return false;
    bool asked = false;
    for (;;) {
        if (j->state == 2) {
            erase_job_locked(s, j);
            if (!j->pipe) return false;                          // the build failed: the draw tries itself
            *out = j->pipe;
            j->pipe = VK_NULL_HANDLE;
            ++s.stats.taken;
            return true;
        }
        if (j->state == 3) return false;
        if (!asked && can_link && later) {                       // queued or building: can the draw link it from its parts now?
            asked = true;
            lk.unlock();
            const bool link = can_link();                        // takes the module and pipeline-library locks
            lk.lock();
            if (j->state == 2 || j->state == 3) continue;
            if (link) {
                j->up = std::make_shared<PipeUpgrade>();
                *later = j->up;
                erase_job_locked(s, j);
                ++s.stats.linked_meanwhile;
                return false;
            }
        }
        if (j->state == 0) {                                     // still queued: build it here instead of behind the others
            j->state = 3;
            erase_job_locked(s, j);
            ++s.stats.claimed;
            return false;
        }
        if (busy) {                                              // being built and not linkable: the draw is skipped, the next one asks again
            *busy = true;
            ++s.stats.skipped_busy;
            return false;
        }
        const auto t0 = std::chrono::steady_clock::now();        // being built: wait for it
        const bool on_rt = nxrt::hitch_on_render_thread();
        const uint64_t hp0 = on_rt ? nxrt::hitch_ticks() : 0;
        {
            NXFT("prewarm.wait");
            s.cv.wait(lk, [&] { return j->state == 2 || s.stop; });
        }
        if (on_rt) nxrt::hitch_phase_add(nxrt::kHpRenderPipeline, nxrt::hitch_ticks() - hp0);
        s.stats.wait_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        ++s.stats.waited;
        if (j->state != 2) return false;
    }
}

void prewarm_shutdown() {
    State& s = S();
    std::vector<std::thread> workers;
    std::thread saver;
    {
        std::lock_guard<std::mutex> lk(s.mu);
        if (!s.inited) return;
        s.stop = true;
        workers.swap(s.workers);
        saver = std::move(s.saver);
        s.queue.clear();
    }
    s.cv.notify_all();
    for (auto& t : workers)
        if (t.joinable()) t.join();
    if (saver.joinable()) saver.join();
    std::lock_guard<std::mutex> lk(s.mu);
    for (auto& [h, vec] : s.jobs)
        for (auto& j : vec)
            if (j->state == 2 && j->pipe) vkDestroyPipeline(vkdev(), j->pipe, nullptr);     // built and never used
    s.jobs.clear();
    NXLOG_I(kTag, "prewarm: %llu recorded, %llu loaded, %llu queued, %llu built ahead (%llu failed), %llu taken (%llu waited %.1f ms), %llu linked from parts while building, "
                  "%llu taken over by a draw",
            static_cast<unsigned long long>(s.stats.recorded), static_cast<unsigned long long>(s.stats.loaded), static_cast<unsigned long long>(s.stats.queued),
            static_cast<unsigned long long>(s.stats.built), static_cast<unsigned long long>(s.stats.failed), static_cast<unsigned long long>(s.stats.taken),
            static_cast<unsigned long long>(s.stats.waited), s.stats.wait_ms, static_cast<unsigned long long>(s.stats.linked_meanwhile),
            static_cast<unsigned long long>(s.stats.claimed));
    s.inited = false;
    s.stats = PrewarmStats{};
    s.recs.clear();
    s.rec_jobs.clear();
    s.by_any.clear();
    s.digests.clear();
}

PrewarmStats prewarm_stats() {
    State& s = S();
    std::lock_guard<std::mutex> lk(s.mu);
    return s.stats;
}

// The game set a program's shaders: its recorded pipelines go first in line. Programs with both a vertex and a fragment shader also get
// their shader parts queued by the pipeline-library side when the key file has nothing for them.
void prewarm_program_shaders(const ShaderInfo* const stages[6]) {
    if (stages && stages[5]) compute_prebuild(stages[5]);       // a compute program: its pipeline on a background thread ([nvn] compute_async)
    gpl_program(stages, prewarm_program(stages) != 0);
}

void flush_caches() { pipeline_cache_flush(); }

// Gauges (nxrt/gauge.h). State is never destroyed, so the callbacks stay valid for the life of the process.
namespace {
const bool g_prewarm_gauges = [] {
    nxrt::gauge_register("nvn.prewarm.records", [] {
        State& s = S();
        std::lock_guard<std::mutex> lk(s.mu);
        return static_cast<int64_t>(s.recs.size());
    });
    nxrt::gauge_register("nvn.prewarm.records.bytes", [] {
        State& s = S();
        std::lock_guard<std::mutex> lk(s.mu);
        return static_cast<int64_t>(s.recs.size() * sizeof(Rec));
    });
    nxrt::gauge_register("nvn.prewarm.digests", [] {
        State& s = S();
        std::lock_guard<std::mutex> lk(s.mu);
        return static_cast<int64_t>(s.digests.size());
    });
    nxrt::gauge_register("nvn.prewarm.queue", [] {
        State& s = S();
        std::lock_guard<std::mutex> lk(s.mu);
        return static_cast<int64_t>(s.queue.size());
    });
    nxrt::gauge_register("nvn.prewarm.jobs", [] {
        State& s = S();
        std::lock_guard<std::mutex> lk(s.mu);
        return static_cast<int64_t>(s.jobs.size());
    });
    return true;
}();
}  // namespace

}  // namespace nxrt::nvn::be::gpu
