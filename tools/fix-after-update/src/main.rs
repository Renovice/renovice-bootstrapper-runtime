//! renovice-fix-after-update
//!
//! Run before every launch (invoked by `Launch with OpenWF.bat`).
//!
//! After a Steam update, `Warframe.x64.exe` restores DE's load-config `DependentLoadFlags`
//! (`0x800`, `LOAD_LIBRARY_SEARCH_SYSTEM32`), which prevents Windows from loading the
//! RENOVICE bootstrapper proxy DLL (`WTSAPI32.dll`) from the game folder and causes the
//! game to exit with "Please run Warframe from the Launcher".
//!
//! This tool clears only those two bytes in `IMAGE_LOAD_CONFIG_DIRECTORY64.DependentLoadFlags`
//! (offset `0x4E`, identical to Sideloadify), backing up the stock executable once per image
//! SHA-256 into `_autofix_backup/`. On an already-patched executable it changes nothing.

use std::env;
use std::fs::{self, File, OpenOptions};
use std::io::{self, Read, Seek, SeekFrom, Write};
use std::path::{Path, PathBuf};
use std::process;

const LOAD_CONFIG_DIR_INDEX: usize = 10;
const DEPENDENT_LOAD_FLAGS_OFFSET: u64 = 0x4E;
const APP_DIR_FLAGS: u16 = 0x0100 | 0x0200 | 0x1000;

fn read_u16_le(file: &mut File, pos: u64) -> io::Result<u16> {
    let mut buf = [0u8; 2];
    file.seek(SeekFrom::Start(pos))?;
    file.read_exact(&mut buf)?;
    Ok(u16::from_le_bytes(buf))
}

fn read_u32_le(file: &mut File, pos: u64) -> io::Result<u32> {
    let mut buf = [0u8; 4];
    file.seek(SeekFrom::Start(pos))?;
    file.read_exact(&mut buf)?;
    Ok(u32::from_le_bytes(buf))
}

/// Locate the file offset of `IMAGE_LOAD_CONFIG_DIRECTORY64.DependentLoadFlags` and return
/// `(Some(file_offset), current_flags)` or `(None, 0)` if absent.
fn inspect_dependent_load_flags(path: &Path) -> io::Result<(Option<u64>, u16)> {
    let mut f = File::open(path)?;
    let nt = read_u32_le(&mut f, 0x3C)? as u64;
    let sections = read_u16_le(&mut f, nt + 6)?;
    let opt_size = read_u16_le(&mut f, nt + 20)? as u64;
    let opt = nt + 24;
    // PE32+ (64-bit) optional header: DataDirectory starts at opt + 112.
    let rva = read_u32_le(&mut f, opt + 112 + (8 * LOAD_CONFIG_DIR_INDEX as u64))?;
    if rva == 0 {
        return Ok((None, 0));
    }

    for i in 0..sections {
        let h = opt + opt_size + (i as u64) * 40;
        let vsize = read_u32_le(&mut f, h + 8)?;
        let va = read_u32_le(&mut f, h + 12)?;
        let rsize = read_u32_le(&mut f, h + 16)?;
        let roff = read_u32_le(&mut f, h + 20)?;
        let span = vsize.max(rsize);
        if va <= rva && rva < va.saturating_add(span) {
            let off = (rva - va) as u64 + roff as u64;
            let declared = read_u32_le(&mut f, off)? as u64;
            if declared >= DEPENDENT_LOAD_FLAGS_OFFSET + 2 {
                let field_off = off + DEPENDENT_LOAD_FLAGS_OFFSET;
                let flags = read_u16_le(&mut f, field_off)?;
                return Ok((Some(field_off), flags));
            }
            break;
        }
    }
    Ok((None, 0))
}

// Minimal, zero-dependency FIPS 180-4 SHA-256 for stock-exe backup fingerprinting.
struct Sha256 {
    h: [u32; 8],
    buf: [u8; 64],
    buf_len: usize,
    total_len: u64,
}

impl Sha256 {
    const K: [u32; 64] = [
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
        0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
        0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
        0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
        0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
        0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
        0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
    ];

    fn new() -> Self {
        Self {
            h: [
                0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19,
            ],
            buf: [0u8; 64],
            buf_len: 0,
            total_len: 0,
        }
    }

    fn compress(h: &mut [u32; 8], block: &[u8; 64]) {
        let mut w = [0u32; 64];
        for i in 0..16 {
            w[i] = u32::from_be_bytes([
                block[i * 4],
                block[i * 4 + 1],
                block[i * 4 + 2],
                block[i * 4 + 3],
            ]);
        }
        for i in 16..64 {
            let s0 = w[i - 15].rotate_right(7) ^ w[i - 15].rotate_right(18) ^ (w[i - 15] >> 3);
            let s1 = w[i - 2].rotate_right(17) ^ w[i - 2].rotate_right(19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16].wrapping_add(s0).wrapping_add(w[i - 7]).wrapping_add(s1);
        }
        let [mut a, mut b, mut c, mut d, mut e, mut f, mut g, mut hh] = *h;
        for i in 0..64 {
            let s1 = e.rotate_right(6) ^ e.rotate_right(11) ^ e.rotate_right(25);
            let ch = (e & f) ^ ((!e) & g);
            let t1 = hh.wrapping_add(s1).wrapping_add(ch).wrapping_add(Self::K[i]).wrapping_add(w[i]);
            let s0 = a.rotate_right(2) ^ a.rotate_right(13) ^ a.rotate_right(22);
            let maj = (a & b) ^ (a & c) ^ (b & c);
            let t2 = s0.wrapping_add(maj);
            hh = g;
            g = f;
            f = e;
            e = d.wrapping_add(t1);
            d = c;
            c = b;
            b = a;
            a = t1.wrapping_add(t2);
        }
        h[0] = h[0].wrapping_add(a);
        h[1] = h[1].wrapping_add(b);
        h[2] = h[2].wrapping_add(c);
        h[3] = h[3].wrapping_add(d);
        h[4] = h[4].wrapping_add(e);
        h[5] = h[5].wrapping_add(f);
        h[6] = h[6].wrapping_add(g);
        h[7] = h[7].wrapping_add(hh);
    }

    fn update(&mut self, mut data: &[u8]) {
        self.total_len += data.len() as u64;
        if self.buf_len > 0 {
            let take = (64 - self.buf_len).min(data.len());
            self.buf[self.buf_len..self.buf_len + take].copy_from_slice(&data[..take]);
            self.buf_len += take;
            data = &data[take..];
            if self.buf_len == 64 {
                let block = self.buf;
                Self::compress(&mut self.h, &block);
                self.buf_len = 0;
            }
        }
        while data.len() >= 64 {
            let block: &[u8; 64] = data[..64].try_into().unwrap();
            Self::compress(&mut self.h, block);
            data = &data[64..];
        }
        if !data.is_empty() {
            self.buf[..data.len()].copy_from_slice(data);
            self.buf_len = data.len();
        }
    }

    fn finalize_hex(mut self) -> String {
        let bit_len = self.total_len * 8;
        self.buf[self.buf_len] = 0x80;
        self.buf_len += 1;
        if self.buf_len > 56 {
            self.buf[self.buf_len..64].fill(0);
            let block = self.buf;
            Self::compress(&mut self.h, &block);
            self.buf_len = 0;
        }
        self.buf[self.buf_len..56].fill(0);
        self.buf[56..64].copy_from_slice(&bit_len.to_be_bytes());
        let block = self.buf;
        Self::compress(&mut self.h, &block);
        let mut out = String::with_capacity(64);
        for word in self.h {
            out.push_str(&format!("{:08x}", word));
        }
        out
    }
}

fn sha256_file(path: &Path) -> io::Result<String> {
    let mut f = File::open(path)?;
    let mut hasher = Sha256::new();
    let mut chunk = vec![0u8; 256 * 1024];
    loop {
        let n = f.read(&mut chunk)?;
        if n == 0 {
            break;
        }
        hasher.update(&chunk[..n]);
    }
    Ok(hasher.finalize_hex())
}

fn resolve_game_dir() -> PathBuf {
    let mut args = env::args().skip(1);
    while let Some(arg) = args.next() {
        if arg == "--game-dir" {
            if let Some(p) = args.next() {
                return PathBuf::from(p);
            }
        } else if !arg.starts_with('-') {
            return PathBuf::from(arg);
        }
    }
    if let Ok(exe) = env::current_exe() {
        if let Some(exe_dir) = exe.parent() {
            if exe_dir.join("Warframe.x64.exe").exists() {
                return exe_dir.to_path_buf();
            }
            if let Some(parent) = exe_dir.parent() {
                if parent.join("Warframe.x64.exe").exists() {
                    return parent.to_path_buf();
                }
            }
        }
    }
    env::current_dir().unwrap_or_else(|_| PathBuf::from("."))
}

fn run(game_dir: &Path) -> Result<(), String> {
    let exe = game_dir.join("Warframe.x64.exe");
    let dll = game_dir.join("WTSAPI32.dll");

    if !exe.exists() {
        return Err(format!("[fix] Warframe.x64.exe not found in {}", game_dir.display()));
    }
    if !dll.exists() {
        eprintln!("[fix] WARNING: WTSAPI32.dll (bootstrapper) is missing from {}", game_dir.display());
    }

    let (field_opt, flags) = inspect_dependent_load_flags(&exe)
        .map_err(|e| format!("[fix] Failed to inspect {}: {}", exe.display(), e))?;

    if flags == 0 || (flags & APP_DIR_FLAGS) != 0 {
        println!(
            "[fix] Warframe.x64.exe already loads the bootstrapper (DependentLoadFlags=0x{:X})",
            flags
        );
        return Ok(());
    }

    let field_off = field_opt.ok_or_else(|| {
        "[fix] DependentLoadFlags was nonzero but load-config offset was missing".to_string()
    })?;

    // Back up the stock executable once per image hash.
    let before_hash = sha256_file(&exe)
        .map_err(|e| format!("[fix] Failed to hash {}: {}", exe.display(), e))?;
    let backup_dir = game_dir.join("_autofix_backup");
    fs::create_dir_all(&backup_dir)
        .map_err(|e| format!("[fix] Failed to create {}: {}", backup_dir.display(), e))?;
    let backup_path = backup_dir.join(format!("Warframe.x64.exe.stock-{}.bak", &before_hash[..12]));
    if !backup_path.exists() {
        fs::copy(&exe, &backup_path)
            .map_err(|e| format!("[fix] Failed to back up stock exe: {}", e))?;
    }

    // Open for read/write (fails cleanly if Warframe.x64.exe is currently running).
    let mut f = OpenOptions::new().read(true).write(true).open(&exe).map_err(|e| {
        format!(
            "[fix] Could not open Warframe.x64.exe for patching (close Warframe and try again): {}",
            e
        )
    })?;
    f.seek(SeekFrom::Start(field_off))
        .and_then(|_| f.write_all(&[0u8, 0u8]))
        .and_then(|_| f.sync_all())
        .map_err(|e| format!("[fix] Failed to write DependentLoadFlags patch: {}", e))?;
    drop(f);

    let after_hash = sha256_file(&exe)
        .map_err(|e| format!("[fix] Failed to re-hash patched exe: {}", e))?;
    println!(
        "[fix] Patched Warframe.x64.exe after a game update: DependentLoadFlags 0x{:X} -> 0 (stock {}, patched {}); stock copy in _autofix_backup",
        flags,
        &before_hash[..12],
        &after_hash[..12]
    );
    Ok(())
}

fn main() {
    let game_dir = resolve_game_dir();
    if let Err(msg) = run(&game_dir) {
        eprintln!("{}", msg);
        process::exit(1);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn build_synthetic_pe(dependent_load_flags: u16) -> Vec<u8> {
        let mut img = vec![0u8; 0x600];
        let nt: usize = 0x80;
        img[0x3C..0x40].copy_from_slice(&(nt as u32).to_le_bytes());
        // NumberOfSections = 1 at nt + 6
        img[nt + 6..nt + 8].copy_from_slice(&1u16.to_le_bytes());
        // SizeOfOptionalHeader = 0xF0 at nt + 20
        let opt_size: u16 = 0xF0;
        img[nt + 20..nt + 22].copy_from_slice(&opt_size.to_le_bytes());
        let opt = nt + 24;
        // DataDirectory[10] (LOAD_CONFIG) RVA = 0x2000 at opt + 112 + 80
        let lc_rva: u32 = 0x2000;
        img[opt + 112 + 80..opt + 112 + 84].copy_from_slice(&lc_rva.to_le_bytes());
        // Section header 0 at opt + opt_size
        let sec = opt + opt_size as usize;
        img[sec + 8..sec + 12].copy_from_slice(&0x200u32.to_le_bytes());  // VirtualSize
        img[sec + 12..sec + 16].copy_from_slice(&0x2000u32.to_le_bytes()); // VirtualAddress
        img[sec + 16..sec + 20].copy_from_slice(&0x200u32.to_le_bytes());  // SizeOfRawData
        img[sec + 20..sec + 24].copy_from_slice(&0x400u32.to_le_bytes());  // PointerToRawData
        // Load config at raw offset 0x400: Size = 0x100, DependentLoadFlags at +0x4E
        img[0x400..0x404].copy_from_slice(&0x100u32.to_le_bytes());
        img[0x44E..0x450].copy_from_slice(&dependent_load_flags.to_le_bytes());
        img
    }

    #[test]
    fn sha256_nist_abc() {
        let mut h = Sha256::new();
        h.update(b"abc");
        assert_eq!(
            h.finalize_hex(),
            "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"
        );
    }

    #[test]
    fn patches_stock_pe_and_is_idempotent() {
        let dir = env::temp_dir().join(format!("renovice_fix_test_{}", process::id()));
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(&dir).unwrap();
        let exe = dir.join("Warframe.x64.exe");
        fs::write(&exe, build_synthetic_pe(0x0800)).unwrap();
        fs::write(dir.join("WTSAPI32.dll"), b"stub").unwrap();

        let (off, flags) = inspect_dependent_load_flags(&exe).unwrap();
        assert_eq!(off, Some(0x44E));
        assert_eq!(flags, 0x0800);

        // First run patches 0x800 -> 0 and creates backup.
        run(&dir).unwrap();
        let (_, flags_after) = inspect_dependent_load_flags(&exe).unwrap();
        assert_eq!(flags_after, 0);
        let backups: Vec<_> = fs::read_dir(dir.join("_autofix_backup")).unwrap().collect();
        assert_eq!(backups.len(), 1);

        // Second run is a no-op.
        let hash1 = sha256_file(&exe).unwrap();
        run(&dir).unwrap();
        assert_eq!(sha256_file(&exe).unwrap(), hash1);

        let _ = fs::remove_dir_all(&dir);
    }
}
