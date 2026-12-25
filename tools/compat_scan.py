#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
compat_scan.py -- VGEmu R7-13 readonly compatibility diagnostics.

READ-ONLY GUARANTEE
  * Opens every scanned file with mode "rb" and never writes to the scanned roots.
  * Never executes, loads, maps, patches or creates any file under the scanned roots.
  * Only PE headers / section table / data directories / import tables / version
    resource strings / capped byte samples of section data are read, plus directory
    listings of sibling files (names + extension counts).
  * Output files are only written to explicit --out-json / --out-md paths.

Usage (Git Bash):
  py tools/compat_scan.py D:/ --out-json G:/VGEmuTmp/compat7/compat_scan.json \
      --out-md G:/VGEmuTmp/compat7/protected_readonly.md
  py tools/compat_scan.py D:/ E:/ --max-depth 4 --key-dlls
  py tools/compat_scan.py --selftest      # 合成 PE fixture 自测（不读真实样本）

Schema: vgemu.compat_scan/1  (stdlib only; Python >= 3.8)
Changelog:
  1.1.0  Enigma 新变体指纹扩展：TAGGANT(Enigma Protector) 节 + 任意随机/标点 loader 节
         （如 `.???`；样本 AdvHD_虜ノ雫gpt.exe / 秋色恋華.exe）；新增 `--selftest`。
"""
import argparse
import datetime
import hashlib
import json
import math
import os
import re
import shutil
import struct
import sys
import tempfile
from collections import Counter

TOOL_VERSION = "1.1.0"
SCHEMA = "vgemu.compat_scan/1"

SKIP_DIRS = {"$RECYCLE.BIN", "System Volume Information", "__MACOSX", "$Recycle.Bin", "Config.Msi"}

MACHINES = {
    0x014C: "x86", 0x8664: "x64", 0xAA64: "arm64", 0x01C0: "arm", 0x01C4: "armnt",
    0x0200: "ia64", 0x5032: "riscv32", 0x5064: "riscv64", 0x5128: "riscv128",
    0x6232: "loongarch32", 0x6264: "loongarch64", 0x0EBC: "efi-bytecode",
}
SUBSYSTEMS = {1: "native", 2: "windows-gui", 3: "windows-cui", 5: "os2-cui", 7: "posix-cui",
              9: "windows-ce", 10: "efi-app", 11: "efi-boot", 12: "efi-rom", 13: "xbox", 14: "windows-boot"}

# section-name fingerprints -> (family, label, confidence)
PACKER_SECTIONS = [
    ((".enigma1", ".enigma2", ".enigma"), "Enigma", "Enigma Protector", "high"),
    ((".vmp0", ".vmp1", ".vmp2", ".vmp3", ".vmp"), "VMProtect", "VMProtect", "high"),
    (("upx0", "upx1", "upx2"), "UPX", "UPX", "high"),
    ((".adata",), "adata", ".adata (未识别/非标准节；常见于 ASPack 系或自研保护，未断言)", "low"),
    ((".aspack", ".asdata"), "ASPack", "ASPack", "medium"),
    ((".themida", ".winlice", ".winlicense"), "Themida", "Themida/WinLicense", "high"),
    ((".obsidium",), "Obsidium", "Obsidium", "high"),
    ((".nsp0", ".nsp1"), "NsPack", "NsPack", "medium"),
    ((".mpress1", ".mpress2"), "MPRESS", "MPRESS", "medium"),
    ((".petite",), "Petite", "Petite", "medium"),
    ((".perplex",), "Perplex", "Perplex", "medium"),
    ((".ccg",), "CCG", "CCG", "medium"),
    ((".y0da", ".yP"), "yoda", "yoda's crypter/protector", "medium"),
    ((".packed", ".pklstb"), "packed", "generic packed section", "low"),
    ((".enigma",), "Enigma", "Enigma Protector", "high"),
]
PACKER_ORDER = ["Enigma", "VMProtect", "UPX", "Themida", "ASPack", "adata", "Obsidium", "NsPack",
                "MPRESS", "Petite", "Perplex", "CCG", "yoda", "packed"]
KNOWN_SECTION_NAMES = {".text", ".rdata", ".data", ".rsrc", ".reloc", ".tls", ".bss", ".idata", ".edata",
                       ".pdata", ".xdata", ".gfids", ".didat", ".rdata$", ".code", ".rdata", ".textbss",
                       ".00cfg", ".sdata", ".stab", ".stabstr", ".ctors", ".dtors", ".CRT", ".debug",
                       ".enigma1", ".enigma2", ".enigma", ".vmp0", ".vmp1", ".vmp2", ".vmp3", ".vmp",
                       "upx0", "upx1", "upx2", ".adata", ".aspack", ".asdata", ".themida", ".winlice",
                       ".obsidium", ".nsp0", ".nsp1", ".mpress1", ".mpress2", ".petite", ".perplex",
                       ".ccg", ".y0da", ".yp", ".packed", ".pklstb", "_rdata", ".ndata", ".reloc"}

BYPASS_PLANS = {
    "Enigma": {
        "verdict": "可绕过（用户本机授权）",
        "methods": [
            "静态: 定位 .enigma1/.enigma2 节与入口跳转，运行时脱壳到 OEP 后 dump + 重建 IAT（x64: Scylla/PE-sieve 类思路）",
            "动态: 调试器加载→壳初始化完成后 dump 进程镜像；或 hook 壳的 VirtualProtect/解密回调",
            "数据层: 汉化壳 exe 通常只是原 exe 的加密容器；VGEmu 原生引擎只读数据文件即可，无需运行壳 exe",
            "注入: 已授权可直接改写/重打包 PE（追加/替换节、改入口、打补丁字节）",
        ],
    },
    "VMProtect": {
        "verdict": "可绕过（用户本机授权）",
        "methods": [
            "运行时: 壳解压/解密原映像到内存后再 dump（OEP 处或首次进入虚拟化保护段之前），重建 IAT",
            "静态+动态: .vmp0/.vmp1/.vmp2 为压缩原映像+VM 字节码；只对需要的校验/入口点做 API hook/返回值补丁",
            "数据层: 优先使用未保护本体 exe 或直接解析数据文件；受保护 exe 仅按需执行/改写",
            "注入: 已授权可写内存补丁/改 PE（导入表重定向、入口 stub）",
        ],
    },
    "UPX": {
        "verdict": "可绕过（用户本机授权）",
        "methods": [
            "独立工具: 官方 UPX（GPL-2.0+exception，仅作独立命令行工具评估/使用，不链入 VGEmu）执行 upx -d 脱壳",
            "自研: UPX 节布局 UPX0/UPX1 + UPX! 标记，NRV2E/NRV2D/LZMA 解压 + 原始节重建；或运行时 OEP dump",
            "注入: 已授权可直接改写/重打包 PE",
        ],
    },
    "adata": {
        "verdict": "可绕过（用户本机授权；该节不等于已知壳，需逐样本确认）",
        "methods": [
            ".adata 仅作特征标注不直接断言为壳：先核对入口点/导入表/节熵判断是保护壳、自研 dump 节还是链接器产物",
            "若为壳: 同 Enigma/通用流程运行时 OEP dump；若是 krkr/Siglus 等正常工程的附加节: 直接按原引擎数据层处理",
            "已授权可执行/改写 PE 做验证性运行与补丁",
        ],
    },
}
GENERIC_BYPASS = {
    "verdict": "可绕过（用户本机授权）",
    "methods": ["核对节/入口/导入后按同族壳处理；运行时 dump 或独立脱壳工具；已授权可改写 PE"],
}

# API / engine string markers scanned in capped section samples of the EXE itself
API_STRINGS = {
    "D3D3/5/7": [b"DirectDrawCreate", b"ddraw.dll"],
    "D3D8": [b"Direct3DCreate8"],
    "D3D9": [b"Direct3DCreate9", b"d3d9.dll"],
    "D3D10": [b"D3D10CreateDevice", b"d3d10.dll", b"d3d10_1.dll"],
    "D3D11": [b"D3D11CreateDevice", b"d3d11.dll"],
    "D3D12": [b"D3D12CreateDevice", b"D3D12Core.dll", b"d3d12.dll"],
    "DXGI": [b"CreateDXGIFactory"],
    "OpenGL": [b"wglCreateContext", b"opengl32.dll", b"wglGetProcAddress"],
    "GLES/EGL": [b"eglInitialize", b"eglCreateContext", b"libGLESv2", b"libEGL"],
    "Vulkan": [b"vkCreateInstance", b"vulkan-1.dll"],
    "GDI": [b"CreateDIBSection", b"StretchDIBits"],
    "Direct2D": [b"D2D1CreateFactory", b"d2d1.dll"],
    "D3DX": [b"d3dx9_", b"d3dx10_", b"d3dx11_"],
    "D3DCompiler": [b"d3dcompiler_"],
    "DirectShow": [b"quartz.dll", b"ICreateDevEnum"],
    "DirectSound": [b"dsound.dll"],
    "XAudio2": [b"xaudio2_", b"XAudio2Create"],
    "DirectInput": [b"dinput8.dll", b"dinput.dll"],
    "XInput": [b"xinput1_"],
}
IMPORT_DLL_TO_API = [
    ("d3d8.dll", "D3D8"), ("d3d9.dll", "D3D9"), ("d3d10.dll", "D3D10"), ("d3d10_1.dll", "D3D10"),
    ("d3d11.dll", "D3D11"), ("d3d12.dll", "D3D12"), ("dxgi.dll", "DXGI"), ("ddraw.dll", "D3D3/5/7"),
    ("d3d.dll", "D3D3/5/7"), ("opengl32.dll", "OpenGL"), ("libegl.dll", "GLES/EGL"),
    ("libglesv2.dll", "GLES/EGL"), ("vulkan-1.dll", "Vulkan"), ("gdi32.dll", "GDI"),
    ("d2d1.dll", "Direct2D"), ("dsound.dll", "DirectSound"), ("dinput8.dll", "DirectInput"),
    ("dinput.dll", "DirectInput"), ("xinput1_3.dll", "XInput"), ("xinput1_4.dll", "XInput"),
    ("xinput9_1_0.dll", "XInput"), ("xaudio2_7.dll", "XAudio2"), ("xaudio2_8.dll", "XAudio2"),
    ("xaudio2_9.dll", "XAudio2"), ("d3dcompiler_47.dll", "D3DCompiler"), ("quartz.dll", "DirectShow"),
    ("unityplayer.dll", "UnityPlayer"), ("mono.dll", "Mono"), ("mono-2.0-bdwgc.dll", "Mono"),
]
ENGINE_STRINGS = {
    "Unity": [b"UnityPlayer", b"UnityEngine"],
    "Ren'Py": [b"Ren'Py", b"renpy"],
    "QLIE": [b"QLIE", b"IMOSURU", b"ImoScripter"],
    "krkr/TVP": [b"TVP(KIRIKIRI)", b"Kirikiri", b"krkrz"],
    "Siglus": [b"SiglusEngine", b"Siglus"],
    "Yu-Ris": [b"YuRis", b"YPF"],
    "AdvHD": [b"AdvHD", b"AdvPlayer"],
    "Artemis": [b"Artemis"],
    "CatSystem2": [b"CatSystem"],
    "System4": [b"System4", b"SYS4"],
    "System35": [b"System35", b"sys35"],
    "Majiro": [b"Majiro"],
    "NScripter/ONScripter": [b"ONScripter", b"NScripter"],
    "Tyrano": [b"TyranoScript", b"Tyrano"],
    "LiveMaker": [b"LiveMaker"],
    "RPG Maker": [b"RGSS", b"RPGMaker"],
}

KEY_DLL_EXACT = {
    "unityplayer.dll", "unityplayer_.dll", "gameassembly.dll", "baselib.dll", "mono.dll",
    "mono-2.0-bdwgc.dll", "d3d12core.dll", "dxgi.dll", "d3d11.dll", "d3d10.dll", "d3d10_1.dll",
    "d3d9.dll", "d3d8.dll", "ddraw.dll", "opengl32.dll", "libegl.dll", "libglesv2.dll",
    "vulkan-1.dll", "sdl2.dll", "sdl3.dll", "lua5.1.dll", "lua51.dll", "lua53.dll", "hook.dll",
    "d2d1.dll", "theoralib.dll", "wuvorbis.dll", "systeminfo.dll", "bass.dll", "fmodex.dll",
    "fmodex64.dll", "fmod.dll", "openal32.dll", "nnnconfig2.exe", "doko_iku_cn.dll",
}
KEY_DLL_PREFIX = ("d3dcompiler_", "d3dx9_", "d3dx10_", "d3dx11_", "steam_api", "steamemu",
                  "xaudio2_", "xinput", "sdl2", "sdl3", "lua5", "fmod", "fmodex", "bass")

# Engine hints from directory layout (files/dirs present in the EXE's own directory tree)
RENPY_HINT_RE = re.compile(r"^(renpy.*|\.rpa|\.rpyc|libegl\.dll|libglesv2\.dll)$", re.I)

# Known-protected samples on D:/ that must be classified consistently (hit check)
KNOWN_PROTECTED = [
    # (basename glob, expected packer family, note)
    ("red_cherishJF1.0机翻.exe", "Enigma", "RE:D Cherish! 机翻 exe"),
    ("SPIRAL_cn.exe", "Enigma", "SPIRAL！！ 汉化 exe"),
    ("kakehana_CrackGPT3.5机翻1.3.exe", "Enigma", "刹那 机翻 exe"),
    ("在月之彼岸邂逅.exe", "Enigma", "在月之彼岸邂逅 汉化/机翻 exe"),
    ("幼女汽水.exe", "Enigma", "少女波子汽水 汉化 exe"),
    ("haison2_ai.exe", "Enigma", "廃村少女 弐 AI 翻译 exe"),
    ("月彼SSR汉化补丁.exe", "Enigma", "SiglusEngine 月彼 SSR 汉化补丁"),
    ("AdvHD_虜ノ雫gpt.exe", "Enigma", "虜ノ雫 AdvHD GPT 汉化 exe（Enigma 新变体：.??? loader + TAGGANT）"),
    ("银色遥远V5（简体中文大陆专用）.exe", "VMProtect", "银色遥远 CN exe"),
    ("SaDisticBlooD_chs.0110.exe", "VMProtect", "狂之血 汉化 exe"),
    ("protect.exe", "UPX", "Guilty 系 protect.exe"),
    ("ATRI-MyDearMoments-.exe", "adata", "ATRI exe (.adata 待识别节)"),
    ("kamikimi_ex_chs.exe", "adata", "献给神明般的你 EX exe (.adata)"),
    ("星相町观光科.exe", "adata", "星相町 exe (.adata)"),
    ("amakatsu.exe", "adata", "甘神 exe (.adata)"),
    ("EnvSetting.exe", "adata", "少女波子汽水 EnvSetting.exe (.adata)"),
]


def _sha256_file(path, cap=None):
    h = hashlib.sha256()
    try:
        with open(path, "rb") as f:
            while True:
                b = f.read(1 << 20)
                if not b:
                    break
                h.update(b)
    except OSError:
        return None
    return h.hexdigest()


def _read_at(f, off, n):
    try:
        f.seek(off)
        return f.read(n)
    except (OSError, OverflowError, ValueError):
        return b""


def _entropy(data):
    if not data:
        return 0.0
    c = Counter(data)
    n = float(len(data))
    e = 0.0
    for v in c.values():
        p = v / n
        e -= p * math.log2(p)
    return round(e, 3)


def _parse_sections(f, sec_off, nsec):
    secs = []
    f.seek(sec_off)
    raw = f.read(min(nsec, 96) * 40)
    for i in range(min(nsec, 96)):
        s = raw[i * 40:(i + 1) * 40]
        if len(s) < 40:
            break
        name_raw = s[:8]
        name = name_raw.split(b"\0", 1)[0].decode("latin1", "replace")
        vsize, va, rsize, rptr = struct.unpack("<IIII", s[8:24])
        chars = struct.unpack("<I", s[36:40])[0]
        secs.append({"name": name, "name_raw_hex": name_raw.hex(), "vsize": vsize, "va": va,
                     "raw_size": rsize, "raw_ptr": rptr, "chars": chars})
    return secs


def _rva_to_off(secs, size_of_headers, rva):
    if rva < size_of_headers:
        return rva
    for s in secs:
        va = s["va"]
        span = max(s["vsize"], s["raw_size"])
        if va <= rva < va + span:
            delta = rva - va
            if delta < s["raw_size"] and s["raw_ptr"]:
                return s["raw_ptr"] + delta
            return None
    return None


def _read_cstr(f, off, maxlen=96):
    if off is None or off <= 0:
        return None
    b = _read_at(f, off, maxlen)
    if not b:
        return None
    z = b.find(b"\0")
    if z >= 0:
        b = b[:z]
    try:
        s = b.decode("ascii")
    except UnicodeDecodeError:
        s = b.decode("latin1", "replace")
    s = "".join(ch if 32 <= ord(ch) < 127 else "?" for ch in s)
    return s or None


def _parse_imports(f, secs, size_of_headers, imp_rva, imp_size):
    out = []
    if not imp_rva or not imp_size:
        return out
    off = _rva_to_off(secs, size_of_headers, imp_rva)
    if off is None:
        return out
    f.seek(off)
    data = f.read(min(imp_size + 20 * 8, 20 * 512))
    for i in range(min(512, len(data) // 20)):
        desc = data[i * 20:(i + 1) * 20]
        if len(desc) < 20:
            break
        oft, ts, fwd, name_rva, ft = struct.unpack("<IIIII", desc)
        if not (oft or ts or fwd or name_rva or ft):
            break
        nm = _read_cstr(f, _rva_to_off(secs, size_of_headers, name_rva), 80)
        if nm and nm not in out:
            out.append(nm)
    return out


def _parse_delay_imports(f, secs, size_of_headers, dir_rva, dir_size):
    out = []
    if not dir_rva or not dir_size:
        return out
    off = _rva_to_off(secs, size_of_headers, dir_rva)
    if off is None:
        return out
    data = _read_at(f, off, min(dir_size + 32, 32 * 128))
    for i in range(min(128, len(data) // 32)):
        d = data[i * 32:(i + 1) * 32]
        if len(d) < 32:
            break
        attrs, name_rva, hmod, iat, int_, bound, unload, ts = struct.unpack("<IIIIIIII", d)
        if not (attrs or name_rva or hmod or iat or int_ or bound or unload or ts):
            break
        if attrs & 1:
            name_off = name_rva  # old-style VA: only valid if imagebase maps low; try direct
        else:
            name_off = _rva_to_off(secs, size_of_headers, name_rva)
        nm = _read_cstr(f, name_off, 80)
        if nm and nm not in out:
            out.append(nm)
    return out


def _utf16z(buf, pos, maxchars=160):
    out = []
    n = len(buf)
    while pos + 1 < n and len(out) < maxchars:
        c = buf[pos] | (buf[pos + 1] << 8)
        if c == 0:
            break
        if c in (9, 10, 13) or 0x20 <= c < 0xD800 or 0xE000 <= c < 0xFFFE:
            out.append(chr(c))
        else:
            return None  # not a text string
        pos += 2
    if not out:
        return None
    return "".join(out).strip() or None


VKEYS = ["CompanyName", "FileDescription", "FileVersion", "InternalName", "LegalCopyright",
         "OriginalFilename", "ProductName", "ProductVersion"]


def _parse_version_info(f, secs):
    rsrc = None
    for s in secs:
        if s["name"].lower() == ".rsrc" and s["raw_ptr"] and s["raw_size"]:
            rsrc = s
            break
    if not rsrc:
        return {}
    buf = _read_at(f, rsrc["raw_ptr"], min(rsrc["raw_size"], 4 << 20))
    if b"V\x00S\x00_\x00V\x00E\x00R\x00S\x00I\x00O\x00N\x00" not in buf:
        return {}
    out = {}
    for k in VKEYS:
        kb = k.encode("utf-16le")
        idx = buf.find(kb)
        if idx < 0:
            continue
        p = idx + len(kb)
        if p + 2 > len(buf):
            continue
        # skip NUL terminator of key, then align to 4
        for cand in range(p + 2, min(p + 10, len(buf) - 1)):
            if (cand & 3) == 0:
                v = _utf16z(buf, cand)
                if v:
                    out[k] = v[:200]
                break
    return out


def _scan_markers(sample, table):
    hits = []
    for name, pats in table.items():
        for p in pats:
            if p in sample:
                hits.append(name)
                break
    return hits


def analyze_pe(path, deep=True, full_hash_cap=16 << 20, section_sample=1 << 20):
    """Return dict with header/section/import/version info. Never executes or writes."""
    try:
        st = os.stat(path)
    except OSError as e:
        return {"error": "stat: %s" % e}
    size = st.st_size
    info = {"path": path.replace("\\", "/"), "size": size, "mtime": int(st.st_mtime)}
    try:
        with open(path, "rb") as f:
            head = f.read(0x1000)
            if len(head) < 0x40 or head[:2] != b"MZ":
                info["error"] = "not MZ"
                return info
            e_lfanew = struct.unpack("<I", head[0x3C:0x40])[0]
            if e_lfanew < 0x40 or e_lfanew > size - 24 or e_lfanew > 0x40000000:
                info["error"] = "bad e_lfanew %#x" % e_lfanew
                return info
            pe = _read_at(f, e_lfanew, 24 + 4096)
            if len(pe) < 24 or pe[:4] != b"PE\0\0":
                info["error"] = "not PE"
                return info
            machine, nsec, tds, _, _, opt_size, chars = struct.unpack("<HHIIIHH", pe[4:24])
            info["machine_hex"] = hex(machine)
            info["arch"] = MACHINES.get(machine, "unknown(%#x)" % machine)
            info["bits"] = 64 if machine in (0x8664, 0xAA64, 0x0200, 0x5064, 0x6264) else 32
            info["timestamp"] = tds
            info["timestamp_iso"] = datetime.datetime.fromtimestamp(tds, datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ") if 0 < tds < 0x80000000 else None
            info["is_dll"] = bool(chars & 0x2000)
            info["large_address_aware"] = bool(chars & 0x0020)
            info["characteristics_hex"] = hex(chars)
            opt = pe[24:24 + min(opt_size, len(pe) - 24)]
            magic = struct.unpack("<H", opt[0:2])[0] if len(opt) >= 2 else 0
            info["optional_magic"] = hex(magic)
            info["pe32plus"] = magic == 0x20B
            subsys = dllchars = ep = imagebase = n_rva = 0
            dirs = []
            if len(opt) >= 70:
                ep, = struct.unpack("<I", opt[16:20])
                subsys, dllchars = struct.unpack("<HH", opt[68:72]) if len(opt) >= 72 else (0, 0)
                info["subsystem"] = SUBSYSTEMS.get(subsys, str(subsys))
                info["dll_characteristics_hex"] = hex(dllchars)
                info["flags"] = {
                    "high_entropy_va": bool(dllchars & 0x20), "dynamic_base": bool(dllchars & 0x40),
                    "nx_compat": bool(dllchars & 0x100), "guard_cf": bool(dllchars & 0x4000),
                    "force_integrity": bool(dllchars & 0x80),
                }
                if magic == 0x20B and len(opt) >= 112:
                    imagebase, = struct.unpack("<Q", opt[24:32])
                    n_rva, = struct.unpack("<I", opt[108:112])
                    ddoff = 112
                elif magic == 0x10B and len(opt) >= 96:
                    imagebase, = struct.unpack("<I", opt[28:32])
                    n_rva, = struct.unpack("<I", opt[92:96])
                    ddoff = 96
                else:
                    ddoff = len(opt)
                n_rva = min(n_rva, 16)
                for i in range(n_rva):
                    if ddoff + i * 8 + 8 <= len(opt):
                        rva, sz = struct.unpack("<II", opt[ddoff + i * 8:ddoff + i * 8 + 8])
                        dirs.append((rva, sz))
            info["entry_rva"] = hex(ep) if ep else None
            info["image_base"] = hex(imagebase)
            info["data_dirs"] = {name: {"rva": hex(dirs[i][0]), "size": dirs[i][1]}
                                 for i, name in enumerate(["export", "import", "resource", "exception",
                                                           "security", "basereloc", "debug", "architecture",
                                                           "globalptr", "tls", "load_config", "bound_import",
                                                           "iat", "delay_import", "clr_runtime", "reserved"])
                                 if i < len(dirs) and (dirs[i][0] or dirs[i][1])}
            info["has_clr"] = len(dirs) > 14 and bool(dirs[14][0] or dirs[14][1])
            info["has_tls"] = len(dirs) > 9 and bool(dirs[9][0] or dirs[9][1])
            info["has_resources"] = len(dirs) > 2 and bool(dirs[2][0] or dirs[2][1])
            info["has_cert"] = len(dirs) > 4 and bool(dirs[4][1])
            info["has_exports"] = len(dirs) > 0 and bool(dirs[0][0])
            sec_off = e_lfanew + 24 + opt_size
            secs = _parse_sections(f, sec_off, nsec)
            info["num_sections"] = nsec
            # raw limits
            end_raw = 0
            for s in secs:
                if s["raw_ptr"] and s["raw_size"]:
                    end_raw = max(end_raw, s["raw_ptr"] + s["raw_size"])
            overlay = max(0, size - end_raw) if end_raw else 0
            cert_size = dirs[4][1] if len(dirs) > 4 else 0
            info["overlay_bytes"] = overlay
            info["cert_bytes"] = cert_size
            if deep:
                taggant = None
                for si, s in enumerate(secs):
                    data = b""
                    if s["raw_ptr"] and s["raw_size"] and s["raw_ptr"] < size:
                        data = _read_at(f, s["raw_ptr"], min(s["raw_size"], section_sample))
                    s["entropy"] = _entropy(data[:262144]) if data else 0.0
                    s["exec"] = bool(s["chars"] & 0x20000000)
                    s["write"] = bool(s["chars"] & 0x80000000)
                    s["sample_len"] = len(data)
                    # TAGGANT: a section that starts with "TAGG" (Authenticode taggant
                    # certificate, e.g. Enigma Protector 7.x new variant). Only the
                    # first 32KB are inspected for the vendor string.
                    if taggant is None and data[:4] == b"TAGG":
                        head_t = data[:0x8000]
                        taggant = {
                            "present": True,
                            "enigma": (b"Enigma Protector" in head_t
                                       or b"enigmaprotector" in head_t
                                       or b"TAGGANT" in head_t),
                            "section": s["name"] or "#%d" % si,
                        }
                    if s["name"].lower() in (".text", ".rdata", "code", "data") and data:
                        info.setdefault("_samples", []).append(data[:6 << 20] if len(data) > (4 << 20) else data)
                if taggant is not None:
                    info["taggant"] = taggant
            info["sections"] = secs
            # UPX marker probe (first 4KB + last 1KB)
            tail = _read_at(f, max(0, size - 1024), 1024) if size > 1024 else b""
            probe = head[:4096] + tail
            info["upx_magic"] = b"UPX!" in probe
            if deep:
                info["imports"] = _parse_imports(f, secs, opt_size + e_lfanew, dirs[1][0] if len(dirs) > 1 else 0,
                                                 dirs[1][1] if len(dirs) > 1 else 0)
                info["delay_imports"] = _parse_delay_imports(f, secs, opt_size + e_lfanew,
                                                             dirs[13][0] if len(dirs) > 13 else 0,
                                                             dirs[13][1] if len(dirs) > 13 else 0)
                info["version_info"] = _parse_version_info(f, secs)
                sample = b"".join(info.pop("_samples", []))
                info["api_string_hits"] = _scan_markers(sample, API_STRINGS)
                info["engine_string_hits"] = _scan_markers(sample, ENGINE_STRINGS)
            else:
                info.pop("_samples", None)
    except (OSError, struct.error, ValueError, IndexError) as e:
        info["error"] = "parse: %s: %s" % (type(e).__name__, e)
        info.pop("_samples", None)
        return info
    if deep and size <= full_hash_cap:
        info["sha256"] = _sha256_file(path)
    return info


_RAND_LOADER_RE = re.compile(r"^\.[a-z0-9]{5,10}$")
_PUNCT_LOADER_RE = re.compile(r"^\.[^a-z0-9_]{1,7}$")


def _is_random_loader_name(name):
    """Enigma 新变体 loader 节名：`.jdc83ns` 类随机字母数字，或 `.???` 类标点名。"""
    if not name or name in KNOWN_SECTION_NAMES:
        return False
    return bool(_RAND_LOADER_RE.match(name) or _PUNCT_LOADER_RE.match(name))


def classify_packer(info):
    """Fingerprint packer from section names (+ TAGGANT / UPX! magic). Returns dict."""
    fams = []
    ev = []
    secs_lower = [(s.get("name", "").lower()) for s in info.get("sections", [])]
    for names, fam, label, conf in PACKER_SECTIONS:
        hit = [s for s in secs_lower if s in [n.lower() for n in names]]
        if hit:
            ev.append("sections:" + ",".join(hit))
            fams.append((PACKER_ORDER.index(fam) if fam in PACKER_ORDER else 99, fam, label, conf))
    # Enigma Protector newer variant (7.x): original section names wiped (blank),
    # contents encrypted (entropy ~8.0), a loader section with a random/punctuation
    # name (".jdc83ns", ".???") or ".data", and a TAGGANT certificate section starting
    # with "TAGG" + "Enigma Protector" vendor string.
    #   TAGGANT 命中 -> high（月彼SSR汉化补丁.exe / 秋色恋華.exe(.data) / AdvHD_虜ノ雫gpt.exe(.???)）
    #   仅结构（>=3 空名节 + ent>=7.5 + loader 节）-> medium（结构判定疑似）
    rand_loader = [s for s in secs_lower if _is_random_loader_name(s)]
    blank_secs = [s for s in info.get("sections", []) if not s.get("name")]
    tagg = info.get("taggant") or {}
    tagg_enigma = bool(tagg.get("enigma"))
    hi_blank = [s for s in blank_secs if s.get("entropy", 0.0) >= 7.5]
    max_blank_ent = max([s.get("entropy", 0.0) for s in blank_secs] or [0.0])
    loaders = ",".join(rand_loader)
    if tagg_enigma:
        ev.append("taggant:Enigma Protector @%s; blank-named sections=%d(entropy>=7.5: %d) loader=%s" % (
            tagg.get("section"), len(blank_secs), len(hi_blank), loaders or "-"))
        if not any(x[1] == "Enigma" for x in fams):
            fams.append((PACKER_ORDER.index("Enigma") + 0.25, "Enigma", "Enigma Protector(新变体/TAGGANT)", "high"))
    elif len(blank_secs) >= 3 and rand_loader and max_blank_ent >= 7.5:
        ev.append("heuristic:%d blank-named sections(entropy %.2f)+random loader section %s (Enigma 新变体疑似)" % (
            len(blank_secs), max_blank_ent, loaders))
        if not any(x[1] == "Enigma" for x in fams):
            fams.append((PACKER_ORDER.index("Enigma") + 0.5, "Enigma", "Enigma Protector(新变体/随机节名，结构判定疑似)", "medium"))
    if info.get("upx_magic"):
        ev.append("UPX! magic in header/tail")
        if not any(x[1] == "UPX" for x in fams):
            fams.append((PACKER_ORDER.index("UPX"), "UPX", "UPX", "medium"))
    if not fams:
        return {"detected": [], "primary": "none", "evidence": [], "confidence": "none", "label": "无"}
    fams.sort()
    primary = fams[0][1]
    return {"detected": [x[1] for x in fams], "primary": primary, "evidence": ev,
            "confidence": fams[0][3], "label": fams[0][2],
            "all_labels": [x[2] for x in fams]}


def _listdir_safe(p, limit=4000):
    try:
        with os.scandir(p) as it:
            out = []
            for i, e in enumerate(it):
                if i >= limit:
                    break
                try:
                    isd = e.is_dir(follow_symlinks=False)
                except OSError:
                    isd = False
                out.append((e.name, isd))
            return out
    except OSError:
        return []


def _file_size_safe(p):
    try:
        return os.stat(p).st_size
    except OSError:
        return 0


def scan_dir_context(dirpath):
    """Directory-level sibling markers (names only + small text reads). Never writes."""
    entries = _listdir_safe(dirpath)
    files = [n for n, isd in entries if not isd]
    dirs = [n for n, isd in entries if isd]
    files_l = {n.lower(): n for n in files}
    dirs_l = {n.lower(): n for n in dirs}
    ctx = {"engines": [], "key_dlls": [], "gfx_dir_hints": [], "dir_notes": []}

    def add(lst, v):
        if v not in lst:
            lst.append(v)

    # ---- Unity ----
    unity_data = None
    for d in dirs:
        if d.lower().endswith("_data"):
            stem = d[:-5].lower()
            # prefer the one matching a sibling exe stem
            if (stem + ".exe") in files_l or (stem + ".x86_64") in files_l or unity_data is None:
                unity_data = d
    if "unityplayer.dll" in files_l:
        add(ctx["engines"], "Unity")
    gameassembly = "gameassembly.dll" in files_l
    if gameassembly:
        add(ctx["engines"], "Unity")
        add(ctx["engines"], "Unity/IL2CPP")
    if "unitycrashhandler64.exe" in files_l or "unitycrashhandler32.exe" in files_l:
        add(ctx["engines"], "Unity")
    if unity_data:
        ud = os.path.join(dirpath, unity_data)
        ud_entries = _listdir_safe(ud)
        ud_files = {n.lower(): n for n, isd in ud_entries if not isd}
        ud_dirs = {n.lower(): n for n, isd in ud_entries if isd}
        if "managed" in ud_dirs and ("assembly-csharp.dll" in {n.lower() for n, _ in _listdir_safe(os.path.join(ud, ud_dirs["managed"]))} or "managed" in ud_dirs):
            add(ctx["engines"], "Unity/Mono")
        if "il2cpp_data" in ud_dirs:
            add(ctx["engines"], "Unity/IL2CPP")
        if "globalgamemanagers" in ud_files or "data.unity3d" in ud_files or "resources.assets" in ud_files:
            add(ctx["engines"], "Unity")
        # unity version probe from globalgamemanagers / app.info
        for cand in ("globalgamemanagers", "data.unity3d"):
            if cand in ud_files and "unity_version" not in ctx:
                try:
                    with open(os.path.join(ud, ud_files[cand]), "rb") as f:
                        b = f.read(65536)
                    m = re.search(rb"(\d{4}\.\d+\.\d+[abfp]\d+)", b)
                    if m:
                        ctx["unity_version"] = m.group(1).decode("ascii")
                except OSError:
                    pass
        if "app.info" in ud_files and "unity_app_info" not in ctx:
            try:
                with open(os.path.join(ud, ud_files["app.info"]), "rb") as f:
                    ctx["unity_app_info"] = f.read(300).decode("utf-8", "replace").strip().splitlines()[:4]
            except OSError:
                pass
        if "plugins" in ud_dirs:
            try:
                pl = _listdir_safe(os.path.join(ud, ud_dirs["plugins"]), 400)
                for n, isd in pl:
                    nl = n.lower()
                    if isd and nl in ("x86_64", "x86"):
                        for n2, _ in _listdir_safe(os.path.join(ud, ud_dirs["plugins"], n), 200):
                            if n2.lower().endswith(".dll"):
                                add(ctx["key_dlls"], n2.lower())
                    elif nl.endswith(".dll"):
                        add(ctx["key_dlls"], nl)
            except OSError:
                pass
        if "streamingassets" in ud_dirs:
            add(ctx["dir_notes"], "StreamingAssets/")
        if unity_data:
            add(ctx["dir_notes"], unity_data + "/")
        if "d3d12core.dll" in ud_files or "d3d11.dll" in ud_files:
            add(ctx["gfx_dir_hints"], "Unity Plugins D3D 图形 DLL")
    if "d3d12" in dirs_l:
        try:
            d12 = {n.lower() for n, _ in _listdir_safe(os.path.join(dirpath, dirs_l["d3d12"]), 50)}
        except OSError:
            d12 = set()
        if "d3d12core.dll" in d12 or (d12 and any(x.startswith("d3d12") for x in d12)):
            add(ctx["gfx_dir_hints"], "D3D12 Agility SDK (D3D12/D3D12Core.dll)")
    if "steamemu" in dirs_l or any(k.startswith("steam_api") or k.startswith("steamemu") for k in files_l):
        add(ctx["engines"], "Unity/SteamEmu(非引擎，仅标记)") if ("unityplayer.dll" in files_l) else add(ctx["dir_notes"], "SteamEmu")
    if any(k.startswith("steam_api") for k in files_l):
        add(ctx["dir_notes"], "steam_api*.dll")

    # ---- Ren'Py ----
    rpa_count = sum(1 for k in files_l if k.endswith(".rpa"))
    rpyc_count = sum(1 for k in files_l if k.endswith(".rpyc"))
    if "renpy" in dirs_l:
        add(ctx["engines"], "Ren'Py")
    if rpa_count or rpyc_count or any(k.startswith("renpy") or k.startswith("python") for k in files_l):
        if rpa_count or rpyc_count or "renpy" in dirs_l:
            add(ctx["engines"], "Ren'Py")
        if rpa_count:
            add(ctx["dir_notes"], "RPA 归档 x%d" % rpa_count)
        if rpyc_count:
            add(ctx["dir_notes"], ".rpyc x%d" % rpyc_count)
    if "renpy" in dirs_l:
        try:
            rp = _listdir_safe(os.path.join(dirpath, dirs_l["renpy"]), 200)
            rpn = {n.lower() for n, _ in rp}
            for x in ("libegl.dll", "libglesv2.dll", "libglesv2_angle.dll", "sdl2.dll", "sdl3.dll"):
                if x in rpn:
                    add(ctx["key_dlls"], x)
            if "libglesv2.dll" in rpn or "libegl.dll" in rpn:
                add(ctx["gfx_dir_hints"], "Ren'Py 自带 ANGLE libEGL/libGLESv2 → OpenGL ES 3 (经 D3D11)")
        except OSError:
            pass

    # ---- QLIE (Warmth/ImoScripter: Navel 系) ----
    qlie = False
    if "enginesetting.exe" in files_l or "enginesetting_gui.u.txt" in files_l or "engine_gui.u.txt" in files_l:
        qlie = True
    dll_sub = dirs_l.get("dll")
    gd_sub = dirs_l.get("gamedata")
    if dll_sub and gd_sub:
        dn = {n.lower() for n, _ in _listdir_safe(os.path.join(dirpath, dll_sub), 200)}
        if "systeminfo.dll" in dn and any(x.endswith(".pso") for x in dn):
            qlie = True
        if any(x.endswith(".pso") for x in dn) and qlie:
            add(ctx["dir_notes"], "DLL/*.pso x%d (D3D9 像素着色器)" % sum(1 for x in dn if x.endswith(".pso")))
    if gd_sub:
        try:
            gd = _listdir_safe(os.path.join(dirpath, gd_sub), 300)
            gpn = {n.lower() for n, isd in gd if not isd}
            if any(x.endswith(".pack") for x in gpn):
                if qlie or "uninstalldata.pack" in gpn:
                    qlie = True
        except OSError:
            pass
    if qlie:
        add(ctx["engines"], "QLIE")
    if "key.fkey" in files_l:
        add(ctx["dir_notes"], "key.fkey (QLIE 密钥/过滤表)")
        if "QLIE" not in ctx["engines"]:
            add(ctx["engines"], "QLIE")
    if "libeay32.dll" in files_l and "ssleay32.dll" in files_l:
        add(ctx["dir_notes"], "libeay32/ssleay32 (QLIE 系随附)")

    # ---- other engine layouts ----
    ext_counts = Counter(os.path.splitext(k)[1].lower() for k in files_l if os.path.splitext(k)[1])
    # sample subdirs for extension hints (GameData / script / Script)
    sub_ext = Counter()
    for sd in dirs:
        if sd.lower() in ("gamedata", "script", "scripts", "data", "save", "savedata", "g00", "bgm", "koe", "mov", "movie", "voice", "wav", "pac", "bg", "ev", "gfx", "snd"):
            for n, isd in _listdir_safe(os.path.join(dirpath, sd), 400):
                if isd:
                    continue
                e = os.path.splitext(n)[1].lower()
                if e:
                    sub_ext[e] += 1
    ctx["note"] = None
    merged_ext = Counter(ext_counts)
    for k, v in sub_ext.items():
        merged_ext[k] = max(merged_ext.get(k, 0), v)
    ctx["ext_top"] = {k: v for k, v in merged_ext.most_common(14)}
    ext = merged_ext
    if ext.get(".ypf"):
        add(ctx["engines"], "Yu-Ris")
    if ext.get(".xp3") or any(k in files_l for k in ("krkr.exe", "krkr.eXe".lower(), "tvpwin32.dll", "tvpwin64.dll")):
        add(ctx["engines"], "krkr/TVP")
    if ext.get(".g00") or "siglusengine.exe" in files_l:
        add(ctx["engines"], "Siglus")
    if ext.get(".ain") or (ext.get(".ex") and any(k in files_l for k in ("system40.exe", "sys4.exe", "alice.exe"))):
        add(ctx["engines"], "System4")
    if ext.get(".ald"):
        add(ctx["engines"], "System35")
    if ext.get(".cpz") or any(k.startswith("cmvs") for k in files_l):
        add(ctx["engines"], "CMVS")
    if "nscript.dat" in files_l or ext.get(".nsa") or ext.get(".nt2") or "onscript.exe" in files_l:
        add(ctx["engines"], "ONScripter")
    if "tyrano" in dirs_l or any(k in files_l for k in ("tyrano.exe",)):
        add(ctx["engines"], "Tyrano")
    if ext.get(".ypf") is None and ext.get(".pack") and ext.get(".itext"):
        add(ctx["engines"], "QLIE")
    if ext.get(".tac"):
        add(ctx["engines"], "待识别(.tac)")
    if ext.get(".wgq") or ext.get(".gpk") or ext.get(".vpk") or ext.get(".xtx"):
        add(ctx["engines"], "待识别(.vpk/.gpk/.xtx/.wgq)")
    if ext.get(".pck") and ext.get(".chs"):
        add(ctx["engines"], "待识别(.pck/.chs)")
    if "lua5.1.dll" in files_l and "hook.dll" in files_l:
        add(ctx["engines"], "自研+Lua5.1")
    if ext.get(".pak") and (ext.get(".dx") or any(k.startswith("dx80") for k in files_l)):
        add(ctx["engines"], "待识别(.pak+DX8)")
    if ext.get(".arc") and "fileinfo.xml" in files_l:
        add(ctx["engines"], "待识别(.arc+FileInfo.xml)")
    if ext.get(".pso") and "QLIE" not in ctx["engines"]:
        add(ctx["gfx_dir_hints"], "*.pso (D3D9 像素着色器字节码)")
    if ext.get(".fx") or ext.get(".hlsl"):
        add(ctx["gfx_dir_hints"], "*.fx/*.hlsl 着色器源")
    if ext.get(".spv"):
        add(ctx["gfx_dir_hints"], "*.spv SPIR-V")

    # sibling key dlls
    for k in files_l:
        if k in KEY_DLL_EXACT or k.startswith(KEY_DLL_PREFIX):
            add(ctx["key_dlls"], k)
    # directory-level gfx hints from sibling dlls
    if "ddraw.dll" in files_l:
        add(ctx["gfx_dir_hints"], "ddraw.dll 同目录 (DirectDraw 包装/dgVoodoo 类)")
    if "d3d8.dll" in files_l:
        add(ctx["gfx_dir_hints"], "d3d8.dll 同目录 (D3D8 包装)")
    if "d3d9.dll" in files_l:
        add(ctx["gfx_dir_hints"], "d3d9.dll 同目录 (D3D9 包装)")
    if "opengl32.dll" in files_l:
        add(ctx["gfx_dir_hints"], "opengl32.dll 同目录 (OpenGL 包装)")
    if "libegl.dll" in files_l and "libglesv2.dll" in files_l:
        add(ctx["gfx_dir_hints"], "libEGL.dll+libGLESv2.dll 同目录 (ANGLE → GLES)")
    if "vulkan-1.dll" in files_l:
        add(ctx["gfx_dir_hints"], "vulkan-1.dll 同目录")
    if "sdl2.dll" in files_l or "sdl3.dll" in files_l:
        add(ctx["gfx_dir_hints"], "SDL2/3 同目录")
    if "unityplayer.dll" in files_l:
        add(ctx["gfx_dir_hints"], "UnityPlayer.dll (Unity 运行时；桌面通常 D3D11/D3D12，可用 -force-d3d11/-force-d3d12/-force-glcore 切换)")
    ctx["files"] = files
    ctx["dirs"] = dirs
    ctx["files_lower"] = set(files_l.keys())
    return ctx


def build_exe_record(info, ctx, dirpath):
    rec = dict(info)
    rec["dir"] = dirpath.replace("\\", "/")
    basename = os.path.basename(info["path"])
    rec["name"] = basename
    if "error" in info:
        rec["packer"] = {"detected": [], "primary": "none", "evidence": [], "confidence": "none", "label": "无"}
        rec["notes"] = ["PE 解析失败: " + info["error"]]
        return rec
    pk = classify_packer(info)
    rec["packer"] = pk
    imports = [d for d in info.get("imports", [])]
    rec["imports_dll"] = imports
    if info.get("delay_imports"):
        rec["delay_imports_dll"] = info["delay_imports"]
    imp_l = {d.lower() for d in imports + info.get("delay_imports", [])}
    # combine graph hints
    apis = []
    ev = []

    def add_api(api, why):
        if api not in apis:
            apis.append(api)
        if why not in ev:
            ev.append(why)

    for dll, api in IMPORT_DLL_TO_API:
        if dll in imp_l:
            add_api(api, "import:" + dll)
    for api in info.get("api_string_hits", []):
        add_api(api, "string")
    # engine markers
    engines = []
    for e in ctx["engines"]:
        if e not in engines:
            engines.append(e)
    for e in info.get("engine_string_hits", []):
        if e not in engines:
            engines.append(e)
    stem = os.path.splitext(basename)[0].lower()
    data_dir = None
    for d in ctx["dirs"]:
        if d.lower() == stem + "_data":
            data_dir = d
    if data_dir:
        if "Unity" not in engines:
            engines.append("Unity")
        rec["unity_data_dir"] = data_dir
    if "unityplayer.dll" in imp_l:
        if "Unity" not in engines:
            engines.append("Unity")
        if "Unity" not in ctx["engines"]:
            ev.append("import:UnityPlayer.dll")
    if ctx.get("unity_version") and ("Unity" in engines):
        rec["unity_version"] = ctx["unity_version"]
    if ctx.get("unity_app_info") and ("Unity" in engines):
        rec["unity_app_info"] = ctx["unity_app_info"]
    rec["engines"] = engines
    # directory gfx hints
    for h in ctx["gfx_dir_hints"]:
        if h not in ev:
            ev.append("dir:" + h)
    if any(e.startswith("Unity") for e in engines):
        add_api("Unity(图形由 UnityPlayer 决定)", "engine:Unity")
    if "Ren'Py" in engines:
        add_api("Ren'Py(GLES/OpenGL)", "engine:Ren'Py")
        if any("ANGLE" in h for h in ctx["gfx_dir_hints"]):
            add_api("GLES/EGL", "dir:ANGLE")
    if "QLIE" in engines and ctx["ext_top"].get(".pack"):
        add_api("D3D9(QLIE *.pso 像素着色器线索)", "engine:QLIE+pso")
    # primary guess
    order = ["D3D12", "D3D11", "D3D10", "D3D9", "D3D8", "D3D3/5/7", "Vulkan", "OpenGL", "GLES/EGL", "GDI"]
    primary = next((a for a in order if a in apis), None)
    rec["gfx"] = {"apis": apis, "primary_guess": primary, "evidence": ev}
    rec["key_dlls_sibling"] = sorted(ctx["key_dlls"])
    rec["sibling_note"] = basename + " @ " + dirpath.replace("\\", "/")
    roles = []
    nl = basename.lower()
    for pref, role in (("unins", "uninstaller"), ("uninstall", "uninstaller"), ("setup", "installer"),
                       ("install", "installer"), ("unitycrashhandler", "unity-crash-handler"),
                       ("enginesetting", "engine-config"), ("filecheck", "engine-helper"),
                       ("nnnconfig", "engine-config"), ("config", "engine-config")):
        if nl.startswith(pref):
            roles.append(role)
            break
    if roles:
        rec["role"] = roles[0]
    rec["protected"] = pk["primary"] != "none"
    if rec["protected"]:
        plan = BYPASS_PLANS.get(pk["primary"], GENERIC_BYPASS)
        rec["bypass"] = {"verdict": plan["verdict"], "methods": plan["methods"]}
    return rec


def scan_key_dll(path):
    info = analyze_pe(path, deep=False)
    rec = {"path": path.replace("\\", "/"), "size": info.get("size")}
    for k in ("arch", "bits", "machine_hex", "error", "sha256"):
        if k in info:
            rec[k] = info[k]
    if "sections" in info:
        rec["sections"] = [s["name"] for s in info["sections"]]
        rec["packer"] = classify_packer(info)["primary"]
    if "version_info" in info:
        rec["version_info"] = info["version_info"]
    return rec


def scan(roots, max_depth=5, want_key_dlls=False):
    exes = []
    key_dlls_seen = {}
    dirs_summary = []
    errors = []
    totals = {"exe_files": 0, "pe_ok": 0, "pe_error": 0, "protected": 0, "x64": 0, "x86": 0, "arm64": 0, "other_arch": 0}
    packer_counter = Counter()
    for root in roots:
        root_abs = os.path.abspath(root)
        if not os.path.isdir(root_abs):
            errors.append("root not found: " + root)
            continue
        for cur, dirs, files in os.walk(root_abs):
            dirs[:] = sorted([d for d in dirs if d not in SKIP_DIRS])
            rel = os.path.relpath(cur, root_abs)
            depth = 0 if rel == "." else rel.count(os.sep) + 1
            if depth > max_depth:
                dirs[:] = []
                continue
            exe_names = sorted([f for f in files if f.lower().endswith(".exe")])
            try:
                ctx = scan_dir_context(cur)
            except Exception as e:  # keep scanning even if a dir is unreadable
                errors.append("dir %s: %s" % (cur, e))
                continue
            if ctx["engines"] or ctx["gfx_dir_hints"] or ctx["key_dlls"]:
                dirs_summary.append({
                    "dir": cur.replace("\\", "/"),
                    "engines": ctx["engines"],
                    "gfx_dir_hints": ctx["gfx_dir_hints"],
                    "key_dlls": sorted(ctx["key_dlls"]),
                    "ext_top": ctx["ext_top"],
                    "unity_version": ctx.get("unity_version"),
                    "exes": exe_names,
                })
            for fn in exe_names:
                p = os.path.join(cur, fn)
                totals["exe_files"] += 1
                info = analyze_pe(p)
                rec = build_exe_record(info, ctx, cur)
                exes.append(rec)
                if "error" in info:
                    totals["pe_error"] += 1
                else:
                    totals["pe_ok"] += 1
                    a = info.get("arch", "other")
                    if a in ("x64", "x86", "arm64"):
                        totals[a] += 1
                    else:
                        totals["other_arch"] += 1
                    pk = rec["packer"]["primary"]
                    if pk != "none":
                        totals["protected"] += 1
                        packer_counter[pk] += 1
            if want_key_dlls:
                for k in sorted(ctx["key_dlls"]):
                    # resolve case-insensitive actual name
                    cand = None
                    for f in ctx["files"]:
                        if f.lower() == k:
                            cand = f
                            break
                    if not cand:
                        continue
                    if not (cand.lower().endswith(".dll") or cand.lower().endswith(".exe")):
                        continue
                    p = os.path.join(cur, cand)
                    pn = p.replace("\\", "/")
                    if pn not in key_dlls_seen:
                        key_dlls_seen[pn] = scan_key_dll(p)
    # known-protected hit check
    known = []
    for glob, exp, note in KNOWN_PROTECTED:
        hits = []
        for r in exes:
            nm = r.get("name", "")
            if nm == glob or (glob.endswith("*") and nm.startswith(glob[:-1])):
                if "error" in r:
                    continue
                hits.append({"path": r["path"], "arch": r.get("arch"), "packer": r["packer"]["primary"],
                             "detected": r["packer"]["detected"], "sections": [s["name"] for s in r.get("sections", [])],
                             "size": r.get("size")})
        ok_hits = [h for h in hits if exp in (h["detected"] or [])]
        bad_hits = [h for h in hits if exp not in (h["detected"] or [])]
        status = "PASS" if ok_hits else ("FAIL" if hits else "NOT_FOUND")
        known.append({"sample": glob, "expected": exp, "found": len(hits), "matched": len(ok_hits),
                      "hits": hits, "nonmatching": bad_hits, "status": status, "note": note})
    result = {
        "schema": SCHEMA, "tool": "tools/compat_scan.py", "tool_version": TOOL_VERSION,
        "tool_sha256": _sha256_file(os.path.abspath(__file__)),
        "generated_at": datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "readonly": True, "roots": [os.path.abspath(r).replace("\\", "/") for r in roots],
        "max_depth": max_depth,
        "totals": totals, "packer_counts": dict(packer_counter),
        "known_check": known, "errors": errors,
        "exes": exes,
        "directories": dirs_summary,
        "key_dlls": list(key_dlls_seen.values()) if want_key_dlls else [],
    }
    return result


# ----------------------------------------------------------------------------- Markdown
def _esc(s):
    return str(s).replace("|", "\\|")


def _short_path(p, roots):
    for r in roots:
        if p.startswith(r):
            return p
    return p


def build_markdown(res):
    L = []
    t = res["totals"]
    L.append("# 受保护/兼容性 只读诊断清单 (protected_readonly)")
    L.append("")
    L.append("- 生成时间(UTC): %s" % res["generated_at"])
    L.append("- 工具: `%s` v%s (sha256 `%s`)" % (res["tool"], res["tool_version"], (res.get("tool_sha256") or "")[:16]))
    L.append("- 扫描根: %s ; 最大深度(相对根以下子目录层数): %d" % (", ".join(res["roots"]), res["max_depth"]))
    L.append("- 扫描对象: EXE 文件 %d 个 (PE 解析成功 %d / 失败 %d)；位宽 x64=%d x86=%d arm64=%d 其他=%d；命中壳/保护节 %d 个" % (
        t["exe_files"], t["pe_ok"], t["pe_error"], t["x64"], t["x86"], t["arm64"], t["other_arch"], t["protected"]))
    L.append("- 壳分布: %s" % (", ".join("%s=%d" % (k, v) for k, v in sorted(res["packer_counts"].items())) or "无"))
    L.append("- **只读声明**: 本扫描仅以 `rb` 打开文件读取 PE 头/节表/数据目录/导入表/版本资源/节内容抽样与目录文件名；未执行、未加载、未修改任何被扫描文件；未使用串流。")
    L.append("")
    L.append("## 已知壳样本命中核对")
    L.append("")
    L.append("| 样本 | 期望 | 命中数 | 实际 | 结果 | 说明 |")
    L.append("|---|---|---:|---|---|---|")
    for k in res["known_check"]:
        act = ", ".join(sorted({h["packer"] for h in k["hits"]})) or "-"
        note = k["note"]
        if k.get("nonmatching"):
            note += "；另有 %d 个同名变体未命中期望: %s" % (len(k["nonmatching"]), "; ".join(h["path"] + "[" + h["packer"] + "]" for h in k["nonmatching"]))
        L.append("| `%s` | %s | %d (命中 %d) | %s | **%s** | %s |" % (_esc(k["sample"]), k["expected"], k["found"], k.get("matched", k["found"]), act, k["status"], _esc(note)))
    L.append("")
    npass = sum(1 for k in res["known_check"] if k["status"] == "PASS")
    ntot = len(res["known_check"])
    L.append("核对汇总: **%d/%d PASS**（至少一个同名样本命中期望壳族记 PASS，非一致变体单列；全部未命中记 FAIL；样本不存在记 NOT_FOUND）。" % (npass, ntot))
    L.append("")

    # ---- 可绕过结论 ----
    L.append("## “可绕过”结论")
    L.append("")
    L.append("用户本机已授权脱壳/解密/绕过壳与保护/注入补丁/反调试/执行并改写游戏 exe/DLL。因此下表所有受保护条目结论均为 **可绕过（是）**；本诊断器本身只做只读识别，下面是后续由引擎/工具 owner 执行的技术路线（本轮未执行任何绕过）。")
    L.append("")
    L.append("| 壳/标记 | 命中数 | 可绕过 | 技术路线（摘要） |")
    L.append("|---|---:|---|---|")
    for fam in PACKER_ORDER:
        if res["packer_counts"].get(fam):
            plan = BYPASS_PLANS.get(fam, GENERIC_BYPASS)
            L.append("| %s | %d | **%s** | %s |" % (fam, res["packer_counts"][fam], "是", _esc("；".join(plan["methods"]))))
    L.append("")
    L.append("说明: `.adata` 只作为特征标注，不等同于已知壳（需逐样本看入口/导入/节熵）；UPX 官方工具为 GPL-2.0+exception，仅作独立命令行工具评估，不链入 VGEmu；DXVK/FAudio 等渲染相关许可见 `gfx_backend.md`。")
    L.append("")

    # ---- per packer tables ----
    prot = [r for r in res["exes"] if r.get("protected")]
    for fam in PACKER_ORDER + sorted({r["packer"]["primary"] for r in prot} - set(PACKER_ORDER)):
        rows = [r for r in prot if r["packer"]["primary"] == fam]
        if not rows:
            continue
        L.append("### %s (%d)" % (fam, len(rows)))
        L.append("")
        L.append("| 路径 | 位宽 | 大小 | 节区证据 | 引擎/目录线索 | 图形线索 | 可绕过 |")
        L.append("|---|---|---:|---|---|---|---|")
        for r in rows:
            eng = ", ".join(r.get("engines", [])) or "-"
            gfx = ", ".join(r.get("gfx", {}).get("apis", [])) or "-"
            L.append("| `%s` | %s | %d | %s | %s | %s | 是 |" % (
                _esc(r["path"]), r.get("arch", "?"), r.get("size", 0), _esc(r["packer"].get("evidence", "")),
                _esc(eng), _esc(gfx)))
        L.append("")

    # ---- x64 list ----
    x64 = [r for r in res["exes"] if r.get("arch") == "x64" and "error" not in r]
    L.append("## x64 EXE 清单 (%d)" % len(x64))
    L.append("")
    L.append("| 路径 | 大小 | 壳 | 引擎标记 | 图形线索 |")
    L.append("|---|---:|---|---|---|")
    for r in x64:
        L.append("| `%s` | %d | %s | %s | %s |" % (_esc(r["path"]), r.get("size", 0), r["packer"]["primary"],
                                                   _esc(", ".join(r.get("engines", [])) or "-"),
                                                   _esc(", ".join(r.get("gfx", {}).get("apis", [])) or "-")))
    L.append("")

    # ---- other non-standard (non-protected) ----
    odd = []
    for r in res["exes"]:
        if "error" in r:
            continue
        for s in r.get("sections", []):
            nm = s["name"].lower()
            if nm and not (nm.startswith(".") or nm in ("code", "data", "text", "rdata", "bss", "rsrc", "reloc", "pdata", "xdata", "idata", "edata", "tls", "crt", "gfids", "didat")):
                if r["packer"]["primary"] == "none":
                    odd.append((r, s["name"]))
                    break
    L.append("## 非标准节区（未直接判为已知壳） (%d)" % len(odd))
    L.append("")
    if odd:
        L.append("| 路径 | 位宽 | 非标准节 | 全部节名 |")
        L.append("|---|---|---|---|")
        for r, sn in odd:
            L.append("| `%s` | %s | `%s` | %s |" % (_esc(r["path"]), r.get("arch"), _esc(sn), _esc(" ".join(s["name"] for s in r.get("sections", [])))))
    else:
        L.append("（无）")
    L.append("")

    # ---- full exe table ----
    L.append("## 全部 EXE 一览 (%d)" % len(res["exes"]))
    L.append("")
    L.append("| 路径 | 位宽 | 壳 | 引擎/引擎标记 | 图形 API 线索 |")
    L.append("|---|---|---|---|---|")
    for r in sorted(res["exes"], key=lambda x: x["path"].lower()):
        if "error" in r:
            L.append("| `%s` | ERR | - | - | %s |" % (_esc(r["path"]), _esc(r.get("error"))))
            continue
        L.append("| `%s` | %s | %s | %s | %s |" % (_esc(r["path"]), r.get("arch"), r["packer"]["primary"],
                                                 _esc(", ".join(r.get("engines", [])) or "-"),
                                                 _esc(", ".join(r.get("gfx", {}).get("apis", [])) or "-")))
    L.append("")
    return "\n".join(L) + "\n"


# ----------------------------------------------------------------------------- selftest
def _st_hi(n, seed):
    """Deterministic pseudo-random bytes (entropy ~8.0 for n >= 64KB)."""
    x = seed & 0x7FFFFFFF
    out = bytearray(n)
    for i in range(n):
        x = (x * 1103515245 + 12345) & 0x7FFFFFFF
        out[i] = (x >> 16) & 0xFF
    return bytes(out)


_ST_TAGGANT_CERT = (
    b"TAGG" + b"\x00\x30\x00\x00" + b"\x8e\x0c\x00\x00" + b"\x01\x00\x30\x82\x0c\x8a"
    b"\x06\x09\x2a\x86\x48\x86\xf7\x0d\x01\x07\x02\xa0\x82\x0c\x7b\x30\x82\x0c\x77"
    b"\x31\x0b\x30\x09\x06\x05\x2b\x0e\x03\x02\x1a\x05\x00\x31\x0f\x30\x0d\x06\x09"
    b"\x2a\x86\x48\x86\xf7\x0d\x01\x01\x04\x05\x00\x30\x0b\x06\x09\x2a\x86\x48\x86"
    b"\xf7\x0d\x01\x01\x01\x04\x82\x0c\x50\x53\x30\x82\xa1\x00\x31\x0b\x30\x09\x06"
    b"\x03\x55\x04\x06\x13\x02\x52\x55\x31\x11\x30\x0f\x06\x03\x55\x04\x0a\x13\x08"
    b"Enigma Protector" b"\x31\x15\x30\x13\x06\x03\x55\x04\x0b\x13\x0c" b"Enigma Protector CA"
    b"\x30\x1e\x17\x0d" b"160204000000Z" b"\x17\x0d" b"260201235959Z" b"\x00\x31\x0f\x30\x0d\x06"
    b"\x03\x55\x04\x03\x13\x06" b"tg211\x00"
)

_ST_PLAIN = b"plain baseline section data for selftest; no packer markers here. " * 64


def _st_make_pe(path, sections, tail=b""):
    """Minimal PE32 (x86) image. sections: list of (name, bytes, chars)."""
    nsec = len(sections)
    e_lfanew = 0x80
    opt_size = 0xE0
    raw = bytearray(0x400)
    raw[0:2] = b"MZ"
    struct.pack_into("<I", raw, 0x3C, e_lfanew)
    raw[e_lfanew:e_lfanew + 4] = b"PE\0\0"
    struct.pack_into("<HHIIIHH", raw, e_lfanew + 4, 0x014C, nsec, 0x5F5E1000, 0, 0, opt_size, 0x0102)
    opt = e_lfanew + 24
    struct.pack_into("<H", raw, opt, 0x10B)              # PE32 magic
    struct.pack_into("<I", raw, opt + 16, 0x1000)        # AddressOfEntryPoint
    struct.pack_into("<I", raw, opt + 28, 0x400000)      # ImageBase
    struct.pack_into("<I", raw, opt + 32, 0x1000)        # SectionAlignment
    struct.pack_into("<I", raw, opt + 36, 0x200)         # FileAlignment
    struct.pack_into("<I", raw, opt + 56, 0x400000)      # SizeOfImage
    struct.pack_into("<I", raw, opt + 60, 0x400)         # SizeOfHeaders
    struct.pack_into("<HH", raw, opt + 68, 2, 0x8140)    # Subsystem GUI, DllCharacteristics
    struct.pack_into("<I", raw, opt + 92, 0)             # NumberOfRvaAndSizes (no dirs)
    sec_tbl = opt + opt_size
    va = 0x1000
    for i, (name, data, chars) in enumerate(sections):
        sh = sec_tbl + i * 40
        nb = name.encode("latin1")[:8].ljust(8, b"\0")
        raw[sh:sh + 8] = nb
        vsize = max(len(data), 0x200)
        struct.pack_into("<IIII", raw, sh + 8, vsize, va, len(data), (len(raw) if data else 0))
        struct.pack_into("<I", raw, sh + 36, chars)
        raw += data
        va += (vsize + 0xFFF) & ~0xFFF
    raw += tail
    with open(path, "wb") as fo:
        fo.write(bytes(raw))
    return path


def _st_cases():
    hi = lambda seed, n=0x10000: _st_hi(n, seed)
    E = 0xE0000040  # RWX
    tagg = _ST_TAGGANT_CERT + _st_hi(0x4000, 99)
    return [
        # --- 经典壳节名 ---
        {"id": "enigma_classic", "sections": [(".text", _ST_PLAIN, 0x60000020), (".enigma1", hi(1), E), (".enigma2", hi(2), E)],
         "primary": "Enigma", "conf": "high", "ev": "sections:.enigma1,.enigma2"},
        {"id": "vmprotect_classic", "sections": [(".text", _ST_PLAIN, 0x60000020), (".vmp0", hi(3), E), (".vmp1", hi(4), E)],
         "primary": "VMProtect", "conf": "high", "ev": "sections:.vmp0,.vmp1"},
        {"id": "upx_sections", "sections": [("UPX0", b"", E), ("UPX1", hi(5, 0x4000), E), (".rsrc", _ST_PLAIN, E)],
         "primary": "UPX", "conf": "high", "ev": "sections:upx0,upx1"},
        {"id": "upx_magic_only", "sections": [(".text", _ST_PLAIN, 0x60000020)], "tail": b"UPX!\x00\x00",
         "primary": "UPX", "conf": "medium", "ev": "UPX! magic"},
        {"id": "mpress_sections", "sections": [(".MPRESS1", hi(6, 0x4000), E), (".MPRESS2", _ST_PLAIN, E), (".rsrc", _ST_PLAIN, E)],
         "primary": "MPRESS", "conf": "medium", "ev": "sections:.mpress1,.mpress2"},
        {"id": "adata_low", "sections": [(".text", _ST_PLAIN, 0x60000020), (".adata", _ST_PLAIN[:512], E)],
         "primary": "adata", "conf": "low", "ev": "sections:.adata"},
        {"id": "themida_sections", "sections": [(".text", _ST_PLAIN, 0x60000020), (".themida", hi(7, 0x4000), E)],
         "primary": "Themida", "conf": "high", "ev": "sections:.themida"},
        {"id": "aspack_sections", "sections": [(".text", _ST_PLAIN, 0x60000020), (".aspack", hi(8, 0x4000), E)],
         "primary": "ASPack", "conf": "medium", "ev": "sections:.aspack"},
        # --- Enigma 新变体 ---
        # AdvHD_虜ノ雫gpt.exe 形状：多空名高熵节 + `.???` loader 节 + TAGGANT -> high
        {"id": "enigma_new_taggant_gpt", "taggant": True,
         "sections": [("", hi(11), E), ("", hi(12, 0x4000), E), ("", b"", E), ("", hi(13, 0x4000), E),
                      ("", b"", E), ("", _ST_PLAIN[:256], E), (".rsrc", _ST_PLAIN[:512], E),
                      ("", hi(14), E), (".???", tagg, E)],
         "primary": "Enigma", "conf": "high", "ev": "taggant:Enigma Protector @.???", "ev2": ".???"},
        # 秋色恋華.exe 形状：空名节 + `.data`(TAGGANT 在节首，无随机 loader 节) -> high
        {"id": "enigma_new_taggant_data", "taggant": True,
         "sections": [("", hi(21), E), ("", hi(22, 0x4000), E), ("", hi(23, 0x4000), E), (".rsrc", _ST_PLAIN[:512], E),
                      ("", hi(24), E), (".data", tagg, E)],
         "primary": "Enigma", "conf": "high", "ev": "taggant:Enigma Protector @.data"},
        # 月彼SSR汉化补丁.exe 形状：空名高熵节 + `.jdc83ns` loader + TAGGANT -> high
        {"id": "enigma_new_taggant_jdc", "taggant": True,
         "sections": [("", hi(31), E), ("", hi(32, 0x4000), E), (".rsrc", hi(33, 0x1000), E), ("", hi(34), E),
                      (".jdc83ns", tagg, E)],
         "primary": "Enigma", "conf": "high", "ev": "taggant:Enigma Protector @.jdc83ns"},
        # 无 TAGGANT，仅结构：随机字母数字 loader -> medium
        {"id": "enigma_new_heuristic_jdc", "taggant": False,
         "sections": [("", hi(41), E), ("", hi(42, 0x4000), E), ("", hi(43, 0x4000), E), (".rsrc", _ST_PLAIN[:512], E),
                      (".jdc83ns", hi(44), E)],
         "primary": "Enigma", "conf": "medium", "ev": "random loader section .jdc83ns"},
        # 无 TAGGANT，仅结构：标点 loader `.???` -> medium（本次为 gpt 节名新增的规则）
        {"id": "enigma_new_heuristic_qmark", "taggant": False,
         "sections": [("", hi(51), E), ("", hi(52, 0x4000), E), ("", hi(53, 0x4000), E), (".rsrc", _ST_PLAIN[:512], E),
                      (".???", hi(54), E)],
         "primary": "Enigma", "conf": "medium", "ev": "random loader section .???"},
        # --- 负例 ---
        {"id": "plain_pe", "sections": [(".text", _ST_PLAIN, 0x60000020), (".rdata", _ST_PLAIN, 0x40000040), (".data", _ST_PLAIN, 0xC0000040)],
         "primary": "none", "conf": "none"},
        # 空名低熵节 + 随机名节：不得触发 Enigma
        {"id": "blank_low_entropy", "sections": [("", _ST_PLAIN, E), ("", _ST_PLAIN, E), ("", _ST_PLAIN, E), ("", _ST_PLAIN, E),
                                                 (".jdc83ns", _ST_PLAIN, E)],
         "primary": "none", "conf": "none"},
        # 空名高熵节但只有已知节名（无 loader、无 TAGGANT）：不得触发
        {"id": "blank_high_no_loader", "sections": [("", hi(61), E), ("", hi(62, 0x4000), E), ("", hi(63, 0x4000), E),
                                                    (".rsrc", _ST_PLAIN[:512], E), (".data", hi(64, 0x4000), E)],
         "primary": "none", "conf": "none"},
        # 高熵 `.data` 但无 TAGGANT 无空名节：不得误报
        {"id": "plain_data_high_entropy", "sections": [(".text", _ST_PLAIN, 0x60000020), (".rdata", _ST_PLAIN, 0x40000040),
                                                       (".data", hi(65), 0xC0000040)],
         "primary": "none", "conf": "none"},
        # 非 Enigma 的 TAGGANT（其他厂商）：只记录 taggant.present，不判 Enigma
        {"id": "taggant_other_vendor", "taggant": False,
         "sections": [(".text", _ST_PLAIN, 0x60000020), (".data", b"TAGG\x00\x30\x00\x00Other Vendor CA\x00" + _st_hi(0x1000, 77), 0xC0000040)],
         "primary": "none", "conf": "none"},
    ]


def run_selftest(verbose=True):
    cases = _st_cases()
    failed = []
    passed = 0
    tmp = tempfile.mkdtemp(prefix="vgcs_")
    try:
        for c in cases:
            p = os.path.join(tmp, c["id"] + ".exe")
            _st_make_pe(p, c["sections"], c.get("tail", b""))
            info = analyze_pe(p)
            pk = classify_packer(info)
            why = None
            if "error" in info:
                why = "parse error: %s" % info["error"]
            elif pk["primary"] != c["primary"]:
                why = "primary=%s (want %s)" % (pk["primary"], c["primary"])
            elif pk["confidence"] != c["conf"]:
                why = "conf=%s (want %s)" % (pk["confidence"], c["conf"])
            elif c["primary"] != "none" and c["primary"] not in pk["detected"]:
                why = "detected=%s missing %s" % (pk["detected"], c["primary"])
            elif c.get("ev") and not any(c["ev"] in e for e in pk["evidence"]):
                why = "evidence missing %r: %s" % (c["ev"], pk["evidence"])
            elif c.get("ev2") and not any(c["ev2"] in e for e in pk["evidence"]):
                why = "evidence missing %r: %s" % (c["ev2"], pk["evidence"])
            elif c.get("taggant") is True and not (info.get("taggant") or {}).get("enigma"):
                why = "taggant not recorded: %r" % (info.get("taggant"),)
            elif c.get("taggant") is False and (info.get("taggant") or {}).get("enigma"):
                why = "unexpected enigma taggant: %r" % (info.get("taggant"),)
            if why:
                failed.append((c["id"], why))
                if verbose:
                    print("SELFTEST FAIL %-28s %s" % (c["id"], why))
            else:
                passed += 1
                if verbose:
                    print("SELFTEST OK   %-28s primary=%-9s conf=%-6s detected=%s" % (
                        c["id"], pk["primary"], pk["confidence"], ",".join(pk["detected"]) or "-"))
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    # 可选：本机真实样本（不存在则 SKIP，不计失败）
    real = [
        (r"D:/xilie1/虜ノ雫/AdvHD_虜ノ雫gpt.exe", "Enigma", "high", True),
        (r"E:/新建文件夹 (16)/【PC】色恋華/翻译补丁/秋色恋華.exe", "Enigma", "high", True),
        (r"D:/SiglusEngine/月彼SSR汉化补丁.exe", "Enigma", "high", True),
    ]
    r_ok = r_skip = 0
    for path, want, conf, want_tagg in real:
        if not os.path.isfile(path):
            r_skip += 1
            if verbose:
                print("SELFTEST REAL SKIP %s (absent)" % path)
            continue
        info = analyze_pe(path)
        pk = classify_packer(info)
        ok = pk["primary"] == want and pk["confidence"] == conf and bool((info.get("taggant") or {}).get("enigma")) == want_tagg
        if ok:
            r_ok += 1
            if verbose:
                print("SELFTEST REAL OK   %-32s primary=%s conf=%s taggant@%s ev=%s" % (
                    os.path.basename(path), pk["primary"], pk["confidence"],
                    (info.get("taggant") or {}).get("section"), pk["evidence"]))
        else:
            failed.append(("real:" + os.path.basename(path), "primary=%s conf=%s taggant=%r ev=%s" % (
                pk["primary"], pk["confidence"], info.get("taggant"), pk["evidence"])))
            if verbose:
                print("SELFTEST REAL FAIL %s primary=%s conf=%s taggant=%r" % (path, pk["primary"], pk["confidence"], info.get("taggant")))
    print("SELFTEST fixtures_total=%d passed=%d failed=%d real_ok=%d real_skip=%d" % (
        len(cases), passed, len(failed), r_ok, r_skip))
    for fid, why in failed:
        print("SELFTEST DETAIL %s: %s" % (fid, why))
    print("SELFTEST_RC=%d" % (0 if not failed else 1))
    return 0 if not failed else 1


def main(argv=None):
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
        sys.stderr.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass
    ap = argparse.ArgumentParser(description="VGEmu readonly compatibility diagnostics (PE/壳/引擎/图形 API 指纹)")
    ap.add_argument("roots", nargs="*", help="要扫描的根目录（默认 D:/）；可多个")
    ap.add_argument("--max-depth", type=int, default=5, help="相对根目录的最大子目录深度（默认 5）")
    ap.add_argument("--out-json", help="输出 JSON 路径")
    ap.add_argument("--out-md", help="输出 Markdown 路径（protected_readonly.md）")
    ap.add_argument("--key-dlls", action="store_true", help="同时解析同目录关键 DLL 的 PE 头（只读）")
    ap.add_argument("--summary", action="store_true", help="只在 stdout 打印摘要")
    ap.add_argument("--selftest", action="store_true", help="合成 PE fixture 自测壳/指纹规则（含本机真实样本可选核对）")
    a = ap.parse_args(argv)
    if a.selftest:
        return run_selftest()
    roots = a.roots or ["D:/"]
    res = scan(roots, max_depth=a.max_depth, want_key_dlls=a.key_dlls)
    if a.out_json:
        os.makedirs(os.path.dirname(os.path.abspath(a.out_json)), exist_ok=True)
        with open(a.out_json, "w", encoding="utf-8", newline="\n") as f:
            json.dump(res, f, ensure_ascii=False, indent=1)
    md = None
    if a.out_md:
        md = build_markdown(res)
        os.makedirs(os.path.dirname(os.path.abspath(a.out_md)), exist_ok=True)
        with open(a.out_md, "w", encoding="utf-8", newline="\n") as f:
            f.write(md)
    t = res["totals"]
    print("compat_scan: exes=%d pe_ok=%d err=%d x64=%d x86=%d arm64=%d protected=%d packers=%s" % (
        t["exe_files"], t["pe_ok"], t["pe_error"], t["x64"], t["x86"], t["arm64"], t["protected"], dict(res["packer_counts"])))
    for k in res["known_check"]:
        print("  known %-42s expect=%-10s found=%d -> %s" % (k["sample"], k["expected"], k["found"], k["status"]))
    if not a.out_json and not a.out_md and not a.summary:
        print(json.dumps(res, ensure_ascii=False)[:2000])
    return 0


if __name__ == "__main__":
    sys.exit(main())
