// SPDX-License-Identifier: GPL-3.0-or-later
// Unit tests for Mods tab helpers: node --test tests/*.test.ts
import { test } from "node:test";
import assert from "node:assert/strict";
import {
  applyFolderRename,
  conflictCount,
  findExistingModMatch,
  formatBytes,
  formatCount,
  initialInstallDraft,
  installedStatusFor,
  mergeBrowseItems,
  modBadges,
  sanitizeFolderName,
  stripFolderPrefixes,
  topLevelMoveOrder,
  topLevelPosition,
  validateInstallDraft,
  type ModEntry,
} from "../src/mods.ts";

function makeMod(overrides: Partial<ModEntry> = {}): ModEntry {
  return {
    folder: "01-alpha",
    name: "Alpha",
    enabled: true,
    top_level: true,
    has_romfs: true,
    has_dll: false,
    has_patch: false,
    has_sites: false,
    file_count: 2,
    size_bytes: 2048,
    version: "1.0",
    author: "Author",
    description: null,
    source: null,
    thumb_data_url: null,
    needs_rebuild: false,
    sites_error: null,
    overridden_by: [],
    overrides: [],
    ...overrides,
  };
}

test("formatBytes formats B, KB, MB, and GB cleanly", () => {
  assert.equal(formatBytes(0), "0 B");
  assert.equal(formatBytes(512), "512 B");
  assert.equal(formatBytes(1536), "1.5 KB");
  assert.equal(formatBytes(12 * 1024), "12 KB");
  assert.equal(formatBytes(2.5 * 1024 * 1024), "2.5 MB");
  assert.equal(formatBytes(1.5 * 1024 * 1024 * 1024), "1.50 GB");
});

test("modBadges returns content type labels in canonical order", () => {
  assert.deepEqual(modBadges({ has_romfs: true, has_dll: true, has_patch: true, has_sites: true }), [
    "RomFS",
    "DLL",
    "Patch",
    "Hook Sites",
  ]);
  assert.deepEqual(modBadges({ has_romfs: false, has_dll: false, has_patch: false, has_sites: false }), []);
});

test("conflictCount sums total_files across groups", () => {
  assert.equal(
    conflictCount([
      { mod_folder: "a", mod_name: "A", files: ["f1"], total_files: 3 },
      { mod_folder: "b", mod_name: "B", files: ["f2"], total_files: 5 },
    ]),
    8,
  );
  assert.equal(conflictCount([]), 0);
});

test("topLevelMoveOrder swaps adjacent top-level mods and ignores nested ones", () => {
  const mods = [
    makeMod({ folder: "01-alpha", top_level: true }),
    makeMod({ folder: "pack/nested", top_level: false }),
    makeMod({ folder: "_02-beta", top_level: true }),
    makeMod({ folder: "03-gamma", top_level: true }),
  ];

  assert.equal(topLevelMoveOrder(mods, "01-alpha", -1), null);
  assert.equal(topLevelMoveOrder(mods, "03-gamma", 1), null);
  assert.equal(topLevelMoveOrder(mods, "pack/nested", 1), null);
  assert.deepEqual(topLevelMoveOrder(mods, "01-alpha", 1), ["_02-beta", "01-alpha", "03-gamma"]);
  assert.deepEqual(topLevelMoveOrder(mods, "03-gamma", -1), ["01-alpha", "03-gamma", "_02-beta"]);

  assert.deepEqual(topLevelPosition(mods, "_02-beta"), { index: 1, total: 3 });
  assert.equal(topLevelPosition(mods, "pack/nested"), null);
});

test("applyFolderRename tracks exact old-to-new folder mappings including swaps and nested mods", () => {
  assert.equal(stripFolderPrefixes("_02-camera"), "camera");
  assert.equal(stripFolderPrefixes("-01_hud"), "hud");

  // Swapping two mods with the same bare stem ("01-alpha" <-> "02-alpha")
  assert.equal(applyFolderRename("01-alpha", { "01-alpha": "02-alpha", "02-alpha": "01-alpha" }), "02-alpha");
  // Toggling a nested mod ("pack/alpha" -> "pack/_alpha")
  assert.equal(applyFolderRename("pack/alpha", { "pack/alpha": "pack/_alpha" }), "pack/_alpha");
  // Unchanged or missing map keeps original folder
  assert.equal(applyFolderRename("01-alpha", {}), "01-alpha");
  assert.equal(applyFolderRename("01-alpha", null), "01-alpha");
});

test("findExistingModMatch and validateInstallDraft catch conflicts, duplicates, and invalid names", () => {
  const installed = [
    makeMod({ folder: "01-alpha", top_level: true }),
    makeMod({ folder: "pack/nested", top_level: false }),
  ];
  assert.equal(findExistingModMatch(installed, "ALPHA"), "01-alpha");
  assert.equal(findExistingModMatch(installed, "01-alpha"), "01-alpha");
  assert.equal(findExistingModMatch(installed, "_02-Alpha"), "01-alpha");
  assert.equal(findExistingModMatch(installed, "nested"), null);
  assert.equal(sanitizeFolderName("01-02-Texture"), "Texture");
  assert.equal(sanitizeFolderName("CON"), "mod");

  const draft = initialInstallDraft({
    session_id: "s-1",
    source_name: "pack.zip",
    has_any_dll: false,
    candidates: [
      {
        id: "a",
        name: "Alpha",
        target_name: "alpha",
        existing_folder: "01-alpha",
        has_romfs: true,
        has_dll: false,
        has_patch: false,
        has_sites: false,
        file_count: 1,
        size_bytes: 100,
        version: null,
        author: null,
        description: null,
      },
      {
        id: "b",
        name: "Beta",
        target_name: "beta",
        existing_folder: null,
        has_romfs: true,
        has_dll: false,
        has_patch: false,
        has_sites: false,
        file_count: 1,
        size_bytes: 100,
        version: null,
        author: null,
        description: null,
      },
    ],
  });

  // Initial draft auto-enables replace_existing for existing matches
  assert.equal(validateInstallDraft(draft, installed), null);

  // Unchecking replace_existing flags conflict
  assert.match(
    validateInstallDraft([{ ...draft[0], replace_existing: false }, draft[1]], installed) ?? "",
    /already installed/i,
  );

  // Duplicate names across selected items (including after numeric-prefix sanitization)
  assert.match(
    validateInstallDraft([draft[0], { ...draft[1], target_name: "Alpha" }], installed) ?? "",
    /Duplicate/i,
  );
  assert.match(
    validateInstallDraft([draft[0], { ...draft[1], target_name: "01-alpha" }], installed) ?? "",
    /Duplicate/i,
  );

  // Path separator rejected
  assert.match(
    validateInstallDraft([{ ...draft[1], target_name: "bad/name" }], installed) ?? "",
    /Invalid folder name/i,
  );

  // None selected
  assert.match(
    validateInstallDraft([{ ...draft[0], checked: false }], installed) ?? "",
    /Select at least one/i,
  );
});

test("formatCount and installedStatusFor detect installed mods and updates", () => {
  assert.equal(formatCount(42), "42");
  assert.equal(formatCount(1500), "1.5k");
  assert.equal(formatCount(2_300_000), "2.3M");

  const installed = [
    makeMod({
      folder: "01-portraits",
      version: "1.0",
      source: { kind: "gamebanana", id: "501", catalog_version: "1.0", updated_at: 1000 },
    }),
  ];

  // Matching GameBanana item with same version & timestamp
  assert.deepEqual(
    installedStatusFor({ source: "gamebanana", id: "501", version: "1.0", updated_at: 1000 }, installed),
    { installed: true, updateAvailable: false, folder: "01-portraits" },
  );

  // Featured registry item wrapping the same GameBanana id with a newer version
  assert.deepEqual(
    installedStatusFor(
      { source: "registry", id: "featured-portraits", gamebanana_id: "501", version: "1.1", updated_at: 1000 },
      installed,
    ),
    { installed: true, updateAvailable: true, folder: "01-portraits" },
  );

  // Uninstalled item
  assert.deepEqual(
    installedStatusFor({ source: "gamebanana", id: "999", version: "1.0", updated_at: 1000 }, installed),
    { installed: false, updateAvailable: false, folder: null },
  );

  // mergeBrowseItems deduplicates Featured GameBanana wrappers on later pages
  const featured = {
    source: "registry",
    id: "featured-501",
    gamebanana_id: "501",
    name: "Featured Portraits",
    author: "Team",
    version: "1.0",
    category: null,
    summary: "",
    thumbnail_url: null,
    page_url: "https://gamebanana.com/mods/501",
    updated_at: 1000,
    downloads: 10,
    likes: 2,
    views: 50,
  };
  const gbDup = { ...featured, source: "gamebanana", id: "501", name: "GB Portraits" };
  const gbNew = { ...featured, source: "gamebanana", id: "777", gamebanana_id: "777", name: "Other Mod" };
  const merged = mergeBrowseItems([featured], [gbDup, gbNew]);
  assert.deepEqual(merged.map((m) => `${m.source}:${m.id}`), ["registry:featured-501", "gamebanana:777"]);
});
