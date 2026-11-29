// SPDX-License-Identifier: GPL-3.0-or-later
//! Reads a `.nup` package (https://github.com/a55uka/nup, format 1) and unpacks it into the folder layout the rest
//! of the launcher expects: `<out>/base/{exefs,romfs}`, `<out>/updates/<version>/{exefs,romfs}` and, for the add-on content (DLC)
//! in the package, `<out>/dlc/<title id>/romfs`. Only the exefs and romfs subtrees of each package are written.

use std::fs::{self, File};
use std::io::{BufReader, BufWriter, Read, Seek, SeekFrom, Write};
use std::path::{Path, PathBuf};

const NO_DIR: u32 = 0xFFFF_FFFF;
const KIND_BASE: u8 = 0;
const KIND_UPDATE: u8 = 1;
const KIND_ADDON: u8 = 2;
const MARKER: &str = ".nup_done";

#[derive(Clone, Copy)]
struct Package {
    title_id: u64,
    root_dir: u32,
    exefs_dir: u32,
    romfs_dir: u32,
    version: u32,
    kind: u8,
}

struct Dir {
    name: String,
    first_child: u32,
    child_count: u32,
}

struct FileNode {
    name: String,
    size: u64,
    extent_offset: u64,
    extent_size: u64,
    codec: u8,
}

struct Nup {
    uuid: [u8; 16],
    file_size: u64,
    packages: Vec<Package>,
    dirs: Vec<Dir>,
    files: Vec<FileNode>,
    children: Vec<u32>,
}

fn u32_at(b: &[u8], o: usize) -> Result<u32, String> {
    b.get(o..o + 4).map(|s| u32::from_le_bytes(s.try_into().unwrap())).ok_or_else(|| "The .nup file is truncated.".to_string())
}
fn u64_at(b: &[u8], o: usize) -> Result<u64, String> {
    b.get(o..o + 8).map(|s| u64::from_le_bytes(s.try_into().unwrap())).ok_or_else(|| "The .nup file is truncated.".to_string())
}

fn parse(f: &mut File) -> Result<Nup, String> {
    let real_size = f.metadata().map_err(|e| e.to_string())?.len();
    let mut sb = [0u8; 0x80];
    f.read_exact(&mut sb).map_err(|_| "This file is too small to be a .nup package.".to_string())?;
    if &sb[0..4] != b"NUP\x01" {
        return Err("This is not a .nup package (wrong header).".into());
    }
    let toc_offset = u64_at(&sb, 0x08)?;
    let toc_size = u64_at(&sb, 0x10)?;
    let file_size = u64_at(&sb, 0x40)?;
    if u32_at(&sb, 0x4C)? != 0 {
        return Err("This .nup uses features this launcher does not know.".into());
    }
    if file_size != real_size || toc_offset.checked_add(toc_size).is_none_or(|e| e > real_size) || toc_size > (1 << 30) {
        return Err("The .nup file is damaged or incomplete (size mismatch).".into());
    }
    let mut uuid = [0u8; 16];
    uuid.copy_from_slice(&sb[0x50..0x60]);

    let mut toc = vec![0u8; toc_size as usize];
    f.seek(SeekFrom::Start(toc_offset)).map_err(|e| e.to_string())?;
    f.read_exact(&mut toc).map_err(|e| e.to_string())?;
    if toc.get(0..4) != Some(b"TOC\x01") {
        return Err("The .nup table of contents is invalid.".into());
    }
    let pkg_count = u32_at(&toc, 4)? as usize;
    let dir_count = u64_at(&toc, 8)? as usize;
    let file_count = u64_at(&toc, 0x10)? as usize;
    let pool_off = u64_at(&toc, 0x18)? as usize;
    let pool_size = u64_at(&toc, 0x20)? as usize;
    let pool = toc.get(pool_off..pool_off.saturating_add(pool_size)).ok_or("The .nup string table is out of bounds.")?;

    let name_at = |off: u32, len: u32| -> Result<String, String> {
        let (o, l) = (off as usize, len as usize);
        let raw = pool.get(o..o.saturating_add(l)).ok_or("A name in the .nup is out of bounds.")?;
        Ok(String::from_utf8_lossy(raw).into_owned())
    };

    let mut pos = 0x30usize;
    let mut packages = Vec::with_capacity(pkg_count);
    for _ in 0..pkg_count {
        packages.push(Package {
            title_id: u64_at(&toc, pos)?,
            root_dir: u32_at(&toc, pos + 0x08)?,
            exefs_dir: u32_at(&toc, pos + 0x0C)?,
            romfs_dir: u32_at(&toc, pos + 0x10)?,
            version: u32_at(&toc, pos + 0x14)?,
            kind: *toc.get(pos + 0x18).ok_or("The .nup file is truncated.")?,
        });
        pos += 0x40;
    }
    let mut dirs = Vec::with_capacity(dir_count);
    for _ in 0..dir_count {
        dirs.push(Dir {
            name: name_at(u32_at(&toc, pos)?, u32_at(&toc, pos + 4)?)?,
            first_child: u32_at(&toc, pos + 8)?,
            child_count: u32_at(&toc, pos + 0xC)?,
        });
        pos += 0x18;
    }
    let mut files = Vec::with_capacity(file_count);
    for _ in 0..file_count {
        files.push(FileNode {
            name: name_at(u32_at(&toc, pos)?, u32_at(&toc, pos + 4)?)?,
            size: u64_at(&toc, pos + 8)?,
            extent_offset: u64_at(&toc, pos + 0x10)?,
            extent_size: u64_at(&toc, pos + 0x18)?,
            codec: *toc.get(pos + 0x40).ok_or("The .nup file is truncated.")?,
        });
        pos += 0x50;
    }
    if pool_off < pos || !(pool_off - pos).is_multiple_of(4) {
        return Err("The .nup table of contents is invalid.".into());
    }
    let children = (0..(pool_off - pos) / 4).map(|i| u32_at(&toc, pos + i * 4)).collect::<Result<Vec<_>, _>>()?;
    Ok(Nup { uuid, file_size, packages, dirs, files, children })
}

/// Names in a package are labels, never paths.
fn safe_name(n: &str) -> Result<&str, String> {
    if n.is_empty() || n == "." || n == ".." || n.contains(['/', '\\', ':', '\0']) {
        return Err(format!("The .nup contains an unsafe file name: {:?}", n));
    }
    Ok(n)
}

struct Extractor<'a> {
    nup: &'a Nup,
    src: BufReader<File>,
    done: u64,
    total: u64,
    progress: &'a mut dyn FnMut(u64, u64, &str),
    cancel: &'a dyn Fn() -> bool,
}

impl Extractor<'_> {
    fn dir_total(&self, d: u32, depth: u32) -> u64 {
        if depth > 64 {
            return 0;
        }
        let dir = &self.nup.dirs[d as usize];
        let dc = self.nup.dirs.len() as u32;
        (dir.first_child..dir.first_child + dir.child_count)
            .filter_map(|s| self.nup.children.get(s as usize).copied())
            .map(|id| if id < dc { self.dir_total(id, depth + 1) } else { self.nup.files.get((id - dc) as usize).map_or(0, |f| f.size) })
            .sum()
    }

    fn dir_uncompressed(&self, d: u32, depth: u32) -> bool {
        if depth > 64 {
            return false;
        }
        let Some(dir) = self.nup.dirs.get(d as usize) else { return false };
        let dc = self.nup.dirs.len() as u32;
        for slot in dir.first_child..dir.first_child.saturating_add(dir.child_count) {
            let Some(&id) = self.nup.children.get(slot as usize) else { return false };
            if id < dc {
                if !self.dir_uncompressed(id, depth + 1) {
                    return false;
                }
            } else {
                let Some(f) = self.nup.files.get((id - dc) as usize) else { return false };
                if f.codec != 0 {
                    return false;
                }
            }
        }
        true
    }

    fn dir(&mut self, d: u32, out: &Path, depth: u32) -> Result<(), String> {
        if depth > 64 {
            return Err("The .nup folder tree is too deep.".into());
        }
        let nup = self.nup;
        let dir = nup.dirs.get(d as usize).ok_or("The .nup refers to a folder that does not exist.")?;
        fs::create_dir_all(out).map_err(|e| format!("cannot create {}: {}", out.display(), e))?;
        let dc = nup.dirs.len() as u32;
        for slot in dir.first_child..dir.first_child.saturating_add(dir.child_count) {
            let id = *nup.children.get(slot as usize).ok_or("The .nup folder listing is out of bounds.")?;
            if id < dc {
                let sub = &nup.dirs[id as usize];
                self.dir(id, &out.join(safe_name(&sub.name)?), depth + 1)?;
            } else {
                let f = nup.files.get((id - dc) as usize).ok_or("The .nup refers to a file that does not exist.")?;
                self.file(f, &out.join(safe_name(&f.name)?))?;
            }
        }
        Ok(())
    }

    fn file(&mut self, f: &FileNode, dest: &Path) -> Result<(), String> {
        if (self.cancel)() {
            return Err("cancelled".into());
        }
        (self.progress)(self.done, self.total, &f.name);
        let mut out = BufWriter::with_capacity(1 << 20, File::create(dest).map_err(|e| format!("cannot write {}: {}", dest.display(), e))?);
        if f.size > 0 {
            if f.extent_offset.checked_add(f.extent_size).is_none_or(|e| e > self.nup.file_size) {
                return Err(format!("{} points outside the .nup file.", f.name));
            }
            self.src.seek(SeekFrom::Start(f.extent_offset)).map_err(|e| e.to_string())?;
            let mut part = (&mut self.src).take(f.extent_size);
            let written = match f.codec {
                0 => std::io::copy(&mut part, &mut out).map_err(|e| e.to_string())?,
                1 => {
                    let mut dec = zstd::stream::read::Decoder::new(&mut part).map_err(|e| e.to_string())?;
                    std::io::copy(&mut dec, &mut out).map_err(|e| format!("{} could not be decompressed: {}", f.name, e))?
                }
                c => return Err(format!("{} uses an unknown compression ({}).", f.name, c)),
            };
            if written != f.size {
                return Err(format!("{} has the wrong size after unpacking.", f.name));
            }
        }
        out.flush().map_err(|e| format!("cannot write {}: {}", dest.display(), e))?;
        self.done += f.size;
        Ok(())
    }
}

fn chosen_romfs_package(nup: &Nup) -> Option<usize> {
    // Matches runtime/src/core/nup.cpp: highest update with a RomFS, else base game with a RomFS.
    nup.packages
        .iter()
        .enumerate()
        .filter(|(_, p)| p.kind == KIND_UPDATE && p.romfs_dir != NO_DIR && (p.romfs_dir as usize) < nup.dirs.len())
        .max_by_key(|(_, p)| p.version)
        .or_else(|| {
            nup.packages.iter().enumerate().find(|(_, p)| p.kind == KIND_BASE && p.romfs_dir != NO_DIR && (p.romfs_dir as usize) < nup.dirs.len())
        })
        .map(|(i, _)| i)
}

fn dir_file_count(nup: &Nup, d: u32, depth: u32) -> Result<u64, String> {
    if depth > 64 {
        return Err("The .nup folder tree is too deep.".into());
    }
    let dir = nup.dirs.get(d as usize).ok_or("The .nup refers to a folder that does not exist.")?;
    let dc = nup.dirs.len() as u32;
    let mut count = 0u64;
    for slot in dir.first_child..dir.first_child.saturating_add(dir.child_count) {
        let id = *nup.children.get(slot as usize).ok_or("The .nup folder listing is out of bounds.")?;
        if id < dc {
            count = count.saturating_add(dir_file_count(nup, id, depth + 1)?);
        } else {
            if (id - dc) as usize >= nup.files.len() {
                return Err("The .nup refers to a file that does not exist.".into());
            }
            count = count.saturating_add(1);
        }
    }
    Ok(count)
}

/// Counts the files in the chosen RomFS tree of a `.nup` package without unpacking it.
pub fn romfs_file_count(nup_path: &Path) -> Result<u64, String> {
    let mut file = File::open(nup_path).map_err(|e| format!("cannot open {}: {}", nup_path.display(), e))?;
    let nup = parse(&mut file)?;
    let idx = chosen_romfs_package(&nup).ok_or("This .nup has no RomFS in it.")?;
    dir_file_count(&nup, nup.packages[idx].romfs_dir, 0)
}

fn uuid_hex(u: &[u8; 16]) -> String {
    u.iter().map(|b| format!("{:02x}", b)).collect()
}

/// Unpacks `nup_path` into `out`. A finished unpack of the same package is reused. `progress(done, total, current file)`
/// is called per file; `cancel` is polled between files. Returns `out`.
/// When the chosen game package's RomFS is stored uncompressed (codec 0), only `exefs/` and add-ons (`dlc/`) are unpacked
/// and `<dest>/romfs.nup` is written pointing at `nup_path` so the runtime and shader extractor read RomFS straight from the `.nup`.
pub fn extract(nup_path: &Path, out: &Path, progress: &mut dyn FnMut(u64, u64, &str), cancel: &dyn Fn() -> bool) -> Result<PathBuf, String> {
    let abs_nup = std::path::absolute(nup_path).unwrap_or_else(|_| nup_path.to_path_buf());
    let abs_nup_fwd = crate::dump::fwd(&abs_nup);
    let mut file = File::open(&abs_nup).map_err(|e| format!("cannot open {}: {}", abs_nup.display(), e))?;
    let nup = parse(&mut file)?;

    // (package, destination) pairs for the base, the updates and the add-ons (the runtime serves dlc/ as [aoc] dir).
    let mut jobs: Vec<(usize, &Package, PathBuf)> = Vec::new();
    for (idx, p) in nup.packages.iter().enumerate() {
        match p.kind {
            KIND_BASE => jobs.push((idx, p, out.join("base"))),
            KIND_UPDATE => jobs.push((idx, p, out.join("updates").join(p.version.to_string()))),
            KIND_ADDON => jobs.push((idx, p, out.join("dlc").join(format!("{:016X}", p.title_id)))),
            _ => {}
        }
    }
    if !jobs.iter().any(|(_, p, _)| p.kind != KIND_ADDON) {
        return Err("This .nup has no base game or update in it.".into());
    }

    let chosen_idx = chosen_romfs_package(&nup);

    let mut ex = Extractor { nup: &nup, src: BufReader::with_capacity(1 << 20, file), done: 0, total: 0, progress, cancel };
    // Only use direct .nup RomFS mode when:
    // 1. There is a single non-addon package with a RomFS (so multi-version .nups keep full extraction and dump::scan()'s fallback
    //    to older supported versions still works).
    // 2. Both the chosen package's RomFS and ExeFS (if present) are stored uncompressed (codec 0), since runtime/src/loader/nup.cpp
    //    validates both subtrees and rejects any compressed entry.
    let romfs_pkg_count =
        nup.packages.iter().filter(|p| p.kind != KIND_ADDON && p.romfs_dir != NO_DIR && (p.romfs_dir as usize) < nup.dirs.len()).count();
    let direct_romfs = romfs_pkg_count == 1
        && chosen_idx.is_some_and(|i| {
            let p = &nup.packages[i];
            let exefs_ok = p.exefs_dir == NO_DIR || ex.dir_uncompressed(p.exefs_dir, 0);
            exefs_ok && ex.dir_uncompressed(p.romfs_dir, 0)
        });

    // ":dlc" marks unpacks that include add-ons; ":direct:<path>" marks direct-.nup RomFS unpacks bound to that package path.
    let has_addons = nup.packages.iter().any(|p| p.kind == KIND_ADDON);
    let stamp = if direct_romfs {
        format!("{}:{}{}:direct:{}", uuid_hex(&nup.uuid), nup.file_size, if has_addons { ":dlc" } else { "" }, abs_nup_fwd)
    } else {
        format!("{}:{}{}", uuid_hex(&nup.uuid), nup.file_size, if has_addons { ":dlc" } else { "" })
    };
    if fs::read_to_string(out.join(MARKER)).map(|s| s.trim() == stamp).unwrap_or(false) {
        return Ok(out.to_path_buf());
    }
    if out.exists() {
        fs::remove_dir_all(out).map_err(|e| format!("cannot clear {}: {}", out.display(), e))?;
    }
    fs::create_dir_all(out).map_err(|e| format!("cannot create {}: {}", out.display(), e))?;

    for (idx, p, _) in &jobs {
        if p.exefs_dir != NO_DIR && (p.exefs_dir as usize) < nup.dirs.len() {
            ex.total += ex.dir_total(p.exefs_dir, 0);
        }
        let unpack_romfs = p.kind == KIND_ADDON || (!direct_romfs && (chosen_idx.is_none() || Some(*idx) == chosen_idx || p.kind != KIND_ADDON));
        if unpack_romfs && p.romfs_dir != NO_DIR && (p.romfs_dir as usize) < nup.dirs.len() {
            ex.total += ex.dir_total(p.romfs_dir, 0);
        }
    }
    for (idx, p, dest) in &jobs {
        if p.root_dir as usize >= nup.dirs.len() {
            return Err("The .nup package tree is invalid.".into());
        }
        if p.exefs_dir != NO_DIR {
            if p.exefs_dir as usize >= nup.dirs.len() {
                return Err("The .nup package tree is invalid.".into());
            }
            ex.dir(p.exefs_dir, &dest.join("exefs"), 0)?;
        }
        if p.romfs_dir != NO_DIR {
            if p.romfs_dir as usize >= nup.dirs.len() {
                return Err("The .nup package tree is invalid.".into());
            }
            if direct_romfs && p.kind != KIND_ADDON {
                if Some(*idx) == chosen_idx {
                    fs::create_dir_all(dest).map_err(|e| format!("cannot create {}: {}", dest.display(), e))?;
                    fs::write(dest.join("romfs.nup"), format!("{abs_nup_fwd}\n"))
                        .map_err(|e| format!("cannot write {}: {}", dest.join("romfs.nup").display(), e))?;
                }
            } else {
                ex.dir(p.romfs_dir, &dest.join("romfs"), 0)?;
            }
        }
    }
    (ex.progress)(ex.total, ex.total, "");
    fs::write(out.join(MARKER), stamp).map_err(|e| e.to_string())?;
    Ok(out.to_path_buf())
}

#[cfg(test)]
mod tests {
    use super::*;

    fn write_nup_fixture(path: &Path, packages: &[Package], dirs: &[Dir], files: &[FileNode], children: &[u32]) {
        let mut pool = Vec::new();
        let mut intern = |s: &str| -> (u32, u32) {
            let off = pool.len() as u32;
            pool.extend_from_slice(s.as_bytes());
            (off, s.len() as u32)
        };
        let dir_names: Vec<(u32, u32)> = dirs.iter().map(|d| intern(&d.name)).collect();
        let file_names: Vec<(u32, u32)> = files.iter().map(|f| intern(&f.name)).collect();

        let pool_off = 0x30 + packages.len() * 0x40 + dirs.len() * 0x18 + files.len() * 0x50 + children.len() * 4;
        let mut toc = Vec::with_capacity(pool_off + pool.len());
        toc.extend_from_slice(b"TOC\x01");
        toc.extend_from_slice(&(packages.len() as u32).to_le_bytes());
        toc.extend_from_slice(&(dirs.len() as u64).to_le_bytes());
        toc.extend_from_slice(&(files.len() as u64).to_le_bytes());
        toc.extend_from_slice(&(pool_off as u64).to_le_bytes());
        toc.extend_from_slice(&(pool.len() as u64).to_le_bytes());
        toc.resize(0x30, 0);

        for p in packages {
            let mut rec = [0u8; 0x40];
            rec[0x00..0x08].copy_from_slice(&p.title_id.to_le_bytes());
            rec[0x08..0x0C].copy_from_slice(&p.root_dir.to_le_bytes());
            rec[0x0C..0x10].copy_from_slice(&p.exefs_dir.to_le_bytes());
            rec[0x10..0x14].copy_from_slice(&p.romfs_dir.to_le_bytes());
            rec[0x14..0x18].copy_from_slice(&p.version.to_le_bytes());
            rec[0x18] = p.kind;
            toc.extend_from_slice(&rec);
        }
        for (d, (off, len)) in dirs.iter().zip(dir_names) {
            let mut rec = [0u8; 0x18];
            rec[0x00..0x04].copy_from_slice(&off.to_le_bytes());
            rec[0x04..0x08].copy_from_slice(&len.to_le_bytes());
            rec[0x08..0x0C].copy_from_slice(&d.first_child.to_le_bytes());
            rec[0x0C..0x10].copy_from_slice(&d.child_count.to_le_bytes());
            toc.extend_from_slice(&rec);
        }
        for (f, (off, len)) in files.iter().zip(file_names) {
            let mut rec = [0u8; 0x50];
            rec[0x00..0x04].copy_from_slice(&off.to_le_bytes());
            rec[0x04..0x08].copy_from_slice(&len.to_le_bytes());
            rec[0x08..0x10].copy_from_slice(&f.size.to_le_bytes());
            rec[0x10..0x18].copy_from_slice(&f.extent_offset.to_le_bytes());
            rec[0x18..0x20].copy_from_slice(&f.extent_size.to_le_bytes());
            rec[0x40] = f.codec;
            toc.extend_from_slice(&rec);
        }
        for c in children {
            toc.extend_from_slice(&c.to_le_bytes());
        }
        toc.extend_from_slice(&pool);

        let toc_offset = 0x80u64;
        let toc_size = toc.len() as u64;
        let file_size = toc_offset + toc_size;
        let mut sb = [0u8; 0x80];
        sb[0x00..0x04].copy_from_slice(b"NUP\x01");
        sb[0x08..0x10].copy_from_slice(&toc_offset.to_le_bytes());
        sb[0x10..0x18].copy_from_slice(&toc_size.to_le_bytes());
        sb[0x40..0x48].copy_from_slice(&file_size.to_le_bytes());

        let mut out = Vec::with_capacity(file_size as usize);
        out.extend_from_slice(&sb);
        out.extend_from_slice(&toc);
        fs::write(path, out).unwrap();
    }

    fn dummy_file(name: &str) -> FileNode {
        FileNode { name: name.into(), size: 0, extent_offset: 0, extent_size: 0, codec: 0 }
    }

    #[test]
    fn romfs_file_count_picks_highest_update_and_excludes_base_dlc_and_exefs() {
        let root = std::env::temp_dir().join(format!("fefw-nup-count-{}", std::process::id()));
        let _ = fs::remove_dir_all(&root);
        fs::create_dir_all(&root).unwrap();

        // Dirs:
        // 0: base romfs (1 file: f0)
        // 1: update v65536 romfs (2 files: f1, f2)
        // 2: update v131072 romfs (f3 + subdir 3 -> f4, f5) => 3 files total
        // 3: subdir under dir 2
        // 4: update v131072 exefs (1 file: f6 — must not be counted)
        // 5: dlc romfs (1 file: f7 — must not be counted)
        let dirs = vec![
            Dir { name: "base_romfs".into(), first_child: 0, child_count: 1 },
            Dir { name: "upd1_romfs".into(), first_child: 1, child_count: 2 },
            Dir { name: "upd2_romfs".into(), first_child: 3, child_count: 2 },
            Dir { name: "sub".into(), first_child: 5, child_count: 2 },
            Dir { name: "exefs".into(), first_child: 7, child_count: 1 },
            Dir { name: "dlc_romfs".into(), first_child: 8, child_count: 1 },
        ];
        let files: Vec<FileNode> = (0..8).map(|i| dummy_file(&format!("f{i}"))).collect();
        let dc = dirs.len() as u32;
        let children = vec![
            dc,     // dir 0: f0
            dc + 1, // dir 1: f1
            dc + 2, // dir 1: f2
            dc + 3, // dir 2: f3
            3,      // dir 2: subdir 3
            dc + 4, // dir 3: f4
            dc + 5, // dir 3: f5
            dc + 6, // dir 4: f6 (exefs)
            dc + 7, // dir 5: f7 (dlc)
        ];
        let packages = vec![
            Package { title_id: 1, root_dir: 0, exefs_dir: NO_DIR, romfs_dir: 0, version: 0, kind: KIND_BASE },
            Package { title_id: 1, root_dir: 1, exefs_dir: NO_DIR, romfs_dir: 1, version: 65536, kind: KIND_UPDATE },
            Package { title_id: 1, root_dir: 2, exefs_dir: 4, romfs_dir: 2, version: 131072, kind: KIND_UPDATE },
            Package { title_id: 2, root_dir: 5, exefs_dir: NO_DIR, romfs_dir: 5, version: 0, kind: KIND_ADDON },
        ];
        let p_upd = root.join("with_update.nup");
        write_nup_fixture(&p_upd, &packages, &dirs, &files, &children);
        assert_eq!(romfs_file_count(&p_upd), Ok(3));

        // Base-only fallback (no update packages, DLC still ignored)
        let p_base = root.join("base_only.nup");
        write_nup_fixture(&p_base, &[packages[0], packages[3]], &dirs, &files, &children);
        assert_eq!(romfs_file_count(&p_base), Ok(1));

        // Addon-only .nup has no base/update RomFS
        let p_dlc = root.join("dlc_only.nup");
        write_nup_fixture(&p_dlc, &[packages[3]], &dirs, &files, &children);
        assert!(romfs_file_count(&p_dlc).unwrap_err().contains("no RomFS"));

        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn romfs_file_count_rejects_broken_child_and_file_refs() {
        let root = std::env::temp_dir().join(format!("fefw-nup-broken-{}", std::process::id()));
        let _ = fs::remove_dir_all(&root);
        fs::create_dir_all(&root).unwrap();

        let pkg = Package { title_id: 1, root_dir: 0, exefs_dir: NO_DIR, romfs_dir: 0, version: 131072, kind: KIND_UPDATE };

        // Out-of-bounds child slot
        let p_slot = root.join("bad_slot.nup");
        write_nup_fixture(&p_slot, &[pkg], &[Dir { name: "r".into(), first_child: 0, child_count: 2 }], &[dummy_file("a")], &[1]);
        assert!(romfs_file_count(&p_slot).unwrap_err().contains("out of bounds"));

        // Out-of-bounds file index (id >= dirs.len() + files.len())
        let p_file = root.join("bad_file.nup");
        write_nup_fixture(&p_file, &[pkg], &[Dir { name: "r".into(), first_child: 0, child_count: 1 }], &[dummy_file("a")], &[99]);
        assert!(romfs_file_count(&p_file).unwrap_err().contains("does not exist"));

        // Cyclic directory reference (hits depth guard)
        let p_cycle = root.join("cycle.nup");
        write_nup_fixture(&p_cycle, &[pkg], &[Dir { name: "r".into(), first_child: 0, child_count: 1 }], &[], &[0]);
        assert!(romfs_file_count(&p_cycle).unwrap_err().contains("too deep"));

        let _ = fs::remove_dir_all(&root);
    }
}
