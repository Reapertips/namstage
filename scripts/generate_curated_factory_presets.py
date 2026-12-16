#!/usr/bin/env python3
"""Bake Alejandro's 39 favorited presets into src/assets/FactoryPresets.h."""

import json
import pathlib
import re

REPO = pathlib.Path(__file__).resolve().parent.parent
FACTORY_H = REPO / "src" / "assets" / "FactoryPresets.h"
BACKUP_ROOT = pathlib.Path("/Volumes/OTIS/Claude Outputs/Reapertips/RT Amp/preset_backups/pre-v12-2026-12-09")
USER_ROOT = pathlib.Path.home() / "Library/Audio/Presets/Reapertips/RT Amp"
SRC_ROOT = BACKUP_ROOT if (BACKUP_ROOT / "favorites.json").exists() else USER_ROOT

CAT_ORDER = {
    "kDist": (0, "Distortion", "high", "dist"),
    "kCrunch": (1, "Crunch", "amber", "crunch"),
    "kLead": (2, "Lead", "lead", "lead"),
    "kClean": (3, "Clean", "emerald", "clean"),
    "kSpecial": (4, "Special", "special", "special"),
}

PREFIXES = ("[DIST] ", "[CRUNCH] ", "[LEAD] ", "[CLEAN] ", "[SPECIAL] ", "[USER] ")


def strip_prefix(name: str) -> str:
    for p in PREFIXES:
        if name.startswith(p):
            return name[len(p):]
    return name


def cat_from_tag_or_folder(tag: str, folder: str) -> str:
    t = (tag or "").lower()
    f = (folder or "").lower()
    if t in ("high", "red", "dist") or f in ("distortion", "dist"):
        return "kDist"
    if t in ("amber", "orange", "crunch") or f == "crunch":
        return "kCrunch"
    if t in ("lead", "blue") or f == "lead":
        return "kLead"
    if t in ("special", "purple") or f == "special":
        return "kSpecial"
    return "kClean"


def slugify(text: str) -> str:
    s = re.sub(r"[^a-z0-9]+", "_", text.lower()).strip("_")
    return s


def c_str(val: str) -> str:
    escaped = val.replace("\\", "\\\\").replace('"', '\\"')
    return f'"{escaped}"'


def fmt_num(val: float) -> str:
    v = float(val)
    if abs(v - round(v)) < 1e-6:
        return f"{round(v):.1f}"
    return f"{v:.4f}".rstrip("0").rstrip(".")


def main():
    orig_text = FACTORY_H.read_text()

    # Keep top header through kReverbPresets
    split_marker = "inline constexpr std::array<MasterPreset,"
    header_part, rest = orig_text.split(split_marker, 1)

    # Extract existing factory blocks from kMasterPresets
    array_end = rest.find("\n}};\n")
    old_master_body = rest[:array_end]
    tail_part = rest[array_end + len("\n}};\n"):]

    # Parse raw struct blocks for the 8 kept factory presets
    kept_factory_keys = {
        "14_clean_glassy_deluxe",
        "18_special_octave_fuzz_synth",
        "20_special_hendrix_vibe_fuzz",
        "21_special_funk_autowah_groove",
        "24_special_shoegaze_wall",
        "25_special_lofi_tape_vibrato",
        "27_special_12_string_shimmer",
        "28_special_stutter_chopper_riff",
    }

    block_matches = re.findall(r'(\{\s*"([^"]+)",\s*"([^"]+)",.*?\n    \})', old_master_body, re.S)
    factory_blocks = {}
    for raw_block, key, name in block_matches:
        if key in kept_factory_keys:
            clean_name = strip_prefix(name)
            patched_block = raw_block.replace(f'"{name}"', f'"{clean_name}"', 1)
            cat_m = re.search(r"AssetCategory::(\w+)", raw_block)
            cat = cat_m.group(1) if cat_m else "kSpecial"
            factory_blocks[key] = (cat, clean_name, key, patched_block, None)

    assert len(factory_blocks) == 8, f"Expected 8 factory presets, got {len(factory_blocks)}"

    favs = json.loads((SRC_ROOT / "favorites.json").read_text()).get("favorites", [])
    curated = []

    for fid in favs:
        if fid.startswith("factory:"):
            k = fid[len("factory:"):]
            if k in factory_blocks:
                curated.append(factory_blocks[k])
            continue
        if fid.startswith("user:"):
            rel = fid[len("user:"):] + ".rtamp"
            p = SRC_ROOT / rel
            d = json.loads(p.read_text())
            pm = d.get("preset_meta", {})
            raw_name = pm.get("name") or d.get("active_preset_name") or p.stem
            name = strip_prefix(raw_name.strip())
            tag = pm.get("tag") or d.get("active_preset_tag") or ""
            folder = pm.get("folder") or p.parent.name
            cat = cat_from_tag_or_folder(tag, folder)
            _, canon_folder, canon_tag, key_prefix = CAT_ORDER[cat]
            load_key = f"{key_prefix}_{slugify(name)}"

            pr = d.get("params", {})
            canonical_aliases = {
                "clean_05": "clean_03",
                "ir_16_cab_volum_g65_vintage": "ir_35_rt_mixready_crunch_brit_g65_greenback",
            }
            amp_id = canonical_aliases.get(d.get("amp_model_id") or "dist_02", d.get("amp_model_id") or "dist_02")
            cab_a_id = canonical_aliases.get(
                d.get("cab_a_ir_id") or "ir_34_rt_mixready_metal_massive_wall",
                d.get("cab_a_ir_id") or "ir_34_rt_mixready_metal_massive_wall",
            )
            cab_b_id = canonical_aliases.get(
                d.get("cab_b_ir_id") or "ir_33_rt_mixready_metal_djent_cut",
                d.get("cab_b_ir_id") or "ir_33_rt_mixready_metal_djent_cut",
            )
            drive_pid = d.get("drive_preset_id") or "classic_808"
            cab_pid = d.get("cab_preset_id") or "v30_punch"
            delay_pid = d.get("delay_preset_id") or "slap_tight"
            reverb_pid = d.get("reverb_preset_id") or "tight_room"

            eq_bands = [pr.get(f"eq_band_{b}", 0.0) for b in range(6)]
            eq_bands_str = ", ".join(fmt_num(x) for x in eq_bands)

            block = f"""    {{
        {c_str(load_key)},
        {c_str(name)},
        {c_str(f"Curated {canon_folder} preset ({name}).")},
        AssetCategory::{cat},
        {str(pr.get('gate_enable', 0.0) >= 0.5).lower()}, {fmt_num(pr.get('gate_threshold_db', -58.0))}, {fmt_num(pr.get('gate_release_ms', 45.0))}, {fmt_num(pr.get('gate_range_db', -80.0))}, {int(round(pr.get('gate_response', 1.0)))}, {fmt_num(pr.get('out_gain_db', 0.0))},
        {str(pr.get('drive_enable', 0.0) >= 0.5).lower()}, {c_str(drive_pid)}, {fmt_num(pr.get('drive_amount', 0.0))}, {fmt_num(pr.get('drive_tone', 60.0))}, {int(round(pr.get('drive_attack', 2.0)))}, {fmt_num(pr.get('drive_level_db', 0.0))}, {fmt_num(pr.get('drive_bright_db', 0.0))}, {int(round(pr.get('drive_mode', 0.0)))},
        {str(pr.get('amp_enable', 1.0) >= 0.5).lower()}, {c_str(amp_id)}, {fmt_num(pr.get('amp_gain', 50.0))}, {fmt_num(pr.get('amp_bass', 5.0))}, {fmt_num(pr.get('amp_mid', 5.0))}, {fmt_num(pr.get('amp_treble', 5.0))}, {fmt_num(pr.get('amp_tight', 0.0))}, {fmt_num(pr.get('amp_presence', 5.0))},
        {str(pr.get('cab_enable', 1.0) >= 0.5).lower()}, {c_str(cab_pid)}, {c_str(cab_a_id)}, {c_str(cab_b_id)}, {fmt_num(pr.get('cab_blend', 35.0))}, {fmt_num(pr.get('cab_low_cut_hz', 80.0))}, {fmt_num(pr.get('cab_hi_cut_hz', 9500.0))}, {str(pr.get('cab_phase_b', 0.0) >= 0.5).lower()},
        {str(pr.get('delay_enable', 0.0) >= 0.5).lower()}, {c_str(delay_pid)}, {fmt_num(pr.get('delay_mix', 20.0))}, {fmt_num(pr.get('delay_time_ms', 350.0))}, {fmt_num(pr.get('delay_feedback', 25.0))}, {int(round(pr.get('delay_sync', 4.0)))}, {str(pr.get('delay_ping_pong', 0.0) >= 0.5).lower()},
        {str(pr.get('reverb_enable', 0.0) >= 0.5).lower()}, {c_str(reverb_pid)}, {fmt_num(pr.get('reverb_mix', 16.0))}, {fmt_num(pr.get('reverb_size', 40.0))}, {fmt_num(pr.get('reverb_decay_s', 1.4))}, {fmt_num(pr.get('reverb_pre_delay_ms', 18.0))}, {fmt_num(pr.get('reverb_damp', 48.0))},
        {str(pr.get('comp_enable', 0.0) >= 0.5).lower()}, {int(round(pr.get('comp_model', 1.0)))}, {fmt_num(pr.get('comp_amount', 42.0))}, {fmt_num(pr.get('comp_mix', 65.0))}, {fmt_num(pr.get('comp_level_db', 0.0))}, {int(round(pr.get('comp_attack', 1.0)))},
        {int(round(pr.get('delay_mode', 0.0)))}, {int(round(pr.get('reverb_mode', 0.0)))},
        {str(pr.get('eq_enable', 0.0) >= 0.5).lower()}, {str(pr.get('eq_post_fx', 1.0) >= 0.5).lower()}, {{{eq_bands_str}}},
        {fmt_num(pr.get('delay_mod', 18.0))}, {fmt_num(pr.get('delay_low_cut_hz', 160.0))}, {fmt_num(pr.get('delay_hi_cut_hz', 6000.0))}, {fmt_num(pr.get('reverb_low_cut_hz', 160.0))}, {fmt_num(pr.get('reverb_hi_cut_hz', 7500.0))},
        {fmt_num(pr.get('cab_room', 14.0))}, {fmt_num(pr.get('eq_chug_mode', 0.0))},
    }}"""

            # Normalize embedded JSON metadata for factory loading
            norm_d = dict(d)
            norm_d["amp_model_id"] = amp_id
            norm_d["cab_a_ir_id"] = cab_a_id
            norm_d["cab_b_ir_id"] = cab_b_id
            norm_d["active_preset_id"] = f"factory:{load_key}"
            norm_d["active_preset_name"] = name
            norm_d["active_preset_folder"] = canon_folder
            norm_d["active_preset_tag"] = canon_tag
            norm_d["preset_dirty"] = False
            norm_d["preset_meta"] = {
                "name": name,
                "folder": canon_folder,
                "tag": canon_tag,
            }
            embedded_json = json.dumps(norm_d, separators=(",", ":"), ensure_ascii=False)
            assert ")RTAMP" not in embedded_json
            curated.append((cat, name, load_key, block, embedded_json))

    assert len(curated) == 39, f"Expected 39 curated presets, got {len(curated)}"

    # Sort by category order, putting "5153 Natural Amp Wall" first in Distortion (boot default), then alphabetical
    def sort_key(item):
        cat, name, load_key, _, _ = item
        cat_rank = CAT_ORDER[cat][0]
        boot_first = 0 if load_key == "dist_5153_natural_amp_wall" else 1
        return (cat_rank, boot_first, name.lower())

    curated.sort(key=sort_key)

    # Ensure unique load_keys
    seen_keys = set()
    for _, _, lk, _, _ in curated:
        assert lk not in seen_keys, f"Duplicate load_key: {lk}"
        seen_keys.add(lk)

    master_entries = "\n".join(b + "," for _, _, _, b, _ in curated)
    embedded_entries = "\n".join(
        f'    R"RTAMP({ej})RTAMP",' if ej is not None else "    nullptr,"
        for _, _, _, _, ej in curated
    )

    # Update build_special_preset_chain to match by load_key instead of hardcoded 16..27 indices
    tail_part = tail_part.replace(
        "  if (preset_idx < 16 || preset_idx >= kMasterPresets.size()) {\n    return false;\n  }\n  const auto& p = kMasterPresets[preset_idx];",
        "  if (preset_idx >= kMasterPresets.size() || kMasterPresetEmbeddedJson[preset_idx] != nullptr) {\n    return false;\n  }\n  const auto& p = kMasterPresets[preset_idx];",
    )

    # Add simple helper for matching load_key in tail_part
    key_map = [
        ("if (preset_idx == 16) {", 'if (detail::icase_eq(p.load_key, "17_special_shimmer_tape_cloud")) {'),
        ("} else if (preset_idx == 17) {", '} else if (detail::icase_eq(p.load_key, "18_special_octave_fuzz_synth")) {'),
        ("} else if (preset_idx == 18) {", '} else if (detail::icase_eq(p.load_key, "19_special_reverse_swell_drone")) {'),
        ("} else if (preset_idx == 19) {", '} else if (detail::icase_eq(p.load_key, "20_special_hendrix_vibe_fuzz")) {'),
        ("} else if (preset_idx == 20) {", '} else if (detail::icase_eq(p.load_key, "21_special_funk_autowah_groove")) {'),
        ("} else if (preset_idx == 21) {", '} else if (detail::icase_eq(p.load_key, "22_special_jet_flanger_riff")) {'),
        ("} else if (preset_idx == 22) {", '} else if (detail::icase_eq(p.load_key, "23_special_gilmour_soaring_lead")) {'),
        ("} else if (preset_idx == 23) {", '} else if (detail::icase_eq(p.load_key, "24_special_shoegaze_wall")) {'),
        ("} else if (preset_idx == 24) {", '} else if (detail::icase_eq(p.load_key, "25_special_lofi_tape_vibrato")) {'),
        ("} else if (preset_idx == 25) {", '} else if (detail::icase_eq(p.load_key, "26_special_surf_drip_spring")) {'),
        ("} else if (preset_idx == 26) {", '} else if (detail::icase_eq(p.load_key, "27_special_12_string_shimmer")) {'),
        ("  } else {\n    // 28: Stutter Chopper Riff", '  } else if (detail::icase_eq(p.load_key, "28_special_stutter_chopper_riff")) {\n    // 28: Stutter Chopper Riff'),
    ]
    for old_k, new_k in key_map:
        assert old_k in tail_part, f"Missing marker: {old_k}"
        tail_part = tail_part.replace(old_k, new_k, 1)

    # Close fallback else in build_special_preset_chain cleanly
    tail_part = tail_part.replace(
        "    make_rvb();\n  }\n\n  out.count = n;",
        "    make_rvb();\n  } else {\n    return false;\n  }\n\n  out.count = n;",
        1,
    )

    # Ensure `namespace detail { icase_eq }` sits before `build_special_preset_chain`
    detail_block = (
        "namespace detail {\n"
        "inline bool icase_eq(const char* a, const char* b) noexcept {\n"
        "  if (!a || !b) {\n"
        "    return false;\n"
        "  }\n"
        "  while (*a && *b) {\n"
        "    if (std::tolower(static_cast<unsigned char>(*a)) !=\n"
        "        std::tolower(static_cast<unsigned char>(*b))) {\n"
        "      return false;\n"
        "    }\n"
        "    ++a;\n"
        "    ++b;\n"
        "  }\n"
        "  return *a == '\\0' && *b == '\\0';\n"
        "}\n"
        "}  // namespace detail"
    )
    if detail_block in tail_part:
        tail_part = tail_part.replace("\n" + detail_block + "\n", "\n", 1)
        tail_part = tail_part.replace(
            "\ninline bool build_special_preset_chain(",
            "\n" + detail_block + "\n\ninline bool build_special_preset_chain(",
            1,
        )

    new_text = (
        header_part
        + "inline constexpr std::array<MasterPreset, 39> kMasterPresets = {{\n"
        + master_entries
        + "\n}};\n\n"
        + "inline constexpr std::array<const char*, 39> kMasterPresetEmbeddedJson = {{\n"
        + embedded_entries
        + "\n}};\n"
        + tail_part
    )

    FACTORY_H.write_text(new_text)
    print("Wrote", FACTORY_H, "with 39 curated factory presets:")
    for i, (cat, name, lk, _, ej) in enumerate(curated):
        print(f"  [{i:2d}] {cat:9s} | {lk:36s} | {name} ({'JSON' if ej else 'CHAIN'})")


if __name__ == "__main__":
    main()
