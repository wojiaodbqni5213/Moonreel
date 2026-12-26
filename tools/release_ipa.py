#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Moonreel IPA 发布审计归档入口（纯标准库；Windows / macOS / Linux / CI runner 均可运行）。

把 tools/audit_ipa.py 的审计接入发布流程：
  1. 用最新符号期望表（--symbol-profile latest = r11：r9b 21 项 + R10 新增 9 项 + R11 新增 23 项 = 53 项）审计 IPA；
  2. 写出 <out-dir>/audit_<label>.json 与 audit_<label>.txt；
  3. 追加记录到 <out-dir>/release_ledger.json（并刷新 release_ledger.md）；
  4. 记录 git HEAD / dirty 状态 / IPA md5 / 符号命中数，供逐轮追溯；
  5. 退出码：0 = PASS，1 = FAIL（或 --strict 下 WARN），2 = 参数/IO/解析错误。

用法：
  python tools/release_ipa.py --ipa Moonreel-unsigned.ipa --label r11-cm --source cm
  python tools/release_ipa.py --ipa ios/build/Moonreel-unsigned.ipa --label gha-$(git rev-parse --short HEAD) --out-dir ios/build/release
  python tools/release_ipa.py --selftest

CI：.github/workflows/ios-ipa.yml / codemagic.yaml 在打包后调用本脚本（label 带 CI 来源与 SHA）。
本地：tools/ci_release_watch.py 下载 IPA 后直接调用本模块 archive_audit()。
"""
from __future__ import annotations

import argparse
import json
import os
import shutil
import subprocess
import sys
import tempfile
from datetime import datetime, timezone

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import audit_ipa  # noqa: E402

RELEASE_LEDGER_SCHEMA = "vgemu.release_ledger/1"
RELEASE_TOOL_VERSION = "1.0.0"


def _now_utc() -> str:
    return datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def default_repo_root() -> str:
    return os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def _git(repo: str, *args):
    try:
        p = subprocess.run(["git", "-C", repo] + list(args), stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                           timeout=30)
        if p.returncode != 0:
            return None
        return p.stdout.decode("utf-8", "replace").strip()
    except Exception:
        return None


def git_head_fallback(repo: str):
    """不调用 git 的 HEAD 读取（并发/慢盘 git 超时时的降级）：读 .git/HEAD → refs/<ref> 或 packed-refs。"""
    try:
        gitdir = os.path.join(repo, ".git")
        if os.path.isfile(gitdir):  # worktree / submodule: `gitdir: <path>`
            with open(gitdir, "r", encoding="utf-8", errors="replace") as fh:
                line = fh.read().strip()
            if line.startswith("gitdir:"):
                gitdir = os.path.normpath(os.path.join(repo, line[len("gitdir:"):].strip()))
        with open(os.path.join(gitdir, "HEAD"), "r", encoding="utf-8", errors="replace") as fh:
            ref = fh.read().strip()
        if not ref.startswith("ref:"):
            return ref or None  # detached HEAD
        ref = ref[len("ref:"):].strip()
        ref_path = os.path.join(gitdir, *ref.split("/"))
        if os.path.isfile(ref_path):
            with open(ref_path, "r", encoding="utf-8", errors="replace") as fh:
                return fh.read().strip() or None
        packed = os.path.join(gitdir, "packed-refs")
        if os.path.isfile(packed):
            with open(packed, "r", encoding="utf-8", errors="replace") as fh:
                for ln in fh:
                    if ln.startswith("#") or ln.startswith("^"):
                        continue
                    parts = ln.split()
                    if len(parts) >= 2 and parts[1] == ref:
                        return parts[0]
    except Exception:
        return None
    return None


def _split_list(s):
    return [x.strip() for x in (s or "").split(",") if x.strip()]


def _write_text(path: str, text: str):
    d = os.path.dirname(os.path.abspath(path))
    if d and not os.path.isdir(d):
        os.makedirs(d, exist_ok=True)
    with open(path, "w", encoding="utf-8", newline="\n") as fh:
        fh.write(text)


def render_ledger_md(ledger: dict) -> str:
    L = ["# Moonreel 发布审计台账（release_ledger）", "",
         "- schema: `%s`" % ledger.get("schema", RELEASE_LEDGER_SCHEMA),
         "- 生成工具: `tools/release_ipa.py`（audit_ipa v%d）" % audit_ipa.AUDIT_VERSION,
         "- 期望表: `latest` = r9b %d 项 + R10 新增 %d 项 + R11 新增 %d 项 = %d 项；禁止符号 %d 项" % (
             len(audit_ipa.R9B_REQUIRED_SYMBOLS), len(audit_ipa.R10_REQUIRED_SYMBOLS),
             len(audit_ipa.R11_REQUIRED_SYMBOLS), len(audit_ipa.SYMBOL_PROFILES["latest"]),
             len(audit_ipa.DEFAULT_FORBIDDEN_SYMBOLS)),
         "", "| # | 归档时间 (UTC) | label | 来源 | 结论 | PASS/FAIL/WARN | 符号 | IPA 大小 | IPA md5 | 主程序 md5 | git HEAD | 报告 |",
         "|---|---|---|---|---|---|---|---|---|---|---|---|"]
    for i, r in enumerate(ledger.get("records", []), 1):
        L.append("| %d | %s | `%s` | %s | **%s** | %s/%s/%s | %s/%s (profile=%s) | %s B | `%s` | `%s` | `%s`%s | %s |" % (
            i, r.get("archived_at"), r.get("label"), r.get("source") or "-", r.get("verdict"),
            r.get("pass"), r.get("fail"), r.get("warn"),
            r.get("required_present"), r.get("required_total"), r.get("symbol_profile"),
            r.get("ipa_size_bytes"), r.get("ipa_md5"), r.get("executable_md5") or "-",
            (r.get("git_head") or "-")[:12], " (dirty)" if r.get("git_dirty") else "",
            r.get("text") or "-"))
    L.append("")
    return "\n".join(L)


def update_ledger(out_dir: str, record: dict) -> str:
    os.makedirs(out_dir, exist_ok=True)
    ledger_path = os.path.join(out_dir, "release_ledger.json")
    ledger = {"schema": RELEASE_LEDGER_SCHEMA, "tool_version": RELEASE_TOOL_VERSION,
              "audit_version": audit_ipa.AUDIT_VERSION, "records": []}
    if os.path.isfile(ledger_path):
        try:
            with open(ledger_path, "r", encoding="utf-8") as fh:
                old = json.load(fh)
            if isinstance(old, dict) and isinstance(old.get("records"), list):
                ledger["records"] = old["records"]
        except Exception:
            # 台账损坏时保留坏文件备份后重建，避免丢失旧记录
            try:
                shutil.copyfile(ledger_path, ledger_path + ".corrupt.bak")
            except Exception:
                pass
    ledger["records"].append(record)
    _write_text(ledger_path, json.dumps(ledger, ensure_ascii=False, indent=2) + "\n")
    _write_text(os.path.join(out_dir, "release_ledger.md"), render_ledger_md(ledger))
    return ledger_path


def archive_audit(ipa_path: str, label: str, out_dir: str, symbol_profile: str = audit_ipa.DEFAULT_SYMBOL_PROFILE,
                  strict: bool = False, expect_version=None, expect_overrides=None, extra_symbols=None,
                  forbidden_symbols=None, repo: str = None, source: str = None, note: str = None,
                  archive_copy_dir: str = None) -> tuple:
    """审计 IPA + 归档 json/txt + 更新台账。返回 (record, report, text)。verdict=FAIL 不抛异常（由调用方决定退出码）。"""
    os.makedirs(out_dir, exist_ok=True)
    required = None
    if extra_symbols:
        required = list(audit_ipa.SYMBOL_PROFILES[symbol_profile]) + list(extra_symbols)
    report = audit_ipa.audit_ipa(ipa_path, label=label, expect_overrides=expect_overrides,
                                 expect_version=expect_version, required_symbols=required,
                                 forbidden_symbols=forbidden_symbols, strict=strict,
                                 symbol_profile=symbol_profile)
    text = audit_ipa.render_text(report)
    json_name = "audit_%s.json" % label
    txt_name = "audit_%s.txt" % label
    _write_text(os.path.join(out_dir, json_name), json.dumps(report, ensure_ascii=False, indent=2) + "\n")
    _write_text(os.path.join(out_dir, txt_name), text)

    repo = repo or default_repo_root()
    head = _git(repo, "rev-parse", "HEAD") or git_head_fallback(repo)
    dirty = None
    if head:
        st = _git(repo, "status", "--porcelain")
        dirty = bool(st) if st is not None else None

    copied = None
    if archive_copy_dir:
        os.makedirs(archive_copy_dir, exist_ok=True)
        copied = os.path.join(archive_copy_dir, "Moonreel-unsigned.%s.ipa" % label)
        if os.path.abspath(copied) != os.path.abspath(ipa_path):
            shutil.copyfile(ipa_path, copied)

    sy = report.get("symbols") or {}
    b = report.get("bundle") or {}
    bm = report.get("binary") or {}
    s = report["summary"]
    record = {
        "label": label,
        "archived_at": _now_utc(),
        "tool": "tools/release_ipa.py %s" % RELEASE_TOOL_VERSION,
        "audit_version": report.get("audit_version"),
        "source": source or "manual",
        "note": note,
        "ipa_name": report["file"]["name"],
        "ipa_size_bytes": report["file"]["size_bytes"],
        "ipa_md5": report["file"]["md5"],
        "ipa_sha256": report["file"]["sha256"],
        "executable_size_bytes": b.get("executable_size"),
        "executable_md5": b.get("executable_md5"),
        "sdk": bm.get("sdk"),
        "min_os": bm.get("min_os"),
        "symbol_profile": report.get("symbol_profile"),
        "required_total": sy.get("required_total"),
        "required_present": sy.get("required_present"),
        "missing": sy.get("missing") or [],
        "forbidden_hit": sy.get("forbidden_hit") or [],
        "below_r10_baseline": sy.get("below_r10_baseline") or [],
        "below_r11_baseline": sy.get("below_r11_baseline") or [],
        "pass": s["pass"], "fail": s["fail"], "warn": s["warn"], "strict": s["strict"],
        "verdict": s["verdict"],
        "git_head": head,
        "git_dirty": dirty,
        "json": json_name,
        "text": txt_name,
        "archived_copy": copied,
    }
    ledger_path = update_ledger(out_dir, record)
    record["ledger"] = ledger_path
    return record, report, text


def _selftest() -> int:
    """离线自测：合成 IPA → 归档 json/txt + 台账；FAIL 例入台账但不改退出语义；损坏台账可恢复。"""
    tests = []
    with tempfile.TemporaryDirectory(prefix="release_ipa_selftest_") as td:
        all_syms = audit_ipa.SYMBOL_PROFILES["latest"]
        good = os.path.join(td, "good.ipa")
        bad = os.path.join(td, "bad.ipa")
        audit_ipa.make_synthetic_ipa(good, "\0".join(all_syms).encode())
        audit_ipa.make_synthetic_ipa(bad, "\0".join(audit_ipa.R9B_REQUIRED_SYMBOLS).encode())
        out = os.path.join(td, "release")
        rec1, rep1, txt1 = archive_audit(good, "t-good", out, repo=td, source="selftest")
        rec2, rep2, txt2 = archive_audit(bad, "t-bad", out, repo=td, source="selftest")
        tests.append(("good IPA -> PASS", rec1["verdict"] == "PASS" and rec1["required_present"] == len(all_syms) and rec1["fail"] == 0,
                      "verdict=%s symbols=%s/%s" % (rec1["verdict"], rec1["required_present"], rec1["required_total"])))
        tests.append(("bad IPA -> FAIL (missing R10+R11 new)",
                      rec2["verdict"] == "FAIL" and set(rec2["missing"]) == set(audit_ipa.R10_REQUIRED_SYMBOLS) | set(audit_ipa.R11_REQUIRED_SYMBOLS),
                      "missing=%d verdict=%s" % (len(rec2["missing"]), rec2["verdict"])))
        tests.append(("audit json/txt written", all(os.path.isfile(os.path.join(out, f)) for f in
                                                     ("audit_t-good.json", "audit_t-good.txt", "audit_t-bad.json", "audit_t-bad.txt")), out))
        with open(os.path.join(out, "release_ledger.json"), encoding="utf-8") as fh:
            led = json.load(fh)
        tests.append(("ledger json has 2 records", led.get("schema") == RELEASE_LEDGER_SCHEMA and len(led.get("records", [])) == 2,
                      "records=%d" % len(led.get("records", []))))
        md = open(os.path.join(out, "release_ledger.md"), encoding="utf-8").read()
        tests.append(("ledger md lists labels/verdicts", "`t-good`" in md and "`t-bad`" in md and "**PASS**" in md and "**FAIL**" in md,
                      "lines=%d" % md.count("\n")))
        rec3, _, _ = archive_audit(good, "t-good-2", out, repo=td, source="selftest")
        led2 = json.load(open(os.path.join(out, "release_ledger.json"), encoding="utf-8"))
        tests.append(("ledger appends (3 records)", len(led2["records"]) == 3 and led2["records"][-1]["label"] == "t-good-2", "records=%d" % len(led2["records"])))
        # 损坏台账备份重建
        with open(os.path.join(out, "release_ledger.json"), "w", encoding="utf-8") as fh:
            fh.write("{broken")
        archive_audit(good, "t-after-corrupt", out, repo=td, source="selftest")
        tests.append(("corrupt ledger backed up & rebuilt", os.path.isfile(os.path.join(out, "release_ledger.json.corrupt.bak"))
                      and os.path.isfile(os.path.join(out, "release_ledger.md")), "ok"))
        # git_head_fallback：不调用 git 读 HEAD（loose ref → packed-refs），并发/慢盘 git 超时也不丢 HEAD 记录
        fake = os.path.join(td, "fakegit")
        os.makedirs(os.path.join(fake, ".git", "refs", "heads"))
        with open(os.path.join(fake, ".git", "HEAD"), "w") as fh:
            fh.write("ref: refs/heads/main\n")
        with open(os.path.join(fake, ".git", "refs", "heads", "main"), "w") as fh:
            fh.write("0123456789abcdef0123456789abcdef01234567\n")
        fb1 = git_head_fallback(fake)
        os.remove(os.path.join(fake, ".git", "refs", "heads", "main"))
        with open(os.path.join(fake, ".git", "packed-refs"), "w") as fh:
            fh.write("# pack-refs with: peeled fully-peeled sorted\n0123456789abcdef0123456789abcdef01234567 refs/heads/main\n")
        fb2 = git_head_fallback(fake)
        tests.append(("git_head_fallback (loose ref + packed-refs)",
                      fb1 == "0123456789abcdef0123456789abcdef01234567" and fb2 == fb1, "%s/%s" % ((fb1 or "-")[:12], (fb2 or "-")[:12])))
    fails = 0
    print("release_ipa selftest (tool v%s, audit v%d)" % (RELEASE_TOOL_VERSION, audit_ipa.AUDIT_VERSION))
    for name, ok, detail in tests:
        print("  [%s] %-40s %s" % ("PASS" if ok else "FAIL", name, detail))
        fails += 0 if ok else 1
    print("SELFTEST %s (%d/%d)" % ("PASS" if fails == 0 else "FAIL", len(tests) - fails, len(tests)))
    return 0 if fails == 0 else 1


def main(argv=None):
    ap = argparse.ArgumentParser(description="Moonreel release IPA audit + archive (audit_ipa + ledger)")
    ap.add_argument("--ipa", default=None, help="IPA file path")
    ap.add_argument("--label", default="release", help="release label, e.g. r11-cm / gha-abc1234")
    ap.add_argument("--out-dir", default=None, help="archive dir for audit_<label>.json/.txt + release_ledger (default: <repo>/ios/build/release)")
    ap.add_argument("--symbol-profile", default=audit_ipa.DEFAULT_SYMBOL_PROFILE, choices=sorted(audit_ipa.SYMBOL_PROFILES.keys()))
    ap.add_argument("--extra-symbols", default=None, help="comma-separated extra required symbols")
    ap.add_argument("--forbidden-symbols", default=None, help="comma-separated forbidden symbols (replaces default list)")
    ap.add_argument("--expect-version", default=None)
    ap.add_argument("--expect", action="append", default=[], metavar="KEY=VALUE")
    ap.add_argument("--strict", action="store_true")
    ap.add_argument("--source", default="manual", help="ipa origin tag: gha | cm | manual | ...")
    ap.add_argument("--note", default=None)
    ap.add_argument("--repo", default=None, help="repo root for git HEAD/dirty (default: script parent)")
    ap.add_argument("--archive-copy-dir", default=None, help="optional: copy IPA to <dir>/Moonreel-unsigned.<label>.ipa")
    ap.add_argument("--quiet", action="store_true", help="do not echo text report to stdout")
    ap.add_argument("--selftest", action="store_true")
    args = ap.parse_args(argv)
    if args.selftest:
        return _selftest()
    if not args.ipa:
        ap.error("--ipa is required (or use --selftest)")

    expect_overrides = {}
    for it in args.expect or []:
        if "=" not in it:
            ap.error("--expect needs KEY=VALUE: %r" % it)
        k, v = it.split("=", 1)
        try:
            val = json.loads(v)
        except Exception:
            val = v
        expect_overrides[k.strip()] = val
    out_dir = args.out_dir or os.path.join(args.repo or default_repo_root(), "ios", "build", "release")
    try:
        record, report, text = archive_audit(
            args.ipa, args.label, out_dir, symbol_profile=args.symbol_profile, strict=args.strict,
            expect_version=args.expect_version, expect_overrides=expect_overrides or None,
            extra_symbols=_split_list(args.extra_symbols), forbidden_symbols=_split_list(args.forbidden_symbols) if args.forbidden_symbols is not None else None,
            repo=args.repo, source=args.source, note=args.note, archive_copy_dir=args.archive_copy_dir)
    except RuntimeError as e:
        sys.stderr.write("release_ipa: ERROR: %s\n" % e)
        return 2
    if not args.quiet:
        try:
            sys.stdout.write(text)
            sys.stdout.flush()
        except UnicodeEncodeError:
            sys.stdout.buffer.write(text.encode("utf-8", "replace"))
    print("release_ipa: label=%s verdict=%s symbols=%s/%s -> %s" % (
        record["label"], record["verdict"], record["required_present"], record["required_total"], out_dir))
    print("release_ipa: ledger=%s" % record["ledger"])
    return 0 if record["verdict"] == "PASS" else 1


if __name__ == "__main__":
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
        sys.stderr.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass
    sys.exit(main())
