// SPDX-License-Identifier: GPL-3.0-or-later
// Matching Steam shortcut ids and replacing the game-page tab strip: node --test tests/*.test.ts
import { test } from "node:test";
import assert from "node:assert/strict";
import { ACTIVITY_TAB_ID, GameExitTracker, isShortcutAppId, replaceTabStrip, toUnsignedAppId } from "../src/shortcuts.ts";

test("unsigned coercion handles signed int32 non-Steam shortcut ids", () => {
  assert.equal(toUnsignedAppId(-1857099268), 2437868028);
  assert.equal(toUnsignedAppId(2437868028), 2437868028);
  assert.equal(toUnsignedAppId(undefined), 0);
  assert.equal(toUnsignedAppId(null), 0);
});

test("shortcut matching compares unsigned ids and ignores empty or zero", () => {
  assert.equal(isShortcutAppId(-1857099268, [2437868028]), true);
  assert.equal(isShortcutAppId(2437868028, [11, 2437868028]), true);
  assert.equal(isShortcutAppId(42, [2437868028]), false);
  assert.equal(isShortcutAppId(0, [0]), false);
  assert.equal(isShortcutAppId(2437868028, []), false);
  assert.equal(isShortcutAppId(2437868028, undefined), false);
});

test("replaceTabStrip replaces all tabs and keeps valid activeTab or falls back to first", () => {
  const replacement = [
    { id: ACTIVITY_TAB_ID, title: "Setup" },
    { id: "FefwSettings", title: "Settings" },
    { id: "FefwAbout", title: "About" },
  ];
  const kept = replaceTabStrip(replacement, "FefwSettings");
  assert.deepEqual(kept.tabs.map((t) => t.title), ["Setup", "Settings", "About"]);
  assert.equal(kept.activeTab, "FefwSettings");

  const fallback = replaceTabStrip(replacement, "GameInfo");
  assert.equal(fallback.activeTab, ACTIVITY_TAB_ID);

  const initial = replaceTabStrip(replacement, undefined);
  assert.equal(initial.activeTab, ACTIVITY_TAB_ID);
});

test("GameExitTracker matches fefw shortcut exits with recorded start times and ignores other games", () => {
  let now = 1700000100;
  const tracker = new GameExitTracker(() => now);
  const shortcuts = [2437868028];

  // Signed int32 shortcut start & stop matches even if status never polled while running.
  tracker.onStart(-1857099268);
  now = 1700000500;
  assert.deepEqual(tracker.onStop(-1857099268, shortcuts, false), {
    shouldReport: true,
    shouldReread: true,
    startedAt: 1700000100,
  });

  // Unrelated Steam game exiting does not trigger reporting even if status said busy.
  tracker.onStart(1145360);
  assert.deepEqual(tracker.onStop(1145360, shortcuts, true), {
    shouldReport: false,
    shouldReread: false,
    startedAt: 1700000500,
  });

  // Stop without prior start (e.g. plugin loaded mid-session) passes startedAt = 0.
  assert.deepEqual(tracker.onStop(2437868028, shortcuts, false), {
    shouldReport: true,
    shouldReread: true,
    startedAt: 0,
  });

  // When shortcut ids are not known yet, falls back to statusSaysGameRunning.
  tracker.onStart(999);
  assert.deepEqual(tracker.onStop(999, [], true), {
    shouldReport: true,
    shouldReread: true,
    startedAt: 1700000500,
  });
  assert.deepEqual(tracker.onStop(999, [], false), {
    shouldReport: false,
    shouldReread: false,
    startedAt: 0,
  });
});
