#!/usr/bin/env python3
"""
Phase 3 Headless REAPER Verification:
1. Isolated REAPER sandbox (never touches Main REAPER config or /Library/Audio/Plug-Ins).
2. Seeds baseline AU/VST/JSFX caches from "0 - Fresh (DUPLICATE THIS)" so only RT Amp is scanned.
3. Verifies clean scan of both RT Amp.clap and RT Amp.vst3 + Phase 1 bypass/gain regression.
4. Verifies JSFX A/B audio parity (Gate Natural/Tight, TightDrive, DualCab Normal/Invert <= -60 dB null).
5. Benchmarks 6-track 10s render CPU: RT Amp Mono vs RT Amp Stereo vs TONE3000+JSFX vs Amped - Roots.
6. Phase 3 Gate: 6-track .RPP save & fresh-process reload (CLAP + VST3, mono + stereo, presets +
   modified knobs/models/IRs) -> bit-identical 41-param recall & <= -120 dB audio null.
"""

import base64
import json
import math
import os
import re
import shutil
import subprocess
import sys
import time
import uuid
import wave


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

TEMPLATE_ROOT = os.environ.get(
    "NAMSTAGE_TEMPLATE_ROOT",
    os.path.join(os.path.dirname(REPO_ROOT), "Modern Songwriting Template"),
)
JSFX_SRC_DIR = os.path.join(TEMPLATE_ROOT, "Effects/Reapertips")
IRS_SRC_DIR = os.path.join(REAPER_DIR, "Data/rt_mm_irs")
NAM_SRC = os.path.join(TEMPLATE_ROOT, "_claude/tone_audition/nam/AMP-2204-4.nam")
WORKBENCH_RPP = os.path.join(TEMPLATE_ROOT, "08_Modular_Tone_Workbench.RPP")

IR_A_NAME = "30_RT_MixReady_Metal_Tight_V30_DV77.wav"
IR_B_NAME = "12_Cab_Marshall_4x12_Royer.wav"

BUILD_ROOT = os.environ.get(
    "RT_AMP_BUILD_ROOT",
    "/Volumes/OTIS/Claude Outputs/Reapertips/RT Amp/build",
)
UNIV_DIR = os.environ.get("RT_AMP_BUNDLE_DIR", os.path.join(BUILD_ROOT, "universal"))
SANDBOX = os.path.join(BUILD_ROOT, "reaper_sandbox")

DEFAULT_PARAMS = {
    "bypass": 0.0,
    "out_gain_db": 0.0,
    "gate_enable": 1.0,
    "gate_threshold_db": -58.5,
    "gate_release_ms": 45.0,
    "gate_range_db": -85.0,
    "gate_response": 0.0,
    "drive_enable": 1.0,
    "drive_amount": 0.0,
    "drive_tone": 80.0,
    "drive_attack": 1.0,
    "drive_level_db": 5.0,
    "drive_bright_db": 1.5,
    "drive_mode": 0.0,
    "amp_enable": 1.0,
    "amp_gain": 50.0,
    "amp_bass": 5.0,
    "amp_mid": 5.0,
    "amp_treble": 5.0,
    "amp_tight": 0.0,
    "amp_presence": 5.0,
    "cab_enable": 1.0,
    "cab_blend": 0.0,
    "cab_low_cut_hz": 20.0,
    "cab_hi_cut_hz": 20000.0,
    "cab_phase_b": 0.0,
    "delay_enable": 0.0,
    "delay_mix": 25.0,
    "delay_time_ms": 350.0,
    "delay_feedback": 35.0,
    "delay_sync": 0.0,
    "delay_ping_pong": 0.0,
    "reverb_enable": 0.0,
    "reverb_mix": 25.0,
    "reverb_size": 50.0,
    "reverb_decay_s": 1.8,
    "reverb_pre_delay_ms": 15.0,
    "reverb_damp": 40.0,
    "amp_model": 5.0,
    "cab_a_ir": 9.0,
    "cab_b_ir": 8.0,
}


def guid(seed: str) -> str:
    return "{" + str(uuid.uuid5(uuid.NAMESPACE_DNS, seed)).upper() + "}"


def write_test_sine_wav(path: str, sr: int = 48000, duration_s: float = 2.0) -> None:
    nf = int(sr * duration_s)
    amp = 10 ** (-12.0 / 20.0)
    scale = 8388607.0
    buf = bytearray(nf * 6)
    for i in range(nf):
        t = i / sr
        sl = amp * math.sin(2.0 * math.pi * 440.0 * t)
        sr_val = amp * math.sin(2.0 * math.pi * 554.365 * t)
        il = max(-8388607, min(8388607, int(round(sl * scale))))
        ir = max(-8388607, min(8388607, int(round(sr_val * scale))))
        off = i * 6
        buf[off : off + 3] = int(il).to_bytes(3, "little", signed=True)
        buf[off + 3 : off + 6] = int(ir).to_bytes(3, "little", signed=True)
    with wave.open(path, "wb") as w:
        w.setnchannels(2)
        w.setsampwidth(3)
        w.setframerate(sr)
        w.writeframes(bytes(buf))


def write_guitar_di_wav(
    path: str, sr: int = 48000, duration_s: float = 4.0, stereo_diff: bool = False
) -> None:
    """Deterministic guitar-DI-style waveform with transients, chugs, chords, and -75 dBFS gaps."""
    nf = int(sr * duration_s)
    scale = 8388607.0
    buf = bytearray(nf * 6)
    noise_amp = 10 ** (-75.0 / 20.0)
    lcg = 123456789

    for i in range(nf):
        t = i / sr
        seg = t % 2.0
        # 0.0..0.75s: palm-mute chug bursts; 0.75..1.55s: sustained power chord; 1.55..2.0s: silence
        env = 0.0
        sig_l = 0.0
        sig_r = 0.0
        if seg < 0.75:
            sub = seg % 0.25
            env = math.exp(-sub * 14.0) * (1.0 - math.exp(-sub * 400.0))
            f0 = 82.41  # Drop E2
            sig_l = 0.35 * env * (
                0.6 * math.sin(2.0 * math.pi * f0 * t)
                + 0.3 * math.sin(2.0 * math.pi * 2.0 * f0 * t + 0.3)
                + 0.15 * math.sin(2.0 * math.pi * 3.0 * f0 * t + 0.7)
            )
        elif seg < 1.55:
            sub = seg - 0.75
            env = math.exp(-sub * 2.2) * (1.0 - math.exp(-sub * 350.0))
            sig_l = 0.32 * env * (
                0.5 * math.sin(2.0 * math.pi * 110.0 * t)
                + 0.35 * math.sin(2.0 * math.pi * 164.81 * t)
                + 0.22 * math.sin(2.0 * math.pi * 220.0 * t)
                + 0.12 * math.sin(2.0 * math.pi * 329.63 * t)
            )

        lcg = (1103515245 * lcg + 12345) & 0x7FFFFFFF
        n_val = ((lcg / 2147483648.0) - 0.5) * 2.0 * noise_amp
        sl = max(-0.99, min(0.99, sig_l + n_val))
        if stereo_diff:
            sig_r = sig_l * 0.92 + 0.05 * math.sin(2.0 * math.pi * 146.83 * t) * env
            sr_val = max(-0.99, min(0.99, sig_r + n_val * 0.8))
        else:
            sr_val = sl

        il = max(-8388607, min(8388607, int(round(sl * scale))))
        ir = max(-8388607, min(8388607, int(round(sr_val * scale))))
        off = i * 6
        buf[off : off + 3] = int(il).to_bytes(3, "little", signed=True)
        buf[off + 3 : off + 6] = int(ir).to_bytes(3, "little", signed=True)

    with wave.open(path, "wb") as w:
        w.setnchannels(2)
        w.setsampwidth(3)
        w.setframerate(sr)
        w.writeframes(bytes(buf))


def read_frames_f(path: str) -> list[tuple[float, float]]:
    with wave.open(path, "rb") as w:
        ch, sw, _, nf = w.getnchannels(), w.getsampwidth(), w.getframerate(), w.getnframes()
        raw = w.readframes(nf)
    assert ch == 2 and sw in (2, 3), f"Unexpected WAV format in {path}: ch={ch}, sw={sw}"
    scale = 1.0 / float(1 << (sw * 8 - 1))
    out = []
    stride = ch * sw
    for i in range(nf):
        off = i * stride
        l = int.from_bytes(raw[off : off + sw], "little", signed=True) * scale
        r = int.from_bytes(raw[off + sw : off + 2 * sw], "little", signed=True) * scale
        out.append((l, r))
    return out


def rms_db(path: str) -> float:
    frames = read_frames_f(path)
    ss = sum(l * l + r * r for l, r in frames)
    return 10.0 * math.log10(ss / max(1, 2 * len(frames)) + 1e-24)


def null_rms_db(path_a: str, path_b: str) -> float:
    fa = read_frames_f(path_a)
    fb = read_frames_f(path_b)
    n = min(len(fa), len(fb))
    ss = 0.0
    for i in range(n):
        dl = fa[i][0] - fb[i][0]
        dr = fa[i][1] - fb[i][1]
        ss += dl * dl + dr * dr
    return 10.0 * math.log10(ss / max(1, 2 * n) + 1e-24)


def run_reaper(cfg_ini: str, *args: str) -> float:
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
    res = subprocess.run(cmd, capture_output=True, text=True, timeout=180)
    dt = time.perf_counter() - t0
    assert res.returncode == 0, (
        f"REAPER exited with RC={res.returncode}\nSTDOUT:\n{res.stdout}\nSTDERR:\n{res.stderr}"
    )
    return dt


def make_track(
    name: str,
    fx_block: str,
    wav_path: str,
    tag: str,
    length_s: float = 2.0,
    mainsend: int = 0,
) -> str:
    fx_section = ""
    if fx_block:
        fx_section = f"""    FX 1
    <FXCHAIN
      WNDRECT 0 0 800 436
      SHOW 0
      LASTSEL 0
      DOCKED 0
{fx_block}
    >"""
    return f"""  <TRACK {guid('rtamp.trk.' + tag)}
    NAME "{name}"
    VOLPAN 1 0 -1 -1 1
    SEL 1
    NCHAN 2
    MAINSEND {mainsend} 0
{fx_section}
    <ITEM
      POSITION 0
      LENGTH {length_s:.3f}
      LOOP 1
      FADEIN 1 0 0 1 0 0 0
      FADEOUT 1 0 0 1 0 0 0
      MUTE 0 0
      SEL 0
      IGUID {guid('rtamp.ig.' + tag)}
      IID 1
      VOLPAN 1 0 1 -1
      SOFFS 0
      PLAYRATE 1 1 0 -1 0 0.0025
      CHANMODE 0
      GUID {guid('rtamp.g.' + tag)}
      <SOURCE WAVE
        FILE "{wav_path}"
      >
    >
  >"""


def make_rpp(
    render_file: str, tracks: list[str], render_len_s: float = 2.0, render_stems: int = 3
) -> str:
    tracks_str = "\n".join(tracks)
    return f"""<REAPER_PROJECT 0.1 "7.0" 1733400000
  RIPPLE 0
  GROUPOVERRIDE 0 0 0
  AUTOXFADE 129
  ENVATTACH 3
  SAMPLERATE 48000 0 0
  RENDER_FILE "{render_file}"
  RENDER_PATTERN ""
  RENDER_FMT 0 2 48000
  RENDER_1X 0
  RENDER_RANGE 0 0 {render_len_s:.3f} 18 1000
  RENDER_RESAMPLE 3 0 1
  RENDER_ADDTOPROJ 0
  RENDER_STEMS {render_stems}
  RENDER_DITHER 0
  TIMELOCKMODE 1
  TEMPO 120 4 4
  <RENDER_CFG
    ZXZhdxgAAA==
  >
{tracks_str}
>
"""


def parmenv(param_idx: int, min_v: float, max_v: float, val: float, shape: int, seed: str) -> str:
    return (
        f"      <PARMENV {param_idx} {min_v:g} {max_v:g} 0.5\n"
        f"        EGUID {guid(seed)}\n"
        f"        ACT 1 -1\n"
        f"        VIS 0 1 1\n"
        f"        LANEHEIGHT 0 0\n"
        f"        ARM 0\n"
        f"        DEFSHAPE {shape} -1 -1\n"
        f"        PT 0 {val:g} {shape}\n"
        f"      >"
    )


def make_clap_fx(
    overrides: dict[str, float],
    seed: str,
    nam_path: str = "",
    cab_a_path: str = "",
    cab_b_path: str = "",
    extra_lines: str = "",
) -> str:
    params = dict(DEFAULT_PARAMS)
    params.update(overrides)
    state = {
        "version": 2,
        "params": params,
        "nam_model_path": nam_path,
        "cab_a_ir_path": cab_a_path,
        "cab_b_ir_path": cab_b_path,
    }
    b64 = base64.b64encode(json.dumps(state, separators=(",", ":")).encode("utf-8")).decode("ascii")
    wrapped = "\n".join("          " + b64[i : i + 120] for i in range(0, len(b64), 120))
    extra = (extra_lines.rstrip("\n") + "\n") if extra_lines else ""
    return (
        "      BYPASS 0 0 0\n"
        '      <CLAP "CLAP: NamStage (Reapertips)" com.reapertips.rt-amp ""\n'
        '        CFG 4 0 0 ""\n'
        "        <STATE\n"
        f"{wrapped}\n"
        "        >\n"
        "      >\n"
        "      FLOATPOS 0 0 0 0\n"
        f"      FXID {guid(seed)}\n"
        f"{extra}"
        "      WAK 0 0"
    )


def make_js_fx(rel_path: str, display: str, slider_tokens: list[str], seed: str) -> str:
    padded = list(slider_tokens) + ["-"] * max(0, 64 - len(slider_tokens))
    line = " ".join(padded[:64])
    return (
        "      BYPASS 0 0 0\n"
        f'      <JS {rel_path} "{display}"\n'
        f"        {line}\n"
        "      >\n"
        "      FLOATPOS 0 0 0 0\n"
        f"      FXID {guid(seed)}\n"
        "      WAK 0 0"
    )


def seed_sandbox() -> str:
    if os.path.exists(SANDBOX):
        shutil.rmtree(SANDBOX)
    os.makedirs(SANDBOX, exist_ok=True)

    if os.path.exists(LICENSE_SRC):
        shutil.copy2(LICENSE_SRC, os.path.join(SANDBOX, "reaper-license.rk"))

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
        dst = os.path.join(SANDBOX, fn)
        if os.path.exists(src):
            shutil.copy2(src, dst)

    vst_arm_ini = os.path.join(SANDBOX, "reaper-vstplugins_arm64.ini")
    if os.path.exists(vst_arm_ini):
        with open(vst_arm_ini, "r", encoding="utf-8", errors="ignore") as f:
            lines = f.read().splitlines(keepends=True)
        filtered = [l for l in lines if not l.startswith("RT_Amp.vst3=")]
        with open(vst_arm_ini, "w", encoding="utf-8") as f:
            f.writelines(filtered)

    eff_dir = os.path.join(SANDBOX, "Effects", "Reapertips")
    data_dir = os.path.join(SANDBOX, "Data", "rt_mm_irs")
    os.makedirs(eff_dir, exist_ok=True)
    os.makedirs(data_dir, exist_ok=True)
    for jsfx in ("RT_Guitar_Gate.jsfx", "RT_Tight_Drive.jsfx", "RT_Cab_Loader_Dual.jsfx"):
        shutil.copy2(os.path.join(JSFX_SRC_DIR, jsfx), os.path.join(eff_dir, jsfx))
    for ir in (IR_A_NAME, IR_B_NAME):
        shutil.copy2(os.path.join(IRS_SRC_DIR, ir), os.path.join(data_dir, ir))

    cfg_ini = os.path.join(SANDBOX, "reaper.ini")
    with open(cfg_ini, "w", encoding="utf-8") as f:
        f.write(
            "[REAPER]\n"
            "audiocloseinactive=1\n"
            "audioclosestop=1\n"
            "coreaudiobs=128\n"
            "coreaudiobsuse=0\n"
            "coreaudioindevnew=EVO8\n"
            "coreaudiooutdevnew=EVO8\n"
            "coreaudiosrate=44100\n"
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


def capture_default_vst3_block(cfg_ini: str, vst_display: str, tag: str) -> str:
    probe_rpp = os.path.join(SANDBOX, f"probe_{tag}.rpp")
    probe_lua = os.path.join(SANDBOX, f"probe_{tag}.lua")
    with open(probe_rpp, "w", encoding="utf-8") as f:
        f.write(
            '<REAPER_PROJECT 0.1 "7.0" 1733400000\n'
            f'  <TRACK {guid("rtamp.probe." + tag)}\n'
            '    NAME "probe"\n'
            "  >\n"
            ">\n"
        )
    with open(probe_lua, "w", encoding="utf-8") as f:
        f.write(
            "local tr = reaper.GetTrack(0, 0)\n"
            "if tr then\n"
            f'  local idx = reaper.TrackFX_AddByName(tr, "{vst_display}", false, -1)\n'
            f'  assert(idx >= 0, "Failed to instantiate {vst_display} in REAPER")\n'
            "  reaper.Main_SaveProject(0, false)\n"
            "end\n"
            "reaper.Main_OnCommand(40004, 0)\n"
        )
    run_reaper(cfg_ini, probe_rpp, probe_lua)
    saved = open(probe_rpp, "r", encoding="utf-8").read()
    m = re.search(r"(\s*<VST [^\n]+\n(?:\s+[A-Za-z0-9+/=]+\n)*\s*>)", saved)
    assert m, f"Could not extract serialized <VST> block from {probe_rpp}"
    return m.group(1).lstrip("\n")


def extract_tone3000_amp_chunk() -> str:
    txt = open(WORKBENCH_RPP, "r", encoding="utf-8", errors="ignore").read()
    m = re.search(
        r'(<VST [^\n]*TONE3000[^\n]*"TONE3000 \[AMP\]"[^\n]*\n(?:\s+[A-Za-z0-9+/=]+\n)+\s+>)',
        txt,
    )
    assert m, f"Could not extract TONE3000 [AMP] chunk from {WORKBENCH_RPP}"
    return m.group(1)


def main() -> int:
    assert os.path.exists(REAPER_BIN), f"Missing REAPER binary at {REAPER_BIN}"
    for p in (NAM_SRC, WORKBENCH_RPP, os.path.join(IRS_SRC_DIR, IR_A_NAME), os.path.join(IRS_SRC_DIR, IR_B_NAME)):
        assert os.path.exists(p), f"Missing required reference asset: {p}"

    clap_bundle = os.path.join(UNIV_DIR, "NamStage.clap")
    vst3_bundle = os.path.join(UNIV_DIR, "NamStage.vst3")
    assert os.path.isdir(clap_bundle), f"Missing CLAP bundle: {clap_bundle}"
    assert os.path.isdir(vst3_bundle), f"Missing VST3 bundle: {vst3_bundle}"

    cfg_ini = seed_sandbox()
    in_sine = os.path.join(SANDBOX, "in_sine.wav")
    in_di = os.path.join(SANDBOX, "in_di.wav")
    in_di_10s_mono = os.path.join(SANDBOX, "in_di_10s_mono.wav")
    in_di_10s_stereo = os.path.join(SANDBOX, "in_di_10s_stereo.wav")
    write_test_sine_wav(in_sine)
    write_guitar_di_wav(in_di, duration_s=4.0, stereo_diff=False)
    write_guitar_di_wav(in_di_10s_mono, duration_s=10.0, stereo_diff=False)
    write_guitar_di_wav(in_di_10s_stereo, duration_s=10.0, stereo_diff=True)

    ir_a_path = os.path.join(IRS_SRC_DIR, IR_A_NAME)
    ir_b_path = os.path.join(IRS_SRC_DIR, IR_B_NAME)

    # 1. Scan pass
    scan_out = os.path.join(SANDBOX, "scan_dummy.wav")
    scan_rpp = os.path.join(SANDBOX, "scan.rpp")
    with open(scan_rpp, "w", encoding="utf-8") as f:
        f.write(make_rpp(scan_out, [make_track("scan_dry", "", in_sine, "scan", mainsend=1)], render_stems=0))

    print("=== [1/5] Isolated headless REAPER scan pass ===")
    run_reaper(cfg_ini, "-renderproject", scan_rpp)
    assert os.path.exists(scan_out), f"Scan render output missing: {scan_out}"

    clap_ini = os.path.join(SANDBOX, "reaper-clap-macos-aarch64.ini")
    vst_ini = os.path.join(SANDBOX, "reaper-vstplugins_arm64.ini")
    clap_ini_txt = open(clap_ini, "r", encoding="utf-8", errors="ignore").read()
    vst_ini_txt = open(vst_ini, "r", encoding="utf-8", errors="ignore").read()
    assert "NamStage.clap" in clap_ini_txt and "com.reapertips.rt-amp" in clap_ini_txt
    m = re.search(r"^NamStage\.vst3=([^\n]+)", vst_ini_txt, re.M)
    assert m and "NamStage (Reapertips)" in m.group(0)
    m_parts = re.match(r"^NamStage\.vst3=[^,]+,([0-9]+\{[0-9A-Fa-f]+),([^!\n]+)", m.group(0))
    assert m_parts
    vst_display = "VST3: " + m_parts.group(2).strip()
    vst_block = capture_default_vst3_block(cfg_ini, vst_display, "rtamp")

    # 2. Phase 1 Bypass & Gain Regression Pass
    # Note: REAPER syncs CLAP_PARAM_IS_BYPASS to the track BYPASS 0 0 0 header on load,
    # so use PARMENV 0 = 1.0 at t=0 to test RT Amp's internal DSP bypass path while REAPER calls process().
    clap_bypass_fx = make_clap_fx(
        {"bypass": 1.0, "out_gain_db": -12.0, "cab_blend": 25.0},
        "rtamp.fx.clap_bypass",
        nam_path=NAM_SRC,
        cab_a_path=ir_a_path,
        cab_b_path=ir_b_path,
        extra_lines=parmenv(0, 0, 1, 1.0, 1, "rtamp.env.cb0"),
    )
    clap_m6_fx = make_clap_fx(
        {
            "bypass": 0.0,
            "out_gain_db": -6.0,
            "gate_enable": 0.0,
            "drive_enable": 0.0,
            "amp_enable": 0.0,
            "cab_enable": 0.0,
        },
        "rtamp.fx.clap_m6",
    )
    # VST3 parameter indices: 0=Bypass, 1=Out (-24..+24 -> +6 dB is 0.625), 2=GateEnable, 7=DriveEnable, 14=AmpEnable, 21=CabEnable
    vst3_p6_fx = (
        "      BYPASS 0 0 0\n"
        f"{vst_block}\n"
        "      FLOATPOS 0 0 0 0\n"
        f"      FXID {guid('rtamp.fx.vst3_p6')}\n"
        + parmenv(0, 0, 1, 0.0, 1, "rtamp.env.vp0") + "\n"
        + parmenv(1, 0, 1, 0.625, 0, "rtamp.env.vp1") + "\n"
        + parmenv(2, 0, 1, 0.0, 1, "rtamp.env.vp2") + "\n"
        + parmenv(7, 0, 1, 0.0, 1, "rtamp.env.vp7") + "\n"
        + parmenv(14, 0, 1, 0.0, 1, "rtamp.env.vp14") + "\n"
        + parmenv(21, 0, 1, 0.0, 1, "rtamp.env.vp21") + "\n"
        "      WAK 0 0"
    )

    stems_dir = os.path.join(SANDBOX, "stems_reg")
    os.makedirs(stems_dir, exist_ok=True)
    reg_rpp = os.path.join(SANDBOX, "verify_reg.rpp")
    with open(reg_rpp, "w", encoding="utf-8") as f:
        f.write(
            make_rpp(
                os.path.join(stems_dir, "stem.wav"),
                [
                    make_track("01_dry_ref", "", in_sine, "r1"),
                    make_track("02_clap_bypass", clap_bypass_fx, in_sine, "r2"),
                    make_track("03_clap_m6", clap_m6_fx, in_sine, "r3"),
                    make_track("04_vst3_p6", vst3_p6_fx, in_sine, "r4"),
                ],
                render_len_s=2.0,
                render_stems=3,
            )
        )

    print("=== [2/5] Phase 1 Bypass & Gain Regression Pass ===")
    run_reaper(cfg_ini, "-renderproject", reg_rpp)
    reg_files = sorted(f for f in os.listdir(stems_dir) if f.endswith(".wav"))
    assert len(reg_files) == 4
    p_dry, p_byp, p_m6, p_p6 = [os.path.join(stems_dir, f) for f in reg_files]
    rms_dry, rms_m6, rms_p6 = rms_db(p_dry), rms_db(p_m6), rms_db(p_p6)
    # Check internal CLAP_PARAM_IS_BYPASS null after REAPER's initial automation pre-roll (6144 samples = 128ms)
    fa_b = read_frames_f(p_dry)[6144:]
    fb_b = read_frames_f(p_byp)[6144:]
    ss_b = sum((a[0] - b[0]) ** 2 + (a[1] - b[1]) ** 2 for a, b in zip(fa_b, fb_b))
    null_byp = 10.0 * math.log10(ss_b / max(1, 2 * len(fa_b)) + 1e-24)
    delta_m6, delta_p6 = rms_m6 - rms_dry, rms_p6 - rms_dry
    print(f"  clap_bypass null vs dry (steady-state): {null_byp:.2f} dB (req <= -120.0 dB)")
    print(f"  clap_m6 delta: {delta_m6:+.3f} dB (req -6.00 +/- 0.05 dB)")
    print(f"  vst3_p6 delta: {delta_p6:+.3f} dB (req +6.00 +/- 0.05 dB)")
    assert null_byp <= -120.0
    assert abs(delta_m6 - (-6.0)) <= 0.05
    assert abs(delta_p6 - 6.0) <= 0.05

    # 3. JSFX A/B Parity Pass
    all_off = {"gate_enable": 0.0, "drive_enable": 0.0, "amp_enable": 0.0, "cab_enable": 0.0}
    ab_tracks = [
        # Gate Natural
        make_track(
            "01_gate_nat_rt",
            make_clap_fx({**all_off, "gate_enable": 1.0, "gate_threshold_db": -58.5, "gate_release_ms": 45.0, "gate_range_db": -85.0, "gate_response": 0.0}, "ab.gn.rt"),
            in_di, "ab1", length_s=4.0,
        ),
        make_track(
            "02_gate_nat_js",
            make_js_fx("Reapertips/RT_Guitar_Gate.jsfx", "RT Guitar Gate", ["-58.5", "45", "-85", "0"], "ab.gn.js"),
            in_di, "ab2", length_s=4.0,
        ),
        # Gate Tight
        make_track(
            "03_gate_tight_rt",
            make_clap_fx({**all_off, "gate_enable": 1.0, "gate_threshold_db": -55.0, "gate_release_ms": 30.0, "gate_range_db": -80.0, "gate_response": 1.0}, "ab.gt.rt"),
            in_di, "ab3", length_s=4.0,
        ),
        make_track(
            "04_gate_tight_js",
            make_js_fx("Reapertips/RT_Guitar_Gate.jsfx", "RT Guitar Gate", ["-55", "30", "-80", "1"], "ab.gt.js"),
            in_di, "ab4", length_s=4.0,
        ),
        # TightDrive Mode 0 (Tight 808 JSFX Parity)
        make_track(
            "05_drive_rt",
            make_clap_fx({**all_off, "drive_enable": 1.0, "drive_amount": 25.0, "drive_tone": 80.0, "drive_attack": 1.0, "drive_level_db": 5.0, "drive_bright_db": 1.5, "drive_mode": 0.0}, "ab.dr.rt"),
            in_di, "ab5", length_s=4.0,
        ),
        make_track(
            "06_drive_js",
            make_js_fx("Reapertips/RT_Tight_Drive.jsfx", "RT Tight Drive", ["25", "80", "5", "1", "0", "1.5"], "ab.dr.js"),
            in_di, "ab6", length_s=4.0,
        ),
        # DualCab Normal
        make_track(
            "07_cab_norm_rt",
            make_clap_fx({**all_off, "cab_enable": 1.0, "cab_blend": 25.0, "cab_low_cut_hz": 85.0, "cab_hi_cut_hz": 12000.0, "cab_phase_b": 0.0}, "ab.cn.rt", cab_a_path=ir_a_path, cab_b_path=ir_b_path),
            in_di, "ab7", length_s=4.0,
        ),
        make_track(
            "08_cab_norm_js",
            make_js_fx("Reapertips/RT_Cab_Loader_Dual.jsfx", "RT Cab Loader Dual", [f'"{IR_A_NAME}"', f'"{IR_B_NAME}"', "25", "0", "85", "12000", "0"], "ab.cn.js"),
            in_di, "ab8", length_s=4.0,
        ),
        # DualCab Phase B Invert
        make_track(
            "09_cab_inv_rt",
            make_clap_fx({**all_off, "cab_enable": 1.0, "cab_blend": 40.0, "cab_low_cut_hz": 85.0, "cab_hi_cut_hz": 12000.0, "cab_phase_b": 1.0}, "ab.ci.rt", cab_a_path=ir_a_path, cab_b_path=ir_b_path),
            in_di, "ab9", length_s=4.0,
        ),
        make_track(
            "10_cab_inv_js",
            make_js_fx("Reapertips/RT_Cab_Loader_Dual.jsfx", "RT Cab Loader Dual", [f'"{IR_A_NAME}"', f'"{IR_B_NAME}"', "40", "0", "85", "12000", "1"], "ab.ci.js"),
            in_di, "ab10", length_s=4.0,
        ),
    ]

    ab_dir = os.path.join(SANDBOX, "stems_ab")
    os.makedirs(ab_dir, exist_ok=True)
    ab_rpp = os.path.join(SANDBOX, "verify_ab.rpp")
    with open(ab_rpp, "w", encoding="utf-8") as f:
        f.write(make_rpp(os.path.join(ab_dir, "stem.wav"), ab_tracks, render_len_s=4.0, render_stems=3))

    print("=== [3/5] Headless REAPER JSFX A/B Parity Pass ===")
    run_reaper(cfg_ini, "-renderproject", ab_rpp)
    ab_files = sorted(f for f in os.listdir(ab_dir) if f.endswith(".wav"))
    assert len(ab_files) == 10, f"Expected 10 A/B stems, got {ab_files}"

    pairs = [
        ("Gate Natural", 0, 1),
        ("Gate Tight", 2, 3),
        ("TightDrive 808", 4, 5),
        ("DualCab Normal", 6, 7),
        ("DualCab Phase B Invert", 8, 9),
    ]
    for label, idx_a, idx_b in pairs:
        pa = os.path.join(ab_dir, ab_files[idx_a])
        pb = os.path.join(ab_dir, ab_files[idx_b])
        ra = rms_db(pa)
        rb = rms_db(pb)
        n_db = null_rms_db(pa, pb)
        print(f"  {label:24s} | RT={ra:+.2f} dBFS | JSFX={rb:+.2f} dBFS | null={n_db:.2f} dB (req <= -60.0 dB)")
        assert ra > -45.0, f"{label} produced near-silent audio"
        assert n_db <= -60.0, f"{label} JSFX parity null failed: {n_db:.2f} dB"

    # 4. 6-Track 10-Second Offline CPU Benchmark
    print("=== [4/5] 6-Track 10s Headless REAPER CPU Benchmark ===")
    t3k_chunk = extract_tone3000_amp_chunk()
    amped_chunk = capture_default_vst3_block(cfg_ini, "VST3: Amped - Roots (ML Sound Lab)", "amped")

    def bench_case(tag: str, tracks_fn) -> float:
        out_wav = os.path.join(SANDBOX, f"bench_{tag}.wav")
        rpp_path = os.path.join(SANDBOX, f"bench_{tag}.rpp")
        with open(rpp_path, "w", encoding="utf-8") as f:
            f.write(make_rpp(out_wav, tracks_fn(), render_len_s=10.0, render_stems=0))
        run_reaper(cfg_ini, "-renderproject", rpp_path)  # warmup
        t1 = run_reaper(cfg_ini, "-renderproject", rpp_path)
        t2 = run_reaper(cfg_ini, "-renderproject", rpp_path)
        return 0.5 * (t1 + t2)

    t_dry = bench_case(
        "dry",
        lambda: [make_track(f"dry_{i}", "", in_di_10s_mono, f"bd{i}", length_s=10.0, mainsend=1) for i in range(6)],
    )
    t_rt_mono = bench_case(
        "rt_mono",
        lambda: [
            make_track(
                f"rt_m_{i}",
                make_clap_fx(
                    {"drive_amount": 20.0, "cab_blend": 25.0, "cab_low_cut_hz": 85.0},
                    f"bm{i}",
                    nam_path=NAM_SRC,
                    cab_a_path=ir_a_path,
                    cab_b_path=ir_b_path,
                ),
                in_di_10s_mono,
                f"bm{i}",
                length_s=10.0,
                mainsend=1,
            )
            for i in range(6)
        ],
    )
    t_rt_stereo = bench_case(
        "rt_stereo",
        lambda: [
            make_track(
                f"rt_s_{i}",
                make_clap_fx(
                    {"input_mode": 1.0, "drive_amount": 20.0, "cab_blend": 25.0, "cab_low_cut_hz": 85.0},
                    f"bs{i}",
                    nam_path=NAM_SRC,
                    cab_a_path=ir_a_path,
                    cab_b_path=ir_b_path,
                ),
                in_di_10s_stereo,
                f"bs{i}",
                length_s=10.0,
                mainsend=1,
            )
            for i in range(6)
        ],
    )
    t_t3k = bench_case(
        "t3k_jsfx",
        lambda: [
            make_track(
                f"t3k_{i}",
                "\n".join(
                    [
                        make_js_fx("Reapertips/RT_Guitar_Gate.jsfx", "RT Guitar Gate", ["-58.5", "45", "-85", "0"], f"btg{i}"),
                        make_js_fx("Reapertips/RT_Tight_Drive.jsfx", "RT Tight Drive", ["20", "80", "5", "1", "0", "1.5"], f"btd{i}"),
                        "      BYPASS 0 0 0\n      " + t3k_chunk.replace("\n", "\n      ") + f"\n      FLOATPOS 0 0 0 0\n      FXID {guid(f'bta{i}')}\n      WAK 0 0",
                        make_js_fx("Reapertips/RT_Cab_Loader_Dual.jsfx", "RT Cab Loader Dual", [f'"{IR_A_NAME}"', f'"{IR_B_NAME}"', "25", "0", "85", "20000", "0"], f"btc{i}"),
                    ]
                ),
                in_di_10s_mono,
                f"bt{i}",
                length_s=10.0,
                mainsend=1,
            )
            for i in range(6)
        ],
    )
    t_amped = bench_case(
        "amped",
        lambda: [
            make_track(
                f"amp_{i}",
                f"      BYPASS 0 0 0\n{amped_chunk}\n      FLOATPOS 0 0 0 0\n      FXID {guid(f'ba{i}')}\n      WAK 0 0",
                in_di_10s_mono,
                f"ba{i}",
                length_s=10.0,
                mainsend=1,
            )
            for i in range(6)
        ],
    )

    print(f"  Dry 6x10s baseline: {t_dry:.3f}s")
    print(f"  {'Suite / Chain (6x 10s)':26s} | {'Wall (s)':>8s} | {'Net DSP (s)':>11s} | {'Speedup':>9s} | {'Eff/Inst':>9s}")
    print("  " + "-" * 74)
    for name, raw_t in [
        ("RT Amp (Mono Auto-Detect)", t_rt_mono),
        ("RT Amp (Stereo L!=R)", t_rt_stereo),
        ("TONE3000 + JSFX Chain", t_t3k),
        ("Amped - Roots", t_amped),
    ]:
        net = max(0.01, raw_t - t_dry)
        speedup = 10.0 / net
        eff_pct = (net / 60.0) * 100.0
        print(f"  {name:26s} | {raw_t:8.3f} | {net:11.3f} | {speedup:7.2f}x | {eff_pct:8.2f}%")

    assert t_rt_mono < t_rt_stereo, (
        f"Expected RT Amp Mono ({t_rt_mono:.3f}s) < Stereo ({t_rt_stereo:.3f}s)"
    )
    assert (t_rt_mono - t_dry) < 10.0, "RT Amp Mono slower than realtime!"

    # 5. Phase 3: 6-Track .RPP Save & Fresh-Process Reload (CLAP + VST3)
    print("=== [5/5] Phase 3 .RPP Save & Reload Audio-Null + 59-Param Recall Gate ===")
    p3_dir = os.path.join(SANDBOX, "phase3_recall")
    stems_warmup1_dir = os.path.join(p3_dir, "stems_warmup1")
    stems_warmup2_dir = os.path.join(p3_dir, "stems_warmup2")
    stems_before_dir = os.path.join(p3_dir, "stems_before")
    stems_after_dir = os.path.join(p3_dir, "stems_after")
    for d in (stems_warmup1_dir, stems_warmup2_dir, stems_before_dir, stems_after_dir):
        os.makedirs(d, exist_ok=True)

    in_di_2s_mono = os.path.join(p3_dir, "in_di_2s_mono.wav")
    in_di_2s_stereo = os.path.join(p3_dir, "in_di_2s_stereo.wav")
    write_guitar_di_wav(in_di_2s_mono, duration_s=2.0, stereo_diff=False)
    write_guitar_di_wav(in_di_2s_stereo, duration_s=2.0, stereo_diff=True)

    p3_rpp = os.path.join(p3_dir, "phase3_session.rpp")
    p3_tracks = [
        make_track("01_clap_dist_mod", "", in_di_2s_mono, "p3t1", length_s=2.0),
        make_track("02_clap_lead_stereo", "", in_di_2s_stereo, "p3t2", length_s=2.0),
        make_track("03_clap_crunch_swap", "", in_di_2s_mono, "p3t3", length_s=2.0),
        make_track("04_clap_clean_stereo", "", in_di_2s_stereo, "p3t4", length_s=2.0),
        make_track("05_vst3_preset_mod", "", in_di_2s_mono, "p3t5", length_s=2.0),
        make_track("06_vst3_stereo_mod", "", in_di_2s_stereo, "p3t6", length_s=2.0),
    ]
    with open(p3_rpp, "w", encoding="utf-8") as f:
        f.write(
            make_rpp(
                os.path.join(stems_warmup1_dir, "stem.wav"),
                p3_tracks,
                render_len_s=2.0,
                render_stems=3,
            )
        )

    params_before_path = os.path.join(p3_dir, "params_before.json")
    params_after_path = os.path.join(p3_dir, "params_after.json")
    lua_err_path = os.path.join(p3_dir, "lua_error.txt")
    lua_a = os.path.join(p3_dir, "session_a.lua")
    lua_b = os.path.join(p3_dir, "session_b.lua")

    lua_dump_fn = f"""
local function run_safe(fn)
  local ok, err = xpcall(fn, debug.traceback)
  if not ok then
    local fh = io.open("{lua_err_path}", "w")
    if fh then
      fh:write(tostring(err) .. "\\n")
      fh:close()
    end
    reaper.Main_SaveProject(0, false)
    reaper.Main_OnCommand(40004, 0) -- Quit REAPER immediately on script error
  end
end

local function dump_params(out_path)
  local rows = {{}}
  local n_tr = reaper.CountTracks(0)
  for ti = 0, n_tr - 1 do
    local tr = reaper.GetTrack(0, ti)
    local _, tname = reaper.GetTrackName(tr)
    local np = reaper.TrackFX_GetNumParams(tr, 0)
    local vals = {{}}
    for pi = 0, np - 1 do
      local v = reaper.TrackFX_GetParamNormalized(tr, 0, pi)
      vals[#vals + 1] = string.format("%.9g", v)
    end
    local _, pname = reaper.TrackFX_GetPreset(tr, 0)
    local _, pcount = reaper.TrackFX_GetPresetIndex(tr, 0)
    rows[#rows + 1] = string.format('  {{"track":"%s","preset":"%s","preset_count":%d,"num_params":%d,"norm":[%s]}}',
      tname, (pname or ""):gsub('"', '\\\\"'), pcount or 0, np, table.concat(vals, ","))
  end
  local fh = assert(io.open(out_path, "w"))
  fh:write("[\\n" .. table.concat(rows, ",\\n") .. "\\n]\\n")
  fh:close()
end
"""

    with open(lua_a, "w", encoding="utf-8") as f:
        f.write(
            lua_dump_fn
            + f"""
local vst_disp = "{vst_display}"
local clap_disp = "CLAP: NamStage (Reapertips)"

local function set_norm(tr, p_idx, norm)
  reaper.TrackFX_SetParamNormalized(tr, 0, p_idx, norm)
end

local function set_stepped(tr, p_idx, idx_val, max_idx)
  reaper.TrackFX_SetParamNormalized(tr, 0, p_idx, idx_val / max_idx)
end

-- Instantiate CLAP on tracks 0..3 and VST3 on tracks 4..5
run_safe(function()
  for ti = 0, 5 do
    local tr = reaper.GetTrack(0, ti)
    assert(tr ~= nil, "Missing track " .. ti)
    local fx_name = (ti < 4) and clap_disp or vst_disp
    local fx = reaper.TrackFX_AddByName(tr, fx_name, false, -1)
    assert(fx == 0, "Failed to add " .. fx_name .. " on track " .. ti)
    local np = reaper.TrackFX_GetNumParams(tr, 0)
    assert(np >= 65, "Expected >= 65 params, got " .. np .. " on track " .. ti)
  end
end)
if io.open("{lua_err_path}", "r") then return end

local ticks = 0
local function step_setup()
  ticks = ticks + 1
  if ticks == 4 then
    -- Track 4 (VST3): first instance kicks off clap-wrapper async crawl
    local t4 = reaper.GetTrack(0, 4)
    local _, pcount4 = reaper.TrackFX_GetPresetIndex(t4, 0)
    if pcount4 >= 16 then
      reaper.TrackFX_SetPresetByIndex(t4, 0, 1) -- [DIST] SLO100 Modern Metal
    end

    -- Track 5 (VST3): verify ProgramList bridge exposed all 16 CLAP factory presets
    local t5 = reaper.GetTrack(0, 5)
    local _, pcount5 = reaper.TrackFX_GetPresetIndex(t5, 0)
    assert(pcount5 >= 16, "Expected >= 16 VST3 presets on track 5, got " .. tostring(pcount5))
    reaper.TrackFX_SetPresetByIndex(t5, 0, 14) -- [LEAD] 5153 Ambient Solo
    -- Pump VST3 ProgramList change through process() so onIdle executes CLAP_EXT_PRESET_LOAD
    reaper.Main_OnCommand(42230, 0)
  elseif ticks == 10 then
    -- Confirm Track 5 actually loaded [LEAD] 5153 Ambient Solo (Delay + Reverb active)
    local t5 = reaper.GetTrack(0, 5)
    assert(reaper.TrackFX_GetParamNormalized(t5, 0, 26) > 0.5, "Track 5 preset #14 did not enable Delay")
    assert(reaper.TrackFX_GetParamNormalized(t5, 0, 32) > 0.5, "Track 5 preset #14 did not enable Reverb")

    -- Track 0 (CLAP): DIST Rhythm 1 + modified Drive, Mid, Cab Blend, Amp Model 0 (SLO100)
    local t0 = reaper.GetTrack(0, 0)
    set_stepped(t0, 38, 0, 19)   -- Amp Model 0: Soldano SLO100 Ch3
    set_norm(t0, 8, 0.25)        -- Drive 25%
    set_norm(t0, 17, 0.62)       -- Amp Mid 6.2
    set_norm(t0, 22, 0.60)       -- Cab Blend 60%

    -- Track 1 (CLAP): LEAD Lead #3 settings (Stereo L!=R, Delay Ping-Pong + Lush Hall active)
    local t1 = reaper.GetTrack(0, 1)
    set_stepped(t1, 38, 15, 19)  -- lead_05: H&K TriAmp Mk2 Ch6 Liquid
    set_stepped(t1, 39, 13, 14)  -- 38 Cutting V30
    set_stepped(t1, 40, 12, 14)  -- 37 Liquid Vocal
    set_stepped(t1, 22, 55, 100) -- Blend 55%
    set_norm(t1, 26, 1.0)        -- Delay Enable On
    set_norm(t1, 27, 0.28)       -- Delay Mix 28%
    set_norm(t1, 31, 1.0)        -- Delay Ping-Pong On
    set_norm(t1, 32, 1.0)        -- Reverb Enable On
    set_norm(t1, 33, 0.24)       -- Reverb Mix 24%

    -- Track 2 (CLAP): CRUNCH custom swap (JCM800 + Brit G65 + Greenback SM57 A)
    local t2 = reaper.GetTrack(0, 2)
    set_stepped(t2, 38, 6, 19)   -- crunch_02: Marshall JCM800
    set_stepped(t2, 39, 10, 14)  -- 35 Brit G65 Greenback
    set_stepped(t2, 40, 4, 14)   -- 26 Greenback SM57 A
    set_norm(t2, 7, 0.0)         -- Drive Bypassed
    set_norm(t2, 22, 0.35)       -- Cab Blend 35%
    set_norm(t2, 32, 1.0)        -- Reverb Enable On

    -- Track 3 (CLAP): CLEAN Crystal JC-120 + modified Reverb Decay & Out Gain
    local t3 = reaper.GetTrack(0, 3)
    set_stepped(t3, 38, 16, 19)  -- clean_01: Roland JC-120
    set_stepped(t3, 39, 14, 14)  -- 39 Clean Open Studio
    set_stepped(t3, 40, 3, 14)   -- 18 Studio A
    set_norm(t3, 2, 0.0)         -- Gate Off
    set_norm(t3, 7, 0.0)         -- Drive Off
    set_norm(t3, 1, (2.0 + 18.0) / 30.0) -- Out +2.0 dB
    set_norm(t3, 26, 1.0)        -- Delay On
    set_norm(t3, 32, 1.0)        -- Reverb On
    set_norm(t3, 35, (3.4 - 0.2) / 5.8)  -- Reverb Decay 3.4s

    -- Track 4 (VST3): custom model/IR/drive/blend
    local t4 = reaper.GetTrack(0, 4)
    set_stepped(t4, 38, 3, 19)   -- dist_04: Diezel Herbert Ch4
    set_stepped(t4, 39, 8, 14)   -- 33 Djent Cut
    set_norm(t4, 8, 0.15)        -- Drive 15%
    set_norm(t4, 22, 0.40)       -- Cab Blend 40%

    -- Track 5 (VST3): custom model + delay/pingpong/reverb + out +1.5 dB
    set_stepped(t5, 38, 13, 19)  -- lead_02: EVH 5150 III Singing
    set_norm(t5, 26, 1.0)        -- Delay On
    set_norm(t5, 31, 1.0)        -- Ping-Pong On
    set_norm(t5, 32, 1.0)        -- Reverb On
    set_norm(t5, 1, (1.5 + 18.0) / 30.0) -- Out +1.5 dB

    -- Flush all CLAP + VST3 parameter edits through process() and pump main-thread idle swaps.
    -- REAPER v7 GetSetProjectInfo_String("RENDER_FILE", ...) sets the output folder when RENDER_PATTERN is set.
    reaper.GetSetProjectInfo_String(0, "RENDER_FILE", "{stems_warmup2_dir}", true)
    reaper.Main_OnCommand(42230, 0)
  elseif ticks >= 18 then
    -- After on_main_thread has finished loading every swapped NAM & IR, save flushed state & render
    reaper.GetSetProjectInfo_String(0, "RENDER_FILE", "{stems_before_dir}", true)
    dump_params("{params_before_path}")
    reaper.MarkProjectDirty(0)
    reaper.Main_SaveProject(0, false)
    reaper.Main_OnCommand(42230, 0) -- Render clean stems_before from t=0
    reaper.Main_OnCommand(40004, 0) -- Quit REAPER
    return
  end
  reaper.defer(function() run_safe(step_setup) end)
end

run_safe(function()
  reaper.defer(function() run_safe(step_setup) end)
end)
"""
        )

    with open(lua_b, "w", encoding="utf-8") as f:
        f.write(
            lua_dump_fn
            + f"""
local ticks = 0
local function step_reload()
  ticks = ticks + 1
  if ticks == 1 then
    reaper.Main_OnCommand(40101, 0) -- Set all media online
  elseif ticks >= 16 then
    dump_params("{params_after_path}")
    reaper.Main_OnCommand(42230, 0) -- Render project using most recent settings
    reaper.Main_OnCommand(40004, 0) -- Quit REAPER
    return
  end
  reaper.defer(function() run_safe(step_reload) end)
end

run_safe(function()
  reaper.defer(function() run_safe(step_reload) end)
end)
"""
        )

    if os.path.exists(lua_err_path):
        os.remove(lua_err_path)

    print("  Session A: configuring 6 tracks (CLAP + VST3), saving .RPP & rendering...")
    run_reaper(cfg_ini, p3_rpp, lua_a)
    assert not os.path.exists(lua_err_path), f"Session A Lua error:\n{open(lua_err_path).read()}"

    # Point RENDER_FILE to stems_after/ without altering any track or FX chunk
    saved_txt = open(p3_rpp, "r", encoding="utf-8").read()
    old_rf = f'RENDER_FILE "{os.path.join(stems_before_dir, "stem.wav")}"'
    new_rf = f'RENDER_FILE "{os.path.join(stems_after_dir, "stem.wav")}"'
    assert old_rf in saved_txt, "Saved .RPP missing expected RENDER_FILE line"
    with open(p3_rpp, "w", encoding="utf-8") as f:
        f.write(saved_txt.replace(old_rf, new_rf, 1))

    print("  Session B: reloading saved .RPP in fresh REAPER process & rendering...")
    run_reaper(cfg_ini, p3_rpp, lua_b)
    assert not os.path.exists(lua_err_path), f"Session B Lua error:\n{open(lua_err_path).read()}"

    pb = json.load(open(params_before_path, "r", encoding="utf-8"))
    pa = json.load(open(params_after_path, "r", encoding="utf-8"))
    assert len(pb) == 6 and len(pa) == 6, f"Expected 6 track param rows, got {len(pb)} vs {len(pa)}"
    assert pb[5]["preset_count"] >= 16, f"Expected >= 16 VST3 ProgramList presets on track 5, got {pb[5]['preset_count']}"

    # Anti-vacuity checks: confirm all 6 tracks actually flushed distinct customized settings
    assert abs(pb[0]["norm"][8] - 0.25) < 0.01 and abs(pb[0]["norm"][38] - 0.0) < 0.01, f"Track 0 not flushed: {pb[0]['norm'][:41]}"
    assert abs(pb[1]["norm"][38] - (15.0 / 19.0)) < 0.01 and pb[1]["norm"][26] > 0.5, f"Track 1 not flushed: {pb[1]['norm'][:41]}"
    assert abs(pb[2]["norm"][38] - (6.0 / 19.0)) < 0.01 and pb[2]["norm"][7] < 0.5, f"Track 2 not flushed: {pb[2]['norm'][:41]}"
    assert abs(pb[3]["norm"][38] - (16.0 / 19.0)) < 0.01 and pb[3]["norm"][2] < 0.5, f"Track 3 not flushed: {pb[3]['norm'][:41]}"
    assert abs(pb[4]["norm"][8] - 0.15) < 0.01 and abs(pb[4]["norm"][38] - (3.0 / 19.0)) < 0.01, f"Track 4 not flushed: {pb[4]['norm'][:41]}"
    assert abs(pb[5]["norm"][38] - (13.0 / 19.0)) < 0.01 and pb[5]["norm"][26] > 0.5, f"Track 5 not flushed: {pb[5]['norm'][:41]}"

    max_param_diff = 0.0
    for ti in range(6):
        assert pb[ti]["track"] == pa[ti]["track"]
        assert len(pb[ti]["norm"]) >= 59 and len(pb[ti]["norm"]) == len(pa[ti]["norm"])
        for pi in range(59):
            vb = pb[ti]["norm"][pi]
            va = pa[ti]["norm"][pi]
            diff = abs(vb - va)
            max_param_diff = max(max_param_diff, diff)
            assert diff <= 1e-6, (
                f"Param mismatch on track {pb[ti]['track']} param {pi}: before={vb} after={va}"
            )
    print(f"  Preset counts (REAPER): CLAP={pb[0]['preset_count']}, VST3 t4={pb[4]['preset_count']} / t5={pb[5]['preset_count']} (t5 preset='{pb[5]['preset']}')")
    print(f"  59-param recall across all 6 tracks (CLAP + VST3): max_diff = {max_param_diff:.2e} (req <= 1e-6)")

    stems_before = sorted(f for f in os.listdir(stems_before_dir) if f.endswith(".wav"))
    stems_after = sorted(f for f in os.listdir(stems_after_dir) if f.endswith(".wav"))
    assert len(stems_before) == 6 and len(stems_after) == 6, (
        f"Expected 6 stems before & after, got {stems_before} vs {stems_after}"
    )

    for fn_b, fn_a in zip(stems_before, stems_after):
        p_b = os.path.join(stems_before_dir, fn_b)
        p_a = os.path.join(stems_after_dir, fn_a)
        r_b = rms_db(p_b)
        r_a = rms_db(p_a)
        n_db = null_rms_db(p_b, p_a)
        print(f"  {fn_b:32s} | before={r_b:+.2f} dBFS | after={r_a:+.2f} dBFS | null={n_db:.2f} dB (req <= -120.0 dB)")
        assert r_b > -45.0 and r_a > -45.0, f"{fn_b} rendered near silence!"
        assert n_db <= -120.0, f"{fn_b} reload audio null failed: {n_db:.2f} dB"

    print("Headless REAPER Phase 3 Verification PASSED!")
    return 0


if __name__ == "__main__":
    sys.exit(main())
