// SPDX-License-Identifier: GPL-3.0-or-later
// Vulkan device layer: GPU choice (default discrete, override honoured), image-format checks before creation, validation as an
// oracle (it really reports), buffers and one-shot submits, leak-free create/destroy.
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "extras/streamline_policy.h"
#include "extras/temporal.h"
#include "nxrt/gfx.h"
#include "nxrt/log.h"
#include "test_framework.h"
#include "video_alloc_stats.h"
NXTEST_GROUP(gfx_device)

using namespace nxrt::gfx;

namespace {

std::unique_ptr<Device> make_device(const char* gpu = "", int validation = 1) {
    DeviceDesc d;
    d.validation = validation;
    d.headless = 1;
    d.gpu = gpu;
    std::string err;
    auto dev = Device::create(d, &err);
    if (!dev) std::printf("    device creation failed: %s\n", err.c_str());
    return dev;
}

bool has_type(const Device& d, int type) {
    for (auto& g : d.gpus())
        if (g.type == type && g.can_present) return true;
    return false;
}

struct EnvOverride {
    std::string name;
    EnvOverride(const char* n, const char* v) : name(n) { _putenv_s(n, v); }
    ~EnvOverride() { _putenv_s(name.c_str(), ""); }
};

}  // namespace

NXTEST(gpu_rule_on_fake_lists) {
    const GpuCandidate igpu{"Intel(R) UHD Graphics 770", 1, 32ull << 30};
    const GpuCandidate dgpu{"NVIDIA GeForce RTX 3080", 2, 10ull << 30};
    const GpuCandidate dgpu2{"AMD Radeon RX 7900", 2, 20ull << 30};
    const GpuCandidate cpu{"llvmpipe", 4, 64ull << 30};
    bool matched = false;

    // Wonder's Windows port picked the first device, the iGPU; the rule must not depend on the order
    {
        const GpuCandidate xtx{"AMD Radeon RX 7900 XTX", 2, 24ull << 30}, xt{"AMD Radeon RX 7900 XT", 2, 20ull << 30};
        CHECK_EQ(pick_gpu({xtx, xt}, "AMD Radeon RX 7900 XT", &matched), 1u);
        CHECK_EQ(pick_gpu({xtx, xt}, "7900 xtx", &matched), 0u);
    }
    CHECK_EQ(pick_gpu({igpu, dgpu}, "", &matched), 1u);
    CHECK(matched);
    CHECK_EQ(pick_gpu({dgpu, igpu}, nullptr, &matched), 0u);
    CHECK_EQ(pick_gpu({cpu, igpu, dgpu}, "", nullptr), 2u);
    CHECK_EQ(pick_gpu({cpu, igpu}, "", nullptr), 1u);                 // no discrete: the integrated one, not the CPU
    CHECK_EQ(pick_gpu({igpu, dgpu, dgpu2}, "", nullptr), 2u);         // two discrete: more video memory
    CHECK_EQ(pick_gpu({}, "", nullptr), 0u);

    // overrides
    CHECK_EQ(pick_gpu({dgpu, igpu}, "integrated", &matched), 1u);
    CHECK(matched);
    CHECK_EQ(pick_gpu({igpu, dgpu}, "discrete", &matched), 1u);
    CHECK_EQ(pick_gpu({igpu, dgpu}, "0", &matched), 0u);
    CHECK_EQ(pick_gpu({igpu, dgpu}, "1", &matched), 1u);
    CHECK_EQ(pick_gpu({igpu, dgpu}, "uhd", &matched), 0u);
    CHECK_EQ(pick_gpu({igpu, dgpu}, "RTX 3080", &matched), 1u);
    CHECK_EQ(pick_gpu({igpu, dgpu}, "3080", &matched), 1u);          // more than two digits: a name part, not an index
    CHECK(matched);

    // an override that matches nothing falls back to the default and says so
    CHECK_EQ(pick_gpu({igpu, dgpu}, "voodoo", &matched), 1u);
    CHECK(!matched);
    CHECK_EQ(pick_gpu({igpu, dgpu}, "7", &matched), 1u);
    CHECK(!matched);
    CHECK_EQ(pick_gpu({igpu}, "discrete", &matched), 0u);
    CHECK(!matched);
}

NXTEST(default_device_is_the_discrete_gpu) {
    auto dev = make_device();
    REQUIRE(dev != nullptr);
    for (auto& g : dev->gpus())
        std::printf("    GPU %u: %s, type %d, %.1f GiB, usable %d%s\n", g.index, g.name.c_str(), g.type,
                    static_cast<double>(g.vram_bytes) / (1 << 30), g.can_present ? 1 : 0, g.index == dev->gpu().index ? "  <- chosen" : "");
    if (!has_type(*dev, 2)) {
        nxtest::skip("no discrete GPU on this machine");
        return;
    }
    CHECK_EQ(dev->gpu().type, 2);
    CHECK(dev->gpu_override_matched());
    CHECK_EQ(std::string(dev->properties().deviceName), dev->gpu().name);
}

NXTEST(override_picks_the_integrated_gpu_and_the_scene_style_device_works_on_it) {
    {
        auto probe = make_device();
        REQUIRE(probe != nullptr);
        if (!has_type(*probe, 1) || !has_type(*probe, 2)) {
            nxtest::skip("needs one integrated and one discrete GPU");
            return;
        }
    }
    auto dev = make_device("integrated");
    REQUIRE(dev != nullptr);
    CHECK_EQ(dev->gpu().type, 1);
    CHECK(dev->gpu_override_matched());
    // the device on the iGPU is a working device: a one-shot submit goes through and validation stays clean
    bool ran = false;
    CHECK(dev->submit_once([&](VkCommandBuffer) { ran = true; }));
    CHECK(ran);
    CHECK_EQ(dev->validation_stats().errors, 0ull);

    // by name: the integrated GPU's own name (Intel's or AMD's), which no discrete GPU of the machine has
    const std::string igpu_name = dev->gpu().name;
    auto by_name = make_device(igpu_name.c_str());
    REQUIRE(by_name != nullptr);
    CHECK_EQ(by_name->gpu().type, 1);
    CHECK(by_name->gpu_override_matched());
    auto by_index = make_device(std::to_string(dev->gpu().index).c_str());
    REQUIRE(by_index != nullptr);
    CHECK_EQ(by_index->gpu().index, dev->gpu().index);
    auto discrete = make_device("discrete");
    REQUIRE(discrete != nullptr);
    CHECK_EQ(discrete->gpu().type, 2);
}

NXTEST(override_from_the_environment_and_a_bad_override) {
    {
        auto probe = make_device();
        REQUIRE(probe != nullptr);
        if (!has_type(*probe, 1)) {
            nxtest::skip("no integrated GPU to select");
            return;
        }
    }
    {
        EnvOverride e("NXRT_GFX_GPU", "integrated");
        auto dev = make_device("");   // empty override in the descriptor: the configuration decides
        REQUIRE(dev != nullptr);
        CHECK_EQ(dev->gpu().type, 1);
    }
    auto bad = make_device("no-such-gpu-xyz");
    REQUIRE(bad != nullptr);
    CHECK(!bad->gpu_override_matched());
    if (has_type(*bad, 2)) CHECK_EQ(bad->gpu().type, 2);   // falls back to the default rule
}

NXTEST(image_formats_are_checked_before_vkCreateImage) {
    auto dev = make_device();
    REQUIRE(dev != nullptr);
    std::printf("    %s: BC %d, ASTC-LDR %d, ETC2 %d\n", dev->properties().deviceName, dev->features().bc, dev->features().astc_ldr, dev->features().etc2);

    ImageDesc astc;
    astc.format = VK_FORMAT_ASTC_4x4_UNORM_BLOCK;   // what the console textures use; desktop NVIDIA has no ASTC
    astc.width = astc.height = 64;
    astc.name = "astc probe";
    Image img;
    std::string why;
    const FormatCheckStats before = dev->format_check_stats();
    const VkResult r = dev->create_image(astc, &img, &why);
    if (dev->features().astc_ldr) {
        CHECK_EQ(r, VK_SUCCESS);
        dev->destroy_image(img);
    } else {
        std::printf("    ASTC refused as expected: %s\n", why.c_str());
        CHECK_EQ(r, VK_ERROR_FORMAT_NOT_SUPPORTED);
        CHECK(!img);
        CHECK(!why.empty());
        CHECK_EQ(dev->format_check_stats().rejected, before.rejected + 1);
    }

    ImageDesc bc7;
    bc7.format = VK_FORMAT_BC7_UNORM_BLOCK;
    bc7.width = bc7.height = 256;
    bc7.mip_levels = 9;
    bc7.name = "bc7 probe";
    Image b;
    if (dev->features().bc) {
        CHECK_EQ(dev->create_image(bc7, &b, &why), VK_SUCCESS);
        CHECK(b.view != VK_NULL_HANDLE);
        dev->destroy_image(b);
    } else {
        CHECK_EQ(dev->create_image(bc7, &b, &why), VK_ERROR_FORMAT_NOT_SUPPORTED);
    }

    // limits: too big, too many mips, too many layers, bad sample count, a usage the format cannot have
    ImageDesc big;
    big.format = VK_FORMAT_R8G8B8A8_UNORM;
    big.width = 1u << 30;
    big.height = 1;
    CHECK(!dev->image_supported(big, &why));
    ImageDesc mips = big;
    mips.width = mips.height = 16;
    mips.mip_levels = 12;
    CHECK(!dev->image_supported(mips, &why));
    ImageDesc layers = mips;
    layers.mip_levels = 1;
    layers.array_layers = 1u << 20;
    CHECK(!dev->image_supported(layers, &why));
    ImageDesc samples = mips;
    samples.mip_levels = 1;
    samples.samples = VK_SAMPLE_COUNT_64_BIT;
    samples.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    CHECK(!dev->image_supported(samples, &why));
    ImageDesc storage_astc = astc;
    storage_astc.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    CHECK(!dev->image_supported(storage_astc, &why));
    ImageDesc zero = mips;
    zero.width = 0;
    CHECK(!dev->image_supported(zero, &why));
    ImageDesc good = mips;
    good.mip_levels = 1;
    CHECK(dev->image_supported(good, &why));

    // the answers are cached: the same question again costs no driver call
    const FormatCheckStats s0 = dev->format_check_stats();
    for (int i = 0; i < 10; ++i) CHECK(dev->image_supported(good, &why));
    const FormatCheckStats s1 = dev->format_check_stats();
    CHECK_EQ(s1.checks, s0.checks);
    CHECK_EQ(s1.cache_hits, s0.cache_hits + 10);
    CHECK_EQ(dev->validation_stats().errors, 0ull);
}

NXTEST(validation_layer_really_reports_errors) {
    // The "zero validation errors" oracle is only worth something when the layer is live: provoke one error and see it counted.
    auto dev = make_device();
    REQUIRE(dev != nullptr);
    if (!dev->validation_enabled()) {
        CHECK_MSG(false, "the Khronos validation layer is not installed: the validation oracle cannot run (install the Vulkan SDK)");
        return;
    }
    dev->validation_reset();
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = 0;   // VUID-VkBufferCreateInfo-size-00912
    bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    VkBuffer b = VK_NULL_HANDLE;
    vkCreateBuffer(dev->device(), &bi, nullptr, &b);
    if (b) vkDestroyBuffer(dev->device(), b, nullptr);
    const ValidationStats v = dev->validation_stats();
    std::printf("    provoked: %llu error(s): %s\n", static_cast<unsigned long long>(v.errors), v.first_error.substr(0, 90).c_str());
    CHECK(v.errors >= 1);
    dev->validation_reset();
    CHECK_EQ(dev->validation_stats().errors, 0ull);
}

NXTEST(buffers_and_one_shot_submit_round_trip) {
    auto dev = make_device();
    REQUIRE(dev != nullptr);
    Buffer up, down, gpu;
    constexpr VkDeviceSize kSize = 64 * 1024;
    REQUIRE(dev->create_buffer(kSize, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, MemoryUse::Upload, &up, "up") == VK_SUCCESS);
    REQUIRE(dev->create_buffer(kSize, VK_BUFFER_USAGE_TRANSFER_DST_BIT, MemoryUse::Readback, &down, "down") == VK_SUCCESS);
    REQUIRE(dev->create_buffer(kSize, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, MemoryUse::GpuOnly, &gpu, "gpu") == VK_SUCCESS);
    CHECK(up.mapped != nullptr);
    CHECK(down.mapped != nullptr);
    CHECK(gpu.mapped == nullptr);
    auto* p = static_cast<uint8_t*>(up.mapped);
    for (VkDeviceSize i = 0; i < kSize; ++i) p[i] = static_cast<uint8_t>(i * 7 + (i >> 8));
    dev->flush_buffer(up);
    CHECK(dev->submit_once([&](VkCommandBuffer cmd) {
        VkBufferCopy c = {0, 0, kSize};
        vkCmdCopyBuffer(cmd, up.buffer, gpu.buffer, 1, &c);
        VkMemoryBarrier2 mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        mb.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
        mb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        mb.dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
        mb.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
        VkDependencyInfo di = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        di.memoryBarrierCount = 1;
        di.pMemoryBarriers = &mb;
        vkCmdPipelineBarrier2(cmd, &di);
        vkCmdCopyBuffer(cmd, gpu.buffer, down.buffer, 1, &c);
    }));
    dev->invalidate_buffer(down);
    CHECK_EQ(std::memcmp(up.mapped, down.mapped, kSize), 0);
    dev->destroy_buffer(up);
    dev->destroy_buffer(down);
    dev->destroy_buffer(gpu);
    CHECK(!up);
    CHECK_EQ(dev->memory_stats().allocations, 0ull);
    CHECK_EQ(dev->validation_stats().errors, 0ull);
}

NXTEST(create_and_destroy_many_images_does_not_leak) {
    auto dev = make_device();
    REQUIRE(dev != nullptr);
    const Device::MemoryStats before = dev->memory_stats();
    for (int i = 0; i < 300; ++i) {
        ImageDesc d;
        d.format = (i % 3 == 0) ? VK_FORMAT_R8G8B8A8_UNORM : (i % 3 == 1 ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R16G16B16A16_SFLOAT);
        d.width = 32 + static_cast<uint32_t>(i % 64);
        d.height = 16 + static_cast<uint32_t>(i % 32);
        d.mip_levels = 1 + static_cast<uint32_t>(i % 4);
        d.array_layers = 1 + static_cast<uint32_t>(i % 3);
        d.name = "leak probe";
        Image img;
        std::string why;
        REQUIRE(dev->create_image(d, &img, &why) == VK_SUCCESS);
        dev->destroy_image(img);
    }
    const Device::MemoryStats after = dev->memory_stats();
    CHECK_EQ(after.allocations, before.allocations);
    CHECK_EQ(after.bytes, before.bytes);
    CHECK_EQ(dev->validation_stats().errors, 0ull);
}

// Measurement (no checks beyond success): the time of each image creation for 600 BC7 textures of 2048x2048 with mips (3.3 GB): new memory
// blocks show as the slow ones. Prints the distribution and the slowest creations.
NXTEST(image_creation_times_bc7_area_load) {
    auto dev = make_device("", 0);
    REQUIRE(dev != nullptr);
    std::vector<Image> imgs;
    std::vector<double> ms;
    for (int i = 0; i < 600; ++i) {
        ImageDesc d;
        d.format = VK_FORMAT_BC7_SRGB_BLOCK;
        d.width = 2048;
        d.height = 2048;
        d.mip_levels = 12;
        d.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        d.name = "timing probe";
        Image img;
        std::string why;
        const auto t0 = std::chrono::steady_clock::now();
        const VkResult r = dev->create_image(d, &img, &why);
        ms.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        if (r != VK_SUCCESS) break;
        imgs.push_back(img);
    }
    std::vector<double> s = ms;
    std::sort(s.begin(), s.end());
    double tot = 0;
    for (double v : s) tot += v;
    std::printf("    %zu images: total %.1f ms, median %.3f, p90 %.3f, p99 %.3f, max %.1f ms; slow (>1 ms):", ms.size(), tot, s[s.size() / 2],
                s[s.size() * 9 / 10], s[s.size() * 99 / 100], s.back());
    for (size_t i = 0; i < ms.size(); ++i)
        if (ms[i] > 1.0) std::printf(" #%zu %.1f", i, ms[i]);
    std::printf("\n");
    for (Image& img : imgs) dev->destroy_image(img);
}

NXTEST(image_pools_isolate_blocks_and_free_to_os) {
    auto dev = make_device("", 0);
    REQUIRE(dev != nullptr);
    const Device::MemoryStats before = dev->memory_stats();

    auto make_tex = [&](ImagePool pool, uint32_t dim, uint32_t mips, VkFormat fmt, uint64_t approx, Image* out) {
        ImageDesc d;
        d.format = fmt;
        d.width = dim;
        d.height = dim;
        d.mip_levels = mips;
        d.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        if (pool == ImagePool::Default) d.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        d.pool = pool;
        d.approx_bytes = approx;
        d.name = "pool isolation probe";
        std::string why;
        CHECK(dev->create_image(d, out, &why) == VK_SUCCESS);
    };

    // Permanent default target, small texture, and demoted stand-in stay alive throughout.
    Image def, sml, dmd, huge;
    make_tex(ImagePool::Default, 1024, 1, VK_FORMAT_R8G8B8A8_UNORM, 4ull << 20, &def);
    make_tex(ImagePool::Small, 256, 9, VK_FORMAT_BC7_SRGB_BLOCK, 90ull << 10, &sml);
    make_tex(ImagePool::Demoted, 256, 9, VK_FORMAT_BC7_SRGB_BLOCK, 90ull << 10, &dmd);
    REQUIRE(def && sml && dmd);

    // Twelve demotable 2048x2048 BC7 textures (~5.5 MiB each, ~66 MiB total) span multiple Demotable VMA blocks,
    // isolated from Default, Small, and Demoted.
    std::vector<Image> dems(12);
    for (int i = 0; i < 12; ++i) {
        make_tex(ImagePool::Demotable, 2048, 12, VK_FORMAT_BC7_SRGB_BLOCK, 5600ull << 10, &dems[i]);
        REQUIRE(dems[i]);
    }

    // An oversized Demotable texture (> half of 32 MiB block) takes a dedicated allocation.
    make_tex(ImagePool::Demotable, 4096, 13, VK_FORMAT_BC7_SRGB_BLOCK, 22ull << 20, &huge);
    REQUIRE(huge);

    const ImageBlockInfo b_def = dev->image_block_info(def);
    const ImageBlockInfo b_sml = dev->image_block_info(sml);
    const ImageBlockInfo b_dmd = dev->image_block_info(dmd);
    const ImageBlockInfo b_dem0 = dev->image_block_info(dems[0]);
    const ImageBlockInfo b_huge = dev->image_block_info(huge);

    uint32_t same_block_as_0 = 0;
    for (const Image& img : dems)
        if (dev->image_block_info(img).block_id == b_dem0.block_id) ++same_block_as_0;

    CHECK(dems[0].pool == ImagePool::Demotable);
    CHECK(sml.pool == ImagePool::Small);
    CHECK(dmd.pool == ImagePool::Demoted);
    CHECK(b_dem0.isolated);
    CHECK(!b_dem0.dedicated);
    CHECK(b_dem0.block_id != 0);
    CHECK_EQ(b_dem0.block_allocs, same_block_as_0);
    CHECK(b_dem0.block_id != b_def.block_id);
    CHECK(b_dem0.block_id != b_sml.block_id);
    CHECK(b_dem0.block_id != b_dmd.block_id);
    CHECK(b_sml.block_id != b_dmd.block_id);
    CHECK(b_huge.dedicated);
    CHECK(b_huge.isolated);
    CHECK_EQ(b_huge.block_allocs, 1u);

    VideoAllocStats st{};
    dev->alloc_stats(&st);
    CHECK(st.valid);
    const uint32_t dem_blocks_before = st.demotable.blocks;
    CHECK(dem_blocks_before >= 2u);
    CHECK(st.small.blocks >= 2u);

    // Destroying only the Demotable images returns all extra VMA blocks to the OS immediately (VMA keeps at most 1
    // empty block cached under budget) even while Default, Small, and Demoted images stay alive.
    for (Image& img : dems) dev->destroy_image(img);
    dev->destroy_image(huge);
    dev->alloc_stats(&st);
    CHECK(st.demotable.blocks <= 1u);
    CHECK(st.demotable.blocks < dem_blocks_before);
    CHECK_EQ(st.demotable.allocs, 0u);
    CHECK(st.small.blocks >= 2u);

    // Generation compaction + reap: allocate 18 Demotable images (~99 MiB -> 4 blocks in gen 1), destroy most so
    // only 4 survive (1 per block), advance to gen 2, pack 4 replacements into 1 block, destroy old gen 1 images,
    // and verify reap_demotable_pools() destroys the empty gen 1 VmaPool (freeing even VMA's cached empty block).
    std::vector<Image> wave1(18);
    for (int i = 0; i < 18; ++i) {
        make_tex(ImagePool::Demotable, 2048, 12, VK_FORMAT_BC7_SRGB_BLOCK, 5600ull << 10, &wave1[i]);
        REQUIRE(wave1[i]);
    }
    const uint32_t gen1 = wave1[0].pool_gen;
    CHECK(gen1 >= 1u);
    // Keep one texture from each distinct block in wave1, destroy the rest to create max fragmentation.
    std::vector<Image> survivors;
    std::vector<uint64_t> seen_blocks;
    for (Image& img : wave1) {
        const uint64_t bid = dev->image_block_info(img).block_id;
        if (std::find(seen_blocks.begin(), seen_blocks.end(), bid) == seen_blocks.end()) {
            seen_blocks.push_back(bid);
            survivors.push_back(img);
            img = Image{};
        } else {
            dev->destroy_image(img);
        }
    }
    REQUIRE(survivors.size() >= 3u);
    DemotablePoolStats ds = dev->demotable_pool_stats();
    CHECK_EQ(ds.active_blocks, static_cast<uint64_t>(survivors.size()));
    const uint32_t gen2 = dev->advance_demotable_pool_gen();
    CHECK(gen2 > gen1);
    ds = dev->demotable_pool_stats();
    CHECK_EQ(ds.draining_pools, 1u);

    std::vector<Image> packed(survivors.size());
    for (size_t i = 0; i < survivors.size(); ++i) {
        make_tex(ImagePool::Demotable, 2048, 12, VK_FORMAT_BC7_SRGB_BLOCK, 5600ull << 10, &packed[i]);
        REQUIRE(packed[i]);
        CHECK_EQ(packed[i].pool_gen, gen2);
        dev->destroy_image(survivors[i]);
    }
    CHECK_EQ(dev->reap_demotable_pools(), 1u);
    ds = dev->demotable_pool_stats();
    CHECK_EQ(ds.draining_pools, 0u);
    CHECK(ds.total_blocks < static_cast<uint64_t>(seen_blocks.size()));
    for (Image& img : packed) dev->destroy_image(img);

    // Repeated rotation past 8 non-empty draining pools must keep advancing generations and reap cleanly once freed.
    std::vector<Image> many_gens(10);
    uint32_t prev_gen = dev->demotable_pool_stats().current_gen;
    for (size_t i = 0; i < many_gens.size(); ++i) {
        make_tex(ImagePool::Demotable, 1024, 11, VK_FORMAT_BC7_SRGB_BLOCK, 1400ull << 10, &many_gens[i]);
        REQUIRE(many_gens[i]);
        CHECK_EQ(many_gens[i].pool_gen, prev_gen);
        const uint32_t next_gen = dev->advance_demotable_pool_gen();
        CHECK(next_gen > prev_gen);
        prev_gen = next_gen;
    }
    CHECK_EQ(dev->demotable_pool_stats().draining_pools, 10u);
    for (Image& img : many_gens) dev->destroy_image(img);
    CHECK_EQ(dev->reap_demotable_pools(), 10u);
    CHECK_EQ(dev->demotable_pool_stats().draining_pools, 0u);

    dev->destroy_image(dmd);
    dev->destroy_image(sml);
    dev->destroy_image(def);
    const Device::MemoryStats after = dev->memory_stats();
    CHECK_EQ(after.allocations, before.allocations);
    CHECK_EQ(after.bytes, before.bytes);
}

NXTEST(repeated_device_create_and_destroy) {
    for (int i = 0; i < 5; ++i) {
        auto dev = make_device();
        REQUIRE(dev != nullptr);
        CHECK_EQ(dev->validation_stats().errors, 0ull);
    }
}

NXTEST(streamline_preprobe_and_fallback_creates_working_device) {
    // Exercises the Streamline vendor pre-probe path (volkInitialize -> bare probe instance -> vendor gate ->
    // volkFinalize -> streamline_preinit -> native fallback when DLLs are absent or GPU is non-NVIDIA).
    EnvOverride e("NXRT_DLSS_UPSCALER", "dlss");
    auto dev = make_device("", 0);
    REQUIRE(dev != nullptr);
    bool ran = false;
    CHECK(dev->submit_once([&](VkCommandBuffer) { ran = true; }));
    CHECK(ran);
}

namespace {
struct FakeStreamlineInterposer {
    HMODULE vk_mod = nullptr;
    PFN_vkGetInstanceProcAddr real_gipa = nullptr;
    PFN_vkGetPhysicalDeviceProperties real_get_props = nullptr;
    uint32_t spoof_vendor_id = 0;
    bool fail_create_device_ext_missing = false;
    bool active = false;
    int preinit_calls = 0;
    int create_device_calls = 0;
    int shutdown_calls = 0;
};

FakeStreamlineInterposer* g_fake_sl = nullptr;

VKAPI_ATTR void VKAPI_CALL fake_sl_get_props(VkPhysicalDevice pd, VkPhysicalDeviceProperties* props) {
    if (g_fake_sl && g_fake_sl->real_get_props) g_fake_sl->real_get_props(pd, props);
    if (props && g_fake_sl && g_fake_sl->spoof_vendor_id) props->vendorID = g_fake_sl->spoof_vendor_id;
}

VKAPI_ATTR VkResult VKAPI_CALL fake_sl_create_device(VkPhysicalDevice, const VkDeviceCreateInfo*, const VkAllocationCallbacks*, VkDevice* out) {
    if (g_fake_sl) ++g_fake_sl->create_device_calls;
    if (out) *out = VK_NULL_HANDLE;
    return VK_ERROR_EXTENSION_NOT_PRESENT;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL fake_sl_gipa(VkInstance inst, const char* name) {
    if (!g_fake_sl || !g_fake_sl->real_gipa) return nullptr;
    if (name && g_fake_sl->fail_create_device_ext_missing && !std::strcmp(name, "vkCreateDevice"))
        return reinterpret_cast<PFN_vkVoidFunction>(&fake_sl_create_device);
    if (name && g_fake_sl->spoof_vendor_id && !std::strcmp(name, "vkGetPhysicalDeviceProperties")) {
        if (inst && !g_fake_sl->real_get_props) {
            g_fake_sl->real_get_props =
                reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(g_fake_sl->real_gipa(inst, "vkGetPhysicalDeviceProperties"));
        }
        return reinterpret_cast<PFN_vkVoidFunction>(&fake_sl_get_props);
    }
    return g_fake_sl->real_gipa(inst, name);
}

bool fake_sl_requested() { return true; }
bool fake_sl_allow_preprobe() { return true; }
PFN_vkGetInstanceProcAddr fake_sl_preinit() {
    if (!g_fake_sl) return nullptr;
    ++g_fake_sl->preinit_calls;
    g_fake_sl->active = true;
    return &fake_sl_gipa;
}
void fake_sl_shutdown() {
    if (!g_fake_sl || !g_fake_sl->active) return;
    g_fake_sl->active = false;
    ++g_fake_sl->shutdown_calls;
}

struct ScopedFakeStreamline {
    FakeStreamlineInterposer state;
    nxrt::extras::StreamlineTestHooks hooks;
    ScopedFakeStreamline(uint32_t spoof_vendor_id, bool fail_ext_missing) {
        state.vk_mod = LoadLibraryA("vulkan-1.dll");
        if (state.vk_mod)
            state.real_gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(state.vk_mod, "vkGetInstanceProcAddr"));
        state.spoof_vendor_id = spoof_vendor_id;
        state.fail_create_device_ext_missing = fail_ext_missing;
        hooks.requested = &fake_sl_requested;
        hooks.allow_preprobe = &fake_sl_allow_preprobe;
        hooks.preinit = &fake_sl_preinit;
        hooks.shutdown = &fake_sl_shutdown;
        g_fake_sl = &state;
        nxrt::extras::streamline_set_test_hooks(&hooks);
    }
    ~ScopedFakeStreamline() {
        nxrt::extras::streamline_set_test_hooks(nullptr);
        g_fake_sl = nullptr;
        if (state.vk_mod) FreeLibrary(state.vk_mod);
    }
};
}  // namespace

NXTEST(streamline_extension_mismatch_retries_natively_once) {
    // Inject a controlled VK_ERROR_EXTENSION_NOT_PRESENT (-7) from vkCreateDevice while Streamline is active,
    // verifying shutdown runs during retry, exactly one native retry occurs, device state is cleanly reset, and
    // the resulting native device can submit GPU work.
    size_t baseline_gpu_count = 0;
    uint32_t baseline_vendor_id = 0;
    {
        auto baseline = make_device("", 0);
        REQUIRE(baseline != nullptr);
        baseline_gpu_count = baseline->gpus().size();
        baseline_vendor_id = baseline->properties().vendorID;
    }
    ScopedFakeStreamline fake(nxrt::extras::kVendorNvidia, true);
    REQUIRE(fake.state.real_gipa != nullptr);
    auto dev = make_device("", 0);
    REQUIRE(dev != nullptr);
    CHECK_EQ(fake.state.preinit_calls, 1);
    CHECK_EQ(fake.state.create_device_calls, 1);
    CHECK_EQ(fake.state.shutdown_calls, 1);
    CHECK(!fake.state.active);
    CHECK_EQ(dev->gpus().size(), baseline_gpu_count);
    CHECK_EQ(dev->properties().vendorID, baseline_vendor_id);
    bool ran = false;
    CHECK(dev->submit_once([&](VkCommandBuffer) { ran = true; }));
    CHECK(ran);
    dev.reset();
    CHECK_EQ(fake.state.shutdown_calls, 1);
}

NXTEST(streamline_non_nvidia_post_selection_retries_natively_once) {
    // Spoof a non-NVIDIA vendor after Streamline starts (simulating a post-surface fallback to an AMD GPU),
    // verifying shutdown + native retry happens before vkCreateDevice is even called through Streamline.
    size_t baseline_gpu_count = 0;
    uint32_t baseline_vendor_id = 0;
    {
        auto baseline = make_device("", 0);
        REQUIRE(baseline != nullptr);
        baseline_gpu_count = baseline->gpus().size();
        baseline_vendor_id = baseline->properties().vendorID;
    }
    ScopedFakeStreamline fake(nxrt::extras::kVendorAmd, true);
    REQUIRE(fake.state.real_gipa != nullptr);
    auto dev = make_device("", 0);
    REQUIRE(dev != nullptr);
    CHECK_EQ(fake.state.preinit_calls, 1);
    CHECK_EQ(fake.state.create_device_calls, 0);
    CHECK_EQ(fake.state.shutdown_calls, 1);
    CHECK(!fake.state.active);
    CHECK_EQ(dev->gpus().size(), baseline_gpu_count);
    CHECK_EQ(dev->properties().vendorID, baseline_vendor_id);
    bool ran = false;
    CHECK(dev->submit_once([&](VkCommandBuffer) { ran = true; }));
    CHECK(ran);
    dev.reset();
    CHECK_EQ(fake.state.shutdown_calls, 1);
}
