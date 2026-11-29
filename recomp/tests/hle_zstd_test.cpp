// SPDX-License-Identifier: GPL-3.0-or-later
// Unit test for nx_hle_zstd_multiframe's repeated-error trap guard in game-build/fefw/src/fefw_hle.cpp.
//
//   clang++ -O2 -std=c++20 -DZSTD_DISABLE_ASM -DZSTD_LEGACY_SUPPORT=0 \
//       -I recomp/include -I game-build/fefw/third_party/zstd \
//       recomp/tests/hle_zstd_test.cpp game-build/fefw/src/fefw_hle.cpp \
//       game-build/fefw/third_party/zstd/common/*.c game-build/fefw/third_party/zstd/decompress/*.c \
//       -o hle_zstd_test
#include <nxrecomp/ctx.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include "zstd.h"

extern "C" void nx_hle_zstd_multiframe(Ctx* c, void (*orig)(Ctx*));

namespace {

int g_traps = 0;
int g_orig_calls = 0;
std::string g_last_trap_msg;
uint64_t g_last_trap_addr = 0;

void fail_orig(Ctx* c) {
    ++g_orig_calls;
    // ZSTD_error_corruption_detected (-20)
    c->x[0] = static_cast<uint64_t>(-20LL);
}

void ok_orig(Ctx* c) {
    ++g_orig_calls;
    c->x[0] = 4;
}

void init_dctx_buf(uint8_t* dctx_buf) {
    std::memset(dctx_buf, 0, 0x8000);
    // format at +0x7598 = 0 (ZSTD_f_zstd1), maxWindowSize at +0x7638 = (1 << 27) + 1
    uint64_t max_win = (1ULL << 27) + 1;
    std::memcpy(dctx_buf + 0x7638, &max_win, sizeof(max_win));
}

Ctx make_ctx(void* dctx, void* dst, size_t dst_cap, const void* src, size_t src_size) {
    Ctx c{};
    c.x[0] = reinterpret_cast<uint64_t>(dctx);
    c.x[1] = reinterpret_cast<uint64_t>(dst);
    c.x[2] = dst_cap;
    c.x[3] = reinterpret_cast<uint64_t>(src);
    c.x[4] = src_size;
    return c;
}

#define CHECK(cond)                                                                         \
    do {                                                                                    \
        if (!(cond)) {                                                                      \
            std::fprintf(stderr, "FAIL at %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
            return 1;                                                                       \
        }                                                                                   \
    } while (0)

}  // namespace

extern "C" void guest_trap(const char* what, uint64_t addr) {
    ++g_traps;
    g_last_trap_msg = what ? what : "";
    g_last_trap_addr = addr;
}

int main() {
    alignas(16) uint8_t dctx[0x8000];
    init_dctx_buf(dctx);

    uint8_t dst[64]{};
    // Valid empty-frame-or-corrupt input: corrupt magic + payload
    const uint8_t bad1[16] = {0x28, 0xB5, 0x2F, 0xFD, 0x20, 0x04, 0xFF, 0xFF, 0xAA, 0xBB, 0xCC, 0xDD, 0x11, 0x22, 0x33, 0x44};
    const uint8_t bad2[16] = {0x28, 0xB5, 0x2F, 0xFD, 0x20, 0x04, 0xEE, 0xEE, 0xAA, 0xBB, 0xCC, 0xDD, 0x11, 0x22, 0x33, 0x44};

    // 1. Three consecutive identical failures do not trap; a 4th does.
    for (int i = 0; i < 3; ++i) {
        Ctx c = make_ctx(dctx, dst, sizeof(dst), bad1, sizeof(bad1));
        nx_hle_zstd_multiframe(&c, &fail_orig);
        CHECK(g_traps == 0);
        CHECK(ZSTD_isError(static_cast<size_t>(c.x[0])));
    }
    {
        Ctx c = make_ctx(dctx, dst, sizeof(dst), bad1, sizeof(bad1));
        nx_hle_zstd_multiframe(&c, &fail_orig);
        CHECK(g_traps == 1);
        CHECK(g_last_trap_addr == 0x71000c6a60ULL);
        CHECK(g_last_trap_msg.find("error loop") != std::string::npos);
        CHECK(g_last_trap_msg.find("Data corruption detected") != std::string::npos);
    }

    // 2. Alternating inputs reset the streak and never trap.
    g_traps = 0;
    for (int i = 0; i < 10; ++i) {
        const uint8_t* src = (i & 1) ? bad1 : bad2;
        Ctx c = make_ctx(dctx, dst, sizeof(dst), src, sizeof(bad1));
        nx_hle_zstd_multiframe(&c, &fail_orig);
        CHECK(g_traps == 0);
    }

    // 3. A succeeding orig(c) fallback resets the streak and never traps.
    {
        Ctx c = make_ctx(dctx, dst, sizeof(dst), bad1, sizeof(bad1));
        nx_hle_zstd_multiframe(&c, &ok_orig);
        CHECK(g_traps == 0);
    }
    for (int i = 0; i < 3; ++i) {
        Ctx c = make_ctx(dctx, dst, sizeof(dst), bad1, sizeof(bad1));
        nx_hle_zstd_multiframe(&c, &fail_orig);
        CHECK(g_traps == 0);
    }
    {
        Ctx c = make_ctx(dctx, dst, sizeof(dst), bad1, sizeof(bad1));
        nx_hle_zstd_multiframe(&c, &ok_orig);
        CHECK(c.x[0] == 4);
        CHECK(g_traps == 0);
    }
    for (int i = 0; i < 3; ++i) {
        Ctx c = make_ctx(dctx, dst, sizeof(dst), bad1, sizeof(bad1));
        nx_hle_zstd_multiframe(&c, &fail_orig);
        CHECK(g_traps == 0);
    }

    // 4. A valid native decode does not call orig and resets the failure streak.
    // Minimal zstd frame: magic (4B) + FHD=0x20 (single-segment, 1B FCS) + FCS=5 +
    // raw last block header (size=5 -> (5<<3)|1 = 0x29, 0x00, 0x00) + "hello".
    const uint8_t valid_frame[] = {
        0x28, 0xB5, 0x2F, 0xFD, 0x20, 0x05, 0x29, 0x00, 0x00, 'h', 'e', 'l', 'l', 'o',
    };
    {
        std::memset(dst, 0, sizeof(dst));
        g_orig_calls = 0;
        Ctx c = make_ctx(dctx, dst, sizeof(dst), valid_frame, sizeof(valid_frame));
        nx_hle_zstd_multiframe(&c, &fail_orig);
        CHECK(g_orig_calls == 0);
        CHECK(g_traps == 0);
        CHECK(c.x[0] == 5);
        CHECK(std::memcmp(dst, "hello", 5) == 0);
    }
    for (int i = 0; i < 3; ++i) {
        Ctx c = make_ctx(dctx, dst, sizeof(dst), bad1, sizeof(bad1));
        nx_hle_zstd_multiframe(&c, &fail_orig);
        CHECK(g_traps == 0);
    }

    std::printf("hle_zstd_test: PASS\n");
    return 0;
}
