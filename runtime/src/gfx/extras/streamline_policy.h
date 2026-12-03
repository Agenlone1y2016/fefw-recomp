// SPDX-License-Identifier: GPL-3.0-or-later
// Pure Streamline vendor and adapter-selection policy helpers, kept header-only with no Vulkan or Windows dependencies so
// CPU unit tests (tests/test_streamline_policy.cpp) can exercise them without a GPU.
#pragma once

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <vector>

namespace nxrt::extras {

constexpr uint32_t kVendorNvidia = 0x10de;
constexpr uint32_t kVendorAmd = 0x1002;
constexpr uint32_t kVendorIntel = 0x8086;

// VK_ERROR_EXTENSION_NOT_PRESENT (-7), returned by sl.interposer.dll's vkCreateDevice hook when a loaded Streamline
// plugin requires an NVIDIA-only device extension (e.g. VK_NVX_binary_import) that the selected GPU does not support.
constexpr int kVkErrorExtensionNotPresent = -7;

// NVIDIA Streamline (DLSS SR / DLAA / DLSS-G / Reflex) only supports NVIDIA Vulkan physical devices.
inline bool streamline_vendor_supported(uint32_t vendor_id) {
    return vendor_id == kVendorNvidia;
}

// Whether startup settings ask to initialize Streamline (mirrors temporal_dlss.cpp).
inline bool streamline_settings_want_init(bool upscale_mode_dlss_or_dlaa, const char* dlss_upscaler, bool dlss_files_present,
                                          bool dlss_frame_gen) {
    if (upscale_mode_dlss_or_dlaa || dlss_frame_gen) return true;
    if (!dlss_upscaler) return false;
    std::string u(dlss_upscaler);
    for (char& c : u) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return u == "dlss" || (u == "auto" && dlss_files_present);
}

// Whether a vkCreateDevice failure under an active Streamline interposer should shut down Streamline and retry natively.
inline bool streamline_should_retry_without(bool streamline_active, int vk_create_device_result) {
    return streamline_active && vk_create_device_result == kVkErrorExtensionNotPresent;
}

struct StreamlineGpuCandidate {
    std::string name;
    uint32_t vendor_id = 0;
    int type = 0;           // VkPhysicalDeviceType: 0 other, 1 integrated, 2 discrete, 3 virtual, 4 cpu
    uint64_t vram_bytes = 0;
    bool eligible = true;
};

struct StreamlineGateDecision {
    bool allow_streamline = false;
    bool has_selected_gpu = false;
    size_t selected_index = 0;
    uint32_t selected_vendor_id = 0;
    std::string selected_name;
    bool override_matched = true;
};

// Mirrors nxrt::gfx::pick_gpu and vk_device.cpp's usable-GPU filtering and numeric index mapping to decide whether the
// chosen Vulkan physical device is an NVIDIA adapter eligible for Streamline interposing.
inline StreamlineGateDecision evaluate_streamline_gate(const std::vector<StreamlineGpuCandidate>& gpus, const char* gpu_want) {
    StreamlineGateDecision d;
    auto to_lower = [](std::string s) {
        for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return s;
    };
    auto type_rank = [](int t) {
        switch (t) {
            case 2: return 4;  // discrete
            case 1: return 3;  // integrated
            case 3: return 2;  // virtual
            case 0: return 1;  // other
            default: return 0; // cpu
        }
    };
    std::vector<size_t> usable;
    usable.reserve(gpus.size());
    for (size_t i = 0; i < gpus.size(); ++i)
        if (gpus[i].eligible) usable.push_back(i);
    if (usable.empty()) return d;

    size_t fallback = usable[0];
    for (size_t k = 1; k < usable.size(); ++k) {
        const auto& cur = gpus[usable[k]];
        const auto& best = gpus[fallback];
        const int rc = type_rank(cur.type), rb = type_rank(best.type);
        if (rc > rb || (rc == rb && cur.vram_bytes > best.vram_bytes)) fallback = usable[k];
    }

    auto best_of_type = [&](int type) -> size_t {
        size_t best = SIZE_MAX;
        for (size_t idx : usable)
            if (gpus[idx].type == type && (best == SIZE_MAX || gpus[idx].vram_bytes > gpus[best].vram_bytes)) best = idx;
        return best;
    };

    const std::string w = gpu_want ? to_lower(gpu_want) : std::string();
    size_t chosen = SIZE_MAX;
    if (w.empty()) {
        chosen = fallback;
    } else if (w == "discrete") {
        chosen = best_of_type(2);
    } else if (w == "integrated") {
        chosen = best_of_type(1);
    } else if (w.size() <= 2 && std::isdigit(static_cast<unsigned char>(w[0]))) {
        char* end = nullptr;
        const unsigned long n = std::strtoul(w.c_str(), &end, 10);
        if (end && !*end && n < gpus.size() && gpus[n].eligible) chosen = static_cast<size_t>(n);
    } else {
        for (size_t idx : usable)
            if (chosen == SIZE_MAX && to_lower(gpus[idx].name) == w) chosen = idx;
        for (size_t idx : usable)
            if (chosen == SIZE_MAX && to_lower(gpus[idx].name).find(w) != std::string::npos) chosen = idx;
    }

    if (chosen == SIZE_MAX) {
        d.override_matched = false;
        chosen = fallback;
    }
    d.has_selected_gpu = true;
    d.selected_index = chosen;
    d.selected_vendor_id = gpus[chosen].vendor_id;
    d.selected_name = gpus[chosen].name;
    d.allow_streamline = streamline_vendor_supported(d.selected_vendor_id);
    return d;
}

}  // namespace nxrt::extras
