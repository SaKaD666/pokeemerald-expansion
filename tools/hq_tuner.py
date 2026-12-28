#!/usr/bin/env python3
"""
hq_tuner.py - TUI interactif (curses) d'analyse et de réglage fin A/B
(GBA 8-bit vs HQ SF2 avec biquad RBJ 1:1 hq_mixer.c) pour sound/hq_mapping.json.

Zéro dépendance externe (stdlib Python + import direct de tools/sf3tohqbank.py).
"""

import argparse
import curses
import json
import math
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import wave
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parent
sys.path.insert(0, str(SCRIPT_DIR))

import sf3tohqbank as sf_mod  # noqa: E402

SAMPLE_RATE = 48000
BLOCK_SAMPLES = 800  # 1 frame 60 Hz @ 48 kHz (identique à hq_mixer.c)
RENDER_DURATION_S = 1.25
ANALYZE_DURATION_S = 0.55
FADE_OUT_MS = 55
GAP_MS = 180
TEST_NOTES = [36, 48, 60, 72, 84]
TEST_VELOCITIES = [64, 96, 112, 127]
NOTE_NAMES = ["C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"]
PROGRESS_FILE = REPO_ROOT / ".cache" / "hq_tuner_progress.json"

GM_DRUM_NAMES = {
    27: "High Q", 28: "Slap", 29: "Scratch Push", 30: "Scratch Pull",
    31: "Sticks", 32: "Square Click", 33: "Metronome Click", 34: "Metronome Bell",
    35: "Acoustic Bass Drum", 36: "Bass Drum 1", 37: "Side Stick", 38: "Acoustic Snare",
    39: "Hand Clap", 40: "Electric Snare", 41: "Low Floor Tom", 42: "Closed Hi-Hat",
    43: "High Floor Tom", 44: "Pedal Hi-Hat", 45: "Low Tom", 46: "Open Hi-Hat",
    47: "Low-Mid Tom", 48: "Hi-Mid Tom", 49: "Crash Cymbal 1", 50: "High Tom",
    51: "Ride Cymbal 1", 52: "Chinese Cymbal", 53: "Ride Bell", 54: "Tambourine",
    55: "Splash Cymbal", 56: "Cowbell", 57: "Crash Cymbal 2", 58: "Vibraslap",
    59: "Ride Cymbal 2", 60: "Hi Bongo", 61: "Low Bongo", 62: "Mute Hi Conga",
    63: "Open Hi Conga", 64: "Low Conga", 65: "High Timbale", 66: "Low Timbale",
    67: "High Agogo", 68: "Low Agogo", 69: "Cabasa", 70: "Maracas",
    71: "Short Whistle", 72: "Long Whistle", 73: "Short Guiro", 74: "Long Guiro",
    75: "Claves", 76: "Hi Wood Block", 77: "Low Wood Block", 78: "Mute Cuica",
    79: "Open Cuica", 80: "Mute Triangle", 81: "Open Triangle", 82: "Shaker",
    83: "Jingle Bell", 84: "Belltree", 85: "Castanets", 86: "Mute Surdo",
    87: "Open Surdo",
}

FILTER_MODES = ["Tous", "Non vérifiés", "Suspects", "Modifiés", "Mélodiques", "Drums", "CGB"]

CGB_REF_WAVES = {
    "square": None,
    "waveSine": "ProgrammableWaveData_1",
    "waveSquare": "ProgrammableWaveData_6",
    "waveSaw": "ProgrammableWaveData_5",
}


def load_programmable_wave_nibbles(repo_root, sym):
    if not sym:
        return None
    inc_path = Path(repo_root) / "sound" / "programmable_wave_data.inc"
    if not inc_path.is_file():
        return None
    found = False
    for raw_line in inc_path.read_text(encoding="utf-8", errors="replace").splitlines():
        line = raw_line.strip()
        if line.startswith(f"{sym}::"):
            found = True
            continue
        if found and line.startswith(".incbin"):
            m = re.search(r'"([^"]+)"', line)
            if m:
                pcm_path = Path(repo_root) / m.group(1)
                if pcm_path.is_file():
                    nibs = []
                    for b in pcm_path.read_bytes()[:16]:
                        nibs.append((b >> 4) & 0xF)
                        nibs.append(b & 0xF)
                    return nibs
            return None
    return None


def render_cgb_ref_a(role, nibs, test_note, test_vel=112, max_duration_s=RENDER_DURATION_S, fade_ms=FADE_OUT_MS):
    total_frames = max(1, int(round(SAMPLE_RATE * max_duration_s)))
    freq_hz = 440.0 * math.pow(2.0, (test_note - 69.0) / 12.0)
    amp = (max(0, min(127, test_vel)) / 127.0) * 0.25 * 0.90
    buf = [0.0] * total_frames
    if role == "square":
        phase = 0.0
        step = freq_hz / SAMPLE_RATE
        for i in range(total_frames):
            buf[i] = amp if phase < 0.5 else -amp
            phase += step
            if phase >= 1.0:
                phase -= 1.0
    else:
        table = nibs if nibs else [15 if i < 16 else 0 for i in range(32)]
        n = len(table)
        phase = 0.0
        step = (freq_hz * n * 0.5) / SAMPLE_RATE
        for i in range(total_frames):
            buf[i] = ((table[int(phase) % n] - 7.5) / 7.5) * amp
            phase += step
    fade_n = min(total_frames, int(round(SAMPLE_RATE * fade_ms / 1000.0)))
    for i in range(fade_n):
        buf[total_frames - 1 - i] *= i / max(1, fade_n)
    return buf


def build_cgb_profile_entries(orig_text, repo_root):
    try:
        cfg = json.loads(orig_text).get("cgbPresets") or {}
    except Exception:
        cfg = {}
    defaults = {
        "square": {"bank": 1, "preset": 80, "gain": 0.75},
        "waveSine": {"bank": 8, "preset": 80, "gain": 0.53},
        "waveSquare": {"bank": 1, "preset": 80, "gain": 0.65},
        "waveSaw": {"bank": 1, "preset": 81, "gain": 0.45},
    }
    out = []
    for role in ("square", "waveSine", "waveSquare", "waveSaw"):
        spec = dict(defaults[role])
        if role in cfg and isinstance(cfg[role], dict):
            spec.update(cfg[role])
        elif role == "waveSaw" and isinstance(cfg.get("waveDefault"), dict):
            spec.update(cfg["waveDefault"])
        e = {
            "wave": f"[CGB] {role}",
            "bank": int(spec["bank"]),
            "preset": int(spec["preset"]),
            "gain": float(spec.get("gain", 0.5)),
            "kind": "cgb_profile",
            "cgb_role": role,
            "_cgb_samples": load_programmable_wave_nibbles(repo_root, CGB_REF_WAVES[role]),
        }
        for k in ("transpose", "tuneCents", "filterOffset", "attackTrimMs"):
            if int(spec.get(k, 0)) != 0:
                e[k] = int(spec[k])
        if "preferLoop" in spec:
            e["preferLoop"] = bool(spec["preferLoop"])
        out.append(e)
    return out


def note_name(midi):
    midi = int(round(midi))
    return f"{NOTE_NAMES[midi % 12]}{(midi // 12) - 1}"


def cents_to_hz(cents):
    return min(8.176 * math.pow(2.0, cents / 1200.0), 0.45 * SAMPLE_RATE)


def short_wave_name(wsym):
    return wsym.removeprefix("DirectSoundWaveData_")


def detect_audio_player():
    for cmd, extra in [
        ("pw-play", []),
        ("paplay", []),
        ("aplay", ["-q"]),
        ("ffplay", ["-nodisp", "-autoexit", "-loglevel", "quiet"]),
    ]:
        path = shutil.which(cmd)
        if path:
            return [path] + extra
    return None


def parse_preset_names(sf):
    names = {}
    phdrs = sf["phdrs"]
    for i in range(len(phdrs) - 1):
        raw_name, preset, bank = phdrs[i][0], phdrs[i][1], phdrs[i][2]
        name = raw_name.split(b"\x00", 1)[0].decode("latin-1", errors="replace").strip()
        names[(bank, preset)] = name
    return names


def get_sample_name(sf, z):
    if not z:
        return "?"
    if z.get("sampleName"):
        return str(z["sampleName"])
    sid = z.get("sampleId")
    shdrs = sf.get("shdrs")
    if shdrs and sid is not None and 0 <= sid < len(shdrs):
        item = shdrs[sid]
        raw = item[0] if isinstance(item, (tuple, list)) else (item.get("name") if isinstance(item, dict) else None)
        if isinstance(raw, bytes):
            return raw.split(b"\x00", 1)[0].decode("latin-1", errors="replace").strip()
        if isinstance(raw, str):
            return raw.strip()
    return f"sample#{sid}" if sid is not None else "?"


def build_song_usage_index(repo_root):
    usage = {}
    try:
        vg_dir = Path(repo_root) / "sound" / "voicegroups"
        midi_dir = Path(repo_root) / "sound" / "songs" / "midi"
        if not vg_dir.is_dir():
            return usage

        label_re = re.compile(r"^\s*([A-Za-z0-9_]+)\s*:")
        wave_re = re.compile(r"\b(DirectSoundWaveData_[A-Za-z0-9_]+)\b")
        vg_ref_re = re.compile(r"\b(voicegroup[A-Za-z0-9_]*)\b")

        vg_waves = {}
        vg_children = {}
        for inc in vg_dir.glob("*.inc"):
            cur_vg = None
            with open(inc, "r", encoding="utf-8", errors="ignore") as f:
                for line in f:
                    code = line.split("@", 1)[0]
                    ml = label_re.match(code)
                    if ml:
                        cur_vg = ml.group(1)
                        vg_waves.setdefault(cur_vg, set())
                        vg_children.setdefault(cur_vg, set())
                        continue
                    if not cur_vg:
                        continue
                    for w in wave_re.findall(code):
                        vg_waves[cur_vg].add(w)
                    for ref in vg_ref_re.findall(code):
                        if ref != cur_vg:
                            vg_children[cur_vg].add(ref)

        resolved_vg = {}
        for vg in vg_waves:
            seen = set()
            stack = [vg]
            acc = set()
            while stack:
                cur = stack.pop()
                if cur in seen:
                    continue
                seen.add(cur)
                acc.update(vg_waves.get(cur, ()))
                for ch in vg_children.get(cur, ()):
                    if ch not in seen:
                        stack.append(ch)
            resolved_vg[vg] = acc

        grp_re = re.compile(r"\.equ\s+\w+_grp\s*,\s*([A-Za-z0-9_]+)")
        if midi_dir.is_dir():
            for sfile in midi_dir.glob("*.s"):
                song = sfile.stem
                bucket = "mus" if song.startswith("mus_") else ("se" if song.startswith("se_") else None)
                if not bucket:
                    continue
                with open(sfile, "r", encoding="utf-8", errors="ignore") as f:
                    head = f.read(1024)
                mg = grp_re.search(head)
                if not mg:
                    continue
                vg = mg.group(1)
                for w in resolved_vg.get(vg, ()):
                    rec = usage.setdefault(w, {"mus": set(), "se": set()})
                    rec[bucket].add(song)

        for w, rec in usage.items():
            rec["mus"] = sorted(rec["mus"])
            rec["se"] = sorted(rec["se"])
    except Exception:
        return {}
    return usage


def read_gba_wave(bin_path):
    if not bin_path or not os.path.isfile(bin_path):
        return None
    with open(bin_path, "rb") as f:
        raw = f.read()
    if len(raw) <= 16:
        return None
    _typ, stat, freq, lstart, size = struct.unpack_from("<HHIII", raw, 0)
    size = min(size, len(raw) - 16)
    if size <= 0:
        return None
    samples = struct.unpack_from(f"<{size}b", raw, 16)
    looped = ((stat & 0xC000) != 0) and (size > lstart)
    return {
        "samples": samples,
        "freq": freq,
        "sr_c4": float(freq) / 1024.0,
        "loopStart": lstart,
        "size": size,
        "looped": looped,
    }


def apply_fade_out(buf, fade_ms=FADE_OUT_MS):
    n = len(buf)
    if n == 0 or fade_ms <= 0:
        return buf
    fade_n = min(n, int(SAMPLE_RATE * fade_ms / 1000.0))
    if fade_n <= 0:
        return buf
    start = n - fade_n
    inv = 1.0 / float(fade_n)
    for i in range(fade_n):
        buf[start + i] *= 1.0 - (i * inv)
    return buf


def measure_levels(buf):
    if not buf:
        return -99.0, -99.0
    sq = 0.0
    pk = 0.0
    for s in buf:
        a = abs(s)
        if a > pk:
            pk = a
        sq += s * s
    rms = math.sqrt(sq / len(buf))
    rms_db = 20.0 * math.log10(max(1e-6, rms))
    pk_db = 20.0 * math.log10(max(1e-6, pk))
    return rms_db, pk_db


def estimate_pitch_yin(buf, sr=SAMPLE_RATE):
    """Détection de fondamentale YIN (évite les faux positifs d'harmoniques FFT)."""
    if not buf or len(buf) < 600:
        return None
    dec = buf[::2]
    dsr = sr * 0.5
    n = len(dec)
    if n < 300:
        return None
    win_len = min(1100, n)
    start = min(n - win_len, int(n * 0.15)) if n > win_len else 0
    seg = dec[start : start + win_len]

    mean = sum(seg) / len(seg)
    seg = [x - mean for x in seg]
    energy = sum(x * x for x in seg) / len(seg)
    if energy < 1e-6:
        return None

    w = min(400, len(seg) // 2)
    min_tau = 6
    max_tau = min(440, len(seg) - w - 1)
    if max_tau <= min_tau + 2:
        return None

    cmnd = [1.0] * (max_tau + 1)
    running = 0.0
    for tau in range(1, max_tau + 1):
        s = 0.0
        for j in range(0, w, 2):
            diff = seg[j] - seg[j + tau]
            s += diff * diff
        running += s
        cmnd[tau] = (s * tau / running) if running > 1e-12 else 1.0

    best_tau = -1
    for tau in range(min_tau, max_tau):
        if cmnd[tau] < 0.16:
            while tau + 1 < max_tau and cmnd[tau + 1] < cmnd[tau]:
                tau += 1
            best_tau = tau
            break

    if best_tau < 0:
        cand = min(range(min_tau, max_tau), key=lambda t: cmnd[t])
        if cmnd[cand] < 0.28:
            best_tau = cand
        else:
            return None

    if 1 <= best_tau < max_tau:
        y0, y1, y2 = cmnd[best_tau - 1], cmnd[best_tau], cmnd[best_tau + 1]
        denom = y0 - 2.0 * y1 + y2
        shift = 0.5 * (y0 - y2) / denom if abs(denom) > 1e-12 else 0.0
        tau_ref = best_tau + max(-0.5, min(0.5, shift))
    else:
        tau_ref = float(best_tau)

    freq = dsr / max(1.0, tau_ref)
    if freq < 35.0 or freq > 4500.0:
        return None
    midi = 69.0 + 12.0 * math.log2(freq / 440.0)
    return freq, midi


def apply_rbj_biquad_hq(buf, z, velocity):
    """Réplique 1:1 le biquad RBJ 2-pôles + modEnv de src/platform/audio/hq_mixer.c."""
    fc_cents = float(z.get("filterFcCents", 13500))
    mod_cents = float(z.get("filterModCents", 0))
    vel_cents = float(z.get("filterVelCents", 0))
    q_cb = float(z.get("filterQ_cB", 0))
    vel_neg = bool(z.get("filterVelNeg", False))
    mod_sus = 1.0 - float(z.get("modEnvSustain", 0)) / 1000.0
    mod_decay = float(z.get("modEnvDecayCoeff", 0.0))

    active = (fc_cents < 13200.0) or (q_cb > 0.0) or (vel_cents != 0.0)
    if not active or not buf:
        return buf, False, cents_to_hz(fc_cents)

    vel_norm = max(0.0, min(1.0, float(velocity) / 127.0))
    vel_factor = (1.0 - vel_norm) if vel_neg else vel_norm
    q_lin = 0.70710678 * math.pow(10.0, q_cb / 200.0)
    mod_env = 1.0
    z1 = 0.0
    z2 = 0.0
    first_fc_hz = cents_to_hz(fc_cents)

    out = [0.0] * len(buf)
    for start in range(0, len(buf), BLOCK_SAMPLES):
        eff_cents = max(1500.0, min(13500.0, fc_cents + mod_env * mod_cents + vel_factor * vel_cents))
        fc_hz = min(8.176 * math.pow(2.0, eff_cents / 1200.0), 0.45 * SAMPLE_RATE)
        if start == 0:
            first_fc_hz = fc_hz

        w0 = 2.0 * math.pi * fc_hz / float(SAMPLE_RATE)
        cos_w0 = math.cos(w0)
        alpha = math.sin(w0) / (2.0 * max(0.1, q_lin))
        inv_a0 = 1.0 / (1.0 + alpha)
        b0 = ((1.0 - cos_w0) * 0.5) * inv_a0
        b1 = (1.0 - cos_w0) * inv_a0
        b2 = b0
        a1 = (-2.0 * cos_w0) * inv_a0
        a2 = (1.0 - alpha) * inv_a0

        end = min(len(buf), start + BLOCK_SAMPLES)
        for i in range(start, end):
            x = buf[i]
            y = b0 * x + z1
            z1 = b1 * x - a1 * y + z2
            z2 = b2 * x - a2 * y
            out[i] = y

        mod_env = mod_sus + (mod_env - mod_sus) * mod_decay

    return out, True, first_fc_hz


def render_gba(gba_info, test_note, is_drum, max_duration_s=RENDER_DURATION_S, fade_ms=FADE_OUT_MS):
    if not gba_info:
        return [], -99.0, -99.0
    samples = gba_info["samples"]
    size = gba_info["size"]
    lstart = gba_info["loopStart"]
    looped = gba_info["looped"] and (not is_drum)
    sr_c4 = max(1000.0, gba_info["sr_c4"])
    sr_play = sr_c4 if is_drum else sr_c4 * math.pow(2.0, (test_note - 60.0) / 12.0)
    step = sr_play / float(SAMPLE_RATE)

    max_out = int(SAMPLE_RATE * max_duration_s)
    if not looped:
        n_out = min(max_out, max(1, int((size - 1) / max(1e-6, step))))
    else:
        n_out = max_out

    loop_len = size - lstart
    out = [0.0] * n_out
    pos = 0.0
    inv128 = 1.0 / 128.0
    for i in range(n_out):
        idx = int(pos)
        if looped and idx >= size:
            idx = lstart + ((idx - lstart) % loop_len)
        elif idx >= size:
            out = out[:i]
            break
        frac = pos - int(pos)
        s0 = samples[idx] * inv128
        nidx = idx + 1
        if nidx >= size:
            nidx = lstart if looped else idx
        s1 = samples[nidx] * inv128
        out[i] = s0 + (s1 - s0) * frac
        pos += step

    rms_db, pk_db = measure_levels(out)
    return apply_fade_out(out, fade_ms), rms_db, pk_db


def select_sf2_zone(sf, bank, preset, midi_key, velocity, is_drum, prefer_loop):
    resolved = sf_mod.extract_preset_zones(sf, bank, preset)
    if not resolved:
        return None
    if is_drum:
        matches = [z for z in resolved if z["keyLo"] <= midi_key <= z["keyHi"]]
        if not matches:
            return None
        z = dict(matches[0])
        z["looped"] = False
        return z
    if prefer_loop and any(z["looped"] for z in resolved):
        resolved = sorted(
            resolved,
            key=lambda z: (0 if z["looped"] else 1, -round(z["gain"], 3), z["keyHi"] - z["keyLo"], -z["velHi"]),
        )
    else:
        resolved = [dict(z, looped=False) for z in resolved]
    matches = [z for z in resolved if z["keyLo"] <= midi_key <= z["keyHi"] and z["velLo"] <= velocity <= z["velHi"]]
    if not matches:
        matches = [z for z in resolved if z["keyLo"] <= midi_key <= z["keyHi"]]
    if not matches:
        matches = sorted(resolved, key=lambda z: min(abs(midi_key - z["keyLo"]), abs(midi_key - z["keyHi"])))
    return dict(matches[0])


def render_hq(
    sf, gba_bin_path, entry, test_note, velocity, pcm_cache,
    max_duration_s=RENDER_DURATION_S, fade_ms=FADE_OUT_MS, use_biquad=True,
):
    wave_sym = entry["wave"]
    bank = int(entry["bank"])
    preset = int(entry["preset"])
    is_drum = bool(entry.get("drum", bank == 128))
    drum_key = int(entry.get("drumKey", 60)) if is_drum else 0
    prefer_loop = bool(entry.get("preferLoop", not is_drum))
    transpose = int(entry.get("transpose", 0))
    tune_cents = int(entry.get("tuneCents", 0))
    filter_offset = int(entry.get("filterOffset", 0))
    attack_trim_ms = max(0, int(entry.get("attackTrimMs", 0)))
    gain_trim = float(entry.get("gain", 1.0))

    target_key = drum_key if is_drum else max(0, min(127, test_note + transpose))
    z = select_sf2_zone(sf, bank, preset, target_key, velocity, is_drum, prefer_loop)
    meta = {
        "zone": z,
        "target_key": target_key,
        "clamped": (not is_drum) and (test_note + transpose != target_key),
        "norm_gain": 0.0,
        "rms_ratio": 0.0,
        "eff_gain": 0.0,
        "srate": 0,
        "looped": False,
        "clipped": False,
        "filter_active": False,
        "filter_fc_hz": 21600.0,
        "rms_db": -99.0,
        "peak_db": -99.0,
    }
    if not z:
        return [], meta

    if filter_offset != 0:
        eff_fc = max(1500, min(13500, int(z.get("filterFcCents", 13500)) + filter_offset))
        z = dict(z, filterFcCents=eff_fc)

    drum_baked = None
    if is_drum:
        drum_res = sf_mod.extract_preset_zones(sf, bank, preset) or []
        drum_baked = sf_mod.bake_drum_pcm(sf, drum_res, drum_key, filter_offset=filter_offset)

    if drum_baked is not None:
        pcm, srate, z = drum_baked
        l_start = l_end = 0
        if attack_trim_ms > 0:
            pcm, l_start, l_end = sf_mod.apply_attack_trim(pcm, l_start, l_end, srate, attack_trim_ms)
    else:
        cache_key = (z["sampleId"], z["startOff"], z["endOff"], z["loopStartOff"], z["loopEndOff"], z["looped"], attack_trim_ms)
        if cache_key not in pcm_cache:
            raw_pcm, raw_ls, raw_le, raw_sr = sf_mod.load_zone_pcm(sf, z)
            if attack_trim_ms > 0:
                raw_pcm, raw_ls, raw_le = sf_mod.apply_attack_trim(raw_pcm, raw_ls, raw_le, raw_sr, attack_trim_ms)
            pcm_cache[cache_key] = (raw_pcm, raw_ls, raw_le, raw_sr)
        pcm, l_start, l_end, srate = pcm_cache[cache_key]
    if not pcm:
        return [], meta

    norm_gain, decaying = sf_mod.compute_postfilter_zone_gain(pcm, l_start, l_end, srate, z, is_drum, drum_key)
    gba_rms = sf_mod.measure_gba_wave_rms(gba_bin_path, wave_sym, is_drum, (not prefer_loop) or decaying)
    rms_ratio = max(0.35, min(2.60, gba_rms / max(1e-4, sf_mod.HQ_REF_RMS)))
    eff_gain = norm_gain * rms_ratio * gain_trim

    looped = (l_end > l_start) and (not is_drum)
    total_cents = float(z.get("totalTuneCents", 0)) + float(tune_cents)
    play_rate = float(srate) * math.pow(2.0, (target_key - z["rootKey"] + total_cents / 100.0) / 12.0)
    step = max(0.02, play_rate / float(SAMPLE_RATE))

    lframes = len(pcm)
    max_out = int(SAMPLE_RATE * max_duration_s)
    if not looped:
        n_out = min(max_out, max(1, int((lframes - 1) / max(1e-6, step))))
    else:
        n_out = max_out

    loop_len = l_end - l_start
    raw_out = [0.0] * n_out
    pos = 0.0
    inv32k = 1.0 / 32768.0
    for i in range(n_out):
        idx = int(pos)
        if looped and idx >= l_end:
            idx = l_start + ((idx - l_start) % loop_len)
        elif idx >= lframes:
            raw_out = raw_out[:i]
            break
        frac = pos - int(pos)
        s0 = pcm[idx] * inv32k
        nidx = idx + 1
        if looped and nidx >= l_end:
            nidx = l_start
        elif nidx >= lframes:
            nidx = idx
        raw_out[i] = s0 + (pcm[nidx] * inv32k - s0) * frac
        pos += step

    if use_biquad:
        filt_out, flt_active, fc_hz = apply_rbj_biquad_hq(raw_out, z, velocity)
    else:
        filt_out, flt_active, fc_hz = raw_out, False, cents_to_hz(float(z.get("filterFcCents", 13500)))

    unclamped = [s * eff_gain for s in filt_out]
    rms_db, pk_db = measure_levels(unclamped)
    clipped = (pk_db > 0.0)
    out = [max(-1.0, min(1.0, v)) for v in unclamped]
    meta.update({
        "zone": z,
        "norm_gain": norm_gain,
        "rms_ratio": rms_ratio,
        "eff_gain": eff_gain,
        "srate": srate,
        "looped": looped,
        "clipped": clipped,
        "filter_active": flt_active,
        "filter_fc_hz": fc_hz,
        "rms_db": rms_db,
        "peak_db": pk_db,
    })
    return apply_fade_out(out, fade_ms), meta


def write_wav(path, samples):
    pcm16 = [max(-32767, min(32767, int(round(s * 32767.0)))) for s in samples]
    with wave.open(path, "wb") as wf:
        wf.setnchannels(1)
        wf.setsampwidth(2)
        wf.setframerate(SAMPLE_RATE)
        wf.writeframes(struct.pack(f"<{len(pcm16)}h", *pcm16))


def canonical_entry(entry):
    is_drum = bool(entry.get("drum", int(entry["bank"]) == 128))
    out = {
        "wave": entry["wave"],
        "bank": int(entry["bank"]),
        "preset": int(entry["preset"]),
    }
    if is_drum:
        out["drum"] = True
        if "drumKey" in entry:
            out["drumKey"] = int(entry["drumKey"])
    if "preferLoop" in entry:
        out["preferLoop"] = bool(entry["preferLoop"])
    tr = int(entry.get("transpose", 0))
    if tr != 0:
        out["transpose"] = tr
    tc = int(entry.get("tuneCents", 0))
    if tc != 0:
        out["tuneCents"] = tc
    fo = int(entry.get("filterOffset", 0))
    if fo != 0:
        out["filterOffset"] = fo
    atm = max(0, int(entry.get("attackTrimMs", 0)))
    if atm > 0:
        out["attackTrimMs"] = atm
    out["gain"] = round(float(entry.get("gain", 1.0)), 3)
    return out


def entries_equal(a, b):
    return canonical_entry(a) == canonical_entry(b)


def format_mapping_entry_line(indent, entry):
    c = canonical_entry(entry)
    parts = [
        f'"wave": {json.dumps(c["wave"])}',
        f'"bank": {c["bank"]}',
        f'"preset": {c["preset"]}',
    ]
    if c.get("drum"):
        parts.append('"drum": true')
        if "drumKey" in c:
            parts.append(f'"drumKey": {c["drumKey"]}')
    if "preferLoop" in c:
        parts.append(f'"preferLoop": {"true" if c["preferLoop"] else "false"}')
    if "transpose" in c:
        parts.append(f'"transpose": {c["transpose"]}')
    if "tuneCents" in c:
        parts.append(f'"tuneCents": {c["tuneCents"]}')
    if "filterOffset" in c:
        parts.append(f'"filterOffset": {c["filterOffset"]}')
    parts.append(f'"gain": {c["gain"]}')
    return f'{indent}{{ {", ".join(parts)} }}'


def apply_mapping_updates_to_text(orig_text, orig_entries, cur_entries):
    wave_re = re.compile(r'"wave"\s*:\s*"([^"]+)"')
    orig_by_wave = {e["wave"]: e for e in orig_entries}
    cur_by_wave = {e["wave"]: e for e in cur_entries}

    out_lines = []
    for line in orig_text.splitlines():
        m = wave_re.search(line)
        if m:
            wsym = m.group(1)
            if wsym in cur_by_wave and not entries_equal(cur_by_wave[wsym], orig_by_wave[wsym]):
                stripped = line.rstrip()
                has_comma = stripped.endswith(",")
                indent = line[: len(line) - len(line.lstrip())]
                new_line = format_mapping_entry_line(indent, cur_by_wave[wsym])
                if has_comma:
                    new_line += ","
                out_lines.append(new_line)
                continue
        out_lines.append(line)

    result = "\n".join(out_lines)
    if orig_text.endswith("\n"):
        result += "\n"

    # Update cgbPresets if any CGB profile entry was modified
    cgb_orig = {e["cgb_role"]: e for e in orig_entries if e.get("kind") == "cgb_profile"}
    cgb_cur = {e["cgb_role"]: e for e in cur_entries if e.get("kind") == "cgb_profile"}
    cgb_changed = {
        role: cgb_cur[role]
        for role in ("square", "waveSine", "waveSquare", "waveSaw")
        if role in cgb_cur and role in cgb_orig and not entries_equal(cgb_cur[role], cgb_orig[role])
    }
    if cgb_changed:
        data = json.loads(result)
        cgb_cfg = data.get("cgbPresets") or {}
        if "square" in cgb_changed:
            sq = cgb_changed["square"]
            cgb_cfg["square"] = {"bank": int(sq["bank"]), "preset": int(sq["preset"]), "gain": round(float(sq.get("gain", 0.75)), 3)}
            for k in ("transpose", "tuneCents", "filterOffset", "attackTrimMs"):
                if int(sq.get(k, 0)) != 0:
                    cgb_cfg["square"][k] = int(sq[k])
        if "waveSaw" in cgb_changed:
            ws = cgb_changed["waveSaw"]
            cgb_cfg["waveDefault"] = {"bank": int(ws["bank"]), "preset": int(ws["preset"]), "gain": round(float(ws.get("gain", 0.45)), 3)}
        role_waves = {
            "waveSine": {"ProgrammableWaveData_1", "ProgrammableWaveData_2", "ProgrammableWaveData_14", "ProgrammableWaveData_15", "ProgrammableWaveData_16"},
            "waveSquare": {"ProgrammableWaveData_6", "ProgrammableWaveData_7", "ProgrammableWaveData_8"},
            "waveSaw": {f"ProgrammableWaveData_{i}" for i in (3, 4, 5, 9, 10, 11, 12, 13, 17, 18, 19, 20, 21, 22, 23, 24, 25)},
        }
        ov = cgb_cfg.get("waveOverrides") or {}
        for role, wset in role_waves.items():
            if role in cgb_changed:
                ce = cgb_changed[role]
                for wsym in wset:
                    if wsym in ov:
                        ov[wsym]["bank"] = int(ce["bank"])
                        ov[wsym]["preset"] = int(ce["preset"])
                        ov[wsym]["gain"] = round(float(ce.get("gain", 0.5)), 3)
        cgb_cfg["waveOverrides"] = ov
        data["cgbPresets"] = cgb_cfg
        result = json.dumps(data, indent=2, ensure_ascii=False) + "\n"

    json.loads(result)
    return result


def load_progress():
    if PROGRESS_FILE.is_file():
        try:
            with open(PROGRESS_FILE, "r", encoding="utf-8") as f:
                return set(json.load(f).get("verified", []))
        except Exception:
            return set()
    return set()


def save_progress(verified):
    try:
        PROGRESS_FILE.parent.mkdir(parents=True, exist_ok=True)
        with open(PROGRESS_FILE, "w", encoding="utf-8") as f:
            json.dump({"verified": sorted(verified)}, f, indent=2)
    except Exception:
        pass


def vu_bar(db, width=16):
    frac = max(0.0, min(1.0, (db + 48.0) / 48.0))
    filled = int(round(frac * width))
    return "█" * filled + "░" * (width - filled)


def safe_add(win, y, x, text, attr=0):
    h, w = win.getmaxyx()
    if y < 0 or y >= h or x >= w:
        return
    avail = w - x - 1
    if avail <= 0:
        return
    try:
        win.addnstr(y, x, text, avail, attr)
    except curses.error:
        pass


def run_self_test(sf, orig_text, entries, gba_bins):
    t0 = time.monotonic()
    pcm_cache = {}
    ok = 0
    failures = []
    for entry in entries:
        wsym = entry["wave"]
        is_drum = bool(entry.get("drum", int(entry["bank"]) == 128))
        test_note = int(entry.get("drumKey", 60)) if is_drum else 60
        gba_path = gba_bins.get(wsym)
        gba_info = read_gba_wave(gba_path)
        if not gba_info:
            failures.append((wsym, "GBA .bin introuvable"))
            continue
        buf_a, _, _ = render_gba(gba_info, test_note, is_drum, max_duration_s=0.25)
        buf_b, meta = render_hq(sf, gba_path, entry, test_note, 112, pcm_cache, max_duration_s=0.25, use_biquad=True)
        if not buf_a or not buf_b or not meta["zone"]:
            failures.append((wsym, f"Zone HQ introuvable ({entry['bank']}:{entry['preset']})"))
            continue
        ok += 1

    reformatted = apply_mapping_updates_to_text(orig_text, entries, [dict(e) for e in entries])
    diff_zero = reformatted == orig_text

    # Verify the 4 CGB profiles
    cgb_ok = 0
    cgb_entries = build_cgb_profile_entries(orig_text, REPO_ROOT)
    for ce in cgb_entries:
        ba = render_cgb_ref_a(ce["cgb_role"], ce.get("_cgb_samples"), 60, 112, max_duration_s=0.15)
        bb, meta = render_hq(sf, None, ce, 60, 112, pcm_cache, max_duration_s=0.15, use_biquad=True)
        if ba and bb and meta.get("zone"):
            cgb_ok += 1
        else:
            failures.append((ce["wave"], f"zone HQ introuvable ({ce['bank']}:{ce['preset']})"))

    drum_entries = [e for e in entries if e.get("drum") or "drumKey" in e]
    drums_ok = 0
    for de in drum_entries:
        dk = int(de.get("drumKey", 60))
        kz = [z for z in (sf_mod.extract_preset_zones(sf, int(de["bank"]), int(de["preset"])) or []) if z["keyLo"] <= dk <= z["keyHi"]]
        if not kz:
            failures.append((de["wave"], f"MUTE: aucune zone drum k={dk}"))
            continue
        baked = sf_mod.bake_drum_pcm(sf, kz, dk, int(de.get("filterOffset", 0)))
        if baked is not None:
            bpcm, bsr, _ = baked
        else:
            z0 = select_sf2_zone(sf, int(de["bank"]), int(de["preset"]), dk, 100, True, False)
            if not z0:
                failures.append((de["wave"], f"MUTE: zone None k={dk}"))
                continue
            bpcm, _, _, bsr = sf_mod.load_zone_pcm(sf, z0)
        pk_i = max((abs(s) for s in bpcm), default=0) if bpcm else 0
        pk_db = 20.0 * math.log10(max(pk_i / 32768.0, 1e-9)) if pk_i > 0 else -99.0
        thresh = pk_i * math.pow(10.0, -30.0 / 20.0)
        first_idx = next((i for i, s in enumerate(bpcm) if abs(s) >= thresh), -1) if pk_i > 0 else -1
        first_ms = (first_idx * 1000.0 / bsr) if (first_idx >= 0 and bsr > 0) else 9999.0
        if pk_db < -25.0:
            failures.append((de["wave"], f"MUTE: pk={pk_db:+.2f} dB"))
        elif first_ms > 20.0:
            failures.append((de["wave"], f"LAG: first_30dB={first_ms:.1f} ms"))
        else:
            drums_ok += 1

    dt = time.monotonic() - t0
    print(f"[self-test] {ok}/{len(entries)} DS OK + {cgb_ok}/{len(cgb_entries)} CGB OK + {drums_ok}/{len(drum_entries)} drums OK (biquad 1:1 actif), {len(failures)} échecs, diff_zero={diff_zero}, {dt:.2f}s")
    for wsym, reason in failures:
        print(f"  FAIL: {wsym}: {reason}")
    return 0 if (not failures and diff_zero) else 1


class TunerApp:
    def __init__(self, sf, preset_names, gba_bins, usage_idx, mapping_path, orig_text, orig_entries, player, init_filter):
        self.sf = sf
        self.preset_names = preset_names
        self.preset_list = sorted(preset_names.items())
        self.gba_bins = gba_bins
        self.gba_cache = {}
        self.usage_idx = usage_idx
        self.mapping_path = mapping_path
        self.orig_text = orig_text
        self.orig_entries = [dict(e) for e in orig_entries]
        cgb_profiles = build_cgb_profile_entries(orig_text, REPO_ROOT)
        self.orig_entries.extend(dict(e) for e in cgb_profiles)
        self.entries = [dict(e) for e in self.orig_entries]
        self.player = player
        self.pcm_cache = {}
        self.analysis_cache = {}
        self.verified = load_progress()

        self.filter_mode_idx = 0
        self.text_filter = init_filter.strip()
        self.active_indices = []
        self.pos = 0
        self.list_scroll = 0
        self.note_idx = 2  # MIDI 60 (C4)
        self.vel_idx = 2   # Velocity 112
        self.use_biquad = True
        self.auto_play = True
        self.status_msg = "Biquad RBJ 1:1 actif — g/h: gain ±0.005 | u/i: cents ±5 | z/s: filtre ±200c | y: vélocité"
        self.status_level = "info"
        self.last_proc = None
        self.tmpdir = tempfile.mkdtemp(prefix="hq_tuner_")
        self.rebuild_active_indices()

    def cleanup(self):
        self.stop_audio()
        shutil.rmtree(self.tmpdir, ignore_errors=True)

    def stop_audio(self):
        if self.last_proc and self.last_proc.poll() is None:
            self.last_proc.terminate()
            try:
                self.last_proc.wait(timeout=0.15)
            except subprocess.TimeoutExpired:
                self.last_proc.kill()
        self.last_proc = None

    def play_buf(self, buf, tag):
        self.stop_audio()
        if not buf or not self.player:
            return
        wav_path = os.path.join(self.tmpdir, f"{tag}.wav")
        write_wav(wav_path, buf)
        self.last_proc = subprocess.Popen(self.player + [wav_path], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

    def get_gba_info(self, wsym):
        if wsym not in self.gba_cache:
            self.gba_cache[wsym] = read_gba_wave(self.gba_bins.get(wsym))
        return self.gba_cache[wsym]

    def is_modified(self, idx):
        return not entries_equal(self.entries[idx], self.orig_entries[idx])

    def has_unsaved(self):
        return any(self.is_modified(i) for i in range(len(self.entries)))

    def get_test_note(self, entry):
        is_drum = bool(entry.get("drum", int(entry["bank"]) == 128))
        return int(entry.get("drumKey", 60)) if is_drum else TEST_NOTES[self.note_idx]

    def get_velocity(self):
        return TEST_VELOCITIES[self.vel_idx]

    def analyze(self, entry, test_note):
        vel = self.get_velocity()
        c = canonical_entry(entry)
        key = (entry.get("kind", "ds"), entry.get("cgb_role", ""), json.dumps(c, sort_keys=True), test_note, vel, self.use_biquad)
        if key in self.analysis_cache:
            return self.analysis_cache[key]

        wsym = entry["wave"]
        is_cgb = entry.get("kind") == "cgb_profile"
        is_drum = (not is_cgb) and bool(entry.get("drum", int(entry["bank"]) == 128))
        gba_path = self.gba_bins.get(wsym)
        gba_info = None if is_cgb else self.get_gba_info(wsym)

        win_s = 0.15 if is_drum else ANALYZE_DURATION_S
        if is_cgb:
            buf_a = render_cgb_ref_a(entry.get("cgb_role", "square"), entry.get("_cgb_samples"), test_note, vel, max_duration_s=win_s, fade_ms=0)
            pk_lin = max((abs(v) for v in buf_a), default=0.0)
            rms_lin = math.sqrt(sum(v * v for v in buf_a) / max(1, len(buf_a)))
            rms_a = 20.0 * math.log10(max(1e-9, rms_lin))
            pk_a = 20.0 * math.log10(max(1e-9, pk_lin))
        else:
            buf_a, rms_a, pk_a = render_gba(gba_info, test_note, is_drum, max_duration_s=win_s, fade_ms=0)
        buf_b, meta = render_hq(
            self.sf, gba_path, entry, test_note, vel, self.pcm_cache,
            max_duration_s=win_s, fade_ms=0, use_biquad=self.use_biquad,
        )

        pitch_a = None if is_drum else estimate_pitch_yin(buf_a)
        pitch_b = None if is_drum else estimate_pitch_yin(buf_b)
        delta_st = (pitch_b[1] - pitch_a[1]) if (pitch_a and pitch_b) else None
        delta_db = (meta["rms_db"] - rms_a) if (buf_a and buf_b) else None
        delta_pk = (meta["peak_db"] - pk_a) if (buf_a and buf_b) else None

        suspect_reasons = []
        if not meta["zone"]:
            suspect_reasons.append("Zone SF2 introuvable")
        if meta["clipped"]:
            suspect_reasons.append(f"CLIP {meta['peak_db']:+.1f} dB")
        if meta["clamped"]:
            suspect_reasons.append("Note clampée 0..127")
        if delta_st is not None and abs(delta_st) > 0.75:
            suspect_reasons.append(f"Pitch {delta_st:+.2f} st")
        if not is_drum and delta_db is not None and abs(delta_db) > 4.5:
            suspect_reasons.append(f"Volume {delta_db:+.1f} dB")
        elif is_drum and delta_pk is not None and abs(delta_pk) > 6.0:
            suspect_reasons.append(f"Peak {delta_pk:+.1f} dB")

        res = {
            "gba_info": gba_info,
            "rms_a": rms_a,
            "peak_a": pk_a,
            "pitch_a": pitch_a,
            "pitch_b": pitch_b,
            "delta_st": delta_st,
            "delta_db": delta_db,
            "meta": meta,
            "suspect_reasons": suspect_reasons,
        }
        self.analysis_cache[key] = res
        return res

    def is_quick_suspect(self, idx):
        e = self.entries[idx]
        if abs(int(e.get("transpose", 0))) >= 24:
            return True
        c = canonical_entry(e)
        key = (json.dumps(c, sort_keys=True), self.get_test_note(e), self.get_velocity(), self.use_biquad)
        cached = self.analysis_cache.get(key)
        return bool(cached and cached["suspect_reasons"])

    def rebuild_active_indices(self, keep_wave=None):
        mode = FILTER_MODES[self.filter_mode_idx]
        needle = self.text_filter.lower()
        out = []
        for i, e in enumerate(self.entries):
            wsym = e["wave"]
            if needle and needle not in wsym.lower():
                continue
            is_cgb = e.get("kind") == "cgb_profile"
            is_drum = (not is_cgb) and bool(e.get("drum", int(e["bank"]) == 128))
            if mode == "CGB" and not is_cgb:
                continue
            elif mode == "Non vérifiés" and wsym in self.verified:
                continue
            elif mode == "Modifiés" and not self.is_modified(i):
                continue
            elif mode == "Mélodiques" and (is_drum or is_cgb):
                continue
            elif mode == "Drums" and (not is_drum or is_cgb):
                continue
            elif mode == "Suspects":
                if is_cgb:
                    continue
                info = self.analyze(e, self.get_test_note(e))
                if not info["suspect_reasons"] and abs(int(e.get("transpose", 0))) < 24:
                    continue
            out.append(i)
        self.active_indices = out
        if keep_wave and out:
            for p, idx in enumerate(out):
                if self.entries[idx]["wave"] == keep_wave:
                    self.pos = p
                    return
        self.pos = min(self.pos, max(0, len(out) - 1))

    def play_action(self, mode, override_entry=None):
        if not self.active_indices and override_entry is None:
            return
        e = override_entry if override_entry is not None else self.entries[self.active_indices[self.pos]]
        wsym = e["wave"]
        is_drum = bool(e.get("drum", int(e["bank"]) == 128))
        test_note = self.get_test_note(e)
        vel = self.get_velocity()
        gba_path = self.gba_bins.get(wsym)
        gba_info = self.get_gba_info(wsym)

        if mode == "a":
            if e.get("kind") == "cgb_profile":
                buf_a = render_cgb_ref_a(e.get("cgb_role", "square"), e.get("_cgb_samples"), test_note, vel)
                self.play_buf([v * 0.5 for v in buf_a], "a")
                self.status_msg = f"Lecture A (GBA CGB natif, Mon -6dB) — {note_name(test_note)}"
            else:
                buf_a, _, _ = render_gba(gba_info, test_note, is_drum)
                self.play_buf([v * 0.5 for v in buf_a], "a")
                self.status_msg = f"Lecture A (GBA 8-bit, Mon -6dB) — {note_name(test_note)}"
        elif mode == "b":
            buf_b, _ = render_hq(self.sf, gba_path, e, test_note, vel, self.pcm_cache, use_biquad=self.use_biquad)
            self.play_buf([v * 0.5 for v in buf_b], "b")
            self.status_msg = f"Lecture B (HQ {e['bank']}:{e['preset']}, vel={vel}, Mon -6dB) — {note_name(test_note)}"
        elif mode == "ab":
            buf_a, _, _ = render_gba(gba_info, test_note, is_drum)
            buf_b, _ = render_hq(self.sf, gba_path, e, test_note, vel, self.pcm_cache, use_biquad=self.use_biquad)
            gap = [0.0] * int(SAMPLE_RATE * GAP_MS / 1000.0)
            self.play_buf([v * 0.5 for v in buf_a] + gap + [v * 0.5 for v in buf_b], "ab")
            self.status_msg = f"Lecture A (GBA) -> B (HQ, vel={vel}, Mon -6dB) — {note_name(test_note)}"
        elif mode == "mix":
            buf_a, _, _ = render_gba(gba_info, test_note, is_drum)
            buf_b, _ = render_hq(self.sf, gba_path, e, test_note, vel, self.pcm_cache, use_biquad=self.use_biquad)
            n = max(len(buf_a), len(buf_b))
            mix = [0.0] * n
            for i in range(n):
                va = buf_a[i] if i < len(buf_a) else 0.0
                vb = buf_b[i] if i < len(buf_b) else 0.0
                mix[i] = max(-1.0, min(1.0, 0.55 * (va + vb)))
            self.play_buf(mix, "mix")
            self.status_msg = f"Lecture A+B superposés (test accordage) — {note_name(test_note)}"
        self.status_level = "info"

    def init_colors(self):
        curses.start_color()
        curses.use_default_colors()
        curses.init_pair(1, curses.COLOR_CYAN, -1)
        curses.init_pair(2, curses.COLOR_GREEN, -1)
        curses.init_pair(3, curses.COLOR_YELLOW, -1)
        curses.init_pair(4, curses.COLOR_RED, -1)
        curses.init_pair(5, curses.COLOR_MAGENTA, -1)
        curses.init_pair(6, curses.COLOR_BLACK, curses.COLOR_CYAN)

    def draw(self, stdscr):
        stdscr.erase()
        h, w = stdscr.getmaxyx()
        c_accent = curses.color_pair(1) | curses.A_BOLD
        c_ok = curses.color_pair(2) | curses.A_BOLD
        c_warn = curses.color_pair(3) | curses.A_BOLD
        c_err = curses.color_pair(4) | curses.A_BOLD
        c_mag = curses.color_pair(5) | curses.A_BOLD
        c_sel = curses.color_pair(6) | curses.A_BOLD
        c_dim = curses.A_DIM

        n_mod = sum(1 for i in range(len(self.entries)) if self.is_modified(i))
        mode_str = FILTER_MODES[self.filter_mode_idx]
        if self.text_filter:
            mode_str += f":'{self.text_filter}'"
        bq_str = "ON" if self.use_biquad else "BYPASS"
        ap_str = "ON" if self.auto_play else "OFF"
        header = (
            f" HQ TUNER v2 | OK:{len(self.verified)}/{len(self.entries)} | Mod:{n_mod} "
            f"| Filtre:{mode_str} | Vel:{self.get_velocity()} | Biquad:{bq_str} | Auto:{ap_str} "
        )
        safe_add(stdscr, 0, 0, header.ljust(w - 1), c_sel)

        footer_lines = 5
        body_top = 1
        body_h = max(6, h - body_top - footer_lines)

        split = w >= 100
        left_w = max(34, min(44, w // 3)) if split else w
        right_x = left_w + 1 if split else 0
        right_w = (w - right_x) if split else w

        if split:
            if self.active_indices:
                if self.pos < self.list_scroll:
                    self.list_scroll = self.pos
                elif self.pos >= self.list_scroll + body_h:
                    self.list_scroll = self.pos - body_h + 1
            for row in range(body_h):
                li = self.list_scroll + row
                y = body_top + row
                safe_add(stdscr, y, left_w, "│", c_dim)
                if li >= len(self.active_indices):
                    continue
                idx = self.active_indices[li]
                e = self.entries[idx]
                wsym = e["wave"]
                mark = "✓" if wsym in self.verified else ("*" if self.is_modified(idx) else ("!" if self.is_quick_suspect(idx) else " "))
                tr = int(e.get("transpose", 0))
                tr_s = f"{tr:+3d}" if tr != 0 else "  0"
                tag = f"{int(e['bank'])}:{int(e['preset'])}"
                name_max = max(10, left_w - 18)
                sname = short_wave_name(wsym)[:name_max]
                line = f"{mark} {idx + 1:02d} {sname:<{name_max}} {tag:>6} {tr_s}"
                if li == self.pos:
                    attr = c_sel
                elif wsym in self.verified:
                    attr = curses.color_pair(2)
                elif self.is_modified(idx):
                    attr = curses.color_pair(3)
                elif self.is_quick_suspect(idx):
                    attr = curses.color_pair(4)
                else:
                    attr = 0
                safe_add(stdscr, y, 0, line[:left_w], attr)

        y = body_top
        if not self.active_indices:
            safe_add(stdscr, y + 1, right_x + 2, "Aucun instrument ne correspond au filtre actuel.", c_warn)
            safe_add(stdscr, y + 2, right_x + 2, "Appuie sur [Tab] ou [f] puis Entrée pour revenir à la liste complète.", c_dim)
        else:
            idx = self.active_indices[self.pos]
            e = self.entries[idx]
            orig = self.orig_entries[idx]
            wsym = e["wave"]
            bank = int(e["bank"])
            preset = int(e["preset"])
            is_drum = bool(e.get("drum", bank == 128))
            drum_key = int(e.get("drumKey", 60)) if is_drum else 0
            prefer_loop = bool(e.get("preferLoop", not is_drum))
            tr = int(e.get("transpose", 0))
            tc = int(e.get("tuneCents", 0))
            fo = int(e.get("filterOffset", 0))
            gain = float(e.get("gain", 1.0))
            test_note = self.get_test_note(e)
            pname = self.preset_names.get((bank, preset), "???")
            info = self.analyze(e, test_note)
            gba = info["gba_info"]
            meta = info["meta"]
            z = meta["zone"]

            badges = ["[DRUM]" if is_drum else "[MÉLO]"]
            if wsym in self.verified:
                badges.append("[VÉRIFIÉ ✓]")
            if self.is_modified(idx):
                badges.append("[MODIFIÉ *]")
            safe_add(stdscr, y, right_x + 1, f"[{self.pos + 1}/{len(self.active_indices)}] {wsym}", c_accent)
            y += 1
            bstr = " ".join(badges)
            safe_add(stdscr, y, right_x + 1, bstr, c_ok if wsym in self.verified else (c_warn if self.is_modified(idx) else c_mag))
            if info["suspect_reasons"]:
                safe_add(stdscr, y, right_x + 2 + len(bstr) + 1, "⚠ " + " | ".join(info["suspect_reasons"]), c_err)
            y += 1

            u = self.usage_idx.get(wsym, {"mus": [], "se": []})
            mus_list, se_list = u.get("mus", []), u.get("se", [])
            ex_mus = ", ".join(mus_list[:4]) + ("…" if len(mus_list) > 4 else "")
            head_jeu = f"Jeu : {len(mus_list)} MUS_*"
            safe_add(stdscr, y, right_x + 1, head_jeu, c_accent)
            if ex_mus:
                safe_add(stdscr, y, right_x + 1 + len(head_jeu) + 2, f"({ex_mus})", c_dim)
            y += 1
            if se_list:
                safe_add(stdscr, y, right_x + 1, f"      {len(se_list)} SE_* partagés (attention aux bruitages !)", c_warn)
            else:
                safe_add(stdscr, y, right_x + 1, "      0 SE_* partagé (purement musical)", c_dim)
            y += 1

            safe_add(stdscr, y, right_x + 1, "─" * max(10, right_w - 3), c_dim)
            y += 1

            if gba:
                dur_ms = int(round(1000.0 * gba["size"] / max(1.0, gba["sr_c4"])))
                gba_mode = f"LOOP ({gba['loopStart']}..{gba['size']})" if gba["looped"] else "1-SHOT"
                gba_desc = f"{gba_mode} | {dur_ms} ms | C4={gba['sr_c4']:.0f} Hz | Note={note_name(test_note)} ({test_note})"
            else:
                gba_desc = "(.bin GBA introuvable)"
            safe_add(stdscr, y, right_x + 1, f"A [GBA] : {gba_desc}")
            y += 1

            hq_mode = "LOOP" if meta["looped"] else "1-SHOT"
            safe_add(stdscr, y, right_x + 1, f"B [HQ ] : {bank}:{preset} {pname}  |  {hq_mode} (preferLoop={'ON' if prefer_loop else 'OFF'})", c_mag)
            y += 1

            if is_drum:
                note_part = f"drumKey={drum_key} ({GM_DRUM_NAMES.get(drum_key, 'Drum')})"
            else:
                note_part = f"{note_name(test_note)} {tr:+d}st -> {note_name(meta['target_key'])}"
            safe_add(
                stdscr, y, right_x + 1,
                f"          {note_part} | gain={gain:.3f} | tr={tr:+d} | tc={tc:+d}c | flt={fo:+d}c | atkTrim={max(0, int(e.get('attackTrimMs', 0)))}ms",
            )
            y += 1

            # Filtre biquad
            flt_state = f"ACTIF @ {meta['filter_fc_hz']:.0f} Hz" if meta["filter_active"] else f"INACTIF (fc={meta['filter_fc_hz']:.0f} Hz)"
            q_cb = z.get("filterQ_cB", 0) if z else 0
            safe_add(
                stdscr, y, right_x + 1,
                f"Filtre  : {flt_state}  (Q={q_cb / 10.0:.1f} dB, vel={self.get_velocity()})",
                c_accent if meta["filter_active"] else c_dim,
            )
            y += 1

            # Pitch YIN
            if not is_drum:
                pa, pb = info["pitch_a"], info["pitch_b"]
                pa_s = f"{pa[0]:6.1f} Hz ({note_name(pa[1])})" if pa else "non mesuré"
                pb_s = f"{pb[0]:6.1f} Hz ({note_name(pb[1])})" if pb else "non mesuré"
                safe_add(stdscr, y, right_x + 1, f"Pitch   : A={pa_s}   B={pb_s}")
                y += 1
                if info["delta_st"] is not None:
                    dst = info["delta_st"]
                    oct_hint = f" (~{dst / 12.0:+.1f} oct)" if abs(dst) >= 6.0 else ""
                    if abs(dst) <= 0.15:
                        safe_add(stdscr, y, right_x + 1, f"          Écart pitch : {dst:+.2f} st ({dst * 100:+.0f}c)  [ACCORDÉ ✓]", c_ok)
                    elif abs(dst) <= 0.65:
                        safe_add(stdscr, y, right_x + 1, f"          Écart pitch : {dst:+.2f} st ({dst * 100:+.0f}c)  [AJUSTABLE u/i cents]", c_warn)
                    else:
                        safe_add(stdscr, y, right_x + 1, f"          Écart pitch : {dst:+.2f} st{oct_hint}  [DÉCALÉ — o/p oct, k/l st]", c_err)
                    y += 1

            # Niveaux dBFS + VU-mètres
            safe_add(stdscr, y, right_x + 1, f"Niveaux : A RMS {info['rms_a']:+5.1f} dB  Peak {info['peak_a']:+5.1f} dB  [{vu_bar(info['rms_a'])}]")
            y += 1
            ddb = info["delta_db"]
            ddb_s = f"  Δ {ddb:+.1f} dB" if ddb is not None else ""
            clip_s = f"  [CLIP {meta['peak_db']:+.1f}dB]" if meta["clipped"] else ""
            lvl_attr = c_err if meta["clipped"] else (c_warn if (ddb is not None and abs(ddb) > 4.5) else c_ok)
            safe_add(stdscr, y, right_x + 1, f"          B RMS {meta['rms_db']:+5.1f} dB  Peak {meta['peak_db']:+5.1f} dB  [{vu_bar(meta['rms_db'])}]{ddb_s}{clip_s}", lvl_attr)
            y += 1

            safe_add(stdscr, y, right_x + 1, "─" * max(10, right_w - 3), c_dim)
            y += 1
            if z:
                smp_name = get_sample_name(self.sf, z)
                safe_add(
                    stdscr, y, right_x + 1,
                    f"Zone SF2: \"{smp_name}\" | keys={z['keyLo']}..{z['keyHi']} | vel={z['velLo']}..{z['velHi']} | root={z['rootKey']} ({note_name(z['rootKey'])}) | {meta['srate']} Hz",
                    c_dim,
                )
            else:
                safe_add(stdscr, y, right_x + 1, "Zone SF2: AUCUNE ZONE POUR CETTE NOTE / CE PRESET !", c_err)
            y += 1
            safe_add(
                stdscr, y, right_x + 1,
                f"Calib   : norm={meta['norm_gain']:.3f} × rmsRatio={meta['rms_ratio']:.3f} × gain={gain:.3f}  =>  eff={meta['eff_gain']:.3f}",
                c_dim,
            )
            y += 1

            if self.is_modified(idx):
                diffs = []
                if (int(orig["bank"]), int(orig["preset"])) != (bank, preset):
                    diffs.append(f"preset {orig['bank']}:{orig['preset']}->{bank}:{preset}")
                if int(orig.get("transpose", 0)) != tr:
                    diffs.append(f"tr {int(orig.get('transpose', 0)):+d}->{tr:+d}")
                if int(orig.get("tuneCents", 0)) != tc:
                    diffs.append(f"cents {int(orig.get('tuneCents', 0)):+d}->{tc:+d}")
                if int(orig.get("filterOffset", 0)) != fo:
                    diffs.append(f"flt {int(orig.get('filterOffset', 0)):+d}->{fo:+d}")
                if max(0, int(orig.get("attackTrimMs", 0))) != max(0, int(e.get("attackTrimMs", 0))):
                    diffs.append(f"atkTrim {max(0, int(orig.get('attackTrimMs', 0)))}->{max(0, int(e.get('attackTrimMs', 0)))}ms")
                if round(float(orig.get("gain", 1.0)), 3) != round(gain, 3):
                    diffs.append(f"gain {float(orig.get('gain', 1.0)):.3f}->{gain:.3f}")
                if is_drum and int(orig.get("drumKey", 60)) != drum_key:
                    diffs.append(f"dk {orig.get('drumKey')}->{drum_key}")
                if bool(orig.get("preferLoop", not is_drum)) != prefer_loop:
                    diffs.append(f"loop {bool(orig.get('preferLoop', not is_drum))}->{prefer_loop}")
                safe_add(stdscr, y, right_x + 1, "Diff    : " + " | ".join(diffs), c_warn)

        fy = h - footer_lines
        safe_add(stdscr, fy, 0, "─" * (w - 1), c_dim)
        st_attr = c_ok if self.status_level == "ok" else (c_err if self.status_level == "err" else c_warn)
        safe_add(stdscr, fy + 1, 1, self.status_msg, st_attr)
        safe_add(
            stdscr, fy + 2, 1,
            "Écoute : [Espace] A->B  [a] GBA  [b] HQ  [m] A+B mix  [x] Stop  [t] Auto  [n] Note  [y] Vélocité  [B] Biquad  |  [↑/↓] Liste",
            c_dim,
        )
        safe_add(
            stdscr, fy + 3, 1,
            "Réglage: [←/→] Gain ±0.05  [g/h] Gain ±0.005  [o/p] Oct ±12  [k/l] 1/2-ton ±1  [u/i] Cents ±5 (U/I ±1)  [z/s] Filtre ±200c (Z/S ±50)",
            c_dim,
        )
        safe_add(
            stdscr, fy + 4, 1,
            "Outils : [e] Loop  [c] Preset  [d] DrumKey  |  [v] OK ✓  [f] Chercher  [Tab] Filtre  [r] Reset  [w] Sauver  [q] Quitter",
            c_dim,
        )
        stdscr.refresh()

    def open_preset_picker(self, stdscr, entry):
        query = ""
        cur_bp = (int(entry["bank"]), int(entry["preset"]))
        sel = 0
        scroll = 0
        while True:
            ql = query.lower().strip()
            if ql:
                items = [(b, p, n) for (b, p), n in self.preset_list if ql in n.lower() or ql in f"{b}:{p}"]
            else:
                items = [(b, p, n) for (b, p), n in self.preset_list]
            if not items:
                sel = 0
            else:
                sel = min(sel, len(items) - 1)
                if not ql and scroll == 0 and sel == 0:
                    for i, (b, p, _) in enumerate(items):
                        if (b, p) == cur_bp:
                            sel = i
                            break

            h, w = stdscr.getmaxyx()
            mh = max(12, min(h - 4, 24))
            mw = max(56, min(w - 6, 80))
            win = curses.newwin(mh, mw, (h - mh) // 2, (w - mw) // 2)
            win.box()
            safe_add(win, 0, 2, " Preset SF2 (Espace: pré-écoute B | a: GBA | Entrée: valider | Échap: annuler) ", curses.color_pair(1) | curses.A_BOLD)
            safe_add(win, 1, 2, f"Recherche : {query}_", curses.color_pair(3) | curses.A_BOLD)
            safe_add(win, 2, 1, "─" * (mw - 2), curses.A_DIM)

            list_h = mh - 4
            if sel < scroll:
                scroll = sel
            elif sel >= scroll + list_h:
                scroll = sel - list_h + 1

            for row in range(list_h):
                li = scroll + row
                if li >= len(items):
                    break
                b, p, name = items[li]
                marker = "●" if (b, p) == cur_bp else " "
                line = f" {marker} {b:3d}:{p:<3d}  {name}"
                attr = (curses.color_pair(6) | curses.A_BOLD) if li == sel else 0
                safe_add(win, 3 + row, 1, line.ljust(mw - 3), attr)
            win.refresh()

            ch = stdscr.getch()
            if ch == 27:
                self.stop_audio()
                return None
            elif ch in (10, 13, curses.KEY_ENTER):
                return (items[sel][0], items[sel][1]) if items else None
            elif ch == curses.KEY_UP:
                sel = max(0, sel - 1)
            elif ch == curses.KEY_DOWN:
                sel = min(max(0, len(items) - 1), sel + 1)
            elif ch == curses.KEY_PPAGE:
                sel = max(0, sel - list_h)
            elif ch == curses.KEY_NPAGE:
                sel = min(max(0, len(items) - 1), sel + list_h)
            elif ch == ord(" "):
                if items:
                    b, p, _ = items[sel]
                    tmp = dict(entry, bank=b, preset=p)
                    if b == 128:
                        tmp["drum"] = True
                        tmp.setdefault("drumKey", 38)
                    else:
                        tmp.pop("drum", None)
                        tmp.pop("drumKey", None)
                    self.play_action("b", override_entry=tmp)
            elif ch == ord("a") and not query:
                self.play_action("a", override_entry=entry)
            elif ch in (curses.KEY_BACKSPACE, 127, 8):
                query = query[:-1]
                sel = 0
                scroll = 0
            elif 32 < ch < 127:
                query += chr(ch)
                sel = 0
                scroll = 0

    def open_drum_picker(self, stdscr, entry):
        bank, preset = int(entry["bank"]), int(entry["preset"])
        resolved = sf_mod.extract_preset_zones(self.sf, bank, preset) or []
        key_map = {}
        for rz in resolved:
            sname = get_sample_name(self.sf, rz)
            for k in range(rz["keyLo"], rz["keyHi"] + 1):
                key_map.setdefault(k, sname)
        items = sorted(key_map.items())
        if not items:
            self.status_msg = f"Aucune zone drum trouvée dans {bank}:{preset}."
            self.status_level = "err"
            return None

        cur_k = int(entry.get("drumKey", 60))
        sel = next((i for i, (k, _) in enumerate(items) if k == cur_k), 0)
        scroll = 0
        while True:
            h, w = stdscr.getmaxyx()
            mh = max(12, min(h - 4, 24))
            mw = max(56, min(w - 6, 76))
            win = curses.newwin(mh, mw, (h - mh) // 2, (w - mw) // 2)
            win.box()
            safe_add(win, 0, 2, f" DrumKey ({bank}:{preset}) — Espace: écouter | a: GBA | Entrée: valider | Échap: annuler ", curses.color_pair(1) | curses.A_BOLD)

            list_h = mh - 2
            if sel < scroll:
                scroll = sel
            elif sel >= scroll + list_h:
                scroll = sel - list_h + 1

            for row in range(list_h):
                li = scroll + row
                if li >= len(items):
                    break
                k, sname = items[li]
                gm = GM_DRUM_NAMES.get(k, "")
                marker = "●" if k == cur_k else " "
                line = f" {marker} MIDI {k:3d} ({note_name(k):>3})  {gm:<22}  [{sname}]"
                attr = (curses.color_pair(6) | curses.A_BOLD) if li == sel else 0
                safe_add(win, 1 + row, 1, line.ljust(mw - 3), attr)
            win.refresh()

            ch = stdscr.getch()
            if ch == 27:
                self.stop_audio()
                return None
            elif ch in (10, 13, curses.KEY_ENTER):
                return items[sel][0]
            elif ch == curses.KEY_UP:
                sel = max(0, sel - 1)
            elif ch == curses.KEY_DOWN:
                sel = min(len(items) - 1, sel + 1)
            elif ch == curses.KEY_PPAGE:
                sel = max(0, sel - list_h)
            elif ch == curses.KEY_NPAGE:
                sel = min(len(items) - 1, sel + list_h)
            elif ch == ord(" "):
                self.play_action("b", override_entry=dict(entry, drumKey=items[sel][0]))
            elif ch == ord("a"):
                self.play_action("a", override_entry=entry)

    def prompt_text(self, stdscr, title, initial=""):
        buf = initial
        while True:
            h, w = stdscr.getmaxyx()
            mw = max(44, min(w - 8, 64))
            win = curses.newwin(5, mw, (h - 5) // 2, (w - mw) // 2)
            win.box()
            safe_add(win, 0, 2, f" {title} ", curses.color_pair(1) | curses.A_BOLD)
            safe_add(win, 2, 2, f"> {buf}_", curses.color_pair(3) | curses.A_BOLD)
            safe_add(win, 3, 2, "Entrée: valider | Vide+Entrée: tout afficher | Échap: annuler", curses.A_DIM)
            win.refresh()
            ch = stdscr.getch()
            if ch == 27:
                return None
            elif ch in (10, 13, curses.KEY_ENTER):
                return buf
            elif ch in (curses.KEY_BACKSPACE, 127, 8):
                buf = buf[:-1]
            elif 32 <= ch < 127:
                buf += chr(ch)

    def confirm_quit(self, stdscr):
        h, w = stdscr.getmaxyx()
        mw = 56
        win = curses.newwin(5, mw, (h - 5) // 2, max(0, (w - mw) // 2))
        win.box()
        safe_add(win, 1, 2, "Modifications non sauvegardées dans hq_mapping.json !", curses.color_pair(3) | curses.A_BOLD)
        safe_add(win, 3, 2, "[w] Sauver & quitter   [o] Quitter sans sauver   [Échap] Annuler")
        win.refresh()
        while True:
            ch = stdscr.getch()
            if ch in (27, ord("n"), ord("N")):
                return "cancel"
            if ch in (ord("w"), ord("W")):
                return "save"
            if ch in (ord("o"), ord("O"), ord("y"), ord("Y")):
                return "quit"

    def save_json(self):
        new_text = apply_mapping_updates_to_text(self.orig_text, self.orig_entries, self.entries)
        tmp_path = self.mapping_path + ".tmp"
        with open(tmp_path, "w", encoding="utf-8") as f:
            f.write(new_text)
        os.replace(tmp_path, self.mapping_path)
        self.orig_text = new_text
        self.orig_entries = [dict(x) for x in self.entries]
        self.status_msg = "Sauvegardé chirurgicalement dans sound/hq_mapping.json !"
        self.status_level = "ok"

    def adjust_int_field(self, cur_e, field, delta, lo, hi):
        val = max(lo, min(hi, int(cur_e.get(field, 0)) + delta))
        if val == 0:
            cur_e.pop(field, None)
        else:
            cur_e[field] = val
        if self.auto_play:
            self.play_action("b")

    def run(self, stdscr):
        curses.curs_set(0)
        stdscr.keypad(True)
        self.init_colors()

        while True:
            self.draw(stdscr)
            ch = stdscr.getch()
            if ch == curses.KEY_RESIZE:
                continue

            cur_idx = self.active_indices[self.pos] if self.active_indices else None
            cur_e = self.entries[cur_idx] if cur_idx is not None else None

            if ch == ord("q"):
                if self.has_unsaved():
                    ans = self.confirm_quit(stdscr)
                    if ans == "cancel":
                        continue
                    if ans == "save":
                        self.save_json()
                break
            elif ch == ord("w"):
                self.save_json()
            elif ch == ord("\t"):
                keep = cur_e["wave"] if cur_e else None
                self.filter_mode_idx = (self.filter_mode_idx + 1) % len(FILTER_MODES)
                self.rebuild_active_indices(keep_wave=keep)
                self.status_msg = f"Filtre -> {FILTER_MODES[self.filter_mode_idx]} ({len(self.active_indices)} entrées)"
                self.status_level = "info"
            elif ch == ord("f"):
                res = self.prompt_text(stdscr, "Filtrer par nom de wave", self.text_filter)
                if res is not None:
                    self.text_filter = res.strip()
                    self.rebuild_active_indices()
                    self.status_msg = f"Filtre texte : '{self.text_filter}' ({len(self.active_indices)} résultats)"
                    self.status_level = "info"
            elif ch == ord("t"):
                self.auto_play = not self.auto_play
                self.status_msg = f"Auto-play : {'ON' if self.auto_play else 'OFF'}"
                self.status_level = "info"
            elif ch == ord("B"):
                self.use_biquad = not self.use_biquad
                self.status_msg = f"Biquad RBJ 1:1 : {'ON' if self.use_biquad else 'BYPASS'}"
                self.status_level = "info"
                if cur_e and self.auto_play:
                    self.play_action("b")
            elif ch == ord("y"):
                self.vel_idx = (self.vel_idx + 1) % len(TEST_VELOCITIES)
                self.status_msg = f"Vélocité de test -> {self.get_velocity()}"
                self.status_level = "info"
                if cur_e and self.auto_play:
                    self.play_action("b")
            elif ch == ord("x"):
                self.stop_audio()
                self.status_msg = "Audio stoppé."
                self.status_level = "info"
            elif not cur_e:
                continue
            elif ch == curses.KEY_UP:
                self.pos = (self.pos - 1) % len(self.active_indices)
            elif ch == curses.KEY_DOWN:
                self.pos = (self.pos + 1) % len(self.active_indices)
            elif ch == curses.KEY_PPAGE:
                self.pos = max(0, self.pos - 10)
            elif ch == curses.KEY_NPAGE:
                self.pos = min(len(self.active_indices) - 1, self.pos + 10)
            elif ch == ord(" "):
                self.play_action("ab")
            elif ch == ord("a"):
                self.play_action("a")
            elif ch == ord("b"):
                self.play_action("b")
            elif ch == ord("m"):
                self.play_action("mix")
            elif ch == ord("n"):
                self.note_idx = (self.note_idx + 1) % len(TEST_NOTES)
                self.status_msg = f"Note de test -> {note_name(TEST_NOTES[self.note_idx])} (MIDI {TEST_NOTES[self.note_idx]})"
                if self.auto_play:
                    self.play_action("ab")
            elif ch == curses.KEY_RIGHT:
                cur_e["gain"] = round(float(cur_e.get("gain", 1.0)) + 0.05, 3)
                if self.auto_play:
                    self.play_action("b")
            elif ch == curses.KEY_LEFT:
                cur_e["gain"] = round(max(0.05, float(cur_e.get("gain", 1.0)) - 0.05), 3)
                if self.auto_play:
                    self.play_action("b")
            elif ch == ord("h"):
                cur_e["gain"] = round(float(cur_e.get("gain", 1.0)) + 0.005, 3)
                if self.auto_play:
                    self.play_action("b")
            elif ch == ord("g"):
                cur_e["gain"] = round(max(0.001, float(cur_e.get("gain", 1.0)) - 0.005), 3)
                if self.auto_play:
                    self.play_action("b")
            elif ch == ord("o"):
                self.adjust_int_field(cur_e, "transpose", -12, -48, 48)
            elif ch == ord("p"):
                self.adjust_int_field(cur_e, "transpose", 12, -48, 48)
            elif ch == ord("k"):
                self.adjust_int_field(cur_e, "transpose", -1, -48, 48)
            elif ch == ord("l"):
                self.adjust_int_field(cur_e, "transpose", 1, -48, 48)
            elif ch == ord("u"):
                self.adjust_int_field(cur_e, "tuneCents", -5, -100, 100)
            elif ch == ord("T"):
                cur_d = getattr(self, "play_dur_s", RENDER_DURATION_S)
                self.play_dur_s = 0.08 if cur_d > 0.2 else 1.25
                lbl = "80ms (staccato)" if self.play_dur_s < 0.2 else "1.25s (tenue)"
                self.status_msg = f"Durée de note -> {lbl}"
                if self.auto_play:
                    self.play_action("ab")
            elif ch == ord(","):
                self.adjust_int_field(cur_e, "attackTrimMs", -5, 0, 150)
            elif ch == ord(";"):
                self.adjust_int_field(cur_e, "attackTrimMs", 5, 0, 150)
            elif ch == ord("i"):
                self.adjust_int_field(cur_e, "tuneCents", 5, -100, 100)
            elif ch == ord("U"):
                self.adjust_int_field(cur_e, "tuneCents", -1, -100, 100)
            elif ch == ord("I"):
                self.adjust_int_field(cur_e, "tuneCents", 1, -100, 100)
            elif ch == ord("z"):
                self.adjust_int_field(cur_e, "filterOffset", -200, -4800, 4800)
            elif ch == ord("s"):
                self.adjust_int_field(cur_e, "filterOffset", 200, -4800, 4800)
            elif ch == ord("Z"):
                self.adjust_int_field(cur_e, "filterOffset", -50, -4800, 4800)
            elif ch == ord("S"):
                self.adjust_int_field(cur_e, "filterOffset", 50, -4800, 4800)
            elif ch == ord("e"):
                is_drum = bool(cur_e.get("drum", int(cur_e["bank"]) == 128))
                cur_pref = bool(cur_e.get("preferLoop", not is_drum))
                new_pref = not cur_pref
                if new_pref == (not is_drum) and "preferLoop" not in self.orig_entries[cur_idx]:
                    cur_e.pop("preferLoop", None)
                else:
                    cur_e["preferLoop"] = new_pref
                self.status_msg = f"preferLoop -> {'ON' if new_pref else 'OFF'}"
                if self.auto_play:
                    self.play_action("b")
            elif ch == ord("c"):
                picked = self.open_preset_picker(stdscr, cur_e)
                if picked:
                    b, p = picked
                    cur_e["bank"] = b
                    cur_e["preset"] = p
                    if b == 128:
                        cur_e["drum"] = True
                        cur_e.setdefault("drumKey", 38)
                    else:
                        cur_e.pop("drum", None)
                        cur_e.pop("drumKey", None)
                    self.status_msg = f"Preset -> {b}:{p} ({self.preset_names.get((b, p), '?')})"
                    if self.auto_play:
                        self.play_action("ab")
            elif ch == ord("d"):
                is_drum = bool(cur_e.get("drum", int(cur_e["bank"]) == 128))
                if not is_drum:
                    self.status_msg = "Cet instrument n'est pas un drum (banque != 128)."
                    self.status_level = "err"
                else:
                    picked_k = self.open_drum_picker(stdscr, cur_e)
                    if picked_k is not None:
                        cur_e["drumKey"] = picked_k
                        self.status_msg = f"drumKey -> {picked_k} ({GM_DRUM_NAMES.get(picked_k, '')})"
                        if self.auto_play:
                            self.play_action("ab")
            elif ch == ord("v"):
                wsym = cur_e["wave"]
                if wsym in self.verified:
                    self.verified.remove(wsym)
                    self.status_msg = f"Démarqué : {short_wave_name(wsym)}"
                else:
                    self.verified.add(wsym)
                    self.status_msg = f"Validé ✓ : {short_wave_name(wsym)}"
                save_progress(self.verified)
                self.status_level = "ok"
            elif ch == ord("r"):
                self.entries[cur_idx] = dict(self.orig_entries[cur_idx])
                self.status_msg = "Entrée réinitialisée à la version JSON sur disque."
                self.status_level = "info"
                if self.auto_play:
                    self.play_action("b")


def _detect_active_window(gba_buf, sr=SAMPLE_RATE):
    win = max(1, int(sr * 0.010))
    n = len(gba_buf)
    if n < win * 2:
        return 0, n
    rms_list = []
    for i in range(0, n - win + 1, win):
        s = 0.0
        for v in gba_buf[i:i + win]:
            s += v * v
        rms_list.append(math.sqrt(s / win))
    if not rms_list:
        return 0, n
    peak = max(rms_list)
    if peak < 1e-7:
        return 0, min(n, int(sr * 0.080))
    peak_idx = rms_list.index(peak)
    # Detect rapid decay after early peak
    fast_decay = False
    if peak_idx <= 3:
        check_end = min(len(rms_list), peak_idx + 15)
        if any(r < peak * 0.5 for r in rms_list[peak_idx:check_end]):
            fast_decay = True
    start_ms = 15 if fast_decay else 30
    start_idx = min(len(rms_list) - 1, start_ms // 10)
    thresh = peak * 0.1  # -20 dB
    end_idx = len(rms_list)
    for j in range(max(start_idx + 1, peak_idx + 1), len(rms_list)):
        if rms_list[j] < thresh:
            end_idx = j
            break
    s0 = start_idx * win
    s1 = min(n, end_idx * win)
    min_len = int(sr * 0.080)
    max_len = int(sr * 0.450)
    if s1 - s0 < min_len:
        s1 = min(n, s0 + min_len)
    elif s1 - s0 > max_len:
        s1 = s0 + max_len
    return s0, s1


def _log_freq_xcorr(sig_a, sig_b, sr=SAMPLE_RATE):
    import numpy as np  # lazy import so TUI/self-test stay 100% stdlib
    f_min, f_max, step_c = 60.0, 6000.0, 0.5
    n_bins = int(round(1200.0 * math.log2(f_max / f_min) / step_c))
    log_freqs = f_min * (2.0 ** (np.arange(n_bins) * step_c / 1200.0))

    def to_spec(sig):
        seg = np.asarray(sig, dtype=np.float64)
        if seg.size < 256:
            return None
        w = np.hanning(seg.size)
        nfft = 1 << int(math.ceil(math.log2(seg.size * 4)))
        mag = np.abs(np.fft.rfft(seg * w, n=nfft))
        freqs = np.fft.rfftfreq(nfft, 1.0 / sr)
        db = 20.0 * np.log10(np.maximum(mag, 1e-9))
        g = np.interp(log_freqs, freqs, db)
        k = 241
        ma = np.convolve(np.pad(g, (k // 2, k // 2), mode="edge"), np.ones(k) / float(k), mode="valid")
        wh = np.maximum(0.0, g - ma)
        norm = np.linalg.norm(wh)
        return (wh / norm) if norm > 1e-9 else None

    sa = to_spec(sig_a)
    sb = to_spec(sig_b)
    if sa is None or sb is None:
        return 0.0, 0.0, 0

    def best_in(center_c, half_c):
        bc = center_c
        bv = -1.0
        n = sa.size
        c0 = int(round((center_c - half_c) / step_c))
        c1 = int(round((center_c + half_c) / step_c))
        for sh in range(c0, c1 + 1, 2):
            v = float(np.dot(sa[:n - sh], sb[sh:])) if sh >= 0 else float(np.dot(sa[-sh:], sb[:n + sh]))
            if v > bv:
                bv = v
                bc = sh * step_c
        sc = int(round(bc / step_c))
        for sh in (sc - 1, sc, sc + 1):
            v = float(np.dot(sa[:n - sh], sb[sh:])) if sh >= 0 else float(np.dot(sa[-sh:], sb[:n + sh]))
            if v > bv:
                bv = v
                bc = sh * step_c
        return bc, bv

    dc, cv = best_in(0.0, 150.0)
    oct_err = 0
    best_ov = cv
    for oct_sh in (-2400, -1200, 1200, 2400):
        _, ov = best_in(float(oct_sh), 60.0)
        if ov > best_ov + 0.12:
            best_ov = ov
            oct_err = oct_sh
    return dc, cv, oct_err


def _audit_ds_entry(sf, bp, entry, pcm_cache):
    import statistics
    w = entry["wave"]
    inharmonic_keys = ("timpani", "tubular_bell", "glockenspiel", "xylophone", "taiko")
    is_inharm = any(k in w for k in inharmonic_keys)
    if "_39" in w or "_48" in w or "_51" in w:
        notes = [48, 55, 60]
    elif "_72" in w or "_84" in w:
        notes = [72, 79, 84]
    else:
        notes = [60, 67, 72]

    gba_info = read_gba_wave(bp)
    gba_loop = bool(gba_info.get("looped", False))
    zones = sf_mod.extract_preset_zones(sf, int(entry["bank"]), int(entry["preset"])) or []
    hq_loops = set(bool(z.get("looped", False)) for z in zones)
    loop_ok = (gba_loop in hq_loops) and (len(hq_loops) == 1)

    dcs, corrs, octs = [], [], []
    for mk in notes:
        a = render_gba(gba_info, mk, False, max_duration_s=0.80)
        b = render_hq(sf, bp, entry, mk, 112, pcm_cache, max_duration_s=0.80)
        a_buf = a[0] if isinstance(a, tuple) else a
        b_buf = b[0] if isinstance(b, tuple) else b
        s0, s1 = _detect_active_window(a_buf)
        dc, cv, oe = _log_freq_xcorr(a_buf[s0:s1], b_buf[s0:s1])
        dcs.append(dc)
        corrs.append(cv)
        octs.append(oe)

    dC_med = float(statistics.median(dcs))
    spread_c = float(max(dcs) - min(dcs))
    corr_med = float(statistics.median(corrs))
    corr_min = float(min(corrs))
    oct_err = octs[1] if octs.count(octs[1]) >= 2 else (next((o for o in octs if o != 0), 0))

    # Control metrics on median note
    mn = notes[1]
    a_m = render_gba(gba_info, mn, False, max_duration_s=0.80)
    b_112 = render_hq(sf, bp, entry, mn, 112, pcm_cache, max_duration_s=0.80)
    b_64 = render_hq(sf, bp, entry, mn, 64, pcm_cache, max_duration_s=0.80)
    a_m = a_m[0] if isinstance(a_m, tuple) else a_m
    b_112 = b_112[0] if isinstance(b_112, tuple) else b_112
    b_64 = b_64[0] if isinstance(b_64, tuple) else b_64

    def rms_db(arr):
        if not arr:
            return -99.0
        r = math.sqrt(sum(x * x for x in arr) / len(arr))
        return 20.0 * math.log10(max(r, 1e-9))

    n40 = int(SAMPLE_RATE * 0.040)
    dB_full = rms_db(b_112) - rms_db(a_m)
    dB_40ms = rms_db(b_112[:n40]) - rms_db(a_m[:n40])
    vel_drift_dB = rms_db(b_64) - rms_db(b_112)

    tune_cur = int(entry.get("tuneCents", 0))
    auto_ok = (
        not is_inharm
        and oct_err == 0
        and abs(dC_med) > 4.0
        and ((corr_med >= 0.45 and spread_c <= 20.0) or (corr_med >= 0.40 and spread_c <= 12.0))
    )
    if is_inharm:
        status = "MANUEL"
        new_tune = tune_cur
    elif oct_err != 0:
        status = "OCTAVE_ERR"
        new_tune = tune_cur
    elif auto_ok:
        status = "AUTO_PITCH"
        new_tune = int(round(tune_cur - dC_med))
    elif corr_med < 0.40:
        status = "MANUEL"
        new_tune = tune_cur
    elif spread_c > 6.0:
        status = "ZONE_MISMATCH"
        new_tune = tune_cur
    else:
        status = "OK"
        new_tune = tune_cur

    return {
        "wave": w, "tune_cur": tune_cur, "new_tune": new_tune,
        "notes": notes, "dcs": dcs, "dC_med": dC_med, "spread_c": spread_c,
        "corr_med": corr_med, "corr_min": corr_min, "oct_err": oct_err,
        "dB_full": dB_full, "dB_40ms": dB_40ms, "vel_drift_dB": vel_drift_dB,
        "loop_ok": loop_ok, "status": status,
    }


def _render_cgb_wave_hw(nibs, note, duty=0.5, is_square=False, dur_s=0.45):
    # Exact GBA hardware timer: round(2048 - 131072 / freqHz) for Square, 65536 / freqHz for 32-sample Wave
    total = max(1, int(round(SAMPLE_RATE * dur_s)))
    target_hz = 440.0 * math.pow(2.0, (note - 69.0) / 12.0)
    if is_square:
        timer = max(0, min(2047, int(round(2048.0 - 131072.0 / target_hz))))
        actual_hz = 131072.0 / (2048.0 - timer)
        phase = 0.0
        step = actual_hz / SAMPLE_RATE
        amp = 0.20
        buf = [0.0] * total
        for i in range(total):
            buf[i] = amp if phase < duty else -amp
            phase += step
            if phase >= 1.0:
                phase -= 1.0
        return buf, actual_hz
    else:
        # Match cgb_audio.c: same freqTable[timer & 0x7FF] = 131072 / (2048 - timer) Hz
        timer = max(0, min(2047, int(round(2048.0 - 131072.0 / target_hz))))
        table = nibs if nibs else [15 if i < 16 else 0 for i in range(32)]
        n = len(table)
        is_2cyc = (n == 32 and table[:16] == table[16:])
        step = ((131072.0 / (2048.0 - timer)) * (n * 0.5 if is_2cyc else n)) / SAMPLE_RATE
        phase = 0.0
        amp = 0.20
        buf = [0.0] * total
        for i in range(total):
            buf[i] = ((table[int(phase) % n] - 7.5) / 7.5) * amp
            phase += step
        actual_hz = 131072.0 / (2048.0 - timer)
        return buf, actual_hz


def _audit_cgb_all(sf, mapping_obj, pcm_cache):
    cgb_cfg = mapping_obj.get("cgbPresets", {})
    sq_spec = cgb_cfg.get("square", {"bank": 1, "preset": 80, "gain": 0.75})
    wd_spec = cgb_cfg.get("waveDefault", {"bank": 1, "preset": 81, "gain": 0.45})
    wo_map = cgb_cfg.get("waveOverrides", {})

    def rms_db(arr):
        if not arr:
            return -99.0
        return 20.0 * math.log10(max(math.sqrt(sum(x * x for x in arr) / len(arr)), 1e-9))

    results = []
    # Square duties
    for duty in (0.125, 0.25, 0.50):
        buf_a, gba_f0 = _render_cgb_wave_hw(None, 60, duty=duty, is_square=True)
        entry_hq = {"wave": "cgb_square", "bank": sq_spec["bank"], "preset": sq_spec["preset"], "gain": sq_spec.get("gain", 0.75), "transpose": sq_spec.get("transpose", 0)}
        b_out = render_hq(sf, None, entry_hq, 60, 100, pcm_cache, max_duration_s=0.45, use_biquad=False)
        buf_b = b_out[0] if isinstance(b_out, tuple) else b_out
        dc, cv, oe = _log_freq_xcorr(buf_a, buf_b)
        hq_f0 = gba_f0 * math.pow(2.0, (dc + oe) / 1200.0)
        stat = "OCTAVE_ERR" if oe != 0 else ("OK" if abs(dc) <= 4.0 else "CHECK")
        results.append((f"Square({duty*100:.1f}%)", f"{sq_spec['bank']}:{sq_spec['preset']}", int(sq_spec.get("transpose", 0)), gba_f0, hq_f0, dc, oe, rms_db(buf_b), stat))

    # All 25 ProgrammableWaveData_1..25
    for idx in range(1, 26):
        sym = f"ProgrammableWaveData_{idx}"
        spec = wo_map.get(sym, wd_spec)
        tr = int(spec.get("transpose", 0))
        nibs = load_programmable_wave_nibbles(REPO_ROOT, sym)
        buf_a, gba_f0 = _render_cgb_wave_hw(nibs, 60, is_square=False)
        entry_hq = {"wave": sym, "bank": spec["bank"], "preset": spec["preset"], "gain": spec.get("gain", 0.45), "transpose": tr}
        b_out = render_hq(sf, None, entry_hq, 60, 100, pcm_cache, max_duration_s=0.45, use_biquad=False)
        buf_b = b_out[0] if isinstance(b_out, tuple) else b_out
        dc, cv, oe = _log_freq_xcorr(buf_a, buf_b)
        hq_f0 = 261.63 * math.pow(2.0, tr / 12.0) * math.pow(2.0, dc / 1200.0)
        stat = "OCTAVE_ERR" if oe != 0 else ("OK" if abs(dc) <= 4.0 else "CHECK")
        results.append((sym, f"{spec['bank']}:{spec['preset']}", tr, gba_f0, hq_f0, dc, oe, rms_db(buf_b), stat))
    return results


def _audit_drums_all(sf, orig_entries, gba_bins):
    def rms_db(arr):
        if not arr:
            return -99.0
        return 20.0 * math.log10(max(math.sqrt(sum(x * x for x in arr) / len(arr)), 1e-9))

    def peak_db(arr):
        if not arr:
            return -99.0
        return 20.0 * math.log10(max(max(abs(x) for x in arr), 1e-9))

    # Check ToneData fix flag in sound/voicegroups/*.inc
    vg_fix = {}
    vg_dir = REPO_ROOT / "sound" / "voicegroups"
    if vg_dir.is_dir():
        for p in vg_dir.glob("*.inc"):
            for line in p.read_text(encoding="utf-8", errors="ignore").splitlines():
                if "DirectSoundWaveData_" in line and "voice_directsound" in line:
                    m = re.search(r"(DirectSoundWaveData_\w+)", line)
                    if m:
                        ws = m.group(1)
                        is_fix = "no_resample" in line
                        vg_fix.setdefault(ws, set()).add(is_fix)

    n40 = int(SAMPLE_RATE * 0.040)
    rows = []
    for e in orig_entries:
        if not (e.get("drum") or "drumKey" in e):
            continue
        w = e["wave"]
        dk = int(e.get("drumKey", 60))
        bp = gba_bins.get(w)
        gain_j = float(e.get("gain", 1.0))
        kz = [z for z in (sf_mod.extract_preset_zones(sf, int(e["bank"]), int(e["preset"])) or []) if z["keyLo"] <= dk <= z["keyHi"]]
        if not kz or not bp:
            rows.append((0, w, dk, gain_j, 0.0, 9999.0, 0.0, -99.0, -99.0, -99.0, "?", "?", ["MUTE"]))
            continue

        baked = sf_mod.bake_drum_pcm(sf, kz, dk, int(e.get("filterOffset", 0)))
        if baked is not None:
            bpcm, bsr, sz = baked
            z_gain = float(sz.get("gain", 1.0))
            hq_loop = False
        else:
            z0 = select_sf2_zone(sf, int(e["bank"]), int(e["preset"]), dk, 100, True, False)
            if not z0:
                rows.append((0, w, dk, gain_j, 0.0, 9999.0, 0.0, -99.0, -99.0, -99.0, "?", "?", ["MUTE"]))
                continue
            bpcm, _, _, bsr = sf_mod.load_zone_pcm(sf, z0)
            z_gain = float(z0.get("gain", 1.0))
            hq_loop = bool(z0.get("looped", False))

        pk_i = max((abs(s) for s in bpcm), default=0) if bpcm else 0
        pk_pcm_db = 20.0 * math.log10(max(pk_i / 32768.0, 1e-9)) if pk_i > 0 else -99.0
        pk_idx = max(range(len(bpcm)), key=lambda i: abs(bpcm[i])) if bpcm else 0
        pk_ms = (pk_idx * 1000.0 / bsr) if bsr > 0 else 0.0
        thresh = pk_i * math.pow(10.0, -30.0 / 20.0)
        first_idx = next((i for i, s in enumerate(bpcm) if abs(s) >= thresh), -1) if pk_i > 0 else -1
        first_ms = (first_idx * 1000.0 / bsr) if (first_idx >= 0 and bsr > 0) else 9999.0

        gi = read_gba_wave(bp)
        gba_loop = bool(gi.get("looped", False))
        a = render_gba(gi, dk, True, max_duration_s=1.25)
        b100 = render_hq(sf, bp, e, dk, 100, {}, max_duration_s=1.25)
        b64 = render_hq(sf, bp, e, dk, 64, {}, max_duration_s=1.25)
        a = a[0] if isinstance(a, tuple) else a
        b100 = b100[0] if isinstance(b100, tuple) else b100
        b64 = b64[0] if isinstance(b64, tuple) else b64
        d_v100 = rms_db(b100) - rms_db(a)
        d_40ms = rms_db(b100[:n40]) - rms_db(a[:n40])
        pk_v100 = peak_db(b100)

        fixes = vg_fix.get(w)
        fix_lbl = "FIX" if (fixes and all(fixes)) else ("NOFIX" if (fixes and not all(fixes)) else "-")

        fl = []
        if pk_pcm_db < -25.0:
            fl.append("MUTE")
        if first_ms > 20.0:
            fl.append("LAG")
        if d_v100 < -6.0:
            fl.append("QUIET")
        if d_v100 > 5.0:
            fl.append("LOUD")
        if fix_lbl == "NOFIX":
            fl.append("NO_FIX_FLAG")
        if gba_loop != hq_loop:
            fl.append("LOOP_DIFF")

        sev = 0 if any(x in fl for x in ("MUTE", "LAG")) else (1 if any(x in fl for x in ("QUIET", "LOUD")) else 2)
        loop_lbl = f"{'L' if gba_loop else '1'}>{'L' if hq_loop else '1'}"
        rows.append((sev, w, dk, gain_j, z_gain, first_ms, pk_ms, d_v100, d_40ms, pk_v100, fix_lbl, loop_lbl, fl))

    rows.sort(key=lambda r: (r[0], -abs(r[7])))
    print(f"=== AUDIT DRUMS ({len(rows)}/20) ===")
    print("wave | dk | gain_json | z_gain | first30ms | peak_ms | dB_v100 | dB_40ms | pk_v100 | fix | loop | flags")
    for _, w, dk, gj, zg, fm, pm, dv, d40, pk, fx, lp, fl in rows:
        fl_s = ",".join(fl) if fl else "OK"
        print(f"{w:48s} | {dk:2d} | {gj:9.3f} | {zg:6.3f} | {fm:9.1f} | {pm:7.1f} | {dv:+7.2f} | {d40:+7.2f} | {pk:+7.2f} | {fx:5s} | {lp:4s} | {fl_s}")
    return rows


def run_audit(sf, mapping_obj, orig_entries, gba_bins, drums_only=False):
    if drums_only:
        _audit_drums_all(sf, orig_entries, gba_bins)
        return 0
    pcm_cache = {}
    ds_results = []
    for e in orig_entries:
        if e.get("drum"):
            continue
        bp = gba_bins.get(e["wave"])
        if not bp:
            continue
        ds_results.append(_audit_ds_entry(sf, bp, e, pcm_cache))

    counts = {}
    for r in ds_results:
        counts[r["status"]] = counts.get(r["status"], 0) + 1
    print("=== AUDIT DIRECTSOUND (hors drums) ===")
    print("Résumé:", " | ".join(f"{k}={v}" for k, v in sorted(counts.items())))
    print("wave | status | tune | dC_med | spread | corr | oct | new_tune | dB_full | dB_40ms | velDrift | loop")
    for r in sorted(ds_results, key=lambda x: (x["status"] == "OK", -abs(x["dC_med"]))):
        print(f"{r['wave']} | {r['status']:13s} | {r['tune_cur']:+4d} | {r['dC_med']:+6.1f} | {r['spread_c']:6.1f} | {r['corr_med']:4.2f} | {r['oct_err']:+4d} | {r['new_tune']:+4d} | {r['dB_full']:+7.2f} | {r['dB_40ms']:+7.2f} | {r['vel_drift_dB']:+8.2f} | {'OK' if r['loop_ok'] else 'DIFF'}")

    print("\n=== AUDIT EXHAUSTIF CGB (Square + ProgrammableWaveData_1..25) ===")
    print("cgb_id | preset | transpose | gba_f0_Hz | hq_f0_Hz | dC_cents | octave_err | dB_rms | statut")
    cgb_results = _audit_cgb_all(sf, mapping_obj, pcm_cache)
    for row in cgb_results:
        cid, pr, tr, gf, hf, dc, oe, db, st = row
        print(f"{cid:24s} | {pr:6s} | {tr:+4d} | {gf:9.2f} | {hf:8.2f} | {dc:+8.1f} | {oe:+10d} | {db:+6.2f} | {st}")

    print("\n=== ZOOM mus_intro.s ===")
    intro_waves = [
        ("mus_intro_1", "VOICE 48", "DirectSoundWaveData_sc88pro_string_ensemble_60"),
        ("mus_intro_2", "VOICE 73", "DirectSoundWaveData_sc88pro_flute"),
        ("mus_intro_2", "VOICE 60", "DirectSoundWaveData_sc88pro_french_horn_72"),
        ("mus_intro_2", "VOICE 1", "DirectSoundWaveData_sc88pro_piano1_72"),
        ("mus_intro_2", "VOICE 48", "DirectSoundWaveData_sc88pro_string_ensemble_84"),
        ("mus_intro_3", "VOICE 58", "DirectSoundWaveData_sc88pro_tuba_51"),
        ("mus_intro_3", "VOICE 58", "DirectSoundWaveData_sc88pro_tuba_39"),
        ("mus_intro_3", "VOICE 47", "DirectSoundWaveData_sc88pro_timpani"),
        ("mus_intro_4", "VOICE 45", "DirectSoundWaveData_sc88pro_pizzicato_strings"),
        ("mus_intro_4", "VOICE 56", "DirectSoundWaveData_sc88pro_trumpet_72"),
        ("mus_intro_4", "VOICE 46", "DirectSoundWaveData_sc88pro_harp"),
    ]
    by_w = {r["wave"]: r for r in ds_results}
    for trk, vc, ws in intro_waves:
        r = by_w.get(ws)
        if r:
            print(f"  {trk:12s} | {vc:8s} | {ws:48s} | {r['status']:13s} | dC={r['dC_med']:+6.1f} | new={r['new_tune']:+4d} | loop={'OK' if r['loop_ok'] else 'DIFF'}")
        else:
            print(f"  {trk:12s} | {vc:8s} | {ws:48s} | NON_AUDIT")
    print("  mus_intro_7  | VOICE 81/84/85 | CGB Square 1/2 -> voir tableau Square ci-dessus")
    print("  mus_intro_8  | VOICE 83/86    | CGB Square 1/2 -> voir tableau Square ci-dessus")
    print()
    _audit_drums_all(sf, orig_entries, gba_bins)
    return 0


def run_auto_tune_pitch(sf, mapping_path, orig_text, orig_entries, gba_bins, apply_changes=False):
    pcm_cache = {}
    changes = []
    cur_entries = [dict(x) for x in orig_entries]
    for idx, e in enumerate(orig_entries):
        if e.get("drum"):
            continue
        bp = gba_bins.get(e["wave"])
        if not bp:
            continue
        r = _audit_ds_entry(sf, bp, e, pcm_cache)
        if r["status"] == "AUTO_PITCH" and r["new_tune"] != r["tune_cur"]:
            changes.append((idx, r))

    mode_lbl = "APPLY" if apply_changes else "DRY-RUN"
    print(f"=== AUTO-TUNE-PITCH ({mode_lbl}) : {len(changes)} changements AUTO_PITCH ===")
    print("wave | tune_avant | dC_avant | tune_apres | corr | spread")
    for idx, r in changes:
        print(f"{r['wave']} | {r['tune_cur']:+10d} | {r['dC_med']:+8.1f} | {r['new_tune']:+10d} | {r['corr_med']:4.2f} | {r['spread_c']:6.1f}")

    if not apply_changes:
        print("(Dry-run : aucun fichier modifié. Relancer avec --apply pour écrire sound/hq_mapping.json.)")
        return 0

    data = json.loads(orig_text)
    inst_by_wave = {e["wave"]: e for e in data.get("instruments", [])}
    for idx, r in changes:
        w = cur_entries[idx]["wave"]
        if w in inst_by_wave:
            if r["new_tune"] == 0:
                inst_by_wave[w].pop("tuneCents", None)
                cur_entries[idx].pop("tuneCents", None)
            else:
                inst_by_wave[w]["tuneCents"] = r["new_tune"]
                cur_entries[idx]["tuneCents"] = r["new_tune"]
    new_text = json.dumps(data, indent=2, ensure_ascii=False) + "\n"
    json.loads(new_text)
    tmp_path = mapping_path + ".tmp"
    with open(tmp_path, "w", encoding="utf-8") as f:
        f.write(new_text)
    os.replace(tmp_path, mapping_path)
    print("\n=== VERIFICATION APRES APPLICATION ===")
    for idx, r in changes:
        bp = gba_bins.get(cur_entries[idx]["wave"])
        after = _audit_ds_entry(sf, bp, cur_entries[idx], {})
        print(f"{r['wave']} | {r['dC_med']:+6.1f} c -> {after['dC_med']:+6.1f} c ({after['status']})")
    return 0


def main():
    ap = argparse.ArgumentParser(description="TUI interactif de tuning A/B (biquad 1:1) pour sound/hq_mapping.json")
    ap.add_argument("--sf2", default=str(REPO_ROOT / "GeneralUser-GS.sf2"), help="Chemin du SoundFont .sf2/.sf3")
    ap.add_argument("--mapping", default=str(REPO_ROOT / "sound" / "hq_mapping.json"), help="Chemin de hq_mapping.json")
    ap.add_argument("--filter", default="", help="Filtre initial sur le nom de la wave")
    ap.add_argument("--self-test", action="store_true", help="Valide les 71 entrées sans audio ni écriture")
    ap.add_argument("--audit", action="store_true", help="Audit complet d'accordage/gain/boucle DS + CGB + drums + mus_intro")
    ap.add_argument("--drums-only", action="store_true", help="Avec --audit, n'exécute que la section drums")
    ap.add_argument("--auto-tune-pitch", action="store_true", help="Propose (dry-run) les tuneCents AUTO_PITCH")
    ap.add_argument("--apply", action="store_true", help="Applique réellement --auto-tune-pitch dans hq_mapping.json")
    args = ap.parse_args()

    sf_path = os.path.abspath(args.sf2)
    mapping_path = os.path.abspath(args.mapping)

    with open(mapping_path, "r", encoding="utf-8") as f:
        orig_text = f.read()
    mapping_obj = json.loads(orig_text)
    orig_entries = [dict(e) for e in mapping_obj.get("instruments", [])]

    sf = sf_mod.parse_soundfont(sf_path)
    preset_names = parse_preset_names(sf)
    gba_bins = sf_mod.load_gba_wave_index(str(REPO_ROOT))

    if args.self_test:
        return run_self_test(sf, orig_text, orig_entries, gba_bins)
    if args.audit:
        return run_audit(sf, mapping_obj, orig_entries, gba_bins, drums_only=args.drums_only)
    if args.auto_tune_pitch:
        return run_auto_tune_pitch(sf, mapping_path, orig_text, orig_entries, gba_bins, apply_changes=args.apply)

    player = detect_audio_player()
    if not player:
        print("Erreur : aucun lecteur audio trouvé (pw-play / paplay / aplay / ffplay).", file=sys.stderr)
        return 1

    usage_idx = build_song_usage_index(REPO_ROOT)
    os.environ.setdefault("ESCDELAY", "25")
    app = TunerApp(sf, preset_names, gba_bins, usage_idx, mapping_path, orig_text, orig_entries, player, args.filter)
    try:
        curses.wrapper(app.run)
    finally:
        app.cleanup()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())