use std::collections::BTreeSet;

pub fn read_u16(data: &[u8], offset: usize) -> Result<u16, String> {
    let slice = data
        .get(offset..offset + 2)
        .ok_or_else(|| format!("PE read_u16 out of bounds at 0x{offset:x}"))?;
    Ok(u16::from_le_bytes([slice[0], slice[1]]))
}

pub fn read_u32(data: &[u8], offset: usize) -> Result<u32, String> {
    let slice = data
        .get(offset..offset + 4)
        .ok_or_else(|| format!("PE read_u32 out of bounds at 0x{offset:x}"))?;
    Ok(u32::from_le_bytes([slice[0], slice[1], slice[2], slice[3]]))
}

pub fn read_u64(data: &[u8], offset: usize) -> Result<u64, String> {
    let slice = data
        .get(offset..offset + 8)
        .ok_or_else(|| format!("PE read_u64 out of bounds at 0x{offset:x}"))?;
    Ok(u64::from_le_bytes([
        slice[0], slice[1], slice[2], slice[3], slice[4], slice[5], slice[6], slice[7],
    ]))
}

pub fn read_cstr(data: &[u8], offset: usize) -> Option<String> {
    if offset >= data.len() {
        return None;
    }
    let tail = &data[offset..];
    let end = tail.iter().position(|&b| b == 0)?;
    std::str::from_utf8(&tail[..end]).ok().map(|s| s.to_string())
}

/// Map a PE32+ file at its section RVAs so RVA arithmetic (rel32 targets, import/export
/// directory walks, resource walks) matches the in-process image layout exactly.
pub fn map_image(file: &[u8]) -> Result<Vec<u8>, String> {
    if file.len() < 0x40 || read_u16(file, 0)? != 0x5A4D {
        return Err("not a valid MZ/PE binary".to_string());
    }
    let nt = read_u32(file, 0x3C)? as usize;
    if read_u32(file, nt)? != 0x0000_4550 {
        return Err("missing PE signature".to_string());
    }
    let sections = read_u16(file, nt + 6)? as usize;
    let optional_size = read_u16(file, nt + 20)? as usize;
    let optional = nt + 24;
    let magic = read_u16(file, optional)?;
    if magic != 0x20B {
        return Err(format!("expected PE32+ (0x20B), got 0x{magic:x}"));
    }
    let image_size = read_u32(file, optional + 56)? as usize;
    let headers_size = read_u32(file, optional + 60)? as usize;
    if image_size == 0 || headers_size > file.len() || headers_size > image_size {
        return Err("invalid PE image size".to_string());
    }
    let mut image = vec![0u8; image_size];
    image[..headers_size].copy_from_slice(&file[..headers_size]);
    for i in 0..sections {
        let header = optional + optional_size + i * 40;
        let virtual_size = read_u32(file, header + 8)? as usize;
        let virtual_address = read_u32(file, header + 12)? as usize;
        let raw_size = read_u32(file, header + 16)? as usize;
        let raw_offset = read_u32(file, header + 20)? as usize;
        let copy = if virtual_size == 0 || raw_size < virtual_size {
            raw_size
        } else {
            virtual_size
        };
        if copy == 0 {
            continue;
        }
        if raw_offset + copy > file.len() || virtual_address + copy > image.len() {
            return Err(format!("section {i} outside PE image"));
        }
        image[virtual_address..virtual_address + copy]
            .copy_from_slice(&file[raw_offset..raw_offset + copy]);
    }
    Ok(image)
}

fn data_directory(image: &[u8], index: usize) -> Result<(usize, usize), String> {
    let nt = read_u32(image, 0x3C)? as usize;
    let optional = nt + 24;
    let magic = read_u16(image, optional)?;
    if magic != 0x20B {
        return Err(format!("expected PE32+ (0x20B), got 0x{magic:x}"));
    }
    let num_rvas = read_u32(image, optional + 108)? as usize;
    if index >= num_rvas {
        return Ok((0, 0));
    }
    let dir_off = optional + 112 + index * 8;
    let rva = read_u32(image, dir_off)? as usize;
    let size = read_u32(image, dir_off + 4)? as usize;
    Ok((rva, size))
}

pub fn rip_target(image: &[u8], displacement_rva: usize) -> Result<usize, String> {
    let rel = read_u32(image, displacement_rva)? as i32 as i64;
    let target = (displacement_rva as i64) + 4 + rel;
    if target < 0 {
        return Err(format!("negative RIP target at 0x{displacement_rva:x}"));
    }
    Ok(target as usize)
}

/// Exact port of `renovice::de_vm_authority::find_import_slot_rva`:
/// returns the unique IAT slot RVA bound by name to `module!function`, or 0 when absent/ambiguous.
pub fn find_import_slot_rva(image: &[u8], module: &str, function: &str) -> u32 {
    const DESCRIPTOR_SIZE: usize = 20;
    const THUNK_SIZE: usize = 8;
    const ORDINAL_FLAG: u64 = 0x8000_0000_0000_0000;
    const MAX_DESCRIPTORS: usize = 4096;
    const MAX_THUNKS: usize = 65536;

    let Ok((import_rva, _)) = data_directory(image, 1) else {
        return 0;
    };
    if import_rva == 0 {
        return 0;
    }

    let mut matched_slot: u32 = 0;
    for d in 0..MAX_DESCRIPTORS {
        let desc = import_rva + d * DESCRIPTOR_SIZE;
        let Ok(orig_first_thunk) = read_u32(image, desc) else {
            return 0;
        };
        let Ok(name_rva) = read_u32(image, desc + 12) else {
            return 0;
        };
        let Ok(first_thunk) = read_u32(image, desc + 16) else {
            return 0;
        };
        if orig_first_thunk == 0 && name_rva == 0 && first_thunk == 0 {
            break;
        }
        if name_rva == 0 || first_thunk == 0 {
            continue;
        }
        let Some(dll_name) = read_cstr(image, name_rva as usize) else {
            continue;
        };
        if !dll_name.eq_ignore_ascii_case(module) {
            continue;
        }
        let lookup_rva = if orig_first_thunk != 0 {
            orig_first_thunk
        } else {
            first_thunk
        };
        for t in 0..MAX_THUNKS {
            let Ok(entry) = read_u64(image, lookup_rva as usize + t * THUNK_SIZE) else {
                return 0;
            };
            if entry == 0 {
                break;
            }
            if (entry & ORDINAL_FLAG) != 0 {
                continue;
            }
            let hint_name_rva = entry as usize;
            let Some(sym) = read_cstr(image, hint_name_rva + 2) else {
                continue;
            };
            if sym == function {
                let slot = first_thunk.wrapping_add((t * THUNK_SIZE) as u32);
                if matched_slot != 0 && matched_slot != slot {
                    return 0; // ambiguous
                }
                matched_slot = slot;
            }
        }
    }
    matched_slot
}

/// Return sorted unique named imports from `module` (case-insensitive) in a mapped PE32+ image.
pub fn list_named_imports(image: &[u8], module: &str) -> Result<Vec<String>, String> {
    const DESCRIPTOR_SIZE: usize = 20;
    const THUNK_SIZE: usize = 8;
    const ORDINAL_FLAG: u64 = 0x8000_0000_0000_0000;

    let (import_rva, _) = data_directory(image, 1)?;
    if import_rva == 0 {
        return Ok(Vec::new());
    }
    let mut names = BTreeSet::new();
    for d in 0..4096usize {
        let desc = import_rva + d * DESCRIPTOR_SIZE;
        let orig_first_thunk = read_u32(image, desc)?;
        let name_rva = read_u32(image, desc + 12)?;
        let first_thunk = read_u32(image, desc + 16)?;
        if orig_first_thunk == 0 && name_rva == 0 && first_thunk == 0 {
            break;
        }
        if name_rva == 0 {
            continue;
        }
        let Some(dll_name) = read_cstr(image, name_rva as usize) else {
            continue;
        };
        if !dll_name.eq_ignore_ascii_case(module) {
            continue;
        }
        let lookup_rva = if orig_first_thunk != 0 {
            orig_first_thunk
        } else {
            first_thunk
        };
        if lookup_rva == 0 {
            continue;
        }
        for t in 0..65536usize {
            let entry = read_u64(image, lookup_rva as usize + t * THUNK_SIZE)?;
            if entry == 0 {
                break;
            }
            if (entry & ORDINAL_FLAG) != 0 {
                continue;
            }
            if let Some(sym) = read_cstr(image, entry as usize + 2) {
                names.insert(sym);
            }
        }
    }
    Ok(names.into_iter().collect())
}

/// Return sorted unique named exports from a mapped PE32+ DLL image.
pub fn list_named_exports(image: &[u8]) -> Result<Vec<String>, String> {
    let (export_rva, _) = data_directory(image, 0)?;
    if export_rva == 0 {
        return Ok(Vec::new());
    }
    let num_names = read_u32(image, export_rva + 24)? as usize;
    let names_rva = read_u32(image, export_rva + 32)? as usize;
    let mut exports = BTreeSet::new();
    for i in 0..num_names {
        let name_rva = read_u32(image, names_rva + i * 4)? as usize;
        if let Some(sym) = read_cstr(image, name_rva) {
            exports.insert(sym);
        }
    }
    Ok(exports.into_iter().collect())
}

/// Extract `ProductVersion` from the PE `.rsrc` `RT_VERSION` (`VS_VERSION_INFO`) UTF-16LE block.
pub fn read_product_version(mapped_image: &[u8]) -> Result<String, String> {
    let (rsrc_rva, rsrc_size) = data_directory(mapped_image, 2)?;
    if rsrc_rva == 0 || rsrc_size == 0 {
        return Err("PE image has no resource directory (.rsrc)".to_string());
    }

    // Level 1: find RT_VERSION (ID = 16).
    let Some(type_entry) = find_rsrc_id_entry(mapped_image, rsrc_rva, rsrc_rva, 16)? else {
        return Err("PE .rsrc has no RT_VERSION (16) entry".to_string());
    };
    if (type_entry & 0x8000_0000) == 0 {
        return Err("malformed RT_VERSION directory".to_string());
    }
    let name_dir = rsrc_rva + (type_entry & 0x7FFF_FFFF) as usize;
    // Level 2: take first version resource entry.
    let lang_entry = first_rsrc_entry(mapped_image, name_dir)?;
    if (lang_entry & 0x8000_0000) == 0 {
        return Err("malformed RT_VERSION name directory".to_string());
    }
    let lang_dir = rsrc_rva + (lang_entry & 0x7FFF_FFFF) as usize;
    // Level 3: take first language data entry.
    let data_entry_off = first_rsrc_entry(mapped_image, lang_dir)?;
    if (data_entry_off & 0x8000_0000) != 0 {
        return Err("unexpected 4th level in RT_VERSION resource tree".to_string());
    }
    let data_entry = rsrc_rva + data_entry_off as usize;
    let ver_rva = read_u32(mapped_image, data_entry)? as usize;
    let ver_size = read_u32(mapped_image, data_entry + 4)? as usize;
    let ver_blob = mapped_image
        .get(ver_rva..ver_rva + ver_size)
        .ok_or_else(|| "RT_VERSION data entry out of bounds".to_string())?;

    // Search for UTF-16LE "ProductVersion\0" inside VS_VERSION_INFO StringTable.
    let needle: Vec<u8> = "ProductVersion\0"
        .encode_utf16()
        .flat_map(|u| u.to_le_bytes())
        .collect();
    for pos in 0..ver_blob.len().saturating_sub(needle.len()) {
        if &ver_blob[pos..pos + needle.len()] == needle.as_slice() {
            // VS_VERSION String value starts on the next 4-byte aligned boundary after the key.
            let mut val_off = pos + needle.len();
            while val_off % 4 != 0 {
                val_off += 1;
            }
            let mut units = Vec::new();
            while val_off + 2 <= ver_blob.len() {
                let ch = u16::from_le_bytes([ver_blob[val_off], ver_blob[val_off + 1]]);
                if ch == 0 {
                    break;
                }
                units.push(ch);
                val_off += 2;
            }
            let value = String::from_utf16_lossy(&units).trim().to_string();
            if !value.is_empty() {
                return Ok(value);
            }
        }
    }
    Err("ProductVersion string not found in RT_VERSION block".to_string())
}

fn find_rsrc_id_entry(
    image: &[u8],
    _rsrc_base: usize,
    dir_rva: usize,
    target_id: u32,
) -> Result<Option<u32>, String> {
    let named_count = read_u16(image, dir_rva + 12)? as usize;
    let id_count = read_u16(image, dir_rva + 14)? as usize;
    let entries_start = dir_rva + 16 + named_count * 8;
    for i in 0..id_count {
        let entry = entries_start + i * 8;
        let id = read_u32(image, entry)?;
        let offset = read_u32(image, entry + 4)?;
        if id == target_id {
            return Ok(Some(offset));
        }
    }
    Ok(None)
}

fn first_rsrc_entry(image: &[u8], dir_rva: usize) -> Result<u32, String> {
    let named_count = read_u16(image, dir_rva + 12)? as usize;
    let id_count = read_u16(image, dir_rva + 14)? as usize;
    if named_count + id_count == 0 {
        return Err("empty resource directory".to_string());
    }
    read_u32(image, dir_rva + 16 + 4)
}
