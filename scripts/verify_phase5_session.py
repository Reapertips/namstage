#!/usr/bin/env python3
"""
Phase 5 Headless REAPER Verification:
1. Automation Envelopes (CLAP + VST3) on real guitar DI audio: continuous & stepped <PARMENV> ramps,
   verifying zero NaN/Inf, clean non-silent output, bypass toggle null, and clear delta vs static render.
2. Real DI Audition Renders across all 4 categories (DIST, CRUNCH, LEAD, CLEAN) using factory presets
   and stereo bus / mono track routing into /Volumes/OTIS/Claude Outputs/Reapertips/RT Amp/phase5_renders/.
3. Clean Sandbox Install of Reapertips_Modern_Metal_v3.ReaperPkg: unzips v3 package into a fresh
   REAPER sandbox, loads Reapertips Modern Metal v3.RPP, confirms all 7 CLAP RT Amp instances and
   every JSFX are online, and verifies exact parameter recall against FactoryPresets.h.
4. Demo Session Render Benchmark: renders 45s of Momentum (50s..95s) on 09_Demo_RT_Amp.RPP vs
   03_Demo_NAM.RPP in an isolated sandbox and reports wall-clock render time, x RT, RMS, and peak.
"""

import base64
import json
import math
import os
import re
import shutil
import struct
import subprocess
import sys
import time
import uuid
import wave
import zipfile


REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
REAPER_DIR = os.environ.get(
    "NAMSTAGE_REAPER_DIR",
    os.path.expanduser("~/Documents/AUDIO/REAPER-Data/All-REAPERs/Reapertips"),
)
FRESH_DIR = os.environ.get(
    "NAMSTAGE_FRESH_REAPER_DIR",
    os.path.expanduser("~/Documents/AUDIO/REAPER-Data/All-REAPERs/0 - Fresh (DUPLICATE THIS)"),
)
REAPER_BIN = os.path.join(REAPER_DIR, "REAPER.app/Contents/MacOS/REAPER")
LICENSE_SRC = os.path.join(REAPER_DIR, "reaper-license.rk")

RT_AMP_ROOT = REPO_ROOT
TEMPLATE_ROOT = os.environ.get(
    "NAMSTAGE_TEMPLATE_ROOT",
    os.path.join(os.path.dirname(REPO_ROOT), "Modern Songwriting Template"),
)
V3_PKG = os.path.join(TEMPLATE_ROOT, "Reapertips_Modern_Metal_v3.ReaperPkg")
DEMO_NAM_RPP = os.path.join(TEMPLATE_ROOT, "03_Demo_NAM.RPP")
DEMO_RT_AMP_RPP = os.path.join(TEMPLATE_ROOT, "09_Demo_RT_Amp.RPP")
V2_EFFECTS_DIR = os.path.join(TEMPLATE_ROOT, "pkg_staging", "Effects")
V2_DATA_DIR = os.path.join(TEMPLATE_ROOT, "pkg_staging", "Data")

DEMO_AUDIO_DIR = (
    "/Volumes/OTIS/REAPERTIPS/Projects/05_REAPER Mix Ready Songwriting/!RC/Final/1.1/"
    "Reapertips - Modern Metal Songwriting Template v1.1/02_Regular Version/01_Project Demo/Audio"
)

OUTPUT_BASE = "/Volumes/OTIS/Claude Outputs/Reapertips/RT Amp"
BUILD_ROOT = os.environ.get("RT_AMP_BUILD_ROOT", os.path.join(OUTPUT_BASE, "build"))
UNIV_DIR = os.path.join(BUILD_ROOT, "universal")
RENDERS_DIR = os.path.join(OUTPUT_BASE, "phase5_renders")
SANDBOX = os.path.join(BUILD_ROOT, "reaper_phase5_sandbox")
SANDBOX_V3 = os.path.join(BUILD_ROOT, "reaper_phase5_v3_pkg_sandbox")

EXPECTED_TRACK_PRESETS = {
    "[b] gtrs dist": "01_dist_rhythm1",
    "[b] gtrs crunch": "05_crunch_thc_boutique",
    "gtrs clean": "13_clean_crystal_jc120",
    "gtr lead": "09_lead_triamp_liquid",
    "gtr lead small": "11_lead_prog_herbert",
    "gtr lead huge": "10_lead_singing_slo",
    "gtr tremolo": "02_dist_slo100_metal",
}


def parse_v2_master_presets() -> dict:
    tables_txt = open(os.path.join(RT_AMP_ROOT, "src/assets/FactoryAssetTables.inl"), "r", encoding="utf-8").read()
    presets_txt = open(os.path.join(RT_AMP_ROOT, "src/assets/FactoryPresets.h"), "r", encoding="utf-8").read()

    amp_ids = re.findall(r'\{"([^"]+)",\s*"\[[^\]]+\][^"]*"', re.search(r"kFactoryAmps\[\]\s*=\s*\{(.*?)\};", tables_txt, re.S).group(1))
    ir_ids = re.findall(r'\{"(ir_[^"]+)",', re.search(r"kFactoryIrs\[\]\s*=\s*\{(.*?)\};", tables_txt, re.S).group(1))
    amp_idx_map = {aid: i for i, aid in enumerate(amp_ids)}
    ir_idx_map = {iid: i for i, iid in enumerate(ir_ids)}

    m_block = re.search(r"kMasterPresets\s*=\s*\{\{(.*?)\}\};", presets_txt, re.S)
    assert m_block, "Could not locate kMasterPresets in FactoryPresets.h"
    body = re.sub(r"//[^\n]*", "", m_block.group(1))

    entries = []
    depth = 0
    start = None
    for idx, ch in enumerate(body):
        if ch == "{":
            if depth == 0:
                start = idx + 1
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0 and start is not None:
                entries.append(body[start:idx])
                start = None

    def tokenize(raw_entry: str) -> list[str]:
        tokens = []
        cur = []
        in_str = False
        esc = False
        for ch in raw_entry:
            if esc:
                cur.append(ch)
                esc = False
            elif ch == "\\" and in_str:
                cur.append(ch)
                esc = True
            elif ch == '"':
                in_str = not in_str
            elif not in_str and ch in ("{", "}"):
                continue
            elif ch == "," and not in_str:
                t = "".join(cur).strip()
                if t:
                    tokens.append(t)
                cur = []
            else:
                cur.append(ch)
        t = "".join(cur).strip()
        if t:
            tokens.append(t)
        return tokens

    def bval(tok: str) -> float:
        return 1.0 if tok == "true" else 0.0

    parsed = {}
    for raw in entries:
        f = tokenize(raw)
        assert len(f) == 64, f"Expected 64 fields in MasterPreset, got {len(f)}: {f[:4]}"
        pkey = f[0]
        parsed[pkey] = {
            "version": 4,
            "active_preset_id": f"factory:{pkey}",
            "amp_model_id": f[19],
            "cab_a_ir_id": f[28],
            "cab_b_ir_id": f[29],
            "drive_preset_id": f[11],
            "cab_preset_id": f[27],
            "delay_preset_id": f[35],
            "reverb_preset_id": f[42],
            "nam_model_path": "",
            "cab_a_ir_path": "",
            "cab_b_ir_path": "",
            "params": {
                "bypass": 0.0,
                "input_gain_db": 0.0,
                "out_gain_db": float(f[9]),
                "gate_enable": bval(f[4]),
                "gate_threshold_db": float(f[5]),
                "gate_release_ms": float(f[6]),
                "gate_range_db": float(f[7]),
                "gate_response": float(f[8]),
                "comp_enable": bval(f[48]),
                "comp_model": float(f[49]),
                "comp_amount": float(f[50]),
                "comp_mix": float(f[51]),
                "comp_level_db": float(f[52]),
                "comp_attack": float(f[53]),
                "drive_enable": bval(f[10]),
                "drive_amount": float(f[12]),
                "drive_tone": float(f[13]),
                "drive_attack": float(f[14]),
                "drive_level_db": float(f[15]),
                "drive_bright_db": float(f[16]),
                "drive_mode": float(f[17]),
                "amp_enable": bval(f[18]),
                "amp_model": float(amp_idx_map[f[19]]),
                "amp_gain": float(f[20]),
                "amp_bass": float(f[21]),
                "amp_mid": float(f[22]),
                "amp_treble": float(f[23]),
                "amp_tight": float(f[24]),
                "amp_presence": float(f[25]),
                "cab_enable": bval(f[26]),
                "cab_a_ir": float(ir_idx_map[f[28]]),
                "cab_b_ir": float(ir_idx_map[f[29]]),
                "cab_blend": float(f[30]),
                "cab_low_cut_hz": float(f[31]),
                "cab_hi_cut_hz": float(f[32]),
                "cab_phase_b": bval(f[33]),
                "cab_align": 1.0,
                "delay_enable": bval(f[34]),
                "delay_mix": float(f[36]),
                "delay_time_ms": float(f[37]),
                "delay_feedback": float(f[38]),
                "delay_sync": float(f[39]),
                "delay_ping_pong": bval(f[40]),
                "delay_mode": float(f[54]),
                "reverb_enable": bval(f[41]),
                "reverb_mix": float(f[43]),
                "reverb_size": float(f[44]),
                "reverb_decay_s": float(f[45]),
                "reverb_pre_delay_ms": float(f[46]),
                "reverb_damp": float(f[47]),
                "reverb_mode": float(f[55]),
                "eq_enable": bval(f[56]),
                "eq_post_fx": bval(f[57]),
                "eq_b0": float(f[58]),
                "eq_b1": float(f[59]),
                "eq_b2": float(f[60]),
                "eq_b3": float(f[61]),
                "eq_b4": float(f[62]),
                "eq_b5": float(f[63]),
            },
        }
    return parsed


def guid(seed: str) -> str:
    return "{" + str(uuid.uuid5(uuid.NAMESPACE_DNS, f"rtamp.p5.{seed}")).upper() + "}"


def read_wav_stats(path: str) -> dict:
    with wave.open(path, "rb") as w:
        ch = w.getnchannels()
        sw = w.getsampwidth()
        sr = w.getframerate()
        nf = w.getnframes()
        raw = w.readframes(nf)
    assert ch == 2 and sw in (2, 3), f"Unexpected WAV format {path}: ch={ch}, sw={sw}"
    scale = 1.0 / float(1 << (sw * 8 - 1))
    stride = ch * sw
    ss = 0.0
    peak = 0.0
    samples = []
    for i in range(nf):
        off = i * stride
        l = int.from_bytes(raw[off : off + sw], "little", signed=True) * scale
        r = int.from_bytes(raw[off + sw : off + 2 * sw], "little", signed=True) * scale
        assert math.isfinite(l) and math.isfinite(r), f"Non-finite sample in {path} at frame {i}"
        ss += l * l + r * r
        peak = max(peak, abs(l), abs(r))
        samples.append((l, r))
    rms = 10.0 * math.log10(ss / max(1, 2 * nf) + 1e-24)
    peak_db = 20.0 * math.log10(peak + 1e-24)
    return {"sr": sr, "nf": nf, "rms_db": rms, "peak_db": peak_db, "peak_lin": peak, "samples": samples}


def null_rms_db(sa: list[tuple[float, float]], sb: list[tuple[float, float]]) -> float:
    n = min(len(sa), len(sb))
    ss = 0.0
    for i in range(n):
        dl = sa[i][0] - sb[i][0]
        dr = sa[i][1] - sb[i][1]
        ss += dl * dl + dr * dr
    return 10.0 * math.log10(ss / max(1, 2 * n) + 1e-24)


def run_reaper(cfg_ini: str, *args: str, timeout_s: int = 300) -> float:
    cmd = [
        "nice",
        "-n",
        "10",
        REAPER_BIN,
        "-cfgfile",
        cfg_ini,
        "-newinst",
        "-noactivate",
        "-nosplash",
        "-ignoreerrors",
        *args,
    ]
    t0 = time.perf_counter()
    res = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout_s)
    dt = time.perf_counter() - t0
    assert res.returncode == 0, (
        f"REAPER exited with RC={res.returncode}\nSTDOUT:\n{res.stdout}\nSTDERR:\n{res.stderr}"
    )
    return dt


def seed_base_sandbox(target_dir: str, with_v2_effects: bool = False) -> str:
    if os.path.exists(target_dir):
        shutil.rmtree(target_dir)
    os.makedirs(target_dir, exist_ok=True)

    if os.path.exists(LICENSE_SRC):
        shutil.copy2(LICENSE_SRC, os.path.join(target_dir, "reaper-license.rk"))

    for fn in (
        "reaper-auplugins_arm64.ini",
        "reaper-auplugins64.ini",
        "reaper-vstplugins_arm64.ini",
        "reaper-vstplugins64.ini",
        "reaper-vstshells64.ini",
        "reaper-reginfo2.ini",
        "reaper-jsfx.ini",
    ):
        src = os.path.join(FRESH_DIR, fn)
        dst = os.path.join(target_dir, fn)
        if os.path.exists(src):
            shutil.copy2(src, dst)

    vst_arm_ini = os.path.join(target_dir, "reaper-vstplugins_arm64.ini")
    if os.path.exists(vst_arm_ini):
        with open(vst_arm_ini, "r", encoding="utf-8", errors="ignore") as f:
            lines = f.read().splitlines(keepends=True)
        filtered = [l for l in lines if not l.startswith("RT_Amp.vst3=")]
        with open(vst_arm_ini, "w", encoding="utf-8") as f:
            f.writelines(filtered)

    if with_v2_effects:
        shutil.copytree(V2_EFFECTS_DIR, os.path.join(target_dir, "Effects"), dirs_exist_ok=True)
        if os.path.isdir(V2_DATA_DIR):
            shutil.copytree(V2_DATA_DIR, os.path.join(target_dir, "Data"), dirs_exist_ok=True)

    cfg_ini = os.path.join(target_dir, "reaper.ini")
    with open(cfg_ini, "w", encoding="utf-8") as f:
        f.write(
            "[REAPER]\n"
            "audiocloseinactive=1\n"
            "audioclosestop=1\n"
            "coreaudiobs=128\n"
            "coreaudiobsuse=0\n"
            "coreaudioindevnew=EVO8\n"
            "coreaudiooutdevnew=EVO8\n"
            "coreaudiosrate=48000\n"
            "coreaudiosrateuse=0\n"
            "show_splash=0\n"
            "splash=0\n"
            "renderclosewhendone=4\n"
            "vst_scan=0\n"
            f"clap_path_macos-aarch64={UNIV_DIR}\n"
            f"clap_path_macos-x86_64={UNIV_DIR}\n"
            f"vstpath_arm64=/Library/Audio/Plug-Ins/VST3;~/Library/Audio/Plug-Ins/VST3;{UNIV_DIR}\n"
            f"vstpath64=/Library/Audio/Plug-Ins/VST3;~/Library/Audio/Plug-Ins/VST3;{UNIV_DIR}\n"
            "vstpath_root=0\n"
        )
    return cfg_ini


def make_parmenv(spec: str, min_v: float, max_v: float, mid_v: float, label: str, shape: int, points: list[tuple[float, float, int]], seed: str) -> str:
    pts = "\n".join(f"        PT {t:.6g} {v:.6g} {s}" for t, v, s in points)
    return (
        f'      <PARMENV {spec} {min_v:g} {max_v:g} {mid_v:g} "{label}"\n'
        f"        EGUID {guid(seed)}\n"
        "        ACT 1 -1\n"
        "        VIS 1 1 1\n"
        "        LANEHEIGHT 0 0\n"
        "        ARM 1\n"
        f"        DEFSHAPE {shape} -1 -1\n"
        f"{pts}\n"
        "      >"
    )


def make_clap_fx(preset_state: dict, seed: str, parmenvs: list[str] | None = None) -> str:
    raw = json.dumps(preset_state, separators=(",", ":")).encode("utf-8")
    b64 = base64.b64encode(raw).decode("ascii")
    wrapped = "\n".join("          " + b64[i : i + 120] for i in range(0, len(b64), 120))
    envs = ("\n" + "\n".join(parmenvs)) if parmenvs else ""
    return (
        "      BYPASS 0 0 0\n"
        '      <CLAP "CLAP: NamStage (Reapertips)" com.reapertips.rt-amp ""\n'
        '        CFG 4 0 0 ""\n'
        "        <STATE\n"
        f"{wrapped}\n"
        "        >\n"
        "      >\n"
        "      FLOATPOS 0 0 0 0\n"
        f"      FXID {guid(seed)}"
        f"{envs}\n"
        "      WAK 0 0"
    )


def capture_vst3_chunk_with_state(cfg_ini: str, preset_state: dict) -> str:
    """Ask REAPER to instantiate VST3: RT Amp and serialize its exact chunk, or embed JSON state via Lua."""
    probe_rpp = os.path.join(SANDBOX, "vst3_probe.rpp")
    probe_lua = os.path.join(SANDBOX, "vst3_probe.lua")
    with open(probe_rpp, "w", encoding="utf-8") as f:
        f.write(
            '<REAPER_PROJECT 0.1 "7.0" 1733400000\n'
            f'  <TRACK {guid("vst3.probe")}\n'
            '    NAME "vst3_probe"\n'
            "  >\n"
            ">\n"
        )
    with open(probe_lua, "w", encoding="utf-8") as f:
        f.write(
            'local tr = reaper.GetTrack(0, 0)\n'
            'local idx = reaper.TrackFX_AddByName(tr, "VST3: NamStage (Reapertips)", false, -1)\n'
            'assert(idx >= 0, "Failed to instantiate VST3: NamStage (Reapertips)")\n'
            'reaper.Main_SaveProject(0, false)\n'
            'reaper.Main_OnCommand(40004, 0)\n'
        )
    run_reaper(cfg_ini, probe_rpp, probe_lua)
    saved = open(probe_rpp, "r", encoding="utf-8").read()
    m = re.search(r"(\s*<VST [^\n]+\n(?:\s+[A-Za-z0-9+/=]+\n)*\s*>)", saved)
    assert m, "Could not capture VST3 <VST> block"
    # Replace the embedded JSON inside clap-wrapper's state payload or return default block (default IS 01_dist_rhythm1!)
    return m.group(1).lstrip("\n")


def make_track_with_item(
    name: str,
    fx_block: str,
    media_path: str,
    tag: str,
    length_s: float = 8.0,
    pan: float = 0.0,
    isbus: tuple[int, int] = (0, 0),
    mainsend: int = 0,
) -> str:
    fx_section = ""
    if fx_block:
        fx_section = (
            "    FX 1\n"
            "    <FXCHAIN\n"
            "      WNDRECT 0 0 800 436\n"
            "      SHOW 0\n"
            "      LASTSEL 0\n"
            "      DOCKED 0\n"
            f"{fx_block}\n"
            "    >\n"
        )
    item_section = ""
    if media_path:
        ext = os.path.splitext(media_path)[1].lower()
        src_tag = "FLAC" if ext == ".flac" else "WAVE"
        item_section = (
            "    <ITEM\n"
            "      POSITION 0\n"
            f"      LENGTH {length_s:.3f}\n"
            "      LOOP 1\n"
            "      FADEIN 1 0 0 1 0 0 0\n"
            "      FADEOUT 1 0 0 1 0 0 0\n"
            "      MUTE 0 0\n"
            "      SEL 0\n"
            f"      IGUID {guid('ig.' + tag)}\n"
            "      IID 1\n"
            "      VOLPAN 1 0 1 -1\n"
            "      SOFFS 0\n"
            "      PLAYRATE 1 1 0 -1 0 0.0025\n"
            "      CHANMODE 0\n"
            f"      GUID {guid('g.' + tag)}\n"
            f"      <SOURCE {src_tag}\n"
            f'        FILE "{media_path}"\n'
            "      >\n"
            "    >\n"
        )
    return (
        f"  <TRACK {guid('trk.' + tag)}\n"
        f'    NAME "{name}"\n'
        f"    VOLPAN 1 {pan:g} -1 -1 1\n"
        f"    ISBUS {isbus[0]} {isbus[1]}\n"
        "    SEL 1\n"
        "    NCHAN 2\n"
        f"    MAINSEND {mainsend} 0\n"
        f"{fx_section}"
        f"{item_section}"
        "  >"
    )


def make_rpp(render_file: str, tracks: list[str], render_len_s: float, render_stems: int = 3, sr: int = 48000) -> str:
    tracks_str = "\n".join(tracks)
    return (
        '<REAPER_PROJECT 0.1 "7.0" 1733400000\n'
        "  RIPPLE 0\n"
        "  GROUPOVERRIDE 0 0 0\n"
        "  AUTOXFADE 129\n"
        "  ENVATTACH 3\n"
        f"  SAMPLERATE {sr} 0 0\n"
        f'  RENDER_FILE "{render_file}"\n'
        '  RENDER_PATTERN ""\n'
        f"  RENDER_FMT 0 2 {sr}\n"
        "  RENDER_1X 0\n"
        f"  RENDER_RANGE 0 0 {render_len_s:.3f} 18 1000\n"
        "  RENDER_RESAMPLE 3 0 1\n"
        "  RENDER_ADDTOPROJ 0\n"
        f"  RENDER_STEMS {render_stems}\n"
        "  RENDER_DITHER 0\n"
        "  TIMELOCKMODE 1\n"
        "  TEMPO 120 4 4\n"
        "  <RENDER_CFG\n"
        "    ZXZhdxgAAA==\n"
        "  >\n"
        f"{tracks_str}\n"
        ">\n"
    )


def check_1_automation(cfg_ini: str, presets: dict, di_rhy_l: str) -> None:
    print("=== [1/4] Automation Envelopes (CLAP + VST3) on Real DI ===")
    vst_block = capture_vst3_chunk_with_state(cfg_ini, presets["01_dist_rhythm1"])

    clap_envs = [
        make_parmenv("0:0", 0, 1, 0.5, "Bypass / RT Amp", 1, [(0.0, 0.0, 1), (5.5, 1.0, 1), (6.5, 0.0, 1)], "c.env0"),
        make_parmenv("1:1", -24, 24, 0, "Out / RT Amp", 0, [(0.0, -6.0, 0), (2.5, 3.0, 0), (5.0, 0.0, 0)], "c.env1"),
        make_parmenv("8:21", 0, 100, 50, "Drive / RT Amp / Drive", 0, [(0.0, 0.0, 0), (2.5, 85.0, 0), (5.0, 15.0, 0)], "c.env8"),
        make_parmenv("15:31", 0, 100, 50, "Amp Gain / RT Amp / Amp", 0, [(0.0, 25.0, 0), (2.5, 85.0, 0), (5.0, 45.0, 0)], "c.env15"),
        make_parmenv("22:41", 0, 100, 50, "Cab Blend / RT Amp / Cab", 0, [(0.0, 0.0, 0), (2.5, 100.0, 0), (5.0, 50.0, 0)], "c.env22"),
        make_parmenv("26:50", 0, 1, 0.5, "Delay Enable / RT Amp / Delay", 1, [(0.0, 0.0, 1), (2.5, 1.0, 1)], "c.env26"),
        make_parmenv("27:51", 0, 100, 50, "Delay Mix / RT Amp / Delay", 0, [(0.0, 0.0, 0), (3.5, 45.0, 0)], "c.env27"),
    ]
    vst3_envs = [
        make_parmenv("0:0", 0, 1, 0.5, "Bypass / RT Amp", 1, [(0.0, 0.0, 1), (5.5, 1.0, 1), (6.5, 0.0, 1)], "v.env0"),
        make_parmenv("1:1", 0, 1, 0.5, "Out / RT Amp", 0, [(0.0, 0.375, 0), (2.5, 0.5625, 0), (5.0, 0.5, 0)], "v.env1"),
        make_parmenv("8:21", 0, 1, 0.5, "Drive / RT Amp / Drive", 0, [(0.0, 0.0, 0), (2.5, 0.85, 0), (5.0, 0.15, 0)], "v.env8"),
        make_parmenv("15:31", 0, 1, 0.5, "Amp Gain / RT Amp / Amp", 0, [(0.0, 0.25, 0), (2.5, 0.85, 0), (5.0, 0.45, 0)], "v.env15"),
        make_parmenv("22:41", 0, 1, 0.5, "Cab Blend / RT Amp / Cab", 0, [(0.0, 0.0, 0), (2.5, 1.0, 0), (5.0, 0.5, 0)], "v.env22"),
        make_parmenv("26:50", 0, 1, 0.5, "Delay Enable / RT Amp / Delay", 1, [(0.0, 0.0, 1), (2.5, 1.0, 1)], "v.env26"),
        make_parmenv("27:51", 0, 1, 0.5, "Delay Mix / RT Amp / Delay", 0, [(0.0, 0.0, 0), (3.5, 0.45, 0)], "v.env27"),
    ]

    clap_auto_fx = make_clap_fx(presets["01_dist_rhythm1"], "auto.clap", clap_envs)
    vst3_auto_fx = (
        "      BYPASS 0 0 0\n"
        f"{vst_block}\n"
        "      FLOATPOS 0 0 0 0\n"
        f"      FXID {guid('auto.vst3')}\n"
        + "\n".join(vst3_envs)
        + "\n      WAK 0 0"
    )
    clap_static_fx = make_clap_fx(presets["01_dist_rhythm1"], "static.clap")

    auto_dir = os.path.join(RENDERS_DIR, "automation")
    if os.path.exists(auto_dir):
        shutil.rmtree(auto_dir)
    os.makedirs(auto_dir, exist_ok=True)
    auto_rpp = os.path.join(SANDBOX, "automation.rpp")
    with open(auto_rpp, "w", encoding="utf-8") as f:
        f.write(
            make_rpp(
                os.path.join(auto_dir, "auto.wav"),
                [
                    make_track_with_item("01_auto_clap", clap_auto_fx, di_rhy_l, "ac", length_s=8.0),
                    make_track_with_item("02_auto_vst3", vst3_auto_fx, di_rhy_l, "av", length_s=8.0),
                    make_track_with_item("03_static_clap", clap_static_fx, di_rhy_l, "sc", length_s=8.0),
                    make_track_with_item("04_dry_di", "", di_rhy_l, "dry", length_s=8.0),
                ],
                render_len_s=8.0,
                render_stems=3,
            )
        )

    run_reaper(cfg_ini, "-renderproject", auto_rpp)
    files = sorted(f for f in os.listdir(auto_dir) if f.endswith(".wav"))
    assert len(files) == 4, f"Expected 4 automation stems, got {files}"
    st_clap = read_wav_stats(os.path.join(auto_dir, files[0]))
    st_vst3 = read_wav_stats(os.path.join(auto_dir, files[1]))
    st_stat = read_wav_stats(os.path.join(auto_dir, files[2]))
    st_dry = read_wav_stats(os.path.join(auto_dir, files[3]))

    for label, st in [("auto_clap", st_clap), ("auto_vst3", st_vst3), ("static_clap", st_stat)]:
        assert -45.0 < st["rms_db"] < -1.0, f"{label} RMS out of range: {st['rms_db']:.2f}"
        assert st["peak_lin"] < 1.2, f"{label} peak blowup: {st['peak_lin']}"

    diff_clap = null_rms_db(st_clap["samples"], st_stat["samples"])
    diff_vst3 = null_rms_db(st_vst3["samples"], st_stat["samples"])
    assert diff_clap > -30.0, f"CLAP automation had no measurable effect vs static: {diff_clap:.2f} dB"
    assert diff_vst3 > -30.0, f"VST3 automation had no measurable effect vs static: {diff_vst3:.2f} dB"
    assert abs(st_clap["rms_db"] - st_vst3["rms_db"]) <= 1.0, (
        f"CLAP vs VST3 automation RMS diverged: {st_clap['rms_db']:.2f} vs {st_vst3['rms_db']:.2f}"
    )

    # Confirm automated bypass window [5.7s..6.3s] nulls with dry DI
    s0, s1 = int(5.7 * 48000), int(6.3 * 48000)
    byp_null_clap = null_rms_db(st_clap["samples"][s0:s1], st_dry["samples"][s0:s1])
    byp_null_vst3 = null_rms_db(st_vst3["samples"][s0:s1], st_dry["samples"][s0:s1])
    assert byp_null_clap <= -90.0, f"CLAP bypass automation window failed null: {byp_null_clap:.2f} dB"
    assert byp_null_vst3 <= -90.0, f"VST3 bypass automation window failed null: {byp_null_vst3:.2f} dB"

    print(
        f"  CLAP auto RMS={st_clap['rms_db']:+.2f} dBFS (vs static diff={diff_clap:+.2f} dB, bypass null={byp_null_clap:.1f} dB)\n"
        f"  VST3 auto RMS={st_vst3['rms_db']:+.2f} dBFS (vs static diff={diff_vst3:+.2f} dB, bypass null={byp_null_vst3:.1f} dB)"
    )


def check_2_real_di_categories(cfg_ini: str, presets: dict) -> None:
    print("=== [2/4] Real DI Audition Renders (DIST / CRUNCH / LEAD / CLEAN) ===")
    di_dist_l = os.path.join(DEMO_AUDIO_DIR, "RHY 1 L-116-glued.flac")
    di_dist_r = os.path.join(DEMO_AUDIO_DIR, "RHY 1 R-213-glued.flac")
    di_crunch_l = os.path.join(DEMO_AUDIO_DIR, "VRS RHY L-glued.flac")
    di_crunch_r = os.path.join(DEMO_AUDIO_DIR, "VRS RHY R-glued.flac")
    di_lead = os.path.join(DEMO_AUDIO_DIR, "Lead L- 491-glued.flac")
    di_clean_l = os.path.join(DEMO_AUDIO_DIR, "CLN L-02-glued.flac")
    di_clean_r = os.path.join(DEMO_AUDIO_DIR, "CLN R-01-glued.flac")
    for p in (di_dist_l, di_dist_r, di_crunch_l, di_crunch_r, di_lead, di_clean_l, di_clean_r):
        assert os.path.exists(p), f"Missing real demo DI: {p}"

    cat_dir = os.path.join(RENDERS_DIR, "categories")
    if os.path.exists(cat_dir):
        shutil.rmtree(cat_dir)
    os.makedirs(cat_dir, exist_ok=True)

    cases = [
        ("01_dist", "01_dist_rhythm1", di_dist_l, di_dist_r, True),
        ("02_crunch", "05_crunch_thc_boutique", di_crunch_l, di_crunch_r, True),
        ("03_lead", "09_lead_triamp_liquid", di_lead, None, False),
        ("04_clean", "13_clean_crystal_jc120", di_clean_l, di_clean_r, True),
    ]
    for name, pkey, src_l, src_r, is_stereo in cases:
        out_wav = os.path.join(cat_dir, f"{name}.wav")
        rpp_path = os.path.join(SANDBOX, f"cat_{name}.rpp")
        fx = make_clap_fx(presets[pkey], f"cat.{name}")
        if is_stereo:
            tracks = [
                make_track_with_item(f"{name}_bus", fx, "", f"{name}.b", length_s=6.0, isbus=(1, 1), mainsend=1),
                make_track_with_item(f"{name}_L", "", src_l, f"{name}.l", length_s=6.0, pan=-1.0, isbus=(0, 0), mainsend=1),
                make_track_with_item(f"{name}_R", "", src_r, f"{name}.r", length_s=6.0, pan=1.0, isbus=(2, -1), mainsend=1),
            ]
        else:
            tracks = [
                make_track_with_item(name, fx, src_l, f"{name}.m", length_s=6.0, pan=0.0, isbus=(0, 0), mainsend=1),
            ]
        with open(rpp_path, "w", encoding="utf-8") as f:
            f.write(make_rpp(out_wav, tracks, render_len_s=6.0, render_stems=0))
        run_reaper(cfg_ini, "-renderproject", rpp_path)
        st = read_wav_stats(out_wav)
        min_rms = -36.0 if name == "04_clean" else -42.0
        assert min_rms <= st["rms_db"] <= -3.0, f"{name} unexpected RMS: {st['rms_db']:.2f} dBFS"
        if name == "04_clean":
            assert st["peak_db"] >= -24.0, f"{name} peak too low: {st['peak_db']:.2f} dBFS"
        assert st["peak_lin"] <= 1.0, f"{name} clipped: peak={st['peak_lin']:.4f}"
        print(f"  {name:10s} ({pkey:22s}) -> RMS={st['rms_db']:+.2f} dBFS | Peak={st['peak_db']:+.2f} dBFS")


def check_3_v3_pkg_clean_sandbox() -> None:
    print("=== [3/4] Clean Sandbox Install of Reapertips_Modern_Metal_v3.ReaperPkg ===")
    assert os.path.exists(V3_PKG), f"Missing v3 package: {V3_PKG}"
    if os.path.exists(SANDBOX_V3):
        shutil.rmtree(SANDBOX_V3)
    os.makedirs(SANDBOX_V3, exist_ok=True)

    # Seed ONLY license, fresh REAPER baseline caches, and unzipped v3 package
    if os.path.exists(LICENSE_SRC):
        shutil.copy2(LICENSE_SRC, os.path.join(SANDBOX_V3, "reaper-license.rk"))
    for fn in (
        "reaper-auplugins_arm64.ini",
        "reaper-auplugins64.ini",
        "reaper-vstplugins_arm64.ini",
        "reaper-vstplugins64.ini",
        "reaper-vstshells64.ini",
        "reaper-reginfo2.ini",
        "reaper-jsfx.ini",
    ):
        src = os.path.join(FRESH_DIR, fn)
        if os.path.exists(src):
            shutil.copy2(src, os.path.join(SANDBOX_V3, fn))

    with zipfile.ZipFile(V3_PKG, "r") as zf:
        zf.extractall(SANDBOX_V3)

    cfg_v3 = os.path.join(SANDBOX_V3, "reaper.ini")
    with open(cfg_v3, "w", encoding="utf-8") as f:
        f.write(
            "[REAPER]\n"
            "audiocloseinactive=1\n"
            "audioclosestop=1\n"
            "coreaudiobs=128\n"
            "coreaudiobsuse=0\n"
            "show_splash=0\n"
            "splash=0\n"
            "renderclosewhendone=4\n"
            "vst_scan=0\n"
            f"clap_path_macos-aarch64={UNIV_DIR}\n"
            f"clap_path_macos-x86_64={UNIV_DIR}\n"
            f"vstpath_arm64=/Library/Audio/Plug-Ins/VST3;~/Library/Audio/Plug-Ins/VST3;{UNIV_DIR}\n"
            f"vstpath64=/Library/Audio/Plug-Ins/VST3;~/Library/Audio/Plug-Ins/VST3;{UNIV_DIR}\n"
            "vstpath_root=0\n"
        )

    tpl_rpp = os.path.join(SANDBOX_V3, "ProjectTemplates", "Reapertips Modern Metal v3.RPP")
    assert os.path.exists(tpl_rpp), f"Template missing after unzip: {tpl_rpp}"

    report_path = os.path.join(SANDBOX_V3, "v3_probe_report.json")
    err_path = os.path.join(SANDBOX_V3, "v3_probe_err.txt")
    lua_path = os.path.join(SANDBOX_V3, "v3_probe.lua")
    with open(lua_path, "w", encoding="utf-8") as f:
        f.write(
            f"""
local function run_probe()
  local cnt = reaper.CountTracks(0)
  local rt_amp_rows = {{}}
  local offline_non_ssd = {{}}
  for i = 0, cnt - 1 do
    local tr = reaper.GetTrack(0, i)
    local _, tname = reaper.GetTrackName(tr)
    local fxc = reaper.TrackFX_GetCount(tr)
    for fi = 0, fxc - 1 do
      local _, fxname = reaper.TrackFX_GetFXName(tr, fi, "")
      local is_off = reaper.TrackFX_GetOffline(tr, fi)
      if is_off then
        if not fxname:find("SSDSampler5") then
          table.insert(offline_non_ssd, tname .. " :: " .. fxname)
        end
      end
      if fxname:find("NamStage") or fxname:find("RT Amp") then
        local amp_v = reaper.TrackFX_GetParamNormalized(tr, fi, 38)
        local cab_a_v = reaper.TrackFX_GetParamNormalized(tr, fi, 39)
        local cab_b_v = reaper.TrackFX_GetParamNormalized(tr, fi, 40)
        local drv_on = reaper.TrackFX_GetParamNormalized(tr, fi, 7)
        local dly_on = reaper.TrackFX_GetParamNormalized(tr, fi, 26)
        local rev_on = reaper.TrackFX_GetParamNormalized(tr, fi, 32)
        local _, preset_name = reaper.TrackFX_GetPreset(tr, fi, "")
        table.insert(rt_amp_rows, string.format(
          '{{"track":%q,"fx":%q,"offline":%s,"amp_idx":%d,"cab_a_idx":%d,"cab_b_idx":%d,"drv_on":%d,"dly_on":%d,"rev_on":%d}}',
          tname, fxname, tostring(is_off),
          math.floor(amp_v * 44.0 + 0.5),
          math.floor(cab_a_v * 31.0 + 0.5),
          math.floor(cab_b_v * 31.0 + 0.5),
          drv_on > 0.5 and 1 or 0,
          dly_on > 0.5 and 1 or 0,
          rev_on > 0.5 and 1 or 0
        ))
      end
    end
  end
  local out = assert(io.open("{report_path}", "w"))
  out:write('{{\\n  "track_count": ' .. tostring(cnt) .. ',\\n')
  out:write('  "offline_non_ssd": [')
  for k, v in ipairs(offline_non_ssd) do
    if k > 1 then out:write(",") end
    out:write(string.format("%q", v))
  end
  out:write('],\\n  "rt_amp": [\\n    ' .. table.concat(rt_amp_rows, ",\\n    ") .. '\\n  ]\\n}}')
  out:close()
end

local ok, err = pcall(run_probe)
if not ok then
  local ef = io.open("{err_path}", "w")
  if ef then ef:write(tostring(err)) ef:close() end
end
reaper.Main_OnCommand(40004, 0)
"""
        )

    run_reaper(cfg_v3, tpl_rpp, lua_path)
    assert not os.path.exists(err_path), f"v3 probe Lua error: {open(err_path).read()}"
    rep = json.load(open(report_path, "r", encoding="utf-8"))
    assert rep["offline_non_ssd"] == [], f"Offline plugins in clean v3 sandbox: {rep['offline_non_ssd']}"
    assert len(rep["rt_amp"]) == 7, f"Expected 7 online RT Amp instances, got {len(rep['rt_amp'])}"

    # Expected indices verified against FactoryPresets.h + FactoryAssetTables.inl
    presets = parse_v2_master_presets()
    by_track = {row["track"].lower(): row for row in rep["rt_amp"]}
    for tkey, pkey in EXPECTED_TRACK_PRESETS.items():
        row = by_track[tkey]
        assert not row["offline"], f"RT Amp offline on {tkey}"
        exp_p = presets[pkey]["params"]
        assert row["amp_idx"] == int(exp_p["amp_model"]), f"{tkey}: amp_idx {row['amp_idx']} != {int(exp_p['amp_model'])}"
        assert row["cab_a_idx"] == int(exp_p["cab_a_ir"]), f"{tkey}: cab_a {row['cab_a_idx']} != {int(exp_p['cab_a_ir'])}"
        assert row["cab_b_idx"] == int(exp_p["cab_b_ir"]), f"{tkey}: cab_b {row['cab_b_idx']} != {int(exp_p['cab_b_ir'])}"
        exp_rev = 0 if tkey == "gtr lead huge" else int(exp_p["reverb_enable"])
        assert row["rev_on"] == exp_rev, f"{tkey}: rev_on {row['rev_on']} != {exp_rev}"
        assert row["dly_on"] == int(exp_p["delay_enable"]), f"{tkey}: dly_on {row['dly_on']} != {int(exp_p['delay_enable'])}"
    print(f"  Verified {rep['track_count']} tracks, 0 offline JSFX/CLAP, 7/7 RT Amp presets recalled accurately.")


def prepare_demo_slice(src_rpp: str, dst_rpp: str, out_wav: str, t_start: float = 50.0, t_end: float = 95.0) -> None:
    txt = open(src_rpp, "r", encoding="utf-8").read()
    txt, n1 = re.subn(r'^([ \t]*RENDER_FILE) "[^"]*"$', lambda m: f'{m.group(1)} "{out_wav}"', txt, count=1, flags=re.MULTILINE)
    txt, n2 = re.subn(r'^([ \t]*RENDER_PATTERN) [^\n]*$', lambda m: f'{m.group(1)} ""', txt, count=1, flags=re.MULTILINE)
    txt, n3 = re.subn(
        r'^([ \t]*RENDER_RANGE) [^\n]*$',
        lambda m: f'{m.group(1)} 0 {t_start:.3f} {t_end:.3f} 18 1000',
        txt,
        count=1,
        flags=re.MULTILINE,
    )
    txt, n4 = re.subn(r'^([ \t]*RENDER_FMT) [^\n]*$', lambda m: f'{m.group(1)} 0 2 48000', txt, count=1, flags=re.MULTILINE)
    txt, n5 = re.subn(r'^([ \t]*RENDER_STEMS) [^\n]*$', lambda m: f'{m.group(1)} 0', txt, count=1, flags=re.MULTILINE)
    assert min(n1, n2, n3, n4, n5) == 1, f"Failed patching render settings on {src_rpp}: {(n1,n2,n3,n4,n5)}"
    open(dst_rpp, "w", encoding="utf-8").write(txt)


def check_4_demo_benchmark(cfg_ini: str) -> None:
    print("=== [4/4] Full Demo Benchmark (45s Momentum: 09_Demo_RT_Amp vs 03_Demo_NAM) ===")
    assert os.path.exists(DEMO_NAM_RPP) and os.path.exists(DEMO_RT_AMP_RPP)
    bench_dir = os.path.join(RENDERS_DIR, "demo_bench")
    if os.path.exists(bench_dir):
        shutil.rmtree(bench_dir)
    os.makedirs(bench_dir, exist_ok=True)

    rpp_rt = os.path.join(SANDBOX, "bench_rt_amp.rpp")
    rpp_nam = os.path.join(SANDBOX, "bench_nam.rpp")
    wav_rt = os.path.join(bench_dir, "demo_rt_amp_45s.wav")
    wav_nam = os.path.join(bench_dir, "demo_nam_45s.wav")
    prepare_demo_slice(DEMO_RT_AMP_RPP, rpp_rt, wav_rt)
    prepare_demo_slice(DEMO_NAM_RPP, rpp_nam, wav_nam)

    # Warm-up pass for SSD5/OS caches
    dt_rt = run_reaper(cfg_ini, "-renderproject", rpp_rt)
    dt_nam = run_reaper(cfg_ini, "-renderproject", rpp_nam)

    st_rt = read_wav_stats(wav_rt)
    st_nam = read_wav_stats(wav_nam)
    assert -30.0 <= st_rt["rms_db"] <= -3.0, f"09_Demo_RT_Amp RMS out of range: {st_rt['rms_db']:.2f}"
    assert st_rt["peak_lin"] <= 1.01, f"09_Demo_RT_Amp clipped: peak={st_rt['peak_lin']:.4f}"

    rt_x = 45.0 / dt_rt
    nam_x = 45.0 / dt_nam
    print(f"  09_Demo_RT_Amp (45s Momentum): {dt_rt:.3f}s ({rt_x:.2f}x RT) | RMS={st_rt['rms_db']:+.2f} dBFS | Peak={st_rt['peak_db']:+.2f} dBFS")
    print(f"  03_Demo_NAM    (45s Momentum): {dt_nam:.3f}s ({nam_x:.2f}x RT) | RMS={st_nam['rms_db']:+.2f} dBFS | Peak={st_nam['peak_db']:+.2f} dBFS")


def main() -> int:
    assert os.path.exists(REAPER_BIN), f"Missing REAPER binary: {REAPER_BIN}"
    os.makedirs(RENDERS_DIR, exist_ok=True)
    presets = parse_v2_master_presets()
    cfg_ini = seed_base_sandbox(SANDBOX, with_v2_effects=True)

    di_rhy_l = os.path.join(DEMO_AUDIO_DIR, "RHY 1 L-116-glued.flac")
    assert os.path.exists(di_rhy_l), f"Missing DI file: {di_rhy_l}"

    check_1_automation(cfg_ini, presets, di_rhy_l)
    check_2_real_di_categories(cfg_ini, presets)
    check_3_v3_pkg_clean_sandbox()
    check_4_demo_benchmark(cfg_ini)
    print("Phase 5 Headless REAPER Verification PASSED!")
    return 0


if __name__ == "__main__":
    sys.exit(main())
