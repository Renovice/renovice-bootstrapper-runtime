use std::fs;
use std::path::Path;

/// Signatures and layout constants parsed directly from the C++ `renovice/*.hpp` headers
/// so the offline verifier always proves the exact runtime signatures with zero duplication.
#[derive(Debug, Clone)]
pub struct HeaderSignatures {
    pub app_frame_current_u43: String,

    pub sig_module_loader: String,
    pub sig_name_key_builder: String,
    pub sig_getfield: String,
    pub sig_getfield_u45: String,
    pub sig_setfield: String,
    pub sig_checkstack: String,
    pub sig_game_allocator: String,
    pub sig_protected_call: String,
    pub sig_protected_call_u45: String,
    pub sig_vm_execute: String,
    pub sig_vm_execute_u45: String,

    pub sig_gc_barrierback_u43: String,
    pub sig_lua_pushvalue_u43: String,
    pub sig_lua_pushvalue_u45: String,

    pub sig_lock_thunk: String,
    pub lock_thunk_slot_displacement: usize,
    pub lock_thunk_scan_capacity: usize,
    pub lock_import_module: String,
    pub sig_lock_enter_import: String,
    pub sig_lock_leave_import: String,
    pub sig_locked_dispatcher: String,
    pub locked_dispatcher_enter_displacement: usize,
    pub sig_locked_dispatcher_epilogue: String,
    pub locked_dispatcher_epilogue_window: usize,
    pub locked_dispatcher_leave_displacement: usize,

    pub sig_oodle_decompress: String,
    pub sig_swf_parser_u44: String,

    pub sig_riven_gfx_dispatch: String,
    pub sig_riven_set_string_variable: String,
    pub sig_riven_movie_argument: String,
    pub sig_riven_movie_argument_u45: String,
    pub sig_riven_string_argument: String,
    pub sig_riven_type_argument_u44: String,
}

impl HeaderSignatures {
    pub fn load_from_repo(repo_root: &Path) -> Result<Self, String> {
        let app_frame = read_header(repo_root, "renovice/application_frame_profile.hpp")?;
        let injection = read_header(repo_root, "renovice/injection_core.hpp")?;
        let vm_stack = read_header(repo_root, "renovice/vm_stack_write.hpp")?;
        let dva = read_header(repo_root, "renovice/de_vm_authority_core.hpp")?;
        let swf = read_header(repo_root, "renovice/swf_core.hpp")?;
        let riven = read_header(repo_root, "renovice/riven_core.hpp")?;

        Ok(Self {
            app_frame_current_u43: extract_str(&app_frame, "current_u43_pattern")?,

            sig_module_loader: extract_str(&injection, "signature_module_loader")?,
            sig_name_key_builder: extract_str(&injection, "signature_name_key_builder")?,
            sig_getfield: extract_str(&injection, "signature_getfield")?,
            sig_getfield_u45: extract_str(&injection, "signature_getfield_u45")?,
            sig_setfield: extract_str(&injection, "signature_setfield")?,
            sig_checkstack: extract_str(&injection, "signature_checkstack")?,
            sig_game_allocator: extract_str(&injection, "signature_game_allocator")?,
            sig_protected_call: extract_str(&injection, "signature_protected_call")?,
            sig_protected_call_u45: extract_str(&injection, "signature_protected_call_u45")?,
            sig_vm_execute: extract_str(&injection, "signature_vm_execute")?,
            sig_vm_execute_u45: extract_str(&injection, "signature_vm_execute_u45")?,

            sig_gc_barrierback_u43: extract_str(&vm_stack, "signature_gc_barrierback_u43")?,
            sig_lua_pushvalue_u43: extract_str(&vm_stack, "signature_lua_pushvalue_u43")?,
            sig_lua_pushvalue_u45: extract_str(&vm_stack, "signature_lua_pushvalue_u45")?,

            sig_lock_thunk: extract_str(&dva, "signature_lock_thunk")?,
            lock_thunk_slot_displacement: extract_usize(&dva, "lock_thunk_slot_displacement")?,
            lock_thunk_scan_capacity: extract_usize(&dva, "lock_thunk_scan_capacity")?,
            lock_import_module: extract_str(&dva, "lock_import_module")?,
            sig_lock_enter_import: extract_str(&dva, "signature_lock_enter_import")?,
            sig_lock_leave_import: extract_str(&dva, "signature_lock_leave_import")?,
            sig_locked_dispatcher: extract_str(&dva, "signature_locked_dispatcher")?,
            locked_dispatcher_enter_displacement: extract_usize(
                &dva,
                "locked_dispatcher_enter_displacement",
            )?,
            sig_locked_dispatcher_epilogue: extract_str(
                &dva,
                "signature_locked_dispatcher_epilogue",
            )?,
            locked_dispatcher_epilogue_window: extract_usize(
                &dva,
                "locked_dispatcher_epilogue_window",
            )?,
            locked_dispatcher_leave_displacement: extract_usize(
                &dva,
                "locked_dispatcher_leave_displacement",
            )?,

            sig_oodle_decompress: extract_str(&swf, "signature_oodle_decompress")?,
            sig_swf_parser_u44: extract_str(&swf, "signature_parser_u44")?,

            sig_riven_gfx_dispatch: extract_str(&riven, "signature_gfx_dispatch")?,
            sig_riven_set_string_variable: extract_str(&riven, "signature_set_string_variable")?,
            sig_riven_movie_argument: extract_str(&riven, "signature_movie_argument")?,
            sig_riven_movie_argument_u45: extract_str(&riven, "signature_movie_argument_u45")?,
            sig_riven_string_argument: extract_str(&riven, "signature_string_argument")?,
            sig_riven_type_argument_u44: extract_str(&riven, "signature_type_argument_u44")?,
        })
    }
}

fn read_header(repo_root: &Path, rel: &str) -> Result<String, String> {
    let path = repo_root.join(rel);
    let raw = fs::read_to_string(&path)
        .map_err(|e| format!("failed to read {}: {e}", path.display()))?;
    Ok(strip_cpp_comments(&raw))
}

fn strip_cpp_comments(src: &str) -> String {
    let bytes = src.as_bytes();
    let mut out = String::with_capacity(src.len());
    let mut i = 0;
    let mut in_string = false;
    while i < bytes.len() {
        if in_string {
            let b = bytes[i];
            out.push(b as char);
            if b == b'\\' && i + 1 < bytes.len() {
                out.push(bytes[i + 1] as char);
                i += 2;
                continue;
            }
            if b == b'"' {
                in_string = false;
            }
            i += 1;
            continue;
        }
        if bytes[i] == b'"' {
            in_string = true;
            out.push('"');
            i += 1;
            continue;
        }
        if i + 1 < bytes.len() && bytes[i] == b'/' && bytes[i + 1] == b'/' {
            while i < bytes.len() && bytes[i] != b'\n' {
                i += 1;
            }
            continue;
        }
        if i + 1 < bytes.len() && bytes[i] == b'/' && bytes[i + 1] == b'*' {
            i += 2;
            while i + 1 < bytes.len() && !(bytes[i] == b'*' && bytes[i + 1] == b'/') {
                i += 1;
            }
            i = (i + 2).min(bytes.len());
            continue;
        }
        out.push(bytes[i] as char);
        i += 1;
    }
    out
}

fn find_rhs<'a>(src: &'a str, ident: &str) -> Result<&'a str, String> {
    let mut search_from = 0usize;
    while let Some(rel) = src[search_from..].find(ident) {
        let start = search_from + rel;
        let before_ok = start == 0 || !is_ident_char(src.as_bytes()[start - 1]);
        let after = start + ident.len();
        let after_ok = after >= src.len() || !is_ident_char(src.as_bytes()[after]);
        if before_ok && after_ok {
            let tail = src[after..].trim_start();
            let after_brackets = tail.strip_prefix("[]").unwrap_or(tail).trim_start();
            if let Some(rhs) = after_brackets.strip_prefix('=') {
                if !rhs.starts_with('=') {
                    let semi = rhs
                        .find(';')
                        .ok_or_else(|| format!("missing ';' for constant `{ident}`"))?;
                    return Ok(rhs[..semi].trim());
                }
            }
        }
        search_from = after;
    }
    Err(format!("header constant `{ident}` not found"))
}

fn is_ident_char(b: u8) -> bool {
    b.is_ascii_alphanumeric() || b == b'_'
}

/// Extract a (possibly multi-line concatenated) C++ string literal constant.
pub fn extract_str(src: &str, ident: &str) -> Result<String, String> {
    let rhs = find_rhs(src, ident)?;
    let bytes = rhs.as_bytes();
    let mut out = String::new();
    let mut i = 0;
    let mut found_any = false;
    while i < bytes.len() {
        while i < bytes.len() && bytes[i].is_ascii_whitespace() {
            i += 1;
        }
        if i >= bytes.len() {
            break;
        }
        if bytes[i] != b'"' {
            return Err(format!("unexpected token in string constant `{ident}`: {rhs}"));
        }
        found_any = true;
        i += 1;
        while i < bytes.len() && bytes[i] != b'"' {
            if bytes[i] == b'\\' && i + 1 < bytes.len() {
                i += 1;
                match bytes[i] {
                    b'n' => out.push('\n'),
                    b't' => out.push('\t'),
                    b'r' => out.push('\r'),
                    b'\\' => out.push('\\'),
                    b'"' => out.push('"'),
                    other => out.push(other as char),
                }
            } else {
                out.push(bytes[i] as char);
            }
            i += 1;
        }
        if i >= bytes.len() || bytes[i] != b'"' {
            return Err(format!("unterminated string literal in `{ident}`"));
        }
        i += 1;
    }
    if !found_any {
        return Err(format!("empty string constant `{ident}`"));
    }
    Ok(out)
}

pub fn extract_usize(src: &str, ident: &str) -> Result<usize, String> {
    let rhs = find_rhs(src, ident)?.trim_end_matches(['u', 'U', 'l', 'L']);
    if let Some(hex) = rhs.strip_prefix("0x").or_else(|| rhs.strip_prefix("0X")) {
        usize::from_str_radix(hex, 16)
            .map_err(|e| format!("invalid hex usize `{ident}` = `{rhs}`: {e}"))
    } else {
        rhs.parse::<usize>()
            .map_err(|e| format!("invalid decimal usize `{ident}` = `{rhs}`: {e}"))
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_multiline_cpp_strings_and_hex_usize() {
        let sample = r#"
// inline constexpr char sig_a[] = "00";
inline constexpr char sig_a[] =
    "48 89 5C "
    "24 18";
inline constexpr const char* sig_b = "AA ? BB";
inline constexpr std::size_t win = 0x200;
inline constexpr std::size_t disp = 40;
"#;
        let stripped = strip_cpp_comments(sample);
        assert_eq!(extract_str(&stripped, "sig_a").unwrap(), "48 89 5C 24 18");
        assert_eq!(extract_str(&stripped, "sig_b").unwrap(), "AA ? BB");
        assert_eq!(extract_usize(&stripped, "win").unwrap(), 0x200);
        assert_eq!(extract_usize(&stripped, "disp").unwrap(), 40);
    }
}
