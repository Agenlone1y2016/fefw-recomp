// SPDX-License-Identifier: GPL-3.0-or-later
// Streamline vendor gate and adapter-selection policy (extras/streamline_policy.h). Pure data: exercises vendor checks,
// startup setting predicates, multi-GPU / override selection, and vkCreateDevice retry logic without needing a GPU.
#include "../src/gfx/extras/streamline_policy.h"

#include "test_framework.h"
NXTEST_GROUP(streamline_policy)

namespace {
using namespace nxrt::extras;

StreamlineGpuCandidate amd_igpu(bool eligible = true) {
    return {"AMD Radeon Graphics", kVendorAmd, 1, 10ull << 30, eligible};
}
StreamlineGpuCandidate amd_dgpu(uint64_t vram_gb = 16, bool eligible = true) {
    return {"AMD Radeon RX 7900 XT", kVendorAmd, 2, vram_gb << 30, eligible};
}
StreamlineGpuCandidate intel_igpu(bool eligible = true) {
    return {"Intel(R) UHD Graphics 770", kVendorIntel, 1, 8ull << 30, eligible};
}
StreamlineGpuCandidate intel_dgpu(bool eligible = true) {
    return {"Intel(R) Arc(TM) B580 Graphics", kVendorIntel, 2, 12ull << 30, eligible};
}
StreamlineGpuCandidate nvidia_dgpu(const char* name = "NVIDIA GeForce RTX 4070", uint64_t vram_gb = 12, bool eligible = true) {
    return {name, kVendorNvidia, 2, vram_gb << 30, eligible};
}
}  // namespace

NXTEST(vendor_gate_allows_only_nvidia) {
    CHECK(streamline_vendor_supported(kVendorNvidia));
    CHECK(!streamline_vendor_supported(kVendorAmd));
    CHECK(!streamline_vendor_supported(kVendorIntel));
    CHECK(!streamline_vendor_supported(0));
    CHECK(!streamline_vendor_supported(0x1414));  // Microsoft basic render driver
}

NXTEST(settings_predicate_matches_dlss_and_framegen_modes) {
    // Default TAAU without frame gen or DLSS upscale mode: never wants Streamline.
    CHECK(!streamline_settings_want_init(false, "taau", false, false));
    CHECK(!streamline_settings_want_init(false, "taau", true, false));
    CHECK(!streamline_settings_want_init(false, "fsr3", true, false));
    CHECK(!streamline_settings_want_init(false, "xess", true, false));
    CHECK(!streamline_settings_want_init(false, "bilinear", true, false));
    CHECK(!streamline_settings_want_init(false, nullptr, true, false));
    CHECK(!streamline_settings_want_init(false, "", true, false));

    // Explicit DLSS upscaler, DLSS/DLAA scene upscale mode, or DLSS frame generation all request Streamline.
    CHECK(streamline_settings_want_init(false, "dlss", false, false));
    CHECK(streamline_settings_want_init(false, "DLSS", false, false));
    CHECK(streamline_settings_want_init(true, "taau", false, false));
    CHECK(streamline_settings_want_init(false, "taau", false, true));
    CHECK(streamline_settings_want_init(false, "taau", true, true));

    // Auto requests Streamline only when the Streamline files are present.
    CHECK(!streamline_settings_want_init(false, "auto", false, false));
    CHECK(streamline_settings_want_init(false, "auto", true, false));
    CHECK(streamline_settings_want_init(false, "Auto", true, false));
}

NXTEST(vk_create_device_retry_only_for_streamline_extension_mismatch) {
    CHECK(streamline_should_retry_without(true, kVkErrorExtensionNotPresent));
    CHECK(!streamline_should_retry_without(false, kVkErrorExtensionNotPresent));
    CHECK(!streamline_should_retry_without(true, 0));    // VK_SUCCESS
    CHECK(!streamline_should_retry_without(true, -1));   // VK_ERROR_OUT_OF_HOST_MEMORY
    CHECK(!streamline_should_retry_without(true, -2));   // VK_ERROR_OUT_OF_DEVICE_MEMORY
    CHECK(!streamline_should_retry_without(true, -4));   // VK_ERROR_DEVICE_LOST
    CHECK(!streamline_should_retry_without(true, -8));   // VK_ERROR_FEATURE_NOT_PRESENT
}

NXTEST(single_non_nvidia_gpu_disables_streamline) {
    {
        const StreamlineGateDecision d = evaluate_streamline_gate({amd_igpu()}, "");
        CHECK(d.has_selected_gpu);
        CHECK(!d.allow_streamline);
        CHECK_EQ(d.selected_index, 0u);
        CHECK_EQ(d.selected_vendor_id, kVendorAmd);
        CHECK(d.override_matched);
    }
    {
        const StreamlineGateDecision d = evaluate_streamline_gate({amd_dgpu()}, nullptr);
        CHECK(d.has_selected_gpu);
        CHECK(!d.allow_streamline);
        CHECK_EQ(d.selected_vendor_id, kVendorAmd);
    }
    {
        const StreamlineGateDecision d = evaluate_streamline_gate({intel_igpu()}, "");
        CHECK(d.has_selected_gpu);
        CHECK(!d.allow_streamline);
        CHECK_EQ(d.selected_vendor_id, kVendorIntel);
    }
    {
        const StreamlineGateDecision d = evaluate_streamline_gate({intel_dgpu()}, "");
        CHECK(d.has_selected_gpu);
        CHECK(!d.allow_streamline);
        CHECK_EQ(d.selected_vendor_id, kVendorIntel);
    }
}

NXTEST(hybrid_igpu_and_nvidia_dgpu_respects_selection_and_overrides) {
    const std::vector<StreamlineGpuCandidate> amd_first = {amd_igpu(), nvidia_dgpu()};
    const std::vector<StreamlineGpuCandidate> nv_first = {nvidia_dgpu(), amd_igpu()};

    // Default rule picks discrete NVIDIA over integrated AMD regardless of enumeration order.
    {
        const StreamlineGateDecision d = evaluate_streamline_gate(amd_first, "");
        CHECK(d.has_selected_gpu);
        CHECK(d.allow_streamline);
        CHECK_EQ(d.selected_index, 1u);
        CHECK_EQ(d.selected_vendor_id, kVendorNvidia);
        CHECK(d.override_matched);
    }
    {
        const StreamlineGateDecision d = evaluate_streamline_gate(nv_first, "");
        CHECK(d.has_selected_gpu);
        CHECK(d.allow_streamline);
        CHECK_EQ(d.selected_index, 0u);
        CHECK_EQ(d.selected_vendor_id, kVendorNvidia);
    }

    // Explicit override to the AMD iGPU (by type, index, or name) disables Streamline.
    for (const char* override_str : {"integrated", "0", "radeon", "AMD Radeon Graphics"}) {
        const StreamlineGateDecision d = evaluate_streamline_gate(amd_first, override_str);
        CHECK(d.has_selected_gpu);
        CHECK(!d.allow_streamline);
        CHECK_EQ(d.selected_index, 0u);
        CHECK_EQ(d.selected_vendor_id, kVendorAmd);
        CHECK(d.override_matched);
    }

    // Explicit override to NVIDIA (by type, index, or partial model number) enables Streamline.
    for (const char* override_str : {"discrete", "1", "4070", "RTX 4070"}) {
        const StreamlineGateDecision d = evaluate_streamline_gate(amd_first, override_str);
        CHECK(d.has_selected_gpu);
        CHECK(d.allow_streamline);
        CHECK_EQ(d.selected_index, 1u);
        CHECK_EQ(d.selected_vendor_id, kVendorNvidia);
        CHECK(d.override_matched);
    }

    // Unmatched override falls back to the default (discrete NVIDIA).
    {
        const StreamlineGateDecision d = evaluate_streamline_gate(amd_first, "no-such-gpu");
        CHECK(d.has_selected_gpu);
        CHECK(d.allow_streamline);
        CHECK_EQ(d.selected_index, 1u);
        CHECK(!d.override_matched);
    }
    // Non-numeric 2-character token starting with a digit does not match index 0.
    {
        const StreamlineGateDecision d = evaluate_streamline_gate(amd_first, "0x");
        CHECK(d.has_selected_gpu);
        CHECK(d.allow_streamline);
        CHECK_EQ(d.selected_index, 1u);
        CHECK(!d.override_matched);
    }
}

NXTEST(ineligible_devices_and_numeric_index_mapping) {
    // NVIDIA discrete GPU ineligible (e.g. missing Vulkan 1.3 or swapchain): falls back to AMD iGPU and disables Streamline.
    {
        const std::vector<StreamlineGpuCandidate> list = {amd_igpu(true), nvidia_dgpu("NVIDIA GeForce RTX 4070", 12, false)};
        const StreamlineGateDecision d = evaluate_streamline_gate(list, "");
        CHECK(d.has_selected_gpu);
        CHECK(!d.allow_streamline);
        CHECK_EQ(d.selected_index, 0u);
        CHECK_EQ(d.selected_vendor_id, kVendorAmd);

        const StreamlineGateDecision by_idx = evaluate_streamline_gate(list, "1");
        CHECK(by_idx.has_selected_gpu);
        CHECK(!by_idx.allow_streamline);
        CHECK_EQ(by_idx.selected_index, 0u);
        CHECK(!by_idx.override_matched);
    }

    // Ineligible GPU 0 + eligible AMD GPU 1 + eligible NVIDIA GPU 2: numeric overrides refer to original enumeration indices.
    {
        const std::vector<StreamlineGpuCandidate> list = {intel_igpu(false), amd_igpu(true), nvidia_dgpu()};
        const StreamlineGateDecision pick1 = evaluate_streamline_gate(list, "1");
        CHECK(pick1.has_selected_gpu);
        CHECK(!pick1.allow_streamline);
        CHECK_EQ(pick1.selected_index, 1u);
        CHECK_EQ(pick1.selected_vendor_id, kVendorAmd);
        CHECK(pick1.override_matched);

        const StreamlineGateDecision pick2 = evaluate_streamline_gate(list, "2");
        CHECK(pick2.has_selected_gpu);
        CHECK(pick2.allow_streamline);
        CHECK_EQ(pick2.selected_index, 2u);
        CHECK_EQ(pick2.selected_vendor_id, kVendorNvidia);
        CHECK(pick2.override_matched);

        const StreamlineGateDecision pick0 = evaluate_streamline_gate(list, "0");
        CHECK(pick0.has_selected_gpu);
        CHECK(pick0.allow_streamline);
        CHECK_EQ(pick0.selected_index, 2u);
        CHECK(!pick0.override_matched);
    }

    // Empty or all-ineligible lists leave Streamline disabled and report no selected GPU.
    {
        const StreamlineGateDecision empty = evaluate_streamline_gate({}, "");
        CHECK(!empty.has_selected_gpu);
        CHECK(!empty.allow_streamline);

        const StreamlineGateDecision none = evaluate_streamline_gate({amd_igpu(false), nvidia_dgpu("RTX", 12, false)}, "");
        CHECK(!none.has_selected_gpu);
        CHECK(!none.allow_streamline);
    }
}

NXTEST(dual_discrete_and_exact_name_matching) {
    const std::vector<StreamlineGpuCandidate> list = {
        {"AMD Radeon RX 7900 XTX", kVendorAmd, 2, 24ull << 30, true},
        {"AMD Radeon RX 7900 XT", kVendorAmd, 2, 20ull << 30, true},
        nvidia_dgpu("NVIDIA GeForce RTX 4070", 12, true),
    };

    // Default picks highest-VRAM discrete (AMD 24 GiB) -> Streamline off.
    const StreamlineGateDecision def = evaluate_streamline_gate(list, "");
    CHECK(def.has_selected_gpu);
    CHECK(!def.allow_streamline);
    CHECK_EQ(def.selected_index, 0u);

    // Exact match distinguishes "RX 7900 XT" from "RX 7900 XTX".
    const StreamlineGateDecision xt = evaluate_streamline_gate(list, "AMD Radeon RX 7900 XT");
    CHECK(xt.has_selected_gpu);
    CHECK(!xt.allow_streamline);
    CHECK_EQ(xt.selected_index, 1u);
    CHECK(xt.override_matched);

    // Selecting the RTX 4070 enables Streamline.
    const StreamlineGateDecision nv = evaluate_streamline_gate(list, "4070");
    CHECK(nv.has_selected_gpu);
    CHECK(nv.allow_streamline);
    CHECK_EQ(nv.selected_index, 2u);
    CHECK_EQ(nv.selected_vendor_id, kVendorNvidia);
    CHECK(nv.override_matched);

    // Higher-VRAM AMD discrete GPU that cannot present (eligible=false) must not suppress Streamline for a usable NVIDIA GPU.
    const std::vector<StreamlineGpuCandidate> amd_no_present = {
        {"AMD Radeon RX 7900 XTX", kVendorAmd, 2, 24ull << 30, false},
        nvidia_dgpu("NVIDIA GeForce RTX 4070", 12, true),
    };
    const StreamlineGateDecision present_pick = evaluate_streamline_gate(amd_no_present, "");
    CHECK(present_pick.has_selected_gpu);
    CHECK(present_pick.allow_streamline);
    CHECK_EQ(present_pick.selected_index, 1u);
    CHECK_EQ(present_pick.selected_vendor_id, kVendorNvidia);
    CHECK(present_pick.override_matched);
}
