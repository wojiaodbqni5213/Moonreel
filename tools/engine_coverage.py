#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""engine_coverage.py -- Moonreel R10-20: 24-engine coverage matrix + detection gap report.

Reads (stdlib only, read-only):
  * tools/engine_detect.py FAMILIES metadata (98 families / 342 markers);
  * core/Makefile SRC + REGISTER_ENGINE(...) in core/src/*.cpp (runtime engines);
  * the last engine_detect scans (default G:/VGEmuTmp/detect9/scan_D.json, scan_E.json).

Emits:
  --json FILE       coverage matrix + gap report (schema vgemu.engine_coverage/1)
  --markdown        README matrix table (5 columns, 24 engines + moonstone note)
  --check           consistency checks (counts, engine ids, family map, evidence files)
  (no args)         short text summary

Status legend
  PASS     representative title core flow verified on desktop harness (title -> body
           and/or saves), selftest green; residual boundaries listed in gap report.
  PARTIAL  boots / decodes part of the flow but the representative core flow is not
           closed (missing VM, title only, no saves, etc.).
  BLOCKED  no usable implementation or no verified sample (moonstone skeleton).
Evidence paths are relative to the local evidence root G:/VGEmuTmp/ (override with
--evidence-root); repo-relative paths start with core/, tools/ or ios/.
"""
import argparse
import datetime
import hashlib
import json
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(HERE)
if HERE not in sys.path:
    sys.path.insert(0, HERE)
import engine_detect as ed  # noqa: E402

SCHEMA = "vgemu.engine_coverage/1"
TOOL_VERSION = "1.0.0"
BASELINE = "main 6112d59 (R9b, 2026-12-23)"
DEFAULT_SCANS = ["G:/VGEmuTmp/detect9/scan_D.json", "G:/VGEmuTmp/detect9/scan_E.json"]
DEFAULT_EVIDENCE_ROOT = "G:/VGEmuTmp"
STATUSES = ("PASS", "PARTIAL", "BLOCKED")

# ---------------------------------------------------------------------------
# 23 runtime engines (REGISTER_ENGINE ids compiled into core/Makefile SRC).
# Order: alphabetical by engine id.  generic is the fallback (no detector family).
# ---------------------------------------------------------------------------
ENGINES = [
    {
        "id": "advhd", "name": "WillPlus/AdvHD", "status": "PARTIAL",
        "capabilities": "ARC/overlay（zh-CN .lng/NameTable/PTF 字体）、WS2 V1–V3、PNAP、CCST 只读、CASTOFF 映射、VGADV1 存档、桌面 Lua 5.3.6 宿主（14/14 加载）",
        "representative_games": ["献祭 Nightmare×Sisters", "有少女唱响的爱之恋曲（changxiang）"],
        "evidence": ["advhd9/SUMMARY.md", "verify9/logs/advhd_lua_script.log", "verify7/advhd_flow1700.log", "verify7/report.md"],
        "gaps": "Lua API 绑定/菜单执行闭环、原生 CCST 写回、CASTOFF 原生帧、ASF/WMV 解码、changxiang Lua 5.1 未执行（R10-07）",
    },
    {
        "id": "artemis", "name": "Artemis Engine (PFS)", "status": "PASS",
        "capabilities": "PF6/PF8 归档、.ast Lua 表解析、文本/背景/立绘/存读档/设置/画廊、MP4 与 ASF/WMV（Win MF）视频",
        "representative_games": ["虜ノ鎖", "虜ノ旋律", "世界末日陨落之星（PC）"],
        "evidence": ["existing9/SUMMARY.md", "existing9/logs/r9_art_pc_wmv.log", "existing9/logs/r9_reg_art_mei.log", "verify7/report.md"],
        "gaps": "iOS 无 Media Foundation（ASF/WMV 仅记录）；hadaka 差分仅复核未新增实测",
    },
    {
        "id": "bgi", "name": "BGI/Ethornell (BURiKO)", "status": "PARTIAL",
        "capabilities": "ARC20/HVL/DSC、BSI 多语言表、BCS 场景 VM、BP/._bp 解释器、BW/Ogg 音频、OTF 字形、3 槽存档",
        "representative_games": ["D:/dgg（liptrip）", "riptrip_01"],
        "evidence": ["verify9/logs/harness_bgi_bptest.log", "verify9/logs/harness_bgi_enc.log", "lead/bgi9_dgg.log", "verify7/report.md"],
        "gaps": "title._bp 未端到端驱动可见标题 UI；MPEG-1/BMV 视频未解（R10-05）",
    },
    {
        "id": "blackcyc", "name": "Black Cyc (SaDistic BlooD)", "status": "PARTIAL",
        "capabilities": "xtx Shift-JIS 配置、GTB/GPK→DWQ PNG/JPEG/BMP、VTB/VPK Ogg 语音、标题合成+标题 BGM、自测 10/10",
        "representative_games": ["SaDistic BlooD（D:/狂之血）"],
        "evidence": ["verify9/logs/harness_blackcyc_selftest.log", "extra9/SUMMARY.md", "lead/round9_changelog.md"],
        "gaps": "SPT 字节码 VM 未实现（无正文）；.wgq/.mml 音乐未做；汉化 exe 未执行（R10-10）",
    },
    {
        "id": "cmvs", "name": "CMVS (Purple Software)", "status": "PARTIAL",
        "capabilities": "CPZ/CPZ5、PB3 图像、PS2A 脚本 VM、CVNS 场景、CMV6 视频+Ogg 音轨、中文借字表、存读档",
        "representative_games": ["ハピメア／FD", "天津罪", "青鸟"],
        "evidence": ["verify7/report.md", "existing9/SUMMARY.md", "existing9/logs/r9_reg_hap.log", "existing9/logs/r9_cmv3_xilian.log"],
        "gaps": "色恋華 CMV3/JBP1 未实现（停 logo.pss，texts=0）；色恋華加密 EXE 无文件级补丁；iOS 性能未真机（R10-13）",
    },
    {
        "id": "cs2", "name": "CatSystem2 (cs2)", "status": "PASS",
        "capabilities": "KIF 归档、HG-3/HF-3 图像、CatScene 解释器子集、BGM/SE/PCM 语音混音（Ogg/WAV）",
        "representative_games": ["いきなりあなたに恋している／突然之间发现我已恋上你"],
        "evidence": ["existing9/SUMMARY.md", "existing9/logs/r9_cs2_audio_3000.log"],
        "gaps": "",
    },
    {
        "id": "generic", "name": "通用引擎 (Generic)", "status": "PASS",
        "capabilities": "未识别目录兜底：图片幻灯片、MP4/OGV 视频、文本分页、Ogg BGM；game_config 严格编码",
        "representative_games": ["generic_smoke", "未识别目录（probe≤20）"],
        "evidence": ["existing9/SUMMARY.md", "core/tests/generic_smoke/text/story.txt"],
        "gaps": "非专用游戏引擎，不解析游戏脚本",
    },
    {
        "id": "haison", "name": "ESCUDE Haison", "status": "PASS",
        "capabilities": "ESC-ARC2 归档、EVB overlay、GBK/CP932 脚本（线性字节码扫描）、标题扫光、BGM/语音",
        "representative_games": ["廃村少女 ～妖し惑ひの籠の郷～", "廃村少女［弐］"],
        "evidence": ["verify9/logs/harness_haison_selftest.log", "verify7/report.md", "extra9/SUMMARY.md"],
        "gaps": "线性 trace 非完整 lithium VM；立绘合成/分支/存档/视频未做",
    },
    {
        "id": "krkr", "name": "KiriKiri (XP3)", "status": "PARTIAL",
        "capabilities": "XP3+补丁挂载、TJS2 宿主（C++）、KAG/ks、EVB/CHS 汉化、GDI 字形、Ogg Vorbis/Opus、软件光栅",
        "representative_games": ["献给神明般的你EX", "冥契のルペルカリア", "甘神様の恋祭", "星相町观光科"],
        "evidence": ["verify9/logs/harness_tjs2_synth_selftest.log", "lead/krkr9_offer.log", "lead/krkr9_lupe.log", "lead/round9_changelog.md", "verify7/report.md"],
        "gaps": "献神 START→正文未闭合；甘神正文/星相町淡入与 IPPA Timer；エロ本未达标题（R10-04）",
    },
    {
        "id": "krkrz", "name": "KrkrZ (TJS2 bytecode / Hxv4)", "status": "PASS",
        "capabilities": "XP3 Hxv4/CxdecV2 解密、KAG 解扰、PSB .txt.scn 场景、背景/立绘/转场/文本、外置字体",
        "representative_games": ["何度目かのはじめまして（lapla.exe）"],
        "evidence": ["verify7/krkrz_reg240.log", "verify7/report.md", "existing9/SUMMARY.md"],
        "gaps": "不执行 TJS2 字节码；仅覆盖 Hxv4/PSB 路线",
    },
    {
        "id": "leaf", "name": "Leaf / AQUAPLUS (WHITE ALBUM)", "status": "PARTIAL",
        "capabilities": "WA1 Filename 容器、WA2 KCAP v2+LZSS、MES.BIN/LSCR 文本解码（CP932/GBK）、标题+正文文本屏",
        "representative_games": ["白色相簿（WA1）", "白色相簿2（WA2）"],
        "evidence": ["verify9/logs/harness_leaf_wa1_selftest.log", "verify9/logs/harness_leaf_wa2_selftest.log", "extra9/SUMMARY.md"],
        "gaps": "无脚本 VM/存档/选择支；TGA/LZSS 图像、.tex、PAM/WMV、音频未做；WA2 汉化 exe 未消费",
    },
    {
        "id": "moonstone", "name": "Moonstone DATA$TOP", "status": "PARTIAL",
        "capabilities": "DATA$TOP 归档解析（5 包 15,592 条，sig/偏移校验）、PNG/Ogg/WAV 透传、Shift-JIS/GBK 脚本 harvest（199,215+172,534 行）、1280x720 信息页；probe=100；11/11 自测；脚本 VM 未做，.mts 未观测",
        "representative_games": ["那一天，去往何方（D:/那一天，去往何方）"],
        "evidence": ["r10/R10-11/SUMMARY.md"],
        "gaps": "脚本 DSL VM/标题/正文渲染/存读档未做；.mts 无样本（R10-11）",
    },
    {
        "id": "ons", "name": "ONScripter (NScripter)", "status": "PASS",
        "capabilities": "NSA(arc/arc1..9) 读取、0.txt/nscript.dat 等脚本解码、NScripter 子集 VM、系统菜单/3 槽存读档/设置、BGM OGG",
        "representative_games": ["突然之间发现我已恋上你", "罚抄"],
        "evidence": ["existing9/SUMMARY.md", "existing9/logs/r9_ons_ui2.log", "existing9/shots/r9_ons_loaded.png"],
        "gaps": "NBZ/加密 arc.___ 明确报错；骨架解释器（其余命令按未实现计数跳过）",
    },
    {
        "id": "pac", "name": "CRYSTALiA PAC", "status": "PARTIAL",
        "capabilities": "PAC/Sv20 脚本、TEXT 解码（CP932/GBK）、PS2A VM 运行、PNAP/图像、按钮、BGM/SE/PCM 音频、补丁覆盖层",
        "representative_games": ["白刃闪耀的恋之旋律", "红月摇曳的恋之星火"],
        "evidence": ["verify7/report.md", "verify7/pac_white_click.log", "verify9/logs/harness_pac_selftest.log", "verify9/logs/pac_bairen_8f.log"],
        "gaps": "伊吕波仅到标题；RE:D/刹那未到标题；DEFAULT_FONT.DAT 未消费；opening.wmv 未播（R10-09）",
    },
    {
        "id": "qlie", "name": "QLIE (Warmth/Ko-Ta)", "status": "PARTIAL",
        "capabilities": "FilePackVer3.0/3.1 解包/解密/1PC/覆盖层、ABMP 静态合成、ImoScript 文本轨道、Ogg 语音、VGQL1 存档、31/31 自测",
        "representative_games": ["近月少女的礼仪（近月1）", "SPIRAL!!", "乙女理論とその周辺"],
        "evidence": ["verify9/logs/harness_qlie_selftest.log", "qlie9/SUMMARY.md", "lead/round9_changelog.md"],
        "gaps": "ImoScript VM 未执行（线性文本、无选择支）；立绘/CG/BGM/SE、ABMP 动画、原生菜单/存档未做；中文在壳 exe 未消费（R10-06）",
    },
    {
        "id": "renpy", "name": "Ren'Py", "status": "PASS",
        "capabilities": "RPA-2/3 归档、RPYC v2 惰性 AST、脚本子集 VM（Say/Translate/Scene/Show/Menu/If 等）、软件渲染、PCM 音频、VGRP1 存读档、画廊、转场",
        "representative_games": ["Sakura Gamer（内置中文）"],
        "evidence": ["verify9/logs/harness_renpy_selftest.log", "verify7/report.md", "verify7/renpy_body_zh.log"],
        "gaps": "无完整 Python 语义/SL2/ATL；标题 MPEG 背景、真实 .save 未做",
    },
    {
        "id": "siglus", "name": "SiglusEngine", "status": "PASS",
        "capabilities": "Scene.pck/g00/OVK 语音/NWA/Ogg、OMV Theora 视频、EVB/CHS overlay、聊天/字形、配套音频",
        "representative_games": ["在月之彼岸邂逅", "银色遥远", "終のステラ", "罚抄_PLUS"],
        "evidence": ["verify7/report.md", "verify7/siglus_tsuki.log", "verify7/siglus_ysyy.log"],
        "gaps": "OMV 无音轨、滤镜/WMV3 未做；SSR(Enigma)/银色遥远 CN(VMProtect) 保护壳未消费",
    },
    {
        "id": "silkyplus", "name": "Silky's PLUS (FileInfo.xml/ARC)", "status": "PARTIAL",
        "capabilities": "FileInfo.xml、7 归档索引/名称去混淆（14,930 条）、条目分类（AKB/Ogg/RIFF）、信息页渲染、8/8 自测",
        "representative_games": ["Fuyukara Kururu（D:/Fuyukara Kururu）"],
        "evidence": ["verify9/logs/harness_silkyplus_selftest.log", "extra9/SUMMARY.md"],
        "gaps": "Encode=1 载荷未解（script/data 正文不可得）；AKB 图像未解码；无标题/正文；汉化外挂层未消费（R10-10）",
    },
    {
        "id": "sys35", "name": "AliceSoft System35/39", "status": "PASS",
        "capabilities": "ALD/System39 AINI/S380 VM、VSP/PMS/QNT CG、YM2608 FM（ymfm）/PCM 音频、AMUS 渲染",
        "representative_games": ["兰斯4.1～拯救制药厂！～", "Rance4/5D/4.2/6"],
        "evidence": ["verify7/report.md", "verify7/sys35_amus_render.log", "verify7/sys35_r41_stats.txt"],
        "gaps": "",
    },
    {
        "id": "sys4", "name": "System4 (AI2)", "status": "PARTIAL",
        "capabilities": "AIN/AI2 VM、HLL、AFA 归档、文本/背景/立绘、Rance 系脚本",
        "representative_games": ["Rance01（paced 出标题）", "Rance7（正文 25.8M 指令）", "Rance10/03/08/09"],
        "evidence": ["verify7/report.md", "sys4_7/logs/r7_story.log"],
        "gaps": "Rance10 缺类/首帧黑；Rance03/08/09 无画面；Rance01 非 paced 仍黑（R10-08）",
    },
    {
        "id": "system3", "name": "AliceSoft System 1-3 (probe-only)", "status": "PARTIAL",
        "capabilities": "probe-only 判据：AISYS.EXE/COM、system3.ini [config]+game=、ACG+ADISK+BCG/CCG.DAT、ASLEEP 存档签名；封顶 75 < sys35 93；start() 恒 FAIL 如实报阻塞",
        "representative_games": ["兰斯4.1", "兰斯4.2（D:/ls/兰斯全集；可玩路径走 sys35）"],
        "evidence": ["r10/R10-14/SUMMARY.md"],
        "gaps": "仅探测不执行；真实可玩路径归 sys35（R10-14）",
    },
    {
        "id": "tanuki", "name": "TanukiSoft TArc1.10", "status": "PARTIAL",
        "capabilities": "TArc1.00/1.10 索引 Blowfish 解密、PNG/JPEG、WAV/Ogg、CP932 文本条目、标题+文本最小闭环、11/11 自测",
        "representative_games": ["少女波子汽水汉化版（D:/少女波子汽水汉化版）"],
        "evidence": ["verify9/logs/harness_tanuki_selftest.log", "extra9/SUMMARY.md"],
        "gaps": "缺 tanuki.lst 仅哈希寻址；脚本 VM（正文/选项/存档）未实现；汉化 exe 未执行",
    },
    {
        "id": "tyrano", "name": "TyranoScript", "status": "PARTIAL",
        "capabilities": "Config.tjs、.ks 词法/语法、KAG 子集（jump/call/if/bg/image/ptext/button/wait/macro）、Ogg BGM、game_config",
        "representative_games": ["—（D:/E: 无 tyrano 样本；harness_existing tyrano-run）"],
        "evidence": ["existing9/SUMMARY.md", "existing7/SUMMARY.md", "verify7/report.md"],
        "gaps": "存档/设置界面未做（button role unimplemented）；无本机样本运行时验证（R10-13）",
    },
    {
        "id": "yuris", "name": "Yu-Ris (YS)", "status": "PASS",
        "capabilities": "YPF 归档、YSTB/YSCM/YSCF 解码、scenario 文本轨道+宏走查、背景/BGM Ogg、backlog、VGEMU_SAVEDIR 存档槽、YSMV 动画叠加、42/42 自测",
        "representative_games": ["long1/long2/long3", "候鸟的梦", "euphoria HD"],
        "evidence": ["verify9/logs/harness_yuris_selftest.log", "verify7/report.md", "verify7/yuris_long1.log"],
        "gaps": "无完整 YSTB 字节码 VM/E-ris 系统 UI；标题为适配器页；无立绘合成/电影",
    },
]

# Registered in core/src/moonstone_engine.cpp but NOT in core/Makefile SRC (probe-only skeleton).
NOT_BUILT = []

# family ids that have a registered engine but whose engine is only a probe skeleton
SKELETON_FAMILIES = {}


def _sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def parse_registrations(repo_root):
    """Return (runtime, not_built): runtime = [(id, display_name, src_file)] ordered."""
    mk_path = os.path.join(repo_root, "core", "Makefile")
    with open(mk_path, "r", encoding="utf-8", errors="replace") as f:
        mk = f.read()
    m = re.search(r"^SRC\s*:=\s*(.*)$", mk, re.M)
    src_line = m.group(1) if m else ""
    srcs = set(re.findall(r"src/([A-Za-z0-9_.+-]+\.cpp)", src_line))
    regs = []
    src_dir = os.path.join(repo_root, "core", "src")
    for name in sorted(os.listdir(src_dir)):
        if not name.endswith(".cpp"):
            continue
        p = os.path.join(src_dir, name)
        with open(p, "r", encoding="utf-8", errors="replace") as f:
            text = f.read()
        for mm in re.finditer(r'REGISTER_ENGINE\(\s*[A-Za-z0-9_]+\s*,\s*"([^"]+)"\s*,\s*"([^"]+)"\s*\)', text):
            regs.append((mm.group(1), mm.group(2), name))
    runtime = [r for r in regs if r[2] in srcs]
    not_built = [r for r in regs if r[2] not in srcs]
    return runtime, not_built


def family_engine_map(families):
    out = {}
    for f in families:
        if f.get("implemented_in_vgemu") and f.get("vgemu_engine"):
            for e in f["vgemu_engine"].split(","):
                e = e.strip()
                if e:
                    out.setdefault(e, []).append(f["id"])
    return out


def build_gap_report(families, scan_paths):
    by_id = {f["id"]: f for f in families}
    hits = {}
    loaded = []
    for sp in scan_paths:
        if not os.path.isfile(sp):
            continue
        with open(sp, "r", encoding="utf-8") as f:
            scan = json.load(f)
        loaded.append({"path": sp.replace("\\", "/"), "root": scan.get("root"),
                       "generated_at": scan.get("generated_at"),
                       "tool_sha256": scan.get("tool_sha256")})
        root = scan.get("root", "")
        for dh in scan.get("dir_hits", []):
            path = dh.get("path", "")
            rel = path[len(root):] if path.startswith(root) else path
            top = rel.split("/")[0] if rel else ""
            for h in dh.get("families", []):
                fid = h["id"]
                if by_id.get(fid, {}).get("implemented_in_vgemu"):
                    continue
                ent = hits.setdefault(fid, {"family_id": fid, "name": h.get("name", fid),
                                            "roots": {}})
                r = ent["roots"].setdefault(root, {"top_dirs": set(), "dirs": [],
                                                   "max_confidence": "low", "evidence": []})
                if top:
                    r["top_dirs"].add(top)
                r["dirs"].append(path)
                if {"high": 3, "medium": 2, "low": 1}.get(h.get("confidence"), 0) > \
                        {"high": 3, "medium": 2, "low": 1}.get(r["max_confidence"], 0):
                    r["max_confidence"] = h.get("confidence", "low")
                for ev in h.get("evidence", [])[:2]:
                    if len(r["evidence"]) < 6 and ev not in r["evidence"]:
                        r["evidence"].append(ev)
    detected, skeleton = [], []
    for fid, ent in sorted(hits.items()):
        roots = {}
        for root, r in sorted(ent["roots"].items()):
            roots[root] = {"top_dirs": len(r["top_dirs"]),
                           "top_dir_names": sorted(r["top_dirs"]),
                           "dirs": len(r["dirs"]),
                           "dir_paths": sorted(r["dirs"]),
                           "max_confidence": r["max_confidence"],
                           "evidence": r["evidence"]}
        item = {"family_id": fid, "name": ent["name"], "roots": roots,
                "family_implemented_in_vgemu": False,
                "engine_state": ("skeleton_not_built:" + SKELETON_FAMILIES[fid])
                if fid in SKELETON_FAMILIES else "unimplemented"}
        if fid in SKELETON_FAMILIES:
            skeleton.append(item)
        else:
            detected.append(item)
    hit_ids = set(hits)
    no_sample = sorted(f["id"] for f in families
                       if not f.get("implemented_in_vgemu") and f["id"] not in hit_ids)
    return {"scans": loaded, "detected_unimplemented": detected,
            "detected_skeleton_blocked": skeleton,
            "unimplemented_no_sample_families": no_sample,
            "unimplemented_no_sample_count": len(no_sample)}


def build_result(repo_root, evidence_root, scan_paths):
    runtime, not_built = parse_registrations(repo_root)
    runtime_ids = [r[0] for r in runtime]
    fam_map = family_engine_map(ed.FAMILIES)
    fam_impl = [f["id"] for f in ed.FAMILIES if f.get("implemented_in_vgemu")]
    engines = []
    for e in ENGINES:
        item = dict(e)
        item["family_ids"] = fam_map.get(e["id"], [])
        engines.append(item)
    status_counts = {s: sum(1 for e in ENGINES if e["status"] == s) for s in STATUSES}
    gaps = build_gap_report(ed.FAMILIES, scan_paths)
    gaps["implemented_partial_engines"] = [
        {"engine_id": e["id"], "gaps": e["gaps"]} for e in ENGINES if e["status"] == "PARTIAL"]
    gaps["implemented_pass_with_residual_notes"] = [
        {"engine_id": e["id"], "notes": e["gaps"]} for e in ENGINES if e["status"] == "PASS" and e["gaps"]]
    result = {
        "schema": SCHEMA, "tool": "tools/engine_coverage.py", "version": TOOL_VERSION,
        "tool_sha256": _sha256(os.path.abspath(__file__)) if os.path.isfile(os.path.abspath(__file__)) else None,
        "engine_detect_sha256": _sha256(os.path.join(repo_root, "tools", "engine_detect.py")),
        "engine_detect_version": ed.TOOL_VERSION,
        "generated_at": datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "baseline": BASELINE,
        "status_legend": {
            "PASS": "代表游戏桌面 harness 主流程已跑通（标题→正文可推进/存读档），自测通过；遗留边界见 gaps",
            "PARTIAL": "可启动或部分流程（标题/解码/正文片段），代表游戏核心流程未闭合",
            "BLOCKED": "无可运行实现或无已验证样本（moonstone skeleton 未入 SRC）",
        },
        "evidence_root": evidence_root.replace("\\", "/"),
        "not_playable_claim_from_detect": True,
        "detect_alignment": {
            "families_total": len(ed.FAMILIES),
            "markers_total": sum(len(f["markers"]) for f in ed.FAMILIES),
            "implemented_families": len(fam_impl),
            "implemented_family_ids": fam_impl,
            "unimplemented_families": len(ed.FAMILIES) - len(fam_impl),
            "runtime_engine_count": len(runtime_ids),
            "runtime_engine_ids_from_source": runtime_ids,
            "registrations_in_source_not_in_SRC": [
                {"id": r[0], "name": r[1], "file": "core/src/" + r[2]} for r in not_built],
            "engine_to_family": {k: sorted(v) for k, v in sorted(fam_map.items())},
            "engines_without_family": sorted(set(runtime_ids) - set(fam_map)),
        },
        "engines_total": len(engines),
        "status_counts": status_counts,
        "engines": engines,
        "not_built_skeletons": NOT_BUILT,
        "gap_report": gaps,
    }
    return result


def check_result(res, repo_root, evidence_root):
    problems, lines = [], []
    def ok(cond, msg):
        lines.append(("PASS " if cond else "FAIL ") + msg)
        if not cond:
            problems.append(msg)
    da = res["detect_alignment"]
    ok(da["families_total"] == 98, "families_total == 98 (got %d)" % da["families_total"])
    ok(da["markers_total"] == 342, "markers_total == 342 (got %d)" % da["markers_total"])
    ok(res["engines_total"] == 24, "matrix engines_total == 24 (got %d)" % res["engines_total"])
    ok(da["runtime_engine_count"] == 24, "runtime engines in Makefile SRC == 24 (got %d)" % da["runtime_engine_count"])
    matrix_ids = [e["id"] for e in res["engines"]]
    ok(sorted(matrix_ids) == sorted(da["runtime_engine_ids_from_source"]),
       "matrix engine ids == runtime REGISTER_ENGINE ids (%d)" % len(matrix_ids))
    ok(all(e["status"] in STATUSES for e in res["engines"]), "all statuses in PASS/PARTIAL/BLOCKED")
    ok(sum(res["status_counts"].values()) == 24, "status counts sum to 24: %s" % res["status_counts"])
    nb = [x["id"] for x in res["not_built_skeletons"]]
    ok(nb == [r["id"] for r in da["registrations_in_source_not_in_SRC"]],
       "not_built skeletons match source-not-in-SRC registrations: %s" % nb)
    ok(da["unimplemented_families"] == da["families_total"] - da["implemented_families"],
       "unimplemented = total - implemented = %d" % da["unimplemented_families"])
    fam_map = da["engine_to_family"]
    for e in res["engines"]:
        if e["id"] == "generic":
            ok(fam_map.get(e["id"], []) == [], "generic has no detector family (by design)")
        else:
            ok(len(fam_map.get(e["id"], [])) >= 1, "engine %s mapped to family %s" % (e["id"], fam_map.get(e["id"])))
    # evidence files exist
    bad = []
    for coll in (res["engines"], res["not_built_skeletons"]):
        for e in coll:
            for ev in e["evidence"]:
                base = repo_root if ev.split("/")[0] in ("core", "tools", "ios") else evidence_root
                if not os.path.isfile(os.path.join(base, ev)):
                    bad.append("%s: %s" % (e["id"], ev))
    ok(not bad, "all %d evidence paths exist (missing: %s)" % (
        sum(len(e["evidence"]) for e in res["engines"] + res["not_built_skeletons"]),
        ", ".join(bad) if bad else "none"))
    g = res["gap_report"]
    det_ids = [x["family_id"] for x in g["detected_unimplemented"]]
    sk_ids = [x["family_id"] for x in g["detected_skeleton_blocked"]]
    ok(g["unimplemented_no_sample_count"] + len(det_ids) + len(sk_ids) == da["unimplemented_families"],
       "gap partition: no_sample(%d) + detected_unimplemented(%d) + skeleton(%d) == unimplemented(%d)" % (
           g["unimplemented_no_sample_count"], len(det_ids), len(sk_ids), da["unimplemented_families"]))
    if g["scans"]:
        ok(det_ids == ["mages", "unity"] or sorted(det_ids) == ["mages", "unity"],
           "detected_unimplemented families == ['mages', 'unity'] (got %s)" % det_ids)
        ok(sk_ids == [], "detected skeleton blocked == [] (got %s)" % sk_ids)
    else:
        lines.append("WARN no scan JSON loaded; detected_unimplemented not verified")
    return problems, lines


def markdown_table(res):
    out = []
    out.append("| 引擎 id | 核心能力 | 状态 | 代表游戏 | 证据路径（相对 G:/VGEmuTmp/） |")
    out.append("|---|---|---|---|---|")
    def esc(s):
        return s.replace("|", "\\|")
    for e in res["engines"]:
        out.append("| `%s` | %s | **%s** | %s | %s |" % (
            e["id"], esc(e["capabilities"]), e["status"],
            esc("；".join(e["representative_games"])),
            esc("；".join("`%s`" % x for x in e["evidence"]))))
    return "\n".join(out)


def format_text(res):
    out = []
    out.append("Moonreel engine coverage %s  baseline=%s  %s" % (TOOL_VERSION, BASELINE, res["generated_at"]))
    da = res["detect_alignment"]
    out.append("detect: families=%d markers=%d implemented_families=%d unimplemented=%d  runtime_engines=%d  matrix=%d" % (
        da["families_total"], da["markers_total"], da["implemented_families"],
        da["unimplemented_families"], da["runtime_engine_count"], res["engines_total"]))
    out.append("status_counts: " + ", ".join("%s=%d" % (k, res["status_counts"][k]) for k in STATUSES))
    out.append("")
    out.append("%-10s %-8s %-28s %s" % ("engine", "status", "families", "representative games"))
    for e in res["engines"]:
        out.append("%-10s %-8s %-28s %s" % (e["id"], e["status"], ",".join(e["family_ids"]) or "-",
                                            " / ".join(e["representative_games"])[:70]))
    out.append("")
    for nb in res["not_built_skeletons"]:
        out.append("not built: %-10s %-8s %s" % (nb["id"], nb["status"], nb["representative_games"][0]))
    g = res["gap_report"]
    out.append("")
    out.append("-- detected but unimplemented families --")
    if not g["detected_unimplemented"]:
        out.append("(none loaded)")
    for x in g["detected_unimplemented"]:
        for root, r in x["roots"].items():
            out.append("%-14s %s %s: top_dirs=%d dirs=%d conf=%s tops=%s" % (
                x["family_id"], root, x["name"], r["top_dirs"], r["dirs"], r["max_confidence"],
                ", ".join(r["top_dir_names"])))
    for x in g["detected_skeleton_blocked"]:
        for root, r in x["roots"].items():
            out.append("%-14s %s %s: top_dirs=%d dirs=%d conf=%s tops=%s [skeleton]" % (
                x["family_id"], root, x["name"], r["top_dirs"], r["dirs"], r["max_confidence"],
                ", ".join(r["top_dir_names"])))
    out.append("unimplemented families without sample: %d (%s ...)" % (
        g["unimplemented_no_sample_count"], ", ".join(g["unimplemented_no_sample_families"][:12])))
    out.append("")
    out.append("-- implemented but PARTIAL (%d) --" % len(g["implemented_partial_engines"]))
    for x in g["implemented_partial_engines"]:
        out.append("%-10s %s" % (x["engine_id"], x["gaps"]))
    return "\n".join(out) + "\n"


def main(argv=None):
    ap = argparse.ArgumentParser(description="Moonreel 24-engine coverage matrix + engine_detect gap report")
    ap.add_argument("--repo", default=REPO)
    ap.add_argument("--evidence-root", default=DEFAULT_EVIDENCE_ROOT)
    ap.add_argument("--scan-json", nargs="+", default=DEFAULT_SCANS)
    ap.add_argument("--json", metavar="FILE", help="write coverage matrix + gap report JSON")
    ap.add_argument("--markdown", action="store_true", help="print README matrix table")
    ap.add_argument("--check", action="store_true", help="run consistency checks")
    args = ap.parse_args(argv)
    res = build_result(args.repo, args.evidence_root, args.scan_json)
    if args.markdown:
        sys.stdout.write(markdown_table(res) + "\n")
    if not args.markdown:
        sys.stdout.write(format_text(res))
    if args.json:
        od = os.path.dirname(os.path.abspath(args.json))
        if od:
            os.makedirs(od, exist_ok=True)
        with open(args.json, "w", encoding="utf-8", newline="\n") as f:
            json.dump(res, f, ensure_ascii=False, indent=1)
            f.write("\n")
        sys.stderr.write("WROTE %s (%d bytes)\n" % (args.json, os.path.getsize(args.json)))
    if args.check:
        problems, lines = check_result(res, args.repo, args.evidence_root)
        sys.stdout.write("\n-- check --\n" + "\n".join(lines) + "\n")
        sys.stdout.write("COVERAGE_CHECK %s (%d checks failed)\n" % ("PASS" if not problems else "FAIL", len(problems)))
        return 0 if not problems else 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
