#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Extract real Korg M1 OS/Coef/Preload tables into a Flash-ready m1_tables.bin.

Usage:
    python3 tools/pack_m1_tables.py <rom_dir> -o fw/m1_tables.bin

Then flash ONCE to the dedicated m1_tables partition at 0x900000:
    esptool --chip esp32s3 --port /dev/ttyACM0 --baud 921600 write-flash 0x900000 fw/m1_tables.bin

No copyrighted Korg ROM data is stored in this repository. All tables are
extracted locally from the user's own M1 EPROM dumps:
  - Rev 19 OS halves (2 x 64KB, e.g. rev19-ic32-880319.bin + rev19-ic23-880219.bin)
  - Coefficient ROM (64KB, IC30 / IC26 / IC20)
  - Preload: M1 ALL DATA SysEx (*.syx) OR 32KB Program Card image (*prog_card*.bin)
"""

import argparse
import os
import struct
import sys
import zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import m1_rom
import m1_fx_tables
import m1_make_blob


def find_files_recursive(root):
    out = []
    for dirpath, _, filenames in os.walk(root):
        for fn in sorted(filenames):
            out.append(os.path.join(dirpath, fn))
    return out


def load_coef_recursive(files):
    for p in files:
        bn = os.path.basename(p).lower()
        if bn in ("ic30.bin", "ic26.bin", "ic20.bin") and os.path.getsize(p) == 0x10000:
            d = open(p, "rb").read()
            sums = set()
            for ph in range(0, 4096, 97):
                r = d[ph * 8:ph * 8 + 8]
                s = (m1_rom._s8(r[0]) + m1_rom._s8(r[1])) * 1 + m1_rom._s8(r[2]) * 2 \
                    + (r[3] + r[4]) * 8 + m1_rom._s8(r[5]) * 2 \
                    + (m1_rom._s8(r[6]) + m1_rom._s8(r[7]))
                sums.add(s)
            if sums == {1226}:
                print(f"[OK] Coefficient ROM: {p}")
                return d
    raise m1_rom.RomError("Could not find 64KB M1 coefficient ROM (IC30/IC26/IC20)")


def load_os_recursive(files):
    skip = {"ic20.bin", "ic26.bin", "ic30.bin"}
    cands = [p for p in files
             if p.lower().endswith(".bin")
             and os.path.getsize(p) == 0x10000
             and os.path.basename(p).lower() not in skip]
    for a in cands:
        da = open(a, "rb").read()
        for b in cands:
            if a == b:
                continue
            db = open(b, "rb").read()
            img = bytearray(m1_rom.OS_SIZE)
            img[0::2], img[1::2] = da, db
            o = m1_rom.REV19_DS - m1_rom.OS_BASE + m1_rom.MS_TABLE
            if img[o + 4:o + 14] == b"Piano     " and img[o + 18:o + 28] == b"E.Piano 1 ":
                print(f"[OK] Rev 19 OS ROM: {a} + {b}")
                return bytes(img)
    raise m1_rom.RomError("Could not find Rev 19 M1 OS pair (2 x 64KB)")


def load_preload_recursive(files):
    # 1. Prefer genuine M1 ALL DATA SysEx (*.syx) if present
    for p in files:
        if p.lower().endswith(".syx"):
            d = open(p, "rb").read()
            if len(d) > 8 and d[0] == 0xF0 and d[1] == 0x42 and (d[2] & 0xF0) == 0x30 \
                    and d[3] == 0x19 and d[4] == 0x50:
                print(f"[OK] Preload (SysEx ALL DATA): {p}")
                return m1_rom.load_preload(p)

    # 2. Fallback to 32KB raw M1 Program Card image (e.g. plus-1_prog_card.bin)
    for p in files:
        if p.lower().endswith(".bin") and os.path.getsize(p) == 32768:
            d = open(p, "rb").read()
            prog_off = None
            combi_off = None
            for off in range(0, len(d) - 143 * 100):
                names = [d[off + i * 143:off + i * 143 + 10] for i in range(6)]
                if all(all(32 <= b < 127 for b in n) and n.strip() for n in names):
                    prog_off = off
                    break
            for off in range(0, len(d) - 124 * 100):
                names = [d[off + i * 124:off + i * 124 + 10] for i in range(6)]
                if all(all(32 <= b < 127 for b in n) and n.strip() for n in names):
                    combi_off = off
                    break
            if prog_off is not None and combi_off is not None:
                print(f"[OK] Preload (32KB Program Card): {p} (combis=0x{combi_off:04x}, progs=0x{prog_off:04x})")
                # Global (21B) + 4 Kits (840B) sit immediately before combis if present
                kits = [bytes(210) for _ in range(4)]
                global_raw = bytes(21)
                if combi_off >= 861:
                    base = combi_off - 861
                    global_raw = d[base:base + 21]
                    kits = [d[base + 21 + 210 * k:base + 21 + 210 * (k + 1)] for k in range(4)]
                combis = [d[combi_off + 124 * k:combi_off + 124 * (k + 1)] for k in range(100)]
                programs = [d[prog_off + 143 * k:prog_off + 143 * (k + 1)] for k in range(100)]
                return dict(global_raw=global_raw, kits=kits, combis=combis, programs=programs)

    raise m1_rom.RomError("No M1 ALL DATA (*.syx) or 32KB Program Card (*.bin) found")


def pack_f32s(out, vals, expected_len):
    if vals is None:
        vals = [0.0] * expected_len
    assert len(vals) == expected_len, f"Expected {expected_len} floats, got {len(vals)}"
    out.extend(struct.pack(f"<{expected_len}f", *(float(x) for x in vals)))


def pack_i16s(out, vals, expected_len):
    if vals is None:
        vals = [0] * expected_len
    assert len(vals) == expected_len, f"Expected {expected_len} i16s, got {len(vals)}"
    out.extend(struct.pack(f"<{expected_len}h", *(int(x) for x in vals)))


def pack_i32s(out, vals, expected_len):
    if vals is None:
        vals = [0] * expected_len
    assert len(vals) == expected_len, f"Expected {expected_len} i32s, got {len(vals)}"
    out.extend(struct.pack(f"<{expected_len}i", *(int(x) for x in vals)))


def pack_fx_tables(out, fx, os_img):
    # rev[6]
    for t in range(6):
        d = (fx.get("rev") or [None] * 6)[t] or {}
        pack_f32s(out, d.get("g"), 4)
        pack_f32s(out, d.get("comb_out"), 8)
        pack_i16s(out, d.get("ap_d"), 4)
        pack_i16s(out, d.get("comb_d"), 4)
        pack_i16s(out, d.get("tap_l"), 4)
        pack_i16s(out, d.get("tap_r"), 4)
        out.extend(struct.pack("<f", float(d.get("g_in") or 0.0)))
        fb = d.get("fb") or [[0.0] * 98 for _ in range(4)]
        for row in fb:
            pack_f32s(out, row, 98)
        damp = d.get("damp") or [[0.0] * 100 for _ in range(4)]
        for row in damp:
            pack_f32s(out, row, 100)
        out.extend(struct.pack("<hhhh",
                               int(d.get("base_ap") or 0),
                               int(d.get("base_erl") or 0),
                               int(d.get("base_err") or 0),
                               int(d.get("base_erc") or 0)))
        pack_f32s(out, d.get("er_scale"), 3)

    pack_f32s(out, fx.get("dly_damp_a"), 100)
    pack_f32s(out, fx.get("dly_damp_b"), 100)
    pack_f32s(out, fx.get("wt"), 0x102 + 130)
    pack_f32s(out, fx.get("wt2"), 130)
    pack_i32s(out, fx.get("lfo_inc"), 217)

    # er[3]
    for t in range(6, 9):
        src = fx.get("er")
        d = (src.get(t) if isinstance(src, dict) else (src[t - 6] if src else None)) or {}
        pack_f32s(out, d.get("g"), 4)
        pack_f32s(out, d.get("tg"), 25)

    pack_f32s(out, fx.get("er_T"), 25)
    pack_f32s(out, fx.get("er_A"), 4)
    out.extend(struct.pack("<ff",
                           float(fx.get("trem_shape_k") or 0.0),
                           float(fx.get("exc_k") or 0.0)))

    # rot
    ro = fx.get("rotary") or {}
    pack_f32s(out, [ro.get(k) or 0.0 for k in ("c20", "c24", "c28", "c2c", "c30", "c38", "c40", "c44")], 8)
    pack_i16s(out, [ro.get(k) or 0 for k in ("h_fb_tap", "h_w", "h_fix", "h_base", "d_w", "d_base")], 6)
    pack_i16s(out, ro.get("micL"), 5)
    pack_i16s(out, ro.get("micR"), 5)
    pack_f32s(out, [ro.get(k) or 0.0 for k in ("g120", "g124", "g130", "g134")], 4)
    pack_i16s(out, ro.get("accel"), 2)
    pack_i16s(out, ro.get("slow"), 21)
    pack_i16s(out, ro.get("fast"), 21)
    pack_f32s(out, ro.get("depth_k"), 4)

    # sym
    sy = fx.get("sym") or {}
    pack_f32s(out, sy.get("mix2"), 3)
    pack_i16s(out, sy.get("baseL"), 3)
    pack_i16s(out, sy.get("baseR"), 3)
    pack_i16s(out, sy.get("inc"), 2)
    pack_i16s(out, sy.get("off"), 3)

    # crev[2]
    for t in (25, 26):
        src = fx.get("crev")
        d = (src.get(t) if isinstance(src, dict) else (src[t - 25] if src else None)) or {}
        pack_f32s(out, d.get("g"), 3)
        pack_f32s(out, d.get("ger"), 2)
        pack_f32s(out, d.get("cout"), 4)
        pack_i16s(out, d.get("ap_d"), 3)
        pack_i16s(out, d.get("comb_d"), 4)
        pack_i16s(out, d.get("comb_tap"), 4)
        pack_f32s(out, d.get("eq"), 6)
        out.extend(struct.pack("<f", float(d.get("g_in") or 0.0)))
        fb = d.get("fb") or [[0.0] * 98 for _ in range(4)]
        for row in fb:
            pack_f32s(out, row, 98)
        damp = d.get("damp") or [[0.0] * 100 for _ in range(4)]
        for row in damp:
            pack_f32s(out, row, 100)
        out.extend(struct.pack("<hhh",
                               int(d.get("base_ap") or 0),
                               int(d.get("base_b", 353)),
                               int(d.get("base_c") or 0)))

    # cer
    ce = fx.get("cer") or {}
    pack_f32s(out, ce.get("g"), 4)
    pack_f32s(out, ce.get("tg"), 25)
    pack_f32s(out, ce.get("T"), 25)
    pack_f32s(out, ce.get("A"), 4)
    out.extend(struct.pack("<f", float(ce.get("g_in") or 0.0)))

    # eq_k[5], eq_gain[13]
    eqk = m1_make_blob.s16s(os_img, *m1_make_blob.REV19["eq_k"])
    eqg = m1_make_blob.s16s(os_img, *m1_make_blob.REV19["eq_gain"])
    pack_i16s(out, eqk, 5)
    pack_i16s(out, eqg, 13)


def main():
    ap = argparse.ArgumentParser(description="Pack Korg M1 OS/Coef/Preload tables into m1_tables.bin")
    ap.add_argument("rom_dir", help="Directory containing M1 OS, IC20/IC30, and preload files")
    ap.add_argument("-o", "--output", default="fw/m1_tables.bin", help="Output binary path")
    args = ap.parse_args()

    files = find_files_recursive(args.rom_dir)
    rom = object.__new__(m1_rom.M1RomSet)
    rom.romdir = args.rom_dir
    rom.coef = load_coef_recursive(files)
    rom.os = load_os_recursive(files)
    pre = load_preload_recursive(files)

    img = rom.os
    # Sanity checks (exact Rev 19 verification)
    eqk = m1_make_blob.s16s(img, *m1_make_blob.REV19["eq_k"])
    assert eqk[:3] == [-7790, -7407, -6690], f"eq_k mismatch: {eqk[:3]}"
    pan101 = m1_make_blob.u16s(img, *m1_make_blob.REV19["pan101"])
    assert pan101[0] == 0 and pan101[100] == 511 and pan101[50] == 360, "pan101 mismatch"
    assert m1_make_blob.u16s(img, *m1_make_blob.REV19["vel_curve"])[252] == 15629
    assert m1_make_blob.u16s(img, *m1_make_blob.REV19["pitch_s"])[128] == 4096
    assert m1_make_blob.u16s(img, *m1_make_blob.REV19["mg_int_p"])[99] == 8191

    mss = rom.multisounds()
    drums = rom.drum_sounds()
    fx = m1_fx_tables.fx_tables(img)
    m1_make_blob.fill_assumed(fx, rom)

    k1, k2 = rom.vdf_k()
    t1, t2 = rom.vdf_t0()
    kern = rom.kernel_bytes()
    assert len(kern) == 4096 * 8

    payload = bytearray()
    payload.extend(kern)
    payload.extend(struct.pack("<4096H", *k1))
    payload.extend(struct.pack("<4096H", *k2))
    payload.extend(struct.pack("<4096h", *t1))
    payload.extend(struct.pack("<4096h", *t2))

    for key in ("eg_rise", "eg_fall", "vel_curve",
                "mg_freq", "mg_delay", "mg_int_p", "mg_int_f",
                "pitch_s", "pitch_f", "pan_reg", "pan101", "delay_start"):
        vals = m1_make_blob.u16s(img, *m1_make_blob.REV19[key])
        payload.extend(struct.pack(f"<{len(vals)}H", *vals))

    scale = struct.unpack_from("<12b", img, m1_make_blob.REV19["scale"][0])
    payload.extend(struct.pack("<12b", *scale))

    pack_fx_tables(payload, fx, img)

    # Multisounds (100) + Splits (<= 512)
    flat_splits = []
    for m in mss:
        first = len(flat_splits)
        count = len(m["splits"])
        dwgs = 1 if m["dwgs"] else 0
        name_b = m["name"].encode("latin1")[:10].ljust(10, b" ") + b"\x00"
        payload.extend(struct.pack("<HBB11s", first, count, dwgs, name_b))
        flat_splits.extend(m["splits"])

    assert len(flat_splits) <= 512, f"Too many splits: {len(flat_splits)}"
    payload.extend(struct.pack("<H", len(flat_splits)))
    for s in flat_splits:
        flags = (1 if s["loop_on"] else 0) | (2 if s["nt"] else 0)
        payload.extend(struct.pack("<IIIhBBBBbbbb",
                                   s["start"], s["loop"], s["end"], s["tune128"],
                                   s["top"], s["pan"], s["root"], flags,
                                   s["tune"], s["level"], s["cutoff"], s["decay"]))

    # Drums (dummy 0 + 44 real)
    assert len(drums) == 44
    payload.extend(struct.pack("<H", len(drums)))
    payload.extend(struct.pack("<IIIhB", 0, 0, 0, 0, 0))
    for d in drums:
        payload.extend(struct.pack("<IIIhB",
                                   d["start"], d["loop"], d["end"], d["tune128"],
                                   1 if d["loop_on"] else 0))

    # Programs (100 x 143), Combis (100 x 124), Kits (4 x 210), Global (21)
    for p in pre["programs"]:
        assert len(p) == 143
        payload.extend(p)
    for c in pre["combis"]:
        assert len(c) == 124
        payload.extend(c)
    for k in pre["kits"]:
        assert len(k) == 210
        payload.extend(k)
    assert len(pre["global_raw"]) == 21
    payload.extend(pre["global_raw"])

    crc = zlib.crc32(payload) & 0xFFFFFFFF
    header = struct.pack("<4sIII", b"M1TB", 1, len(payload), crc)

    os.makedirs(os.path.dirname(os.path.abspath(args.output)), exist_ok=True)
    with open(args.output, "wb") as f:
        f.write(header)
        f.write(payload)

    print(f"[DONE] Wrote {args.output}: {len(header) + len(payload)} bytes "
          f"(payload={len(payload)}, splits={len(flat_splits)}, drums={len(drums)}, crc=0x{crc:08X})")
    print("First 10 Programs:")
    for i in range(10):
        nm = pre["programs"][i][:10].decode("latin1")
        print(f"  {i:02d}: {nm}")


if __name__ == "__main__":
    main()
