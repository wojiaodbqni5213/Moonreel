#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Moonreel 未签名 IPA 发布审计（纯标准库，Windows/Linux/macOS 均可运行）。

每次发布后对下载到的 IPA 做统一审计并留档：
  * IPA 大小 / md5 / sha256 / zip 完整性 / 条目清单
  * Info.plist 关键字段（bundle id、名称、版本、最低系统、区域、能力开关、平台、设备族）
  * 主程序与内嵌 framework 的 Mach-O 头：架构（arm64）、filetype、minOS、SDK（可区分 CI 工具链）、
    是否加密、是否有代码签名、UUID、rpaths、依赖库
  * @rpath 依赖必须在 IPA 内嵌 Frameworks/ 中可解析（防 iPad 启动期 dyld 闪退回归）
  * 包内不应出现源码/文档等多余资源（.inc/.md/.txt/.am/.c/.cpp/...）
  * 符号审计：主程序 strings 中必须出现的发布符号 + 不应出现的桌面专用符号（lua53/advhd_lua 等）

用法：
  python tools/audit_ipa.py Moonreel-unsigned.ipa
  python tools/audit_ipa.py Moonreel-unsigned.ipa --label r10-cm --json out.json --text out.txt
  python tools/audit_ipa.py Moonreel-unsigned.ipa --extra-symbols FooEngine,BarEngine
  python tools/audit_ipa.py Moonreel-unsigned.ipa --symbols FileLeftEngineShell --strict
  python tools/audit_ipa.py Moonreel-unsigned.ipa --symbol-profile r9b     # 复现 R9b 旧基线期望表
  python tools/audit_ipa.py Moonreel-unsigned.ipa --symbol-profile r10     # R10 档（30 项）
  python tools/audit_ipa.py --list-symbols                                  # 打印各档期望表
  python tools/audit_ipa.py --selftest                                      # 离线自测（合成 IPA，正负样例）
退出码：0 = PASS（允许 WARN，除非 --strict）；1 = FAIL；2 = 文件不可读/损坏/参数错误。

R11-06：新增 R10 符号期望表（SYMBOL_PROFILES：r9b / r10 / latest）；默认档 latest = r10，只增不减。
R12-04：新增 R11 符号期望表（SYMBOL_PROFILES：r9b / r10 / r11 / latest）；默认档 latest = r11 = 30 + 23 = 53 项，
        R11_BASELINE_COUNTS 记录 R11 IPA（md5 8e172a0fdf29b793c3345bae06e6c4e4）实测 strings 子串计数；只增不减：
        r9b ⊂ r10 ⊂ r11 = latest；用 r10 档审 R11 IPA 仍 PASS（旧档不被收紧）。
发布流程统一入口见 tools/release_ipa.py（审计 + 归档 json/txt + release_ledger.json）。
"""
from __future__ import annotations

import argparse
import hashlib
import io
import json
import os
import plistlib
import posixpath
import struct
import sys
import tempfile
import zipfile
from datetime import datetime, timezone

AUDIT_VERSION = 2

# ---------------------------------------------------------------------------
# 发布期望值（Moonreel；如需临时发布其它 bundle 可用 --expect key=value 覆盖）
# ---------------------------------------------------------------------------
DEFAULT_EXPECT_INFO = {
    "CFBundleIdentifier": "com.moonreel.app",
    "CFBundleName": "Moonreel",
    "CFBundleDisplayName": "Moonreel",
    "CFBundleExecutable": "Moonreel",
    "CFBundlePackageType": "APPL",
    "MinimumOSVersion": "16.0",
    "CFBundleDevelopmentRegion": "zh-Hans",
    "CFBundleLocalizations": ["zh-Hans"],
    "GCSupportsControllerUserInteraction": True,
    "UIFileSharingEnabled": True,
    "LSSupportsOpeningDocumentsInPlace": True,
    "UIApplicationSupportsIndirectInputEvents": True,
    "UIRequiresFullScreen": True,
    "UIDeviceFamily": [1, 2],
    "DTPlatformName": "iphoneos",
    "CFBundleSupportedPlatforms": ["iPhoneOS"],
}

# Info.plist 中需要写进审计报告（文本 + JSON）的字段，按此顺序输出。
PLIST_REPORT_KEYS = [
    "CFBundleIdentifier", "CFBundleName", "CFBundleDisplayName", "CFBundleExecutable",
    "CFBundleShortVersionString", "CFBundleVersion", "CFBundlePackageType", "MinimumOSVersion",
    "CFBundleDevelopmentRegion", "CFBundleLocalizations", "UIDeviceFamily",
    "DTPlatformName", "DTPlatformVersion", "DTSDKName", "DTXcode", "DTXcodeBuild",
    "CFBundleSupportedPlatforms", "GCSupportsControllerUserInteraction", "UIFileSharingEnabled",
    "LSSupportsOpeningDocumentsInPlace", "UIApplicationSupportsIndirectInputEvents",
    "UIRequiresFullScreen", "UILaunchScreen",
]

# R9b 发布审计时逐项核对过的符号（引擎注册/桥接/新引擎/新 UI/兼容运行时/媒体）。
# 期望表「只增不减」：新档位 = 旧档位 + 本轮新增；可用 --symbols 完全替换、--extra-symbols 追加、
# --symbol-profile 选档（r9b / r10 / latest）。
R9B_REQUIRED_SYMBOLS = [
    "MoonreelApp",
    "QlieEngine", "BlackCycEngine", "TanukiEngine", "LeafEngine", "SilkyPlusEngine",
    "GameStore", "MPEG", "opus_multistream_decode", "decode_ogg_opus",
    "CompatRuntimeView", "VGOverlayLookup", "ios_font_load_for_game", "VGToolbox",
    "SaveManagerView", "GamepadSupport", "ScreenshotGalleryView", "ReportIssueView",
    "VNDBMetadataView", "VGRP1", "VGInspectGameConfig",
]

# R10 新增（R10 IPA `Moonreel-unsigned.r10-cm.ipa` md5 c170ae160cf43dc213f60a30d9e10286 实测全部命中；
# SilkyPlusEngine / BlackCycEngine 已在 R9b 基线内，不重复列）。
R10_REQUIRED_SYMBOLS = [
    "MoonstoneEngine",        # R10-11 Moonstone DATA$TOP 引擎
    "System3Engine",          # R10-14 probe-only system3
    "vg_compat",              # R10-01/02 兼容运行时（vg_compat_apply/vg_compat_probe）
    "vg_a64",                 # R10-01 A64 JIT/执行器
    "CompatRuntimeBridge",    # R10-02 iOS 兼容运行时桥
    "SaveSync",               # R10-15 多存档集/同步（.mrsync）
    "MetadataSources",        # R10-18 元数据/补丁源
    "ArtCNN",                 # R10-16 神经超分 ArtCNN C4F16
    "CuNNy",                  # R10-16 CuNNy（自训练风格版）
]

# R11 新增（R12-04；R11 IPA `Moonreel-unsigned.r11-cm.ipa` 6,106,156 B md5 8e172a0fdf29b793c3345bae06e6c4e4
# 主程序 19,859,376 B md5 d6a2f8b464225ef5d13f236af38be37b 实测 strings 命中才收；括号内为 R11 实测子串计数，
# 同表写入 R11_BASELINE_COUNTS；每条均核对 R10 IPA 计数：除 VGPatchManager（R10 x6，任务点名候选，R11 扩到 x184）外
# R10 均为 0，即确为 R11 新符号）。
R11_REQUIRED_SYMBOLS = [
    # R11-13 iOS 媒体桥接（CoreBridge.h/.mm、mpeg_video.cpp、webm_demux.cpp、WebMVideoPlayer.swift）
    "VGSoftwareVideo",          # x27   MPEG-1 PS 软解帧源（pl_mpeg，BGRA8 零拷贝）
    "VGWebMDemuxer",            # x32   WebM/Matroska EBML 解复用桥（vpC/av1C 配置）
    "VGDecodeAudioFileAtPath",  # x1    decode_audio_file_auto → 交错 int16 PCM 桥
    "VGWebMHardwarePlayer",     # x49   VideoToolbox VP9/AV1 硬解播放器
    "WebMVideoPlayer",          # x3    源文件名（Swift 调试串）
    "decodeNextFrameWithError", # x3    ObjC selector；R11 Swift 调用名修正 c58a87d（不是 decodeNextFrame(withError:)）
    "readNextVideoPacket",      # x3    VGWebMDemuxer 视频包读取
    "readNextAudioPacket",      # x2    VGWebMDemuxer 音频包读取
    "decode_audio_file_auto",   # x2    core 音频解码自动派发（WAV/Ogg/MIDI/AAC）
    "webm_demux",               # x5    core WebM/Matroska 解复用模块
    # R11-18 神经超分防护（MetalNeuralGuard.swift，离线自测 345/0）
    "MetalNeuralGuard",         # x121  动态降级冷却/首帧保护
    "VGNeuralDegradeMode",      # x119  降级档位枚举
    # R11-17 存读档同步后端（SaveSyncBackends.swift，WebDAV + S3 兼容）
    "SaveSyncBackends",         # x2    R11 新源文件（Swift 调试串/日志前缀）
    "VGSyncHTTP",               # x29   同步 HTTP + 同源重定向校验
    "VGSyncURLCodec",           # x6
    "VGSyncValidation",         # x12
    "VGDAVMultistatusParser",   # x38   WebDAV PROPFIND 解析
    "VGS3Signer",               # x13   S3 SigV4 签名
    "VGS3ListParser",           # x33   S3 ListObjectsV2 解析
    "VGS3Object",               # x23
    "VGS3ListResult",           # x15
    # R11-19/20 补丁计划（R10 已有 VGPatchManager x6、VGPatchPlan x81，R11 扩到 x184；VGPatchPlan 属 R10 期不收）
    "VGPatchManager",           # x184  VGEMU_PATCH_PLAN → patch_plan.cpp 导出/消费
    "patch_plan",               # x11   core 补丁计划（test_patch_plan 53/0、集成 11/0）
]

SYMBOL_PROFILES = {
    "r9b": list(R9B_REQUIRED_SYMBOLS),
    "r10": list(R9B_REQUIRED_SYMBOLS) + list(R10_REQUIRED_SYMBOLS),
    "r11": list(R9B_REQUIRED_SYMBOLS) + list(R10_REQUIRED_SYMBOLS) + list(R11_REQUIRED_SYMBOLS),
}
SYMBOL_PROFILES["latest"] = list(SYMBOL_PROFILES["r11"])
DEFAULT_SYMBOL_PROFILE = "latest"
DEFAULT_REQUIRED_SYMBOLS = list(SYMBOL_PROFILES[DEFAULT_SYMBOL_PROFILE])

# R10 IPA 实测的 strings 子串计数（仅作基线留档/对比，不单独判 FAIL；命中数降为 0 由 symbols_required 判定）。
R10_BASELINE_COUNTS = {
    "MoonstoneEngine": 19, "System3Engine": 13, "SilkyPlusEngine": 17, "BlackCycEngine": 28,
    "vg_compat": 7, "vg_a64": 1, "CompatRuntimeBridge": 5, "SaveSync": 226, "MetadataSources": 262,
    "ArtCNN": 3, "CuNNy": 3,
}

# R11 IPA 实测的 strings 子串计数（R12-04；raw 字节子串计数与 ASCII strings 命中串数一致）。
# 仅留档/对比：below_r11_baseline 只进 JSON/文本备注，不单独判 FAIL；降为 0 由 symbols_required 判 FAIL。
# 观测方法见 G:/VGEmuTmp/r12/R12-04/work/measure_r11_vs_r10.py（R9b/R10/R11 三包并测）。
R11_BASELINE_COUNTS = {
    "VGSoftwareVideo": 27, "VGWebMDemuxer": 32, "VGDecodeAudioFileAtPath": 1, "VGWebMHardwarePlayer": 49,
    "WebMVideoPlayer": 3, "decodeNextFrameWithError": 3, "readNextVideoPacket": 3, "readNextAudioPacket": 2,
    "decode_audio_file_auto": 2, "webm_demux": 5,
    "MetalNeuralGuard": 121, "VGNeuralDegradeMode": 119,
    "SaveSyncBackends": 2, "VGSyncHTTP": 29, "VGSyncURLCodec": 6, "VGSyncValidation": 12,
    "VGDAVMultistatusParser": 38, "VGS3Signer": 13, "VGS3ListParser": 33, "VGS3Object": 23, "VGS3ListResult": 15,
    "VGPatchManager": 184, "patch_plan": 11,
}

# 桌面专用、iOS target 已排除的符号：不应出现在设备二进制里（Lua 5.3 宿主 loslib.c 用了 iOS 不可用的 system()）。
# R11-13 起 pl_mpeg（MPEG-1 软解，MIT，跨平台）经 core/src/mpeg_video.cpp 编入 iOS（VGSoftwareVideo），
# 不再是禁止符号；调试路径里的 "pl_mpeg.c" 属于正常产物。
DEFAULT_FORBIDDEN_SYMBOLS = [
    "luaL_newstate", "luaL_openlibs", "lua53", "advhd_lua",
]

# 包内不应出现的多余资源扩展名（XcodeGen 未知扩展名会被拷进 .app；project.yml 已 excludes）。
FORBIDDEN_RESOURCE_EXTS = {".inc", ".md", ".txt", ".am"}
# 源码扩展名出现在 IPA 里说明打包配置回归。
SOURCE_RESOURCE_EXTS = {".c", ".cc", ".cpp", ".cxx", ".h", ".hpp", ".hh", ".m", ".mm", ".swift", ".py", ".sh", ".lua", ".map"}

# ---------------------------------------------------------------------------
# Mach-O 常量
# ---------------------------------------------------------------------------
MH_MAGIC = 0xfeedface
MH_MAGIC_64 = 0xfeedfacf
FAT_MAGIC = 0xcafebabe
FAT_MAGIC_64 = 0xcafebabf

CPU_NAMES = {
    0x0100000C: "arm64", 0x01000007: "x86_64", 7: "i386", 12: "arm", 0x0200000C: "arm64_32",
    0x0100000E: "arm64e",
}
FILE_TYPES = {1: "object", 2: "execute", 6: "dylib", 8: "bundle", 10: "dSYM", 11: "kext"}
PLATFORMS = {1: "macOS", 2: "iOS", 3: "tvOS", 4: "watchOS", 6: "visionOS", 7: "iOS-simulator", 8: "tvOS-simulator"}

LC_REQ_DYLD = 0x80000000
LC_SEGMENT = 0x1
LC_SEGMENT_64 = 0x19
LC_LOAD_DYLIB = 0xC
LC_ID_DYLIB = 0xD
LC_LOAD_WEAK_DYLIB = 0x18 | LC_REQ_DYLD
LC_SEGMENT_SPLIT_INFO = 0x1E
LC_CODE_SIGNATURE = 0x1D
LC_REEXPORT_DYLIB = 0x1F | LC_REQ_DYLD
LC_LAZY_LOAD_DYLIB = 0x20
LC_ENCRYPTION_INFO = 0x21
LC_LOAD_UPWARD_DYLIB = 0x23 | LC_REQ_DYLD
LC_VERSION_MIN_MACOSX = 0x24
LC_VERSION_MIN_IPHONEOS = 0x25
LC_VERSION_MIN_TVOS = 0x2F
LC_VERSION_MIN_WATCHOS = 0x30
LC_BUILD_VERSION = 0x32
LC_RPATH = 0x1C | LC_REQ_DYLD
LC_ENCRYPTION_INFO_64 = 0x2C
LC_UUID = 0x1B

DYLIB_KINDS = {
    LC_LOAD_DYLIB: "load",
    LC_LOAD_WEAK_DYLIB: "weak",
    LC_REEXPORT_DYLIB: "reexport",
    LC_LAZY_LOAD_DYLIB: "lazy",
    LC_LOAD_UPWARD_DYLIB: "upward",
}


def fmt_version(v: int) -> str:
    """Mach-O version (xxxx.yy.zz nibbles) -> 'X.Y.Z'，去掉多余尾零（16.0.0 -> 16.0）。"""
    major, minor, patch = (v >> 16) & 0xFFFF, (v >> 8) & 0xFF, v & 0xFF
    if patch:
        return "%d.%d.%d" % (major, minor, patch)
    return "%d.%d" % (major, minor)


def _cstr(data: bytes, start: int) -> str:
    end = data.find(b"\0", start)
    if end < 0:
        end = len(data)
    return data[start:end].decode("utf-8", "replace")


def _parse_thin(data: bytes, endian: str, is64: bool) -> dict:
    magic = struct.unpack_from(endian + "I", data, 0)[0]
    if is64:
        cpu, _cpusub, filetype, ncmds, sizeofcmds, flags = struct.unpack_from(endian + "IIIIII", data, 4)
        off = 32
    else:
        cpu, _cpusub, filetype, ncmds, sizeofcmds, flags = struct.unpack_from(endian + "IIIIII", data, 4)
        off = 28
    info = {
        "magic": hex(magic), "is_64": is64, "arch": CPU_NAMES.get(cpu, "cpu_%#x" % cpu),
        "cpu_type": cpu, "file_type": FILE_TYPES.get(filetype, "type_%d" % filetype),
        "file_type_code": filetype, "flags": hex(flags), "ncmds": ncmds,
        "min_os": None, "sdk": None, "platform": None, "source": "LC_BUILD_VERSION",
        "uuid": None, "encrypted": False, "cryptid": 0, "code_signature": False,
        "install_name": None, "deps": [], "rpaths": [], "text_vmsize": 0,
    }
    for _ in range(ncmds):
        if off + 8 > len(data):
            break
        cmd, cmdsize = struct.unpack_from(endian + "II", data, off)
        if cmdsize < 8 or off + cmdsize > len(data):
            break
        if cmd == LC_SEGMENT_64:
            segname, vmaddr, vmsize, fileoff, filesize = struct.unpack_from(endian + "16sQQQQ", data, off + 8)
            if segname.rstrip(b"\0") == b"__TEXT":
                info["text_vmsize"] = vmsize
        elif cmd == LC_SEGMENT:
            segname, vmaddr, vmsize, fileoff, filesize = struct.unpack_from(endian + "16sIIII", data, off + 8)
            if segname.rstrip(b"\0") == b"__TEXT":
                info["text_vmsize"] = vmsize
        elif cmd == LC_BUILD_VERSION:
            plat, minos, sdk, ntools = struct.unpack_from(endian + "IIII", data, off + 8)
            info["platform"] = PLATFORMS.get(plat, "platform_%d" % plat)
            info["min_os"], info["sdk"] = fmt_version(minos), fmt_version(sdk)
            info["source"] = "LC_BUILD_VERSION"
        elif cmd == LC_VERSION_MIN_IPHONEOS:
            v, sdk = struct.unpack_from(endian + "II", data, off + 8)
            info.update(platform="iOS", min_os=fmt_version(v), sdk=fmt_version(sdk), source="LC_VERSION_MIN_IPHONEOS")
        elif cmd == LC_VERSION_MIN_MACOSX:
            v, sdk = struct.unpack_from(endian + "II", data, off + 8)
            info.update(platform="macOS", min_os=fmt_version(v), sdk=fmt_version(sdk), source="LC_VERSION_MIN_MACOSX")
        elif cmd in (LC_VERSION_MIN_TVOS, LC_VERSION_MIN_WATCHOS):
            v, sdk = struct.unpack_from(endian + "II", data, off + 8)
            info.update(min_os=fmt_version(v), sdk=fmt_version(sdk), source="LC_VERSION_MIN_*")
        elif cmd == LC_UUID:
            raw = data[off + 8:off + 24]
            if len(raw) == 16:
                h = raw.hex().upper()
                info["uuid"] = "%s-%s-%s-%s-%s" % (h[0:8], h[8:12], h[12:16], h[16:20], h[20:32])
        elif cmd in (LC_ENCRYPTION_INFO, LC_ENCRYPTION_INFO_64):
            _cryptoff, _cryptsize, cryptid = struct.unpack_from(endian + "III", data, off + 8)
            info["cryptid"] = cryptid
            info["encrypted"] = cryptid != 0
        elif cmd == LC_CODE_SIGNATURE:
            info["code_signature"] = True
        elif cmd == LC_ID_DYLIB:
            so = struct.unpack_from(endian + "I", data, off + 8)[0]
            info["install_name"] = _cstr(data, off + so)
        elif cmd in DYLIB_KINDS:
            so = struct.unpack_from(endian + "I", data, off + 8)[0]
            info["deps"].append({"name": _cstr(data, off + so), "kind": DYLIB_KINDS[cmd]})
        elif cmd == LC_RPATH:
            so = struct.unpack_from(endian + "I", data, off + 8)[0]
            info["rpaths"].append(_cstr(data, off + so))
        off += cmdsize
    return info


def inspect_macho(data: bytes) -> dict:
    """解析 thin/fat Mach-O，返回 {'archs': [...], 'slices': [每 slice 的摘要]}。"""
    if len(data) < 32:
        raise ValueError("binary too small for Mach-O (%d bytes)" % len(data))
    magic_le = struct.unpack_from("<I", data, 0)[0]
    slices = []
    if magic_le in (MH_MAGIC, MH_MAGIC_64):
        slices.append(_parse_thin(data, "<", magic_le == MH_MAGIC_64))
    elif magic_le in (FAT_MAGIC, FAT_MAGIC_64):
        # fat header 是大端
        nfat = struct.unpack_from(">I", data, 4)[0]
        if magic_le == FAT_MAGIC:
            fat64 = False
            fmt, step, base = ">iiIII", 20, 8
        else:
            fat64 = True
            fmt, step, base = ">iiQQII", 32, 8
        for i in range(nfat):
            pos = base + i * step
            if fat64:
                cpu, sub, offset, size, align, _res = struct.unpack_from(fmt, data, pos)
            else:
                cpu, sub, offset, size, align = struct.unpack_from(fmt, data, pos)
            blob = data[offset:offset + size]
            if len(blob) < 32:
                continue
            m = struct.unpack_from("<I", blob, 0)[0]
            if m in (MH_MAGIC, MH_MAGIC_64):
                slices.append(_parse_thin(blob, "<", m == MH_MAGIC_64))
    else:
        # 可能是大端 thin Mach-O（PowerPC 等），这里只报不支持
        raise ValueError("unsupported Mach-O magic %#010x" % magic_le)
    return {"archs": [s["arch"] for s in slices] or ["unknown"], "slices": slices}


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def md5_bytes(data: bytes) -> str:
    return hashlib.md5(data).hexdigest()


def human_size(n: int) -> str:
    if n >= 1024 * 1024:
        return "%s bytes (%.2f MiB)" % ("{:,}".format(n), n / 1048576.0)
    if n >= 1024:
        return "%s bytes (%.1f KiB)" % ("{:,}".format(n), n / 1024.0)
    return "%s bytes" % "{:,}".format(n)


def _jsonable(v):
    if isinstance(v, dict):
        return {str(k): _jsonable(x) for k, x in v.items()}
    if isinstance(v, (list, tuple)):
        return [_jsonable(x) for x in v]
    if isinstance(v, (bytes, bytearray)):
        return "hex:" + bytes(v).hex()
    if isinstance(v, (str, int, float, bool)) or v is None:
        return v
    return str(v)


def _value_matches(actual, expected) -> bool:
    if isinstance(expected, bool):
        return isinstance(actual, bool) and actual == expected
    if isinstance(expected, list):
        return isinstance(actual, list) and actual == expected
    if isinstance(expected, int):
        return isinstance(actual, int) and not isinstance(actual, bool) and actual == expected
    return actual == expected


class Report:
    def __init__(self, label=None):
        self.label = label
        self.checks = []

    def add(self, cid: str, status: str, detail: str):
        assert status in ("PASS", "FAIL", "WARN")
        self.checks.append({"id": cid, "status": status, "detail": detail})

    def counts(self):
        c = {"PASS": 0, "FAIL": 0, "WARN": 0}
        for x in self.checks:
            c[x["status"]] += 1
        return c


# ---------------------------------------------------------------------------
# 依赖解析
# ---------------------------------------------------------------------------
def _resolve_in_bundle(dep: str, loader_rel_dir: str, rpaths, zip_names):
    """把依赖路径按 loader 的 rpaths 解析成 IPA 内 app 相对路径；系统路径直接算 OK。

    返回 (state, resolved)：state in {'system', 'ok', 'missing', 'unresolved'}。
    """
    if dep.startswith("/usr/lib/") or dep.startswith("/System/Library/"):
        return "system", None
    if dep.startswith("@rpath/"):
        rest = dep[len("@rpath/"):]
        tried = []
        system_cand = None
        for rp in rpaths:
            if rp.startswith("@executable_path"):
                base = posixpath.normpath(rp[len("@executable_path"):].lstrip("/") or ".")
                cand = posixpath.normpath(posixpath.join(base, rest)).lstrip("./")
            elif rp.startswith("@loader_path"):
                base = posixpath.normpath(posixpath.join(loader_rel_dir, rp[len("@loader_path"):].lstrip("/") or "."))
                cand = posixpath.normpath(posixpath.join(base, rest)).lstrip("./")
            elif rp.startswith("/"):
                # 绝对 rpath（/usr/lib/swift 等）指向系统目录：候选系统库；若包内 rpath 能命中仍以包内为准
                abs_cand = posixpath.normpath(posixpath.join(rp, rest))
                tried.append(abs_cand)
                if abs_cand.startswith("/usr/lib/") or abs_cand.startswith("/System/Library/"):
                    system_cand = abs_cand
                continue
            else:
                continue
            tried.append(cand)
            if cand in zip_names:
                return "ok", cand
        if system_cand:
            return "system", system_cand
        return "missing", tried
    if dep.startswith("@loader_path/"):
        cand = posixpath.normpath(posixpath.join(loader_rel_dir, dep[len("@loader_path/"):])).lstrip("./")
        return ("ok", cand) if cand in zip_names else ("missing", [cand])
    if dep.startswith("@executable_path/"):
        cand = posixpath.normpath(dep[len("@executable_path/"):]).lstrip("./")
        return ("ok", cand) if cand in zip_names else ("missing", [cand])
    return "unresolved", None


def _deps_audit(report: Report, prefix: str, label: str, macho: dict, loader_rel_dir: str, rpaths, zip_names) -> list:
    """检查一个 Mach-O 的依赖；返回解析结果列表（用于报告）。"""
    out = []
    for dep in macho.get("deps", []):
        kind = dep["kind"]
        strong = kind != "weak"
        state, resolved = _resolve_in_bundle(dep["name"], loader_rel_dir, rpaths, zip_names)
        out.append({"name": dep["name"], "kind": kind, "state": state, "resolved": resolved})
        if state == "ok":
            continue
        if state == "system":
            continue
        if state == "unresolved":
            report.add("%s_dep_only_system_or_rpath" % prefix, "WARN",
                       "%s: 非系统/非 @rpath 依赖 %s（未校验）" % (label, dep["name"]))
            continue
        # missing
        status = "FAIL" if strong else "WARN"
        report.add("%s_dep_resolved:%s" % (prefix, dep["name"]), status,
                   "%s: %s 依赖 %s 在 IPA 内无法解析（rpaths=%s, loader=%s, tried=%s）" % (
                       label, kind, dep["name"], rpaths, loader_rel_dir, resolved))
    return out


# ---------------------------------------------------------------------------
# 主审计
# ---------------------------------------------------------------------------
def audit_ipa(path: str, label=None, expect_overrides=None, expect_version=None,
              required_symbols=None, forbidden_symbols=None, strict=False,
              symbol_profile=None) -> dict:
    report = Report(label)
    profile = symbol_profile or DEFAULT_SYMBOL_PROFILE
    if required_symbols is None and profile not in SYMBOL_PROFILES:
        raise ValueError("unknown symbol profile: %r (expected one of %s)" % (profile, sorted(SYMBOL_PROFILES)))
    expect = dict(DEFAULT_EXPECT_INFO)
    if expect_overrides:
        for k, v in expect_overrides.items():
            expect[k] = v
    if expect_version is not None:
        expect["CFBundleShortVersionString"] = expect_version

    try:
        with open(path, "rb") as f:
            raw = f.read()
    except OSError as e:
        raise RuntimeError("cannot read IPA: %s" % e)

    result = {
        "audit_version": AUDIT_VERSION,
        "generated_at": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "auditor": "tools/audit_ipa.py",
        "label": label,
        "file": {
            "path": os.path.abspath(path), "name": os.path.basename(path),
            "size_bytes": len(raw), "size_human": human_size(len(raw)),
            "md5": md5_bytes(raw), "sha256": sha256_bytes(raw),
        },
        "zip": {}, "bundle": {}, "info_plist": {}, "binary": None, "frameworks": [],
        "entries": [], "symbols": {}, "symbol_profile": profile,
        "checks": report.checks, "summary": {},
    }

    # ---- zip ---------------------------------------------------------------
    try:
        zf = zipfile.ZipFile(io.BytesIO(raw))
    except zipfile.BadZipFile as e:
        raise RuntimeError("not a zip/IPA: %s" % e)
    bad = zf.testzip()
    infos = zf.infolist()
    names = [i.filename for i in infos]
    name_set = set(names)
    files = [i for i in infos if not i.is_dir()]
    dirs = [i for i in infos if i.is_dir()]
    result["zip"] = {
        "integrity": "ok" if bad is None else "bad_crc:%s" % bad,
        "entries": len(infos), "files": len(files), "dirs": len(dirs),
    }
    result["entries"] = [{"name": i.filename, "size": i.file_size, "compressed": i.compress_size, "crc": "%08x" % i.CRC} for i in infos]
    report.add("zip_integrity", "PASS" if bad is None else "FAIL",
               "zip entries=%d files=%d dirs=%d crc=%s" % (len(infos), len(files), len(dirs), "ok" if bad is None else "bad:%s" % bad))
    if bad is not None:
        return _finalize(result, report, strict)

    # ---- bundle / Info.plist ------------------------------------------------
    plist_candidates = [n for n in names if n.count("/") == 2 and n.endswith(".app/Info.plist") and n.startswith("Payload/")]
    if len(plist_candidates) != 1:
        report.add("bundle_single_app", "FAIL", "期望 Payload/<name>.app/Info.plist 恰好 1 个，实际 %r" % (plist_candidates,))
        return _finalize(result, report, strict)
    plist_name = plist_candidates[0]
    app_dir = plist_name.rsplit("/", 1)[0]  # Payload/Moonreel.app
    app_rel = app_dir[len("Payload/"):] if app_dir.startswith("Payload/") else app_dir
    try:
        pl = plistlib.loads(zf.read(plist_name))
    except Exception as e:
        report.add("info_plist_parse", "FAIL", "Info.plist 解析失败: %s" % e)
        return _finalize(result, report, strict)
    report.add("bundle_single_app", "PASS", "Payload 下恰好 1 个应用: %s" % app_dir)
    result["bundle"]["app_dir"] = app_dir
    # app 内相对路径集合（依赖 @rpath 解析用 app 相对路径比对）
    app_names = {n[len(app_dir) + 1:] for n in names if n.startswith(app_dir + "/")}

    info_report = {}
    for k in PLIST_REPORT_KEYS:
        if k in pl:
            info_report[k] = _jsonable(pl[k])
    result["info_plist"] = info_report
    result["info_plist_all_keys"] = sorted(pl.keys())

    # 期望字段逐项比对
    mismatches = []
    for k, exp in expect.items():
        act = pl.get(k, "<missing>")
        if not _value_matches(act, exp):
            mismatches.append("%s expected=%r got=%r" % (k, exp, _jsonable(act)))
    if mismatches:
        report.add("info_plist_expected", "FAIL", "; ".join(mismatches))
    else:
        report.add("info_plist_expected", "PASS", "%d 个期望字段全部匹配（bundle=%s name=%s version=%s build=%s minOS=%s region=%s）" % (
            len(expect), pl.get("CFBundleIdentifier"), pl.get("CFBundleName"),
            pl.get("CFBundleShortVersionString"), pl.get("CFBundleVersion"),
            pl.get("MinimumOSVersion"), pl.get("CFBundleDevelopmentRegion")))
    for k in ("CFBundleIdentifier", "CFBundleName", "CFBundleShortVersionString", "CFBundleVersion", "MinimumOSVersion"):
        if not pl.get(k):
            report.add("info_plist_has_%s" % k, "FAIL", "Info.plist 缺少 %s" % k)

    # ---- executable ---------------------------------------------------------
    exe_name = pl.get("CFBundleExecutable") or app_dir.rsplit("/", 1)[-1][:-4]
    exe_path = "%s/%s" % (app_dir, exe_name)
    result["bundle"]["executable"] = exe_name
    result["bundle"]["executable_path"] = exe_path
    if exe_path not in name_set:
        report.add("main_binary_present", "FAIL", "主程序不存在: %s" % exe_path)
        return _finalize(result, report, strict)
    exe_bytes = zf.read(exe_path)
    result["bundle"].update({"executable_size": len(exe_bytes), "executable_md5": md5_bytes(exe_bytes),
                             "executable_sha256": sha256_bytes(exe_bytes)})
    report.add("main_binary_present", "PASS", "%s %s md5=%s" % (exe_name, human_size(len(exe_bytes)), md5_bytes(exe_bytes)))

    try:
        macho = inspect_macho(exe_bytes)
    except Exception as e:
        report.add("main_binary_macho", "FAIL", "Mach-O 解析失败: %s" % e)
        return _finalize(result, report, strict)

    primary = macho["slices"][0]
    result["binary"] = {
        "archs": macho["archs"], "slices": macho["slices"],
        "min_os": primary.get("min_os"), "sdk": primary.get("sdk"), "platform": primary.get("platform"),
        "file_type": primary.get("file_type"), "encrypted": primary.get("encrypted"),
        "code_signature": primary.get("code_signature"), "uuid": primary.get("uuid"),
        "rpaths": primary.get("rpaths"), "text_vmsize": primary.get("text_vmsize"),
    }
    archs = macho["archs"]
    if archs == ["arm64"]:
        report.add("main_binary_arch", "PASS", "archs=%s filetype=%s" % ("+".join(archs), primary.get("file_type")))
    elif "arm64" in archs:
        report.add("main_binary_arch", "WARN", "含 arm64 但同时含其它 slice: %s" % "+".join(archs))
    else:
        report.add("main_binary_arch", "FAIL", "缺少 arm64 slice: %s" % "+".join(archs))
    if primary.get("file_type") != "execute":
        report.add("main_binary_filetype", "FAIL", "主程序 filetype=%s（应为 execute）" % primary.get("file_type"))
    if primary.get("encrypted"):
        report.add("main_binary_not_encrypted", "FAIL", "主程序带 LC_ENCRYPTION_INFO cryptid=%s（未签名构建不应加密）" % primary.get("cryptid"))
    else:
        report.add("main_binary_not_encrypted", "PASS", "cryptid=0")
    # 二进制 minOS 应与 Info.plist MinimumOSVersion 一致（不一致只 WARN，供人工确认）
    pl_min = str(pl.get("MinimumOSVersion", ""))
    bin_min = primary.get("min_os") or ""
    if pl_min and bin_min and pl_min != bin_min:
        report.add("main_binary_min_os", "WARN", "Mach-O minOS=%s 与 Info.plist MinimumOSVersion=%s 不一致" % (bin_min, pl_min))
    elif bin_min:
        report.add("main_binary_min_os", "PASS", "Mach-O minOS=%s == Info.plist MinimumOSVersion=%s" % (bin_min, pl_min))
    result["binary"]["code_signature_present"] = bool(primary.get("code_signature"))

    # ---- 主程序依赖（@rpath 必须能解析到包内 framework）----------------------
    exe_dir_rel = ""  # 主程序位于 app 根
    deps_report = _deps_audit(report, "main", exe_name, primary, exe_dir_rel, primary.get("rpaths", []), app_names)
    result["binary"]["deps"] = deps_report
    rpath_resolved = [d for d in deps_report if d["kind"] != "weak" and d["name"].startswith("@rpath/")]
    unresolved = [d["name"] for d in rpath_resolved if d["state"] != "ok"]
    if unresolved:
        report.add("main_binary_rpath_resolved", "FAIL", "主程序 @rpath 依赖未解析: %s" % unresolved)
    elif rpath_resolved:
        report.add("main_binary_rpath_resolved", "PASS", "@rpath 依赖全部在包内解析: %s" % [
            "%s -> %s" % (d["name"], d["resolved"]) for d in rpath_resolved])
    else:
        report.add("main_binary_rpath_resolved", "WARN", "主程序无 @rpath 依赖")

    # ---- 包内多余资源 -------------------------------------------------------
    suspicious = []
    other_unknown = []
    allowed_root = {"Info.plist", "PkgInfo", exe_name}
    for i in files:
        n = i.filename
        if not n.startswith(app_dir + "/"):
            continue
        rel = n[len(app_dir) + 1:]
        ext = os.path.splitext(rel)[1].lower()
        if ext in FORBIDDEN_RESOURCE_EXTS or ext in SOURCE_RESOURCE_EXTS:
            suspicious.append("%s (%d B)" % (rel, i.file_size))
            continue
        top = rel.split("/", 1)[0]
        if rel in allowed_root:
            continue
        if rel.startswith("Frameworks/"):
            continue
        if top.endswith(".bundle"):
            # SwiftPM 资源包只允许已知元数据 + 运行期资产；可疑扩展名已在上方拦截
            if rel.endswith("Info.plist") or rel.endswith(".xcprivacy"):
                continue
            other_unknown.append("%s (bundle resource, %d B)" % (rel, i.file_size))
            continue
        other_unknown.append("%s (%d B)" % (rel, i.file_size))
    stray = [n for n in names if not n.startswith("Payload/") and n not in ("",)]
    mac_junk = [n for n in names if n.startswith("__MACOSX") or n.endswith(".DS_Store")]
    if suspicious or stray or mac_junk:
        detail = []
        if suspicious:
            detail.append("多余源码/文档资源: %s" % suspicious)
        if stray:
            detail.append("Payload 之外条目: %s" % stray[:10])
        if mac_junk:
            detail.append("macOS 垃圾条目: %s" % mac_junk[:10])
        report.add("bundle_no_extra_resources", "FAIL", "; ".join(detail))
    else:
        report.add("bundle_no_extra_resources", "PASS", "无 .inc/.md/.txt/.am/源码 等多余资源（共 %d 个文件）" % len(files))
    if other_unknown:
        report.add("bundle_other_root_entries", "WARN", "包内出现未归类条目（人工确认）: %s" % other_unknown)
    result["bundle"]["extra_resources"] = suspicious
    result["bundle"]["other_entries"] = other_unknown

    # ---- 内嵌 Frameworks ----------------------------------------------------
    fw_prefix = app_dir + "/Frameworks/"
    # 从文件条目推导（不依赖 zip 是否显式保存目录条目）
    fw_dirs = sorted({n[len(fw_prefix):].split("/", 1)[0] for n in names
                      if n.startswith(fw_prefix) and len(n) > len(fw_prefix) and n[len(fw_prefix):].strip("/") != ""})
    embedded_ok = []
    for fw in fw_dirs:
        entry = {"name": fw, "type": "other", "binaries": []}
        if fw.endswith(".framework"):
            entry["type"] = "framework"
            fw_plist_path = fw_prefix + fw + "/Info.plist"
            fw_bin_name = fw[:-len(".framework")]
            if fw_plist_path in name_set:
                try:
                    fwp = plistlib.loads(zf.read(fw_plist_path))
                    fw_bin_name = fwp.get("CFBundleExecutable") or fw_bin_name
                    entry["plist"] = {k: _jsonable(fwp.get(k)) for k in ("CFBundleIdentifier", "CFBundleName", "CFBundleExecutable", "CFBundleShortVersionString", "CFBundleVersion", "MinimumOSVersion") if k in fwp}
                except Exception as e:
                    report.add("framework_plist:%s" % fw, "WARN", "framework Info.plist 解析失败: %s" % e)
            fw_bin_path = fw_prefix + fw + "/" + fw_bin_name
            if fw_bin_path not in name_set:
                report.add("framework_binary:%s" % fw, "FAIL", "framework 可执行文件缺失: %s" % fw_bin_path)
                result["frameworks"].append(entry)
                continue
            fw_bytes = zf.read(fw_bin_path)
            try:
                fm = inspect_macho(fw_bytes)
            except Exception as e:
                report.add("framework_macho:%s" % fw, "FAIL", "framework Mach-O 解析失败: %s" % e)
                result["frameworks"].append(entry)
                continue
            fp = fm["slices"][0]
            loader_rel_dir = posixpath.dirname(fw_bin_path[len(app_dir) + 1:])  # Frameworks/X.framework
            fw_deps = _deps_audit(report, "framework:%s" % fw, fw_bin_path.split("/")[-1], fp, loader_rel_dir, fp.get("rpaths", []), app_names)
            binfo = {"path": fw_bin_path, "size": len(fw_bytes), "md5": md5_bytes(fw_bytes), "sha256": sha256_bytes(fw_bytes),
                     "archs": fm["archs"], "file_type": fp.get("file_type"), "min_os": fp.get("min_os"), "sdk": fp.get("sdk"),
                     "platform": fp.get("platform"), "encrypted": fp.get("encrypted"), "code_signature": fp.get("code_signature"),
                     "install_name": fp.get("install_name"), "rpaths": fp.get("rpaths"), "deps": fw_deps}
            entry["binaries"].append(binfo)
            fw_ok = True
            if fm["archs"] != ["arm64"]:
                report.add("framework_arch:%s" % fw, "FAIL", "framework archs=%s（应为 arm64）" % "+".join(fm["archs"]))
                fw_ok = False
            if fp.get("file_type") != "dylib":
                report.add("framework_filetype:%s" % fw, "FAIL", "framework filetype=%s（应为 dylib）" % fp.get("file_type"))
                fw_ok = False
            if fp.get("encrypted"):
                report.add("framework_not_encrypted:%s" % fw, "FAIL", "framework 被加密")
                fw_ok = False
            if fw_ok:
                embedded_ok.append(fw)
        else:
            # Frameworks/ 下直接放的 dylib 或其它条目
            bin_path = fw_prefix + fw
            if bin_path in name_set:
                b = zf.read(bin_path)
                try:
                    bm = inspect_macho(b)
                    entry["type"] = "dylib"
                    entry["binaries"].append({"path": bin_path, "size": len(b), "md5": md5_bytes(b), "archs": bm["archs"],
                                              "file_type": bm["slices"][0].get("file_type"), "min_os": bm["slices"][0].get("min_os")})
                    report.add("framework_entry:%s" % fw, "WARN", "Frameworks/%s 不是 .framework（已按二进制识别: %s）" % (fw, bm["archs"]))
                except Exception:
                    report.add("framework_entry:%s" % fw, "WARN", "Frameworks/%s 非 Mach-O 条目" % fw)
            else:
                report.add("framework_entry:%s" % fw, "WARN", "Frameworks/%s 是目录条目，未识别" % fw)
        result["frameworks"].append(entry)
    if embedded_ok:
        report.add("frameworks_embedded", "PASS", "内嵌 framework 全部 arm64 dylib: %s" % embedded_ok)
    elif fw_dirs:
        report.add("frameworks_embedded", "WARN", "Frameworks/ 存在但未识别到有效 framework")
    else:
        report.add("frameworks_embedded", "PASS", "无内嵌 framework（主程序不依赖 @rpath framework）")

    # ---- 符号审计 -----------------------------------------------------------
    if required_symbols is None:
        required = list(SYMBOL_PROFILES[profile])
    else:
        required = list(required_symbols)
    forbidden = list(DEFAULT_FORBIDDEN_SYMBOLS if forbidden_symbols is None else forbidden_symbols)
    req_counts = {}
    missing = []
    for sym in required:
        c = exe_bytes.count(sym.encode("utf-8"))
        req_counts[sym] = c
        if c == 0:
            missing.append(sym)
    forb_counts = {sym: exe_bytes.count(sym.encode("utf-8")) for sym in forbidden}
    forb_hit = [sym for sym, c in forb_counts.items() if c > 0]
    baseline_r10 = {sym: R10_BASELINE_COUNTS[sym] for sym in required if sym in R10_BASELINE_COUNTS}
    baseline_r11 = {sym: R11_BASELINE_COUNTS[sym] for sym in required if sym in R11_BASELINE_COUNTS}
    # 生效基线 = R11 新符号用 R11 实测基线，R10 期符号沿用 R10 基线（只增不减：旧符号不得低于 R10 计数）。
    baseline = {}
    baseline.update(baseline_r10)
    baseline.update(baseline_r11)
    below = [sym for sym, c in req_counts.items() if sym in baseline and c < baseline[sym]]
    below_r11 = [sym for sym, c in req_counts.items() if sym in baseline_r11 and c < baseline_r11[sym]]
    result["symbols"] = {
        "profile": profile,
        "required": req_counts, "required_total": len(required), "required_present": len(required) - len(missing),
        "missing": missing,
        "forbidden": forb_counts, "forbidden_hit": forb_hit,
        "baseline": baseline, "below_baseline": below,
        "baseline_r10": baseline_r10, "below_r10_baseline": [sym for sym in below if sym in baseline_r10],
        "baseline_r11": baseline_r11, "below_r11_baseline": below_r11,
    }
    if missing:
        report.add("symbols_required", "FAIL", "缺少发布符号 %d/%d: %s" % (len(missing), len(required), missing))
    else:
        report.add("symbols_required", "PASS", "发布符号 %d/%d 全部命中（strings 子串计数，profile=%s）" % (
            len(required), len(required), profile))
    if forb_hit:
        report.add("symbols_forbidden", "FAIL", "出现桌面专用/已排除符号: %s" % ["%s x%d" % (s, forb_counts[s]) for s in forb_hit])
    else:
        report.add("symbols_forbidden", "PASS", "桌面专用符号 %d 项均未出现（%s）" % (len(forbidden), ", ".join(forbidden)))

    return _finalize(result, report, strict)


def _finalize(result: dict, report: Report, strict: bool) -> dict:
    counts = report.counts()
    verdict = "PASS"
    if counts["FAIL"] > 0 or (strict and counts["WARN"] > 0):
        verdict = "FAIL"
    result["checks"] = report.checks
    result["summary"] = {"pass": counts["PASS"], "fail": counts["FAIL"], "warn": counts["WARN"],
                         "strict": bool(strict), "verdict": verdict}
    return result


# ---------------------------------------------------------------------------
# 文本报告
# ---------------------------------------------------------------------------
def _fmt_pl(v):
    if isinstance(v, bool):
        return "true" if v else "false"
    if isinstance(v, str):
        return v
    return json.dumps(v, ensure_ascii=False)


def render_text(r: dict) -> str:
    L = []
    f = r["file"]
    L.append("=== Moonreel IPA audit (v%d) ===" % r["audit_version"])
    L.append("label       : %s" % (r.get("label") or "-"))
    L.append("generated   : %s UTC" % r["generated_at"])
    L.append("file        : %s" % f["path"])
    L.append("size        : %s" % f["size_human"])
    L.append("md5         : %s" % f["md5"])
    L.append("sha256      : %s" % f["sha256"])
    z = r.get("zip") or {}
    if z:
        L.append("zip         : %s entries (%s files, %s dirs), integrity=%s" % (z.get("entries"), z.get("files"), z.get("dirs"), z.get("integrity")))
    b = r.get("bundle") or {}
    if b.get("app_dir"):
        L.append("bundle      : %s  executable=%s" % (b.get("app_dir"), b.get("executable")))
    ip = r.get("info_plist") or {}
    if ip:
        order = ["CFBundleIdentifier", "CFBundleName", "CFBundleDisplayName", "CFBundleShortVersionString", "CFBundleVersion",
                 "MinimumOSVersion", "CFBundleDevelopmentRegion", "CFBundlePackageType",
                 "GCSupportsControllerUserInteraction", "UIFileSharingEnabled", "LSSupportsOpeningDocumentsInPlace",
                 "UIApplicationSupportsIndirectInputEvents", "UIRequiresFullScreen", "UIDeviceFamily",
                 "DTPlatformName", "DTPlatformVersion", "DTSDKName", "DTXcode", "DTXcodeBuild", "CFBundleSupportedPlatforms",
                 "UILaunchScreen", "CFBundleLocalizations"]
        parts = ["%s=%s" % (k, _fmt_pl(ip[k])) for k in order if k in ip]
        L.append("Info.plist  : " + " | ".join(parts))
    bm = r.get("binary")
    if bm:
        parts = ["%s %s" % (b.get("executable"), human_size(b.get("executable_size", 0))),
                 "md5=%s" % b.get("executable_md5"), "arch=%s" % "+".join(bm.get("archs") or []),
                 "filetype=%s" % bm.get("file_type"), "minOS=%s" % bm.get("min_os"), "SDK=%s" % bm.get("sdk"),
                 "platform=%s" % bm.get("platform"), "encrypted=%s" % ("yes" if bm.get("encrypted") else "no"),
                 "code_signature=%s" % ("yes" if bm.get("code_signature") else "no"), "uuid=%s" % bm.get("uuid"),
                 "text_vmsize=%s" % bm.get("text_vmsize")]
        L.append("main binary : " + " | ".join(parts))
        strong = [d for d in bm.get("deps", []) if d["kind"] != "weak" and not d["state"] == "system"]
        rp = [d for d in bm.get("deps", []) if d["name"].startswith("@rpath/")]
        L.append("deps        : total=%d strong=%d @rpath=%s" % (len(bm.get("deps", [])), len(strong),
                 ["%s [%s] %s%s" % (d["name"], d["kind"], d["state"], (" -> " + str(d["resolved"])) if d["state"] == "ok" else "") for d in rp]))
        L.append("rpaths      : %s" % bm.get("rpaths"))
    for fw in r.get("frameworks") or []:
        for bin_ in fw.get("binaries", []):
            L.append("framework   : %s | %s %s md5=%s | arch=%s filetype=%s minOS=%s SDK=%s encrypted=%s install_name=%s" % (
                fw["name"], os.path.basename(bin_["path"]), human_size(bin_["size"]), bin_["md5"], "+".join(bin_["archs"]),
                bin_.get("file_type"), bin_.get("min_os"), bin_.get("sdk"), bin_.get("encrypted"), bin_.get("install_name")))
    entries = r.get("entries") or []
    if entries:
        L.append("entries     : %d" % len(entries))
        for e in entries:
            L.append("   %10d  %s" % (e["size"], e["name"]))
    sy = r.get("symbols") or {}
    if sy:
        L.append("symbols req : %d/%d present (profile=%s)" % (sy.get("required_present", 0), sy.get("required_total", 0), sy.get("profile")))
        base = sy.get("baseline") or sy.get("baseline_r10") or {}
        base_r11 = sy.get("baseline_r11") or {}
        for sym, c in (sy.get("required") or {}).items():
            if sym in base and c < base[sym]:
                extra = " (below %s baseline x%d)" % ("R11" if sym in base_r11 else "R10", base[sym])
            elif sym in base:
                extra = " (baseline x%d)" % base[sym]
            else:
                extra = ""
            L.append("   [%s] %-28s x%d%s" % ("ok" if c else "MISSING", sym, c, extra))
        L.append("symbols forbidden: %s" % (["%s x%d" % (s, c) for s, c in (sy.get("forbidden") or {}).items()]))
    L.append("--- checks ---")
    for c in r.get("checks", []):
        L.append("[%-4s] %-34s %s" % (c["status"], c["id"], c["detail"]))
    s = r["summary"]
    L.append("--- summary: PASS=%d FAIL=%d WARN=%d strict=%s -> VERDICT=%s ---" % (s["pass"], s["fail"], s["warn"], s["strict"], s["verdict"]))
    return "\n".join(L) + "\n"


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------
def _split_list(s):
    return [x.strip() for x in s.split(",") if x.strip()]


def _parse_expect(items):
    out = {}
    for it in items or []:
        if "=" not in it:
            raise SystemExit("--expect 需要 key=value: %r" % it)
        k, v = it.split("=", 1)
        # JSON 值（true/false/数字/数组）尝试解析，否则按字符串
        try:
            val = json.loads(v)
        except Exception:
            val = v
        out[k.strip()] = val
    return out


def make_synthetic_ipa(path, blob: bytes):
    """离线自测用：合成最小 arm64 Mach-O IPA（Info.plist 满足 DEFAULT_EXPECT_INFO；blob 作为 strings 段追加）。"""
    # 64-bit little-endian Mach-O: MH_MAGIC_64 + cputype arm64 + filetype execute + 1 条 LC_BUILD_VERSION(iOS 16.0)
    hdr = struct.pack("<IiiIIIII", 0xFEEDFACF, 0x0100000C, 0, 2, 1, 24, 0, 0)
    lc = struct.pack("<IIIIII", 0x32, 24, 2, 0x00100000, 0x00110000, 0)
    exe = hdr + lc + b"\0\0\0\0" + blob
    pl = dict(DEFAULT_EXPECT_INFO)
    pl.update({"CFBundleShortVersionString": "0.1.0", "CFBundleVersion": "1"})
    with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as z:
        z.writestr("Payload/Moonreel.app/Info.plist", plistlib.dumps(pl))
        z.writestr("Payload/Moonreel.app/PkgInfo", "APPL????")
        z.writestr("Payload/Moonreel.app/Moonreel", exe)


def _selftest() -> int:
    """离线自测：在临时目录合成最小 arm64 Mach-O IPA，验证 R9b/R10/R11 期望表 / 分档 / 只增不减 / 基线 / 禁止符号逻辑
    （无网络、无真实 IPA 依赖）。"""
    make_ipa = make_synthetic_ipa

    all_syms = SYMBOL_PROFILES["latest"]          # = r11
    r11_syms = SYMBOL_PROFILES["r11"]
    r10_syms = SYMBOL_PROFILES["r10"]
    r9b_syms = SYMBOL_PROFILES["r9b"]
    r11_only = list(R11_REQUIRED_SYMBOLS)
    cases = []
    with tempfile.TemporaryDirectory(prefix="audit_ipa_selftest_") as td:
        def run(name, blob, **kw):
            p = os.path.join(td, name + ".ipa")
            make_ipa(p, blob)
            r = audit_ipa(p, label=name, **kw)
            cases.append((name, r))
            return r

        blob_all = ("\0".join(all_syms)).encode()
        blob_r10 = ("\0".join(r10_syms)).encode()
        blob_r9b = ("\0".join(r9b_syms)).encode()
        run("full_r11_default", blob_all)                                     # 应 PASS（latest = r11，53 项）
        run("r10_blob_default_r11", blob_r10)                                 # 应 FAIL：缺 23 个 R11 新符号（只增）
        run("full_r11_profile_r10", blob_all, symbol_profile="r10")           # 应 PASS：R11 IPA 用 r10 旧档仍 PASS
        run("r10_blob_profile_r10", blob_r10, symbol_profile="r10")           # 应 PASS：R10 IPA 复现
        run("r9b_blob_profile_r9b", blob_r9b, symbol_profile="r9b")           # 应 PASS：R9b 旧基线可复现
        run("only_r9b_default", blob_r9b)                                     # 应 FAIL：缺 R10+R11 新符号
        run("r11_minus_metal_guard", ("\0".join(s for s in all_syms if s != "MetalNeuralGuard")).encode())  # 负例：单缺一个 R11 新符号
        run("forbidden_hit", blob_all + b"\0lua53\0advhd_lua\0")               # 应 FAIL
        run("extra_symbols", blob_all + b"\0FooEngineExtra\0", required_symbols=list(all_syms) + ["FooEngineExtra"])
        run("bad_manifest", blob_all + b"\0", required_symbols=list(all_syms) + ["NoSuchSymbol"], strict=False)

    def verdict(r):
        return r["summary"]["verdict"]

    def check_by_id(r, cid):
        return [c["status"] for c in r["checks"] if c["id"] == cid]

    res = {n: r for n, r in cases}
    full = res["full_r11_default"]["symbols"]
    tests = [
        ("full_r11_default PASS", verdict(res["full_r11_default"]) == "PASS" and full["required_total"] == len(all_syms)
         and full["missing"] == [] and len(all_syms) == len(r9b_syms) + len(R10_REQUIRED_SYMBOLS) + len(r11_only),
         "verdict=%s required=%d/%d (r9b %d + r10 %d + r11 %d)" % (
             verdict(res["full_r11_default"]), full["required_present"], full["required_total"],
             len(r9b_syms), len(R10_REQUIRED_SYMBOLS), len(r11_only))),
        ("profiles nested r9b < r10 < r11 == latest", r9b_syms == r10_syms[:len(r9b_syms)] and r10_syms == r11_syms[:len(r10_syms)]
         and SYMBOL_PROFILES["latest"] == r11_syms and len(set(r11_syms)) == len(r11_syms)
         and set(r11_only).isdisjoint(set(r10_syms)),
         "sizes r9b=%d r10=%d r11=%d latest=%d" % (len(r9b_syms), len(r10_syms), len(r11_syms), len(SYMBOL_PROFILES["latest"]))),
        ("r11 baseline table complete & positive", set(R11_BASELINE_COUNTS) == set(r11_only)
         and all(isinstance(v, int) and v > 0 for v in R11_BASELINE_COUNTS.values()),
         "R11_BASELINE_COUNTS=%d entries" % len(R11_BASELINE_COUNTS)),
        ("baseline merged: R11 new uses R11 counts, R10 uses R10 counts",
         full["baseline"].get("MetalNeuralGuard") == R11_BASELINE_COUNTS["MetalNeuralGuard"]
         and full["baseline"].get("MoonstoneEngine") == R10_BASELINE_COUNTS["MoonstoneEngine"]
         and set(full["baseline_r11"]) == set(r11_only) and set(full["baseline_r10"]) == set(R10_BASELINE_COUNTS),
         "baseline=%d (r10 %d + r11 %d)" % (len(full["baseline"]), len(full["baseline_r10"]), len(full["baseline_r11"]))),
        ("below-baseline is advisory only (synthetic x1 still PASS)",
         verdict(res["full_r11_default"]) == "PASS" and "VGSoftwareVideo" in full["below_r11_baseline"]
         and check_by_id(res["full_r11_default"], "symbols_required") == ["PASS"],
         "below_r11=%d symbols, verdict=%s" % (len(full["below_r11_baseline"]), verdict(res["full_r11_default"]))),
        ("r10 blob under latest(r11) FAIL, missing == R11 new 23",
         verdict(res["r10_blob_default_r11"]) == "FAIL" and check_by_id(res["r10_blob_default_r11"], "symbols_required") == ["FAIL"]
         and set(res["r10_blob_default_r11"]["symbols"]["missing"]) == set(r11_only)
         and res["r10_blob_default_r11"]["symbols"]["required_total"] == len(all_syms),
         "missing=%d/%d" % (len(res["r10_blob_default_r11"]["symbols"]["missing"]), res["r10_blob_default_r11"]["symbols"]["required_total"])),
        ("R11 blob under r10 profile PASS (old profile not tightened)",
         verdict(res["full_r11_profile_r10"]) == "PASS" and res["full_r11_profile_r10"]["symbols"]["required_total"] == len(r10_syms)
         and res["full_r11_profile_r10"]["symbols"]["required_present"] == len(r10_syms),
         "verdict=%s required=%d/%d" % (verdict(res["full_r11_profile_r10"]), res["full_r11_profile_r10"]["symbols"]["required_present"], res["full_r11_profile_r10"]["symbols"]["required_total"])),
        ("r10 blob under r10 profile PASS", verdict(res["r10_blob_profile_r10"]) == "PASS"
         and res["r10_blob_profile_r10"]["symbols"]["required_total"] == len(r10_syms),
         "verdict=%s required=%d/%d" % (verdict(res["r10_blob_profile_r10"]), res["r10_blob_profile_r10"]["symbols"]["required_present"], res["r10_blob_profile_r10"]["symbols"]["required_total"])),
        ("r9b blob under r9b profile PASS", verdict(res["r9b_blob_profile_r9b"]) == "PASS"
         and res["r9b_blob_profile_r9b"]["symbols"]["required_total"] == len(r9b_syms),
         "verdict=%s required=%d/%d" % (verdict(res["r9b_blob_profile_r9b"]), res["r9b_blob_profile_r9b"]["symbols"]["required_present"], res["r9b_blob_profile_r9b"]["symbols"]["required_total"])),
        ("only_r9b_default FAIL symbols_required (missing R10+R11 new)",
         verdict(res["only_r9b_default"]) == "FAIL" and check_by_id(res["only_r9b_default"], "symbols_required") == ["FAIL"]
         and set(res["only_r9b_default"]["symbols"]["missing"]) == set(R10_REQUIRED_SYMBOLS) | set(r11_only),
         "missing=%d" % len(res["only_r9b_default"]["symbols"]["missing"])),
        ("r11 minus MetalNeuralGuard FAIL (single R11 symbol negative)",
         verdict(res["r11_minus_metal_guard"]) == "FAIL" and check_by_id(res["r11_minus_metal_guard"], "symbols_required") == ["FAIL"]
         and res["r11_minus_metal_guard"]["symbols"]["missing"] == ["MetalNeuralGuard"],
         "missing=%s" % res["r11_minus_metal_guard"]["symbols"]["missing"]),
        ("forbidden_hit FAIL symbols_forbidden", verdict(res["forbidden_hit"]) == "FAIL" and check_by_id(res["forbidden_hit"], "symbols_forbidden") == ["FAIL"]
         and set(res["forbidden_hit"]["symbols"]["forbidden_hit"]) == {"lua53", "advhd_lua"},
         "forbidden_hit=%s" % res["forbidden_hit"]["symbols"]["forbidden_hit"]),
        ("extra_symbols PASS", verdict(res["extra_symbols"]) == "PASS", "verdict=%s" % verdict(res["extra_symbols"])),
        ("missing_extra_symbol FAIL", verdict(res["bad_manifest"]) == "FAIL"
         and res["bad_manifest"]["symbols"]["missing"] == ["NoSuchSymbol"], "missing=%s" % res["bad_manifest"]["symbols"]["missing"]),
    ]
    fails = 0
    print("audit_ipa selftest (v%d, profile=%s, required=%d: r9b %d + r10 %d + r11 %d)" % (
        AUDIT_VERSION, DEFAULT_SYMBOL_PROFILE, len(all_syms), len(r9b_syms), len(R10_REQUIRED_SYMBOLS), len(r11_only)))
    for name, ok, detail in tests:
        print("  [%s] %-58s %s" % ("PASS" if ok else "FAIL", name, detail))
        fails += 0 if ok else 1
    print("SELFTEST %s (%d/%d)" % ("PASS" if fails == 0 else "FAIL", len(tests) - fails, len(tests)))
    return 0 if fails == 0 else 1


def main(argv=None):
    ap = argparse.ArgumentParser(description="Moonreel unsigned IPA release audit (size/md5/Info.plist/Mach-O/symbols)")
    ap.add_argument("ipa", nargs="?", help="IPA file path")
    ap.add_argument("--label", default=None, help="release label stored in report, e.g. r10-cm")
    ap.add_argument("--symbol-profile", default=DEFAULT_SYMBOL_PROFILE, choices=sorted(SYMBOL_PROFILES.keys()),
                    help="required-symbol expectation table (default: %s = r9b + R10 + R11 new symbols = %d)" % (
                        DEFAULT_SYMBOL_PROFILE, len(DEFAULT_REQUIRED_SYMBOLS)))
    ap.add_argument("--list-symbols", action="store_true", help="print symbol profiles and exit")
    ap.add_argument("--selftest", action="store_true", help="run offline synthetic-IPA selftest and exit")
    ap.add_argument("--json", dest="json_out", default=None, help="write full JSON report to this path")
    ap.add_argument("--text", dest="text_out", default=None, help="write text report to this path (default: stdout)")
    ap.add_argument("--quiet", action="store_true", help="do not print text report to stdout if --text is given")
    ap.add_argument("--symbols", default=None, help="comma-separated required symbols (replaces default list or @file)")
    ap.add_argument("--extra-symbols", default=None, help="comma-separated extra required symbols")
    ap.add_argument("--forbidden-symbols", default=None, help="comma-separated forbidden symbols (replaces default list)")
    ap.add_argument("--expect-version", default=None, help="also require CFBundleShortVersionString == this")
    ap.add_argument("--expect", action="append", default=[], metavar="KEY=VALUE", help="override/add an expected Info.plist value")
    ap.add_argument("--strict", action="store_true", help="treat WARN as failure")
    ap.add_argument("--no-text", action="store_true", help="skip text rendering")
    args = ap.parse_args(argv)

    if args.list_symbols:
        for prof in ("r9b", "r10", "r11", "latest"):
            syms = SYMBOL_PROFILES[prof]
            print("profile %-6s: %d symbols" % (prof, len(syms)))
            for s in syms:
                if s in R11_BASELINE_COUNTS:
                    note = "  (R11 baseline x%d)" % R11_BASELINE_COUNTS[s]
                elif s in R10_BASELINE_COUNTS:
                    note = "  (R10 baseline x%d)" % R10_BASELINE_COUNTS[s]
                else:
                    note = ""
                print("   %-28s%s" % (s, note))
        print("forbidden: %s" % ", ".join(DEFAULT_FORBIDDEN_SYMBOLS))
        return 0
    if args.selftest:
        return _selftest()
    if not args.ipa:
        ap.error("the following arguments are required: ipa")

    required = None
    if args.symbols is not None:
        if args.symbols.startswith("@"):
            with open(args.symbols[1:], "r", encoding="utf-8") as fh:
                required = [ln.strip() for ln in fh if ln.strip() and not ln.startswith("#")]
        else:
            required = _split_list(args.symbols)
    if args.extra_symbols:
        required = list(SYMBOL_PROFILES[args.symbol_profile] if required is None else required) + _split_list(args.extra_symbols)
    forbidden = _split_list(args.forbidden_symbols) if args.forbidden_symbols is not None else None
    expect_overrides = _parse_expect(args.expect)

    try:
        report = audit_ipa(args.ipa, label=args.label, expect_overrides=expect_overrides, expect_version=args.expect_version,
                           required_symbols=required, forbidden_symbols=forbidden, strict=args.strict,
                           symbol_profile=args.symbol_profile)
    except RuntimeError as e:
        sys.stderr.write("audit_ipa: ERROR: %s\n" % e)
        return 2

    text = None if args.no_text else render_text(report)
    if args.json_out:
        d = os.path.dirname(os.path.abspath(args.json_out))
        if d and not os.path.isdir(d):
            os.makedirs(d, exist_ok=True)
        with open(args.json_out, "w", encoding="utf-8") as fh:
            json.dump(report, fh, ensure_ascii=False, indent=2)
            fh.write("\n")
    if text is not None:
        if args.text_out:
            d = os.path.dirname(os.path.abspath(args.text_out))
            if d and not os.path.isdir(d):
                os.makedirs(d, exist_ok=True)
            with open(args.text_out, "w", encoding="utf-8") as fh:
                fh.write(text)
        if not args.quiet or not args.text_out:
            try:
                sys.stdout.write(text)
                sys.stdout.flush()
            except UnicodeEncodeError:
                sys.stdout.buffer.write(text.encode("utf-8", "replace"))
    verdict = report["summary"]["verdict"]
    return 0 if verdict == "PASS" else 1


if __name__ == "__main__":
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
        sys.stderr.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass
    sys.exit(main())
