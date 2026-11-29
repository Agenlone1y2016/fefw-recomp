// SPDX-License-Identifier: GPL-3.0-or-later
// Types and pure helpers for the Mods tab. Imports nothing so Node tests run it directly.

export interface ConflictGroup {
  mod_folder: string;
  mod_name: string;
  files: string[];
  total_files: number;
}

export interface ModSource {
  kind: string;
  id: string;
  gamebanana_id?: string | null;
  catalog_version?: string | null;
  page_url?: string | null;
  file_id?: string | null;
  updated_at?: number | null;
}

export interface ModEntry {
  folder: string;
  name: string;
  enabled: boolean;
  top_level: boolean;
  has_romfs: boolean;
  has_dll: boolean;
  has_patch: boolean;
  has_sites: boolean;
  file_count: number;
  size_bytes: number;
  version: string | null;
  author: string | null;
  description: string | null;
  source: ModSource | null;
  thumb_data_url: string | null;
  needs_rebuild: boolean;
  sites_error: string | null;
  overridden_by: ConflictGroup[];
  overrides: ConflictGroup[];
}

export interface ModsSnapshot {
  mods_dir: string;
  dll_mods: boolean;
  rebuild_needed: boolean;
  exe_exists: boolean;
  mods: ModEntry[];
}

export interface InstallCandidate {
  id: string;
  name: string;
  target_name: string;
  existing_folder: string | null;
  has_romfs: boolean;
  has_dll: boolean;
  has_patch: boolean;
  has_sites: boolean;
  file_count: number;
  size_bytes: number;
  version: string | null;
  author: string | null;
  description: string | null;
}

export interface InstallPreview {
  session_id: string;
  source_name: string;
  has_any_dll: boolean;
  candidates: InstallCandidate[];
}

export interface InstallSelection {
  id: string;
  target_name: string;
  replace_existing: boolean;
}

export interface InstallDraftItem {
  id: string;
  checked: boolean;
  target_name: string;
  replace_existing: boolean;
}

export interface BrowseModItem {
  source: string;
  id: string;
  gamebanana_id?: string | null;
  name: string;
  author: string;
  version: string | null;
  category: string | null;
  summary: string;
  thumbnail_url: string | null;
  page_url: string;
  updated_at: number;
  downloads: number | null;
  likes: number | null;
  views: number | null;
}

export interface BrowsePage {
  items: BrowseModItem[];
  has_more: boolean;
  page: number;
  registry_error: string | null;
  gamebanana_error: string | null;
}

export interface BrowseFile {
  id: string;
  name: string;
  url: string;
  size_bytes: number;
  sha256: string | null;
  description: string | null;
  added_at: number;
}

export interface BrowseModDetail {
  item: BrowseModItem;
  description: string;
  screenshots: string[];
  files: BrowseFile[];
}

export interface ModDownloadProgress {
  download_id?: string;
  file_id: string;
  done: number;
  total: number;
  message?: string;
}

/**
 * Appends a new page of browse results while deduplicating against existing entries
 * by both `(source, id)` and GameBanana ID so Featured mods never reappear on later pages.
 */
export function mergeBrowseItems(
  existing: readonly BrowseModItem[],
  incoming: readonly BrowseModItem[],
): BrowseModItem[] {
  const seenKeys = new Set<string>();
  const seenGbIds = new Set<string>();
  const gbIdOf = (item: BrowseModItem): string | null =>
    item.gamebanana_id || (item.source === "gamebanana" ? item.id : null);

  const out: BrowseModItem[] = [];
  for (const item of existing) {
    seenKeys.add(`${item.source}:${item.id}`);
    const gb = gbIdOf(item);
    if (gb) seenGbIds.add(gb);
    out.push(item);
  }
  for (const item of incoming) {
    const key = `${item.source}:${item.id}`;
    const gb = gbIdOf(item);
    if (seenKeys.has(key) || (gb && seenGbIds.has(gb))) continue;
    seenKeys.add(key);
    if (gb) seenGbIds.add(gb);
    out.push(item);
  }
  return out;
}

export function formatCount(n: number): string {
  if (!Number.isFinite(n) || n < 0) return "0";
  if (n >= 1_000_000) return `${(n / 1_000_000).toFixed(1)}M`;
  if (n >= 1000) return `${(n / 1000).toFixed(1)}k`;
  return String(Math.round(n));
}

export function installedStatusFor(
  item: Pick<BrowseModItem, "source" | "id" | "gamebanana_id" | "updated_at" | "version">,
  installedMods: readonly Pick<ModEntry, "folder" | "version" | "source">[],
): { installed: boolean; updateAvailable: boolean; folder: string | null } {
  const gbId = item.gamebanana_id || (item.source === "gamebanana" ? item.id : null);
  const matches = installedMods.filter(
    (m) =>
      m.source &&
      ((m.source.kind === item.source && m.source.id === item.id) ||
        (gbId && (m.source.gamebanana_id === gbId || (m.source.kind === "gamebanana" && m.source.id === gbId)))),
  );
  if (matches.length === 0) return { installed: false, updateAvailable: false, folder: null };
  const updateAvailable = matches.some((m) => {
    const newerTime = Boolean(item.updated_at && m.source?.updated_at && item.updated_at > m.source.updated_at);
    const savedVer = m.source?.catalog_version ?? m.version;
    const newerVer = Boolean(item.version && savedVer && item.version.trim() !== savedVer.trim());
    return newerTime || newerVer;
  });
  return { installed: true, updateAvailable, folder: matches[0].folder };
}

export function formatBytes(bytes: number): string {
  if (!Number.isFinite(bytes) || bytes < 1024) return `${Math.max(0, Math.round(bytes || 0))} B`;
  const kb = bytes / 1024;
  if (kb < 1024) return `${kb < 10 ? kb.toFixed(1) : Math.round(kb)} KB`;
  const mb = kb / 1024;
  if (mb < 1024) return `${mb < 10 ? mb.toFixed(1) : Math.round(mb)} MB`;
  const gb = mb / 1024;
  return `${gb.toFixed(2)} GB`;
}

export function modBadges(mod: Pick<ModEntry, "has_romfs" | "has_dll" | "has_patch" | "has_sites">): string[] {
  const badges: string[] = [];
  if (mod.has_romfs) badges.push("RomFS");
  if (mod.has_dll) badges.push("DLL");
  if (mod.has_patch) badges.push("Patch");
  if (mod.has_sites) badges.push("Hook Sites");
  return badges;
}

export function conflictCount(groups: readonly ConflictGroup[]): number {
  return groups.reduce((sum, g) => sum + g.total_files, 0);
}

/**
 * Strips leading disabled (`_` / `-`) and numeric load-order (`01-`, `02_`) prefixes
 * so we can follow the same mod across a toggle or reorder rename.
 */
export function stripFolderPrefixes(folder: string): string {
  return folder.replace(/^[_-]+/, "").replace(/^(\d+[-_])+/, "");
}

/**
 * Returns the new ordered list of top-level mod folders when moving `folder` up (-1) or down (+1),
 * or null if `folder` is not top-level or already at the edge.
 */
export function topLevelMoveOrder(
  mods: readonly Pick<ModEntry, "folder" | "top_level">[],
  folder: string,
  direction: -1 | 1,
): string[] | null {
  const top = mods.filter((m) => m.top_level).map((m) => m.folder);
  const idx = top.indexOf(folder);
  if (idx < 0) return null;
  const next = idx + direction;
  if (next < 0 || next >= top.length) return null;
  const reordered = [...top];
  [reordered[idx], reordered[next]] = [reordered[next], reordered[idx]];
  return reordered;
}

/**
 * Position (1-based) and total count of `folder` among top-level mods, or null if nested.
 */
export function topLevelPosition(
  mods: readonly Pick<ModEntry, "folder" | "top_level">[],
  folder: string,
): { index: number; total: number } | null {
  const top = mods.filter((m) => m.top_level);
  const idx = top.findIndex((m) => m.folder === folder);
  if (idx < 0) return null;
  return { index: idx, total: top.length };
}

/**
 * Applies an old-to-new folder rename map returned by a toggle or reorder mutation.
 */
export function applyFolderRename(folder: string, renames: Record<string, string> | null | undefined): string {
  if (!renames) return folder;
  return Object.prototype.hasOwnProperty.call(renames, folder) ? renames[folder] : folder;
}

const WINDOWS_RESERVED_NAMES = new Set([
  "CON",
  "PRN",
  "AUX",
  "NUL",
  "COM1",
  "COM2",
  "COM3",
  "COM4",
  "COM5",
  "COM6",
  "COM7",
  "COM8",
  "COM9",
  "LPT1",
  "LPT2",
  "LPT3",
  "LPT4",
  "LPT5",
  "LPT6",
  "LPT7",
  "LPT8",
  "LPT9",
]);

/**
 * Mirrors Rust's `mod_install::sanitize_folder_name` so preview duplicate and
 * replacement checks match what the backend will actually install.
 */
export function sanitizeFolderName(raw: string): string {
  let out = "";
  for (const ch of raw.trim()) {
    const code = ch.charCodeAt(0);
    if (code < 0x20 || code === 0x7f || `/\\:*?"<>|`.includes(ch)) {
      out += "-";
    } else {
      out += ch;
    }
  }
  const trimmed = out.replace(/^[\s._-]+|[\s._-]+$/g, "");
  const cleaned = trimmed.replace(/^(\d+[-_])+/, "");
  const finalName = cleaned.length > 0 ? cleaned : trimmed;
  if (!finalName || WINDOWS_RESERVED_NAMES.has(finalName.toUpperCase())) {
    return "mod";
  }
  return finalName;
}

/**
 * Finds an existing top-level installed mod whose bare stem matches the sanitized `targetName` (case-insensitive).
 */
export function findExistingModMatch(
  mods: readonly Pick<ModEntry, "folder" | "top_level">[],
  targetName: string,
): string | null {
  if (!targetName.trim()) return null;
  const key = sanitizeFolderName(targetName).toLowerCase();
  const found = mods.find((m) => m.top_level && stripFolderPrefixes(m.folder).toLowerCase() === key);
  return found ? found.folder : null;
}

export function initialInstallDraft(preview: InstallPreview): InstallDraftItem[] {
  return preview.candidates.map((c) => ({
    id: c.id,
    checked: true,
    target_name: c.target_name,
    replace_existing: !!c.existing_folder,
  }));
}

/**
 * Validates draft install items before enabling the Install button.
 * Returns null if ready to install, or a human-readable validation message.
 */
export function validateInstallDraft(
  items: readonly InstallDraftItem[],
  installedMods: readonly Pick<ModEntry, "folder" | "top_level">[],
): string | null {
  const selected = items.filter((i) => i.checked);
  if (selected.length === 0) return "Select at least one mod to install.";
  const seen = new Set<string>();
  for (const item of selected) {
    const trimmed = item.target_name.trim();
    if (!trimmed) return "Folder name cannot be empty.";
    if (trimmed.includes("/") || trimmed.includes("\\") || trimmed === "." || trimmed === "..") {
      return `Invalid folder name: "${trimmed}".`;
    }
    const clean = sanitizeFolderName(trimmed);
    const key = clean.toLowerCase();
    if (seen.has(key)) return `Duplicate folder name: "${clean}".`;
    seen.add(key);
    const existing = findExistingModMatch(installedMods, trimmed);
    if (existing && !item.replace_existing) {
      return `"${clean}" is already installed (${existing}). Enable Replace or rename it.`;
    }
  }
  return null;
}
