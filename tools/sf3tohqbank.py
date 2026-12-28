#!/usr/bin/env python3
"""
sf3tohqbank.py - Build-time SoundFont (.sf2 / .sf3) compiler for pokeemerald-expansion-sdl2pc.

Parses RIFF SF2/SF3, tree-shakes to only presets referenced in hq_mapping.json,
decodes SF3 Ogg Vorbis streams via ffmpeg if present, stores samples directly as
signed 16-bit PCM (PCM16), and emits:
  - hq_bank.bin      : pure-offset little-endian binary bank (zero PIE relocations)
  - hq_bank_data.s   : GAS .incbin wrapper placing hq_bank.bin in .rodata (.balign 16)
  - hq_bank_map.c    : C mapping table binding DirectSoundWaveData_* -> HQ presets
"""

import argparse
import json
import math
import os
import struct
import subprocess
import sys

HQ_BANK_MAGIC = 0x4B425148  # 'HQBK'
HQ_BANK_VERSION = 3

HQ_ZONE_FLAG_LOOP = 1 << 0
HQ_ZONE_FLAG_FILTER = 1 << 1
HQ_ZONE_FLAG_FILTER_VEL_NEG = 1 << 2

HQ_MAP_FLAG_DRUM = 1 << 0

# SF2 Generator IDs
GEN_START_ADDRS_OFFSET = 0
GEN_END_ADDRS_OFFSET = 1
GEN_STARTLOOP_ADDRS_OFFSET = 2
GEN_ENDLOOP_ADDRS_OFFSET = 3
GEN_START_ADDRS_COARSE_OFFSET = 4
GEN_INITIAL_FILTER_FC = 8
GEN_INITIAL_FILTER_Q = 9
GEN_MOD_ENV_TO_FILTER_FC = 11
GEN_END_ADDRS_COARSE_OFFSET = 12
GEN_DECAY_MOD_ENV = 28
GEN_SUSTAIN_MOD_ENV = 29
GEN_DECAY_VOL_ENV = 36
GEN_INSTRUMENT = 41
GEN_KEY_RANGE = 43
GEN_VEL_RANGE = 44
GEN_STARTLOOP_ADDRS_COARSE_OFFSET = 45
GEN_INITIAL_ATTENUATION = 48
GEN_ENDLOOP_ADDRS_COARSE_OFFSET = 50
GEN_COARSE_TUNE = 51
GEN_FINE_TUNE = 52
GEN_SAMPLE_ID = 53
GEN_SAMPLE_MODES = 54
GEN_OVERRIDING_ROOT_KEY = 58

# SF3 sampleType flag for Ogg Vorbis compressed samples
SF3_SAMPLE_TYPE_VORBIS = 0x10


def decode_vorbis_bytes_ffmpeg(ogg_bytes):
    """Decode an Ogg Vorbis stream to mono signed 16-bit little-endian PCM via ffmpeg."""
    proc = subprocess.run(
        [
            "ffmpeg",
            "-v", "error",
            "-f", "ogg",
            "-i", "pipe:0",
            "-ac", "1",
            "-f", "s16le",
            "pipe:1",
        ],
        input=ogg_bytes,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        check=True,
    )
    raw = proc.stdout
    count = len(raw) // 2
    return list(struct.unpack(f"<{count}h", raw[: count * 2]))


def parse_soundfont(sf_path):
    with open(sf_path, "rb") as f:
        data = f.read()

    if len(data) < 12 or data[:4] != b"RIFF" or data[8:12] != b"sfbk":
        raise ValueError(f"{sf_path}: not a valid RIFF sfbk SoundFont")

    chunks = {}
    pos = 12
    while pos + 8 <= len(data):
        cid = data[pos : pos + 4]
        csz = struct.unpack_from("<I", data, pos + 4)[0]
        if cid == b"LIST":
            sub = pos + 12
            end = min(len(data), pos + 8 + csz)
            while sub + 8 <= end:
                scid = data[sub : sub + 4]
                scsz = struct.unpack_from("<I", data, sub + 4)[0]
                chunks[scid] = data[sub + 8 : sub + 8 + scsz]
                sub += 8 + scsz + (scsz & 1)
        pos += 8 + csz + (csz & 1)

    for req in (b"phdr", b"pbag", b"pgen", b"inst", b"ibag", b"igen", b"shdr", b"smpl"):
        if req not in chunks:
            raise ValueError(f"{sf_path}: missing required SF2/SF3 chunk '{req.decode()}'")

    def unpack_list(buf, fmt):
        sz = struct.calcsize(fmt)
        return [struct.unpack_from(fmt, buf, i) for i in range(0, len(buf) - (len(buf) % sz), sz)]

    return {
        "phdrs": unpack_list(chunks[b"phdr"], "<20sHHHIII"),
        "pbags": unpack_list(chunks[b"pbag"], "<HH"),
        "pgens": unpack_list(chunks[b"pgen"], "<Hh"),
        "pmods": unpack_list(chunks[b"pmod"], "<HHhHH") if b"pmod" in chunks else [],
        "insts": unpack_list(chunks[b"inst"], "<20sH"),
        "ibags": unpack_list(chunks[b"ibag"], "<HH"),
        "igens": unpack_list(chunks[b"igen"], "<Hh"),
        "imods": unpack_list(chunks[b"imod"], "<HHhHH") if b"imod" in chunks else [],
        "shdrs": unpack_list(chunks[b"shdr"], "<20sIIIIIBbHH"),
        "smpl": chunks[b"smpl"],
    }


def merge_mod_lists(global_mods, local_mods):
    """Merge global and zone modulator lists per SF2 2.01 §8.2.4 (local overrides matching global)."""
    merged = list(global_mods)
    for m in local_mods:
        key = (m[0], m[1], m[3], m[4])
        replaced = False
        for i, gm in enumerate(merged):
            if (gm[0], gm[1], gm[3], gm[4]) == key:
                merged[i] = m
                replaced = True
                break
        if not replaced:
            merged.append(m)
    return merged


def eval_filter_mods(imods, pmods, mid_key):
    """Extract key-tracking cents offset, velocity-to-filter modulator, and velocity startAddrOff
    from SF2 mod lists.
    Per SF2 spec:
      - imod(src=0x102, dst=8, amtSrc=0) overrides the default -2400c vel->fc modulator;
        imod(src=0x102, dst=8, amtSrc=0xD02) is a separate default (vel*key->fc) and MUST NOT
        overwrite the amtSrc=0 modulator (fixes Trumpet & Fast Strings in GeneralUser-GS).
      - dst=11 (vel -> modEnvToFilterFc) is folded into vel_fc (weighted by 0.7) so loud
        brass/EP/bass notes open dynamically as authored (e.g. French Horn +6000c, Trumpet -2000c).
      - dst=0 (vel -> startAddrOff) is evaluated at nominal forte velocity (100/127) to skip
        recorded slow-swell lead-ins when authored (e.g. French Horns)."""
    key_cents = 0
    # SF2 default modulator #1: Note-On velocity -> filterFc, src=0x102 (neg linear), amtSrc=0, amt=-2400c
    vel_neg_default = -2400
    vel_neg_extra = 0
    vel_pos_cents = 0
    start_off_mod = 0

    for src, dst, amt, amt_src, _trans in imods:
        if (src & 0x80) != 0:
            continue
        ctrl = src & 0x7F
        direction = (src >> 8) & 1
        polarity = (src >> 9) & 1
        if dst == GEN_START_ADDRS_OFFSET and ctrl == 2 and amt > 0:
            # Nominal forte velocity (100/127 ~= 0.79)
            v = (1.0 - 100.0 / 127.0) if direction else (100.0 / 127.0)
            start_off_mod += int(round(amt * v))
            continue
        if dst not in (GEN_INITIAL_FILTER_FC, GEN_MOD_ENV_TO_FILTER_FC):
            continue
        weight = 1.0 if dst == GEN_INITIAL_FILTER_FC else 0.70
        if ctrl == 3 and dst == GEN_INITIAL_FILTER_FC:
            v = float(mid_key) / 127.0
            if direction:
                v = 1.0 - v
            if polarity:
                v = 2.0 * v - 1.0
            key_cents += int(round(amt * v))
        elif ctrl == 2:
            if dst == GEN_INITIAL_FILTER_FC and src == 0x102 and amt_src == 0:
                vel_neg_default = amt
            elif dst == GEN_INITIAL_FILTER_FC and src == 0x102 and amt_src == 0xD02:
                # Separate default vel*key->fc modulator; ignore amt=0 disable-overrides
                if amt != 0:
                    vel_neg_extra += int(round(amt * (float(mid_key) / 127.0)))
            elif direction == 1:
                vel_neg_extra += int(round(amt * weight))
            else:
                vel_pos_cents += int(round(amt * weight))

    for src, dst, amt, _amt_src, _trans in pmods:
        if dst not in (GEN_INITIAL_FILTER_FC, GEN_MOD_ENV_TO_FILTER_FC) or (src & 0x80) != 0:
            continue
        ctrl = src & 0x7F
        direction = (src >> 8) & 1
        polarity = (src >> 9) & 1
        weight = 1.0 if dst == GEN_INITIAL_FILTER_FC else 0.70
        if ctrl == 3 and dst == GEN_INITIAL_FILTER_FC:
            v = float(mid_key) / 127.0
            if direction:
                v = 1.0 - v
            if polarity:
                v = 2.0 * v - 1.0
            key_cents += int(round(amt * v))
        elif ctrl == 2:
            if direction == 1:
                vel_neg_extra += int(round(amt * weight))
            else:
                vel_pos_cents += int(round(amt * weight))

    vel_neg_cents = vel_neg_default + vel_neg_extra
    if abs(vel_pos_cents) > abs(vel_neg_cents):
        return key_cents, vel_pos_cents, False, start_off_mod
    return key_cents, vel_neg_cents, True, start_off_mod


def extract_preset_zones(sf, target_bank, target_preset):
    """Resolve all SF2/SF3 zones for (bank, preset) with full global bag inheritance."""
    phdrs = sf["phdrs"]
    pbags = sf["pbags"]
    pgens = sf["pgens"]
    pmods = sf["pmods"]
    insts = sf["insts"]
    ibags = sf["ibags"]
    igens = sf["igens"]
    imods = sf["imods"]
    shdrs = sf["shdrs"]

    preset_idx = None
    for pi in range(len(phdrs) - 1):
        pr = phdrs[pi][1]
        bk = phdrs[pi][2]
        if bk == target_bank and pr == target_preset:
            preset_idx = pi
            break
    if preset_idx is None:
        return None

    pbag0 = phdrs[preset_idx][3]
    pbag1 = phdrs[preset_idx + 1][3]
    global_pgens = {}
    global_pmods = []
    first_pbag = True
    raw_zones = []

    for pb in range(pbag0, pbag1):
        g0 = pbags[pb][0]
        g1 = pbags[pb + 1][0]
        m0 = pbags[pb][1]
        m1 = pbags[pb + 1][1]
        pg = dict(pgens[g0:g1])
        pm = pmods[m0:m1] if pmods else []
        if first_pbag and GEN_INSTRUMENT not in pg:
            global_pgens = pg
            global_pmods = pm
            first_pbag = False
            continue
        first_pbag = False
        if GEN_INSTRUMENT not in pg:
            continue

        # Merge global pbag + local pbag (local overrides global)
        eff_pg = dict(global_pgens)
        eff_pg.update(pg)
        eff_pmods = global_pmods + pm

        p_kr = eff_pg.get(GEN_KEY_RANGE, 0x7F00)
        p_klo, p_khi = p_kr & 0xFF, (p_kr >> 8) & 0xFF
        p_vr = eff_pg.get(GEN_VEL_RANGE, 0x7F00)
        p_vlo, p_vhi = p_vr & 0xFF, (p_vr >> 8) & 0xFF

        inst_id = eff_pg[GEN_INSTRUMENT]
        if inst_id >= len(insts) - 1:
            continue
        ib0 = insts[inst_id][1]
        ib1 = insts[inst_id + 1][1]
        global_igens = {}
        global_imods = []
        first_ibag = True

        for ib in range(ib0, ib1):
            ig0 = ibags[ib][0]
            ig1 = ibags[ib + 1][0]
            im0 = ibags[ib][1]
            im1 = ibags[ib + 1][1]
            ig = dict(igens[ig0:ig1])
            im = imods[im0:im1] if imods else []
            if first_ibag and GEN_SAMPLE_ID not in ig:
                global_igens = ig
                global_imods = im
                first_ibag = False
                continue
            first_ibag = False
            if GEN_SAMPLE_ID not in ig:
                continue

            eff_ig = dict(global_igens)
            eff_ig.update(ig)
            eff_imods = merge_mod_lists(global_imods, im)

            i_kr = eff_ig.get(GEN_KEY_RANGE, 0x7F00)
            i_klo, i_khi = i_kr & 0xFF, (i_kr >> 8) & 0xFF
            i_vr = eff_ig.get(GEN_VEL_RANGE, 0x7F00)
            i_vlo, i_vhi = i_vr & 0xFF, (i_vr >> 8) & 0xFF

            klo = max(p_klo, i_klo)
            khi = min(p_khi, i_khi)
            vlo = max(p_vlo, i_vlo)
            vhi = min(p_vhi, i_vhi)
            if klo > khi or vlo > vhi:
                continue

            sid = eff_ig[GEN_SAMPLE_ID]
            if sid >= len(shdrs) - 1:
                continue
            sh = shdrs[sid]
            # sh = (name, start, end, loopStart, loopEnd, sampleRate, origPitch, pitchCorr, sampleLink, sampleType)
            sample_type = sh[9]
            # Skip right-channel linked duplicate in mono mixer (keep mono=1 or left=2)
            if (sample_type & 0x0F) == 4:
                continue

            # Instrument generators + additive preset generators
            coarse_tune = eff_ig.get(GEN_COARSE_TUNE, 0) + eff_pg.get(GEN_COARSE_TUNE, 0)
            fine_tune = eff_ig.get(GEN_FINE_TUNE, 0) + eff_pg.get(GEN_FINE_TUNE, 0)
            atten_cb = max(0, eff_ig.get(GEN_INITIAL_ATTENUATION, 0) + eff_pg.get(GEN_INITIAL_ATTENUATION, 0))
            sample_modes = eff_ig.get(GEN_SAMPLE_MODES, 0)
            overriding_root = eff_ig.get(GEN_OVERRIDING_ROOT_KEY, -1)
            orig_pitch = sh[6] if sh[6] <= 127 else 60
            root_key = overriding_root if (0 <= overriding_root <= 127) else orig_pitch
            total_tune_cents = coarse_tune * 100 + fine_tune + sh[7]

            start_off = eff_ig.get(GEN_START_ADDRS_OFFSET, 0) + eff_ig.get(GEN_START_ADDRS_COARSE_OFFSET, 0) * 32768
            end_off = eff_ig.get(GEN_END_ADDRS_OFFSET, 0) + eff_ig.get(GEN_END_ADDRS_COARSE_OFFSET, 0) * 32768
            loop_start_off = eff_ig.get(GEN_STARTLOOP_ADDRS_OFFSET, 0) + eff_ig.get(GEN_STARTLOOP_ADDRS_COARSE_OFFSET, 0) * 32768
            loop_end_off = eff_ig.get(GEN_ENDLOOP_ADDRS_OFFSET, 0) + eff_ig.get(GEN_ENDLOOP_ADDRS_COARSE_OFFSET, 0) * 32768

            # SF2 filter & modulation envelope parameters
            mid_key = (klo + khi) // 2
            key_fc_off, vel_fc_cents, vel_fc_neg, start_off_mod = eval_filter_mods(eff_imods, eff_pmods, mid_key)
            start_off += start_off_mod
            fc_cents = eff_ig.get(GEN_INITIAL_FILTER_FC, 13500) + eff_pg.get(GEN_INITIAL_FILTER_FC, 0) + key_fc_off
            fc_cents = max(1500, min(13500, fc_cents))
            q_cb = max(0, min(120, eff_ig.get(GEN_INITIAL_FILTER_Q, 0) + eff_pg.get(GEN_INITIAL_FILTER_Q, 0)))
            mod_fc = max(-12000, min(12000, eff_ig.get(GEN_MOD_ENV_TO_FILTER_FC, 0) + eff_pg.get(GEN_MOD_ENV_TO_FILTER_FC, 0)))
            # Anchor velocity-to-filter shading at fortissimo (vel=127) and scale to 0.45x (max -1800c):
            # M4A (ChnVolSetAsm) already scales channel amplitude linearly by velocity/128, so full SF2
            # filter attenuation (-3800..-5800c) would otherwise double-attenuate medium-velocity notes.
            if not vel_fc_neg:
                fc_cents = min(13500, fc_cents + max(0, vel_fc_cents))
                vel_fc_cents = -int(round(abs(vel_fc_cents) * 0.45))
                vel_fc_neg = True
            else:
                vel_fc_cents = int(round(vel_fc_cents * 0.45))
            vel_fc_cents = max(-1800, min(1800, vel_fc_cents))

            # When playing a single primary layer from a multi-layer SF2 preset (e.g. Tine EP or
            # French Horns whose warm body layer sits at 250 Hz beneath a brighter layer), keep a
            # musical solo-layer brightness floor on non-bass melodic presets.
            if target_bank != 128 and target_preset not in (32, 33, 34, 35, 36, 37, 38, 39, 116):
                open_fc = fc_cents + max(0, mod_fc)
                if open_fc < 8800:  # ~1320 Hz
                    fc_cents = min(13500, fc_cents + (8800 - open_fc))
            elif target_bank != 128:
                open_fc = fc_cents + max(0, mod_fc)
                if open_fc < 7400:  # ~590 Hz
                    fc_cents = min(13500, fc_cents + (7400 - open_fc))
            mod_dec_tc = eff_ig.get(GEN_DECAY_MOD_ENV, -12000) + eff_pg.get(GEN_DECAY_MOD_ENV, 0)
            mod_sus = max(0, min(1000, eff_ig.get(GEN_SUSTAIN_MOD_ENV, 0) + eff_pg.get(GEN_SUSTAIN_MOD_ENV, 0)))
            if mod_dec_tc <= -11000:
                mod_dec_coeff = 0.0
            else:
                dec_sec = max(0.005, math.pow(2.0, mod_dec_tc / 1200.0))
                # Exponential decay coefficient per 60 Hz VBlank frame (~-40 dB over dec_sec)
                mod_dec_coeff = math.exp(-4.6 / (60.0 * dec_sec))

            # SF2 attenuation: 0.1 dB per unit (FluidSynth/SoundFont standard ~0.4 scale -> 10^(-cb/250))
            gain = math.pow(10.0, -atten_cb / 250.0)
            if gain < 0.05:
                gain = 0.05
            elif gain > 1.5:
                gain = 1.5

            raw_zones.append({
                "keyLo": klo,
                "keyHi": khi,
                "velLo": vlo,
                "velHi": vhi,
                "sampleId": sid,
                "rootKey": root_key,
                "totalTuneCents": total_tune_cents,
                "looped": (sample_modes & 1) != 0,
                "gain": gain,
                "startOff": start_off,
                "endOff": end_off,
                "loopStartOff": loop_start_off,
                "loopEndOff": loop_end_off,
                "filterFcCents": fc_cents,
                "filterModCents": mod_fc,
                "filterVelCents": vel_fc_cents,
                "filterVelNeg": vel_fc_neg,
                "filterQ_cB": q_cb,
                "modEnvSustain": mod_sus,
                "modEnvDecayCoeff": mod_dec_coeff,
                "decayVolEnv": int(eff_ig.get(GEN_DECAY_VOL_ENV, -12000)),
            })

    # Collapse redundant velocity-filter layers (e.g. GeneralUser Grand Piano has 49 pbags
    # pointing to the same sample/keyRange with different filter cutoffs).
    # Keep filter/gain parameters from the highest-velocity layer (open/bright reference),
    # while runtime velocity modulator dynamically warms softer notes.
    merged = {}
    for z in raw_zones:
        sig = (
            z["keyLo"], z["keyHi"], z["sampleId"], z["rootKey"],
            z["totalTuneCents"], z["looped"],
            z["startOff"], z["endOff"], z["loopStartOff"], z["loopEndOff"],
        )
        if sig not in merged:
            merged[sig] = dict(z)
        else:
            m = merged[sig]
            if z["velHi"] > m["velHi"] or (z["velHi"] == m["velHi"] and z["gain"] > m["gain"]):
                m["filterFcCents"] = z["filterFcCents"]
                m["filterModCents"] = z["filterModCents"]
                m["filterVelCents"] = z["filterVelCents"]
                m["filterVelNeg"] = z["filterVelNeg"]
                m["filterQ_cB"] = z["filterQ_cB"]
                m["modEnvSustain"] = z["modEnvSustain"]
                m["modEnvDecayCoeff"] = z["modEnvDecayCoeff"]
            m["velLo"] = min(m["velLo"], z["velLo"])
            m["velHi"] = max(m["velHi"], z["velHi"])
            m["gain"] = max(m["gain"], z["gain"])

    # Sort zones so the primary loudest musical layer wins:
    # 1) Highest gain (eliminates quiet breath/noise/ghost layers like Whistle's Wave_Noise_White
    #    or French Horn's soft secondary layer)
    # 2) Narrowest keyRange (specific multisample zones beat 0-127 global noise layers)
    # 3) Highest velocity range
    result = sorted(
        merged.values(),
        key=lambda z: (-round(z["gain"], 3), z["keyHi"] - z["keyLo"], -z["velHi"], z["keyLo"]),
    )
    return result


def load_zone_pcm(sf, zone):
    """Extract PCM16 mono samples + relative (loopStart, loopEnd, sampleRate) for a zone."""
    sh = sf["shdrs"][zone["sampleId"]]
    _, start, end, loop_start, loop_end, sample_rate, _, _, _, sample_type = sh
    smpl = sf["smpl"]

    if sample_type & SF3_SAMPLE_TYPE_VORBIS:
        # SF3: start/end are BYTE offsets in smpl; loopStart/loopEnd are relative PCM frames
        ogg_bytes = smpl[start:end]
        pcm = decode_vorbis_bytes_ffmpeg(ogg_bytes)
        rel_loop_start = loop_start + zone["loopStartOff"]
        rel_loop_end = loop_end + zone["loopEndOff"]
    else:
        # SF2: start/end/loopStart/loopEnd are PCM16 frame indices in smpl
        s0 = max(0, start + zone["startOff"])
        s1 = max(s0, end + zone["endOff"])
        byte0 = s0 * 2
        byte1 = min(len(smpl), s1 * 2)
        count = max(0, (byte1 - byte0) // 2)
        pcm = list(struct.unpack_from(f"<{count}h", smpl, byte0))
        rel_loop_start = (loop_start + zone["loopStartOff"]) - s0
        rel_loop_end = (loop_end + zone["loopEndOff"]) - s0

    length = len(pcm)
    if length == 0:
        return [], 0, 0, sample_rate

    looped = zone["looped"]
    if looped:
        rel_loop_start = max(0, min(rel_loop_start, length - 1))
        rel_loop_end = max(rel_loop_start + 1, min(rel_loop_end, length))
        if rel_loop_end <= rel_loop_start:
            looped = False
            rel_loop_start = 0
            rel_loop_end = 0
        else:
            # Trim dead samples past loopEnd (never played in continuous loop mode)
            if rel_loop_end < length:
                pcm = pcm[:rel_loop_end]
                length = len(pcm)
    else:
        rel_loop_start = 0
        rel_loop_end = 0

    # Trim dead leading digital silence (< 5% of peak) snapped back to a zero-crossing so
    # staccato GBA notes (e.g. Trumpet-A#3/E4 12-13 ms silence, Tuba 15-20 ms) hit on time.
    # Never trims into the loop region or more than 25% of an unlooped sample.
    peak = max(abs(x) for x in pcm)
    if peak >= 32:
        thresh = int(peak * 0.05)
        first_active = 0
        for idx, x in enumerate(pcm):
            if abs(x) >= thresh:
                first_active = idx
                break
        max_trim = (rel_loop_start - 64) if (looped and rel_loop_start > 64) else (length // 4)
        if first_active > 16 and max_trim > 16:
            trim = min(first_active, max_trim)
            zc = trim
            while zc > 0 and zc > trim - 128:
                if (pcm[zc - 1] <= 0 <= pcm[zc]) or (pcm[zc - 1] >= 0 >= pcm[zc]):
                    break
                zc -= 1
            if zc > 8:
                pcm = pcm[zc:]
                length = len(pcm)
                if looped:
                    rel_loop_start -= zc
                    rel_loop_end -= zc

        # Also advance past overly sluggish >200 ms recorded fade-ins on sustained looped samples
        # (e.g. French Horn-A#2 600 ms swell where first-80ms RMS < 42% of loop RMS), because GBA
        # M4A controls swells via envelope attack/VOL and expects immediate sample body on short notes.
        if looped and rel_loop_start > int(0.20 * sample_rate) and rel_loop_end > rel_loop_start:
            n80 = min(length, max(32, int(0.08 * sample_rate)))
            st_l = max(1, (rel_loop_end - rel_loop_start) // 512)
            loop_rng = range(rel_loop_start, rel_loop_end, st_l)
            r_loop = math.sqrt(sum(float(pcm[i]) * float(pcm[i]) for i in loop_rng) / max(1, len(loop_rng)))
            r_80 = math.sqrt(sum(float(pcm[i]) * float(pcm[i]) for i in range(0, n80, 2)) / max(1, len(range(0, n80, 2))))
            if r_loop > 300.0 and r_80 < 0.42 * r_loop:
                step_hop = max(64, int(0.02 * sample_rate))
                win_len = max(64, int(0.06 * sample_rate))
                max_adv = min(rel_loop_start - int(0.08 * sample_rate), int(0.24 * sample_rate))
                adv = 0
                cand = step_hop
                while cand + win_len < max_adv:
                    w_rng = range(cand, cand + win_len, 2)
                    r_w = math.sqrt(sum(float(pcm[i]) * float(pcm[i]) for i in w_rng) / max(1, len(w_rng)))
                    adv = cand
                    if r_w >= 0.50 * r_loop:
                        break
                    cand += step_hop
                if adv > 16:
                    zc = adv
                    while zc > 0 and zc > adv - 256:
                        if (pcm[zc - 1] <= 0 <= pcm[zc]) or (pcm[zc - 1] >= 0 >= pcm[zc]):
                            break
                        zc -= 1
                    if zc > 16:
                        pcm = pcm[zc:]
                        rel_loop_start -= zc
                        rel_loop_end -= zc

    return pcm, rel_loop_start, rel_loop_end, sample_rate


HQ_REF_RMS = 0.30


def is_naturally_decaying_pcm(pcm, l_start, l_end, srate):
    """Detect looped samples that already have natural acoustic decay baked into PCM
    (e.g. Grand Piano 3.7x, Glockenspiel 3.2x, Tubular Bells 10.2x, Harp 15.1x, Guitar 2.8x)."""
    if not pcm or l_end <= l_start:
        return True
    e_end = min(len(pcm), max(64, int(0.18 * srate)))
    st_e = max(1, e_end // 256)
    e_rng = range(0, e_end, st_e)
    r_e = math.sqrt(sum(float(pcm[i]) * float(pcm[i]) for i in e_rng) / max(1, len(e_rng)))
    st_l = max(1, (l_end - l_start) // 256)
    l_rng = range(l_start, l_end, st_l)
    r_l = math.sqrt(sum(float(pcm[i]) * float(pcm[i]) for i in l_rng) / max(1, len(l_rng)))
    return (r_l <= 1.0) or (r_e > 1.80 * r_l)


def compute_postfilter_zone_gain(pcm, l_start, l_end, srate, z, is_drum, drum_key, target_rms=HQ_REF_RMS):
    """Stage 1 calibration: simulate exact 48 kHz post-biquad-filter output for this specific zone
    so every zone 0..127 across a preset has uniform post-filter loudness (eliminating register
    drops like Trumpet-B5 -8 dB or Fast Strings C5 -6.5 dB and compensating LPF energy loss)."""
    lframes = len(pcm)
    if lframes == 0:
        return 1.0, True
    looped = (l_end > l_start)
    decaying = (not looped) or is_naturally_decaying_pcm(pcm, l_start, l_end, srate)

    sr_sim = 48000.0
    if is_drum:
        play_rate = float(srate) * math.pow(2.0, (drum_key - z["rootKey"] + z["totalTuneCents"] / 100.0) / 12.0)
    else:
        rk = z["rootKey"]
        center_k = (z["keyLo"] + min(88, z["keyHi"])) // 2
        mid_k = max(z["keyLo"], min(z["keyHi"], max(rk - 5, min(rk + 3, center_k))))
        play_rate = float(srate) * math.pow(2.0, (mid_k - rk + z["totalTuneCents"] / 100.0) / 12.0)
    step = max(0.02, play_rate / sr_sim)

    use_flt = (z["filterFcCents"] < 13200 or z["filterQ_cB"] > 0 or z["filterVelCents"] != 0)
    fc = float(z["filterFcCents"])
    modfc = float(z["filterModCents"])
    velfc = float(z["filterVelCents"])
    vel_neg = bool(z["filterVelNeg"])
    qcb = float(z["filterQ_cB"])
    sus = 1.0 - (float(z["modEnvSustain"]) / 1000.0)
    mdec = float(z["modEnvDecayCoeff"])
    vel_norm = 112.0 / 127.0
    vel_fac = (1.0 - vel_norm) if vel_neg else vel_norm

    def sim_window(start_pos, n_out, init_mod_env, decay_mod):
        if n_out <= 0:
            return 0.0
        pos = float(start_pos)
        mod_env = init_mod_env
        z1 = 0.0
        z2 = 0.0
        sq = 0.0
        cnt = 0
        loop_len = l_end - l_start
        blk_sz = 800  # 60 Hz @ 48 kHz (bit-for-bit identical to GenerateHqAudio)
        for blk in range(0, n_out, blk_sz):
            end = min(n_out, blk + blk_sz)
            if use_flt:
                eff_c = fc + mod_env * modfc + vel_fac * velfc
                if eff_c < 1500.0:
                    eff_c = 1500.0
                elif eff_c > 13500.0:
                    eff_c = 13500.0
                fc_hz = min(0.45 * sr_sim, 8.176 * math.pow(2.0, eff_c / 1200.0))
                w0 = 6.283185307 * fc_hz / sr_sim
                cw = math.cos(w0)
                sw = math.sin(w0)
                qlin = 0.70710678 * math.pow(10.0, qcb / 200.0)
                alpha = sw / (2.0 * qlin)
                inva0 = 1.0 / (1.0 + alpha)
                b0 = (1.0 - cw) * 0.5 * inva0
                b1 = (1.0 - cw) * inva0
                b2 = b0
                a1 = (-2.0 * cw) * inva0
                a2 = (1.0 - alpha) * inva0
                for _ in range(blk, end):
                    idx = int(pos)
                    if looped and idx >= l_end:
                        idx = l_start + ((idx - l_start) % loop_len)
                    elif idx >= lframes:
                        break
                    x = pcm[idx] / 32768.0
                    y = b0 * x + z1
                    z1 = b1 * x - a1 * y + z2
                    z2 = b2 * x - a2 * y
                    sq += y * y
                    cnt += 1
                    pos += step
                if decay_mod:
                    mod_env = sus + (mod_env - sus) * mdec
            else:
                for _ in range(blk, end):
                    idx = int(pos)
                    if looped and idx >= l_end:
                        idx = l_start + ((idx - l_start) % loop_len)
                    elif idx >= lframes:
                        break
                    x = pcm[idx] / 32768.0
                    sq += x * x
                    cnt += 1
                    pos += step
        return math.sqrt(sq / max(1, cnt)) if cnt > 0 else 0.0

    if not looped:
        n_early = min(int(0.15 * sr_sim), max(32, int(lframes / step)))
        post_rms = sim_window(0.0, n_early, 1.0, True)
    elif decaying:
        n_early = int(0.20 * sr_sim)
        post_rms = sim_window(0.0, n_early, 1.0, True)
    else:
        rms_early = sim_window(0.0, int(0.20 * sr_sim), 1.0, True)
        # Evaluate sustain loop at realistic held-note filter state (t ~= 350 ms = 21 VBlank frames),
        # not t -> infinity, so 2-second brass modEnv decays don't over-boost attack transients.
        mod_at_hold = sus + (1.0 - sus) * math.pow(mdec, 21.0)
        rms_loop = sim_window(float(l_start), int(0.12 * sr_sim), mod_at_hold, False)
        post_rms = (0.45 * rms_early + 0.55 * rms_loop) if rms_loop > 1e-5 else rms_early

    if post_rms < 1e-4:
        return 1.0, decaying
    gain = target_rms / post_rms
    return max(0.20, min(3.60, gain)), decaying


def load_gba_wave_index(repo_root):
    """Parse sound/direct_sound_data.inc to map DirectSoundWaveData_* -> .bin path."""
    inc_path = os.path.join(repo_root, "sound", "direct_sound_data.inc")
    sym_to_bin = {}
    if not os.path.isfile(inc_path):
        return sym_to_bin
    cur_sym = None
    with open(inc_path, "r", encoding="utf-8", errors="ignore") as f:
        for line in f:
            s = line.strip()
            if s.startswith("DirectSoundWaveData_") and ":" in s:
                cur_sym = s.split(":", 1)[0].strip()
            elif cur_sym and ".incbin" in s and '"' in s:
                parts = s.split('"')
                if len(parts) >= 2:
                    sym_to_bin[cur_sym] = os.path.join(repo_root, parts[1])
                    cur_sym = None
    return sym_to_bin


def measure_gba_wave_rms(bin_path, wave_sym, is_drum, force_decay_metric):
    """Stage 2 calibration: measure exact acoustic RMS of the original GBA .bin wave
    using the same window metric so every mapped HQ instrument locks to GBA Emerald mix parity."""
    if not bin_path or not os.path.isfile(bin_path):
        return HQ_REF_RMS
    with open(bin_path, "rb") as f:
        raw = f.read()
    if len(raw) <= 16:
        return HQ_REF_RMS
    _typ, stat, freq, lstart, size = struct.unpack_from("<HHIII", raw, 0)
    size = min(size, len(raw) - 16)
    if size <= 0:
        return HQ_REF_RMS
    samples = struct.unpack_from(f"<{size}b", raw, 16)
    looped = ((stat & 0xC000) != 0) and (size > lstart) and (not is_drum)

    # Determine natural playback rate of this GBA wave at its intended register
    sr_c4 = float(freq) / 1024.0
    play_key = 60
    if not is_drum:
        tail = wave_sym.rsplit("_", 1)[-1]
        if tail.isdigit():
            play_key = int(tail)
        elif wave_sym.endswith("_low"):
            play_key = 52
        elif wave_sym.endswith("_high"):
            play_key = 76
    sr_play = sr_c4 if is_drum else (sr_c4 * math.pow(2.0, (play_key - 60.0) / 12.0))
    sr_play = max(1000.0, sr_play)

    sr_sim = 24000.0
    step = sr_play / sr_sim

    def gba_window_rms(start_pos, n_out):
        if n_out <= 0:
            return 0.0
        pos = float(start_pos)
        sq = 0.0
        cnt = 0
        loop_len = size - lstart
        for _ in range(n_out):
            idx = int(pos)
            if looped and idx >= size:
                idx = lstart + ((idx - lstart) % loop_len)
            elif idx >= size:
                break
            x = samples[idx] / 128.0
            sq += x * x
            cnt += 1
            pos += step
        return math.sqrt(sq / max(1, cnt)) if cnt > 0 else HQ_REF_RMS

    if not looped:
        n_early = min(int(0.15 * sr_sim), max(16, int(size / step)))
        return gba_window_rms(0.0, n_early)
    if force_decay_metric:
        return gba_window_rms(0.0, int(0.20 * sr_sim))
    rms_early = gba_window_rms(0.0, int(0.20 * sr_sim))
    rms_loop = gba_window_rms(float(lstart), int(0.12 * sr_sim))
    return 0.40 * rms_early + 0.60 * rms_loop


def apply_attack_trim(pcm, l_start, l_end, srate, trim_ms):
    """Trim leading attack milliseconds with a 3 ms linear fade-in anti-click."""
    if trim_ms <= 0 or not pcm or srate <= 0:
        return pcm, l_start, l_end
    trim_n = int(round(srate * trim_ms / 1000.0))
    if l_end > l_start:
        trim_n = min(trim_n, max(0, l_start - 64))
    else:
        trim_n = min(trim_n, max(0, len(pcm) // 3))
    if trim_n <= 0:
        return pcm, l_start, l_end
    out = list(pcm[trim_n:])
    if l_end > l_start:
        l_start -= trim_n
        l_end -= trim_n
    fade_n = min(len(out), max(1, int(round(srate * 0.003))))
    for i in range(fade_n):
        out[i] = int(round(out[i] * (i / float(fade_n))))
    return out, l_start, l_end


def apply_loop_seam_xfade(pcm, l_start, l_end):
    """Apply a short linear crossfade at the end of a melodic loop to remove seam clicks."""
    if l_end <= l_start or l_start < 8 or (l_end - l_start) < 64:
        return pcm
    if abs(pcm[l_end - 1] - pcm[l_start]) <= 300:
        return pcm
    w = min(64, l_start, (l_end - l_start) // 4)
    out = list(pcm)
    for i in range(w):
        t = (i + 1) / float(w + 1)
        v = int(round((1.0 - t) * out[l_end - w + i] + t * out[l_start - w + i]))
        out[l_end - w + i] = max(-32768, min(32767, v))
    return out


def bake_drum_pcm(sf, resolved_zones, drum_key, filter_offset=0):
    """Bake multi-layer and/or looped SF2 drum zones at drum_key into a single one-shot PCM16 buffer.
    Returns (pcm, out_srate, synth_zone) for composite/looped drums, or None for simple single one-shot drums.
    """
    key_zones = [z for z in resolved_zones if z["keyLo"] <= drum_key <= z["keyHi"]]
    if not key_zones:
        return None
    active = [z for z in key_zones if z["velLo"] <= 112 <= z["velHi"]]
    if not active:
        max_vhi = max(z["velHi"] for z in key_zones)
        active = [z for z in key_zones if z["velHi"] == max_vhi]

    if len(active) == 1 and not active[0]["looped"]:
        return None

    loaded = []
    out_srate = 44100
    max_len_s = 0.35
    for z in active:
        pcm, ls, le, srate = load_zone_pcm(sf, z)
        if not pcm:
            continue
        out_srate = max(out_srate, int(srate))
        play_rate = float(srate) * math.pow(2.0, (drum_key - z["rootKey"] + z.get("totalTuneCents", 0) / 100.0) / 12.0)
        if z["looped"] and le > ls:
            dve = int(z.get("decayVolEnv", -12000))
            if dve <= -11000:
                tau_s = 0.45
                dur_s = 1.40
            else:
                t_decay = math.pow(2.0, dve / 1200.0)
                tau_s = max(0.08, t_decay / 11.05)
                dur_s = max(0.35, min(2.20, t_decay))
        else:
            tau_s = 0.0
            dur_s = len(pcm) / max(1.0, play_rate)
        max_len_s = max(max_len_s, min(2.20, dur_s))
        loaded.append((z, pcm, ls, le, srate, play_rate, tau_s, dur_s))

    if not loaded:
        return None

    out_len = max(64, int(round(max_len_s * out_srate)))
    mix = [0.0] * out_len
    inv32k = 1.0 / 32768.0

    for z, pcm, ls, le, srate, play_rate, tau_s, dur_s in loaded:
        looped = z["looped"] and (le > ls)
        lframes = len(pcm)
        loop_len = (le - ls) if looped else 0
        step = max(0.02, play_rate / float(out_srate))
        n_layer = min(out_len, max(1, int(round(dur_s * out_srate))))
        g = float(z.get("gain", 1.0))

        fc = max(1500.0, min(13500.0, float(z.get("filterFcCents", 13500)) + float(filter_offset)))
        qcb = float(z.get("filterQ_cB", 0))
        use_flt = (fc < 13200.0 or qcb > 0.0)
        if use_flt:
            fc_hz = min(0.45 * out_srate, 8.176 * math.pow(2.0, fc / 1200.0))
            w0 = 6.283185307 * fc_hz / float(out_srate)
            cw = math.cos(w0)
            sw = math.sin(w0)
            qlin = 0.70710678 * math.pow(10.0, qcb / 200.0)
            alpha = sw / (2.0 * qlin)
            inva0 = 1.0 / (1.0 + alpha)
            b0 = (1.0 - cw) * 0.5 * inva0
            b1 = (1.0 - cw) * inva0
            b2 = b0
            a1 = (-2.0 * cw) * inva0
            a2 = (1.0 - alpha) * inva0
            z1 = 0.0
            z2 = 0.0

        fade_n = min(n_layer, int(0.04 * out_srate)) if looped else 0
        fade_start = n_layer - fade_n
        inv_tau = (1.0 / (tau_s * out_srate)) if (looped and tau_s > 0.0) else 0.0

        pos = 0.0
        for i in range(n_layer):
            if looped and pos >= le:
                pos = ls + ((pos - ls) % loop_len)
            idx = int(pos)
            if idx >= lframes:
                break
            frac = pos - idx
            nidx = idx + 1
            if looped and nidx >= le:
                nidx = ls
            elif nidx >= lframes:
                nidx = idx
            x = (pcm[idx] + (pcm[nidx] - pcm[idx]) * frac) * inv32k
            if use_flt:
                y = b0 * x + z1
                z1 = b1 * x - a1 * y + z2
                z2 = b2 * x - a2 * y
                x = y
            env = g
            if looped:
                if inv_tau > 0.0:
                    env *= math.exp(-i * inv_tau)
                if fade_n > 0 and i >= fade_start:
                    env *= (n_layer - i) / float(fade_n)
            mix[i] += x * env
            pos += step

    peak = max((abs(v) for v in mix), default=0.0)
    scale = (0.90 / peak) if peak > 1e-4 else 1.0
    pcm_out = [max(-32767, min(32767, int(round(v * scale * 32767.0)))) for v in mix]

    # Build-time sanity guard against silent or delayed drum bakes
    pk_i = max((abs(s) for s in pcm_out), default=0)
    pk_db = 20.0 * math.log10(max(pk_i / 32768.0, 1e-9)) if pk_i > 0 else -99.0
    if pk_i == 0 or pk_db < -25.0:
        print(f"[WARN] bake_drum_pcm: drumKey={drum_key} peak={pk_db:+.2f} dBFS (< -25 dB)", file=sys.stderr)
    elif out_srate > 0:
        thresh = pk_i * math.pow(10.0, -30.0 / 20.0)
        first_idx = next((i for i, s in enumerate(pcm_out) if abs(s) >= thresh), -1)
        first_ms = (first_idx * 1000.0 / out_srate) if first_idx >= 0 else 9999.0
        if first_ms > 20.0:
            print(f"[WARN] bake_drum_pcm: drumKey={drum_key} first_above_-30dB={first_ms:.1f} ms (> 20 ms)", file=sys.stderr)

    synth_zone = {
        "keyLo": drum_key,
        "keyHi": drum_key,
        "velLo": 0,
        "velHi": 127,
        "sampleId": -1,
        "rootKey": drum_key,
        "totalTuneCents": 0,
        "looped": False,
        "gain": 1.0,
        "startOff": 0,
        "endOff": 0,
        "loopStartOff": 0,
        "loopEndOff": 0,
        "filterFcCents": 13500,
        "filterModCents": 0,
        "filterVelCents": 0,
        "filterVelNeg": False,
        "filterQ_cB": 0,
        "modEnvSustain": 0,
        "modEnvDecayCoeff": 0.0,
        "decayVolEnv": -12000,
    }
    return pcm_out, out_srate, synth_zone


def compile_bank(sf_path, mapping_path, out_dir):
    os.makedirs(out_dir, exist_ok=True)
    sf = parse_soundfont(sf_path)

    with open(mapping_path, "r", encoding="utf-8") as f:
        mapping = json.load(f)

    entries = mapping.get("instruments", [])
    repo_root = os.path.dirname(os.path.dirname(os.path.abspath(mapping_path)))
    gba_wave_bins = load_gba_wave_index(repo_root)

    # Deduplicate presets by (bank, preset, filterDrumKey)
    # For drums, we only include zones matching drumKey (massive tree-shaking!).
    preset_key_to_idx = {}
    preset_is_decaying = {}
    presets = []       # list of (zoneStart, zoneCount)
    zones = []         # list of packed zone dicts
    sample_cache = {}  # (sampleId, startOff, endOff, loopStart, loopEnd, looped) -> (offset, bytes, len, lStart, lEnd, rate, pcm)
    sample_blob = bytearray()
    raw_map_rows = []
    skipped = []

    for item in entries:
        wave_sym = item["wave"]
        bank = int(item["bank"])
        preset = int(item["preset"])
        is_drum = bool(item.get("drum", bank == 128))
        drum_key = int(item.get("drumKey", 60)) if is_drum else 0
        prefer_loop = bool(item.get("preferLoop", not is_drum))
        gain_trim = float(item.get("gain", 1.0))
        transpose = int(item.get("transpose", 0))
        tune_cents = int(item.get("tuneCents", 0))
        filter_offset = int(item.get("filterOffset", 0))
        attack_trim_ms = max(0, int(item.get("attackTrimMs", 0)))
        pitch_scale = math.pow(2.0, float(transpose) / 12.0)

        pkey = (bank, preset, drum_key if is_drum else -1, 1 if prefer_loop else 0, tune_cents, filter_offset, attack_trim_ms)
        if pkey not in preset_key_to_idx:
            resolved = extract_preset_zones(sf, bank, preset)
            if not resolved:
                skipped.append((wave_sym, f"{bank}:{preset} not found"))
                continue

            drum_baked = None
            if is_drum:
                resolved = [z for z in resolved if z["keyLo"] <= drum_key <= z["keyHi"]]
                if not resolved:
                    skipped.append((wave_sym, f"{bank}:{preset} key {drum_key} not found"))
                    continue
                drum_baked = bake_drum_pcm(sf, resolved, drum_key, filter_offset=filter_offset)
                if drum_baked is not None:
                    b_pcm, b_srate, b_zone = drum_baked
                    resolved = [b_zone]
                else:
                    # Single non-looped drum zone: keep exact existing behavior
                    active_d = [z for z in resolved if z["velLo"] <= 112 <= z["velHi"]]
                    best_drum = dict(active_d[0] if active_d else resolved[0])
                    best_drum["looped"] = False
                    resolved = [best_drum]
            elif prefer_loop:
                # If a melodic preset has looped sustained zones, prioritize them ahead of
                # one-shot click/attack layers (e.g. Percussive Organ click vs sustained body).
                has_any_loop = any(z["looped"] for z in resolved)
                if has_any_loop:
                    resolved = sorted(
                        resolved,
                        key=lambda z: (0 if z["looped"] else 1, -round(z["gain"], 3), z["keyHi"] - z["keyLo"], -z["velHi"]),
                    )
            else:
                resolved = [dict(z, looped=False) for z in resolved]

            zone_start = len(zones)
            decay_votes = 0
            for z in resolved:
                if drum_baked is not None:
                    pcm, srate = drum_baked[0], drum_baked[1]
                    l_start = l_end = 0
                    if attack_trim_ms > 0:
                        pcm, l_start, l_end = apply_attack_trim(pcm, l_start, l_end, srate, attack_trim_ms)
                    while len(sample_blob) & 3:
                        sample_blob.append(0)
                    s_off = len(sample_blob)
                    enc = struct.pack(f"<{len(pcm)}h", *pcm)
                    sample_blob.extend(enc)
                    s_bytes = len(enc)
                    length_frames = len(pcm)
                else:
                    cache_key = (
                        z["sampleId"], z["startOff"], z["endOff"],
                        z["loopStartOff"], z["loopEndOff"], z["looped"],
                        attack_trim_ms,
                    )
                    if cache_key not in sample_cache:
                        pcm, l_start, l_end, srate = load_zone_pcm(sf, z)
                        if len(pcm) == 0:
                            continue
                        if attack_trim_ms > 0:
                            pcm, l_start, l_end = apply_attack_trim(pcm, l_start, l_end, srate, attack_trim_ms)
                        if z["looped"]:
                            pcm = apply_loop_seam_xfade(pcm, l_start, l_end)
                        # 4-byte align each sample blob
                        while len(sample_blob) & 3:
                            sample_blob.append(0)
                        s_off = len(sample_blob)
                        enc = struct.pack(f"<{len(pcm)}h", *pcm)
                        sample_blob.extend(enc)
                        s_bytes = len(enc)
                        sample_cache[cache_key] = (s_off, s_bytes, len(pcm), l_start, l_end, srate, pcm)

                    s_off, s_bytes, length_frames, l_start, l_end, srate, pcm = sample_cache[cache_key]
                if filter_offset != 0:
                    eff_fc = max(1500, min(13500, z["filterFcCents"] + filter_offset))
                    z = dict(z, filterFcCents=eff_fc)
                norm_gain, z_decay = compute_postfilter_zone_gain(pcm, l_start, l_end, srate, z, is_drum, drum_key)
                if z_decay:
                    decay_votes += 1

                flags = 0
                if l_end > l_start:
                    flags |= HQ_ZONE_FLAG_LOOP
                if z["filterFcCents"] < 13200 or z["filterQ_cB"] > 0 or z["filterVelCents"] != 0:
                    flags |= HQ_ZONE_FLAG_FILTER
                if z["filterVelNeg"]:
                    flags |= HQ_ZONE_FLAG_FILTER_VEL_NEG

                # For melodic presets: step at C4 (MIDI 60).
                # For drum presets: step at drumKey (so ratioFromC4=1 plays exact drumKey pitch).
                ref_key = drum_key if is_drum else 60
                pitch_at_ref = float(srate) * math.pow(2.0, (ref_key - z["rootKey"] + (z["totalTuneCents"] + tune_cents) / 100.0) / 12.0)

                zones.append({
                    "keyLo": z["keyLo"],
                    "keyHi": z["keyHi"],
                    "velLo": z["velLo"],
                    "velHi": z["velHi"],
                    "flags": flags,
                    "rootKey": z["rootKey"],
                    "sampleOffset": s_off,
                    "sampleBytes": s_bytes,
                    "lengthFrames": length_frames,
                    "loopStart": l_start,
                    "loopEnd": l_end,
                    "pitchScaleAtC4": pitch_at_ref,
                    "gain": norm_gain,
                    "filterFcCents": z["filterFcCents"],
                    "filterModCents": z["filterModCents"],
                    "filterVelCents": z["filterVelCents"],
                    "filterQ_cB": z["filterQ_cB"],
                    "modEnvSustain": z["modEnvSustain"],
                    "modEnvDecayCoeff": z["modEnvDecayCoeff"],
                })

            zone_count = len(zones) - zone_start
            if zone_count == 0:
                skipped.append((wave_sym, f"{bank}:{preset} had 0 valid samples"))
                continue

            pidx_new = len(presets)
            preset_key_to_idx[pkey] = pidx_new
            preset_is_decaying[pidx_new] = (not prefer_loop) or (decay_votes * 2 >= zone_count)
            presets.append((zone_start, zone_count))

        pidx = preset_key_to_idx[pkey]
        map_flags = HQ_MAP_FLAG_DRUM if is_drum else 0
        gba_rms = measure_gba_wave_rms(
            gba_wave_bins.get(wave_sym),
            wave_sym,
            is_drum,
            preset_is_decaying[pidx],
        )
        raw_map_rows.append((wave_sym, pidx, map_flags, drum_key, transpose, gain_trim, pitch_scale, gba_rms))

    # Average GBA reference RMS across melodic sibling waves sharing the same presetIndex
    # (e.g. piano1_48/60/72/84, trumpet_60/72/84, string_ensemble_60/72/84) so keysplit
    # transitions remain 100% seamless while locking each preset to its exact GBA Emerald mix level.
    preset_gba_rms_list = {}
    for _wsym, pidx, mflags, _dkey, _tr, _gtrim, _ps, g_rms in raw_map_rows:
        if (mflags & HQ_MAP_FLAG_DRUM) == 0:
            preset_gba_rms_list.setdefault(pidx, []).append(g_rms)

    c_map_rows = []
    for wave_sym, pidx, mflags, drum_key, transpose, gain_trim, pitch_scale, g_rms in raw_map_rows:
        if (mflags & HQ_MAP_FLAG_DRUM) == 0 and pidx in preset_gba_rms_list:
            vals = preset_gba_rms_list[pidx]
            ref_gba_rms = sum(vals) / len(vals)
        else:
            ref_gba_rms = g_rms
        auto_parity = max(0.35, min(2.60, ref_gba_rms / HQ_REF_RMS))
        final_entry_gain = gain_trim * auto_parity
        c_map_rows.append((wave_sym, pidx, mflags, drum_key, transpose, final_entry_gain, pitch_scale))

    # Optional CGB/PSG pure-wave SF2 presets (Option 2: 1:80, 1:81, 8:80)
    cgb_cfg = mapping.get("cgbPresets") or {}
    cgb_square_row = (0, 0.0, 0)
    cgb_wave_default_row = (0, 0.0, 0)
    cgb_wave_rows = []

    def ensure_cgb_preset(spec, label):
        if not spec:
            return None
        b = int(spec["bank"])
        p = int(spec["preset"])
        g = float(spec.get("gain", 0.5))
        tr = int(spec.get("transpose", 0))
        tc = int(spec.get("tuneCents", 0))
        fo = int(spec.get("filterOffset", 0))
        atm = int(spec.get("attackTrimMs", 0))
        pref_loop = bool(spec.get("preferLoop", True))
        pkey_cgb = (b, p, False, 0, pref_loop, tc, fo, atm)
        if pkey_cgb not in preset_key_to_idx:
            reuse = next(
                (idx for k, idx in preset_key_to_idx.items()
                 if k[0] == b and k[1] == p and not k[2] and k[4] == pref_loop and k[5] == tc and k[6] == fo and k[7] == atm),
                None,
            )
            if reuse is not None:
                return (reuse, g, tr)
            resolved_cgb = extract_preset_zones(sf, b, p)
            if not resolved_cgb:
                skipped.append((label, f"preset {b}:{p} not found or empty"))
                return None
            if pref_loop:
                if any(z["looped"] for z in resolved_cgb):
                    resolved_cgb = sorted(
                        resolved_cgb,
                        key=lambda z: (0 if z["looped"] else 1, -round(z["gain"], 3), z["keyHi"] - z["keyLo"], -z["velHi"]),
                    )
            else:
                resolved_cgb = [dict(z, looped=False) for z in resolved_cgb]
            z_start = len(zones)
            for z in resolved_cgb:
                ck = (z["sampleId"], z["startOff"], z["endOff"], z["loopStartOff"], z["loopEndOff"], z["looped"], atm)
                if ck not in sample_cache:
                    pcm, l_start, l_end, srate = load_zone_pcm(sf, z)
                    if len(pcm) == 0:
                        continue
                    if atm > 0:
                        pcm, l_start, l_end = apply_attack_trim(pcm, l_start, l_end, srate, atm)
                    while len(sample_blob) & 3:
                        sample_blob.append(0)
                    s_off = len(sample_blob)
                    enc = struct.pack(f"<{len(pcm)}h", *pcm)
                    sample_blob.extend(enc)
                    sample_cache[ck] = (s_off, len(enc), len(pcm), l_start, l_end, srate, pcm)
                s_off, s_bytes, length_frames, l_start, l_end, srate, pcm = sample_cache[ck]
                if fo != 0:
                    eff_fc = max(1500, min(13500, z["filterFcCents"] + fo))
                    z = dict(z, filterFcCents=eff_fc)
                norm_gain, _ = compute_postfilter_zone_gain(pcm, l_start, l_end, srate, z, False, 0)
                flags = HQ_ZONE_FLAG_LOOP if l_end > l_start else 0
                if z["filterFcCents"] < 13200 or z["filterQ_cB"] > 0 or z["filterVelCents"] != 0:
                    flags |= HQ_ZONE_FLAG_FILTER
                if z["filterVelNeg"]:
                    flags |= HQ_ZONE_FLAG_FILTER_VEL_NEG
                pitch_at_ref = float(srate) * math.pow(2.0, (60 - z["rootKey"] + (z["totalTuneCents"] + tc) / 100.0) / 12.0)
                zones.append({
                    "keyLo": z["keyLo"], "keyHi": z["keyHi"],
                    "velLo": z["velLo"], "velHi": z["velHi"],
                    "flags": flags, "rootKey": z["rootKey"],
                    "sampleOffset": s_off, "sampleBytes": s_bytes,
                    "lengthFrames": length_frames, "loopStart": l_start, "loopEnd": l_end,
                    "pitchScaleAtC4": pitch_at_ref, "gain": norm_gain,
                    "filterFcCents": z["filterFcCents"], "filterModCents": z["filterModCents"],
                    "filterVelCents": z["filterVelCents"], "filterQ_cB": z["filterQ_cB"],
                    "modEnvSustain": z["modEnvSustain"], "modEnvDecayCoeff": z["modEnvDecayCoeff"],
                })
            if len(zones) == z_start:
                skipped.append((label, f"preset {b}:{p} had 0 valid samples"))
                return None
            pidx_cgb = len(presets)
            preset_key_to_idx[pkey_cgb] = pidx_cgb
            presets.append((z_start, len(zones) - z_start))
        return (preset_key_to_idx[pkey_cgb], g, tr)

    sq_res = ensure_cgb_preset(cgb_cfg.get("square"), "cgbPresets.square")
    if sq_res is not None:
        cgb_square_row = sq_res
    wv_res = ensure_cgb_preset(cgb_cfg.get("waveDefault"), "cgbPresets.waveDefault")
    if wv_res is not None:
        cgb_wave_default_row = wv_res
    for wsym, wspec in (cgb_cfg.get("waveOverrides") or {}).items():
        res = ensure_cgb_preset(wspec, f"cgbPresets.waveOverrides.{wsym}")
        if res is not None:
            cgb_wave_rows.append((wsym, res[0], res[1], res[2]))

    # Build hq_bank.bin
    header_size = 32
    preset_offset = header_size
    preset_bytes = bytearray()
    for zstart, zcount in presets:
        preset_bytes.extend(struct.pack("<II", zstart, zcount))

    zone_offset = preset_offset + len(preset_bytes)
    zone_bytes = bytearray()
    for z in zones:
        zone_bytes.extend(struct.pack(
            "<BBBBHBBIIIIIffhhhHHHf",
            z["keyLo"], z["keyHi"], z["velLo"], z["velHi"],
            z["flags"], z["rootKey"], 0,
            z["sampleOffset"], z["sampleBytes"], z["lengthFrames"],
            z["loopStart"], z["loopEnd"],
            z["pitchScaleAtC4"], z["gain"],
            z["filterFcCents"], z["filterModCents"], z["filterVelCents"],
            z["filterQ_cB"], z["modEnvSustain"], 0,
            z["modEnvDecayCoeff"],
        ))

    # 16-byte align sampleDataOffset
    sample_data_offset = (zone_offset + len(zone_bytes) + 15) & ~15
    pad_len = sample_data_offset - (zone_offset + len(zone_bytes))
    total_size = sample_data_offset + len(sample_blob)

    header_bytes = struct.pack(
        "<IIIIIIII",
        HQ_BANK_MAGIC, HQ_BANK_VERSION,
        len(presets), len(zones),
        preset_offset, zone_offset, sample_data_offset, total_size,
    )

    bin_path = os.path.join(out_dir, "hq_bank.bin")
    with open(bin_path, "wb") as f:
        f.write(header_bytes)
        f.write(preset_bytes)
        f.write(zone_bytes)
        if pad_len:
            f.write(b"\x00" * pad_len)
        f.write(sample_blob)

    # Emit hq_bank_data.s (GAS .incbin, 16-byte aligned in .rodata, 0 relocations)
    asm_path = os.path.join(out_dir, "hq_bank_data.s")
    bin_rel = os.path.basename(bin_path)
    with open(asm_path, "w", encoding="utf-8") as f:
        f.write(
            "\t.section .rodata\n"
            "\t.balign 16\n"
            "\t.global gHqBankData\n"
            "gHqBankData:\n"
            f'\t.incbin "{bin_rel}"\n'
            "\t.global gHqBankDataEnd\n"
            "gHqBankDataEnd:\n"
        )

    # Emit hq_bank_map.c
    map_c_path = os.path.join(out_dir, "hq_bank_map.c")
    with open(map_c_path, "w", encoding="utf-8") as f:
        f.write("#if defined(PORTABLE) && defined(AUDIO_BACKEND_HQ)\n\n")
        f.write('#include "global.h"\n')
        f.write('#include "gba/m4a_internal.h"\n')
        f.write('#include "platform/audio/hq_bank.h"\n\n')
        declared = set()
        for wave_sym, _, _, _, _, _, _ in c_map_rows:
            if wave_sym not in declared:
                f.write(f"extern const struct WaveData {wave_sym};\n")
                declared.add(wave_sym)
        f.write("\nconst struct HqMapEntry gHqBankMap[] = {\n")
        for wave_sym, pidx, mflags, dkey, transp, gtrim, pscale in c_map_rows:
            f.write(
                f"    {{ &{wave_sym}, {pidx}u, {mflags}u, {dkey}u, {transp}, {gtrim:.4f}f, {pscale:.6f}f }},\n"
            )
        if not c_map_rows:
            f.write("    { NULL, 0u, 0u, 0u, 0, 1.0f, 1.0f },\n")
        f.write("};\n\n")
        f.write(f"const u32 gHqBankMapCount = {len(c_map_rows)}u;\n\n")
        for wsym, _, _, _ in cgb_wave_rows:
            if wsym not in declared:
                f.write(f"extern const struct WaveData {wsym};\n")
                declared.add(wsym)
        f.write(
            f"const struct HqMapEntry gHqCgbSquare = {{ NULL, {cgb_square_row[0]}u, 0u, 0u, {cgb_square_row[2]}, {cgb_square_row[1]:.4f}f, 1.0f }};\n"
            f"const struct HqMapEntry gHqCgbWaveDefault = {{ NULL, {cgb_wave_default_row[0]}u, 0u, 0u, {cgb_wave_default_row[2]}, {cgb_wave_default_row[1]:.4f}f, 1.0f }};\n"
            "const struct HqMapEntry gHqCgbWaveMap[] = {\n"
        )
        for wsym, pidx_w, gw, tr_w in cgb_wave_rows:
            f.write(f"    {{ &{wsym}, {pidx_w}u, 0u, 0u, {tr_w}, {gw:.4f}f, 1.0f }},\n")
        if not cgb_wave_rows:
            f.write("    { NULL, 0u, 0u, 0u, 0, 0.0f, 1.0f },\n")
        f.write(f"}};\nconst u32 gHqCgbWaveMapCount = {len(cgb_wave_rows)}u;\n\n")
        f.write("#endif // defined(PORTABLE) && defined(AUDIO_BACKEND_HQ)\n")

    print(
        f"[sf3tohqbank] {os.path.basename(sf_path)} (PCM16): "
        f"{len(c_map_rows)} waves -> {len(presets)} presets, {len(zones)} zones, "
        f"{len(sample_cache)} unique samples, {total_size / (1024 * 1024):.2f} MiB "
        f"({total_size} bytes)"
    )
    if skipped:
        print(f"[sf3tohqbank] warning: {len(skipped)} unmapped entries:")
        for w, reason in skipped:
            print(f"  - {w}: {reason}")


def main():
    parser = argparse.ArgumentParser(description="Compile SF2/SF3 SoundFont to PCM16 .hqbank")
    parser.add_argument("--soundfont", required=True, help="Input .sf2 or .sf3 path")
    parser.add_argument("--mapping", required=True, help="Input hq_mapping.json path")
    parser.add_argument("--out-dir", required=True, help="Output directory for generated files")
    args = parser.parse_args()
    compile_bank(args.soundfont, args.mapping, args.out_dir)


if __name__ == "__main__":
    main()
