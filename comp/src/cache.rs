//! cache.rs — the compiled-program cache.
//!
//! `nk prog.n` compiles to a binary keyed by a hash of everything that
//! determines the output, keeps it, and runs it. The cache is a per-user
//! directory, not a shared temp dir:
//!
//! - the directory is created `0700`, so only its owner can read it or
//!   plant entries in it (the chmod on open also proves ownership — it
//!   fails for anyone else);
//! - a lookup refuses anything that is not a regular file owned by the
//!   user with no group/other write bits: a planted symlink or foreign file
//!   is never executed;
//! - an entry is published by an atomic `rename` from a per-process
//!   temporary, and the generated C is written with an exclusive create, so
//!   no path is followed and two concurrent compiles of one program cannot
//!   corrupt each other; a published binary is always `0700`, whatever the
//!   umask, so the lookup check describes exactly what the cache produces;
//! - the total size is bounded: when it exceeds `NK_CACHE_BYTES` (default
//!   512 MiB) the oldest-compiled entries are removed until it is back under
//!   90% of the bound. Age is compile time, not last use — simple and
//!   predictable; a re-run after eviction just recompiles.
//!
//! Location: `NK_CACHE_DIR`, else `$XDG_CACHE_HOME/nk`, else
//! `$HOME/.cache/nk`. The remaining window is the usual TOCTOU between the
//! lookup check and `exec`, which only the owner (or root) could exploit.

use std::path::{Path, PathBuf};
use std::time::{SystemTime, UNIX_EPOCH};

/// Default bound on the cache's total size (`NK_CACHE_BYTES` overrides).
pub const DEFAULT_MAX_BYTES: u64 = 512 * 1024 * 1024;

/// Temporaries older than this belong to an abandoned compile and are swept.
const STALE_TMP_SECS: u64 = 3600;

pub struct Cache {
    dir: PathBuf,
    max_bytes: u64,
    /// the user the cache directory belongs to (unix)
    #[cfg(unix)]
    owner: u32,
}

/// Result of looking a program up.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum Lookup {
    /// a binary this user compiled: safe to execute
    Hit(PathBuf),
    /// nothing is cached under the key
    Miss,
    /// something is there, but it is not a regular file this user owns with
    /// no group/other write bits — never executed
    Refused(PathBuf),
}

/// Why an insert did not produce a cached binary.
#[derive(Debug)]
pub enum InsertError {
    /// the cache itself failed, or the build could not run
    Build(String),
    /// the C compiler ran and failed; the source is kept at `.0` for inspection
    CompileFailed(PathBuf),
}

/// One cache entry as the eviction planner sees it.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Entry {
    /// the cache key
    pub name: u64,
    pub bytes: u64,
    /// compile time, seconds since the epoch
    pub mtime_secs: u64,
}

/// The bound read from `NK_CACHE_BYTES` (a bad value falls back to the default).
pub fn max_bytes_from_env() -> u64 {
    std::env::var("NK_CACHE_BYTES")
        .ok()
        .and_then(|s| s.trim().parse::<u64>().ok())
        .filter(|n| *n > 0)
        .unwrap_or(DEFAULT_MAX_BYTES)
}

/// Where the cache lives: `NK_CACHE_DIR`, else `$XDG_CACHE_HOME/nk` (only
/// when absolute, per the XDG spec), else `$HOME/.cache/nk`.
pub fn default_dir() -> Option<PathBuf> {
    if let Some(d) = std::env::var_os("NK_CACHE_DIR").filter(|d| !d.is_empty()) {
        return Some(PathBuf::from(d));
    }
    if let Some(x) = std::env::var_os("XDG_CACHE_HOME").filter(|x| !x.is_empty()) {
        let p = PathBuf::from(x);
        if p.is_absolute() {
            return Some(p.join("nk"));
        }
    }
    std::env::var_os("HOME")
        .filter(|h| !h.is_empty())
        .map(|h| PathBuf::from(h).join(".cache").join("nk"))
}

fn mtime_secs(md: &std::fs::Metadata) -> u64 {
    md.modified()
        .ok()
        .and_then(|t| t.duration_since(UNIX_EPOCH).ok())
        .map(|d| d.as_secs())
        .unwrap_or(0)
}

/// `16 hex digits` → the key, for a published entry's file name.
fn key_of(name: &str) -> Option<u64> {
    if name.len() != 16 || !name.bytes().all(|b| b.is_ascii_hexdigit()) {
        return None;
    }
    u64::from_str_radix(name, 16).ok()
}

/// `<key>.<pid>.c` / `.bin`: one of our temporaries.
fn is_temporary(name: &str) -> bool {
    matches!(name.strip_suffix(".c").or_else(|| name.strip_suffix(".bin")), Some(stem) if {
        let mut it = stem.splitn(2, '.');
        it.next().map_or(false, |k| key_of(k).is_some()) && it.next().map_or(false, |p| !p.is_empty() && p.bytes().all(|b| b.is_ascii_digit()))
    })
}

impl Cache {
    /// Open the per-user cache ([`default_dir`], [`max_bytes_from_env`]).
    pub fn open() -> Result<Cache, String> {
        let dir = default_dir()
            .ok_or_else(|| "cannot locate a cache directory: set NK_CACHE_DIR or HOME".to_string())?;
        Cache::at(dir, max_bytes_from_env())
    }

    /// A cache at an explicit directory and size bound (tests, tools).
    pub fn at(dir: PathBuf, max_bytes: u64) -> Result<Cache, String> {
        fs_err(
            std::fs::create_dir_all(&dir),
            &dir,
            "cannot create cache directory",
        )?;
        #[cfg(unix)]
        let owner = {
            use std::os::unix::fs::PermissionsExt;
            // 0700: only the owner can read, write, or plant entries. The
            // chmod also proves we own it.
            std::fs::set_permissions(&dir, std::fs::Permissions::from_mode(0o700))
                .map_err(|e| format!("cannot secure cache directory {}: {}", dir.display(), e))?;
            use std::os::unix::fs::MetadataExt;
            std::fs::metadata(&dir)
                .map_err(|e| format!("cannot read cache directory {}: {}", dir.display(), e))?
                .uid()
        };
        #[cfg(not(unix))]
        let owner = 0u32;
        let _ = owner;
        Ok(Cache { dir, max_bytes, #[cfg(unix)] owner })
    }

    pub fn dir(&self) -> &Path {
        &self.dir
    }

    pub fn max_bytes(&self) -> u64 {
        self.max_bytes
    }

    pub fn path_for(&self, key: u64) -> PathBuf {
        self.dir.join(format!("{:016x}", key))
    }

    /// Is the entry at `path` safe to execute?
    fn acceptable(&self, path: &Path) -> bool {
        // symlink_metadata: never follow a link out of the cache
        let md = match std::fs::symlink_metadata(path) {
            Ok(md) => md,
            Err(_) => return false,
        };
        if !md.file_type().is_file() {
            return false;
        }
        #[cfg(unix)]
        {
            use std::os::unix::fs::MetadataExt;
            md.uid() == self.owner && md.mode() & 0o022 == 0
        }
        #[cfg(not(unix))]
        {
            true
        }
    }

    pub fn lookup(&self, key: u64) -> Lookup {
        let path = self.path_for(key);
        if !path.exists() {
            return Lookup::Miss;
        }
        if self.acceptable(&path) {
            Lookup::Hit(path)
        } else {
            Lookup::Refused(path)
        }
    }

    /// Build and publish the entry for `key`. `build` receives the C source
    /// path to write and the binary path to produce; the binary is renamed
    /// into place only after `build` succeeds.
    pub fn insert(
        &self,
        key: u64,
        build: impl FnOnce(&Path, &Path) -> Result<(), InsertError>,
    ) -> Result<PathBuf, InsertError> {
        let bin = self.path_for(key);
        // per-process temporary names; a stale one (same pid reused after a
        // crash) is removed first — the create itself is exclusive
        let stamp = format!("{:016x}.{}", key, std::process::id());
        let cfile = self.dir.join(format!("{}.c", stamp));
        let tmp_bin = self.dir.join(format!("{}.bin", stamp));
        let _ = std::fs::remove_file(&cfile);
        let _ = std::fs::remove_file(&tmp_bin);
        build(&cfile, &tmp_bin).map_err(|e| {
            let _ = std::fs::remove_file(&tmp_bin);
            if !matches!(e, InsertError::CompileFailed(_)) {
                let _ = std::fs::remove_file(&cfile);
            }
            e
        })?;
        // a umask of 002 would leave the compiler's output group-writable;
        // publish it owner-only so `acceptable` holds for everything we made
        #[cfg(unix)]
        if let Err(e) = std::fs::set_permissions(
            &tmp_bin,
            {
                use std::os::unix::fs::PermissionsExt;
                std::fs::Permissions::from_mode(0o700)
            },
        ) {
            let _ = std::fs::remove_file(&tmp_bin);
            let _ = std::fs::remove_file(&cfile);
            return Err(InsertError::Build(format!("cannot secure cached binary {}: {}", tmp_bin.display(), e)));
        }
        fs_err(std::fs::rename(&tmp_bin, &bin), &bin, "cannot publish cached binary").map_err(InsertError::Build)?;
        let _ = std::fs::remove_file(&cfile);
        Ok(bin)
    }

    /// Every published entry, for the planner.
    pub fn entries(&self) -> Vec<Entry> {
        let mut out = Vec::new();
        if let Ok(rd) = std::fs::read_dir(&self.dir) {
            for e in rd.flatten() {
                let name = e.file_name().to_string_lossy().into_owned();
                if let Some(k) = key_of(&name) {
                    if let Ok(md) = e.metadata() {
                        if md.is_file() {
                            out.push(Entry { name: k, bytes: md.len(), mtime_secs: mtime_secs(&md) });
                        }
                    }
                }
            }
        }
        out.sort_by_key(|e| e.name);
        out
    }

    pub fn total_bytes(&self) -> u64 {
        self.entries().iter().map(|e| e.bytes).sum()
    }

    /// Sweep abandoned temporaries and, if the cache is over its bound,
    /// remove the entries [`plan_eviction`] names (never `keep`). Returns
    /// the bytes removed. Best effort: an entry that cannot be removed is
    /// left for the next pass.
    pub fn evict_excess(&self, keep: u64) -> u64 {
        let now = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map(|d| d.as_secs())
            .unwrap_or(0);
        let mut removed = 0u64;
        if let Ok(rd) = std::fs::read_dir(&self.dir) {
            for e in rd.flatten() {
                let name = e.file_name().to_string_lossy().into_owned();
                if is_temporary(&name) {
                    if let Ok(md) = e.metadata() {
                        if now.saturating_sub(mtime_secs(&md)) > STALE_TMP_SECS {
                            removed += md.len();
                            let _ = std::fs::remove_file(e.path());
                        }
                    }
                }
            }
        }
        let entries = self.entries();
        if entries.iter().map(|e| e.bytes).sum::<u64>() <= self.max_bytes {
            return removed;
        }
        let target = self.max_bytes - self.max_bytes / 10;
        for key in plan_eviction(&entries, keep, target) {
            if let Ok(md) = std::fs::metadata(self.path_for(key)) {
                removed += md.len();
            }
            let _ = std::fs::remove_file(self.path_for(key));
        }
        removed
    }
}

fn fs_err<T>(r: std::io::Result<T>, path: &Path, what: &str) -> Result<T, String> {
    r.map_err(|e| format!("{} {}: {}", what, path.display(), e))
}

/// Which entries to remove so the total falls to `target_bytes` or below:
/// oldest first (ties by key), never `keep`. Pure — the policy is tested
/// without a filesystem.
pub fn plan_eviction(entries: &[Entry], keep: u64, target_bytes: u64) -> Vec<u64> {
    let mut order: Vec<&Entry> = entries.iter().filter(|e| e.name != keep).collect();
    order.sort_by_key(|e| (e.mtime_secs, e.name));
    let mut total: u128 = entries.iter().map(|e| e.bytes as u128).sum();
    let mut out = Vec::new();
    for e in order {
        if total <= target_bytes as u128 {
            break;
        }
        total -= e.bytes as u128;
        out.push(e.name);
    }
    out
}

#[cfg(test)]
mod tests {
    use super::*;

    fn e(name: u64, bytes: u64, mtime: u64) -> Entry {
        Entry { name, bytes, mtime_secs: mtime }
    }

    #[test]
    fn planner_removes_oldest_first_and_never_the_kept_entry() {
        let entries = [e(1, 100, 30), e(2, 100, 10), e(3, 100, 20), e(4, 100, 10)];
        // 400 bytes, want <= 250: the two oldest (10, 10 → keys 2 then 4) go
        assert_eq!(plan_eviction(&entries, 999, 250), vec![2, 4]);
        // already under the target: nothing
        assert_eq!(plan_eviction(&entries, 999, 400), Vec::<u64>::new());
        // the kept entry is skipped even when it is the oldest
        let entries = [e(2, 100, 10), e(3, 100, 20), e(4, 100, 30)];
        assert_eq!(plan_eviction(&entries, 2, 50), vec![3, 4]);
        // the target cannot be reached without the kept entry: take the rest, stop
        assert_eq!(plan_eviction(&entries, 2, 0), vec![3, 4]);
        assert_eq!(plan_eviction(&[], 0, 0), Vec::<u64>::new());
    }

    fn scratch(name: &str) -> PathBuf {
        let d = std::env::temp_dir().join(format!("nk-cache-test-{}-{}", std::process::id(), name));
        let _ = std::fs::remove_dir_all(&d);
        d
    }

    fn fake_build(_: &Path, bin: &Path) -> Result<(), InsertError> {
        std::fs::write(bin, b"#!/bin/sh\nexit 0\n").map_err(|e| InsertError::Build(e.to_string()))
    }

    #[test]
    fn file_name_grammar() {
        assert_eq!(key_of("00000000000000ff"), Some(0xff));
        assert_eq!(key_of("00000000000000fg"), None);
        assert_eq!(key_of("000000000000000ff"), None);
        assert_eq!(key_of("ff"), None);
        assert!(is_temporary("00000000000000ff.4242.c"));
        assert!(is_temporary("00000000000000ff.4242.bin"));
        assert!(!is_temporary("00000000000000ff.4242"));
        assert!(!is_temporary("00000000000000ff.c.4242"));
        assert!(!is_temporary("00000000000000fg.4242.c"));
        assert!(!is_temporary("notes.txt"));
    }

    #[cfg(unix)]
    #[test]
    fn directory_is_private_and_round_trips_a_build() {
        use std::os::unix::fs::PermissionsExt;
        let dir = scratch("private");
        let cache = Cache::at(dir.clone(), 1 << 20).expect("open");
        assert_eq!(std::fs::metadata(&dir).unwrap().permissions().mode() & 0o777, 0o700);
        assert_eq!(cache.lookup(7), Lookup::Miss);
        let bin = cache.insert(7, fake_build).expect("insert");
        assert_eq!(bin, cache.path_for(7));
        assert_eq!(cache.lookup(7), Lookup::Hit(bin.clone()));
        assert!(bin.is_file());
        assert_eq!(std::fs::metadata(&bin).unwrap().permissions().mode() & 0o777, 0o700, "published binaries are owner-only");
        // the generated C and the temporary binary are gone: one entry, nothing else
        let names: Vec<String> = std::fs::read_dir(&dir).unwrap().flatten().map(|e| e.file_name().to_string_lossy().into_owned()).collect();
        assert_eq!(names, vec![format!("{:016x}", 7)]);
        std::fs::remove_dir_all(&dir).ok();
    }

    #[cfg(unix)]
    #[test]
    fn lookup_refuses_anything_the_user_did_not_safely_compile() {
        use std::os::unix::fs::PermissionsExt;
        let dir = scratch("refuse");
        let cache = Cache::at(dir.clone(), 1 << 20).expect("open");
        // a symlink pointing elsewhere
        let outside = scratch("refuse-outside");
        std::fs::write(&outside, "x").unwrap();
        let _ = std::fs::create_dir_all(&dir);
        std::os::unix::fs::symlink(&outside, cache.path_for(1)).unwrap();
        assert_eq!(cache.lookup(1), Lookup::Refused(cache.path_for(1)));
        // a regular file others could have written
        std::fs::write(cache.path_for(2), "x").unwrap();
        std::fs::set_permissions(cache.path_for(2), std::fs::Permissions::from_mode(0o666)).unwrap();
        assert_eq!(cache.lookup(2), Lookup::Refused(cache.path_for(2)));
        // a directory
        std::fs::create_dir_all(cache.path_for(3)).unwrap();
        assert_eq!(cache.lookup(3), Lookup::Refused(cache.path_for(3)));
        // a private regular file is fine
        std::fs::write(cache.path_for(4), "x").unwrap();
        std::fs::set_permissions(cache.path_for(4), std::fs::Permissions::from_mode(0o600)).unwrap();
        assert_eq!(cache.lookup(4), Lookup::Hit(cache.path_for(4)));
        std::fs::remove_dir_all(&dir).ok();
        std::fs::remove_file(&outside).ok();
    }

    #[test]
    fn failures_clean_up_except_a_kept_compile_failure() {
        let dir = scratch("failures");
        let cache = Cache::at(dir.clone(), 1 << 20).expect("open");
        // the build could not run: nothing is left behind
        let r = cache.insert(1, |c, _| {
            std::fs::write(c, "int x;").unwrap();
            Err(InsertError::Build("no cc".to_string()))
        });
        assert!(matches!(r, Err(InsertError::Build(_))));
        assert_eq!(std::fs::read_dir(&dir).unwrap().count(), 0);
        assert_eq!(cache.lookup(1), Lookup::Miss);
        // the C compiler failed: the source stays for inspection, the rest goes
        let r = cache.insert(2, |c, bin| {
            std::fs::write(c, "int main(void){ broken }\n").unwrap();
            std::fs::write(bin, "partial").unwrap();
            Err(InsertError::CompileFailed(c.to_path_buf()))
        });
        let kept = match r {
            Err(InsertError::CompileFailed(p)) => p,
            other => panic!("{other:?}"),
        };
        assert!(kept.is_file(), "the C source is kept for inspection");
        let names: Vec<String> = std::fs::read_dir(&dir).unwrap().flatten().map(|e| e.file_name().to_string_lossy().into_owned()).collect();
        assert_eq!(names, vec![kept.file_name().unwrap().to_string_lossy().into_owned()]);
        std::fs::remove_dir_all(&dir).ok();
    }

    #[cfg(unix)]
    #[test]
    fn eviction_keeps_the_cache_under_its_bound() {
        let dir = scratch("evict");
        // room for about three 1000-byte entries: the 4th pushes it over
        let cache = Cache::at(dir.clone(), 3000).expect("open");
        for k in 1..=4u64 {
            cache.insert(k, |_, bin| std::fs::write(bin, vec![b'x'; 1000]).map_err(|e| InsertError::Build(e.to_string()))).unwrap();
            cache.evict_excess(k);
            std::thread::sleep(std::time::Duration::from_millis(3));
        }
        let entries = cache.entries();
        assert!(entries.len() >= 2 && entries.len() <= 3, "{:?}", entries);
        assert!(cache.total_bytes() <= 3000);
        // the newest entry survived; the oldest was the first to go
        assert!(matches!(cache.lookup(4), Lookup::Hit(_)), "the newest entry survives");
        assert!(matches!(cache.lookup(1), Lookup::Miss), "the oldest entry should have been evicted");
        std::fs::remove_dir_all(&dir).ok();
    }

    #[cfg(unix)]
    #[test]
    fn stale_temporaries_are_swept_and_stray_files_left_alone() {
        let dir = scratch("stale");
        let cache = Cache::at(dir.clone(), 1 << 20).expect("open");
        std::fs::write(dir.join("0000000000000001.999999.c"), "old").unwrap();
        std::fs::write(dir.join("0000000000000001.999999.bin"), "old").unwrap();
        std::fs::write(dir.join("notes.txt"), "not ours").unwrap();
        std::fs::write(cache.path_for(5), "x").unwrap();
        // make the temporaries look an hour old
        for f in ["0000000000000001.999999.c", "0000000000000001.999999.bin"] {
            // std has no set_modified before Rust 1.75; fall back to the file
            // `touch` utility, and skip the assertion when it is unavailable
            let ok = std::process::Command::new("touch").arg("-d").arg("@1").arg(dir.join(f)).status().map(|s| s.success()).unwrap_or(false);
            if !ok {
                return;
            }
        }
        cache.evict_excess(5);
        assert!(!dir.join("0000000000000001.999999.c").exists());
        assert!(!dir.join("0000000000000001.999999.bin").exists());
        assert!(dir.join("notes.txt").exists(), "stray files are never removed");
        assert!(cache.path_for(5).exists());
        std::fs::remove_dir_all(&dir).ok();
    }
}
