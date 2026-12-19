#!/usr/bin/env python3
"""
Packs the commercial-safe (MIT / CC0 1.0) factory NAM models (38 unique files
covering 45 amp presets) and 32 cabinet IRs (08..39) into:
  - assets/factory_assets.bin      (compact little-endian binary pack)
  - src/assets/FactoryAssetTables.inl (generated C++ metadata tables)
  - assets/ASSETS_LICENSES.md      (complete SHA256 + license provenance)
"""

from __future__ import annotations

import cmath
import hashlib
import json
import math
import os
import re
import statistics
import struct
import sys
import wave

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
REPO_ROOT = os.path.dirname(SCRIPT_DIR)

TEMPLATE_ROOT = os.environ.get(
    "NAMSTAGE_TEMPLATE_ROOT",
    os.path.join(os.path.dirname(REPO_ROOT), "Modern Songwriting Template"),
)
WORKBENCH_JSON = os.path.join(TEMPLATE_ROOT, "_claude/tone_audition/workbench_presets.json")
NAM_DIR = os.path.join(TEMPLATE_ROOT, "_claude/tone_audition/nam")
SOURCE_NAMS_DIR = os.path.join(REPO_ROOT, "assets/source_nams")
IR_08_PATH = os.path.join(TEMPLATE_ROOT, "pkg_staging/Data/rt_mm_irs/08_RT_Guitar_Cab_IR.wav")
IR_09_39_DIR = os.path.join(TEMPLATE_ROOT, "_claude/tone_audition/irs/rt_mm_cabs")

OUT_BIN = os.path.join(REPO_ROOT, "assets/factory_assets.bin")
OUT_INL = os.path.join(REPO_ROOT, "src/assets/FactoryAssetTables.inl")
OUT_LIC = os.path.join(REPO_ROOT, "assets/ASSETS_LICENSES.md")


# Curated v0.9 flagships: 20 distinct MIT amps across Dist (6), Crunch (6), Lead (4), Clean (4)
CURATED_AMP_IDS = (
    "dist_01",
    "dist_02",
    "dist_03",
    "dist_04",
    "dist_07",
    "dist_12",
    "crunch_02",
    "crunch_03",
    "crunch_07",
    "crunch_10",
    "crunch_11",
    "crunch_14",
    "lead_01",
    "lead_02",
    "lead_03",
    "lead_05",
    "clean_01",
    "clean_02",
    "clean_03",
    "clean_04",
)
CURATED_AMP_SET = set(CURATED_AMP_IDS)

# Trademark-safe display names for curated amps (keyed by internal ID)
SAFE_AMP_NAMES = {
    "dist_01": "Solo 100 Lead",
    "dist_02": "5153 High Gain",
    "dist_03": "Herb 180 Ch3",
    "dist_04": "Herb 180 Ch4",
    "dist_07": "Deliv 120 Ch4",
    "dist_12": "Tri-Lead Mk2 Ch5",
    "crunch_02": "Brit 800",
    "crunch_03": "Brit 2203 Ch2",
    "crunch_07": "Citrus 120 Ch2",
    "crunch_10": "Chime 10",
    "crunch_11": "Boutique ODS",
    "crunch_14": "Sunset Drive Ch2",
    "lead_01": "Solo 100 Liquid",
    "lead_02": "5153 Singing",
    "lead_03": "Herb 180 Smooth",
    "lead_05": "Tri-Lead Mk2 Ch6 Liquid",
    "clean_01": "Stereo Jazz 120",
    "clean_02": "US Deluxe Clean",
    "clean_03": "Sunset Clean Ch1",
    "clean_04": "Herb 180 Clean",
}

# Trademark-safe display names for curated IRs (keyed by internal ID)
SAFE_IR_NAMES = {
    "ir_09_cab_celestion_g12_vintage": "Brit G12 Vintage",
    "ir_12_cab_marshall_4x12_royer": "Brit 4x12 Ribbon",
    "ir_26_cab_emerald_greenback_sm57_a": "Green 25W 57 A",
    "ir_30_rt_mixready_metal_tight_v30_dv77": "Metal Tight V30 77",
    "ir_31_rt_mixready_metal_modern_mesa_57": "Metal Modern OS 57",
    "ir_32_rt_mixready_metal_dark_royer_v30": "Metal Dark Ribbon V30",
    "ir_35_rt_mixready_crunch_brit_g65_greenback": "Crunch Brit G65 Green",
}

# Curated v0.9 mix-ready cabinet IRs (15 total: 5 studio/vintage + 10 RT Mix-Ready)
CURATED_IR_FILENAMES = (
    "09_Cab_Celestion_G12_Vintage.wav",
    "12_Cab_Marshall_4x12_Royer.wav",
    "15_Cab_VoLum_G12_Studio.wav",
    "18_Cab_T3K_Studio_A.wav",
    "26_Cab_Emerald_Greenback_SM57_A.wav",
    "30_RT_MixReady_Metal_Tight_V30_DV77.wav",
    "31_RT_MixReady_Metal_Modern_Mesa_57.wav",
    "32_RT_MixReady_Metal_Dark_Royer_V30.wav",
    "33_RT_MixReady_Metal_Djent_Cut.wav",
    "34_RT_MixReady_Metal_Massive_Wall.wav",
    "35_RT_MixReady_Crunch_Brit_G65_Greenback.wav",
    "36_RT_MixReady_Crunch_Warm_Studio.wav",
    "37_RT_MixReady_Lead_Liquid_Vocal.wav",
    "38_RT_MixReady_Lead_Cutting_V30.wav",
    "39_RT_MixReady_Clean_Open_Studio.wav",
)
CURATED_IR_SET = set(CURATED_IR_FILENAMES)

LEGACY_IR_FALLBACK = {
    "ir_08_rt_guitar_cab_ir": "ir_30_rt_mixready_metal_tight_v30_dv77",
    "ir_10_cab_eminence_governor": "ir_31_rt_mixready_metal_modern_mesa_57",
    "ir_11_cab_mesa_4x12_os": "ir_31_rt_mixready_metal_modern_mesa_57",
    "ir_13_cab_classic_balanced": "ir_36_rt_mixready_crunch_warm_studio",
    "ir_14_cab_classic_bright_sm57": "ir_38_rt_mixready_lead_cutting_v30",
    "ir_16_cab_volum_g65_vintage": "ir_35_rt_mixready_crunch_brit_g65_greenback",
    "ir_17_cab_volum_v30_studio": "ir_38_rt_mixready_lead_cutting_v30",
    "ir_19_cab_t3k_studio_b": "ir_18_cab_t3k_studio_a",
    "ir_20_cab_jester_dv77_tight_bright": "ir_30_rt_mixready_metal_tight_v30_dv77",
    "ir_21_cab_jester_dv77_tight_dark": "ir_32_rt_mixready_metal_dark_royer_v30",
    "ir_22_cab_jester_classic_v30_mid": "ir_34_rt_mixready_metal_massive_wall",
    "ir_23_cab_jester_classic_v30_dark_e606": "ir_32_rt_mixready_metal_dark_royer_v30",
    "ir_24_cab_jester_heavy_rockdriver_bright": "ir_33_rt_mixready_metal_djent_cut",
    "ir_25_cab_jester_heavy_rockdriver_dark": "ir_32_rt_mixready_metal_dark_royer_v30",
    "ir_27_cab_emerald_greenback_sm57_b": "ir_26_cab_emerald_greenback_sm57_a",
    "ir_28_cab_emerald_greenback_e606_a": "ir_35_rt_mixready_crunch_brit_g65_greenback",
    "ir_29_cab_emerald_greenback_e606_dark": "ir_12_cab_marshall_4x12_royer",
}

def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: str) -> str:
    with open(path, "rb") as f:
        return sha256_bytes(f.read())


def parse_wav_mono_f32(path: str) -> tuple[int, list[float]]:
    with open(path, "rb") as f:
        data = f.read()
    if len(data) < 44 or data[:4] != b"RIFF" or data[8:12] != b"WAVE":
        raise ValueError(f"Invalid RIFF/WAVE header in {path}")

    pos = 12
    audio_fmt = 0
    channels = 0
    sample_rate = 0
    bits_per_sample = 0
    block_align = 0
    pcm_data = b""

    while pos + 8 <= len(data):
        chunk_id = data[pos : pos + 4]
        chunk_sz = struct.unpack_from("<I", data, pos + 4)[0]
        payload = data[pos + 8 : pos + 8 + chunk_sz]
        if chunk_id == b"fmt " and len(payload) >= 16:
            audio_fmt, channels, sample_rate, _, block_align, bits_per_sample = struct.unpack_from(
                "<HHIIHH", payload, 0
            )
            if audio_fmt == 0xFFFE and len(payload) >= 26:
                audio_fmt = struct.unpack_from("<H", payload, 24)[0]
        elif chunk_id == b"data":
            pcm_data = payload
            break
        pos += 8 + chunk_sz + (chunk_sz & 1)

    if channels != 1 or sample_rate <= 0 or block_align == 0 or not pcm_data:
        raise ValueError(f"Expected mono non-empty WAV in {path}, got ch={channels}, sr={sample_rate}")

    frames = len(pcm_data) // block_align
    out: list[float] = []
    if audio_fmt == 1 and bits_per_sample == 16:
        for i in range(frames):
            v = struct.unpack_from("<h", pcm_data, i * block_align)[0]
            out.append(float(v) / 32768.0)
    elif audio_fmt == 1 and bits_per_sample == 24:
        for i in range(frames):
            off = i * block_align
            b = pcm_data[off : off + 3]
            v = b[0] | (b[1] << 8) | (b[2] << 16)
            if v & 0x800000:
                v |= -0x1000000
            out.append(float(v) / 8388608.0)
    elif audio_fmt == 1 and bits_per_sample == 32:
        for i in range(frames):
            v = struct.unpack_from("<i", pcm_data, i * block_align)[0]
            out.append(float(v) / 2147483648.0)
    elif audio_fmt == 3 and bits_per_sample == 32:
        for i in range(frames):
            v = struct.unpack_from("<f", pcm_data, i * block_align)[0]
            out.append(float(v))
    else:
        raise ValueError(f"Unsupported WAV format fmt={audio_fmt} bits={bits_per_sample} in {path}")

    return sample_rate, out


def c_escape(s: str) -> str:
    return s.replace("\\", "\\\\").replace('"', '\\"')


def strip_amp_prefix(preset_name: str) -> str:
    # e.g. "DIST 01 * Soldano SLO100 Ch3" -> "Soldano SLO100 Ch3"
    return re.sub(r"^(DIST|CRUNCH|LEAD|CLEAN)\s+\d+\s+[*|-]\s+", "", preset_name).strip()


def make_ir_labels(filename: str) -> tuple[str, str, str]:
    # Returns (id, display_name, short_name)
    m = re.match(r"^(\d+)_(.+)\.wav$", filename)
    if not m:
        raise ValueError(f"Unexpected IR filename: {filename}")
    num = m.group(1)
    stem = m.group(2)
    clean_id = f"ir_{num}_" + re.sub(r"[^a-z0-9]+", "_", stem.lower()).strip("_")

    pretty = stem
    for prefix in ("RT_MixReady_", "Cab_Jester_", "Cab_Emerald_", "Cab_VoLum_", "Cab_T3K_", "Cab_", "RT_"):
        if pretty.startswith(prefix):
            pretty = pretty[len(prefix) :]
            break
    pretty = pretty.replace("_", " ").strip()
    display_name = SAFE_IR_NAMES.get(clean_id, pretty)
    short_name = display_name
    return clean_id, display_name, short_name


def nam_provenance(filename: str) -> tuple[str, str]:
    if filename == "RT-RyanLafford-Clean.nam":
        return ("Ryan Lafford via TONE3000 (`t3k_id: 968225`, permitted by author)", "MIT / Author OK")
    if filename == "riffsmith-clean.nam":
        return ("Fannon/nam-grid (`riffsmith-clean.nam`)", "MIT")
    if filename.startswith("AMP-") or filename.startswith("FX-"):
        return (f"guitarlum/VoLum (`{filename}`)", "MIT")
    return (f"TONE3000 built-in MIT captures (`{filename}`)", "MIT")


def ir_provenance(filename: str) -> tuple[str, str]:
    num = int(filename[:2])
    if num == 8:
        return ("Reapertips (`08_RT_Guitar_Cab_IR.wav`)", "CC0 1.0 / MIT")
    if num in (9, 10, 11, 18, 19):
        return (f"TONE3000 built-in MIT captures (`{filename}`)", "MIT")
    if num in (12, 15, 16, 17):
        return (f"guitarlum/VoLum (`{filename}`)", "MIT")
    if num in (13, 14) or (20 <= num <= 25):
        return (f"Jester Brutal Pack 1.0 (`{filename}`)", "CC0 1.0")
    if 26 <= num <= 29:
        return (f"Jester Emerald Pack 1.0 (`{filename}`)", "CC0 1.0")
    return (f"Reapertips Mix-Ready (`{filename}`)", "MIT + CC0 1.0")


def resample_blackman_sinc(samples: list[float], src_sr: int, dst_sr: int = 48000, max_len: int = 16384) -> list[float]:
    if src_sr == dst_sr:
        return list(samples[:max_len])
    n_smp = len(samples)
    rs_ratio = src_sr / float(dst_sr)
    rs_len = min(max_len, int(math.floor(n_smp / rs_ratio + 0.5)))
    k_cd = 0.9135454576426009
    k_sd = 0.40673664307580015
    out = [0.0] * rs_len
    for k in range(rs_len):
        pos_s = k * rs_ratio
        idx_d = math.floor(pos_s)
        idx_s = int(idx_d)
        f = pos_s - idx_d
        s_pif = math.sin(math.pi * f)
        th0 = (2.0 * math.pi * (0.5 - f)) / 15.0
        cw = math.cos(th0)
        sw_r = math.sin(th0)
        sgn = 1.0
        acc = 0.0
        w_sum = 0.0
        for m in range(-7, 9):
            si = idx_s + m
            d = float(m) - f
            u = d + 7.5
            if 0.0 < u < 15.0:
                win = 0.34 - 0.5 * cw + 0.16 * cw * cw
                sw = win if abs(d) < 1e-6 else win * (sgn * s_pif) / (math.pi * d)
                w_sum += sw
                if 0 <= si < n_smp:
                    acc += samples[si] * sw
            cw_n = cw * k_cd - sw_r * k_sd
            sw_r = sw_r * k_cd + cw * k_sd
            cw = cw_n
            sgn = -sgn
        out[k] = (acc * rs_ratio / w_sum) if w_sum != 0.0 else 0.0
    return out


def fft_radix2(x: list[complex], inverse: bool = False) -> list[complex]:
    n = len(x)
    if n <= 1:
        return list(x)
    a = list(x)
    # Bit-reversal permutation
    j = 0
    for i in range(1, n):
        bit = n >> 1
        while j & bit:
            j ^= bit
            bit >>= 1
        j ^= bit
        if i < j:
            a[i], a[j] = a[j], a[i]

    sign = 1.0 if inverse else -1.0
    length = 2
    while length <= n:
        half = length >> 1
        ang = sign * (2.0 * math.pi / length)
        wlen = complex(math.cos(ang), math.sin(ang))
        for i in range(0, n, length):
            w = 1.0 + 0.0j
            for k in range(half):
                u = a[i + k]
                v = a[i + k + half] * w
                a[i + k] = u + v
                a[i + k + half] = u - v
                w *= wlen
        length <<= 1

    if inverse:
        inv_n = 1.0 / n
        a = [c * inv_n for c in a]
    return a


def compute_ir_spectral_metrics(samples: list[float], sr: int = 48000) -> tuple[float, float, list[float], list[float], list[float]]:
    n = 16384
    padded = [complex(samples[i], 0.0) if i < len(samples) else 0.0j for i in range(n)]
    spec = fft_radix2(padded, inverse=False)
    half = n // 2 + 1
    mags = [abs(spec[k]) for k in range(half)]
    max_mag = max(mags) if mags else 1.0
    eps = max(1e-12, 1e-8 * max_mag)
    db = [20.0 * math.log10(max(m, eps)) for m in mags]
    freqs = [k * sr / float(n) for k in range(half)]

    # 1-octave sliding median trend across linear FFT bins in log-frequency steps
    # Build prefix average over +-0.45 octave window (fast & smooth)
    smooth_db = list(db)
    for k in range(1, half):
        f = freqs[k]
        lo_k = max(1, int(math.floor(f / 1.38 * n / sr)))
        hi_k = min(half - 1, int(math.ceil(f * 1.38 * n / sr)))
        if hi_k > lo_k:
            smooth_db[k] = sum(db[lo_k : hi_k + 1]) / float(hi_k - lo_k + 1)

    harsh_pk = max((db[k] - smooth_db[k]) for k in range(1, half) if 3000.0 <= freqs[k] <= 5200.0)
    nasal_pk = max((db[k] - smooth_db[k]) for k in range(1, half) if 700.0 <= freqs[k] <= 1050.0)
    return harsh_pk, nasal_pk, freqs, db, smooth_db


def minimum_phase_transform(samples: list[float], out_len: int = 4096, sr: int = 48000, polish: bool = True) -> list[float]:
    n = 16384
    while n < 4 * len(samples):
        n <<= 1
    padded = [complex(samples[i], 0.0) if i < len(samples) else 0.0j for i in range(n)]
    spec = fft_radix2(padded, inverse=False)
    mags = [abs(c) for c in spec]
    max_mag = max(mags) if mags else 1.0
    eps = max(1e-12, 1e-8 * max_mag)

    if polish:
        half = n // 2 + 1
        db = [20.0 * math.log10(max(mags[k], eps)) for k in range(half)]
        freqs = [k * sr / float(n) for k in range(half)]
        smooth_db = list(db)
        for k in range(1, half):
            f = freqs[k]
            lo_k = max(1, int(math.floor(f / 1.38 * n / sr)))
            hi_k = min(half - 1, int(math.ceil(f * 1.38 * n / sr)))
            if hi_k > lo_k:
                smooth_db[k] = sum(db[lo_k : hi_k + 1]) / float(hi_k - lo_k + 1)

        # Gentle surgical taming of narrow harsh Q-peaks (> +3.6 dB in 3.0-5.2 kHz)
        # and excess nasal resonances (> +2.6 dB in 700-1050 Hz), keeping phase strictly minimum-phase.
        att_db = [0.0] * half
        for k in range(1, half):
            f = freqs[k]
            excess = db[k] - smooth_db[k]
            if 3000.0 <= f <= 5200.0 and excess > 2.9:
                cut = min(8.0, (excess - 2.9) * 1.2)
                att_db[k] = -cut
            elif 700.0 <= f <= 1050.0 and excess > 2.2:
                cut = min(3.2, (excess - 2.2) * 0.90)
                att_db[k] = -cut

        # Smooth gain curve slightly so transitions have zero ringing
        smoothed_att = list(att_db)
        for k in range(2, half - 2):
            smoothed_att[k] = (
                0.1 * att_db[k - 2] + 0.2 * att_db[k - 1] + 0.4 * att_db[k] + 0.2 * att_db[k + 1] + 0.1 * att_db[k + 2]
            )
        for k in range(1, half):
            if smoothed_att[k] < -0.01:
                g = 10.0 ** (smoothed_att[k] / 20.0)
                mags[k] *= g
                if 0 < k < n // 2:
                    mags[n - k] *= g

    log_mag = [complex(math.log(max(m, eps)), 0.0) for m in mags]
    cep = fft_radix2(log_mag, inverse=True)

    # Causal real-cepstrum liftering
    causal = [0.0j] * n
    causal[0] = complex(cep[0].real, 0.0)
    half_c = n >> 1
    for i in range(1, half_c):
        causal[i] = complex(2.0 * cep[i].real, 0.0)
    causal[half_c] = complex(cep[half_c].real, 0.0)

    min_log_spec = fft_radix2(causal, inverse=False)
    min_spec = [cmath.exp(s) for s in min_log_spec]
    h_min_c = fft_radix2(min_spec, inverse=True)
    h_min = [h_min_c[i].real for i in range(min(out_len, n))]
    if len(h_min) < out_len:
        h_min.extend([0.0] * (out_len - len(h_min)))

    # 64-sample half-cosine fade-out on tail
    fade = min(64, out_len)
    for k in range(fade):
        w = 0.5 * (1.0 + math.cos(math.pi * (k + 1) / fade))
        h_min[out_len - fade + k] *= w

    # Ensure positive initial impulse polarity (max peak in first 32 samples)
    peak_idx = max(range(min(32, len(h_min))), key=lambda idx: abs(h_min[idx]))
    if h_min[peak_idx] < 0.0:
        h_min = [-v for v in h_min]

    return h_min


def lag0_corr(a: list[float], b: list[float]) -> float:
    n = min(len(a), len(b))
    num = sum(a[i] * b[i] for i in range(n))
    ea = sum(a[i] * a[i] for i in range(n))
    eb = sum(b[i] * b[i] for i in range(n))
    den = math.sqrt(ea * eb)
    return (num / den) if den > 1e-24 else 0.0


def verify_ir_phase_gate(ir_records: list[dict]) -> None:
    by_id = {rec["id"]: rec["samples"] for rec in ir_records}
    hdr_path = os.path.join(REPO_ROOT, "src/assets/FactoryPresets.h")
    txt = open(hdr_path, "r", encoding="utf-8").read()

    # Check positive initial polarity on all 32 IRs
    for rec in ir_records:
        s = rec["samples"]
        pk_i = max(range(min(32, len(s))), key=lambda idx: abs(s[idx]))
        if s[pk_i] <= 0.0:
            raise RuntimeError(f"IR Phase Gate FAIL: {rec['id']} has non-positive peak {s[pk_i]} at sample {pk_i}")

    # Collect all (ir_a_id, ir_b_id) pairs declared in FactoryPresets.h
    pairs: list[tuple[str, str]] = []
    for m in re.finditer(r'"(ir_[^"]+)"\s*,\s*"(ir_[^"]+)"', txt):
        pairs.append((m.group(1), m.group(2)))
    if not pairs:
        raise RuntimeError("IR Phase Gate FAIL: no IR pairs found in FactoryPresets.h")

    min_corr = 1.0
    for a_id, b_id in pairs:
        ca_id = a_id if a_id in by_id else LEGACY_IR_FALLBACK.get(a_id, a_id)
        cb_id = b_id if b_id in by_id else LEGACY_IR_FALLBACK.get(b_id, b_id)
        if ca_id not in by_id or cb_id not in by_id:
            raise RuntimeError(f"IR Phase Gate FAIL: missing IR {a_id} or {b_id}")
        c = lag0_corr(by_id[ca_id], by_id[cb_id])
        min_corr = min(min_corr, c)
        if c < 0.70:
            raise RuntimeError(f"IR Phase Gate FAIL: pair ({ca_id}, {cb_id}) lag0 corr={c:.4f} < 0.70")

    # Also verify every IR against ir_30 and verify harsh peak bound
    ref_30 = by_id["ir_30_rt_mixready_metal_tight_v30_dv77"]
    min_vs_30 = min(lag0_corr(rec["samples"], ref_30) for rec in ir_records)
    print(f"IR Spectral & Phase Audit ({len(ir_records)} curated IRs):")
    worst_harsh = -99.0
    for rec in ir_records:
        harsh, nasal, _, _, _ = compute_ir_spectral_metrics(rec["samples"], 48000)
        c30 = lag0_corr(rec["samples"], ref_30)
        worst_harsh = max(worst_harsh, harsh)
        print(f"  {rec['id']:44s} | harsh3-5k={harsh:+5.2f} dB | nasal700-1k={nasal:+5.2f} dB | lag0_vs_30={c30:.4f}")
    if worst_harsh > 4.2:
        raise RuntimeError(f"IR Harshness Gate FAIL: worst harsh3-5k={worst_harsh:.2f} > 4.2 dB")
    print(
        f"IR Phase Gate PASS: {len(pairs)} preset pairs min lag0 corr={min_corr:.4f} (>= 0.70), "
        f"all {len(ir_records)} IRs vs ir_30 min={min_vs_30:.4f}, all positive polarity."
    )


def main() -> int:
    os.makedirs(os.path.dirname(OUT_BIN), exist_ok=True)
    os.makedirs(os.path.dirname(OUT_INL), exist_ok=True)

    with open(WORKBENCH_JSON, "r", encoding="utf-8") as f:
        wb = json.load(f)

    all_amps = [entry for entry in wb if entry["role"] != "boost"]
    amps_by_id = {entry["id"]: entry for entry in all_amps}
    amps = [amps_by_id[aid] for aid in CURATED_AMP_IDS]
    if len(amps) != 20:
        raise RuntimeError(f"Expected 20 curated amps, got {len(amps)}")

    # Deduplicate unique .nam files while preserving deterministic order
    unique_nams: list[str] = []
    nam_index_by_file: dict[str, int] = {}
    for entry in amps:
        fn = entry["nam"]
        if fn not in nam_index_by_file:
            nam_index_by_file[fn] = len(unique_nams)
            unique_nams.append(fn)

    if len(unique_nams) < 15:
        raise RuntimeError(f"Expected >= 15 unique amp .nam files, got {len(unique_nams)}")

    expected_config_hash: str | None = None
    base_config_obj: dict | None = None
    nam_records: list[dict] = []

    for fn in unique_nams:
        path = os.path.join(NAM_DIR, fn)
        raw_bytes = open(path, "rb").read()
        j = json.loads(raw_bytes)
        if j.get("architecture") != "SlimmableContainer":
            raise RuntimeError(f"{fn}: expected SlimmableContainer, got {j.get('architecture')}")
        subs = j["config"]["submodels"]
        if not subs:
            raise RuntimeError(f"{fn}: empty submodels")
        sub = subs[-1]["model"]
        if sub.get("architecture") != "WaveNet":
            raise RuntimeError(f"{fn}: expected WaveNet submodel, got {sub.get('architecture')}")
        sr = int(sub.get("sample_rate") or j.get("sample_rate") or 48000)
        if sr != 48000:
            raise RuntimeError(f"{fn}: expected sample_rate 48000, got {sr}")

        weights = sub["weights"]
        if len(weights) != 12146:
            raise RuntimeError(f"{fn}: expected 12146 weights, got {len(weights)}")

        cfg_copy = json.loads(json.dumps(sub["config"]))
        head_scale = float(cfg_copy.pop("head_scale"))
        cfg_canonical = json.dumps(cfg_copy, sort_keys=True, separators=(",", ":"))
        cfg_hash = sha256_bytes(cfg_canonical.encode("utf-8"))
        if expected_config_hash is None:
            expected_config_hash = cfg_hash
            base_config_obj = cfg_copy
        elif cfg_hash != expected_config_hash:
            raise RuntimeError(f"{fn}: WaveNet config hash mismatch ({cfg_hash} != {expected_config_hash})")

        loudness = float(sub.get("metadata", {}).get("loudness", j.get("metadata", {}).get("loudness", -18.0)))
        nam_records.append(
            {
                "filename": fn,
                "sha256": sha256_bytes(raw_bytes),
                "weights": [float(w) for w in weights],
                "head_scale": head_scale,
                "loudness_db": loudness,
                "sample_rate": sr,
            }
        )

    # Append extra repo-local factory amp captures (outside workbench_presets.json)
    extra_amp_specs = [
        ("clean_10", "US Modeler Clean", "clean", "RT-RyanLafford-Clean.nam", 0.0, 0.0),
    ]
    for amp_id, disp_name, cat, fn, in_trim, out_trim in extra_amp_specs:
        path = os.path.join(SOURCE_NAMS_DIR, fn)
        raw_bytes = open(path, "rb").read()
        j = json.loads(raw_bytes)
        if j.get("architecture") != "SlimmableContainer":
            raise RuntimeError(f"{fn}: expected SlimmableContainer, got {j.get('architecture')}")
        subs = j["config"]["submodels"]
        if not subs:
            raise RuntimeError(f"{fn}: empty submodels")
        sub = subs[-1]["model"]
        if sub.get("architecture") != "WaveNet":
            raise RuntimeError(f"{fn}: expected WaveNet submodel, got {sub.get('architecture')}")
        sr = int(sub.get("sample_rate") or j.get("sample_rate") or 48000)
        if sr != 48000:
            raise RuntimeError(f"{fn}: expected sample_rate 48000, got {sr}")
        weights = sub["weights"]
        if len(weights) != 12146:
            raise RuntimeError(f"{fn}: expected 12146 weights, got {len(weights)}")
        cfg_copy = json.loads(json.dumps(sub["config"]))
        head_scale = float(cfg_copy.pop("head_scale"))
        cfg_canonical = json.dumps(cfg_copy, sort_keys=True, separators=(",", ":"))
        cfg_hash = sha256_bytes(cfg_canonical.encode("utf-8"))
        if cfg_hash != expected_config_hash:
            raise RuntimeError(f"{fn}: WaveNet config hash mismatch ({cfg_hash} != {expected_config_hash})")
        loudness = float(sub.get("metadata", {}).get("loudness", j.get("metadata", {}).get("loudness", -18.0)))
        nam_index_by_file[fn] = len(nam_records)
        nam_records.append(
            {
                "filename": fn,
                "sha256": sha256_bytes(raw_bytes),
                "weights": [float(w) for w in weights],
                "head_scale": head_scale,
                "loudness_db": loudness,
                "sample_rate": sr,
            }
        )
        amps.append(
            {
                "id": amp_id,
                "preset_name": disp_name,
                "role": cat,
                "nam": fn,
                "params": {},
            }
        )

    # Append 4 MIT-licensed guitarlum/VoLum Drive Pedal NAM models (indices 38..41)
    drive_specs = [
        ("drive_klon", "Mythic Boost", "Mythic", "FX-Minotaur-Klon-1.nam", 0.0, 0.4),
        ("drive_halcyon", "Adaptive 808", "Adapt", "FX-OriginEffects-Halcyon-1.nam", 0.0, -2.0),
        ("drive_mash", "Studio Mash", "Mash", "FX-PettyJohn-Mash-1.nam", 0.0, -3.0),
        ("drive_revival", "Valve Preamp", "Valve", "FX-OriginEffects-Revival-1.nam", 0.0, -11.6),
    ]
    drive_records: list[dict] = []
    for drv_id, disp_name, short_name, fn, in_trim, out_trim in drive_specs:
        path = os.path.join(NAM_DIR, fn)
        raw_bytes = open(path, "rb").read()
        j = json.loads(raw_bytes)
        if j.get("architecture") != "SlimmableContainer":
            raise RuntimeError(f"{fn}: expected SlimmableContainer, got {j.get('architecture')}")
        subs = j["config"]["submodels"]
        if not subs:
            raise RuntimeError(f"{fn}: empty submodels")
        sub = subs[-1]["model"]
        if sub.get("architecture") != "WaveNet":
            raise RuntimeError(f"{fn}: expected WaveNet submodel, got {sub.get('architecture')}")
        sr = int(sub.get("sample_rate") or j.get("sample_rate") or 48000)
        if sr != 48000:
            raise RuntimeError(f"{fn}: expected sample_rate 48000, got {sr}")
        weights = sub["weights"]
        if len(weights) != 12146:
            raise RuntimeError(f"{fn}: expected 12146 weights, got {len(weights)}")
        cfg_copy = json.loads(json.dumps(sub["config"]))
        head_scale = float(cfg_copy.pop("head_scale"))
        cfg_canonical = json.dumps(cfg_copy, sort_keys=True, separators=(",", ":"))
        cfg_hash = sha256_bytes(cfg_canonical.encode("utf-8"))
        if cfg_hash != expected_config_hash:
            raise RuntimeError(f"{fn}: WaveNet config hash mismatch ({cfg_hash} != {expected_config_hash})")
        loudness = float(sub.get("metadata", {}).get("loudness", j.get("metadata", {}).get("loudness", -18.0)))
        blob_idx = len(nam_records)
        nam_records.append(
            {
                "filename": fn,
                "sha256": sha256_bytes(raw_bytes),
                "weights": [float(w) for w in weights],
                "head_scale": head_scale,
                "loudness_db": loudness,
                "sample_rate": sr,
            }
        )
        drive_records.append(
            {
                "id": drv_id,
                "display_name": disp_name,
                "short_name": short_name,
                "filename": fn,
                "blob_idx": blob_idx,
                "in_trim": in_trim,
                "out_trim": out_trim,
            }
        )

    # Append 3 MIT-licensed guitarlum/VoLum Fuzz Pedal NAM models (indices 42..44)
    fuzz_specs = [
        ("fuzz_jhs_bender", "Brit Bender", "Brit", "Vintage Brit Fuzz (MIT)", "FX-JHS-Bender-1.nam", 0.0, 0.0),
        ("fuzz_fatbee", "Honey Buzz", "Buzz", "Buzzing JFET Fuzz (MIT)", "FX-Beetronics-Fatbee-1.nam", 0.0, 0.0),
        ("fuzz_pettyjohn_nuke", "Atomic Fuzz", "Atomic", "Silicon Overdrive Fuzz (MIT)", "FX-PettyJohn-Nuke-1.nam", 0.0, 0.0),
    ]
    fuzz_records: list[dict] = []
    for fz_id, disp_name, short_name, subtitle, fn, in_trim, out_trim in fuzz_specs:
        path = os.path.join(NAM_DIR, fn)
        raw_bytes = open(path, "rb").read()
        j = json.loads(raw_bytes)
        if j.get("architecture") != "SlimmableContainer":
            raise RuntimeError(f"{fn}: expected SlimmableContainer, got {j.get('architecture')}")
        subs = j["config"]["submodels"]
        if not subs:
            raise RuntimeError(f"{fn}: empty submodels")
        sub = subs[-1]["model"]
        if sub.get("architecture") != "WaveNet":
            raise RuntimeError(f"{fn}: expected WaveNet submodel, got {sub.get('architecture')}")
        sr = int(sub.get("sample_rate") or j.get("sample_rate") or 48000)
        if sr != 48000:
            raise RuntimeError(f"{fn}: expected sample_rate 48000, got {sr}")
        weights = sub["weights"]
        if len(weights) != 12146:
            raise RuntimeError(f"{fn}: expected 12146 weights, got {len(weights)}")
        cfg_copy = json.loads(json.dumps(sub["config"]))
        head_scale = float(cfg_copy.pop("head_scale"))
        cfg_canonical = json.dumps(cfg_copy, sort_keys=True, separators=(",", ":"))
        cfg_hash = sha256_bytes(cfg_canonical.encode("utf-8"))
        if cfg_hash != expected_config_hash:
            raise RuntimeError(f"{fn}: WaveNet config hash mismatch ({cfg_hash} != {expected_config_hash})")
        loudness = float(sub.get("metadata", {}).get("loudness", j.get("metadata", {}).get("loudness", -18.0)))
        blob_idx = len(nam_records)
        nam_records.append(
            {
                "filename": fn,
                "sha256": sha256_bytes(raw_bytes),
                "weights": [float(w) for w in weights],
                "head_scale": head_scale,
                "loudness_db": loudness,
                "sample_rate": sr,
            }
        )
        fuzz_records.append(
            {
                "id": fz_id,
                "display_name": disp_name,
                "short_name": short_name,
                "subtitle": subtitle,
                "filename": fn,
                "blob_idx": blob_idx,
                "in_trim": in_trim,
                "out_trim": out_trim,
            }
        )

    # Collect curated 15 IRs
    ir_files: list[tuple[str, str]] = []
    for fn in sorted(os.listdir(IR_09_39_DIR)):
        if fn in CURATED_IR_SET:
            ir_files.append((fn, os.path.join(IR_09_39_DIR, fn)))
    ir_files.sort(key=lambda pair: pair[0].lower())
    if len(ir_files) != len(CURATED_IR_FILENAMES):
        raise RuntimeError(f"Expected {len(CURATED_IR_FILENAMES)} curated IRs, got {len(ir_files)}")

    # Load ribbon dark partner for balancing standalone Greenback SM57 A
    dark_greenback_path = os.path.join(IR_09_39_DIR, "29_Cab_Emerald_Greenback_e606_Dark.wav")
    dark_gb_sr, dark_gb_raw = parse_wav_mono_f32(dark_greenback_path)
    dark_gb_mpt = minimum_phase_transform(resample_blackman_sinc(dark_gb_raw, dark_gb_sr, 48000), out_len=4096, sr=48000, polish=True)
    dark_gb_rms = math.sqrt(sum(v * v for v in dark_gb_mpt) / len(dark_gb_mpt))

    ir_records: list[dict] = []
    for fn, path in ir_files:
        sr, raw_samples = parse_wav_mono_f32(path)
        rs_samples = resample_blackman_sinc(raw_samples, sr, 48000)
        if fn == "26_Cab_Emerald_Greenback_SM57_A.wav" and dark_gb_rms > 1e-12:
            # First MPT pass, then blend 22% of minimum-phase dark e606 body so standalone SM57 has rich low-mids
            sm_mpt = minimum_phase_transform(rs_samples, out_len=4096, sr=48000, polish=False)
            sm_rms = math.sqrt(sum(v * v for v in sm_mpt) / len(sm_mpt))
            if sm_rms > 1e-12:
                dark_scaled = [v * (sm_rms / dark_gb_rms) for v in dark_gb_mpt]
                best_lag = max(
                    range(-6, 7),
                    key=lambda lag: lag0_corr(sm_mpt[lag:], dark_scaled[: len(dark_scaled) - lag])
                    if lag >= 0
                    else lag0_corr(sm_mpt[: len(sm_mpt) + lag], dark_scaled[-lag:]),
                )
                blended = []
                for i in range(len(sm_mpt)):
                    di = i - best_lag
                    dv = dark_scaled[di] if 0 <= di < len(dark_scaled) else 0.0
                    blended.append(0.78 * sm_mpt[i] + 0.22 * dv)
                mpt_samples = minimum_phase_transform(blended, out_len=4096, sr=48000, polish=True)
            else:
                mpt_samples = minimum_phase_transform(rs_samples, out_len=4096, sr=48000, polish=True)
        else:
            mpt_samples = minimum_phase_transform(rs_samples, out_len=4096, sr=48000, polish=True)
        ir_id, disp, short_n = make_ir_labels(fn)
        ir_records.append(
            {
                "filename": fn,
                "id": ir_id,
                "display_name": disp,
                "short_name": short_n,
                "sha256": sha256_file(path),
                "sample_rate": 48000,
                "samples": mpt_samples,
            }
        )

    # Cross-correlation align every MPT IR against ir_30_rt_mixready_metal_tight_v30_dv77
    # so minimum-phase group-delay differences (0..3 samples) align cleanly at lag 0.
    by_id_tmp = {rec["id"]: rec["samples"] for rec in ir_records}
    ref_ir = by_id_tmp["ir_30_rt_mixready_metal_tight_v30_dv77"]
    lags = {}
    for rec in ir_records:
        m = rec["samples"]
        best_lag = max(
            range(-8, 9),
            key=lambda lag: lag0_corr(ref_ir[lag:], m[: len(m) - lag])
            if lag >= 0
            else lag0_corr(ref_ir[: len(ref_ir) + lag], m[-lag:]),
        )
        lags[rec["id"]] = best_lag
    pad = max(0, -min(lags.values()))
    for rec in ir_records:
        sh = pad + lags[rec["id"]]
        if sh > 0:
            m = rec["samples"]
            rec["samples"] = [0.0] * sh + m[:-sh]

    # RMS-normalize all 32 MPT IRs to the median RMS of Mix-Ready IRs (30..39)
    mixready_rms = []
    for rec in ir_records:
        num = int(rec["filename"][:2])
        if 30 <= num <= 39:
            s = rec["samples"]
            mixready_rms.append(math.sqrt(sum(v * v for v in s) / len(s)))
    target_rms = statistics.median(mixready_rms)
    for rec in ir_records:
        s = rec["samples"]
        cur_rms = math.sqrt(sum(v * v for v in s) / len(s))
        if cur_rms > 1e-12:
            gain = target_rms / cur_rms
            rec["samples"] = [float(v * gain) for v in s]

    verify_ir_phase_gate(ir_records)

    # Build little-endian binary pack
    # Header: 8 x uint32 (32 bytes):
    #   magic 'RTAP', version=1, num_nams, num_irs, nam_table_off, ir_table_off, payload_off, total_bytes
    # NAM entry: <II d d I I = 32 bytes (weights_off, weights_count, head_scale, loudness_db, sample_rate, reserved)
    # IR entry:  <IIII = 16 bytes (samples_off, num_frames, sample_rate, channels)
    header_size = 32
    nam_entry_size = 32
    ir_entry_size = 16

    nam_table_off = header_size
    ir_table_off = nam_table_off + len(nam_records) * nam_entry_size
    payload_off = ir_table_off + len(ir_records) * ir_entry_size

    payload = bytearray()
    nam_entries_bytes = bytearray()
    for rec in nam_records:
        w_off = payload_off + len(payload)
        w_cnt = len(rec["weights"])
        payload.extend(struct.pack(f"<{w_cnt}f", *rec["weights"]))
        nam_entries_bytes.extend(
            struct.pack(
                "<IIddII",
                w_off,
                w_cnt,
                rec["head_scale"],
                rec["loudness_db"],
                rec["sample_rate"],
                0,
            )
        )

    ir_entries_bytes = bytearray()
    for rec in ir_records:
        s_off = payload_off + len(payload)
        n_frm = len(rec["samples"])
        payload.extend(struct.pack(f"<{n_frm}f", *rec["samples"]))
        ir_entries_bytes.extend(struct.pack("<IIII", s_off, n_frm, rec["sample_rate"], 1))

    total_bytes = payload_off + len(payload)
    header_bytes = struct.pack(
        "<4sIIIIIII",
        b"RTAP",
        1,
        len(nam_records),
        len(ir_records),
        nam_table_off,
        ir_table_off,
        payload_off,
        total_bytes,
    )

    blob = header_bytes + bytes(nam_entries_bytes) + bytes(ir_entries_bytes) + bytes(payload)
    assert len(blob) == total_bytes
    with open(OUT_BIN, "wb") as f:
        f.write(blob)

    # Standalone RT Amp output trims calibrated per amp against full v2 chain -> -16.0 LUFS on -22.0 LUFS real DI.
    calibrated_output_trim_db = {
        "dist_01": 7.0997,
        "dist_02": 7.4791,
        "dist_03": 7.5850,
        "dist_04": 7.1740,
        "dist_05": 7.9373,
        "dist_06": 8.4514,
        "dist_07": 8.3360,
        "dist_08": 6.8615,
        "dist_09": 6.9075,
        "dist_10": 6.8928,
        "dist_11": 7.8479,
        "dist_12": 8.2398,
        "dist_13": 6.1713,
        "dist_14": 8.4876,
        "dist_15": 7.7116,
        "dist_16": 7.9959,
        "crunch_01": 8.0696,
        "crunch_02": 9.1500,
        "crunch_03": 12.8000,
        "crunch_04": 11.9216,
        "crunch_05": 8.9856,
        "crunch_06": 7.1602,
        "crunch_07": 9.1962,
        "crunch_08": 7.8600,
        "crunch_09": 6.8107,
        "crunch_10": 0.9710,
        "crunch_11": 8.0901,
        "crunch_12": 5.9031,
        "crunch_13": 7.4607,
        "crunch_14": 9.4285,
        "lead_01": 6.9900,
        "lead_02": 8.0800,
        "lead_03": 7.2500,
        "lead_04": 6.8179,
        "lead_05": 8.3061,
        "lead_06": 7.1210,
        "clean_01": 13.0472,
        "clean_02": 9.1500,
        "clean_03": 11.9700,
        "clean_04": 13.5000,
        "clean_05": 13.9680,
        "clean_06": 12.6443,
        "clean_07": 10.5619,
        "clean_08": 6.2763,
        "clean_09": 7.7993,
        "clean_10": 0.0000,
    }
    role_enum = {
        "dist": "AssetCategory::kDist",
        "crunch": "AssetCategory::kCrunch",
        "lead": "AssetCategory::kLead",
        "clean": "AssetCategory::kClean",
    }

    base_cfg_json = json.dumps(base_config_obj, separators=(",", ":"))

    inl_lines = [
        "// Auto-generated by scripts/pack_factory_assets.py. Do not edit by hand.",
        "",
        "inline constexpr const char* kSharedWaveNetBaseConfigJson =",
        f'    "{c_escape(base_cfg_json)}";',
        "",
        "inline constexpr FactoryAmpDesc kFactoryAmps[] = {",
    ]
    # Per-amp input trim calibration for models lacking input_level_dbu metadata
    # (5153.nam from TONE3000 built-in MIT captures was trained ~14 dB hotter than VoLum/standard +12 dBu).
    calibrated_input_offset_db = {
        "dist_02": -14.0,
        "lead_02": -16.38,
    }
    for idx, entry in enumerate(amps):
        p = entry["params"]
        base_in_db = max(-12.0, min(6.0, (float(p.get("inputLevel", 0.5)) - 0.5) * 48.0))
        in_db = max(-20.0, min(6.0, base_in_db + calibrated_input_offset_db.get(entry["id"], 0.0)))
        out_db = max(-18.0, min(22.0, calibrated_output_trim_db[entry["id"]]))
        short_name = SAFE_AMP_NAMES.get(entry["id"], strip_amp_prefix(entry["preset_name"]))
        # Keep clean category-tagged labels
        role_tag = entry["role"].upper()
        disp_name = f"[{role_tag}] {short_name}"
        blob_idx = nam_index_by_file[entry["nam"]]
        inl_lines.append(
            f'    {{"{c_escape(entry["id"])}", "{c_escape(disp_name)}", "{c_escape(short_name)}", '
            f'{role_enum[entry["role"]]}, {blob_idx}u, {in_db:.4f}, {out_db:.4f}}},'
        )
    inl_lines.append("};")
    inl_lines.append("")
    inl_lines.append("inline constexpr FactoryDriveDesc kFactoryDrives[] = {")
    for dr in drive_records:
        inl_lines.append(
            f'    {{"{c_escape(dr["id"])}", "{c_escape(dr["display_name"])}", "{c_escape(dr["short_name"])}", '
            f'{dr["blob_idx"]}u, {dr["in_trim"]:.4f}, {dr["out_trim"]:.4f}}},'
        )
    inl_lines.append("};")
    inl_lines.append("")
    inl_lines.append("inline constexpr FactoryFuzzDesc kFactoryFuzzes[] = {")
    for fz in fuzz_records:
        inl_lines.append(
            f'    {{"{c_escape(fz["id"])}", "{c_escape(fz["display_name"])}", "{c_escape(fz["short_name"])}", '
            f'"{c_escape(fz["subtitle"])}", "{c_escape(fz["filename"])}", {fz["blob_idx"]}u, '
            f'{fz["in_trim"]:.4f}, {fz["out_trim"]:.4f}}},'
        )
    inl_lines.append("};")
    inl_lines.append("")
    inl_lines.append("inline constexpr FactoryIrDesc kFactoryIrs[] = {")
    for idx, rec in enumerate(ir_records):
        inl_lines.append(
            f'    {{"{c_escape(rec["id"])}", "{c_escape(rec["display_name"])}", "{c_escape(rec["short_name"])}", '
            f'"{c_escape(rec["filename"])}", {idx}u}},'
        )
    inl_lines.append("};")
    inl_lines.append("")

    with open(OUT_INL, "w", encoding="utf-8") as f:
        f.write("\n".join(inl_lines))

    # Write provenance document
    bin_sha = sha256_bytes(blob)
    lic_lines = [
        "# NamStage Embedded Factory Assets & Licenses",
        "",
        "All embedded amp captures and cabinet impulse responses are 100% commercially redistributable under permissive MIT or CC0 1.0 licenses.",
        "",
        f"- **Packed Binary (`assets/factory_assets.bin`):** `{len(blob):,}` bytes (`{len(blob) / (1024 * 1024):.2f} MiB`)",
        f"- **Pack SHA256:** `{bin_sha}`",
        f"- **Shared WaveNet Config SHA256:** `{expected_config_hash}`",
        f"- **Embedded Amp & Drive NAM Models:** `{len(nam_records)}` unique WaveNet `.nam` profiles (`{len(amps)}` curated amp entries + `{len(drive_records)}` drive pedals + `{len(fuzz_records)}` fuzz pedals)",
        f"- **Embedded Cabinet IRs:** `{len(ir_records)}` mono 48 kHz Minimum-Phase (MPT) mix-ready WAV IRs",
        "",
        f"## Embedded Amp, Drive & Fuzz Models ({len(nam_records)} Unique `.nam` Files)",
        "",
        "| # | File | Source | License | SHA256 |",
        "|---|---|---|---|---|",
    ]
    for i, rec in enumerate(nam_records):
        src, lic = nam_provenance(rec["filename"])
        lic_lines.append(f"| {i:02d} | `{rec['filename']}` | {src} | **{lic}** | `{rec['sha256']}` |")

    lic_lines.extend(
        [
            "",
            f"## Embedded Cabinet IRs ({len(ir_records)} `.wav` Files)",
            "",
            "| # | File | Sample Rate | Frames | Source | License | SHA256 |",
            "|---|---|---|---|---|---|---|",
        ]
    )
    for i, rec in enumerate(ir_records):
        src, lic = ir_provenance(rec["filename"])
        lic_lines.append(
            f"| {i:02d} | `{rec['filename']}` | {rec['sample_rate']} Hz | {len(rec['samples'])} | {src} | **{lic}** | `{rec['sha256']}` |"
        )
    lic_lines.extend(
        [
            "",
            "## Redistributed License Notices",
            "",
            "### MIT License (Applicable to MIT-Licensed `.nam` Captures & `.wav` IRs Above)",
            "",
            "Attribution and copyright notices for the respective upstream contributors:",
            "- **Steffen Dangmann (`guitarlum`) - VoLum:** `Copyright (c) 2024-2026 Steffen Dangmann and VoLum contributors` (MIT) - https://github.com/guitarlum/VoLum",
            "- **TONE3000:** `Copyright (c) 2026 TONE3000` (MIT) - https://github.com/tone-3000/tone3000-plugin | https://www.tone3000.com",
            "- **Reapertips:** Mix-Ready IR blends and curated factory additions (MIT) - https://namstage.com",
            "",
            "```text",
            "Permission is hereby granted, free of charge, to any person obtaining a copy",
            "of this software and associated documentation files (the \"Software\"), to deal",
            "in the Software without restriction, including without limitation the rights",
            "to use, copy, modify, merge, publish, distribute, sublicense, and/or sell",
            "copies of the Software, and to permit persons to whom the Software is",
            "furnished to do so, subject to the following conditions:",
            "",
            "The above copyright notice and this permission notice shall be included in all",
            "copies or substantial portions of the Software.",
            "",
            "THE SOFTWARE IS PROVIDED \"AS IS\", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR",
            "IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,",
            "FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE",
            "AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER",
            "LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,",
            "OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE",
            "SOFTWARE.",
            "```",
            "",
            "### CC0 1.0 Universal (Public Domain Dedication)",
            "",
            "Applicable to **Bastian Karschewski - Jester Dyne Productions** (*Brutal IR Pack 1.0* and *Emerald IR Pack 1.0*, used in standalone and Mix-Ready cabinet IRs):",
            "- https://www.jester-dyne-productions.com/brutal-ir-pack/",
            "- https://www.jester-dyne-productions.com/emerald-ir-pack/",
            "",
            "Dedicated to the public domain under CC0 1.0 Universal with no commercial restrictions or required attribution.",
            "",
        ]
    )

    with open(OUT_LIC, "w", encoding="utf-8") as f:
        f.write("\n".join(lic_lines))

    print(
        f"Packed {len(nam_records)} unique NAMs ({len(amps)} amp presets + {len(drive_records)} drive pedals + {len(fuzz_records)} fuzz pedals) + {len(ir_records)} IRs -> "
        f"{OUT_BIN} ({len(blob):,} bytes, SHA256={bin_sha[:16]}...)"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
