#!/usr/bin/env python3
"""
sf3tohqbank.py - Build-time SoundFont (.sf2 / .sf3) compiler for pokeemerald-expansion-sdl2pc.

Parses RIFF SF2/SF3, tree-shakes to only presets referenced in hq_mapping.json,
decodes SF3 Ogg Vorbis streams via ffmpeg if present, encodes samples to PCM16 or
IMA-ADPCM 4-bit (with exact loop predictor state), and emits:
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
HQ_BANK_VERSION = 2

HQ_ZONE_FLAG_LOOP = 1 << 0
HQ_ZONE_FLAG_ADPCM = 1 << 1
HQ_ZONE_FLAG_FILTER = 1 << 2
HQ_ZONE_FLAG_FILTER_VEL_NEG = 1 << 3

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

# Standard IMA-ADPCM tables (must match src/platform/audio/hq_bank.c bit-for-bit)
IMA_INDEX_TABLE = [
    -1, -1, -1, -1, 2, 4, 6, 8,
    -1, -1, -1, -1, 2, 4, 6, 8,
]

IMA_STEP_TABLE = [
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17,
    19, 21, 23, 25, 28, 31, 34, 37, 41, 45,
    50, 55, 60, 66, 73, 80, 88, 97, 107, 118,
    130, 143, 157, 173, 190, 209, 230, 253, 279, 307,
    337, 371, 408, 449, 494, 544, 598, 658, 724, 796,
    876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066,
    2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358,
    5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899,
    15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767,
]


def encode_ima_adpcm(pcm_samples, loop_start=0):
    """Encode signed 16-bit PCM list to IMA-ADPCM 4-bit bytes.
    Returns (encoded_bytes, loop_pred, loop_step_idx)."""
    pred = 0
    step_idx = 0
    loop_pred = 0
    loop_step_idx = 0
    out = bytearray((len(pcm_samples) + 1) // 2)
    step_table = IMA_STEP_TABLE
    idx_table = IMA_INDEX_TABLE

    for i, sample in enumerate(pcm_samples):
        if i == loop_start:
            loop_pred = pred
            loop_step_idx = step_idx

        step = step_table[step_idx]
        diff = sample - pred
        nibble = 0
        if diff < 0:
            nibble = 8
            diff = -diff

        vpdiff = step >> 3
        if diff >= step:
            nibble |= 4
            diff -= step
            vpdiff += step
        step >>= 1
        if diff >= step:
            nibble |= 2
            diff -= step
            vpdiff += step
        step >>= 1
        if diff >= step:
            nibble |= 1
            vpdiff += step

        if nibble & 8:
            pred -= vpdiff
        else:
            pred += vpdiff

        if pred > 32767:
            pred = 32767
        elif pred < -32768:
            pred = -32768

        step_idx += idx_table[nibble]
        if step_idx < 0:
            step_idx = 0
        elif step_idx > 88:
            step_idx = 88

        byte_idx = i >> 1
        if (i & 1) == 0:
            out[byte_idx] = nibble & 0x0F
        else:
            out[byte_idx] |= (nibble & 0x0F) << 4

    return bytes(out), loop_pred, loop_step_idx


def ima_adpcm_snr_db(pcm_samples, encoded_bytes):
    """Compute SNR (dB) of IMA-ADPCM encoded bytes against original PCM16 samples."""
    pred = 0
    step_idx = 0
    sig_pow = 0.0
    err_pow = 0.0
    step_table = IMA_STEP_TABLE
    idx_table = IMA_INDEX_TABLE
    for i, ref in enumerate(pcm_samples):
        b = encoded_bytes[i >> 1]
        nib = (b >> 4) if (i & 1) else (b & 0x0F)
        step = step_table[step_idx]
        diff = step >> 3
        if nib & 4:
            diff += step
        if nib & 2:
            diff += step >> 1
        if nib & 1:
            diff += step >> 2
        if nib & 8:
            pred -= diff
        else:
            pred += diff
        if pred > 32767:
            pred = 32767
        elif pred < -32768:
            pred = -32768
        step_idx += idx_table[nib]
        if step_idx < 0:
            step_idx = 0
        elif step_idx > 88:
            step_idx = 88
        sig_pow += float(ref) * float(ref)
        e = float(pred - ref)
        err_pow += e * e
    if sig_pow <= 0.0 or err_pow <= 0.0:
        return 99.0
    return 10.0 * math.log10(sig_pow / err_pow)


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
            # When playing a single primary layer from a multi-layer SF2 preset (e.g. Tine EP or
            # French Horns whose warm body layer sits at 250 Hz beneath a brighter layer), keep a
            # musical solo-layer brightness floor on non-bass melodic presets.
            if target_bank != 128 and target_preset not in (32, 33, 34, 35, 36, 37, 38, 39, 116):
                open_fc = fc_cents + max(0, mod_fc) + (vel_fc_cents if not vel_fc_neg else 0)
                if open_fc < 8800:  # ~1320 Hz
                    fc_cents = min(13500, fc_cents + (8800 - open_fc))
            elif target_bank != 128:
                open_fc = fc_cents + max(0, mod_fc) + (vel_fc_cents if not vel_fc_neg else 0)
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
                "filterVelCents": max(-12000, min(12000, vel_fc_cents)),
                "filterVelNeg": vel_fc_neg,
                "filterQ_cB": q_cb,
                "modEnvSustain": mod_sus,
                "modEnvDecayCoeff": mod_dec_coeff,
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
                if looped:
                    rel_loop_start -= zc
                    rel_loop_end -= zc

    return pcm, rel_loop_start, rel_loop_end, sample_rate


def compute_normalized_zone_gain(pcm, target_rms=0.25):
    """Compute linear zone gain so active audio body sits near target_rms without clipping.
    Replaces SF2 multi-layer initialAttenuation which otherwise drops solo layers by -15..-28 dB."""
    if not pcm:
        return 1.0
    peak = max(abs(x) for x in pcm)
    if peak < 16:
        return 1.0
    # Measure RMS over samples above 5% of peak (ignores trailing decay silence on long drums/pianos)
    thresh = max(16, int(peak * 0.05))
    sq_sum = 0.0
    cnt = 0
    for x in pcm:
        ax = abs(x)
        if ax >= thresh:
            sq_sum += float(x) * float(x)
            cnt += 1
    if cnt == 0:
        return 1.0
    rms = math.sqrt(sq_sum / cnt) / 32768.0
    peak_norm = peak / 32768.0
    gain = target_rms / max(rms, 1e-4)
    # Clamp gain so peaks stay safely below 0.92 and never over-amplify quiet noise
    max_safe = 0.92 / max(peak_norm, 1e-4)
    gain = min(gain, max_safe, 2.8)
    gain = max(gain, 0.35)
    return gain


def compile_bank(sf_path, mapping_path, out_dir, fmt):
    os.makedirs(out_dir, exist_ok=True)
    sf = parse_soundfont(sf_path)

    with open(mapping_path, "r", encoding="utf-8") as f:
        mapping = json.load(f)

    entries = mapping.get("instruments", [])
    use_adpcm = (fmt.upper() == "ADPCM")

    # Deduplicate presets by (bank, preset, filterDrumKey)
    # For drums, we only include zones matching drumKey (massive tree-shaking!).
    preset_key_to_idx = {}
    presets = []       # list of (zoneStart, zoneCount)
    zones = []         # list of packed zone dicts
    sample_cache = {}  # (sampleId, startOff, endOff, loopStart, loopEnd, looped) -> (offset, bytes, len, lStart, lEnd, lPred, lStep, rate)
    sample_blob = bytearray()
    c_map_rows = []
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
        pitch_scale = math.pow(2.0, float(transpose) / 12.0)

        pkey = (bank, preset, drum_key if is_drum else -1, 1 if prefer_loop else 0)
        if pkey not in preset_key_to_idx:
            resolved = extract_preset_zones(sf, bank, preset)
            if not resolved:
                skipped.append((wave_sym, f"{bank}:{preset} not found"))
                continue

            if is_drum:
                resolved = [z for z in resolved if z["keyLo"] <= drum_key <= z["keyHi"]]
                if not resolved:
                    skipped.append((wave_sym, f"{bank}:{preset} key {drum_key} not found"))
                    continue
                # Pick loudest primary zone for this drum key and NEVER loop drums in M4A
                best_drum = dict(resolved[0])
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

            zone_start = len(zones)
            for z in resolved:
                cache_key = (
                    z["sampleId"], z["startOff"], z["endOff"],
                    z["loopStartOff"], z["loopEndOff"], z["looped"],
                )
                if cache_key not in sample_cache:
                    pcm, l_start, l_end, srate = load_zone_pcm(sf, z)
                    if len(pcm) == 0:
                        continue
                    norm_gain = compute_normalized_zone_gain(pcm, target_rms=0.25)
                    # 4-byte align each sample blob
                    while len(sample_blob) & 3:
                        sample_blob.append(0)
                    s_off = len(sample_blob)
                    # Keep short waveforms (<= 512 frames) or zones with IMA-ADPCM SNR < 26 dB
                    # (e.g. all 7 Hoenn Trumpet zones, cymbals, distortion guitar) in lossless PCM16
                    # to avoid ADPCM slope-overload fuzz while keeping 4:1 compression on warm/long samples.
                    zone_adpcm = use_adpcm and (len(pcm) > 512)
                    if zone_adpcm:
                        enc, l_pred, l_step = encode_ima_adpcm(pcm, l_start if l_end > l_start else 0)
                        if ima_adpcm_snr_db(pcm, enc) < 26.0:
                            zone_adpcm = False
                    if zone_adpcm:
                        sample_blob.extend(enc)
                        s_bytes = len(enc)
                    else:
                        enc = struct.pack(f"<{len(pcm)}h", *pcm)
                        sample_blob.extend(enc)
                        s_bytes = len(enc)
                        l_pred = 0
                        l_step = 0
                    sample_cache[cache_key] = (s_off, s_bytes, len(pcm), l_start, l_end, l_pred, l_step, srate, zone_adpcm, norm_gain)

                s_off, s_bytes, length_frames, l_start, l_end, l_pred, l_step, srate, zone_adpcm, norm_gain = sample_cache[cache_key]
                flags = 0
                if l_end > l_start:
                    flags |= HQ_ZONE_FLAG_LOOP
                if zone_adpcm:
                    flags |= HQ_ZONE_FLAG_ADPCM
                if z["filterFcCents"] < 13200 or z["filterQ_cB"] > 0 or z["filterVelCents"] != 0:
                    flags |= HQ_ZONE_FLAG_FILTER
                if z["filterVelNeg"]:
                    flags |= HQ_ZONE_FLAG_FILTER_VEL_NEG

                # For melodic presets: step at C4 (MIDI 60).
                # For drum presets: step at drumKey (so ratioFromC4=1 plays exact drumKey pitch).
                ref_key = drum_key if is_drum else 60
                pitch_at_ref = float(srate) * math.pow(2.0, (ref_key - z["rootKey"] + z["totalTuneCents"] / 100.0) / 12.0)

                zones.append({
                    "keyLo": z["keyLo"],
                    "keyHi": z["keyHi"],
                    "velLo": z["velLo"],
                    "velHi": z["velHi"],
                    "flags": flags,
                    "loopPred": l_pred,
                    "loopStepIdx": l_step,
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

            preset_key_to_idx[pkey] = len(presets)
            presets.append((zone_start, zone_count))

        pidx = preset_key_to_idx[pkey]
        map_flags = HQ_MAP_FLAG_DRUM if is_drum else 0
        c_map_rows.append((wave_sym, pidx, map_flags, drum_key, transpose, gain_trim, pitch_scale))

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
            "<BBBBHhBBHIIIIIffhhhHHHf",
            z["keyLo"], z["keyHi"], z["velLo"], z["velHi"],
            z["flags"], z["loopPred"], z["loopStepIdx"], z["rootKey"], 0,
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
        f.write("#endif // defined(PORTABLE) && defined(AUDIO_BACKEND_HQ)\n")

    print(
        f"[sf3tohqbank] {os.path.basename(sf_path)} ({fmt.upper()}): "
        f"{len(c_map_rows)} waves -> {len(presets)} presets, {len(zones)} zones, "
        f"{len(sample_cache)} unique samples, {total_size / (1024 * 1024):.2f} MiB "
        f"({total_size} bytes)"
    )
    if skipped:
        print(f"[sf3tohqbank] warning: {len(skipped)} unmapped entries:")
        for w, reason in skipped:
            print(f"  - {w}: {reason}")


def main():
    parser = argparse.ArgumentParser(description="Compile SF2/SF3 SoundFont to .hqbank")
    parser.add_argument("--soundfont", required=True, help="Input .sf2 or .sf3 path")
    parser.add_argument("--mapping", required=True, help="Input hq_mapping.json path")
    parser.add_argument("--out-dir", required=True, help="Output directory for generated files")
    parser.add_argument("--format", choices=["ADPCM", "PCM16"], default="ADPCM", help="Sample encoding")
    args = parser.parse_args()
    compile_bank(args.soundfont, args.mapping, args.out_dir, args.format)


if __name__ == "__main__":
    main()
