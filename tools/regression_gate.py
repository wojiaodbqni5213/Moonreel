#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Moonreel 统一回归门禁（R10-22）。

一处运行全部 harness selftest + vgtest engines + tools/engine_detect.py --selftest
+ iOS static_check，输出 pass/fail 表（可选写 Markdown / JSON / 逐项日志）。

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

其余选项:
    --log-dir DIR       逐项保存 stdout+stderr 日志
    --md FILE           写 Markdown 结果表
    --json FILE         写 JSON 结果
    --expect-engines N  vgtest engines 期望引擎数（默认 24；R10 末 system3+moonstone 入列后）
    --offs64-workdir DIR   offs64 合成大文件工作目录（默认 <build>/_gate_offs64）
    --timeout SEC       单项超时（默认 1800）
    --no-extras         跳过附加项（compat 5 项 + engine_coverage --check + compat_scan --selftest）

退出码: 0=全部 PASS；1=有 FAIL；2=无 FAIL 但有 SKIP。
"""
from __future__ import annotations

import argparse
import json
import os
import re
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

    # ---------------------------------------------------------------- helpers
    def exe(self, name: str) -> Path:
        return self.build / (name + ".exe")

    def _arg(self, cli_val, env_name):
        if cli_val:
            return cli_val
        v = os.environ.get(env_name, "")
        return v.strip() or None

    def _run(self, cid, group, title, argv, timeout=None):
        argv = [str(a) for a in argv]
        t0 = time.time()
        try:
            p = subprocess.run(argv, cwd=str(self.repo), stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                               timeout=timeout or self.args.timeout)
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

    def add(self, cid, group, title, argv, parse, timeout=None, skip=None):
        """parse(rc, out) -> (ok: bool, detail: str)"""
        if skip is not None:
            self.results.append(Result(cid, group, title, "SKIP", skip))
            return
        rc, out, dt, log_rel, err, argv = self._run(cid, group, title, argv, timeout)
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

    # ---------------------------------------------------------------- extras
    def check_extras(self):
        g = "extras"
        for exe, cid, title, fmt in (
            ("win32_selftest", "compat_win32_selftest", "win32_selftest", r"SUMMARY win32_selftest PASS=(\d+) FAIL=(\d+)"),
            ("x86_selftest", "compat_x86_selftest", "x86_selftest", r"SUMMARY x86_selftest PASS=(\d+) FAIL=(\d+)"),
            ("harness_compat_jit", "compat_jit_selftest", "harness_compat_jit", r"SUMMARY harness_a64_jit PASS=(\d+) FAIL=(\d+)"),
            ("harness_compat_bridge", "compat_bridge_selftest", "harness_compat_bridge", r"SUMMARY harness_bridge PASS=(\d+) FAIL=(\d+)"),
        ):
            miss = self.need_exe(exe)
            self.add(cid, g, title, [self.exe(exe)],
                     lambda rc, o, fmt=fmt: self.p_named_pass_fail(rc, o, fmt), skip=miss)

        miss = self.need_exe("harness_compat_runtime")
        sample = self._arg(self.args.compat_runtime_sample, "VGEMU_COMPAT_RUNTIME_SAMPLE")
        argv = [self.exe("harness_compat_runtime")] + ([sample] if sample else [])
        self.add("compat_runtime_selftest", g, "harness_compat_runtime", argv,
                 lambda rc, o: self.p_named_pass_fail(rc, o, r"SUMMARY harness_compat_runtime PASS=(\d+) FAIL=(\d+)"), skip=miss)

        cov = self.tools / "engine_coverage.py"
        self.add("engine_coverage_check", g, "engine_coverage.py --check", [sys.executable, cov, "--check"],
                 self._parse_coverage, skip=None if cov.exists() else "missing tools/engine_coverage.py")

        cs = self.tools / "compat_scan.py"
        self.add("compat_scan_selftest", g, "compat_scan.py --selftest", [sys.executable, cs, "--selftest"],
                 self._parse_compat_scan, skip=None if cs.exists() else "missing tools/compat_scan.py")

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
        self.check_engines_tools()
        if not self.args.no_extras:
            self.check_extras()
        return self.render()


def main(argv=None):
    ap = argparse.ArgumentParser(description="Moonreel unified regression gate (R10-22)")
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
    ap.add_argument("--ios-static-check", dest="ios_static_check", default=None)
    ap.add_argument("--offs64-workdir", dest="offs64_workdir", default=None)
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
