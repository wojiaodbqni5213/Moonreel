#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""engine_detect.py -- Moonreel/VGEmu round9 E-09/F-11 engine-family detection hints.

READ-ONLY GUARANTEE
  * Opens scanned files with mode "rb" only; never writes/executes/modifies anything
    under the scanned roots (no exe/DLL launched, no archive extracted).
  * Reads directory listings, capped headers/tails (small), capped exe string samples.
  * Outputs only to explicit --out / --logs paths (G:/VGEmuTmp/detect9/).

IMPORTANT
  Detection != playable. This module NEVER registers an engine with Moonreel/VGEmu.
  It only answers "which engine family does this directory look like", with confidence
  and evidence. Families known to be implemented by Moonreel are marked
  implemented_in_vgemu=true purely as metadata; unimplemented families are hints only.

Rule facts sources (facts only, no code copied):
  * Project Shinkirou/ShinkiEMU (Apache-2.0): build/engine-families.toml (84 family IDs),
    docs/*/core-abi.md and rc probe detection facts (header magics, directory layouts).
  * GARbro ArcFormats (MIT, (c) morkt): header signatures used as format facts.
  * Moonreel/VGEmu round7/round8 evidence: compat7/fingerprints.md + compat7/compat_scan.json.
  * Public format knowledge for extra families not in ShinkiEMU's 84 (Diesel, NitroSharp,
    Escu:de/ACPX, SystemC, AliceSoft System1-3, UK2, Ruffle, TanukiSoft, Moonstone,
    Silky's PLUS, Haison, System35).
  * ShinkiEMU main repo is Apache-2.0; we re-implemented rules independently in Python
    from the documented facts (no Rust source copied). GPL/AGPL projects were read as
    docs/facts only.

Schema: vgemu.engine_detect/1  (stdlib only; Python >= 3.8)
Usage:
  py tools/engine_detect.py --list-families
  py tools/engine_detect.py --selftest
  py tools/engine_detect.py --scan D:/ --out G:/VGEmuTmp/detect9/scan_D.json
"""
import argparse
import collections
import datetime
import hashlib
import json
import os
import re
import shutil
import struct
import sys
import tempfile

TOOL_VERSION = "1.2.1"
# 1.1.0 (R10-20): align implemented_in_vgemu metadata with the runtime
# REGISTER_ENGINE engines (qlie/leaf/tanuki/silkyplus/system-nnn->blackcyc);
# moonstone implemented in R10-11 (probe/archive; sample detected by
# this tool at D:/那一天，去往何方). Detection rules unchanged: 98/342, 97/97.
# 1.2.0 (R11-16): no-sample families criteria hardening (98 families / 346 markers, 97/97):
#   * system3: family-level structural markers from real R10-14 Rance 4.1/4.2 samples
#     (ACG.DAT+ADISK.DAT+BCG/CCG.DAT set, system3.ini [config]+game=, ASLEEP_*.DAT signature);
#   * entisgls: ERI container structure check (ShinkiEMU public_formats.rs facts; doc-derived,
#     no real sample on disk yet);
#   * nexas: .tpf low marker now ignores Tencent UiTPF XML files (A:/I: 37 *.tpf were UTF-8 BOM
#     '<?xml', R11-16 scan); only non-XML .tpf counts as a weak NeXAS candidate.
#   All other facts from R11-16 full-disk read-only scan (see G:/VGEmuTmp/r11/R11-16/SUMMARY.md).
# 1.2.1 (R12-21): structural hardening for no-sample families, marker count unchanged (98/346, 97/97):
#   * flash: bare 3-byte FWS/CWS/ZWS magic -> 'swf_header' structure check (signature + version
#     1..64 + declared length; FWS declared==size, CWS zlib header, ZWS bounds), SWF spec facts;
#   * n2system / nitrosharp: bare NPA\x01 magic -> 'nitro_npa' / 'nitro_npa_nss' / 'nitro_npa_system'
#     structure check (NPA header counts + dir table bounds + payload placement, GARbro ArcNPA facts);
#   * nitrosharp: bare NPK2 magic -> 'nitro_npk' structure check (count @0x18 + AES-CBC index size
#     @0x1C multiple of 16 inside file, GARbro ArcNPK facts);
#   * mages: bare MPK\0 magic on script.mpk/system.mpk -> 'mpk_archive' structure check, VALIDATED
#     on real samples E:/新建文件夹 (16)/my/my/STEINS;GATE{,0} USRDIR/*.mpk (30/30 ok, R12-21 v3 scan).
#   All other new checks doc-derived (no real sample on disk yet); fixtures in G:/VGEmuTmp/r12/R12-21/.
SCHEMA = "vgemu.engine_detect/1"
DEFAULT_MAX_DEPTH = 4
MAX_DIRS_PER_TOP = 600
MAX_ENTRIES_PER_DIR = 20000
EXE_SNIFF_BYTES = 512 * 1024
SKIP_DIR_NAMES = {
    "$recycle.bin", "system volume information", "config.msi", "__macosx",
    ".git", ".svn", "node_modules", "windows", "program files", "program files (x86)",
    "programdata", "recovery", "perflogs", "msocache", "intel", "amd", "nvidia",
}
SKIP_TOP_FILES = {"pagefile.sys", "hiberfil.sys", "swapfile.sys", "dumpstack.log.tmp",
                  "dumpstack.log", "uuid.dat"}

# Weight semantics: high=3, medium=2, low=1. A family matches when score >= 2.
W_HIGH, W_MED, W_LOW = 3, 2, 1
WEIGHT = {"high": W_HIGH, "medium": W_MED, "low": W_LOW}


def _u16(b, o):
    return struct.unpack_from("<H", b, o)[0] if len(b) >= o + 2 else 0


def _u32(b, o):
    return struct.unpack_from("<I", b, o)[0] if len(b) >= o + 4 else 0


def _be32(b, o):
    return struct.unpack_from(">I", b, o)[0] if len(b) >= o + 4 else 0


def _cstr(b, o, maxlen=64):
    end = b.find(b"\0", o)
    if end < 0 or end - o > maxlen:
        return None
    return b[o:end]


# --- custom structural checks (return evidence str or None) -----------------
# Each fn(dir_path, lnames, ld = lower-name->actual, files) -> evidence|None
# Files are direct regular file entries: list of (actual_name, size).
def custom_fvp_hcb(d, lnames, ld, files, caches):
    cands = [f for f in files if os.path.splitext(f[0])[1].lower() in (".hcb", ".bch")]
    for name, size in cands[:16]:
        if size < 15 or size > 64 * 1024 * 1024:
            continue
        head = caches.head(os.path.join(d, name), 8)
        if len(head) < 8:
            continue
        desc = _u32(head, 0)
        if not (5 <= desc < size):
            continue
        blk = caches.range(os.path.join(d, name), desc, 4096)
        if len(blk) < 15:
            continue
        inner = _u32(blk, 0)
        if not (4 <= inner < desc) or blk[8] > 15:
            continue
        title = blk[10]
        if title == 0 or 11 + title + 2 > len(blk) or blk[10 + title] != 0:
            continue
        if title > 64 or any(c < 0x20 or c > 0x7E for c in blk[11:10 + title]):
            continue
        cur = 11 + title
        count = _u16(blk, cur)
        cur += 2
        if not (0 < count <= 200):
            continue
        ok = True
        for _ in range(count):
            if cur + 2 > len(blk):
                ok = False
                break
            ln = blk[cur + 1]
            cur += 2
            if ln <= 1 or cur + ln > len(blk):
                ok = False
                break
            nm = blk[cur:cur + ln]
            if nm[-1] != 0 or any(not (48 <= c <= 57 or 65 <= c <= 90 or 97 <= c <= 122 or c == 95) for c in nm[:-1]):
                ok = False
                break
            cur += ln
        if ok and cur + 2 <= len(blk):
            return "FVP hcb descriptor ok: %s (desc=%d, names=%d)" % (name, desc, count)
    return None


def custom_adv32_mes(d, lnames, ld, files, caches):
    p = os.path.join(d, "AdvData", "MES", "start.mes")
    if not os.path.isfile(p):
        for alt in ("advdata/mes/start.mes",):
            q = os.path.join(d, alt)
            if os.path.isfile(q):
                p = q
                break
        else:
            return None
    size = os.path.getsize(p)
    if not (14 <= size <= 1024 * 1024):
        return None
    head = caches.range(p, 0, 8)
    if len(head) < 8:
        return None
    count = _u32(head, 0)
    first = _u32(head, 4) & 0x7FFFFFFF
    code_at = 4 + count * 6
    if count == 0 or first != 3 or code_at + 4 > size:
        return None
    marker = caches.range(p, code_at, 3)
    if len(marker) < 3 or marker[2] != 0:
        return None
    ver = _u16(marker, 0)
    if ver not in (0x9E97, 0x9F9A, 0xA6B9, 0xAAB6, 0xABB6):
        return None
    code_size = size - code_at
    offsets = caches.range(p, 8, min(4 * count, 4096))
    if len(offsets) < 4 * count and 4 * count <= 4096:
        return None
    for i in range(0, min(len(offsets) - 3, 4 * count), 4):
        off = _u32(offsets, i) & 0x7FFFFFFF
        if not (3 <= off < code_size):
            return None
    return "adv32 MES start.mes ok: entries=%d version=0x%04x" % (count, ver)


def custom_system3_dat(d, lnames, ld, files, caches):
    """AliceSoft System 3.0 DAT set: ACG.DAT + ADISK.DAT + (BCG.DAT or CCG.DAT).
    R10-14 verified on D:/ls/兰斯全集/兰斯 4.1/4.2 (each 0.7-2.1 MB); R11-16 scan v2 re-confirmed."""
    sizes = {n.lower(): sz for n, sz in files}
    if not all(sizes.get(n, 0) >= 1024 for n in ("acg.dat", "adisk.dat")):
        return None
    gfx = [n for n in ("bcg.dat", "ccg.dat") if sizes.get(n, 0) >= 1024]
    if not gfx:
        return None
    return "System3 DAT set: ACG.DAT(%d)+ADISK.DAT(%d)+%s(%d)" % (
        sizes["acg.dat"], sizes["adisk.dat"], gfx[0].upper(), sizes[gfx[0]])


def custom_system3_ini(d, lnames, ld, files, caches):
    """system3-sdl2 port config: system3.ini with [config] and a game= key (mirrors system3_engine.cpp)."""
    name = next((n for n, _ in files if n.lower() == "system3.ini"), None)
    if name is None:
        return None
    p = os.path.join(d, name)
    try:
        if os.path.getsize(p) > 16384:
            return None
    except OSError:
        return None
    low = caches.range(p, 0, 16384).lower()
    if b"[config]" not in low:
        return None
    for line in low.split(b"\n"):
        s = line.strip()
        if s.startswith(b"game") and b"=" in s and s.split(b"=", 1)[1].strip():
            return "system3.ini [config]+game= (%s)" % name
    return None


def custom_system3_sleep(d, lnames, ld, files, caches):
    """ASLEEP_*.DAT save file: first 96 bytes carry the 'This is save data for System3' signature."""
    for name, size in files:
        low = name.lower()
        if low.startswith("asleep_") and low.endswith(".dat") and size >= 32:
            h = caches.range(os.path.join(d, name), 0, 96)
            if b"This is save data for System3" in h:
                return "ASLEEP System3 signature (%s)" % name
    return None


def custom_entis_container(d, lnames, ld, files, caches):
    """EntisGLS/Cotopha 'Enti' container (ShinkiEMU public_formats.rs facts; doc-derived,
    no real sample on disk yet): bytes[4:8]=='s\\x1a\\0\\0' (i.e. 'Entis\\x1a\\0\\0' @0),
    'Cotopha Image file' @0x10, 'image   ' @0x40, le32(0x38)+0x40 == file size,
    le32(0x38) > 0x60, region(0x50, le64(0x48)) inside the file."""
    for name, size in files:
        if os.path.splitext(name)[1].lower() not in (".csx", ".noa", ".eri") or size < 0x58:
            continue
        h = caches.range(os.path.join(d, name), 0, 0x58)
        if len(h) < 0x58 or h[:8] != b"Entis\x1a\0\0":
            continue
        if b"Cotopha Image file" not in h[0x10:0x30] or h[0x40:0x48] != b"image   ":
            continue
        seg = _u32(h, 0x38)
        if seg <= 0x60 or seg + 0x40 != size:
            continue
        reg_len = struct.unpack_from("<Q", h, 0x48)[0]
        if reg_len == 0 or 0x50 + reg_len > size:
            continue
        return "Entis/Cotopha container structure: %s (size=%d, seg=%d)" % (name, size, seg)
    return None


def custom_nexas_pac(d, lnames, ld, files, caches):
    """NeXAS PAC archive (ShinkiEMU public_formats.rs facts; doc-derived, no real sample
    on disk yet): 'PAC\\0' @0, len>=12, le32(8)<=4, count=le32(4) in 1..0xfffff, table at
    12 with record size 0x20 or 0x40 (12+count*(rec+12) <= size), bytes[12]>=0x21,
    le32(16+rec)>0, payload at le32(12+rec)>=table_end with le32(20+rec)>0 inside file."""
    for name, size in files:
        if os.path.splitext(name)[1].lower() != ".pac" or size < 12:
            continue
        h = caches.range(os.path.join(d, name), 0, 0x60)
        if len(h) < 0x13 or h[:4] != b"PAC\0":
            continue
        count = _u32(h, 4)
        if not (1 <= count <= 0xFFFFF) or _u32(h, 8) > 4 or h[12] < 0x21:
            continue
        for rec in (0x20, 0x40):
            if 24 + rec > len(h):
                continue
            end = 12 + count * (rec + 12)
            if end > size:
                continue
            marker = _u32(h, 16 + rec)
            off = _u32(h, 12 + rec)
            plen = _u32(h, 20 + rec)
            if marker > 0 and off >= end and plen > 0 and off + plen <= size:
                return "NeXAS PAC structure: %s (count=%d, rec=0x%x, payload=%d+%d)" % (
                    name, count, rec, off, plen)
    return None


def custom_nexas_tpf(d, lnames, ld, files, caches):
    """NeXAS TPF candidate: .tpf that is NOT the Tencent UiTPF XML layout.
    R11-16 scan: all 37 *.tpf on A:/I: are Tencent UiTPF (UTF-8 BOM + '<?xml'); NeXAS
    archives are binary, so XML .tpf must not count as NeXAS evidence."""
    for name, size in files:
        if os.path.splitext(name)[1].lower() != ".tpf" or size < 8:
            continue
        h = caches.head(os.path.join(d, name), 16)
        if not h:
            continue
        if h[:1] == b"<" or (h[:3] == b"\xef\xbb\xbf" and h[3:4] == b"<"):
            continue
        return "non-XML .tpf: %s (head=%s)" % (name, h[:8].hex())
    return None


def custom_swf_header(d, lnames, ld, files, caches):
    """SWF header structure (public SWF File Format Spec v19 facts, R12-21; replaces the bare
    3-byte magic). Signature FWS/CWS/ZWS @0, version bytes[3] in 1..64, le32(4) = uncompressed
    file length. FWS: declared == real size (>=8). CWS (zlib): declared >= 8, size >= 10 and
    bytes[8:10] is a valid zlib header (CM=8, CINFO<=7, (CMF<<8|FLG)%31==0). ZWS (LZMA):
    declared >= 8, size >= 13."""
    for name, size in files:
        if os.path.splitext(name)[1].lower() != ".swf" or size < 8:
            continue
        h = caches.range(os.path.join(d, name), 0, 10)
        if len(h) < 8:
            continue
        sig = h[:3]
        if sig not in (b"FWS", b"CWS", b"ZWS"):
            continue
        ver = h[3]
        if not (1 <= ver <= 64):
            continue
        declared = _u32(h, 4)
        if sig == b"FWS":
            if declared != size or size > 0x40000000:
                continue
        elif sig == b"CWS":
            if len(h) < 10 or declared < 8 or size < 10 or declared > 0x40000000:
                continue
            cmf, flg = h[8], h[9]
            if (cmf & 0x0F) != 8 or (cmf >> 4) > 7 or ((cmf << 8) | flg) % 31 != 0:
                continue
        else:  # ZWS
            if declared < 8 or size < 13 or declared > 0x40000000:
                continue
        return "SWF header ok: %s (%s v%d, declared=%d, size=%d)" % (
            name, sig.decode("ascii"), ver, declared, size)
    return None


def _nitro_npa_ok(d, name, size, caches):
    """NPA archive structure (GARbro ArcNPA.cs facts, MIT, R12-21; doc-derived, no real sample
    on disk yet). Header 41 bytes: 'NPA\\x01' @0, compressed bytes[15] and encrypted bytes[16]
    in {0,1}, le32(17) total_count, le32(21) folder_count, le32(25) file_count with
    1 <= total <= 0x100000, total >= folder + file, file_count >= 1; le32(37) dir_size with
    total*21 <= dir_size and 41 + dir_size <= size. Dir table @41, stride 4+name_size+17
    (le32 name_size, name, u8 type, le32 id, le32 offset, le32 size, le32 unpacked_size);
    non-directory entries (type != 1) must satisfy dir_size + offset + 41 + size <= file size."""
    if size < 41 + 21 + 4 or size > 8 * 1024 * 1024 * 1024:
        return None
    p = os.path.join(d, name)
    h = caches.range(p, 0, 41)
    if len(h) < 41 or h[:4] != b"NPA\x01":
        return None
    if h[15] > 1 or h[16] > 1:
        return None
    total = _u32(h, 17)
    folders = _u32(h, 21)
    nfiles = _u32(h, 25)
    if not (1 <= total <= 0x100000) or folders > total or nfiles > total:
        return None
    if total < folders + nfiles or nfiles == 0:
        return None
    dir_size = _u32(h, 37)
    if dir_size < total * 21 or 41 + dir_size > size:
        return None
    cap = min(dir_size, 1 << 20)
    tbl = caches.range(p, 41, cap)
    full = dir_size <= cap
    cur = 0
    walked = 0
    for _ in range(total):
        if cur + 4 > len(tbl):
            if full:
                return None
            break
        nlen = _u32(tbl, cur)
        if nlen > 0x10000 or cur + 4 + nlen + 17 > len(tbl):
            if full:
                return None
            break
        etype = tbl[cur + 4 + nlen]
        info = cur + 5 + nlen
        off = _u32(tbl, info + 4)
        esz = _u32(tbl, info + 8)
        if etype != 1 and dir_size + off + 41 + esz > size:
            return None
        cur = info + 16
        walked += 1
    return "NPA structure ok: %s (total=%d files=%d folders=%d dir=%d walked=%d)" % (
        name, total, nfiles, folders, dir_size, walked)


def custom_nitro_npa(d, lnames, ld, files, caches):
    """Any *.npa with a valid NPA archive structure (see _nitro_npa_ok)."""
    for name, size in files:
        if os.path.splitext(name)[1].lower() != ".npa":
            continue
        ev = _nitro_npa_ok(d, name, size, caches)
        if ev:
            return ev
    return None


def custom_nitro_npa_nss(d, lnames, ld, files, caches):
    """nss.npa with a valid NPA archive structure (N2System script archive)."""
    for name, size in files:
        if name.lower() != "nss.npa":
            continue
        return _nitro_npa_ok(d, name, size, caches)
    return None


def custom_nitro_npa_system(d, lnames, ld, files, caches):
    """system.npa with a valid NPA archive structure (N2System system archive)."""
    for name, size in files:
        if name.lower() != "system.npa":
            continue
        return _nitro_npa_ok(d, name, size, caches)
    return None


def custom_nitro_npk(d, lnames, ld, files, caches):
    """NPK2 archive structure (GARbro ArcNPK.cs facts, MIT, R12-21; doc-derived, no real sample
    on disk yet): 'NPK2' @0, AES-CBC IV @8..0x17, le32(0x18) entry count in 1..0x20000,
    le32(0x1C) AES-CBC encrypted index size (multiple of 16, 0x20 + index_size <= file size)."""
    for name, size in files:
        if os.path.splitext(name)[1].lower() != ".npk" or size < 0x30:
            continue
        h = caches.range(os.path.join(d, name), 0, 0x20)
        if len(h) < 0x20 or h[:4] != b"NPK2":
            continue
        count = _u32(h, 0x18)
        idx = _u32(h, 0x1C)
        if not (1 <= count <= 0x20000):
            continue
        if idx < 16 or idx % 16 != 0 or 0x20 + idx > size:
            continue
        return "NPK2 structure ok: %s (count=%d, index_size=%d)" % (name, count, idx)
    return None


def custom_mpk_archive(d, lnames, ld, files, caches):
    """MPK archive structure (GARbro ArcMPK.cs facts, MIT). R12-21: validated on REAL samples
    E:/新建文件夹 (16)/my/my/STEINS;GATE{,0} USRDIR/*.mpk (30/30 files pass; probe log
    G:/VGEmuTmp/r12/R12-21/logs/probe_mages_mpk_r12.log). 'MPK\\0' @0; le32(8) count in
    1..0x100000; table @0x48 stride 0x100, index_end = 0x48 + count*0x100 <= file size; entry:
    i64 offset @+0, u32 size @+8, u32 unpacked_size @+0x10, NUL-padded name @+0x18 (0xE0 bytes).
    Payload must lie in [index_end, size]; names non-empty, no control chars; an all-zero record
    is a placeholder (STEINS;GATE shader.mpk #118). Validates the first min(count, 256) entries
    (prefix walk; table extent is checked arithmetically)."""
    for name, size in files:
        if os.path.splitext(name)[1].lower() != ".mpk" or size < 0x48 + 0x100:
            continue
        p = os.path.join(d, name)
        h = caches.range(p, 0, 0x48)
        if len(h) < 0x48 or h[:4] != b"MPK\0":
            continue
        count = _u32(h, 8)
        if not (1 <= count <= 0x100000):
            continue
        index_end = 0x48 + count * 0x100
        if index_end > size:
            continue
        walk = min(count, 256)
        tbl = caches.range(p, 0x48, walk * 0x100)
        if len(tbl) < walk * 0x100:
            continue
        good = 0
        placeholders = 0
        first_name = ""
        ok = True
        for i in range(walk):
            raw = tbl[i * 0x100:(i + 1) * 0x100]
            off = struct.unpack_from("<q", raw, 0)[0]
            esz = _u32(raw, 8)
            usz = _u32(raw, 0x10)
            nm_raw = raw[0x18:0x18 + 0xE0]
            if off == 0 and esz == 0 and usz == 0 and not any(nm_raw):
                placeholders += 1
                continue
            nul = nm_raw.find(b"\0")
            if nul <= 0 or any(c < 0x20 or c == 0x7F for c in nm_raw[:nul]):
                ok = False
                break
            if off < index_end or esz <= 0 or off + esz > size:
                ok = False
                break
            if not first_name:
                first_name = nm_raw[:nul].decode("cp932", "replace")[:32]
            good += 1
        if ok and good >= 1:
            return "MPK archive ok: %s (count=%d, walked=%d, placeholders=%d, first=%s)" % (
                name, count, walk, placeholders, first_name)
    return None


CUSTOM_CHECKS = {
    "fvp_hcb": custom_fvp_hcb,
    "adv32_mes": custom_adv32_mes,
    "system3_dat": custom_system3_dat,
    "system3_ini": custom_system3_ini,
    "system3_sleep": custom_system3_sleep,
    "entis_container": custom_entis_container,
    "nexas_pac": custom_nexas_pac,
    "nexas_tpf": custom_nexas_tpf,
    "swf_header": custom_swf_header,
    "nitro_npa": custom_nitro_npa,
    "nitro_npa_nss": custom_nitro_npa_nss,
    "nitro_npa_system": custom_nitro_npa_system,
    "nitro_npk": custom_nitro_npk,
    "mpk_archive": custom_mpk_archive,
}
# --- capped read-only file cache --------------------------------------------
class ReadCaches:
    def __init__(self, max_file_bytes=4 * 1024 * 1024):
        self.heads = {}
        self.tails = {}
        self.ranges = {}
        self.exe = {}
        self.bytes_read = 0
        self.exe_bytes_read = 0
        self.max_file_bytes = max_file_bytes
        self.exe_hits = 0

    def _read(self, path, offset, n):
        try:
            with open(path, "rb") as f:
                f.seek(offset)
                return f.read(n)
        except OSError:
            return b""

    def head(self, path, n=4096):
        if path not in self.heads:
            b = self._read(path, 0, n)
            self.heads[path] = b
            self.bytes_read += len(b)
        return self.heads[path]

    def tail(self, path, n=4096):
        if path not in self.tails:
            try:
                size = os.path.getsize(path)
            except OSError:
                size = 0
            off = max(0, size - n)
            b = self._read(path, off, n)
            self.tails[path] = (off, b)
            self.bytes_read += len(b)
        return self.tails[path]

    def range(self, path, offset, n):
        key = (path, offset, n)
        if key not in self.ranges:
            b = self._read(path, offset, n)
            self.ranges[key] = b
            self.bytes_read += len(b)
        return self.ranges[key]

    def exe_sample(self, path):
        if path not in self.exe:
            size = os.path.getsize(path)
            n = min(size, EXE_SNIFF_BYTES)
            b = self._read(path, 0, n)
            self.exe[path] = b
            self.exe_bytes_read += len(b)
        return self.exe[path]

    def exe_contains(self, dirs_files, patterns, only_exe=True):
        """dirs_files: list of (actual_name, size) direct files."""
        hits = []
        pats = patterns if isinstance(patterns, (list, tuple)) else [patterns]
        for name, size in dirs_files:
            low = name.lower()
            if only_exe and not low.endswith(".exe"):
                continue
            if low in ("unitycrashhandler32.exe", "unitycrashhandler64.exe", "unins000.exe",
                       "uninstall.exe", "uninst.exe", "setup.exe", "dxsetup.exe",
                       "vc_redist.x86.exe", "vc_redist.x64.exe", "vcredist_x86.exe", "vcredist_x64.exe"):
                continue
            if low.startswith(("vc_redist", "vcredist", "dxwebsetup", "oalinst")):
                continue
            if size < 8 or size > 512 * 1024 * 1024:
                continue
            p = self._cur_dir + os.sep + name if self._cur_dir else name
            b = self.exe_sample(p)
            for pat in pats:
                if pat in b:
                    hits.append((name, pat))
                    break
            if len(hits) >= 4:
                break
        return hits

    _cur_dir = ""


class DirListing:
    __slots__ = ("path", "files", "dirs", "lnames", "ldirs", "ld", "exts", "file_sizes")

    def __init__(self, path):
        self.path = path
        self.files = []      # (actual_name, size)
        self.dirs = []       # actual names
        self.lnames = set()  # lower file names
        self.ldirs = set()   # lower dir names
        self.ld = {}         # lower name -> actual name (files+dirs)
        self.exts = collections.Counter()
        self.file_sizes = {}
        try:
            with os.scandir(path) as it:
                for i, e in enumerate(it):
                    if i >= MAX_ENTRIES_PER_DIR:
                        break
                    try:
                        if e.is_dir(follow_symlinks=False):
                            self.dirs.append(e.name)
                            self.ldirs.add(e.name.lower())
                            self.ld[e.name.lower()] = e.name
                        elif e.is_file(follow_symlinks=False):
                            try:
                                sz = e.stat(follow_symlinks=False).st_size
                            except OSError:
                                sz = 0
                            self.files.append((e.name, sz))
                            self.lnames.add(e.name.lower())
                            self.ld[e.name.lower()] = e.name
                            ext = os.path.splitext(e.name)[1].lower()
                            if ext:
                                self.exts[ext] += 1
                            self.file_sizes[e.name.lower()] = sz
                    except OSError:
                        continue
        except OSError:
            pass
        self.files.sort()
        self.dirs.sort()

    def has_file(self, name):
        n = name.lower()
        if "/" in n or "\\" in n:
            rel = n.replace("\\", "/")
            p = os.path.join(self.path, *rel.split("/"))
            return os.path.isfile(p)
        return n in self.lnames

    def has_dir(self, name):
        return name.lower() in self.ldirs

    def has_any(self, name):
        n = name.lower()
        if "/" in n or "\\" in n:
            rel = n.replace("\\", "/")
            return os.path.exists(os.path.join(self.path, *rel.split("/")))
        return n in self.ld or n in self.ldirs

    def match_files(self, flt, limit=32):
        names = [x.lower() for x in (flt.get("names") or [])]
        exts = [x.lower() for x in (flt.get("exts") or [])]
        out = []
        if names:
            for n in names:
                if n in self.lnames:
                    out.append(self.ld.get(n, n))
        for n, sz in self.files:
            low = n.lower()
            if exts and os.path.splitext(low)[1] in exts and n not in out:
                out.append(n)
            if len(out) >= limit:
                break
        return out[:limit]
# --- marker builders ---------------------------------------------------------
def m_file(name, w="medium", why=""):
    return {"type": "file", "name": name, "w": w, "why": why or ("file " + name)}


def m_path(rel, w="medium", why=""):
    return {"type": "path", "rel": rel, "w": w, "why": why or ("path " + rel)}


def m_dir(name, w="medium", why=""):
    return {"type": "dir", "name": name, "w": w, "why": why or ("dir " + name)}


def m_pair(files, w="medium", why="", absent=None):
    return {"type": "pair", "files": list(files), "w": w, "why": why or ("files " + ", ".join(files)),
            "absent": list(absent or [])}


def m_ext(exts, w="low", min_count=1, why=""):
    return {"type": "ext", "exts": list(exts), "w": w, "min": min_count,
            "why": why or ("extension " + "/".join(exts))}


def m_magic(exts=None, names=None, offset=0, magic=b"", w="high", why=""):
    return {"type": "magic", "filter": {"exts": list(exts or []), "names": list(names or [])},
            "offset": offset, "bytes": magic, "w": w,
            "why": why or ("magic @0x%x %r" % (offset, magic[:16]))}


def m_tail(exts=None, names=None, from_end=-28, magic=b"", w="high", why=""):
    return {"type": "magic_tail", "filter": {"exts": list(exts or []), "names": list(names or [])},
            "from_end": from_end, "bytes": magic, "w": w,
            "why": why or ("tail magic %r @end%+d" % (magic, from_end))}


def m_content(name, contains, w="medium", why="", limit=65536):
    return {"type": "content", "name": name, "contains": contains, "w": w,
            "why": why or ("%s contains %r" % (name, contains[:32])), "limit": limit}


def m_exe(patterns, w="medium", why="", scope="root"):
    return {"type": "exe_contains", "patterns": list(patterns), "w": w,
            "why": why or ("exe strings " + ",".join(p.decode("latin1", "replace") for p in patterns)),
            "scope": scope}


def m_custom(fn, w="high", why=""):
    return {"type": "custom", "fn": fn, "w": w, "why": why or ("custom " + fn)}


# --- marker evaluation -------------------------------------------------------
def _any_bytes(x):
    if isinstance(x, (list, tuple)):
        return list(x)
    return [x]


def _as_bytes(x):
    return x.encode("latin1") if isinstance(x, str) else x


def eval_marker(d, L, m, caches):
    """Return detail str if marker matches else None."""
    t = m["type"]
    if t == "file":
        if L.has_file(m["name"]):
            return m["why"]
    elif t == "path":
        if L.has_file(m["rel"]):
            return m["why"]
    elif t == "dir":
        if L.has_dir(m["name"]):
            return m["why"]
    elif t == "pair":
        if all(L.has_file(f) for f in m["files"]) and not any(L.has_any(f) for f in m.get("absent", [])):
            return m["why"]
    elif t == "ext":
        n = 0
        for e in m["exts"]:
            n += L.exts.get(e.lower(), 0)
        if n >= m.get("min", 1):
            return "%s x%d" % (m["why"], n)
    elif t == "magic":
        for name in L.match_files(m["filter"]):
            p = os.path.join(d, name)
            b = caches.head(p, max(4096, m["offset"] + 64))
            for pat in _any_bytes(m["bytes"]):
                pat = _as_bytes(pat)
                if len(b) >= m["offset"] + len(pat) and b[m["offset"]:m["offset"] + len(pat)] == pat:
                    return "%s (%s)" % (m["why"], name)
    elif t == "magic_tail":
        for name in L.match_files(m["filter"], limit=16):
            p = os.path.join(d, name)
            for pat in _any_bytes(m["bytes"]):
                pat = _as_bytes(pat)
                if m["from_end"] < 0:
                    off, tail = caches.tail(p, max(4096, -m["from_end"] + 64))
                    size = L.file_sizes.get(name.lower())
                    if size is None:
                        try:
                            size = os.path.getsize(p)
                        except OSError:
                            continue
                    pos = size + m["from_end"]
                    if pos >= off:
                        rel = pos - off
                        if tail[rel:rel + len(pat)] == pat:
                            return "%s (%s)" % (m["why"], name)
    elif t == "content":
        nm = m["name"]
        p = os.path.join(d, nm)
        if os.path.isfile(p):
            b = caches.range(p, 0, m.get("limit", 65536))
            for pat in _any_bytes(m["contains"]):
                pat = _as_bytes(pat)
                if pat in b:
                    return "%s (%s)" % (m["why"], nm)
    elif t == "exe_contains":
        hits = caches.exe_contains(L.files, m["patterns"])
        if hits:
            n, pat = hits[0]
            return "%s (%s: %s)" % (m["why"], n, pat.decode("latin1", "replace")[:24])
    elif t == "custom":
        fn = CUSTOM_CHECKS.get(m["fn"])
        if fn:
            ev = fn(d, L.lnames, L.ld, L.files, caches)
            if ev:
                return ev
    return None


def evaluate_dir(d, families, caches):
    L = DirListing(d)
    caches._cur_dir = d
    hits = []
    for fam in families:
        ev = []
        score = 0
        has_high = False
        has_sig = False
        for m in fam["markers"]:
            det = eval_marker(d, L, m, caches)
            if det:
                w = WEIGHT[m["w"]]
                score += w
                if w >= W_MED:
                    has_sig = True
                if w == W_HIGH:
                    has_high = True
                ev.append("[%s] %s" % (m["w"], det))
        if score >= W_MED and has_sig:
            conf = "high" if (has_high and score >= W_HIGH) else "medium"
            hits.append({"id": fam["id"], "name": fam["name"], "confidence": conf,
                         "score": score, "evidence": ev})
    hits.sort(key=lambda h: (-h["score"], h["id"]))
    return hits, L
# --- family table helpers ----------------------------------------------------
FAMILIES = []


def fam(fid, name, markers, aliases=(), implemented=False, vgemu_engine=None,
        source="ShinkiEMU 84-family metadata + GARbro header facts", note=""):
    return {"id": fid, "name": name, "aliases": list(aliases),
            "implemented_in_vgemu": bool(implemented), "vgemu_engine": vgemu_engine,
            "source": source, "note": note, "markers": markers}


def add(*fs):
    FAMILIES.extend(fs)


# ============================================================================
# A. Families with a Moonreel/VGEmu native engine (detection metadata only; the
#    hint library does NOT register or call any engine).
# ============================================================================
add(
    fam("krkr", "KiriKiri (krkr/krkrz)", [
        m_magic(exts=[".xp3"], offset=0, magic=b"XP3\r\n \n\x1a\x8b\x67\x01", w="high"),
        m_ext([".xp3"], "low"),
        m_file("startup.tjs", "low"),
        m_exe([b"TVP(KIRIKIRI)", b"Kirikiri", b"KirikiriZ"], "low"),
    ], aliases=["krkrz", "kirikiri", "tVP"], implemented=True, vgemu_engine="krkr, krkrz",
       note="XP3 magic per ShinkiEMU formats.rs; TJS exe strings public."),
    fam("siglus", "SiglusEngine", [
        m_content("Scene.pck", b"pack_scn", "high"),
        m_content("data/Scene.pck", b"pack_scn", "high"),
        m_file("SiglusEngine.exe", "medium"),
        m_ext([".g00"], "medium"),
        m_exe([b"SiglusEngine", b"Siglus"], "medium"),
        m_ext([".ovk"], "low"),
        m_ext([".nwa"], "low"),
    ], aliases=["siglusengine"], implemented=True, vgemu_engine="siglus"),
    fam("system4", "AliceSoft System4.X", [
        m_magic(exts=[".ain"], offset=0, magic=b"VERS", w="high"),
        m_magic(exts=[".ain"], offset=0, magic=b"AI2\0", w="high"),
        m_ext([".ain"], "medium"),
        m_magic(exts=[".afa"], offset=0, magic=b"AFAH", w="medium"),
        m_file("System40.exe", "medium"),
        m_dir("System40", "low"),
        m_exe([b"System40", b"AliceSoft"], "low"),
    ], aliases=["sys4", "AliceSoft System4.X"], implemented=True, vgemu_engine="sys4",
       note=".ain VERS/AI2 + AFAH per GARbro AliceSoft + ShinkiEMU projects.rs."),
    fam("system35", "AliceSoft System35 (sys35)", [
        m_exe([b"System35", b"System39", b"SYS35", b"System 3.5"], "medium"),
        m_file("System39.exe", "medium"),
        m_file("System35.exe", "medium"),
        m_pair(["AISYS.EXE", "AISYS.COM"], "low"),
        m_ext([".ald"], "low"),
        m_ext([".asd"], "low"),
        m_ext([".alk"], "low"),
    ], aliases=["sys35"], implemented=True, vgemu_engine="sys35",
       note="AliceSoft 3.5 exe names / .ald/.asd layout (round7/8 evidence)."),
    fam("artemis", "Artemis Engine", [
        m_magic(exts=[".pfs"], offset=0, magic=[b"pf6", b"pf8", b"pf2"], w="high"),
        m_ext([".pfs"], "medium"),
        m_content("system.ini", b"[system]", "low"),
        m_exe([b"Artemis", b"artemis"], "low"),
    ], aliases=["artemis engine"], implemented=True, vgemu_engine="artemis",
       note="PFS pf2/pf6/pf8 header per ShinkiEMU formats.rs pfs()."),
    fam("catsystem2", "CatSystem2", [
        m_content("config/startup.xml", b"<start>", "medium"),
        m_content("gamedata/config/startup.xml", b"<start>", "medium"),
        m_magic(exts=[".int"], offset=0, magic=b"KIF\0", w="high"),
        m_ext([".int"], "low"),
        m_exe([b"CatSystem", b"CatSystem2"], "low"),
    ], aliases=["cs2", "catsystem"], implemented=True, vgemu_engine="cs2",
       note=".int KIF\\0 + config/startup.xml per ShinkiEMU projects.rs."),
    fam("ethornell", "BGI/Ethornell", [
        m_magic(exts=[".arc"], offset=0, magic=[b"PackFile    ", b"PackFile", b"BURIKO ARC20"], w="high"),
        m_ext(["._bp"], "medium"),
        m_ext(["._bsi"], "low"),
        m_exe([b"BGI", b"Ethornell", b"buriko"], "low"),
    ], aliases=["bgi", "ethornell"], implemented=True, vgemu_engine="bgi"),
    fam("willplus", "ADV Player HD (WillPlus/AdvHD)", [
        m_file("AdvHD.exe", "medium"),
        m_file("Script.arc", "medium"),
        m_exe([b"AdvHD", b"ADV Player HD", b"ADV\x83v\x83\x8c\x83C\x83\x84HD"], "medium"),
        m_magic(exts=[".arc"], offset=0, magic=b"ws2\0", w="medium"),
        m_ext([".arc"], "low"),
    ], aliases=["advhd", "AdvHD", "ADV Player HD"], implemented=True, vgemu_engine="advhd"),
    fam("softpal", "Softpal ADV System", [
        m_magic(exts=[".src"], offset=0, magic=b"Sv20", w="high"),
        m_exe([b"SoftPAL", b"Softpal", b"SOFTPAL"], "medium"),
        m_pair(["data.pac", "csv.pac"], "medium"),
        m_pair(["data.pac", "archive.dat"], "low"),
        m_ext([".pac"], "low"),
    ], aliases=["pac", "softpal"], implemented=True, vgemu_engine="pac",
       note="Sv20 magic / data.pac+csv.pac per ShinkiEMU softpal.rs + GARbro."),
    fam("cmvs", "CMVS / CVNS", [
        m_magic(exts=[".cpz"], offset=0, magic=[b"CPZ3", b"CPZ5", b"CPZ6", b"CPZ7"], w="high"),
        m_magic(exts=[".ps2a"], offset=0, magic=b"PS2A", w="high"),
        m_file("cmvs32.exe", "medium"),
        m_file("cmvs64.exe", "medium"),
        m_ext([".cpz"], "low"),
        m_exe([b"cmvs32", b"cmvs64"], "low"),
    ], aliases=[], implemented=True, vgemu_engine="cmvs",
       note="CPZx/PS2A per ShinkiEMU formats.rs cpz()/PS2A."),
    fam("onscripter", "NScripter / ONScripter", [
        m_file("nscript.dat", "medium"),
        m_file("nscr_sec.dat", "medium"),
        m_file("arc.nsa", "medium"),
        m_file("arc.sar", "medium"),
        m_pair(["0.txt", "arc.nsa"], "medium"),
        m_content("0.txt", b"*start", "low"),
        m_ext([".nsa"], "low"),
        m_exe([b"ONScripter", b"onscripter", b"NScripter"], "low"),
    ], aliases=["ons", "NScripter"], implemented=True, vgemu_engine="ons"),
    fam("tyranoscript", "TyranoScript", [
        m_path("data/scenario/first.ks", "medium"),
        m_path("www/data/scenario/first.ks", "medium"),
        m_path("resources/app/data/scenario/first.ks", "medium"),
        m_dir("tyrano", "medium"),
        m_file("first.ks", "low"),
        m_exe([b"TyranoScript", b"TyranoBuilder"], "low"),
    ], aliases=["tyrano"], implemented=True, vgemu_engine="tyrano"),
    fam("yu-ris", "YU-RIS", [
        m_magic(exts=[".ypf"], offset=0, magic=b"YPF\0", w="high"),
        m_magic(exts=[".ybn"], offset=0, magic=b"YSTB", w="high"),
        m_ext([".ypf"], "medium"),
        m_ext([".ymv"], "medium"),
        m_ext([".ybn"], "low"),
        m_exe([b"YuRis", b"yu-ris", b"YURIS"], "low"),
    ], aliases=["yuris", "yu-ris"], implemented=True, vgemu_engine="yuris",
       note="YPF\\0/YSTB per ShinkiEMU public_formats.rs + round7/8 evidence."),
    fam("renpy", "Ren'Py", [
        m_magic(exts=[".rpa"], offset=0, magic=[b"RPA-3.0 ", b"RPA-2.0 "], w="high"),
        m_magic(exts=[".rpyc"], offset=0, magic=b"RENPY RPC2", w="high"),
        m_dir("renpy", "medium"),
        m_ext([".rpyc"], "low"),
        m_ext([".rpy"], "low"),
        m_ext([".rpa"], "low"),
        m_exe([b"renpy", b"Ren'Py"], "low"),
    ], aliases=["renpy"], implemented=True, vgemu_engine="renpy"),
    fam("haison", "Haison (ESC-ARC2/EVB)", [
        m_pair(["bg.bin", "data.bin", "ev.bin", "gfx.bin", "script.bin"], "high",
               why="Haison bin layout bg/data/ev/gfx/script.bin"),
        m_pair(["snd.bin", "voc.bin", "st.bin"], "medium"),
        m_magic(exts=[".bin"], offset=0, magic=b"ESC-ARC2", w="medium"),
        m_exe([b"haison"], "low"),
    ], aliases=["haison"], implemented=True, vgemu_engine="haison",
       source="Moonreel R7-12/R8 haison evidence (not in ShinkiEMU 84 list)",
       note="ESC-ARC2 + *.bin layout; distinguished from Escu:de/ACPX."),
)
# ============================================================================
# B. Online-covered / VGEmu-unimplemented families (detection hints only).
# ============================================================================
add(
    fam("fvp", "FVP / RFVP (Favorite)", [
        m_custom("fvp_hcb", "high", why="FVP/RFVP .hcb/.bch descriptor valid"),
        m_ext([".hcb", ".bch"], "medium"),
        m_pair(["graph.bin", "voice.bin"], "medium", why="FVP graph.bin + voice.bin"),
        m_exe([b"FVP", b"Favorite View Point"], "low"),
    ], aliases=["rfvp", "Favorite"], source="ShinkiEMU rfvp core docs + GARbro Favorite/ArcFVP.cs facts"),
    fam("mages", "MAGES. Engine (impacto)", [
        m_magic(exts=[".cpk"], offset=0, magic=b"CPK ", w="high"),
        m_custom("mpk_archive", "high", why="MPK archive ok (MPK\\0 + count + 0x100-stride table + payload placement)"),
        m_file("SYSTEM.CPK", "medium"),
        m_file("SCRIPT.CPK", "medium"),
        m_file("SCRIPT.cls", "low"),
        m_pair(["Game.exe", "USRDIR/script.mpk"], "medium"),
        m_path("USRDIR/script.mpk", "low"),
        m_ext([".cpk"], "low"),
        m_exe([b"MAGES", b"MAGES."], "low"),
    ], aliases=["impacto", "MAGES."],
       source="ShinkiEMU impacto core docs + formats.rs mages/cpk/mpk + GARbro NitroPlus/ArcMPK.cs facts",
       note="R12-21: bare MPK\\0 magic on script.mpk/system.mpk replaced by mpk_archive structure check, VALIDATED on real samples E:/新建文件夹 (16)/my/my/STEINS;GATE and STEINS;GATE 0 (USRDIR/*.mpk, 30/30 files pass; marker count unchanged 9; doc-derived for CPK side). STEINS;GATE exe identity strings (5pb/nitroplus/mages_steam/MPK) sit beyond the 256 KiB exe sniff window, so detection rests on the MPK container + USRDIR layout; probe-only prototype: G:/VGEmuTmp/r12/R12-21/probe_mpk.py (no engine registered)."),
    fam("n2system", "N2System / Nitroplus NPA", [
        m_custom("nitro_npa_nss", "high", why="nss.npa NPA structure ok (header counts + dir table + payload bounds)"),
        m_custom("nitro_npa_system", "high", why="system.npa NPA structure ok (header counts + dir table + payload bounds)"),
        m_pair(["nss.npa", "system.npa"], "high", why="N2System nss.npa + system.npa"),
        m_exe([b"N2System", b"n2system"], "medium"),
        m_custom("nitro_npa", "low", why="*.npa NPA structure ok"),
    ], aliases=["n2", "N2"], source="ShinkiEMU crysirror/archives.rs + GARbro ArcNPA.cs (NPA\\x01 header + dir table facts)",
       note="R12-21: bare NPA\\x01 name magics replaced by NPA structure checks (41-byte header counts, dir_size bounds, entry stride 4+name_len+17, payload placement); marker count unchanged, doc-derived, no real sample on disk yet."),
    fam("nitrosharp", "NitroSharp (NPA/NPS/NPK)", [
        m_custom("nitro_npk", "high", why="NPK2 structure ok (count @0x18, AES-CBC index size @0x1C inside file)"),
        m_custom("nitro_npa", "low", why="*.npa NPA structure ok"),
        m_ext([".npk"], "low"),
        m_ext([".nps"], "low"),
        m_ext([".pak"], "low"),
        m_ext([".npa"], "low"),
        m_exe([b"NitroSharp", b"nitrosharp"], "medium"),
    ], aliases=["nitrosharp"], source="ShinkiEMU metadata + GARbro ArcNPK.cs (NPK2 header/index facts) / ArcNPA.cs facts",
       note="NPA archive is shared by Nitroplus engines; confidence medium unless NitroSharp exe string. R12-21: bare NPK2 / NPA\\x01 magics replaced by nitro_npk / nitro_npa structure checks; marker count unchanged, doc-derived, no real sample on disk yet."),
    fam("nitroplus-diesel", "Nitroplus Diesel", [
        m_magic(exts=[".pak"], offset=0, magic=[b"\x02\x00\x00\x00", b"\x03\x00\x00\x00"], w="medium",
                why="Nitro+ PAK v2/v3 header (Diesel era)"),
        m_ext([".npa"], "low"),
        m_ext([".pak"], "low"),
        m_file("diesel.exe", "low"),
        m_exe([b"Diesel", b"diesel"], "low"),
        m_exe([b"Nitroplus", b"Nitro+"], "low"),
    ], aliases=["diesel", "nitroplus"], source="GARbro NitroPlus/ArcNitro.cs (PAK int32 version 2/3) + public Nitroplus facts",
       note="NPA also used by N2System/NitroSharp; Diesel = .pak v2/3 + NPA."),
    fam("system-nnn", "System-NNN / Emberfall (Black Cyc)", [
        m_path("spt/sys.spt", "medium"),
        m_path("init/game.xtx", "medium"),
        m_path("init2/game.fxf", "medium"),
        m_pair(["init/game.xtx", "init2/game.fxf"], "medium"),
        m_ext([".xtx"], "low"),
        m_ext([".fxf"], "low"),
        m_pair(["spt/charaname.xtx", "spt/command.xtx"], "medium"),
        m_ext([".gpk"], "low"),
        m_ext([".vpk"], "low"),
    ], aliases=["blackcyc", "emberfall", "systemnnn", "System-NNN"],
       implemented=True, vgemu_engine="blackcyc",
       source="ShinkiEMU crysirror/projects.rs (spt/sys.spt) + compat7/fingerprints.md N-11",
       note="R9 blackcyc engine (SaDistic BlooD); title/audio PASS, SPT body VM still PARTIAL."),
    fam("entisgls", "EntisGLS / Cotopha", [
        m_magic(exts=[".csx", ".noa", ".eri"], offset=0, magic=b"Enti", w="high"),
        m_magic(exts=[".csx"], offset=0, magic=b"Entis\x1a\0\0", w="high"),
        m_custom("entis_container", "high", why="Entis/Cotopha container structure (Cotopha Image file)"),
        m_ext([".noa"], "medium"),
        m_ext([".csx"], "medium"),
        m_ext([".eri"], "low"),
        m_exe([b"Entis", b"Cotopha", b"ERISA"], "low"),
    ], aliases=["cotopha", "entis"], source="ShinkiEMU public_formats.rs (Entis CSX/ERI) + GARbro Entis/ArcNOA.cs",
       note="R11-16: added Entis container structure check (ShinkiEMU public_formats.rs facts; doc-derived, no real sample on disk yet)."),
    fam("escude-acpx", "Escu:de / ACPX", [
        m_custom("escude_arc", "high", why="Escu:de ESC-ARC archive (non-Haison layout)"),
        m_magic(exts=[".bin"], offset=0, magic=b"ACPXPK01", w="high"),
        m_magic(exts=[".bin"], offset=0, magic=b"ACP_PK.1", w="high"),
        m_exe([b"ACPX", b"Escu:de", b"ESCUDE", b"ESCu:de"], "medium"),
        m_ext([".lua"], "low"),
    ], aliases=["escude", "acpx", "esu:de"], source="GARbro Escude/ArcBIN.cs (ESC-ARC) + Favorite/ArcFVP.cs (ACPXPK01/ACP_PK.1)",
       note="Distinguished from Haison by bin layout / ACPX signatures."),
    fam("systemc", "SystemC (CandySoft/Interheart ACT/SPT)", [
        m_magic(exts=[".fpk"], offset=0, magic=b"FPK 2.00", w="high"),
        m_magic(exts=[".fpk"], offset=0, magic=b"FPK ", w="medium"),
        # Bare exe substring "SystemC" false-positives on unrelated
        # "SystemComponent*.exe" binaries (seen on E:/新建文件夹 (9)/LeiGod_Acc);
        # only an exact SystemC.exe filename counts as a medium marker now.
        m_file("SystemC.exe", "medium"),
        m_ext([".spt"], "low"),
        m_ext([".act"], "low"),
        m_ext([".fpk"], "low"),
    ], aliases=["systemc", "interheart"], source="GARbro Interheart/ArcFPK2.cs + public SystemC (CandySoft) ACT/SPT facts"),
    fam("system3", "AliceSoft System1-3 (System3)", [
        m_file("AISYS.EXE", "medium"),
        m_file("AISYS.COM", "medium"),
        m_exe([b"System3.exe", b"System3.0", b"System 3", b"AISYS"], "low"),
        m_custom("system3_dat", "high", why="System3 DAT set ACG.DAT+ADISK.DAT+BCG/CCG.DAT"),
        m_custom("system3_ini", "medium", why="system3.ini [config]+game= (system3-sdl2 port)"),
        m_custom("system3_sleep", "medium", why="ASLEEP_*.DAT System3 save signature"),
    ], aliases=["system1", "system2", "alicesoft-system3"], implemented=True, vgemu_engine="system3",
       source="public AliceSoft System1-3 facts (exe AISYS/System3) + GARbro AliceSoft + R10-14 Rance 4.1/4.2 samples",
       note="Legacy AliceSoft engines. R10-14: probe-only system3 engine (start FAIL; playable path via sys35). R11-16: family-level DAT/ini/ASLEEP markers so real System 3.0 dirs (Rance 4.1/4.2) are detected as system3 as well."),
    fam("nexas", "NeXAS", [
        m_custom("nexas_pac", "high", why="NeXAS PAC structure (PAC\\0 + 0x20/0x40 record table, payload bounds)"),
        m_ext([".pac"], "low"),
        m_custom("nexas_tpf", "low", why="non-XML .tpf (NeXAS TPF candidate; Tencent UiTPF is XML)"),
        m_exe([b"NeXAS", b"NEXAS", b"NeXAS.exe"], "medium"),
    ], aliases=["nexas"], source="ShinkiEMU public_formats.rs nexas.pac + GARbro Nexas/ArcPAC.cs",
       note="R11-16: PAC\\0 high marker now validates the 0x20/0x40 record table + payload bounds (doc-derived, no real sample on disk yet); .tpf low marker skips Tencent UiTPF XML files (A:/I: 37 *.tpf were UTF-8 BOM '<?xml'); only non-XML .tpf counts as weak NeXAS evidence."),
    fam("musica", "Musica / minori (PAZ/SC)", [
        m_pair(["key.toml", "scr.paz"], "medium", why="Musica key.toml + scr.paz layout"),
        m_file("sys.paz", "medium"),
        m_file("scr.paz", "low"),
        m_ext([".paz"], "low"),
        m_ext([".sc"], "low"),
        m_exe([b"Musica", b"minori"], "low"),
    ], aliases=["minori"], source="ShinkiEMU musica.rs (key.toml/scr.paz/sys.paz) + GARbro Musica/ArcPAZ.cs"),
    fam("adv32", "ADV32 (CIRCUS AdvData/MES)", [
        m_custom("adv32_mes", "high", why="CIRCUS ADV32 AdvData/MES/start.mes"),
        m_dir("AdvData", "medium"),
        m_ext([".mes"], "low"),
        m_exe([b"ADV32", b"Adv32"], "low"),
    ], aliases=["circus-adv32"], source="ShinkiEMU adv32.rs + shinki.emu.adv32 core docs"),
    fam("lucifen", "Lucifen (SCRIPT.LPK/LPK1/gameinit.sob)", [
        m_magic(names=["SCRIPT.LPK"], offset=0, magic=b"LPK1", w="high"),
        m_magic(exts=[".lpk"], offset=0, magic=b"LPK1", w="high"),
        m_file("SCRIPT.LPK", "medium"),
        m_file("gameinit.sob", "medium"),
        m_ext([".lpk"], "medium"),
        m_ext([".sob"], "low"),
        m_exe([b"Lucifen", b"lucifen"], "low"),
    ], aliases=["lucifen"], source="ShinkiEMU formats.rs (LPK1 SCRIPT.LPK) + shinki.emu.lucifen docs"),
    fam("reallive", "RealLive (Key/Visual Arts)", [
        m_pair(["Gameexe.ini", "SEEN.TXT"], "high", why="RealLive Gameexe.ini + SEEN.TXT"),
        m_file("SEEN.TXT", "medium"),
        m_file("Gameexe.ini", "low"),
        m_ext([".g00"], "low"),
        m_ext([".nwa"], "low"),
        m_ext([".koe"], "low"),
        m_exe([b"RealLive", b"reallive"], "medium"),
    ], aliases=["reallive"], source="ShinkiEMU crysirror/projects.rs visualart (gameexe.ini+seen.txt) + GARbro RealLive facts"),
    fam("avg32", "AVG32", [
        m_magic(exts=[".pdt"], offset=0, magic=[b"PDT10", b"PDT11"], w="high"),
        m_exe([b"AVG32", b"avg32"], "medium"),
        m_file("avg32.exe", "medium"),
        m_content("Gameexe.ini", b"#", "low"),
        m_dir("pdt", "low"),
        m_ext([".pdt"], "low"),
    ], aliases=["avg32"], source="ShinkiEMU crysirror/projects.rs visualart avg32.pdt + GARbro RealLive/ImagePDT"),
    fam("uk2", "UK2 (legacy engine, weak facts)", [
        m_file("UK2.EXE", "medium"),
        m_exe([b"UK2", b"uk2"], "low"),
    ], aliases=["uk2"], source="public facts insufficient (online list mentions AVG32/UK2; no local reference) - weak rule marked low",
       note="Placeholder rule; needs sample verification."),
)
add(
    fam("shiina-rio", "Shiina Rio (WARC 1.0-1.7)", [
        m_magic(exts=[".war"], offset=0, magic=b"WARC 1.", w="high"),
        m_magic(exts=[".war"], offset=4, magic=b" 1.", w="medium"),
        m_file("RIO.INI", "medium"),
        m_ext([".war"], "low"),
        m_exe([b"ShiinaRio", b"shiina", b"Shiina Rio"], "low"),
    ], aliases=["shiina-rio", "shiina"], source="ShinkiEMU public_formats.rs (WARC 1.x) + GARbro ShiinaRio/ArcWARC.cs + RIO.INI public fact"),
    fam("majiro", "Majiro", [
        m_magic(exts=[".arc"], offset=0, magic=b"MajiroArcV", w="high"),
        m_ext([".mjo"], "medium"),
        m_ext([".arc"], "low"),
        m_exe([b"Majiro", b"MAJIRO"], "medium"),
    ], aliases=["majiro"], source="ShinkiEMU formats.rs (MajiroArcV) + GARbro Majiro/ArcMajiro.cs"),
    fam("malie", "Malie (LIB/LIBP)", [
        m_magic(exts=[".lib"], offset=0, magic=b"LIB\0", w="high"),
        m_pair(["malie.ini", "malie.exe"], "medium"),
        m_file("malie.ini", "medium"),
        m_ext([".lib"], "low"),
        m_ext([".libp"], "low"),
        m_exe([b"Malie", b"malie"], "low"),
    ], aliases=["malie"], source="ShinkiEMU crysirror/projects.rs malie.ini/malie.exe + GARbro Malie/ArcLIB.cs (LIB)"),
    fam("sugarpot", "SugarPot (AOS2)", [
        m_pair(["scr.aos", "grp.aos"], "medium", why="SugarPot scr.aos + grp.aos AOS2 layout"),
        m_ext([".aos"], "low"),
        m_exe([b"SugarPot", b"sugarpot"], "low"),
    ], aliases=["sugarpot"], source="ShinkiEMU crysirror/archives.rs sugarpot_bank (scr.aos/grp.aos)"),
    fam("rscript", "codeX RScript", [
        m_magic(exts=[".xfl"], offset=0, magic=b"LB\x01\0", w="high"),
        m_ext([".xfl"], "medium"),
        m_exe([b"RSCRIPT", b"APINI"], "medium"),
    ], aliases=["rscript", "codex"], source="ShinkiEMU crysirror/archives.rs rscript (LB\\x01\\0 xfl + RSCRIPT/APINI strings)"),
    fam("n-system", "NSystem (FJSYS)", [
        m_magic(names=["msd", "mgd"], offset=0, magic=b"FJSYS\0\0\0", w="high"),
        m_magic(exts=[".npa", ".dat", ".bin"], offset=0, magic=b"FJSYS\0\0\0", w="high"),
        m_pair(["msd", "mgd"], "medium"),
        m_exe([b"NSystem", b"n-system"], "low"),
    ], aliases=["n-system", "nsystem"], source="ShinkiEMU crysirror/archives.rs fjsys (FJSYS header, msd/mgd) + GARbro NSystem/ArcFJSYS"),
    fam("exhibit", "ExHibit (RLD)", [
        m_magic(exts=[".rld"], offset=0, magic=b"\0DLR", w="high"),
        m_content("exhibit.ini", b"[release]", "medium"),
        m_file("exhibit.ini", "medium"),
        m_exe([b"ExHibit", b"exhibit"], "low"),
    ], aliases=["exhibit"], source="ShinkiEMU crysirror/projects.rs exhibit (exhibit.ini + rld/*.rld \\0DLR)"),
    fam("amanatsu", "AmanatsuLocation", [
        m_path("AmanatsuLocation_Data/globalgamemanagers", "medium"),
        m_pair(["GameAssembly.dll", "AmanatsuLocation_Data/globalgamemanagers"], "high"),
        m_dir("lib", "low"),
        m_exe([b"AmanatsuLocation"], "medium"),
    ], aliases=["amanatsu", "amanatsulocation"], source="ShinkiEMU crysirror/players.rs unity_profile (AmanatsuLocation_Data)"),
    fam("cocos2d-x", "Cocos2d-x", [
        m_pair(["project.json", "main.js"], "medium"),
        m_content("main.js", b"cc.game", "low"),
        m_pair(["config.json", "src/main.lua"], "medium"),
        m_path("Resources/main.lua", "low"),
        m_exe([b"cocos2d", b"Cocos2d"], "low"),
    ], aliases=["cocos2d-x", "cocos"], source="ShinkiEMU crysirror/players.rs cocos2d (project.json/main.js/config.json/lua markers)"),
    fam("flash", "Flash (SWF)", [
        m_custom("swf_header", "high", why="SWF header ok (FWS/CWS/ZWS + version + declared length)"),
        m_ext([".swf"], "medium"),
        m_content("index.html", b".swf", "low"),
    ], aliases=["flash", "macromedia"],
       source="ShinkiEMU crysirror/players.rs flash (FWS/CWS/ZWS top-level swf) + public SWF File Format Spec v19 header",
       note="R12-21: bare 3-byte FWS/CWS/ZWS magic replaced by swf_header structural check (version 1..64, declared length; FWS size match, CWS zlib header, ZWS bounds); marker count unchanged, doc-derived, no real sample on disk yet."),
    fam("ruffle", "Ruffle (Flash web player)", [
        m_file("ruffle.js", "medium"),
        m_file("ruffle.wasm", "medium"),
        m_content("index.html", b"ruffle", "medium"),
        m_dir("ruffle", "low"),
        m_ext([".swf"], "low"),
    ], aliases=["ruffle"], source="public Ruffle web self-hosted layout (ruffle.js/ruffle.wasm + index.html)"),
    fam("cm3d2", "CM3D2 (Unity WARC)", [
        m_pair(["CM3D2x64_Data/mainData", "GameData/script.arc"], "high"),
        m_magic(names=["script.arc"], offset=0, magic=b"warc\xff\xaa\x45\xf1", w="medium"),
        m_dir("CM3D2x64_Data", "low"),
    ], aliases=["cm3d2"], source="ShinkiEMU crysirror/players.rs unity_profile (CM3D2x64_Data + GameData/script.arc WARC)"),
    fam("com3d2", "COM3D2 (Unity WARC)", [
        m_content("COM3D2x64_Data/app.info", b"KISS", "medium"),
        m_pair(["COM3D2x64_Data/app.info", "GameData/script.arc"], "medium"),
        m_path("COM3D2x64_Data/globalgamemanagers", "low"),
        m_magic(names=["script.arc"], offset=0, magic=b"warc\xff\xaa\x45\xf1", w="medium"),
        m_dir("COM3D2x64_Data", "low"),
    ], aliases=["com3d2"], source="ShinkiEMU crysirror/players.rs unity_profile (KISS/COM3D2_Data + WARC/BZh)"),
    fam("naughty-dog", "Naughty Dog (Uncharted 2)", [
        m_path("PS3_GAME/USRDIR/build/main/pak22.psarc", "high"),
        m_path("PS3_GAME/USRDIR/build/main/pak22.txt", "low"),
        m_dir("PS3_GAME", "low"),
        m_exe([b"Naughty Dog", b"Uncharted"], "low"),
    ], aliases=["naughty-dog", "uncharted2"], source="ShinkiEMU crysirror/players.rs (PS3_GAME pak22.psarc PSAR + pak22.txt)"),
    fam("qlie", "QLIE (Warmth/Ko-Ta)", [
        m_tail(exts=[".pack", ".pac"], from_end=-28, magic=[b"FilePackVer1.0\0\0", b"FilePackVer2.0\0\0",
                                                             b"FilePackVer3.0\0\0", b"FilePackVer3.1\0\0"], w="high",
               why="QLIE FilePackVer tail (last 28 bytes)"),
        m_path("DLL/key.fkey", "medium"),
        m_ext([".pack"], "medium"),
        m_exe([b"QLIE", b"IMOSURUME", b"ImoScript", b"ImoScripter", b"FilePackVer"], "medium"),
        m_file("\u30a8\u30f3\u30b8\u30f3\u8a2d\u5b9a.exe", "low"),
    ], aliases=["qlie", "warmth"], implemented=True, vgemu_engine="qlie",
       source="ShinkiEMU builtin.rs (FilePackVer footer) + compat7 N-05/N-10 evidence"),
    fam("leaf", "Leaf / AQUAPLUS", [
        m_magic(exts=[".pak"], offset=0, magic=[b"KCAP", b"LAC\0"], w="high"),
        m_magic(exts=[".pck", ".sdat"], offset=0, magic=b"Filename\0", w="high"),
        m_magic(exts=[".tex", ".chs"], offset=0, magic=b"Texture \0", w="medium"),
        m_magic(exts=[".pak", ".bin"], offset=0, magic=b"Filename\0", w="high"),
        m_ext([".pck"], "low"),
        m_ext([".chs"], "low"),
        m_exe([b"WHITE ALBUM", b"Leaf"], "low"),
    ], aliases=["leaf", "aquaplus"], implemented=True, vgemu_engine="leaf",
       source="ShinkiEMU formats.rs/leaf.rs (KCAP/LAC) + compat7 N-06 (Filename/Texture)"),
    fam("tanuki", "TanukiSoft (TArc)", [
        m_magic(exts=[".tac"], offset=0, magic=[b"TArc1.10\0\0\0\0", b"TArc1.00\0\0\0\0"], w="high"),
        m_magic(exts=[".tac"], offset=0, magic=b"TArc", w="medium"),
        m_magic(names=["gsave.dat"], offset=0, magic=b"TNK\0", w="medium"),
        m_ext([".tac"], "low"),
        m_exe([b"TanukiSoft", b"Tanuki Soft"], "medium"),
        m_file("EnvSetting.exe", "low"),
    ], aliases=["tanuki", "tanukisoft"], implemented=True, vgemu_engine="tanuki",
       source="GARbro TanukiSoft/ArcTAC.cs (TArc) + compat7 N-07"),
    fam("moonstone", "Moonstone mts (DATA$TOP)", [
        m_magic(exts=[".pak"], offset=0, magic=b"DATA$TOP", w="high"),
        m_exe([b"Moonstone", b"\x83\x80\x81\x5b\x83\x93\x83\x58\x83\x67\x81\x5b\x83\x93"], "medium"),
        m_ext([".pak"], "low"),
    ], aliases=["moonstone", "mts"], implemented=True, vgemu_engine="moonstone",
       source="compat7 N-08 fingerprint (DATA$TOP header, CompanyName Moonstone)",
       note="Extra family not in ShinkiEMU 84 list. R10-11: moonstone_engine real probe/archive/info page "
            "in Makefile SRC (probe=100; DATA$TOP 5 packages/15592 records); script VM not done; .mts unobserved."),
    fam("silkyplus", "Silky's PLUS (.arc/FileInfo.xml)", [
        m_content("FileInfo.xml", b"ScriptArchive", "medium"),
        m_file("FileInfo.xml", "medium"),
        m_exe([b"Silky's PLUS", b"Silky's Plus", b"SilkyPlus"], "medium"),
        m_ext([".arc"], "low"),
    ], aliases=["silkyplus", "silkys-plus"], implemented=True, vgemu_engine="silkyplus",
       source="compat7 N-09 fingerprint (FileInfo.xml + Silky's PLUS exe)",
       note="Extra family; distinct from old Silky Engine (IFLS). R9 engine: index/names only (PARTIAL)."),
)
# ============================================================================
# C. Remaining ShinkiEMU 84/86-family probe facts (archive magics etc.).
#    Facts from ShinkiEMU public_formats.rs / formats.rs / crysirror/*.rs;
#    re-implemented as simple independent Python markers (no Rust code copied).
# ============================================================================
add(
    fam("a98sys", "A98SYS", [
        m_magic(exts=[".pak"], offset=0, magic=b"ADPACK32", w="high"),
    ], source="ShinkiEMU public_formats.rs (ADPA+CK32 .pak)"),
    fam("adv-engine", "ADVEngine", [
        m_magic(exts=[".arc"], offset=0, magic=b"arc\0", w="medium"),
        m_exe([b"ADVEngine", b"adv-engine"], "low"),
    ], source="ShinkiEMU public_formats.rs (arc\\0 header)"),
    fam("advscripter", "ADVScripter", [
        m_magic(exts=[".md", ".dat", ".bin"], offset=0, magic=b"MD002", w="high"),
        m_exe([b"ADVScripter", b"AdvScripter"], "low"),
    ], source="ShinkiEMU public_formats.rs (MD002 + 00V)")
    ,
    fam("ai6win", "AI6WIN", [
        m_exe([b"AI6WIN", b"Ai6win"], "medium"),
        m_ext([".arc"], "low"),
        m_file("ai6win.exe", "low"),
    ], source="ShinkiEMU public_formats.rs ai6win() (magic-less .arc stride 0x110; simplified)"),
    fam("arcgameengine", "ARCGameEngine", [
        m_magic(exts=[".bin"], offset=0, magic=b"SYS4", w="high"),
    ], source="ShinkiEMU public_formats.rs (SYS4 .bin)"),
    fam("az-system", "AZ System", [
        m_magic(exts=[".arc", ".dat", ".bin"], offset=0, magic=b"ARC\x1a", w="high"),
    ], source="ShinkiEMU public_formats.rs (ARC\\x1a)"),
    fam("crysirror", "CrySirror (declared-only)", [], source="ShinkiEMU metadata (multi-engine core; no directory marker)",
       note="declared-only family; never inferred from files."),
    fam("cvns", "CVNS (CMVS/VN engine)", [
        m_magic(exts=[".pss"], offset=0, magic=b"PSS0", w="high"),
        m_content("cvns.cfg", b"SCRIPT_INIT_PATH", "medium"),
        m_file("cvns.cfg", "medium"),
        m_ext([".pss"], "low"),
    ], implemented=True, vgemu_engine="cmvs", source="ShinkiEMU crysirror/projects.rs cvns (cvns.cfg + start.pss PSS0)"),
    fam("dai-system", "DAI System", [
        m_magic(exts=[".pac"], offset=0, magic=b"DAI_SYSTEM_01000", w="high"),
    ], source="ShinkiEMU public_formats.rs (DAI_ SYSTEM_01000)"),
    fam("ddsystem", "DDSystem", [
        m_magic(exts=[".ddp", ".bin", ".dat"], offset=0, magic=[b"DDP2", b"DDP3"], w="high"),
    ], source="ShinkiEMU public_formats.rs (DDP2/DDP3)"),
    fam("debonosufactory", "DebonosuFactory", [
        m_exe([b"Debonosu", b"debonosu"], "medium"),
        m_magic(exts=[".pak"], offset=0, magic=b"PAK\0", w="low"),
    ], source="ShinkiEMU public_formats.rs (PAK\\0 structure; simplified)"),
    fam("densdk", "DenSDK", [
        m_magic(exts=[".daf"], offset=0, magic=[b"DAF1", b"DAF2"], w="high"),
    ], source="ShinkiEMU public_formats.rs (DAF1/DAF2)"),
    fam("ellefin", "Ellefin", [
        m_magic(exts=[".epk"], offset=0, magic=[b"EPK\x1a", b"EPK\x1e"], w="high"),
    ], source="ShinkiEMU public_formats.rs (EPK\\x1a/\\x1e .epk)"),
    fam("emon-engine", "Emon Engine", [
        m_magic(exts=[".eme"], offset=0, magic=b"RREDATA ", w="high"),
    ], source="ShinkiEMU public_formats.rs (RREDATA .eme)"),
    fam("family-adv-system", "Family Adv System", [
        m_magic(exts=[".csaf", ".dat", ".bin"], offset=0, magic=b"CSAF", w="high"),
    ], source="ShinkiEMU public_formats.rs (CSAF)"),
    fam("g2", "G2", [
        m_magic(exts=[".gcex"], offset=0, magic=b"GCEX", w="high"),
    ], source="ShinkiEMU public_formats.rs (GCEX+GCE3)"),
    fam("glnk-engine", "GLNK Engine", [
        m_magic(exts=[".pak", ".dat", ".bin", ".arc"], offset=0, magic=b"GLNK", w="high"),
    ], source="ShinkiEMU public_formats.rs (GLNK)"),
    fam("gpk2", "GPK2", [
        m_magic(exts=[".gpk", ".dat", ".bin"], offset=0, magic=b"GPK2", w="high"),
    ], source="ShinkiEMU public_formats.rs (GPK2)"),
    fam("interheart-fpk", "Interheart FPK", [
        m_magic(exts=[".fpk"], offset=0, magic=b"FPK 2.00", w="high"),
        m_magic(exts=[".fpk"], offset=0, magic=b"FPK ", w="medium"),
        m_ext([".fpk"], "low"),
    ], source="ShinkiEMU public_formats.rs (FPK 2.00) + GARbro Interheart/ArcFPK2.cs",
       note="Closely related to SystemC (CandySoft/Interheart)."),
    fam("ipac", "IPAC", [
        m_magic(exts=[".ipac", ".pac", ".bin", ".dat"], offset=0, magic=b"IPAC", w="high"),
    ], source="ShinkiEMU public_formats.rs (IPAC)"),
    fam("ism", "ISM", [
        m_magic(exts=[".isa", ".ism", ".dat"], offset=0, magic=b"ISM ARCHIVED", w="high"),
    ], source="ShinkiEMU public_formats.rs (ISM ARCHIVED)"),
    fam("kaguya", "KaGuYa", [
        m_magic(exts=[".lin2"], offset=0, magic=b"LIN2", w="high"),
        m_content("script.dat", b"[SCR-MESSAGE]ver4.0", "medium"),
        m_ext([".lin2"], "low"),
    ], source="ShinkiEMU public_formats.rs (LIN2 + [SCR-MESSAGE]ver4.0 .dat)"),
    fam("kid-engine", "KID Engine", [
        m_magic(exts=[".lnk"], offset=0, magic=b"LNK\0", w="high"),
    ], source="ShinkiEMU public_formats.rs (LNK\\0)"),
    fam("lc-script-engine", "LC-Script Engine", [
        m_exe([b"LC-Script", b"lcse", b"LCScript"], "medium"),
        m_ext([".lst"], "low"),
    ], source="ShinkiEMU crysirror/pairs.rs (lst+archive 76-byte records; simplified)"),
    fam("livemaker", "LiveMaker", [
        m_magic(exts=[".dat", ".ext"], offset=0, magic=b"vff\0", w="high"),
        m_ext([".ls"], "low"),
        m_exe([b"LiveMaker", b"livemaker"], "medium"),
    ], source="ShinkiEMU public_formats.rs (vff\\0 .dat/.ext) + public LiveMaker .ls scripts"),
)
add(
    fam("luca-system", "LucaSystem", [
        m_pair(["files/SCRIPT.PAK", "files/PARAM.PAK"], "medium", why="LucaSystem files/SCRIPT.PAK + PARAM.PAK"),
        m_path("files/SCRIPT.PAK", "low"),
        m_path("files/PARAM.PAK", "low"),
        m_exe([b"LucaSystem", b"Luca"], "low"),
    ], source="ShinkiEMU crysirror/projects.rs luca_pak (files/SCRIPT.PAK + PARAM.PAK)"),
    fam("mai-engine", "Mai Engine", [
        m_magic(exts=[".arc", ".dat", ".bin"], offset=0, magic=b"MAI\n", w="high"),
    ], source="ShinkiEMU public_formats.rs (MAI\\n)"),
    fam("nekopack", "NEKOPACK", [
        m_magic(exts=[".pack", ".dat", ".bin", ".arc", ".npk"], offset=0, magic=b"NEKOPACK", w="high"),
        m_exe([b"NEKOPACK", b"Nekopack"], "low"),
    ], source="ShinkiEMU public_formats.rs (NEKOPACK; NEKOPACK4 -> nekosdk)"),
    fam("nekosdk", "NekoSDK", [
        m_magic(exts=[".pack", ".dat", ".bin", ".arc", ".npk"], offset=0, magic=b"NEKOPACK4", w="high"),
        m_ext([".npk"], "low"),
    ], source="ShinkiEMU public_formats.rs (NEKOPACK4)"),
    fam("pajamas-adv", "Pajamas Adventure System", [
        m_magic(exts=[".dat", ".bin"], offset=0, magic=b"GAMEDAT PAC", w="high"),
    ], source="ShinkiEMU public_formats.rs (GAME+DAT PAC)"),
    fam("pc98", "NEC PC-98 (disk image)", [
        m_ext([".d88", ".hdi", ".nhd", ".fdi", ".hdm"], "medium"),
    ], source="ShinkiEMU formats.rs pc98-disk (d88/hdi/nhd/fdi/hdm)",
       note="Disk-image family, not a game engine."),
    fam("primel", "Primel", [
        m_magic(exts=[".dat", ".pack", ".pcf", ".bin"], offset=0, magic=b"PackCode", w="high"),
    ], source="ShinkiEMU public_formats.rs (PackCode)"),
    fam("psp", "Sony PlayStation Portable (UMD/PBP)", [
        m_magic(exts=[".pbp"], offset=0, magic=b"\0PBP", w="high"),
        m_magic(exts=[".prx", ".elf"], offset=0, magic=b"\x7fELF\x01\x01\x01", w="low"),
        m_ext([".pbp"], "medium"),
    ], source="ShinkiEMU formats.rs psp-umd (PBP/PRX/ISO descriptor)",
       note="Platform/package family, not a game engine."),
    fam("rahu-engine", "RahuEngine", [
        m_exe([b"RahuEngine", b"Rahu", b"Fuyin"], "medium"),
        m_ext([".pac"], "low"),
    ], source="ShinkiEMU public_formats.rs rahu (PAC zlib-name index; simplified, weak)"),
    fam("riddle-soft", "Riddle Soft", [
        m_magic(exts=[".pac"], offset=0, magic=b"PAC1", w="high"),
    ], source="ShinkiEMU public_formats.rs (PAC1)"),
    fam("sh-system", "SH System", [
        m_magic(exts=[".hxp"], offset=0, magic=[b"Him4", b"Him5", b"SHS6", b"SHS7"], w="high"),
    ], source="ShinkiEMU public_formats.rs (Him4/Him5/SHS6/SHS7 .hxp)"),
    fam("silky-engine", "Silky Engine (old Silky's IFLS)", [
        m_magic(exts=[".ifl", ".dat", ".bin", ".arc"], offset=0, magic=b"IFLS", w="high"),
        m_ext([".ifl"], "low"),
        m_exe([b"Silky's", b"Silky"], "low"),
    ], source="ShinkiEMU public_formats.rs (IFLS) + GARbro Silky/ArcIFL.cs"),
    fam("slg-system", "SLG System", [
        m_magic(exts=[".szs"], offset=0, magic=b"SZS1", w="high"),
    ], source="ShinkiEMU public_formats.rs (SZS1)"),
    fam("systemaoi", "SystemAoi", [
        m_magic(exts=[".vfs"], offset=0, magic=[b"VF\x01\x01", b"VF\0\x01", b"VF\0\x02"], w="high"),
        m_ext([".vfs"], "low"),
    ], source="ShinkiEMU public_formats.rs (VF\\x01\\x01 / VF\\0\\x01/02 .vfs)"),
    fam("tmr-hiro-adv", "Tmr-Hiro ADV System", [
        m_exe([b"Tmr-Hiro", b"tmr-hiro", b"TMR-Hiro"], "medium"),
        m_ext([".pac"], "low"),
    ], source="ShinkiEMU public_formats.rs tmr_hiro (PAC name table; simplified, weak)"),
    fam("topcat-engine", "TopCat Engine", [
        m_magic(exts=[".tcd", ".dat", ".bin", ".arc", ".pak"], offset=0, magic=[b"TCD1", b"TCD2", b"TCD3"], w="high"),
    ], source="ShinkiEMU public_formats.rs (TCD1/TCD2/TCD3)"),
    fam("unity", "Unity", [
        m_file("UnityPlayer.dll", "high"),
        m_file("GameAssembly.dll", "high"),
        m_exe([b"UnityPlayer", b"UnityEngine", b"Unity Technologies"], "medium"),
        m_dir("MonoBleedingEdge", "medium"),
        m_ext([".unity3d", ".assets", ".bundle"], "low"),
        m_file("globalgamemanagers", "low"),
    ], source="ShinkiEMU crysirror/players.rs unity_profile + compat7 N-02 evidence"),
    fam("vnsystem", "VNSystem", [
        m_magic(exts=[".vfs"], offset=0, magic=b"VFS File", w="high"),
    ], source="ShinkiEMU public_formats.rs (VFS File)"),
    fam("wild-bug", "Wild Bug", [
        m_magic(exts=[".wbp", ".dat", ".bin", ".arc"], offset=0, magic=b"ARCFORM", w="high"),
    ], source="ShinkiEMU public_formats.rs (ARCFORM WBUG)"),
    fam("xuse-engine", "Xuse Engine", [
        m_magic(exts=[".arc", ".xarc"], offset=0, magic=[b"MIKO", b"XARC", b"KOTO"], w="high"),
    ], source="ShinkiEMU public_formats.rs (MIKO/XARC/KOTO + DFNM)"),
    fam("yox-adv", "Yox ADV+++", [
        m_magic(exts=[".yox", ".dat", ".bin", ".arc"], offset=0, magic=b"YOX\0", w="high"),
    ], source="ShinkiEMU public_formats.rs (YOX\\0)"),
    fam("yuka-system", "Yuka System", [
        m_magic(exts=[".ykc"], offset=0, magic=b"YKC0", w="high"),
    ], source="ShinkiEMU public_formats.rs (YKC0 .ykc)"),
)
def custom_escude_arc(d, lnames, ld, files, caches):
    # Haison games use ESC-ARC2 bins plus bg/data/ev/gfx/script.bin layout.
    if all(x in lnames for x in ("bg.bin", "data.bin", "ev.bin", "gfx.bin", "script.bin")):
        return None
    cands = [f for f in files if os.path.splitext(f[0])[1].lower() == ".bin"]
    for name, size in cands[:32]:
        if size < 8:
            continue
        b = caches.head(os.path.join(d, name), 16)
        if b[:7] == b"ESC-ARC" and len(b) >= 8 and b[7] in (ord("1"), ord("2")):
            return "Escu:de ESC-ARC archive: %s (version %c, size=%d)" % (name, chr(b[7]), size)
    return None


CUSTOM_CHECKS["escude_arc"] = custom_escude_arc
# --- directory scanning ------------------------------------------------------
def _skip_dir_name(name):
    n = name.lower()
    return n in SKIP_DIR_NAMES or n in ("$recycle.bin", "system volume information")


def _conf_rank(c):
    return {"high": 3, "medium": 2, "low": 1}.get(c, 0)


def scan_root(root_arg, families, max_depth=DEFAULT_MAX_DEPTH, progress=True):
    root_actual = root_arg
    disp_root = root_arg.replace("\\", "/")
    if not disp_root.endswith("/"):
        disp_root += "/"
    caches = ReadCaches()
    top_dirs = []
    try:
        entries = sorted(os.listdir(root_actual))
    except OSError as ex:
        return {"schema": SCHEMA, "tool": "tools/engine_detect.py", "version": TOOL_VERSION,
                "generated_at": datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
                "readonly": True, "root": disp_root, "errors": ["listdir: %s" % ex]}
    for name in entries:
        p = os.path.join(root_actual, name)
        if os.path.isdir(p) and not _skip_dir_name(name):
            top_dirs.append(name)
    all_dir_hits = []
    top_results = []
    top_hit_count = 0
    total_dirs = 0
    total_files = 0
    total_dirs_entries = 0
    for top in top_dirs:
        top_actual = os.path.join(root_actual, top)
        top_disp = disp_root + top
        queue = [(top_actual, top_disp, 0)]
        visited = 0
        top_fams = {}
        while queue and visited < MAX_DIRS_PER_TOP:
            dpath, ddisp, depth = queue.pop(0)
            visited += 1
            hits, L = evaluate_dir(dpath, families, caches)
            total_files += len(L.files)
            total_dirs_entries += len(L.dirs)
            if hits:
                all_dir_hits.append({"path": ddisp, "families": hits})
                for h in hits:
                    cur = top_fams.get(h["id"])
                    if cur is None:
                        top_fams[h["id"]] = {"id": h["id"], "name": h["name"], "confidence": h["confidence"],
                                             "score": h["score"], "dirs": [ddisp], "evidence": h["evidence"][:6]}
                    else:
                        cur["dirs"].append(ddisp)
                        if (_conf_rank(h["confidence"]) > _conf_rank(cur["confidence"])
                                or (h["confidence"] == cur["confidence"] and h["score"] > cur["score"])):
                            cur["confidence"] = h["confidence"]
                            cur["score"] = h["score"]
                            cur["evidence"] = h["evidence"][:6]
            if depth < max_depth:
                for sub in sorted(L.dirs):
                    if _skip_dir_name(sub):
                        continue
                    queue.append((os.path.join(dpath, sub), ddisp + "/" + sub, depth + 1))
                if len(L.dirs) > 64:
                    queue = queue[:len(queue)]  # listing already capped
            if progress and depth == 0 and hits:
                pass
        total_dirs += visited
        fam_list = sorted(top_fams.values(), key=lambda x: (-_conf_rank(x["confidence"]), -x["score"], x["id"]))
        top_results.append({"name": top, "path": top_disp, "dirs_scanned": visited, "families": fam_list})
        if fam_list:
            top_hit_count += 1
        if progress:
            print("SCAN top=%s dirs=%d hits=%s" % (disp_root + top, visited,
                  ",".join("%s:%s" % (x["id"], x["confidence"]) for x in fam_list) or "-"))
    # family aggregation over top-level directories
    fam_top = {}
    fam_conf = {}
    for tr in top_results:
        for f in tr["families"]:
            fid = f["id"]
            fam_top.setdefault(fid, []).append(tr["name"])
            if _conf_rank(f["confidence"]) > _conf_rank(fam_conf.get(fid, "low")):
                fam_conf[fid] = f["confidence"]
    by_id = {f["id"]: f for f in families}
    family_hits = []
    for fid, tops in fam_top.items():
        f = by_id.get(fid, {"id": fid, "name": fid, "implemented_in_vgemu": False, "vgemu_engine": None})
        ndirs = sum(1 for dh in all_dir_hits if any(x["id"] == fid for x in dh["families"]))
        family_hits.append({"id": fid, "name": f["name"], "aliases": f.get("aliases", []),
                            "implemented_in_vgemu": f.get("implemented_in_vgemu", False),
                            "vgemu_engine": f.get("vgemu_engine"), "top_dirs": len(tops),
                            "top_dir_names": sorted(tops), "dirs": ndirs, "max_confidence": fam_conf[fid]})
    family_hits.sort(key=lambda x: (-x["top_dirs"], -_conf_rank(x["max_confidence"]), x["id"]))
    # per-top missing summary
    vgemu_missing = []
    for tr in top_results:
        miss = [{"id": f["id"], "name": f["name"], "confidence": f["confidence"],
                 "vgemu_engine": None, "evidence": f["evidence"][:3]}
                for f in tr["families"] if not by_id.get(f["id"], {}).get("implemented_in_vgemu")]
        if miss:
            vgemu_missing.append({"top": tr["name"], "path": tr["path"], "families": miss})
    unmatched_tops = [tr["name"] for tr in top_results if not tr["families"]]
    family_index = [{"id": f["id"], "name": f["name"], "aliases": f["aliases"],
                     "implemented_in_vgemu": f["implemented_in_vgemu"],
                     "vgemu_engine": f["vgemu_engine"], "markers": len(f["markers"]),
                     "source": f["source"], "note": f.get("note", "")} for f in families]
    try:
        with open(os.path.abspath(__file__), "rb") as _tf:
            tool_sha256 = hashlib.sha256(_tf.read()).hexdigest()
    except OSError:
        tool_sha256 = None
    result = {
        "schema": SCHEMA, "tool": "tools/engine_detect.py", "version": TOOL_VERSION,
        "tool_sha256": tool_sha256,
        "generated_at": datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "readonly": True, "not_playable_claim": True, "root": disp_root,
        "max_depth": max_depth, "max_dirs_per_top": MAX_DIRS_PER_TOP,
        "family_count": len(families),
        "rule_count": sum(len(f["markers"]) for f in families),
        "totals": {"top_dirs_scanned": len(top_dirs), "top_dirs_with_hits": top_hit_count,
                   "dirs_scanned": total_dirs, "direct_files_seen": total_files,
                   "direct_dirs_seen": total_dirs_entries,
                   "dirs_with_hits": len(all_dir_hits),
                   "families_hit": len(family_hits),
                   "implemented_families_hit": sum(1 for x in family_hits if x["implemented_in_vgemu"]),
                   "unimplemented_families_hit": sum(1 for x in family_hits if not x["implemented_in_vgemu"]),
                   "header_bytes_read": caches.bytes_read, "exe_sniff_bytes_read": caches.exe_bytes_read},
        "family_hits": family_hits,
        "vgemu_missing_hits": vgemu_missing,
        "unmatched_top_dirs": unmatched_tops,
        "top_dirs": top_results,
        "dir_hits": all_dir_hits,
        "family_index": family_index,
        "errors": [],
    }
    return result
# --- text summary ------------------------------------------------------------
def format_summary(res):
    out = []
    out.append("engine_detect %s  root=%s  %s" % (TOOL_VERSION, res.get("root"), res.get("generated_at")))
    out.append("families=%d rules(markers)=%d  (detection hints only; NOT a playable-engine claim)"
               % (res.get("family_count", 0), res.get("rule_count", 0)))
    t = res.get("totals", {})
    out.append("totals: " + " ".join("%s=%s" % (k, t[k]) for k in sorted(t)))
    out.append("")
    out.append("%-22s %-34s %-6s %-9s %-4s %-4s %s" % ("family_id", "name", "impl", "max_conf", "top", "dirs", "vgemu_engine"))
    for fh in res.get("family_hits", []):
        out.append("%-22s %-34s %-6s %-9s %-4d %-4d %s" % (
            fh["id"], fh["name"][:34], "Y" if fh["implemented_in_vgemu"] else "N",
            fh["max_confidence"], fh["top_dirs"], fh["dirs"], fh.get("vgemu_engine") or "-"))
    out.append("")
    out.append("-- unimplemented-family hits by top-level dir (hints only) --")
    for item in res.get("vgemu_missing_hits", []):
        out.append("%s: %s" % (item["top"], ", ".join("%s(%s)" % (f["id"], f["confidence"]) for f in item["families"])))
    out.append("")
    out.append("unmatched top-level dirs: %s" % (", ".join(res.get("unmatched_top_dirs", [])) or "(none)"))
    return "\n".join(out) + "\n"


def family_listing():
    lines = []
    for f in FAMILIES:
        lines.append("%-22s %-36s markers=%-3d impl=%-1s aliases=%s" % (
            f["id"], f["name"][:36], len(f["markers"]), "Y" if f["implemented_in_vgemu"] else "N",
            ",".join(f["aliases"])))
    lines.append("TOTAL families=%d markers=%d" % (len(FAMILIES), sum(len(f["markers"]) for f in FAMILIES)))
    return "\n".join(lines) + "\n"
# --- selftest: synthesize fixtures for every rule ---------------------------
def _touch(root, rel):
    p = os.path.join(root, *rel.replace("\\", "/").split("/"))
    os.makedirs(os.path.dirname(p), exist_ok=True) if os.path.dirname(p) else None
    if not os.path.exists(p):
        with open(p, "wb"):
            pass
    return p


def _write(root, rel, data, append=False):
    p = os.path.join(root, *rel.replace("\\", "/").split("/"))
    if os.path.dirname(p):
        os.makedirs(os.path.dirname(p), exist_ok=True)
    with open(p, "ab" if append else "wb") as f:
        f.write(data)
    return p


def _pick_name(flt, fid, idx):
    names = flt.get("names") or []
    exts = flt.get("exts") or []
    if names:
        return names[0]
    ext = exts[0] if exts else ".bin"
    return "fixture_%s_%d%s" % (fid.replace("-", "_"), idx, ext)


def _synth_custom(root, fn):
    if fn == "fvp_hcb":
        desc = 5
        block = bytearray(21)
        block[0:4] = struct.pack("<I", 4)
        block[8] = 0
        block[10] = 3
        block[11:14] = b"abc"
        block[14] = 0
        block[15:17] = struct.pack("<H", 1)
        block[17] = 0
        block[18] = 2
        block[19] = ord("a")
        block[20] = 0
        data = struct.pack("<I", desc) + b"\0" + bytes(block)
        _write(root, "fixture_fvp.hcb", data)
    elif fn == "adv32_mes":
        data = struct.pack("<II", 1, 3) + b"\0\0" + struct.pack("<H", 0x9E97) + b"\0" + b"\0"
        _write(root, "AdvData/MES/start.mes", data)
    elif fn == "escude_arc":
        _write(root, "fixture_escude_0.bin", b"ESC-ARC1" + b"\0" * 32)
    elif fn == "system3_dat":
        _write(root, "ACG.dat", bytes(1024))
        _write(root, "ADISK.dat", bytes(1024))
        _write(root, "BCG.dat", bytes(1024))
    elif fn == "system3_ini":
        _write(root, "system3.ini", b"[config]\r\ngame = fixture\r\n")
    elif fn == "system3_sleep":
        _write(root, "ASLEEP_A.DAT",
               b"This is save data for System3  Union [Win9x/NT40/2000/XP/CE] For NACT/ADV system\0\0")
    elif fn == "entis_container":
        # mirrors the documented minimal valid 'Enti' container (size 0x100, seg 0xC0, region 0x40)
        size = 0x100
        data = bytearray(size)
        data[0:8] = b"Entis\x1a\0\0"
        tag = b"Cotopha Image file"
        data[0x10:0x10 + len(tag)] = tag
        data[0x40:0x48] = b"image   "
        struct.pack_into("<I", data, 0x38, size - 0x40)
        struct.pack_into("<Q", data, 0x48, 0x40)
        _write(root, "fixture_entisgls.csx", bytes(data))
    elif fn == "nexas_pac":
        # mirrors the documented minimal valid PAC (len 80, count 1, rec 0x20, payload 56+4)
        data = bytearray(80)
        data[0:4] = b"PAC\0"
        struct.pack_into("<I", data, 4, 1)
        struct.pack_into("<I", data, 8, 0)
        data[12:18] = b"script"
        struct.pack_into("<I", data, 44, 56)
        struct.pack_into("<I", data, 48, 4)
        struct.pack_into("<I", data, 52, 4)
        _write(root, "fixture_nexas.pac", bytes(data))
    elif fn == "nexas_tpf":
        _write(root, "fixture_nexas_tpf.tpf", b"TPF\x00" + bytes(60))
    elif fn == "swf_header":
        size = 24
        _write(root, "fixture_flash.swf", b"FWS" + bytes([10]) + struct.pack("<I", size) + bytes(size - 8))
    elif fn in ("nitro_npa", "nitro_npa_nss", "nitro_npa_system"):
        # minimal valid NPA: total=1, files=1, folders=0, dir_size=26 (entry 'a.txt': 4+5+17), payload 4B
        hdr = bytearray(41)
        hdr[0:4] = b"NPA\x01"
        struct.pack_into("<I", hdr, 17, 1)
        struct.pack_into("<I", hdr, 21, 0)
        struct.pack_into("<I", hdr, 25, 1)
        struct.pack_into("<I", hdr, 37, 26)
        entry = struct.pack("<I", 5) + b"a.txt" + bytes([0]) + struct.pack("<IIII", 0, 0, 4, 4)
        data = bytes(hdr) + entry + b"DATA"
        if fn == "nitro_npa_nss":
            _write(root, "nss.npa", data)
        elif fn == "nitro_npa_system":
            _write(root, "system.npa", data)
        else:
            _write(root, "fixture_nitro.npa", data)
    elif fn == "nitro_npk":
        # minimal valid NPK2: count=1 @0x18, encrypted index_size=16 @0x1C, 0x20+16 == size
        data = bytearray(0x30)
        data[0:4] = b"NPK2"
        struct.pack_into("<I", data, 0x18, 1)
        struct.pack_into("<I", data, 0x1C, 16)
        _write(root, "fixture_npk.npk", bytes(data))
    elif fn == "mpk_archive":
        # minimal valid MPK (layout validated on real STEINS;GATE samples): count=1, table @0x48
        # (0x100), payload at 0x148 (4 bytes), name 'a.cg'
        data = bytearray(0x14C)
        data[0:4] = b"MPK\0"
        struct.pack_into("<I", data, 8, 1)
        struct.pack_into("<qII", data, 0x48, 0x148, 4, 0)
        struct.pack_into("<I", data, 0x48 + 0x10, 4)
        data[0x48 + 0x18:0x48 + 0x18 + 5] = b"a.cg\0"
        data[0x148:0x14C] = b"DATA"
        _write(root, "fixture_mages.mpk", bytes(data))


def synth_marker(root, m, fid, idx):
    t = m["type"]
    if t == "file":
        _touch(root, m["name"])
    elif t == "path":
        _touch(root, m["rel"])
    elif t == "dir":
        os.makedirs(os.path.join(root, m["name"]), exist_ok=True)
    elif t == "pair":
        for f in m["files"]:
            _touch(root, f)
    elif t == "ext":
        for i in range(m.get("min", 1)):
            _write(root, "fixture_%s_%d_%d%s" % (fid.replace("-", "_"), idx, i, m["exts"][0]), b"\0")
    elif t == "magic":
        name = _pick_name(m["filter"], fid, idx)
        pat = _as_bytes(m["bytes"][0] if isinstance(m["bytes"], (list, tuple)) else m["bytes"])
        off = m["offset"]
        data = bytearray(max(off + len(pat), 64))
        data[off:off + len(pat)] = pat
        _write(root, name, bytes(data))
    elif t == "magic_tail":
        name = _pick_name(m["filter"], fid, idx)
        pat = _as_bytes(m["bytes"][0] if isinstance(m["bytes"], (list, tuple)) else m["bytes"])
        size = 256
        data = bytearray(size)
        pos = size + m["from_end"]
        data[pos:pos + len(pat)] = pat
        _write(root, name, bytes(data))
    elif t == "content":
        pat = m["contains"][0] if isinstance(m["contains"], (list, tuple)) else m["contains"]
        _write(root, m["name"], _as_bytes(pat), append=True)
    elif t == "exe_contains":
        pat = _as_bytes(m["patterns"][0])
        _write(root, "fixture_%s_%d.exe" % (fid.replace("-", "_"), idx), b"MZ\0\0" + pat + b"\0" * 16)
    elif t == "custom":
        _synth_custom(root, m["fn"])


def run_selftest(verbose=True):
    tested = 0
    passed = 0
    failed = []
    markerless = []
    total_markers = 0
    for f in FAMILIES:
        total_markers += len(f["markers"])
        if not f["markers"]:
            markerless.append(f["id"])
            continue
        tested += 1
        tmp = tempfile.mkdtemp(prefix="vgdet_")
        try:
            for idx, m in enumerate(f["markers"]):
                synth_marker(tmp, m, f["id"], idx)
            hits, _ = evaluate_dir(tmp, FAMILIES, ReadCaches())
            hit = next((h for h in hits if h["id"] == f["id"]), None)
            if hit:
                passed += 1
                if verbose:
                    print("SELFTEST OK   %-20s conf=%-6s score=%-2d ev=%d" % (
                        f["id"], hit["confidence"], hit["score"], len(hit["evidence"])))
            else:
                got = ",".join(h["id"] for h in hits)
                failed.append((f["id"], "fixture did not match (other hits: %s)" % (got or "-")))
                if verbose:
                    print("SELFTEST FAIL %-20s" % f["id"])
        finally:
            shutil.rmtree(tmp, ignore_errors=True)
    neg_tmp = tempfile.mkdtemp(prefix="vgdet_neg_")
    try:
        neg_hits, _ = evaluate_dir(neg_tmp, FAMILIES, ReadCaches())
        neg_ok = len(neg_hits) == 0
    finally:
        shutil.rmtree(neg_tmp, ignore_errors=True)
    if not neg_ok:
        failed.append(("__negative_empty_dir__", "empty dir produced hits: " + ",".join(h["id"] for h in neg_hits)))
    print("SELFTEST families_total=%d tested=%d passed=%d failed=%d markerless=%d markers=%d negative_empty_ok=%s"
          % (len(FAMILIES), tested, passed, len(failed), len(markerless), total_markers, neg_ok))
    for fid, why in failed:
        print("SELFTEST DETAIL %s: %s" % (fid, why))
    print("SELFTEST_RC=%d" % (0 if not failed else 1))
    return 0 if not failed else 1
# --- CLI ---------------------------------------------------------------------
def _label_for_root(root):
    s = root.replace("\\", "/").rstrip("/")
    s = os.path.basename(s) if s else "root"
    return re.sub(r"[^A-Za-z0-9_.-]+", "_", s) or "root"


def main(argv=None):
    ap = argparse.ArgumentParser(description="VGEmu/Moonreel engine-family detection hints (read-only)")
    ap.add_argument("--list-families", action="store_true", help="print all family rules and exit")
    ap.add_argument("--selftest", action="store_true", help="synthetic fixture test for every rule")
    ap.add_argument("--scan", nargs="+", metavar="ROOT", help="scan top-level directories of a drive/root")
    ap.add_argument("--out", metavar="FILE_OR_DIR", help="output JSON path (single root) or directory")
    ap.add_argument("--max-depth", type=int, default=DEFAULT_MAX_DEPTH)
    ap.add_argument("--quiet", action="store_true")
    args = ap.parse_args(argv)
    if args.list_families:
        sys.stdout.write(family_listing())
        return 0
    if args.selftest:
        return run_selftest(verbose=not args.quiet)
    if not args.scan:
        ap.print_help()
        return 2
    rc = 0
    for root in args.scan:
        res = scan_root(root, FAMILIES, max_depth=args.max_depth, progress=not args.quiet)
        text = format_summary(res)
        sys.stdout.write(text)
        if args.out:
            outp = args.out
            if len(args.scan) > 1 or os.path.isdir(outp):
                os.makedirs(outp, exist_ok=True)
                outp = os.path.join(outp, "scan_%s.json" % _label_for_root(root))
            else:
                od = os.path.dirname(os.path.abspath(outp))
                if od:
                    os.makedirs(od, exist_ok=True)
            with open(outp, "w", encoding="utf-8", newline="\n") as f:
                json.dump(res, f, ensure_ascii=False, indent=1)
                f.write("\n")
            print("WROTE %s (%d bytes)" % (outp, os.path.getsize(outp)))
        if res.get("errors"):
            rc = 1
    return rc


if __name__ == "__main__":
    sys.exit(main())
