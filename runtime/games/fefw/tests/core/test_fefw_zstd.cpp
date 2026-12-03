// SPDX-License-Identifier: GPL-3.0-or-later
// Unit tests for nxrt::games::fefw::decompress_zst (single-shot and streaming fallback when content size is omitted).
#include <zstd.h>

#include <cstdint>
#include <cstring>
#include <vector>

#include "fefw_game.h"
#include "test_framework.h"

NXTEST_GROUP(fefw_zstd)

namespace {

using nxrt::games::fefw::decompress_zst;
using nxrt::games::fefw::kMaxFontBytes;

std::vector<uint8_t> make_pattern(size_t n, uint32_t seed) {
    std::vector<uint8_t> v(n);
    uint32_t x = seed * 2654435761u + 1u;
    for (size_t i = 0; i < n; ++i) {
        x = x * 1103515245u + 12345u;
        // Mix repeating runs with pseudo-random bytes so zstd compresses realistically across multiple blocks.
        v[i] = (i & 7u) < 4u ? static_cast<uint8_t>((i >> 4) + seed) : static_cast<uint8_t>(x >> 16);
    }
    return v;
}

// Compresses `src` with ZSTD_c_contentSizeFlag = 0 so ZSTD_getFrameContentSize returns ZSTD_CONTENTSIZE_UNKNOWN.
std::vector<uint8_t> compress_streaming_no_content_size(const std::vector<uint8_t>& src, int level = 3) {
    ZSTD_CCtx* cctx = ZSTD_createCCtx();
    CHECK(cctx != nullptr);
    if (!cctx) return {};
    const bool p1 = !ZSTD_isError(ZSTD_CCtx_setParameter(cctx, ZSTD_c_compressionLevel, level));
    const bool p2 = !ZSTD_isError(ZSTD_CCtx_setParameter(cctx, ZSTD_c_contentSizeFlag, 0));
    CHECK(p1 && p2);
    if (!p1 || !p2) {
        ZSTD_freeCCtx(cctx);
        return {};
    }
    std::vector<uint8_t> out;
    std::vector<uint8_t> chunk(ZSTD_CStreamOutSize());
    ZSTD_inBuffer in{src.data(), src.size(), 0};
    for (;;) {
        ZSTD_outBuffer ob{chunk.data(), chunk.size(), 0};
        const size_t rem = ZSTD_compressStream2(cctx, &ob, &in, ZSTD_e_end);
        CHECK(!ZSTD_isError(rem));
        if (ZSTD_isError(rem)) {
            ZSTD_freeCCtx(cctx);
            return {};
        }
        out.insert(out.end(), chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(ob.pos));
        if (rem == 0) break;
    }
    ZSTD_freeCCtx(cctx);
    CHECK_EQ(ZSTD_getFrameContentSize(out.data(), out.size()), ZSTD_CONTENTSIZE_UNKNOWN);
    return out;
}

std::vector<uint8_t> compress_oneshot(const std::vector<uint8_t>& src) {
    std::vector<uint8_t> out(ZSTD_compressBound(src.size()));
    const size_t n = ZSTD_compress(out.data(), out.size(), src.data(), src.size(), 3);
    CHECK(!ZSTD_isError(n));
    if (ZSTD_isError(n)) return {};
    out.resize(n);
    CHECK_EQ(ZSTD_getFrameContentSize(out.data(), out.size()), static_cast<unsigned long long>(src.size()));
    return out;
}

}  // namespace

NXTEST(decompress_zst_known_content_size_and_limits) {
    const std::vector<uint8_t> raw = make_pattern(4096, 1);
    const std::vector<uint8_t> comp = compress_oneshot(raw);
    std::vector<uint8_t> out;

    CHECK(decompress_zst(comp, out));
    CHECK(out == raw);

    // Exact boundary passes; one byte below fails and clears output.
    CHECK(decompress_zst(comp, out, raw.size()));
    CHECK(out == raw);
    CHECK(!decompress_zst(comp, out, raw.size() - 1));
    CHECK(out.empty());

    // Empty and corrupt inputs fail cleanly.
    CHECK(!decompress_zst({}, out));
    CHECK(out.empty());
    std::vector<uint8_t> corrupt = comp;
    corrupt[0] ^= 0xFF;
    CHECK(!decompress_zst(corrupt, out));
    CHECK(out.empty());
    std::vector<uint8_t> truncated(comp.begin(), comp.begin() + static_cast<std::ptrdiff_t>(comp.size() / 2));
    CHECK(!decompress_zst(truncated, out));
    CHECK(out.empty());
}

NXTEST(decompress_zst_streaming_multichunk_and_multiframe) {
    // Larger than 3 * ZSTD_DStreamOutSize() (~384 KiB) so the streaming loop spans multiple output chunks.
    const size_t large_len = ZSTD_DStreamOutSize() * 3 + 12345;
    const std::vector<uint8_t> large = make_pattern(large_len, 7);
    const std::vector<uint8_t> comp_large = compress_streaming_no_content_size(large);
    std::vector<uint8_t> out;

    CHECK(decompress_zst(comp_large, out));
    CHECK(out == large);

    // Exact boundary passes; one byte below fails and clears output.
    CHECK(decompress_zst(comp_large, out, large.size()));
    CHECK(out == large);
    CHECK(!decompress_zst(comp_large, out, large.size() - 1));
    CHECK(out.empty());

    // Two concatenated streaming frames without content sizes decode as one stream.
    const std::vector<uint8_t> part1 = make_pattern(2048, 2);
    const std::vector<uint8_t> part2 = make_pattern(3072, 3);
    std::vector<uint8_t> concat = compress_streaming_no_content_size(part1);
    const std::vector<uint8_t> c2 = compress_streaming_no_content_size(part2);
    concat.insert(concat.end(), c2.begin(), c2.end());
    std::vector<uint8_t> expected = part1;
    expected.insert(expected.end(), part2.begin(), part2.end());

    CHECK(decompress_zst(concat, out));
    CHECK(out == expected);
}

NXTEST(decompress_zst_streaming_rejects_truncated_garbage_and_oversized) {
    const size_t large_len = ZSTD_DStreamOutSize() * 2 + 4096;
    const std::vector<uint8_t> large = make_pattern(large_len, 19);
    const std::vector<uint8_t> comp = compress_streaming_no_content_size(large);
    std::vector<uint8_t> out;

    // Truncated at several points (header-only, mid-stream, and 1 byte short of end).
    for (size_t cut : {size_t{4}, comp.size() / 2, comp.size() - 1}) {
        std::vector<uint8_t> trunc(comp.begin(), comp.begin() + static_cast<std::ptrdiff_t>(cut));
        CHECK(!decompress_zst(trunc, out));
        CHECK(out.empty());
    }

    // Trailing non-zstd garbage after a complete streaming frame is rejected.
    std::vector<uint8_t> trailing = comp;
    trailing.insert(trailing.end(), {0xDE, 0xAD, 0xBE, 0xEF});
    CHECK(!decompress_zst(trailing, out));
    CHECK(out.empty());

    // Streaming payload larger than the default kMaxFontBytes (64 MiB) is rejected without allocating past the cap.
    const std::vector<uint8_t> over_cap_raw(kMaxFontBytes + 4096, 0);
    const std::vector<uint8_t> over_cap_comp = compress_streaming_no_content_size(over_cap_raw, 1);
    CHECK(!decompress_zst(over_cap_comp, out));
    CHECK(out.empty());
}
