// SPDX-License-Identifier: GPL-3.0-or-later
// The machine the runtime runs on, where it changes a default (src/host_device.cpp).
#pragma once

namespace nxrt {

// A gaming handheld played with its own controls: a Steam Deck (LCD or OLED), a Lenovo Legion Go S, or an ASUS ROG Ally / Ally X,
// under SteamOS/Proton or Windows. Detected from Steam's SteamDeck=1 in the environment or the board (SMBIOS product name Jupiter or
// Galileo, family "Legion Go S ...", or product/family "ROG Ally ..."), read from the registry's BIOS key (Windows, and Wine fills it
// from SMBIOS) or Wine's Z:\sys\class\dmi.
// [host] handheld = auto (default) | on | off overrides it. What it changes: [display] render_scale auto renders at the window's
// size instead of at least 1920x1080 (a handheld's GPU), and [prompts] style auto keeps controller prompts when the trackpad,
// touchscreen or on-screen keyboard send mouse or keyboard input.
bool host_is_handheld();
// Pure SMBIOS product/family classifier used by host_is_handheld() (also unit-tested directly).
bool host_board_is_handheld(const char* product, const char* family);

}  // namespace nxrt
