#!/usr/bin/env python3
"""Organize NamStage favorited presets into top-level categories, clean names, and soften distortion gates.

Usage:
  python3 scripts/organize_favorite_presets.py --dry-run   # preview changes
  python3 scripts/organize_favorite_presets.py             # apply changes (creates a backup first)
"""

import argparse
import datetime
import json
import os
import re
import shutil
import sys
from pathlib import Path

FACTORY_FOLDERS = {
    "Distortion": "high",
    "Crunch": "amber",
    "Lead": "lead",
    "Clean": "emerald",
    "Special": "special",
}

TAG_TO_FOLDER = {
    "high": "Distortion",
    "dist": "Distortion",
    "distortion": "Distortion",
    "metal": "Distortion",
    "red": "Distortion",
    "amber": "Crunch",
    "crunch": "Crunch",
    "rock": "Crunch",
    "lead": "Lead",
    "solo": "Lead",
    "blue": "Lead",
    "emerald": "Clean",
    "clean": "Clean",
    "green": "Clean",
    "special": "Special",
    "purple": "Special",
    "fx": "Special",
    "ambient": "Special",
    "synth": "Special",
}


def sanitize_filename(raw: str) -> str:
    trimmed = raw.strip()
    out = []
    for ch in trimmed:
        if ch in '/\\:*?"<>|' or ord(ch) < 0x20:
            out.append("_")
        else:
            out.append(ch)
    s = "".join(out).rstrip(". ")
    return s or "Untitled"


def clean_preset_name(name: str) -> str:
    s = name.strip()
    prev = None
    while s != prev:
        prev = s
        s = re.sub(r"^MM\s*[-–—]\s*", "", s, flags=re.IGNORECASE).strip()
        s = re.sub(r"^\d{1,3}\s*[-_.]?\s+", "", s).strip()
    return s or name.strip()


def resolve_target_folder(data: dict, fallback_name: str) -> str:
    meta = data.get("preset_meta") if isinstance(data.get("preset_meta"), dict) else {}
    tag = (meta.get("tag") or data.get("active_preset_tag") or "").strip().lower()
    if tag in TAG_TO_FOLDER:
        return TAG_TO_FOLDER[tag]
    low = fallback_name.lower()
    if any(k in low for k in ("clean", "jazz", "funk", "boutique", "jc-120")):
        return "Clean"
    if any(k in low for k in ("lead", "solo", "shred")):
        return "Lead"
    if any(k in low for k in ("crunch", "blues", "classic rock", "klon", "edge")):
        return "Crunch"
    if any(k in low for k in ("synth", "pad", "ambient", "swell", "lo-fi", "vhs", "8-bit", "chiptune", "dub")):
        return "Special"
    return "Distortion"


def soften_distortion_gate(data: dict, threshold_floor_db: float = -78.0) -> list[str]:
    changes = []
    params = data.get("params")
    if isinstance(params, dict) and "gate_threshold_db" in params:
        val = params["gate_threshold_db"]
        if isinstance(val, (int, float)) and val > threshold_floor_db:
            params["gate_threshold_db"] = threshold_floor_db
            changes.append(f"gate {val:g} -> {threshold_floor_db:g} dB")
    scenes = data.get("scenes")
    if isinstance(scenes, list):
        for idx, sc in enumerate(scenes):
            if isinstance(sc, dict) and isinstance(sc.get("params"), dict):
                sp = sc["params"]
                if "gate_threshold_db" in sp and isinstance(sp["gate_threshold_db"], (int, float)):
                    val = sp["gate_threshold_db"]
                    if val > threshold_floor_db:
                        sp["gate_threshold_db"] = threshold_floor_db
                        changes.append(f"scene {idx + 1} gate {val:g} -> {threshold_floor_db:g} dB")
    return changes


def unique_dest_path(target_dir: Path, clean_stem: str, current_path: Path) -> tuple[Path, str]:
    candidate = target_dir / f"{clean_stem}.rtamp"
    if candidate == current_path or not candidate.exists():
        return candidate, clean_stem
    n = 2
    while True:
        stem_n = f"{clean_stem} ({n})"
        cand_n = target_dir / f"{stem_n}.rtamp"
        if cand_n == current_path or not cand_n.exists():
            return cand_n, stem_n
        n += 1


def main() -> int:
    parser = argparse.ArgumentParser(description="Organize NamStage favorited presets.")
    parser.add_argument(
        "--root",
        default=os.path.expanduser("~/Library/Audio/Presets/Reapertips/NamStage"),
        help="Path to NamStage presets root directory",
    )
    parser.add_argument(
        "--dist-gate",
        type=float,
        default=-78.0,
        help="Max (softest) gate threshold in dB for distortion presets (default: -78.0)",
    )
    parser.add_argument("--dry-run", action="store_true", help="Preview changes without modifying files")
    args = parser.parse_args()

    root = Path(args.root).expanduser()
    if not root.exists():
        print(f"ERROR: Presets folder not found: {root}", file=sys.stderr)
        return 1

    fav_path = root / "favorites.json"
    favorites: set[str] = set()
    if fav_path.exists():
        try:
            fj = json.loads(fav_path.read_text(encoding="utf-8"))
            if isinstance(fj, dict) and isinstance(fj.get("favorites"), list):
                favorites = {x for x in fj["favorites"] if isinstance(x, str)}
        except Exception as exc:
            print(f"WARNING: Could not parse {fav_path}: {exc}", file=sys.stderr)

    if not args.dry_run:
        stamp = datetime.datetime.now().strftime("%Y%m%d_%H%M%S")
        backup_dir = root / f".backup_before_organize_{stamp}"
        backup_dir.mkdir(parents=True, exist_ok=True)
        if fav_path.exists():
            shutil.copy2(fav_path, backup_dir / "favorites.json")
        print(f"Backup of favorites.json saved to: {backup_dir}")

    moved_count = 0
    renamed_count = 0
    gate_fixed_count = 0
    new_favorites = set(favorites)

    # 1. Move favorited presets from custom folders into top-level categories
    for fid in sorted(favorites):
        if not fid.startswith("user:"):
            continue
        rel = fid[len("user:") :]
        if "/" not in rel:
            continue
        folder, stem = rel.split("/", 1)
        if folder in FACTORY_FOLDERS:
            continue

        src_path = root / folder / f"{stem}.rtamp"
        if not src_path.exists():
            print(f"  [SKIP missing] {fid}")
            continue

        data = json.loads(src_path.read_text(encoding="utf-8"))
        meta = data.get("preset_meta") if isinstance(data.get("preset_meta"), dict) else {}
        orig_name = (meta.get("name") or data.get("active_preset_name") or stem).strip()
        target_folder = resolve_target_folder(data, orig_name)
        target_tag = FACTORY_FOLDERS[target_folder]
        cleaned_name = clean_preset_name(orig_name)
        cleaned_stem = sanitize_filename(cleaned_name)

        target_dir = root / target_folder
        dest_path, final_stem = unique_dest_path(target_dir, cleaned_stem, src_path)
        new_id = f"user:{target_folder}/{final_stem}"

        gate_notes = []
        if target_folder == "Distortion":
            gate_notes = soften_distortion_gate(data, args.dist_gate)
            if gate_notes:
                gate_fixed_count += 1

        meta["name"] = cleaned_name
        meta["folder"] = target_folder
        meta["tag"] = target_tag
        data["preset_meta"] = meta
        if "active_preset_name" in data:
            data["active_preset_name"] = cleaned_name
        if "active_preset_folder" in data:
            data["active_preset_folder"] = target_folder
        if "active_preset_tag" in data:
            data["active_preset_tag"] = target_tag

        extra = f" ({', '.join(gate_notes)})" if gate_notes else ""
        print(f"  [MOVE] {folder}/{stem} -> {target_folder}/{final_stem}{extra}")

        if not args.dry_run:
            target_dir.mkdir(parents=True, exist_ok=True)
            dest_path.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")
            if dest_path != src_path:
                src_path.unlink()

        new_favorites.discard(fid)
        new_favorites.add(new_id)
        moved_count += 1

    # 2. Clean names (strip numbers / MM -) and soften distortion gates across top-level categories
    for folder, tag in FACTORY_FOLDERS.items():
        folder_dir = root / folder
        if not folder_dir.exists():
            continue
        for rtamp in sorted(folder_dir.glob("*.rtamp")):
            data = json.loads(rtamp.read_text(encoding="utf-8"))
            meta = data.get("preset_meta") if isinstance(data.get("preset_meta"), dict) else {}
            orig_stem = rtamp.stem
            orig_name = (meta.get("name") or data.get("active_preset_name") or orig_stem).strip()
            cleaned_name = clean_preset_name(orig_name)
            cleaned_stem = sanitize_filename(cleaned_name)

            changed = False
            notes = []

            if cleaned_name != orig_name or cleaned_stem != orig_stem:
                meta["name"] = cleaned_name
                meta["folder"] = folder
                meta["tag"] = tag
                data["preset_meta"] = meta
                if "active_preset_name" in data:
                    data["active_preset_name"] = cleaned_name
                changed = True
                notes.append(f"rename {orig_stem!r} -> {cleaned_stem!r}")

            if folder == "Distortion":
                gnotes = soften_distortion_gate(data, args.dist_gate)
                if gnotes:
                    changed = True
                    gate_fixed_count += 1
                    notes.extend(gnotes)

            if not changed:
                continue

            dest_path, final_stem = unique_dest_path(folder_dir, cleaned_stem, rtamp)
            print(f"  [UPDATE] {folder}/{orig_stem}: {', '.join(notes)}")
            if not args.dry_run:
                dest_path.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")
                if dest_path != rtamp:
                    rtamp.unlink()
                    old_id = f"user:{folder}/{orig_stem}"
                    new_id = f"user:{folder}/{final_stem}"
                    if old_id in new_favorites:
                        new_favorites.discard(old_id)
                        new_favorites.add(new_id)
            if cleaned_name != orig_name or cleaned_stem != orig_stem:
                renamed_count += 1

    if not args.dry_run and new_favorites != favorites:
        fav_payload = {"version": 1, "favorites": sorted(new_favorites)}
        fav_path.write_text(json.dumps(fav_payload, indent=2) + "\n", encoding="utf-8")

    mode = "DRY RUN" if args.dry_run else "DONE"
    print(f"\n[{mode}] Moved favorites: {moved_count} | Cleaned names: {renamed_count} | Distortion gates softened: {gate_fixed_count}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
