#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Moonreel 统一回归门禁（R10-22；R11-21 扩容至 35 个 harness；R12-02 补 R11-19 测试与 compat 新 3 项）。

一处运行全部 harness selftest + vgtest engines + tools/engine_detect.py --selftest
+ iOS static_check + R11-19 patch_plan 测试，输出 pass/fail 表（可选写 Markdown / JSON / 逐项日志）。

R12-02 新增（默认启用；--no-extras 只关 extras 组）:
  extras 组（带 extras 时运行）:
    harness_compat_bridge2       SUMMARY harness_compat_bridge2 PASS=61 FAIL=0（C3 软光栅/ROP + C4 混音/DS 环/DI/WAV）
    harness_compat_win32_ext     SUMMARY harness_compat_win32_ext PASS=47 FAIL=0（kernel 360 / crt 196）
    compat_jit_bench             SUMMARY compat_jit_bench …（退出 0；真实 PE 经 --compat-jit-sample / VGEMU_COMPAT_JIT_SAMPLE
                                 传入，缺省由工具自身落到本机默认样本或跳过 real_pe 子项）
  core-tests 组（始终运行）:
    test_patch_plan.exe          R11-19 patch_plan 单元测试（≥53 checks；scratch=<gate-workdir>/patch_plan_scratch）
    test_patch_plan_krkr.exe     R11-19 KrkrEngine 集成测试（≥11 checks；fixture 经 --patch-plan-fixture /
                                 VGEMU_PATCH_PLAN_FIXTURE，缺省找 <repo 上级>/VGEmuTmp/r11/R11-19/krkr_fixture；缺失 → SKIP）
    两个测试 exe 不在 make all（make all 仍 35 exe）：<build> 下缺 exe 时门禁自动
    `make -C core -j4 BUILD=<build> test_patch_plan.exe test_patch_plan_krkr.exe`（等价 `make … unit_tests`）；
    --no-autobuild-tests 关闭自动构建（缺 exe → SKIP）。
  注：harness_silkyplus / harness_blackcyc / harness_moonstone 的 --selftest 需要真实样本目录（无样本时只打印 usage
  并 rc=2），无法无样本运行，故保持为样本项（--silkyplus / --blackcyc / --moonstone），不纳入无样本 extras。

用法（Git Bash / PowerShell 均可，build 目录先用 make 编好）:
    PATH="/g/dev/w64devkit/bin:$PATH" make -C core -j8 BUILD=/path/to/build all
    py -3 tools/regression_gate.py --build /path/to/build

样本路径不入库：需要真实样本的 selftest 用命令行参数或环境变量提供，
未提供时该项标 SKIP（整脚本退出码 2，不算 PASS）:
    --tanuki DIR            / VGEMU_TANUKI_DIR
    --leaf-wa1 DIR          / VGEMU_LEAF_WA1_DIR
    --leaf-wa2 DIR          / VGEMU_LEAF_WA2_DIR
    --silkyplus DIR         / VGEMU_SILKYPLUS_DIR
    --blackcyc DIR          / VGEMU_BLACKCYC_DIR
    --moonstone DIR         / VGEMU_MOONSTONE_DIR   （harness_moonstone，可选；未编入时 SKIP）
    --haison DIR            / VGEMU_HAISON_DIR
    --advhd-lua-arc FILE    / VGEMU_ADVHD_LUA_ARC
    --compat-runtime-sample FILE / VGEMU_COMPAT_RUNTIME_SAMPLE（可选，缺省用 harness 内置默认）
    --ios-static-check PATH / VGEMU_IOS_STATIC_CHECK
        （缺省找 <repo 上级>/VGEmuTmp/ios8/static_check.py）
R11-21 新增（合成自测无需样本；样本项缺省 SKIP）:
    --pac DIR               / VGEMU_PAC_DIR             harness_pac --root DIR --frames 60
    --bgi DIR               / VGEMU_BGI_DIR             harness_bgi DIR --frames 60
    --existing-tyrano DIR   / VGEMU_EXISTING_TYRANO_DIR harness_existing tyrano-run DIR --frames=60 --auto
    --existing-ons DIR      / VGEMU_EXISTING_ONS_DIR    harness_existing ons-run ...
    --existing-cmvs DIR     / VGEMU_EXISTING_CMVS_DIR   harness_existing cmvs-run ... --savedir=<work>
    --existing-artemis DIR  / VGEMU_EXISTING_ARTEMIS_DIR harness_existing artemis-run ...
    --sys4 DIR              / VGEMU_SYS4_DIR            harness_sys4 probe/run DIR
    --advhd DIR             / VGEMU_ADVHD_DIR           harness_advhd DIR --selftest
    --cs2 DIR               / VGEMU_CS2_DIR             harness_cs2 DIR <work>/cs2_out --max-messages 40
    --siglus DIR            / VGEMU_SIGLUS_DIR          harness_siglus --root DIR --g01-selftest / --frames 1200
    --sys35 DIR             / VGEMU_SYS35_DIR           harness_sys35 DIR --frames=60
    --krkr-games DIR        / VGEMU_KRKR_DIR            （可选）harness_krkrplay DIR --frames=60
    --krkrz DIR             / VGEMU_KRKRZ_DIR           （可选）harness_krkrz run DIR --frames=60
    合成项（始终运行，不依赖外部样本）：
      harness_pac --self-test（注：该 harness 自测 scratch 目录硬编码在 G:/VGEmuTmp/build_pac4/selftest）
      harness_bgi --bp-test / --encoding-test
      harness_patch --self-test（VGEMU_SELFTEST_ROOT 指向 <work>/patch_selftest）
      harness_krkrplay core/tests/krkr_smoke --frames=30 --no-glyph
      harness_krkrz probe core/tests/krkr_smoke

其余选项:
    --log-dir DIR       逐项保存 stdout+stderr 日志
    --md FILE           写 Markdown 结果表
    --json FILE         写 JSON 结果
    --expect-engines N  vgtest engines 期望引擎数（默认 24；R10 末 system3+moonstone 入列后）
    --offs64-workdir DIR   offs64 合成大文件工作目录（默认 <build>/_gate_offs64）
    --gate-workdir DIR     R11 harness 临时输出目录（默认 <build>/_gate_work）
    --timeout SEC       单项超时（默认 1800）
    --no-extras         跳过附加项（extras 组：compat 8 项 + engine_coverage --check + compat_scan --selftest）
    --patch-plan-fixture DIR / VGEMU_PATCH_PLAN_FIXTURE   R12-02 test_patch_plan_krkr fixture（缺省 VGEmuTmp/r11/R11-19/krkr_fixture）
    --compat-jit-sample FILE / VGEMU_COMPAT_JIT_SAMPLE    R12-02 compat_jit_bench 真实 PE 样本（可选）
    --no-autobuild-tests                                   R12-02 不自动 make test_patch_plan*.exe（缺 exe 时 SKIP）

退出码: 0=全部 PASS；1=有 FAIL；2=无 FAIL 但有 SKIP。
"""
from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

DEFAULT_EXPECT_ENGINES = 24

PASS_RE = re.compile(r"^\s*PASS\b")
ANSI_RE = re.compile(r"\x1b\[[0-9;]*[A-Za-z]")


def strip_ansi(s: str) -> str:
    return ANSI_RE.sub("", s)


def to_text(b) -> str:
    if b is None:
        return ""
    if isinstance(b, str):
        return b
    for enc in ("utf-8", "gbk", "cp936", "latin-1"):
        try:
            return b.decode(enc)
        except UnicodeDecodeError:
            continue
    return b.decode("utf-8", errors="replace")


class Result:
    def __init__(self, cid, group, title, status, detail, seconds=0.0, cmd="", log="", rc=None):
        self.id = cid
        self.group = group
        self.title = title
        self.status = status
        self.detail = detail
        self.seconds = seconds
        self.cmd = cmd
        self.log = log
        self.rc = rc

    def as_dict(self):
        return {
            "id": self.id, "group": self.group, "title": self.title, "status": self.status,
            "detail": self.detail, "seconds": round(self.seconds, 3), "rc": self.rc,
            "cmd": self.cmd, "log": self.log,
        }


class Gate:
    def __init__(self, args):
        self.args = args
        self.repo = Path(args.repo_root).resolve()
        self.build = Path(args.build).resolve()
        self.tools = self.repo / "tools"
        self.results = []
        self.log_dir = Path(args.log_dir).resolve() if args.log_dir else None
        if self.log_dir:
            self.log_dir.mkdir(parents=True, exist_ok=True)
        gw = getattr(args, "gate_workdir", None)
        self.work = Path(gw).resolve() if gw else (self.build / "_gate_work")

    # ---------------------------------------------------------------- helpers
    def exe(self, name: str) -> Path:
        return self.build / (name + ".exe")

    def _arg(self, cli_val, env_name):
        if cli_val:
            return cli_val
        v = os.environ.get(env_name, "")
        return v.strip() or None

    def _run(self, cid, group, title, argv, timeout=None, env=None):
        argv = [str(a) for a in argv]
        t0 = time.time()
        try:
            p = subprocess.run(argv, cwd=str(self.repo), stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                               timeout=timeout or self.args.timeout, env=env)
            out = strip_ansi(to_text(p.stdout))
            rc = p.returncode
            err = None
        except subprocess.TimeoutExpired as e:
            out = strip_ansi(to_text(e.stdout or b"")) + "\n[gate] TIMEOUT after %ss\n" % (timeout or self.args.timeout)
            rc = -9
            err = "timeout"
        except OSError as e:
            out = "[gate] failed to launch: %s\n" % e
            rc = -1
            err = str(e)
        dt = time.time() - t0
        log_rel = ""
        if self.log_dir:
            lp = self.log_dir / (cid + ".log")
            with open(lp, "w", encoding="utf-8", errors="replace") as f:
                f.write("# cmd: %s\n# rc: %s\n# seconds: %.2f\n" % (" ".join(argv), rc, dt))
                f.write(out)
            log_rel = str(lp)
        return rc, out, dt, log_rel, err, argv

    def add(self, cid, group, title, argv, parse, timeout=None, skip=None, env=None):
        """parse(rc, out) -> (ok: bool, detail: str)"""
        if skip is not None:
            self.results.append(Result(cid, group, title, "SKIP", skip))
            return
        rc, out, dt, log_rel, err, argv = self._run(cid, group, title, argv, timeout, env=env)
        try:
            ok, detail = parse(rc, out)
        except Exception as e:  # parser bug / unexpected output -> FAIL, keep evidence
            ok, detail = False, "parse error: %r" % (e,)
        if err == "timeout":
            ok, detail = False, "TIMEOUT (%s)" % detail
        self.results.append(Result(cid, group, title, "PASS" if ok else "FAIL", detail, dt, " ".join(argv), log_rel, rc))

    def need_exe(self, name):
        p = self.exe(name)
        if not p.exists():
            return "missing executable: %s" % p
        return None

    # R12-02: 不在 make all 的测试 exe（test_patch_plan*）在门禁内按需自动构建
    _TOOL_HINT_DIRS = ("G:/dev/w64devkit/bin", "/g/dev/w64devkit/bin", "C:/msys64/usr/bin", "/usr/bin")

    def _tool_env(self):
        env = dict(os.environ)
        extra = [d for d in self._TOOL_HINT_DIRS if Path(d).is_dir()]
        if extra:
            env["PATH"] = os.pathsep.join(extra + ([env["PATH"]] if env.get("PATH") else []))
        return env

    def ensure_test_exe(self, name):
        """Return (path, skip_reason, build_error). 缺 exe 时 `make -C core BUILD=<build> <name>.exe`。"""
        p = self.exe(name)
        if p.exists():
            return p, None, None
        if getattr(self.args, "no_autobuild_tests", False):
            return None, "missing executable: %s (--no-autobuild-tests)" % p, None
        env = self._tool_env()
        make = shutil.which("make", path=env.get("PATH"))
        if not make:
            return None, "missing executable: %s (make not found; auto-build unavailable)" % p, None
        goal = p.as_posix()  # = $(BUILD)/<name>.exe（make 目标按 POSIX 斜杠匹配）
        cmd = [make, "-C", str(self.repo / "core"), "-j4", "BUILD=%s" % self.build.as_posix(), goal]
        try:
            cp = subprocess.run(cmd, cwd=str(self.repo), stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                timeout=self.args.timeout, env=env)
        except (OSError, subprocess.TimeoutExpired) as e:
            return None, None, "auto-build %s error: %s" % (name, e)
        out = strip_ansi(to_text(cp.stdout))
        if self.log_dir:
            self.log_dir.mkdir(parents=True, exist_ok=True)
            (self.log_dir / ("autobuild_%s.log" % name)).write_text(
                "# cmd: %s\n# rc: %s\n" % (" ".join(cmd), cp.returncode) + out, encoding="utf-8", errors="replace")
        if cp.returncode != 0 or not p.exists():
            tail = " | ".join(out.strip().splitlines()[-4:])
            return None, None, "auto-build %s failed rc=%s: %s" % (name, cp.returncode, tail[:300])
        return p, None, None

    # ---------------------------------------------------------------- parsers
    @staticmethod
    def p_pass_fail(rc, out, header=r"SELFTEST pass=(\d+) fail=(\d+)"):
        m = re.findall(header, out)
        if not m:
            return False, "no summary line (rc=%s)" % rc
        ps, fl = map(int, m[-1])
        return (rc == 0 and fl == 0 and ps > 0), "pass=%d fail=%d" % (ps, fl)

    @staticmethod
    def p_named_pass_fail(rc, out, fmt):
        m = re.findall(fmt, out)
        if not m:
            return False, "no summary line (rc=%s)" % rc
        ps, fl = map(int, m[-1])
        return (rc == 0 and fl == 0 and ps > 0), "pass=%d fail=%d" % (ps, fl)

    # ---------------------------------------------------------------- checks
    def check_harnesses(self):
        g = "harness"
        a = self.args

        # media
        miss = self.need_exe("harness_media")
        self.add("media_selftest", g, "harness_media selftest", [self.exe("harness_media"), "selftest"],
                 lambda rc, o: self.p_pass_fail(rc, o, r"SELFTEST SUMMARY pass=(\d+) fail=(\d+)"),
                 skip=miss)

        # tanuki
        tan = self._arg(a.tanuki, "VGEMU_TANUKI_DIR")
        miss = self.need_exe("harness_tanuki")
        skip = miss or (None if tan and Path(tan).exists() else "no sample dir (--tanuki / VGEMU_TANUKI_DIR)")
        self.add("tanuki_selftest", g, "harness_tanuki --selftest", [self.exe("harness_tanuki"), tan or "", "--selftest"],
                 lambda rc, o: self.p_pass_fail(rc, o), skip=skip)

        # leaf WA1 / WA2
        for key, cid, envn, title in (("leaf_wa1", "leaf_wa1_selftest", "VGEMU_LEAF_WA1_DIR", "harness_leaf WA1 --selftest"),
                                      ("leaf_wa2", "leaf_wa2_selftest", "VGEMU_LEAF_WA2_DIR", "harness_leaf WA2 --selftest")):
            d = self._arg(getattr(a, key), envn)
            miss = self.need_exe("harness_leaf")
            skip = miss or (None if d and Path(d).exists() else "no sample dir (--%s / %s)" % (key.replace("_", "-"), envn))
            self.add(cid, g, title, [self.exe("harness_leaf"), d or "", "--selftest"],
                     lambda rc, o: self.p_pass_fail(rc, o), skip=skip)

        # silkyplus
        d = self._arg(a.silkyplus, "VGEMU_SILKYPLUS_DIR")
        miss = self.need_exe("harness_silkyplus")
        skip = miss or (None if d and Path(d).exists() else "no sample dir (--silkyplus / VGEMU_SILKYPLUS_DIR)")
        self.add("silkyplus_selftest", g, "harness_silkyplus --selftest", [self.exe("harness_silkyplus"), d or "", "--selftest"],
                 lambda rc, o: self.p_pass_fail(rc, o), skip=skip)

        # blackcyc
        d = self._arg(a.blackcyc, "VGEMU_BLACKCYC_DIR")
        miss = self.need_exe("harness_blackcyc")
        skip = miss or (None if d and Path(d).exists() else "no sample dir (--blackcyc / VGEMU_BLACKCYC_DIR)")
        self.add("blackcyc_selftest", g, "harness_blackcyc --selftest", [self.exe("harness_blackcyc"), d or "", "--selftest"],
                 lambda rc, o: self.p_pass_fail(rc, o), skip=skip)

        # moonstone (R10-11 实现；Makefile 16:27 集成后入 all；缺 exe 时 SKIP)
        d = self._arg(a.moonstone, "VGEMU_MOONSTONE_DIR")
        miss = self.need_exe("harness_moonstone")
        skip = miss or (None if d and Path(d).exists() else "no sample dir (--moonstone / VGEMU_MOONSTONE_DIR)")
        self.add("moonstone_selftest", g, "harness_moonstone --selftest", [self.exe("harness_moonstone"), d or "", "--selftest"],
                 lambda rc, o: self.p_pass_fail(rc, o), skip=skip)

        # haison
        d = self._arg(a.haison, "VGEMU_HAISON_DIR")
        miss = self.need_exe("harness_haison")
        skip = miss or (None if d and Path(d).exists() else "no sample dir (--haison / VGEMU_HAISON_DIR)")
        argv = [self.exe("harness_haison")] + ([d, "--selftest"] if d else ["--selftest"])
        self.add("haison_selftest", g, "harness_haison --selftest", argv,
                 lambda rc, o: self.p_named_pass_fail(rc, o, r"HAISON_SELFTEST_SUMMARY pass=(\d+) fail=(\d+)"), skip=skip)

        # advhd_lua (requires a Script.arc sample; path not stored in repo)
        arc = self._arg(a.advhd_lua_arc, "VGEMU_ADVHD_LUA_ARC")
        miss = self.need_exe("harness_advhd_lua")
        skip = miss or (None if arc and Path(arc).exists() else "no Script.arc sample (--advhd-lua-arc / VGEMU_ADVHD_LUA_ARC)")
        self.add("advhd_lua_selftest", g, "harness_advhd_lua --selftest", [self.exe("harness_advhd_lua"), arc or "", "--selftest"],
                 lambda rc, o: self._parse_advhd_lua(rc, o), skip=skip)

        # offs64 (sparse synthetic big files under workdir; also reads two real >2GiB files read-only)
        miss = self.need_exe("harness_offs64")
        wd = Path(a.offs64_workdir).resolve() if a.offs64_workdir else (self.build / "_gate_offs64")
        self.add("offs64_selftest", g, "harness_offs64 (selftest)", [self.exe("harness_offs64"), "--workdir=%s" % wd],
                 self._parse_offs64, skip=miss)

        # qlie
        miss = self.need_exe("harness_qlie")
        self.add("qlie_selftest", g, "harness_qlie --self-test", [self.exe("harness_qlie"), "--self-test"],
                 lambda rc, o: self.p_named_pass_fail(rc, o, r"self-test: (\d+) passed, (\d+) failed"), skip=miss)

        # renpy
        miss = self.need_exe("harness_renpy")
        self.add("renpy_selftest", g, "harness_renpy --self-test", [self.exe("harness_renpy"), "--self-test"],
                 self._parse_renpy, skip=miss)

        # yuris
        miss = self.need_exe("harness_yuris")
        self.add("yuris_selftest", g, "harness_yuris --self-test", [self.exe("harness_yuris"), "--self-test"],
                 self._parse_yuris, skip=miss)

        # tjs2 synth (no args; runs built-in synthetic regressions)
        miss = self.need_exe("harness_tjs2_synth")
        self.add("synth_selftest", g, "harness_tjs2_synth (synthetic)", [self.exe("harness_tjs2_synth")],
                 self._parse_synth, skip=miss)

    @staticmethod
    def _parse_advhd_lua(rc, out):
        m = re.findall(r"SELFTEST_SUMMARY checks=(\d+) passed=(\d+) failed=(\d+)", out)
        if not m:
            return False, "no SELFTEST_SUMMARY (rc=%s)" % rc
        c, p, f = map(int, m[-1])
        return (rc == 0 and f == 0 and c > 0 and p == c), "checks=%d passed=%d failed=%d" % (c, p, f)

    @staticmethod
    def _parse_offs64(rc, out):
        m = re.findall(r"SUMMARY offs64: pass=(\d+) fail=(\d+) skip=(\d+)", out)
        if not m:
            return False, "no SUMMARY offs64 (rc=%s)" % rc
        p, f, s = map(int, m[-1])
        return (rc == 0 and f == 0 and p > 0), "pass=%d fail=%d skip=%d" % (p, f, s)

    @staticmethod
    def _parse_renpy(rc, out):
        m = re.findall(r"RENPY_SELF_TEST checks=(\d+) failures=(\d+)", out)
        verdict = "RENPY_SELF_TEST=PASS" in out
        if not m:
            return False, "no RENPY_SELF_TEST summary (rc=%s)" % rc
        c, f = map(int, m[-1])
        return (rc == 0 and f == 0 and c > 0 and verdict), "checks=%d failures=%d verdict=%s" % (c, f, "PASS" if verdict else "FAIL")

    @staticmethod
    def _parse_yuris(rc, out):
        m = re.findall(r"SELFTEST checks=(\d+) failed=(\d+) (SELF_TEST=\w+)", out)
        if not m:
            return False, "no SELFTEST summary (rc=%s)" % rc
        c, f, v = m[-1]
        c, f = int(c), int(f)
        return (rc == 0 and f == 0 and c > 0 and v == "SELF_TEST=PASS"), "checks=%d failed=%d %s" % (c, f, v)

    @staticmethod
    def _parse_synth(rc, out):
        m = re.findall(r"PASS synthetic TJS2/krkr host regressions: (\d+) checks", out)
        if not m:
            return False, "no PASS synthetic line (rc=%s)" % rc
        n = int(m[-1])
        return (rc == 0 and n > 0), "checks=%d" % n

    # ---------------------------------------------------------------- R11-21 harnesses
    def check_r11_harnesses(self):
        """R11-21：其余 11 个 harness 入 all 后的门禁项。

        合成自测（无外部样本，始终运行）：pac_selftest / bgi_bp_test / bgi_encoding_test /
        patch_selftest / krkrplay_smoke / krkrz_probe。
        样本项（未给样本/样本目录不存在 → SKIP，不算 PASS）：pac_smoke / bgi_smoke /
        existing_{tyrano,ons,cmvs,artemis} / sys4_probe / sys4_run / advhd_selftest /
        cs2_smoke / siglus_g01_selftest / siglus_flow / sys35_smoke / krkrplay_sample / krkrz_run。
        """
        g, gs = "harness", "harness-sample"
        a = self.args
        self.work.mkdir(parents=True, exist_ok=True)
        smoke = self.repo / "core" / "tests" / "krkr_smoke"

        # ---- 合成自测（不依赖外部样本）----
        miss = self.need_exe("harness_pac")
        self.add("pac_selftest", g, "harness_pac --self-test", [self.exe("harness_pac"), "--self-test"],
                 self._parse_flag_pass(rc_ok_text="PAC_SELF_TEST=PASS"), skip=miss)

        miss = self.need_exe("harness_bgi")
        self.add("bgi_bp_test", g, "harness_bgi --bp-test", [self.exe("harness_bgi"), "--bp-test"],
                 lambda rc, o: self._parse_counts(rc, o, r"BP_TEST checks=(\d+) failed=(\d+)", "checks"), skip=miss)
        self.add("bgi_encoding_test", g, "harness_bgi --encoding-test", [self.exe("harness_bgi"), "--encoding-test"],
                 lambda rc, o: self._parse_counts(rc, o, r"ENCODING_TEST_SUMMARY total=(\d+) failed=(\d+)", "total"), skip=miss)

        miss = self.need_exe("harness_patch")
        penv = dict(os.environ)
        penv["VGEMU_SELFTEST_ROOT"] = str(self.work / "patch_selftest")
        self.add("patch_selftest", g, "harness_patch --self-test", [self.exe("harness_patch"), "--self-test"],
                 lambda rc, o: self._parse_flag_pass("SELF_TEST=PASS", count_pass=True)(rc, o), skip=miss, env=penv)

        miss = self.need_exe("harness_krkrplay")
        skip = miss or (None if smoke.is_dir() else "missing core/tests/krkr_smoke")
        outdir = self.work / "krkrplay_smoke"
        outdir.mkdir(parents=True, exist_ok=True)
        self.add("krkrplay_smoke", g, "harness_krkrplay krkr_smoke --frames=30",
                 [self.exe("harness_krkrplay"), smoke, "--frames=30", "--no-glyph", "--outdir=%s" % outdir, "--name=gate"],
                 lambda rc, o: self._parse_krkrplay(rc, o, 30, 8), skip=skip)

        miss = self.need_exe("harness_krkrz")
        skip = miss or (None if smoke.is_dir() else "missing core/tests/krkr_smoke")
        self.add("krkrz_probe", g, "harness_krkrz probe krkr_smoke", [self.exe("harness_krkrz"), "probe", smoke],
                 self._parse_krkrz_probe, skip=skip)

        # ---- 样本项（缺样本 SKIP）----
        miss = self.need_exe("harness_pac")
        d = self._arg(a.pac, "VGEMU_PAC_DIR")
        skip = miss or (None if d and Path(d).exists() else "no sample dir (--pac / VGEMU_PAC_DIR)")
        self.add("pac_smoke", gs, "harness_pac --root <sample> --frames 60",
                 [self.exe("harness_pac"), "--root", d or "", "--frames", "60"], self._parse_pac_smoke, skip=skip)

        miss = self.need_exe("harness_bgi")
        d = self._arg(a.bgi, "VGEMU_BGI_DIR")
        skip = miss or (None if d and Path(d).exists() else "no sample dir (--bgi / VGEMU_BGI_DIR)")
        self.add("bgi_smoke", gs, "harness_bgi <sample> --frames 60",
                 [self.exe("harness_bgi"), d or "", "--frames", "60"], self._parse_bgi_smoke, skip=skip)

        miss = self.need_exe("harness_existing")
        for opt, envn, cmd in (
            ("existing_tyrano", "VGEMU_EXISTING_TYRANO_DIR", "tyrano-run"),
            ("existing_ons", "VGEMU_EXISTING_ONS_DIR", "ons-run"),
            ("existing_cmvs", "VGEMU_EXISTING_CMVS_DIR", "cmvs-run"),
            ("existing_artemis", "VGEMU_EXISTING_ARTEMIS_DIR", "artemis-run"),
        ):
            cid = opt
            d = self._arg(getattr(a, opt), envn)
            skip = miss or (None if d and Path(d).exists() else "no sample dir (--%s / %s)" % (opt.replace("_", "-"), envn))
            argv = [self.exe("harness_existing"), cmd, d or "", "--frames=60", "--auto"]
            if cmd == "cmvs-run":
                sd = self.work / "existing_cmvs_saves"
                sd.mkdir(parents=True, exist_ok=True)
                argv.append("--savedir=%s" % sd)
            self.add(cid, gs, "harness_existing %s <sample> --frames=60 --auto" % cmd, argv,
                     lambda rc, o, cmd=cmd: self._parse_existing_frame(rc, o, cmd), skip=skip)

        miss = self.need_exe("harness_sys4")
        d = self._arg(a.sys4, "VGEMU_SYS4_DIR")
        skip = miss or (None if d and Path(d).exists() else "no sample dir (--sys4 / VGEMU_SYS4_DIR)")
        self.add("sys4_probe", gs, "harness_sys4 probe <sample>", [self.exe("harness_sys4"), "probe", d or ""],
                 self._parse_sys4_probe, skip=skip)
        self.add("sys4_run", gs, "harness_sys4 run <sample> --frames=120",
                 [self.exe("harness_sys4"), "run", d or "", "--frames=120", "--quiet"],
                 lambda rc, o: self._parse_sys4_run(rc, o, 120), skip=skip)

        miss = self.need_exe("harness_advhd")
        d = self._arg(a.advhd, "VGEMU_ADVHD_DIR")
        skip = miss or (None if d and Path(d).exists() else "no sample dir (--advhd / VGEMU_ADVHD_DIR)")
        self.add("advhd_selftest", gs, "harness_advhd <sample> --selftest", [self.exe("harness_advhd"), d or "", "--selftest"],
                 self._parse_advhd_selftest, skip=skip)

        miss = self.need_exe("harness_cs2")
        d = self._arg(a.cs2, "VGEMU_CS2_DIR")
        skip = miss or (None if d and Path(d).exists() else "no sample dir (--cs2 / VGEMU_CS2_DIR)")
        cs2_out = self.work / "cs2_out"
        cs2_out.mkdir(parents=True, exist_ok=True)
        # 注：harness_cs2 内置判定为 messages>=3 && bg_switches>=2 && images_decoded>=3 && shots>=3；
        # 14 条消息只解出 1 张图（HARNESS FAIL），40 条消息实测 images_decoded=8 → 用 40。
        self.add("cs2_smoke", gs, "harness_cs2 <sample> <out> --max-messages 40",
                 [self.exe("harness_cs2"), d or "", cs2_out, "--max-messages", "40", "--max-frames", "60000"],
                 self._parse_cs2, skip=skip)

        miss = self.need_exe("harness_siglus")
        d = self._arg(a.siglus, "VGEMU_SIGLUS_DIR")
        skip = miss or (None if d and Path(d).exists() else "no sample dir (--siglus / VGEMU_SIGLUS_DIR)")
        sig_out = self.work / "siglus"
        sig_out.mkdir(parents=True, exist_ok=True)
        self.add("siglus_g01_selftest", gs, "harness_siglus <sample> --g01-selftest",
                 [self.exe("harness_siglus"), "--root", d or "", "--out", sig_out, "--g01-selftest"],
                 self._parse_siglus_g01, skip=skip)
        # harness_siglus 只认空格分参的 --frames N（--frames=N 会被忽略并退化为 legacy 模式）
        self.add("siglus_flow", gs, "harness_siglus <sample> --frames 1200 --no-tw --select=1",
                 [self.exe("harness_siglus"), "--root", d or "", "--out", sig_out, "--frames", "1200", "--no-tw",
                  "--select=1", "--max-messages", "100"],
                 self._parse_siglus_flow, skip=skip)

        miss = self.need_exe("harness_sys35")
        d = self._arg(a.sys35, "VGEMU_SYS35_DIR")
        skip = miss or (None if d and Path(d).exists() else "no sample dir (--sys35 / VGEMU_SYS35_DIR)")
        self.add("sys35_smoke", gs, "harness_sys35 <sample> --frames=60", [self.exe("harness_sys35"), d or "", "--frames=60"],
                 lambda rc, o: self._parse_sys35(rc, o, 60), skip=skip)

        # ---- 可选真样本（krkrplay / krkrz）；未提供则 SKIP ----
        miss = self.need_exe("harness_krkrplay")
        d = self._arg(a.krkr_games, "VGEMU_KRKR_DIR")
        skip = miss or (None if d and Path(d).exists() else "no sample dir (--krkr-games / VGEMU_KRKR_DIR) [optional]")
        kp_out = self.work / "krkrplay_sample"
        kp_out.mkdir(parents=True, exist_ok=True)
        self.add("krkrplay_sample", gs, "harness_krkrplay <sample> --frames=60",
                 [self.exe("harness_krkrplay"), d or "", "--frames=60", "--no-glyph", "--outdir=%s" % kp_out, "--name=gate"],
                 lambda rc, o: self._parse_krkrplay(rc, o, 60, 1), skip=skip)

        miss = self.need_exe("harness_krkrz")
        d = self._arg(a.krkrz, "VGEMU_KRKRZ_DIR")
        skip = miss or (None if d and Path(d).exists() else "no sample dir (--krkrz / VGEMU_KRKRZ_DIR) [optional]")
        self.add("krkrz_run", gs, "harness_krkrz run <sample> --frames=60",
                 [self.exe("harness_krkrz"), "run", d or "", "--frames=60"],
                 lambda rc, o: self._parse_krkrz_run(rc, o, 60), skip=skip)

    @staticmethod
    def _parse_flag_pass(rc_ok_text, count_pass=False):
        def parse(rc, out):
            hit = rc_ok_text in out
            if not hit:
                return False, "no %s (rc=%s)" % (rc_ok_text, rc)
            detail = rc_ok_text
            if count_pass:
                detail += " pass_lines=%d" % len(re.findall(r"^PASS\b", out, re.M))
            return rc == 0, detail
        return parse

    @staticmethod
    def _parse_counts(rc, out, fmt, label):
        m = re.findall(fmt, out)
        if not m:
            return False, "no %s summary line (rc=%s)" % (label, rc)
        n, f = map(int, m[-1])
        return (rc == 0 and f == 0 and n > 0), "%s=%d failed=%d" % (label, n, f)

    @staticmethod
    def _parse_krkrplay(rc, out, want_frames, min_distinct):
        m = re.search(r"^RESULT frames=(\d+) size=(\d+)x(\d+) exited=(\d+) distinct=(\d+)", out, re.M)
        if not m:
            return False, "no RESULT line (rc=%s)" % rc
        fr, w, h, ex, dist = map(int, m.groups())
        ok = (rc == 0 and "STARTUP OK" in out and fr == want_frames and ex == 0 and dist >= min_distinct)
        return ok, "frames=%d size=%dx%d exited=%d distinct=%d (min distinct=%d)" % (fr, w, h, ex, dist, min_distinct)

    @staticmethod
    def _parse_krkrz_probe(rc, out):
        m = re.search(r"^probe=(\d+) engine=krkrz display=(.+)$", out, re.M)
        if not m:
            return False, "no probe=... engine=krkrz line (rc=%s)" % rc
        return rc == 0, "probe=%s engine=krkrz display=%s (synthetic smoke; probe=0 expected)" % (m.group(1), m.group(2).strip())

    @staticmethod
    def _parse_krkrz_run(rc, out, want_frames):
        m = re.search(r"^frames=(\d+) size=(\d+)x(\d+) exited=(\d+)", out, re.M)
        if not m:
            return False, "no frames= summary line (rc=%s)" % rc
        fr, w, h, ex = map(int, m.groups())
        s = re.search(r"^stats: packs=(\d+) files=(\d+) .*texts_shown=(\d+)", out, re.M)
        ok = (rc == 0 and "START OK" in out and fr == want_frames)
        return ok, "frames=%d size=%dx%d exited=%d%s" % (fr, w, h, ex, (" packs=%d files=%d texts=%d" % (int(s.group(1)), int(s.group(2)), int(s.group(3)))) if s else "")

    @staticmethod
    def _parse_pac_smoke(rc, out):
        m = re.search(r"^PROBE=(\d+)", out, re.M)
        if not m:
            return False, "no PROBE= line (rc=%s)" % rc
        ok = rc == 0 and "START_OK" in out and int(m.group(1)) > 0
        return ok, "PROBE=%s START_OK" % m.group(1)

    @staticmethod
    def _parse_bgi_smoke(rc, out):
        m = re.search(r"^SUMMARY frames=(\d+) images=(\d+) image_fail=(\d+) .*?exited=(\d+)", out, re.M)
        if not m:
            return False, "no SUMMARY line (rc=%s)" % rc
        fr, im, imf, ex = map(int, m.groups())
        ok = rc == 0 and "START OK" in out and fr > 0 and int(ex) == 0
        return ok, "frames=%d images=%d image_fail=%d exited=%d" % (fr, im, imf, ex)

    @staticmethod
    def _parse_existing_frame(rc, out, cmd):
        m = re.findall(r"^frames=(\d+) size=(\d+)x(\d+) exited=(\d+) distinct=(\d+) max_nonblack=([\d.]+)", out, re.M)
        if not m:
            return False, "no frames= summary (rc=%s)" % rc
        fr, w, h, ex, dist, nb = m[-1]
        ok = rc == 0 and "STARTUP OK" in out and int(fr) == 60 and int(ex) == 0 and int(dist) >= 1
        return ok, "%s frames=%s size=%sx%s exited=%s distinct=%s max_nonblack=%s" % (cmd, fr, w, h, ex, dist, nb)

    @staticmethod
    def _parse_sys4_probe(rc, out):
        m = re.search(r"^chosen: (\w+) \((\d+)\)", out, re.M)
        if not m:
            return False, "no chosen: line (rc=%s)" % rc
        ok = rc == 0 and m.group(1) == "sys4" and int(m.group(2)) > 0
        return ok, "chosen=%s score=%s" % (m.group(1), m.group(2))

    @staticmethod
    def _parse_sys4_run(rc, out, want_frames):
        m = re.search(r"^RESULT frames=(\d+) exited=(\d+) elapsed_ms=(\d+)", out, re.M)
        if not m:
            return False, "no RESULT line (rc=%s)" % rc
        fr, ex, ms = map(int, m.groups())
        ok = rc == 0 and "STARTUP OK" in out and fr == want_frames and ex == 0
        return ok, "frames=%d exited=%d elapsed_ms=%d" % (fr, ex, ms)

    @staticmethod
    def _parse_advhd_selftest(rc, out):
        m = re.findall(r"ADVHD_SELFTEST_SUMMARY pass=(\d+) fail=(\d+)", out)
        if not m:
            return False, "no ADVHD_SELFTEST_SUMMARY (rc=%s)" % rc
        p, f = map(int, m[-1])
        return (rc == 0 and f == 0 and p > 0), "pass=%d fail=%d" % (p, f)

    @staticmethod
    def _parse_cs2(rc, out):
        ok_line = re.search(r"^HARNESS OK\s*$", out, re.M) is not None
        s = re.search(r"^SUMMARY probe=(\d+) archives=(\d+) .*?messages=(\d+) .*?frames=(\d+) distinct=(\d+) shots=(\d+) state=(\w+)", out, re.M)
        detail = "HARNESS %s" % ("OK" if ok_line else "FAIL")
        if s:
            detail += " probe=%s archives=%s messages=%s frames=%s distinct=%s shots=%s state=%s" % s.groups()
        return (rc == 0 and ok_line), detail

    @staticmethod
    def _parse_siglus_g01(rc, out):
        m = re.findall(r"g01_selftest: total=(\d+) g01=(\d+) ok=(\d+) fail=(\d+)", out)
        if not m:
            return False, "no g01_selftest summary (rc=%s)" % rc
        tot, g01, okn, fail = map(int, m[-1])
        return (rc == 0 and fail == 0 and okn > 0), "total=%d g01=%d ok=%d fail=%d" % (tot, g01, okn, fail)

    @staticmethod
    def _parse_siglus_flow(rc, out):
        m = re.search(r"^summary: mode=frames frames=(\d+) canvas=(\d+)x(\d+) scene=(\S+).*?texts=(\d+).*?distinct=(\d+).*?result=(\w+)", out, re.M)
        if not m:
            return False, "no summary: mode=frames line (rc=%s)" % rc
        fr, w, h, scene, texts, dist, res = m.groups()
        ok = rc == 0 and res == "OK" and int(texts) > 0
        return ok, "frames=%s canvas=%sx%s scene=%s texts=%s distinct=%s result=%s" % (fr, w, h, scene, texts, dist, res)

    @staticmethod
    def _parse_sys35(rc, out, want_frames):
        m = re.search(r"^\[sys35\] frames=(\d+) distinct=(\d+) nonblack_frames=(\d+) exited=(\d+)", out, re.M)
        if not m:
            return False, "no [sys35] frames= line (rc=%s)" % rc
        fr, dist, nb, ex = map(int, m.groups())
        ok = rc == 0 and fr == want_frames and dist >= 1
        return ok, "frames=%d distinct=%d nonblack_frames=%d exited=%d" % (fr, dist, nb, ex)

    # ---------------------------------------------------------------- engines / tools
    def check_engines_tools(self):
        g = "engines/tools"
        miss = self.need_exe("vgtest")
        self.add("vgtest_engines", g, "vgtest engines", [self.exe("vgtest"), "engines"], self._parse_engines, skip=miss)

        ed = self.tools / "engine_detect.py"
        self.add("engine_detect_selftest", g, "engine_detect.py --selftest",
                 [sys.executable, ed, "--selftest"], self._parse_detect,
                 skip=None if ed.exists() else "missing tools/engine_detect.py")

        script = self._arg(self.args.ios_static_check, "VGEMU_IOS_STATIC_CHECK")
        if not script:
            cand = self.repo.parent / "VGEmuTmp" / "ios8" / "static_check.py"
            if cand.exists():
                script = str(cand)
        if script and Path(script).exists():
            self.add("ios_static_check", g, "iOS static_check", [
                sys.executable, script, "--ios-dir", self.repo / "ios", "--core-dir", self.repo / "core"],
                self._parse_static_check)
        else:
            self.results.append(Result("ios_static_check", g, "iOS static_check", "SKIP",
                                       "no static_check.py (--ios-static-check / VGEMU_IOS_STATIC_CHECK)"))

    def _parse_engines(self, rc, out):
        names = []
        for line in out.splitlines():
            m = re.match(r"^([A-Za-z0-9_]+)\s{2,}\S", line)
            if m:
                names.append(m.group(1))
        n = len(names)
        exp = self.args.expect_engines
        ok = (rc == 0 and n >= exp)
        return ok, "%d engines (expect %d)[%s]" % (n, exp, ",".join(names))

    @staticmethod
    def _parse_detect(rc, out):
        m = re.findall(r"families_total=(\d+) tested=(\d+) passed=(\d+) failed=(\d+) markerless=(\d+) markers=(\d+)", out)
        if not m:
            return False, "no families_total line (rc=%s)" % rc
        ft, te, pa, fa, ml, mk = map(int, m[-1])
        rc_line = "SELFTEST_RC=0" in out
        ok = (rc == 0 and fa == 0 and te == pa and te > 0 and rc_line)
        return ok, "families=%d tested=%d passed=%d failed=%d markerless=%d markers=%d" % (ft, te, pa, fa, ml, mk)

    @staticmethod
    def _parse_static_check(rc, out):
        m = re.findall(r"基线/结构必需检查: (\d+)/(\d+) 通过", out)
        verdict = "STATIC CHECK: PASS" in out
        warns = len(re.findall(r"^\s*WARN\b", out, re.M))
        base = "%s/%s" % (m[-1][0], m[-1][1]) if m else "?/?"
        ok = (rc == 0 and verdict and (not m or m[-1][0] == m[-1][1]))
        return ok, "%s verdict=%s warns=%d" % (base, "PASS" if verdict else "FAIL", warns)

    # ---------------------------------------------------------------- R12-02 core tests (R11-19 patch_plan)
    def check_core_tests(self):
        """R12-02：R11-19 的 patch_plan 单元测试 + KrkrEngine 集成测试（不在 make all；门禁按需自动构建）。"""
        g = "core-tests"
        self.work.mkdir(parents=True, exist_ok=True)

        # 1) test_patch_plan：纯合成（scratch 走 --gate-workdir；无样本）
        p, skip, err = self.ensure_test_exe("test_patch_plan")
        if err:
            self.results.append(Result("patch_plan_unit", g, "test_patch_plan (R11-19 unit)", "FAIL", err))
        else:
            scratch = self.work / "patch_plan_scratch"
            self.add("patch_plan_unit", g, "test_patch_plan (R11-19 unit)",
                     [p or self.exe("test_patch_plan"), scratch],
                     lambda rc, o: self._parse_checks_summary(rc, o, 53), skip=skip)

        # 2) test_patch_plan_krkr：需要合成 fixture 目录（--patch-plan-fixture / VGEMU_PATCH_PLAN_FIXTURE；
        #    缺省找 <repo 上级>/VGEmuTmp/r11/R11-19/krkr_fixture）；缺 fixture → SKIP
        fixture = self._arg(getattr(self.args, "patch_plan_fixture", None), "VGEMU_PATCH_PLAN_FIXTURE")
        if not fixture or not Path(fixture).is_dir():
            cand = self.repo.parent / "VGEmuTmp" / "r11" / "R11-19" / "krkr_fixture"
            if cand.is_dir():
                fixture = str(cand)
        if not fixture or not Path(fixture).is_dir():
            self.results.append(Result("patch_plan_krkr", g, "test_patch_plan_krkr (R11-19 KrkrEngine)", "SKIP",
                                       "no patch_plan fixture dir (--patch-plan-fixture / VGEMU_PATCH_PLAN_FIXTURE)"))
            return
        p, skip, err = self.ensure_test_exe("test_patch_plan_krkr")
        if err:
            self.results.append(Result("patch_plan_krkr", g, "test_patch_plan_krkr (R11-19 KrkrEngine)", "FAIL", err))
        else:
            scratch = self.work / "krkr_plan_scratch"
            self.add("patch_plan_krkr", g, "test_patch_plan_krkr (R11-19 KrkrEngine)",
                     [p or self.exe("test_patch_plan_krkr"), fixture, scratch],
                     lambda rc, o: self._parse_checks_summary(rc, o, 11), skip=skip)

    @staticmethod
    def _parse_checks_summary(rc, out, min_checks):
        m = re.findall(r"SUMMARY: (\d+) checks, (\d+) failed", out)
        if not m:
            return False, "no SUMMARY: N checks, M failed (rc=%s)" % rc
        n, f = map(int, m[-1])
        ok = rc == 0 and f == 0 and n >= min_checks
        return ok, "checks=%d failed=%d (min %d)" % (n, f, min_checks)

    # ---------------------------------------------------------------- extras
    def check_extras(self):
        g = "extras"
        for exe, cid, title, fmt in (
            ("win32_selftest", "compat_win32_selftest", "win32_selftest", r"SUMMARY win32_selftest PASS=(\d+) FAIL=(\d+)"),
            ("x86_selftest", "compat_x86_selftest", "x86_selftest", r"SUMMARY x86_selftest PASS=(\d+) FAIL=(\d+)"),
            ("harness_compat_jit", "compat_jit_selftest", "harness_compat_jit", r"SUMMARY harness_a64_jit PASS=(\d+) FAIL=(\d+)"),
            ("harness_compat_bridge", "compat_bridge_selftest", "harness_compat_bridge", r"SUMMARY harness_bridge PASS=(\d+) FAIL=(\d+)"),
            # R12-02: R11-14 新增 2 个 compat 自测（make all 已有）
            ("harness_compat_bridge2", "compat_bridge2_selftest", "harness_compat_bridge2", r"SUMMARY harness_compat_bridge2 PASS=(\d+) FAIL=(\d+)"),
            ("harness_compat_win32_ext", "compat_win32_ext_selftest", "harness_compat_win32_ext", r"SUMMARY harness_compat_win32_ext PASS=(\d+) FAIL=(\d+)"),
        ):
            miss = self.need_exe(exe)
            self.add(cid, g, title, [self.exe(exe)],
                     lambda rc, o, fmt=fmt: self.p_named_pass_fail(rc, o, fmt), skip=miss)

        miss = self.need_exe("harness_compat_runtime")
        sample = self._arg(self.args.compat_runtime_sample, "VGEMU_COMPAT_RUNTIME_SAMPLE")
        argv = [self.exe("harness_compat_runtime")] + ([sample] if sample else [])
        self.add("compat_runtime_selftest", g, "harness_compat_runtime", argv,
                 lambda rc, o: self.p_named_pass_fail(rc, o, r"SUMMARY harness_compat_runtime PASS=(\d+) FAIL=(\d+)"), skip=miss)

        # R12-02: compat_jit_bench（R11-14；真实 PE 经 --compat-jit-sample / VGEMU_COMPAT_JIT_SAMPLE，可选）
        miss = self.need_exe("compat_jit_bench")
        jsample = self._arg(getattr(self.args, "compat_jit_sample", None), "VGEMU_COMPAT_JIT_SAMPLE")
        jargv = [self.exe("compat_jit_bench")] + ([jsample] if jsample else [])
        self.add("compat_jit_bench", g, "compat_jit_bench (JIT bench; real PE optional)", jargv,
                 self._parse_jit_bench, skip=miss)

        cov = self.tools / "engine_coverage.py"
        self.add("engine_coverage_check", g, "engine_coverage.py --check", [sys.executable, cov, "--check"],
                 self._parse_coverage, skip=None if cov.exists() else "missing tools/engine_coverage.py")

        cs = self.tools / "compat_scan.py"
        self.add("compat_scan_selftest", g, "compat_scan.py --selftest", [sys.executable, cs, "--selftest"],
                 self._parse_compat_scan, skip=None if cs.exists() else "missing tools/compat_scan.py")

    @staticmethod
    def _parse_jit_bench(rc, out):
        m = re.search(r"^SUMMARY compat_jit_bench host=(\S+) native_compiled=(\d+) interp_Minsn_s=([\d.]+) "
                      r"interp_ns_per_x86_insn=([\d.]+) a64_steps_per_x86_insn=([\d.]+) jit_emulated_ns_per_step=([\d.]+)",
                      out, re.M)
        if not m:
            return False, "no SUMMARY compat_jit_bench line (rc=%s)" % rc
        same = "real_pe identical exit code" in out
        skipped = "real_pe skipped" in out
        det = "host=%s native_compiled=%s interp_ns/x86_insn=%s a64_steps/x86_insn=%s jit_ns/step=%s%s" % (
            m.group(1), m.group(2), m.group(4), m.group(5), m.group(6),
            " real_pe=tiers-identical" if same else (" real_pe=skipped(no sample)" if skipped else ""))
        return rc == 0, det

    @staticmethod
    def _parse_coverage(rc, out):
        m = re.findall(r"COVERAGE_CHECK (PASS|FAIL) \((\d+) checks failed\)", out)
        if not m:
            return False, "no COVERAGE_CHECK line (rc=%s)" % rc
        v, f = m[-1]
        return (rc == 0 and v == "PASS" and int(f) == 0), "verdict=%s checks_failed=%s" % (v, f)

    @staticmethod
    def _parse_compat_scan(rc, out):
        m = re.findall(r"fixtures_total=(\d+) passed=(\d+) failed=(\d+) real_ok=(\d+) real_skip=(\d+)", out)
        if not m:
            return False, "no fixtures_total line (rc=%s)" % rc
        ft, pa, fa, ro, rs = map(int, m[-1])
        ok = (rc == 0 and fa == 0 and ft > 0 and pa == ft)
        return ok, "fixtures=%d passed=%d failed=%d real_ok=%d real_skip=%d" % (ft, pa, fa, ro, rs)

    # ---------------------------------------------------------------- output
    def render(self):
        rows = self.results
        n_pass = sum(1 for r in rows if r.status == "PASS")
        n_fail = sum(1 for r in rows if r.status == "FAIL")
        n_skip = sum(1 for r in rows if r.status == "SKIP")
        rc = 1 if n_fail else (2 if n_skip else 0)
        verdict = "PASS" if rc == 0 else ("FAIL" if rc == 1 else "INCOMPLETE")

        md = []
        md.append("# Moonreel 统一回归门禁结果")
        md.append("")
        md.append("- build: `%s`" % self.build)
        md.append("- repo: `%s`" % self.repo)
        md.append("- 生成时间(本地): %s" % time.strftime("%Y-%m-%d %H:%M:%S"))
        md.append("- 汇总: **%s** — PASS=%d FAIL=%d SKIP=%d (共 %d 项)" % (verdict, n_pass, n_fail, n_skip, len(rows)))
        md.append("")
        md.append("| # | 组 | 检查项 | 结果 | 数字/摘要 | 耗时(s) |")
        md.append("|---|----|--------|------|-----------|---------|")
        for i, r in enumerate(rows, 1):
            det = r.detail.replace("|", "\\|")
            md.append("| %d | %s | %s | %s | %s | %.1f |" % (i, r.group, r.title, r.status, det, r.seconds))
        md.append("")
        text = "\n".join(md)
        print(text)

        if self.args.md:
            Path(self.args.md).write_text(text + "\n", encoding="utf-8")
        if self.args.json:
            payload = {
                "build": str(self.build), "repo": str(self.repo),
                "time_local": time.strftime("%Y-%m-%d %H:%M:%S"),
                "verdict": verdict, "rc": rc, "pass": n_pass, "fail": n_fail, "skip": n_skip,
                "results": [r.as_dict() for r in rows],
            }
            Path(self.args.json).write_text(json.dumps(payload, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
        print("\nGATE %s rc=%d pass=%d fail=%d skip=%d" % (verdict, rc, n_pass, n_fail, n_skip))
        return rc

    def run(self):
        if not self.build.is_dir():
            print("[gate] build dir not found: %s" % self.build)
            return 1
        self.check_harnesses()
        self.check_r11_harnesses()
        self.check_engines_tools()
        self.check_core_tests()
        if not self.args.no_extras:
            self.check_extras()
        return self.render()


def main(argv=None):
    ap = argparse.ArgumentParser(description="Moonreel unified regression gate (R10-22; R11-21 harness expansion; R12-02 patch_plan tests + compat extras)")
    ap.add_argument("--build", default=os.environ.get("VGEMU_BUILD", ""), help="make BUILD 目录（含 vgtest.exe / harness_*.exe）")
    ap.add_argument("--repo-root", default=str(Path(__file__).resolve().parent.parent))
    ap.add_argument("--tanuki", default=None)
    ap.add_argument("--leaf-wa1", dest="leaf_wa1", default=None)
    ap.add_argument("--leaf-wa2", dest="leaf_wa2", default=None)
    ap.add_argument("--silkyplus", default=None)
    ap.add_argument("--blackcyc", default=None)
    ap.add_argument("--moonstone", default=None)
    ap.add_argument("--haison", default=None)
    ap.add_argument("--advhd-lua-arc", dest="advhd_lua_arc", default=None)
    ap.add_argument("--compat-runtime-sample", dest="compat_runtime_sample", default=None)
    ap.add_argument("--compat-jit-sample", dest="compat_jit_sample", default=None,
                    help="R12-02: compat_jit_bench 的真实 PE 样本（可选；/ VGEMU_COMPAT_JIT_SAMPLE）")
    ap.add_argument("--patch-plan-fixture", dest="patch_plan_fixture", default=None,
                    help="R12-02: test_patch_plan_krkr 的合成 fixture 目录（/ VGEMU_PATCH_PLAN_FIXTURE；缺省找 VGEmuTmp/r11/R11-19/krkr_fixture）")
    ap.add_argument("--no-autobuild-tests", dest="no_autobuild_tests", action="store_true",
                    help="R12-02: 不自动 make test_patch_plan*.exe（缺 exe 时 SKIP）")
    ap.add_argument("--ios-static-check", dest="ios_static_check", default=None)
    ap.add_argument("--offs64-workdir", dest="offs64_workdir", default=None)
    # R11-21 新增样本/输出选项（全部可选；缺省对应项 SKIP）
    ap.add_argument("--gate-workdir", dest="gate_workdir", default=None)
    ap.add_argument("--pac", default=None)
    ap.add_argument("--bgi", default=None)
    ap.add_argument("--existing-tyrano", dest="existing_tyrano", default=None)
    ap.add_argument("--existing-ons", dest="existing_ons", default=None)
    ap.add_argument("--existing-cmvs", dest="existing_cmvs", default=None)
    ap.add_argument("--existing-artemis", dest="existing_artemis", default=None)
    ap.add_argument("--sys4", default=None)
    ap.add_argument("--advhd", default=None)
    ap.add_argument("--cs2", default=None)
    ap.add_argument("--siglus", default=None)
    ap.add_argument("--sys35", default=None)
    ap.add_argument("--krkr-games", dest="krkr_games", default=None)
    ap.add_argument("--krkrz", default=None)
    ap.add_argument("--expect-engines", dest="expect_engines", type=int, default=DEFAULT_EXPECT_ENGINES)
    ap.add_argument("--timeout", type=int, default=1800)
    ap.add_argument("--log-dir", dest="log_dir", default=None)
    ap.add_argument("--md", default=None)
    ap.add_argument("--json", default=None)
    ap.add_argument("--no-extras", action="store_true")
    args = ap.parse_args(argv)
    if not args.build:
        ap.error("--build DIR (或 VGEMU_BUILD) 必填")
    return Gate(args).run()


if __name__ == "__main__":
    sys.exit(main())
