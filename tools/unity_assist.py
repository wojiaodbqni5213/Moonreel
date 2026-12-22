#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""unity_assist.py -- read-only Unity asset/text assist for Moonreel (R9 E-08).

This is an auxiliary inspection/extraction tool, NOT an engine. It never writes
into the game directory, never executes game binaries and only opens files 'rb'.

Samples:
  D:/シロ.クロ      Unity 6000 (IL2CPP, GameAssembly.dll) + custom "@ARCH000"
                    container (Archives/*.arc = concatenated UnityFS bundles)
                    + trans/*.lua (UTF-16LE translated scripts, Lua DSL).
  D:/czbf/...       Unity 2018/2021 (Mono, Managed/) with encrypted *.dat
                    resource archives (Aokana) + data.unity3d (UnityFS).

Subcommands:
  scan <game_dir> [--out-json PATH]
      Detect runtime (IL2CPP/Mono), Unity version (from data.unity3d/game_Data
      globalgamemanagers heuristic), count trans/*.lua dialogue, inspect
      Archives/*.arc (@ARCH000 / UnityFS count, trailing .bytes names).
  lua <trans_dir> [--out-tsv PATH]
      Extract speaker/text pairs from UTF-16LE *.lua (setname/text calls).
  aokana <game_dir>
      Report UnityFS data files and encrypted *.dat assets (read-only; .dat
      payloads are encrypted with a per-title key and are NOT decoded here).

License: original code (MIT-compatible project internal). No GPL code used.
"""
import argparse
import collections
import json
import os
import re
import struct
import sys


def open_rb(path):
    return open(path, "rb")


def decode_lua_bytes(raw):
    if raw[:2] == b"\xff\xfe":
        return raw[2:].decode("utf-16-le", "replace")
    if raw[:2] == b"\xfe\xff":
        return raw[2:].decode("utf-16-be", "replace")
    try:
        return raw.decode("utf-8-sig")
    except UnicodeDecodeError:
        return raw.decode("cp932", "replace")


CALL_RE = re.compile(r'^\s*(setname|text|playVoice|playBgm|set|setEx|repeEx|fade|wait|playSe|bgm)\s*\((.*)\)\s*$')
STR_RE = re.compile(r'"((?:[^"\\]|\\.)*)"')


def parse_lua_text(text):
    """Return (speaker, utterance, stats) for a trans/*.lua script."""
    stats = collections.Counter()
    out = []
    speaker = ""
    for line in text.splitlines():
        m = CALL_RE.match(line)
        if not m:
            continue
        fn, arg = m.group(1), m.group(2)
        stats[fn] += 1
        ss = STR_RE.findall(arg)
        if fn == "setname" and ss:
            speaker = ss[0]
            stats["speakers_" + speaker] += 1
        elif fn == "text":
            val = ss[0] if ss else arg.strip()
            val = val.replace("\\n", "\n")
            out.append((speaker, val))
            stats["text_lines"] += 1
            stats["text_chars"] += len(val)
        elif fn in ("playVoice", "playSe", "bgm", "playBgm") and ss:
            stats["audio_refs"] += 1
    return out, stats


def inspect_arch(path, max_scan_bytes=None):
    """Stream-scan an @ARCH000 container for UnityFS signatures + .bytes names."""
    size = os.path.getsize(path)
    with open_rb(path) as f:
        head = f.read(8)
        is_arch = head[:4] == b"@ARC"
        f.seek(0)
        chunk = 1 << 20
        overlap = 16
        pos = 0
        count = 0
        first = []
        prev = b""
        limit = size if max_scan_bytes is None else min(size, max_scan_bytes)
        while pos < limit:
            data = f.read(min(chunk, limit - pos))
            if not data:
                break
            buf = prev + data
            start = 0
            while True:
                i = buf.find(b"UnityFS", start)
                if i < 0:
                    break
                off = pos - len(prev) + i
                count += 1
                if len(first) < 8:
                    first.append(off)
                start = i + 1
            prev = buf[-overlap:]
            pos += len(data)
        # trailing index region: collect *.bytes names from last 4 MiB
        tail_start = max(0, size - 4 * 1024 * 1024)
        f.seek(tail_start)
        tail = f.read()
        names = re.findall(rb"[A-Za-z0-9_\-/]+\.bytes", tail)
        uniq = []
        seen = set()
        for n in names:
            s = n.decode("latin1")
            if s not in seen:
                seen.add(s)
                uniq.append(s)
    return {
        "path": path,
        "size": size,
        "magic": head.decode("latin1"),
        "is_arch000": is_arch,
        "unityfs_bundles": count,
        "first_bundle_offsets": first,
        "bytes_names_in_tail": len(uniq),
        "bytes_name_sample": uniq[:10],
    }


def scan_game(root, out_json=None):
    res = {"root": root, "files": {}, "trans": {}, "archives": []}
    entries = []
    for dp, dns, fns in os.walk(root):
        # skip huge game data dirs for listing speed
        dns[:] = [d for d in dns if d not in ("存档", "Save", "SaveData", "SteamEmu")]
        for fn in fns:
            entries.append(os.path.join(dp, fn))
    for path in entries:
        low = path.lower()
        if low.endswith("gameassembly.dll"):
            res["runtime"] = "IL2CPP"
        if "monobleedingedge" in low or os.sep + "managed" + os.sep in low:
            res.setdefault("runtime", "Mono") if "runtime" not in res else None
            res["managed_clr"] = True
        if low.endswith("data.unity3d"):
            with open_rb(path) as f:
                b = f.read(64)
            res["data_unity3d"] = {"path": path, "header": b[:48].decode("latin1", "replace")}
        if low.endswith(".exe") and os.path.dirname(path) == root:
            res["files"].setdefault("exe", []).append(os.path.basename(path))
    if "runtime" not in res:
        res["runtime"] = "Mono" if res.get("managed_clr") else "unknown"
    # trans/*.lua
    trans_dir = os.path.join(root, "trans")
    if os.path.isdir(trans_dir):
        agg = collections.Counter()
        files = []
        for fn in sorted(os.listdir(trans_dir)):
            if not fn.lower().endswith(".lua"):
                continue
            p = os.path.join(trans_dir, fn)
            with open_rb(p) as f:
                raw = f.read()
            text = decode_lua_bytes(raw)
            lines, st = parse_lua_text(text)
            files.append({"file": fn, "bytes": len(raw), "utf16": raw[:2] in (b"\xff\xfe", b"\xfe\xff"),
                          "text_lines": st["text_lines"], "text_chars": st["text_chars"],
                          "setname": st["setname"], "audio_refs": st["audio_refs"]})
            for k in ("text_lines", "text_chars", "setname", "audio_refs"):
                agg[k] += st[k]
            for k, v in st.items():
                if k.startswith("speakers_"):
                    agg[k] += v
        res["trans"] = {"dir": trans_dir, "files": len(files), "total_text_lines": agg["text_lines"],
                        "total_text_chars": agg["text_chars"], "total_setname": agg["setname"],
                        "total_audio_refs": agg["audio_refs"],
                        "speakers": len([k for k in agg if k.startswith("speakers_")]),
                        "detail": files[:40]}
    # Archives/*.arc
    arch_dir = os.path.join(root, "Archives")
    if os.path.isdir(arch_dir):
        for fn in sorted(os.listdir(arch_dir)):
            if fn.lower().endswith(".arc"):
                res["archives"].append(inspect_arch(os.path.join(arch_dir, fn)))
    # Aokana-style encrypted .dat inventory
    dats = []
    for path in entries:
        if path.lower().endswith(".dat") and os.path.dirname(path) != root:
            try:
                sz = os.path.getsize(path)
            except OSError:
                continue
            with open_rb(path) as f:
                b = f.read(8)
            dats.append({"name": os.path.basename(path), "size": sz, "magic": b.hex(),
                         "looks_encrypted": not (b[:4] in (b"Unity", b"PK\x03\x04") or b[:4] == b"\x00\x00\x00\x00")})
    if dats:
        res["encrypted_dat"] = dats
    if out_json:
        with open(out_json, "w", encoding="utf-8") as fo:
            json.dump(res, fo, ensure_ascii=False, indent=1)
    return res


def cmd_scan(args):
    res = scan_game(args.game_dir, args.out_json)
    print("ROOT", res["root"])
    print("RUNTIME", res["runtime"])
    if "data_unity3d" in res:
        print("UNITYFS", res["data_unity3d"]["header"][:40].replace("\x00", "|"))
    if res.get("trans"):
        t = res["trans"]
        print("TRANS files=%d text_lines=%d text_chars=%d setname=%d speakers=%d audio_refs=%d" % (
            t["files"], t["total_text_lines"], t["total_text_chars"], t["total_setname"], t["speakers"], t["total_audio_refs"]))
        for d in t["detail"][:10]:
            print("  %s bytes=%d utf16=%s text=%d chars=%d" % (d["file"], d["bytes"], d["utf16"], d["text_lines"], d["text_chars"]))
    for a in res["archives"]:
        print("ARCH %s size=%d arch000=%s unityfs=%d bytes_names_tail=%d sample=%s" % (
            os.path.basename(a["path"]), a["size"], a["is_arch000"], a["unityfs_bundles"], a["bytes_names_in_tail"], a["bytes_name_sample"][:4]))
    if res.get("encrypted_dat"):
        print("ENCRYPTED_DAT count=%d" % len(res["encrypted_dat"]))
        for d in res["encrypted_dat"][:12]:
            print("  %s size=%d magic=%s encrypted=%s" % (d["name"], d["size"], d["magic"], d["looks_encrypted"]))
    return 0


def cmd_lua(args):
    rows = []
    total_chars = 0
    for fn in sorted(os.listdir(args.trans_dir)):
        if not fn.lower().endswith(".lua"):
            continue
        with open_rb(os.path.join(args.trans_dir, fn)) as f:
            text = decode_lua_bytes(f.read())
        lines, _ = parse_lua_text(text)
        for spk, val in lines:
            rows.append((fn, spk, val))
            total_chars += len(val)
    print("LUA scripts_ok rows=%d chars=%d" % (len(rows), total_chars))
    for r in rows[:5]:
        print("  %s | %s | %s" % (r[0], r[1], r[2][:40]))
    if args.out_tsv:
        with open(args.out_tsv, "w", encoding="utf-8", newline="") as fo:
            fo.write("file\tspeaker\ttext\n")
            for r in rows:
                fo.write("%s\t%s\t%s\n" % (r[0], r[1], r[2].replace("\t", " ").replace("\n", " ")))
    return 0


def cmd_aokana(args):
    root = args.game_dir
    print("AOKANA_ROOT", root)
    for dp, dns, fns in os.walk(root):
        if dp.count(os.sep) - root.count(os.sep) > 1:
            dns[:] = []
        for fn in fns:
            p = os.path.join(dp, fn)
            low = fn.lower()
            if low.endswith(".dat") or low in ("data.unity3d", "app.info"):
                try:
                    sz = os.path.getsize(p)
                    with open_rb(p) as f:
                        b = f.read(16)
                except OSError:
                    continue
                kind = "UnityFS" if b[:7] == b"UnityFS" else ("encrypted/unknown" if low.endswith(".dat") else "text/other")
                print("  %-28s %12d %-18s %s" % (fn, sz, kind, b[:8].hex()))
    return 0


def main(argv=None):
    ap = argparse.ArgumentParser(description="Moonreel Unity asset/text assist (read-only)")
    sub = ap.add_subparsers(dest="cmd", required=True)
    p1 = sub.add_parser("scan")
    p1.add_argument("game_dir")
    p1.add_argument("--out-json")
    p1.set_defaults(func=cmd_scan)
    p2 = sub.add_parser("lua")
    p2.add_argument("trans_dir")
    p2.add_argument("--out-tsv")
    p2.set_defaults(func=cmd_lua)
    p3 = sub.add_parser("aokana")
    p3.add_argument("game_dir")
    p3.set_defaults(func=cmd_aokana)
    args = ap.parse_args(argv)
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
