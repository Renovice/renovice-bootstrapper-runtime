//! All 12 native dependency checks for renovice-native-update.

use crate::engine_damage;
use crate::engine_params;
use crate::image::{pattern_tokens, Image};
use crate::reloc::Relocator;
use crate::source::{
    census_rows, cpp_int, cpp_string, gv2n, name_hash, EngineDamageReg, EngineParamsReg,
    SignatureRow, SourceFacts,
};
use regex::Regex;
use serde_json::{json, Map, Value};
use std::collections::{BTreeSet, HashMap};

const FILE_FEATURES: [(&str, &str); 13] = [
    ("renovice/de_vm_authority", "DE Lua API: VM capture, Scripts menu, Inject/addons, F9 reload"),
    ("renovice/injection_core", "DE Lua injection: module loader, addons, replacements"),
    ("renovice/injected_interrupt_budget", "luaCalls before-hooks (Missions values, mission addons)"),
    ("renovice/vm_memory_evidence", "VM memory diagnostics"),
    ("renovice/vm_stack_write", "Addon hooks: argument/result write-back (luaCalls, nativeCalls)"),
    ("renovice/riven_core", "Riven lock UI"),
    ("renovice/swf_core", "SWF replacements"),
    ("renovice/engine_damage", "ENGINE_DAMAGE observer (battle log, Mallet Overguard numbers)"),
    ("renovice/replacements", "Replacement lane (module undump)"),
    ("renovice/application_frame_profile", "OpenWF frame tick (hotkeys F9/F10, safe runtime tick)"),
    ("renovice/", "RENOVICE runtime"),
    ("main.cpp", "OpenWF bootstrapper core"),
    ("OpenWF/vv/sig/", "OpenWF bootstrapper core (versioned signature)"),
];

const NAME_HASH_FUNCTION: &str = "B8 ? ? ? ? 48 85 D2 74 ? 66 0F 1F 44 00 00 44 0F B6 01 48 8D 49 01 44 33 C0 41 69 C0 93 01 00 01 48 83 EA 01 75 ? F7 D0 C1 C0 11 C3";
const UNDUMP: &str = "40 53 55 56 57 41 55 41 56 41 57 48 81 EC F0 01 00 00 48 8B 05 ? ? ? ? 48 33";
const UNDUMP_U45: &str = "40 53 55 56 57 41 54 41 55 41 56 48 81 EC 20 02 00 00 48 8B 05 ? ? ? ? 48 33 C4";
const PROFILE_DIR: &str = "40 55 53 56 48 8D AC 24 ? ? ? ? 48 81 EC ? ? ? ? 48 8B 05 ? ? ? ? 48 33 C4 48 89 85 ? ? ? ? 48 8D 99 ? ? ? ? 48 8B F1";
const PROFILE_DIR_PIN: u32 = 0x2B8;
const PROFILE_DIR_PIN_U45: u32 = 0x2B0;

fn feature_for(path: &str) -> &'static str {
    for (prefix, feat) in FILE_FEATURES {
        if path.starts_with(prefix) {
            return feat;
        }
    }
    "RENOVICE runtime"
}

fn native_feature(name: &str) -> &'static str {
    match name {
        "RunScript" => "RunScript observer: ability-card rows (Mallet, Ice Wave cards)",
        "PushFloatArg" => "nativeCalls float transform (Mallet threat level)",
        "SetDamageCallback" => "afterDamage hooks (Mallet Overguard)",
        "SetSourceObject" => "afterDamage hooks (damage source)",
        "GetAbilityUpgradeLevelInfo" => "ability-card compatibility path",
        "Initialize" => "target-addon Initialize export binding",
        _ => "RENOVICE native binding",
    }
}

fn hex_opt(v: Option<usize>) -> Value {
    match v {
        Some(n) => Value::String(format!("0x{:x}", n)),
        None => Value::Null,
    }
}

pub struct CheckOutput {
    pub items: Vec<Value>,
    pub tables: Map<String, Value>,
    pub facts: Map<String, Value>,
    pub build_label: String,
    pub game_version: Option<String>,
    pub family: u64,
    pub seed: Option<u32>,
    pub ed_auto: Option<EngineDamageReg>,
    pub ep_auto: Option<(EngineParamsReg, String)>,
}

pub struct Checker<'a> {
    src: &'a mut SourceFacts,
    ref_img: &'a Image,
    new_img: &'a Image,
    extra_refs: &'a [Image],
    extra_sigs: &'a [SignatureRow],
    rel: Relocator<'a>,
    items: Vec<Value>,
    sig_new: HashMap<String, Option<usize>>,
    sig_pattern: HashMap<String, String>,
    tables: Map<String, Value>,
    facts: Map<String, Value>,
    build_label: String,
    game_version: Option<String>,
    game_version_n: u32,
    family: u64,
    seed: Option<u32>,
    ed_auto: Option<EngineDamageReg>,
    ep_auto: Option<(EngineParamsReg, String)>,
}

impl<'a> Checker<'a> {
    pub fn new(
        src: &'a mut SourceFacts,
        ref_img: &'a Image,
        new_img: &'a Image,
        extra_refs: &'a [Image],
        extra_sigs: &'a [SignatureRow],
    ) -> Self {
        Self {
            src,
            ref_img,
            new_img,
            extra_refs,
            extra_sigs,
            rel: Relocator::new(ref_img, new_img),
            items: Vec::new(),
            sig_new: HashMap::new(),
            sig_pattern: HashMap::new(),
            tables: Map::new(),
            facts: Map::new(),
            build_label: String::new(),
            game_version: None,
            game_version_n: 0,
            family: 44,
            seed: None,
            ed_auto: None,
            ep_auto: None,
        }
    }

    pub fn run(mut self) -> Result<CheckOutput, String> {
        self.check_identity();
        self.check_signatures()?;
        self.check_de_vm_authority()?;
        self.check_lua_calls()?;
        self.check_openwf_frame()?;
        self.check_seed();
        self.check_native_names()?;
        self.check_engine_damage()?;
        self.check_engine_params();
        self.check_undump();
        self.check_wts();
        self.check_profile_dir();
        Ok(CheckOutput {
            items: self.items,
            tables: self.tables,
            facts: self.facts,
            build_label: self.build_label,
            game_version: self.game_version,
            family: self.family,
            seed: self.seed,
            ed_auto: self.ed_auto,
            ep_auto: self.ep_auto,
        })
    }

    fn check_identity(&mut self) {
        let label = self.new_img.product_version().unwrap_or_default();
        let (gv, gvn) = self.src.game_version_of(&label);
        let toonew = self
            .src
            .tunables
            .get("toonew")
            .and_then(|v| v.get("$gv"))
            .and_then(|v| v.as_str())
            .unwrap_or("0")
            .to_string();
        let family = if gvn >= 450000 { 45 } else if gvn >= 440000 { 44 } else { 43 };
        self.build_label = label.clone();
        self.game_version = gv.clone();
        self.game_version_n = gvn;
        self.family = family;
        self.facts.insert("game_version".into(), json!(gv));
        self.facts.insert("toonew".into(), json!(toonew));

        let re_lbl = Regex::new(r"^\d{4}\.\d{2}\.\d{2}\.\d{2}\.\d{2}$").unwrap();
        let ok = re_lbl.is_match(&label) && gv.is_some();
        let below = gvn < gv2n(&toonew);
        let family_ok = (440000..460000).contains(&gvn);
        let good = ok && below && family_ok;
        self.items.push(json!({
            "id": "build.identity",
            "kind": "build",
            "feature": "OpenWF bootstrapper start",
            "scope": "process",
            "status": if good { "unchanged" } else { "review" },
            "edit": "none",
            "strategy": "",
            "ref_rva": null,
            "new_rva": null,
            "new": label,
            "evidence": [format!(
                "ProductVersion {:?} -> game_versions.json {:?}; toonew {}; exe sha256 {}",
                label, gv, toonew, self.new_img.sha256
            )],
            "reason": if good { "" } else {
                "build label/game version outside the U44 family this tool maintains (a new major version needs game_versions.json, seeds and the toonew cutoff reviewed by hand)"
            }
        }));
    }

    fn check_signatures(&mut self) -> Result<(), String> {
        let mut rows = census_rows(&self.src.repo, if self.game_version_n > 0 { self.game_version_n } else { 440000 })?;
        rows.extend_from_slice(self.extra_sigs);
        self.facts.insert("census_rows".into(), json!(rows.len()));
        for row in rows {
            let feature = feature_for(&row.file);
            let scope = if row.file.starts_with("main.cpp") || row.file.starts_with("OpenWF/vv/sig/") {
                "process"
            } else {
                "feature"
            };
            let src_obj = json!({"file": row.file, "line": row.line, "context": row.context});
            let ref_hits = self.ref_img.scan(&row.pattern, Some(1024), 0, None);
            let new_hits = self.new_img.scan(&row.pattern, Some(1024), 0, None);
            if row.commented || ref_hits.is_empty() {
                let ev = format!(
                    "{}{} match(es) on the reference build, {} on the new{}",
                    if row.commented { "commented out; " } else { "" },
                    ref_hits.len(),
                    new_hits.len(),
                    if !new_hits.is_empty() && ref_hits.is_empty() {
                        " (a legacy row now matches: not used on this family)"
                    } else {
                        ""
                    }
                );
                self.items.push(json!({
                    "id": row.id, "kind": "signature", "feature": feature, "scope": scope,
                    "status": "inactive", "edit": "none", "strategy": "", "ref_rva": null, "new_rva": null,
                    "source": src_obj, "pattern": row.pattern, "ref_count": ref_hits.len(), "new_count": new_hits.len(),
                    "evidence": [ev], "reason": ""
                }));
                continue;
            }
            if ref_hits.len() > 1 {
                let tokens = pattern_tokens(&row.pattern);
                let is_rip_mov_lea = tokens.len() >= 7
                    && matches!(tokens[0], Some(0x48 | 0x4C))
                    && matches!(tokens[1], Some(0x8B | 0x8D))
                    && matches!(tokens[2], Some(m) if (m & 0xC7) == 0x05)
                    && tokens[3..7].iter().all(|t| t.is_none());
                if is_rip_mov_lea && !new_hits.is_empty() {
                    let ref_tgts: BTreeSet<usize> = ref_hits.iter().map(|&r| self.ref_img.rel32_target(r + 3)).collect();
                    let new_tgts: BTreeSet<usize> = new_hits.iter().map(|&h| self.new_img.rel32_target(h + 3)).collect();
                    if ref_tgts.len() == 1 && new_tgts.len() == 1 {
                        let rt = *ref_tgts.iter().next().unwrap();
                        let nt = *new_tgts.iter().next().unwrap();
                        let st = if rt == nt { "unchanged" } else { "auto" };
                        self.items.push(json!({
                            "id": row.id, "kind": "signature", "feature": feature, "scope": scope,
                            "status": st, "edit": "none", "strategy": "rip-target", "ref_rva": rt, "new_rva": nt,
                            "source": src_obj, "pattern": row.pattern, "ref_count": ref_hits.len(), "new_count": new_hits.len(),
                            "evidence": [format!(
                                "multi-match row ({} ref -> {} new): all matches resolve to a single unique RIP target 0x{:x} -> 0x{:x}",
                                ref_hits.len(), new_hits.len(), rt, nt
                            )],
                            "reason": ""
                        }));
                        continue;
                    }
                }
                let st = if new_hits.len() == ref_hits.len() { "unchanged" } else { "review" };
                self.items.push(json!({
                    "id": row.id, "kind": "signature", "feature": feature, "scope": scope,
                    "status": st, "edit": "none", "strategy": "count", "ref_rva": null, "new_rva": null,
                    "source": src_obj, "pattern": row.pattern, "ref_count": ref_hits.len(), "new_count": new_hits.len(),
                    "evidence": [format!("multi-match row: {} on the reference, {} on the new", ref_hits.len(), new_hits.len())],
                    "reason": if st == "unchanged" { "" } else { "multi-match count changed; the first-match / iteration use needs a manual check" }
                }));
                continue;
            }
            let r = ref_hits[0];
            let tokens = pattern_tokens(&row.pattern);
            if new_hits.len() == 1 {
                let h = new_hits[0];
                let diffs = self.rel.strict(r, h, tokens.len(), None, false);
                self.sig_new.insert(row.id.clone(), Some(h));
                self.sig_pattern.insert(row.id.clone(), row.pattern.clone());
                let mut ev = vec![format!("pattern unique on the new image at 0x{:x}", h)];
                if !diffs.is_empty() {
                    ev.push(format!(
                        "identity notes: {}",
                        diffs.iter().take(3).cloned().collect::<Vec<_>>().join("; ")
                    ));
                }
                self.items.push(json!({
                    "id": row.id, "kind": "signature", "feature": feature, "scope": scope,
                    "status": if h == r { "unchanged" } else { "auto" },
                    "edit": "none", "strategy": "exact", "ref_rva": hex_opt(Some(r)), "new_rva": hex_opt(Some(h)),
                    "source": src_obj, "pattern": row.pattern, "ref_count": 1, "new_count": 1,
                    "evidence": ev, "reason": ""
                }));
                continue;
            }
            let got = self.rel.locate(r, &tokens, None, true);
            let Some(new_rva) = got.rva else {
                self.sig_new.insert(row.id.clone(), None);
                let mut ev = got.evidence;
                for c in got.candidates.iter().take(3) {
                    ev.push(format!("candidate 0x{:x}", c));
                }
                ev.extend(got.diffs);
                self.items.push(json!({
                    "id": row.id, "kind": "signature", "feature": feature, "scope": scope,
                    "status": "review", "edit": "none", "strategy": got.strategy,
                    "ref_rva": hex_opt(Some(r)), "new_rva": null,
                    "source": src_obj, "pattern": row.pattern, "ref_count": 1, "new_count": new_hits.len(),
                    "evidence": ev,
                    "reason": format!(
                        "not re-found uniquely ({}); the runtime refuses this signature{}",
                        got.status,
                        if scope == "process" { " and the build stays off the allowlist" } else { "" }
                    )
                }));
                continue;
            };
            let mut refs: Vec<(&Image, usize)> = vec![(self.ref_img, r)];
            for ex in self.extra_refs {
                let eh = ex.scan(&row.pattern, Some(2), 0, None);
                if eh.len() == 1 {
                    refs.push((ex, eh[0]));
                }
            }
            let (relaxed, notes) = self.rel.relaxed_pattern(&tokens, new_rva, got.length, &refs);
            let Some(new_pat) = relaxed else {
                self.sig_new.insert(row.id.clone(), None);
                let mut ev = got.evidence;
                ev.extend(notes);
                self.items.push(json!({
                    "id": row.id, "kind": "signature", "feature": feature, "scope": scope,
                    "status": "review", "edit": "none", "strategy": got.strategy,
                    "ref_rva": hex_opt(Some(r)), "new_rva": hex_opt(Some(new_rva)),
                    "source": src_obj, "pattern": row.pattern, "ref_count": 1, "new_count": new_hits.len(),
                    "evidence": ev,
                    "reason": "re-found, but no relaxed pattern is unique on every checked image"
                }));
                continue;
            };
            self.sig_new.insert(row.id.clone(), Some(new_rva));
            self.sig_pattern.insert(row.id.clone(), new_pat.clone());
            let mut ev = got.evidence;
            ev.extend(notes);
            let checked: Vec<String> = refs
                .iter()
                .map(|(img, _)| {
                    format!(
                        "{} {}",
                        img.product_version().unwrap_or_default(),
                        &img.sha256[..12]
                    )
                })
                .collect();
            self.items.push(json!({
                "id": row.id, "kind": "signature", "feature": feature, "scope": scope,
                "status": "auto", "edit": "signature", "strategy": got.strategy,
                "ref_rva": hex_opt(Some(r)), "new_rva": hex_opt(Some(new_rva)),
                "source": src_obj, "pattern": row.pattern, "new_pattern": new_pat,
                "ref_count": 1, "new_count": new_hits.len(), "evidence": ev, "reason": "",
                "apply": {
                    "file": row.file,
                    "span": row.span.map(|(a, b)| json!([a, b])).unwrap_or(Value::Null),
                    "json_key": row.json_key,
                    "old_pattern": row.pattern,
                    "new_pattern": new_pat
                },
                "checked_images": checked
            }));
        }
        Ok(())
    }

    fn find_sig(&self, file_prefix: &str, const_text: &str) -> (Option<String>, Option<usize>) {
        let pat = const_text
            .split_whitespace()
            .collect::<Vec<_>>()
            .join(" ")
            .to_uppercase();
        for it in &self.items {
            if it["kind"].as_str() == Some("signature")
                && it["source"]["file"]
                    .as_str()
                    .is_some_and(|f| f.starts_with(file_prefix))
                && it["pattern"].as_str() == Some(pat.as_str())
            {
                let id = it["id"].as_str().unwrap().to_string();
                let rva = self.sig_new.get(&id).copied().flatten();
                return (Some(id), rva);
            }
        }
        (None, None)
    }

    fn check_de_vm_authority(&mut self) -> Result<(), String> {
        let core = self.src.text("renovice/de_vm_authority_core.hpp")?;
        let thunk_sig = cpp_string(&core, "signature_lock_thunk")?;
        let slot_disp = cpp_int(&core, "lock_thunk_slot_displacement")?;
        let capacity = cpp_int(&core, "lock_thunk_scan_capacity")?;
        let module = cpp_string(&core, "lock_import_module")?;
        let imp_enter = cpp_string(&core, "signature_lock_enter_import")?;
        let imp_leave = cpp_string(&core, "signature_lock_leave_import")?;
        let enter_disp = cpp_int(&core, "locked_dispatcher_enter_displacement")?;
        let epi_sig = cpp_string(&core, "signature_locked_dispatcher_epilogue")?;
        let window = cpp_int(&core, "locked_dispatcher_epilogue_window")?;
        let leave_disp = cpp_int(&core, "locked_dispatcher_leave_displacement")?;
        let feature = "DE Lua API: VM capture, Scripts menu, Inject/addons, target addons, F9 reload (whole DE Lua lane)";

        let resolve = |img: &Image| -> [(Option<usize>, usize, usize, usize); 2] {
            let thunks = img.scan(&thunk_sig, Some(capacity), 0, None);
            let mut out = [(None, 0, 0, 0), (None, 0, 0, 0)];
            for (idx, imp) in [&imp_enter, &imp_leave].iter().enumerate() {
                let slot = img.import_slot(&module, imp);
                let hits: Vec<usize> = thunks
                    .iter()
                    .copied()
                    .filter(|&t| slot != 0 && img.rel32_target(t + slot_disp) == slot)
                    .collect();
                let rva = if hits.len() == 1 && thunks.len() < capacity {
                    Some(hits[0])
                } else {
                    None
                };
                out[idx] = (rva, hits.len(), thunks.len(), slot);
            }
            out
        };
        let ref_r = resolve(self.ref_img);
        let new_r = resolve(self.new_img);
        for (idx, label) in ["lock-enter", "lock-leave"].iter().enumerate() {
            let rr = ref_r[idx];
            let nr = new_r[idx];
            let ok = nr.0.is_some();
            let st = if !ok {
                "review"
            } else if nr.0 == rr.0 {
                "unchanged"
            } else {
                "auto"
            };
            let imp = if idx == 0 { &imp_enter } else { &imp_leave };
            let moved = if st == "auto" {
                format!(
                    "; moved 0x{:x} -> 0x{:x} (resolved at run time by import identity; no source change)",
                    rr.0.unwrap_or(0),
                    nr.0.unwrap_or(0)
                )
            } else {
                String::new()
            };
            self.items.push(json!({
                "id": format!("de_vm_authority.{}", label), "kind": "identity",
                "feature": feature, "scope": "feature", "status": st, "edit": "none",
                "strategy": "import identity", "ref_rva": hex_opt(rr.0), "new_rva": hex_opt(nr.0),
                "evidence": [format!("thunks={} matches={} import={}!{} slot=0x{:x}{}", nr.2, nr.1, module, imp, nr.3, moved)],
                "reason": if ok { "" } else { "lock thunk not unique by import identity" }
            }));
        }
        let disp_sig = cpp_string(&core, "signature_locked_dispatcher")?;
        let (_, disp) = self.find_sig("renovice/de_vm_authority_core", &disp_sig);
        let mut ok = disp.is_some();
        let mut detail = Vec::new();
        if let Some(d) = disp {
            let enter = self.new_img.rel32_target(d + enter_disp);
            let epis = self.new_img.scan(&epi_sig, None, d, Some(d + window));
            let leave = if epis.len() == 1 {
                self.new_img.rel32_target(epis[0] + leave_disp)
            } else {
                0
            };
            ok = epis.len() == 1 && Some(enter) == new_r[0].0 && Some(leave) == new_r[1].0;
            detail.push(format!(
                "dispatcher 0x{:x}: +{} calls 0x{:x}, epilogue tail-jumps to 0x{:x} (lock-enter 0x{:x}, lock-leave 0x{:x})",
                d, enter_disp, enter, leave, new_r[0].0.unwrap_or(0), new_r[1].0.unwrap_or(0)
            ));
        }
        self.items.push(json!({
            "id": "de_vm_authority.cross-check", "kind": "identity", "feature": feature,
            "scope": "feature", "status": if ok { "unchanged" } else { "review" },
            "edit": "none", "strategy": "dispatcher cross-check", "ref_rva": null, "new_rva": hex_opt(disp),
            "evidence": detail,
            "reason": if ok { "" } else { "locked dispatcher does not call the resolved lock thunks" }
        }));
        Ok(())
    }

    fn check_lua_calls(&mut self) -> Result<(), String> {
        let text = self.src.text("renovice/injected_interrupt_budget.hpp")?;
        let inc = if self.family >= 45 {
            cpp_string(&text, "signature_interrupt_increment_u45")
                .or_else(|_| cpp_string(&text, "signature_interrupt_increment_u43"))?
        } else {
            cpp_string(&text, "signature_interrupt_increment_u43")?
        };
        let guard = cpp_string(&text, "signature_interrupt_guard_u43")?;
        let feature = "luaCalls before-hooks: Missions values, mission target addons (every luaCalls hook)";
        let (_, leaf) = self.find_sig("renovice/injected_interrupt_budget", &inc);
        let (gid, g) = self.find_sig("renovice/injected_interrupt_budget", &guard);
        let mut ok = leaf.is_some() && g.is_some();
        let mut ev = Vec::new();
        if let (Some(l), Some(gv), Some(id)) = (leaf, g, gid) {
            let gpat = &self.sig_pattern[&id];
            let e8_idx = gpat.split_whitespace().position(|t| t == "E8").unwrap_or(0);
            let target = self.new_img.rel32_target(gv + e8_idx + 1);
            ok = target == l;
            ev.push(format!("owner callback 0x{:x} calls 0x{:x}; interrupt leaf 0x{:x}", gv, target, l));
            let inc_off = self.new_img.u32(l + 2);
            let lim = self.new_img.u32(gv + 18);
            ev.push(format!("leaf: inc dword [rcx+0x{:x}]; limit cmp eax,0x{:x} in the owner callback", inc_off, lim));
        }
        self.items.push(json!({
            "id": "lua_calls.boundary", "kind": "identity", "feature": feature, "scope": "feature",
            "status": if ok { "unchanged" } else { "review" }, "edit": "none",
            "strategy": "owner callback calls the leaf", "ref_rva": null, "new_rva": hex_opt(leaf),
            "evidence": ev,
            "reason": if ok { "" } else { "owner callback does not call the interrupt leaf" }
        }));
        let inj = self.src.text("renovice/injection.cpp")?;
        let re_lbl = Regex::new(r"leaf-0x([0-9A-Fa-f]+) owner-callback=0x([0-9A-Fa-f]+)").unwrap();
        if let Some(cap) = re_lbl.captures(&inj) {
            self.items.push(json!({
                "id": "lua_calls.log-label", "kind": "label", "feature": feature, "scope": "cosmetic",
                "status": "unchanged", "edit": "none", "strategy": "", "ref_rva": null, "new_rva": null,
                "evidence": [format!(
                    "the `luaCalls before observer` log line prints the fixed text leaf 0x{} / owner-callback 0x{} (U43 values); resolution is by signature, so the text has no run-time effect",
                    &cap[1], &cap[2]
                )],
                "reason": ""
            }));
        }
        Ok(())
    }

    fn check_openwf_frame(&mut self) -> Result<(), String> {
        let prof = self.src.text("renovice/application_frame_profile.hpp")?;
        let legacy = cpp_string(&prof, "legacy_pattern")?;
        let current = cpp_string(&prof, "current_u43_pattern")?;
        let lc = self.new_img.scan(&legacy, Some(4), 0, None).len();
        let (_, cur) = self.find_sig("renovice/application_frame_profile", &current);
        let ok = lc == 0 && cur.is_some();
        self.items.push(json!({
            "id": "openwf_frame.profile", "kind": "identity",
            "feature": "OpenWF frame tick: hotkeys F9/F10, safe runtime tick, Pluto UI",
            "scope": "feature", "status": if ok { "unchanged" } else { "review" },
            "edit": "none", "strategy": "select_unique_profile", "ref_rva": null, "new_rva": hex_opt(cur),
            "evidence": [format!("legacy matches={}, current_u43 resolved={}", lc, cur.is_some())],
            "reason": if ok { "" } else { "frame profile is not uniquely current_u43" }
        }));
        Ok(())
    }

    fn check_seed(&mut self) {
        let derive_seed = |img: &Image| -> Option<u32> {
            let mut seeds = BTreeSet::new();
            for h in img.scan(NAME_HASH_FUNCTION, Some(4), 0, None) {
                seeds.insert(img.u32(h + 1));
            }
            if seeds.len() == 1 { seeds.into_iter().next() } else { None }
        };
        let ref_seed = derive_seed(self.ref_img);
        let new_seed = derive_seed(self.new_img);
        let table = self.src.seed_for(self.game_version_n);
        let ok = new_seed.is_some() && new_seed == table;
        self.seed = new_seed;
        self.items.push(json!({
            "id": "native.name_hash_seed", "kind": "seed",
            "feature": "DE name hashes: every native name, the Lua toolchain, recipes",
            "scope": "process", "status": if ok { "unchanged" } else { "review" },
            "edit": "none", "strategy": "", "ref_rva": null, "new_rva": null,
            "old": ref_seed.map(|s| format!("0x{:08x}", s)),
            "new": new_seed.map(|s| format!("0x{:08x}", s)),
            "evidence": [format!(
                "name-hash function seed {:?}; wf_fnv_2_initial.json for {:?}: {:?}",
                new_seed.map(|s| format!("0x{:x}", s)),
                self.game_version,
                table.map(|s| format!("0x{:x}", s))
            )],
            "reason": if ok { "" } else {
                "the name-hash seed changed: every DE name hash, the toolchain seed and OpenWF/vv/wf_fnv_2_initial.json need a reviewed update (a new major version)"
            }
        }));
    }

    fn check_native_names(&mut self) -> Result<(), String> {
        let inj = self.src.text("renovice/injection.cpp")?;
        let re_h = Regex::new(r#"wf_hash\("([A-Za-z0-9_]+)"\)"#).unwrap();
        let names: BTreeSet<String> = re_h.captures_iter(&inj).map(|c| c[1].to_string()).collect();
        let seed = self
            .seed
            .or_else(|| self.src.seed_for(self.game_version_n))
            .unwrap_or(0);
        for n in names {
            let b = name_hash(&n, seed).to_le_bytes();
            let pat = format!("{:02X} {:02X} {:02X} {:02X} 00 00 00 00", b[0], b[1], b[2], b[3]);
            let rc = self.ref_img.scan(&pat, Some(64), 0, None).len();
            let nc = self.new_img.scan(&pat, Some(64), 0, None).len();
            if rc == 0 {
                self.items.push(json!({
                    "id": format!("native.name.{}", n), "kind": "native-name",
                    "feature": native_feature(&n), "scope": "feature", "status": "inactive",
                    "edit": "none", "strategy": "", "ref_rva": null, "new_rva": null,
                    "evidence": ["not a static method-table name (0 rows on the reference)"], "reason": ""
                }));
                continue;
            }
            let st = if nc == 0 { "review" } else { "unchanged" };
            self.items.push(json!({
                "id": format!("native.name.{}", n), "kind": "native-name",
                "feature": native_feature(&n), "scope": "feature", "status": st,
                "edit": "none", "strategy": "", "ref_rva": null, "new_rva": null,
                "old": rc, "new": nc,
                "evidence": [format!(
                    "{} method-table row(s), reference {}{}",
                    nc, rc,
                    if nc == rc { "" } else { " (resolved by name hash at run time; count change noted)" }
                )],
                "reason": if st != "review" { "" } else { "binding name no longer in any method table" }
            }));
        }
        Ok(())
    }

    fn check_engine_damage(&mut self) -> Result<(), String> {
        let feature = "ENGINE_DAMAGE observer (battle log, Mallet Overguard/health/shield numbers)";
        let latest = self.src.engine_damage.last().cloned().ok_or("no engine_damage builds")?;
        let registered = self
            .src
            .engine_damage
            .iter()
            .find(|b| b.digests.iter().any(|d| d == &self.new_img.sha256))
            .cloned();
        let text = self.src.text("renovice/engine_damage.cpp")?;
        let re_pat = Regex::new(r#""([0-9A-F? ]+)""#).unwrap();
        let mut selected_hs: Option<[usize; 3]> = None;
        for marker in [
            "constexpr std::array<const char*, 3> patterns_u45{",
            "constexpr std::array<const char*, 3> patterns{",
        ] {
            if let Some(start) = text.find(marker) {
                if let Some(rel_end) = text[start..].find("};") {
                    let pats: Vec<String> = re_pat
                        .captures_iter(&text[start..start + rel_end])
                        .map(|c| c[1].to_string())
                        .collect();
                    let hs: Vec<Option<usize>> = pats
                        .iter()
                        .map(|p| self.find_sig("renovice/engine_damage", p).1)
                        .collect();
                    if hs.len() == 3 && hs.iter().all(|h| h.is_some()) {
                        selected_hs = Some([hs[0].unwrap(), hs[1].unwrap(), hs[2].unwrap()]);
                        break;
                    }
                }
            }
        }
        let Some(handlers) = selected_hs else {
            self.tables.insert("engine_damage".into(), json!({"status": "review"}));
            self.items.push(json!({
                "id": "table.engine_damage", "kind": "table", "feature": feature, "scope": "feature",
                "status": "review", "edit": "none", "strategy": "", "ref_rva": null, "new_rva": null,
                "evidence": [],
                "reason": "a handler signature is not unique on the new image; no registration (ENGINE_DAMAGE installs nothing)"
            }));
            return Ok(());
        };
        let (reg_opt, ev, fail) = engine_damage::derive(self.new_img, handlers, self.seed.unwrap_or(0x768E_5ED0));
        let Some(reg) = reg_opt else {
            self.tables.insert("engine_damage".into(), json!({"status": "review", "failures": fail}));
            let mut all_ev = ev;
            all_ev.extend(fail);
            self.items.push(json!({
                "id": "table.engine_damage", "kind": "table", "feature": feature, "scope": "feature",
                "status": "review", "edit": "none", "strategy": "", "ref_rva": null, "new_rva": null,
                "evidence": all_ev,
                "reason": "registration could not be derived uniquely; none is added (ENGINE_DAMAGE installs nothing on this build)"
            }));
            return Ok(());
        };
        let base_reg = registered.as_ref().unwrap_or(&latest);
        let changes = engine_damage::compare(base_reg, &reg);
        if let Some(existing) = registered {
            let st = if changes.is_empty() { "unchanged" } else { "review" };
            self.tables.insert("engine_damage".into(), json!({"status": st, "registered_as": existing.label}));
            let mut all_ev = ev;
            all_ev.extend(changes);
            self.items.push(json!({
                "id": "table.engine_damage", "kind": "table", "feature": feature, "scope": "feature",
                "status": st, "edit": "none", "strategy": "", "ref_rva": null, "new_rva": null,
                "evidence": all_ev,
                "reason": if st == "unchanged" { "" } else { "existing registration differs from the derived values" }
            }));
            return Ok(());
        }
        self.ed_auto = Some(reg);
        self.tables.insert("engine_damage".into(), json!({"status": "auto", "changes": changes}));
        let mut all_ev = ev;
        all_ev.push(format!(
            "vs {}: {}",
            latest.label,
            if changes.is_empty() { "identical values".to_string() } else { changes.join("; ") }
        ));
        self.items.push(json!({
            "id": "table.engine_damage", "kind": "table", "feature": feature, "scope": "feature",
            "status": "auto", "edit": "table", "strategy": "re-derived from code",
            "ref_rva": null, "new_rva": null, "evidence": all_ev, "reason": ""
        }));
        Ok(())
    }

    fn check_engine_params(&mut self) {
        let feature = "Missions: engine-parameter overrides (Railjack kill goals, Interception, Spy, Sabotage, Exterminate)";
        let registered = self
            .src
            .engine_params
            .iter()
            .find(|b| b.digests.iter().any(|d| d == &self.new_img.sha256))
            .cloned();
        let prev = self
            .src
            .engine_params
            .iter()
            .rev()
            .find(|b| b.digests.iter().any(|d| d == &self.ref_img.sha256))
            .cloned();
        let Some(prev) = prev else {
            self.tables.insert("engine_params".into(), json!({"status": "review"}));
            self.items.push(json!({
                "id": "table.engine_params", "kind": "table", "feature": feature, "scope": "feature",
                "status": "review", "edit": "none", "strategy": "", "ref_rva": null, "new_rva": null,
                "evidence": [],
                "reason": "the reference image has no ENGINE_PARAM registration to relocate from"
            }));
            return;
        };
        let (reg_opt, ev, fail, ranges) = engine_params::relocate(
            self.ref_img,
            self.new_img,
            &prev,
            &self.rel,
            self.seed,
            self.family,
        );
        for r in &ranges {
            let ok = matches!(r.status.as_str(), "exact" | "masked" | "masked+callee" | "table");
            let st = if !ok {
                "review"
            } else if r.new_rva == Some(r.rva) {
                "unchanged"
            } else {
                "auto"
            };
            let mut rev: Vec<String> = r.evidence.iter().rev().take(2).rev().cloned().collect();
            rev.extend(r.diffs.iter().take(4).cloned());
            self.items.push(json!({
                "id": format!("engine_params.range.0x{:x}", r.rva), "kind": "byte-range",
                "feature": feature, "scope": "feature", "status": st, "edit": "none",
                "strategy": r.status, "ref_rva": hex_opt(Some(r.rva)), "new_rva": hex_opt(r.new_rva),
                "evidence": rev, "reason": if st == "review" { &r.reason } else { "" }
            }));
        }
        let Some(reg) = reg_opt else {
            self.tables.insert("engine_params".into(), json!({"status": "review", "failures": fail}));
            let mut all_ev = ev;
            all_ev.extend(fail);
            self.items.push(json!({
                "id": "table.engine_params", "kind": "table", "feature": feature, "scope": "feature",
                "status": "review", "edit": "none", "strategy": "", "ref_rva": null, "new_rva": null,
                "evidence": all_ev,
                "reason": "registration not relocated; none is added (ENGINE_PARAM_OVERRIDE installs nothing; the addon entry lane keeps the values)"
            }));
            return;
        };
        if let Some(existing) = registered {
            let same = existing.push_value_rva == reg.push_value_rva
                && existing
                    .checks
                    .iter()
                    .map(|c| (c.rva, &c.hex))
                    .eq(reg.checks.iter().map(|c| (c.rva, &c.hex)));
            let st = if same { "unchanged" } else { "review" };
            self.tables.insert("engine_params".into(), json!({"status": st, "registered_as": existing.label}));
            self.items.push(json!({
                "id": "table.engine_params", "kind": "table", "feature": feature, "scope": "feature",
                "status": st, "edit": "none", "strategy": "", "ref_rva": null, "new_rva": null,
                "evidence": ev,
                "reason": if same { "" } else { "existing registration differs from the relocated ranges" }
            }));
            return;
        }
        let mut all_ev = ev;
        all_ev.push(format!(
            "push_value 0x{:x} -> 0x{:x}; 8 ranges re-read from the new image; layout carried over from {}",
            prev.push_value_rva, reg.push_value_rva, prev.label
        ));
        self.ep_auto = Some((reg, prev.label.clone()));
        self.tables.insert("engine_params".into(), json!({"status": "auto", "from": prev.label}));
        self.items.push(json!({
            "id": "table.engine_params", "kind": "table", "feature": feature, "scope": "feature",
            "status": "auto", "edit": "table", "strategy": "relocated by identity",
            "ref_rva": null, "new_rva": null, "evidence": all_ev, "reason": ""
        }));
    }

    fn check_undump(&mut self) {
        let pat = if self.family >= 45 { UNDUMP_U45 } else { UNDUMP };
        let raw = self.new_img.scan_file(pat);
        let mapped = self.new_img.scan(pat, Some(3), 0, None);
        let ok = raw.len() == 1 && mapped.len() == 1;
        if ok {
            self.facts.insert("undump".into(), json!({"raw": raw[0], "rva": mapped[0]}));
        } else {
            self.facts.insert("undump".into(), Value::Null);
        }
        self.items.push(json!({
            "id": "verifier.undump", "kind": "verifier-row",
            "feature": "Offline client certification (verify_client undump row)",
            "scope": "verifier", "status": if ok { "unchanged" } else { "review" },
            "edit": "none", "strategy": "", "ref_rva": null, "new_rva": hex_opt(mapped.first().copied()),
            "evidence": [format!(
                "file matches={} image matches={}{}",
                raw.len(), mapped.len(),
                if ok { format!(" raw=0x{:x} rva=0x{:x}", raw[0], mapped[0]) } else { String::new() }
            )],
            "reason": if ok { "" } else { "undump prologue not unique: no certified verifier row" }
        }));
    }

    fn check_wts(&mut self) {
        let wts_imports = |img: &Image| -> BTreeSet<String> {
            let mut out = BTreeSet::new();
            for (dll, entries) in img.imports() {
                if dll.eq_ignore_ascii_case("wtsapi32.dll") {
                    for (fn_name, _) in entries {
                        if let Some(n) = fn_name {
                            out.insert(n.clone());
                        }
                    }
                }
            }
            out
        };
        let new_i = wts_imports(self.new_img);
        let ref_i = wts_imports(self.ref_img);
        let missing: Vec<String> = new_i.difference(&ref_i).cloned().collect();
        let mut ev = vec![format!("{} WTSAPI32 imports; reference {}", new_i.len(), ref_i.len())];
        if !missing.is_empty() {
            ev.push(format!("new imports: {}", missing.join(", ")));
        }
        self.items.push(json!({
            "id": "process.wts_proxy", "kind": "imports",
            "feature": "Bootstrapper load (the game loads the WTSAPI32 proxy DLL)",
            "scope": "process", "status": if missing.is_empty() { "unchanged" } else { "review" },
            "edit": "none", "strategy": "", "ref_rva": null, "new_rva": null,
            "evidence": ev,
            "reason": if missing.is_empty() { "" } else { "the client imports WTSAPI32 functions the proxy may not export" }
        }));
    }

    fn check_profile_dir(&mut self) {
        let pin = if self.family >= 45 { PROFILE_DIR_PIN_U45 } else { PROFILE_DIR_PIN };
        let hits = self.new_img.scan(PROFILE_DIR, Some(3), 0, None);
        let value = if hits.len() == 1 { Some(self.new_img.u32(hits[0] + 0x27)) } else { None };
        let ok = value == Some(pin);
        self.items.push(json!({
            "id": "verifier.profile_dir_pin", "kind": "verifier-row",
            "feature": "Offline client certification (profile-dir pin)",
            "scope": "verifier", "status": if ok { "unchanged" } else { "review" },
            "edit": "none", "strategy": "", "ref_rva": null, "new_rva": null,
            "evidence": [format!(
                "matches={} displacement={:?} (verify_client pins 0x{:x}; the runtime reads it from code)",
                hits.len(),
                value.map(|v| format!("0x{:x}", v)),
                pin
            )],
            "reason": if ok { "" } else { "verify_client profile-dir pin differs (runtime unaffected)" }
        }));
    }
}
