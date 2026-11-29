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
 * Resolves a mod entry in a freshly updated snapshot after a toggle or reorder renamed its folder.
 */
export function findModAfterMutation(mods: readonly ModEntry[], previousFolder: string): ModEntry | undefined {
  const exact = mods.find((m) => m.folder === previousFolder);
  if (exact) return exact;
  const base = stripFolderPrefixes(previousFolder).toLowerCase();
  if (!base) return undefined;
  return mods.find((m) => stripFolderPrefixes(m.folder).toLowerCase() === base);
}
