#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Moonreel 发布 CI 观察器：GitHub Actions 排队/取消时自动回退 Codemagic，下载 IPA → 审计 → 归档（纯标准库）。

背景（R10 实况）：GitHub Actions 的 `macos-15` runner 经常容量不足——run 长时间 queued 后被取消
（job conclusion 全是 cancelled），或排队超时。本脚本把 lead 的 gha_watch.sh 与 Codemagic 手动流程合为一条状态机：

    GHA 轮询 ──success──▶ 下载 artifact(zip→ipa) ─┐
       │                                           ├─▶ tools/release_ipa.archive_audit（最新符号期望表：R12 起 latest = r11）
       ├─ 排队超时(--gha-queue-timeout) / job 全 cancelled ─▶ 回退 Codemagic ─▶ 下载 ipa ─┘
       └─ 真实失败（failure/timed_out，非排队） ─▶ 退出码 2（不触发 Codemagic，避免掩盖真错误）

密钥：只从本地 secrets 文件（默认 <repo>/../VGEmuTmp/lead/secrets_local.txt，即 G:/VGEmuTmp/lead/secrets_local.txt；
可用 --secrets-file 或环境变量 VGEMU_SECRETS_FILE 覆盖）在运行时读取：
  * GitHub PAT：`github_pat_...` 或 `ghp_...`（Authorization: Bearer；GHA 请求直连，不走代理）
  * Codemagic：`API_KEY=...`（x-auth-token）、`appId=...`（可用 --cm-app-id 覆盖）
  密钥值绝不写入仓库、日志或报告（日志只写 URL/状态；--selftest 会断言日志不含密钥）。

用法：
  # 一条命令：自动选 GHA → 排队超时/取消回退 Codemagic → 下载 → 审计 → 归档台账
  py -3 tools/ci_release_watch.py --label r12-cm --sha ede666c --out-dir G:/VGEmuTmp/r12/R12-04/release
  py -3 tools/ci_release_watch.py --label r12-cm --codemagic-only --out-dir <dir>
  py -3 tools/ci_release_watch.py --pipeline-test-ipa G:/VGEmuTmp/lead/Moonreel-unsigned.r11-cm.ipa --label r11-replay --out-dir <dir>
  py -3 tools/ci_release_watch.py --selftest        # 离线状态机自测（假 HTTP + 合成 IPA，无网络、无真实密钥）

退出码：0 = IPA 已下载且审计 PASS；1 = 审计 FAIL；2 = GHA 真实构建失败 / 参数或密钥错误；3 = Codemagic 失败/超时；
        4 = 轮询总超时（未拿到 IPA）。
"""
from __future__ import annotations

import argparse
import io
import json
import os
import re
import sys
import tempfile
import time
import urllib.error
import urllib.parse
import urllib.request
import zipfile
from datetime import datetime, timezone

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import audit_ipa    # noqa: E402
import release_ipa  # noqa: E402

TOOL_VERSION = "1.0.0"
GHA_API_DEFAULT = "https://api.github.com"
CM_API_DEFAULT = "https://api.codemagic.io"
DEFAULT_GH_REPO = "wojiaodbqni5213/Moonreel"
DEFAULT_WORKFLOW = "ios-ipa.yml"
DEFAULT_ARTIFACT = "Moonreel-unsigned-ipa"
DEFAULT_CM_WORKFLOW = "ios-unsigned"

EXIT_PASS = 0
EXIT_AUDIT_FAIL = 1
EXIT_GHA_REAL_FAIL = 2
EXIT_CM_FAIL = 3
EXIT_TIMEOUT = 4

GHA_TERMINAL_FAIL_CONCLUSIONS = {"failure", "timed_out"}
GHA_CAPACITY_CONCLUSIONS = {"cancelled", "skipped", "neutral", None}
GHA_QUEUE_STATUSES = {"queued", "waiting", "pending", "requested"}
CM_TERMINAL_STATUSES = {"finished", "failed", "canceled", "cancelled", "error", "timeout"}


class WatchError(Exception):
    def __init__(self, message, code=EXIT_TIMEOUT):
        super().__init__(message)
        self.code = code


class GhaFailed(WatchError):
    def __init__(self, message, details=None):
        super().__init__(message, EXIT_GHA_REAL_FAIL)
        self.details = details or {}


class CmFailed(WatchError):
    def __init__(self, message, build_id=None, log_path=None):
        super().__init__(message, EXIT_CM_FAIL)
        self.build_id = build_id
        self.log_path = log_path


# ---------------------------------------------------------------------------
# 密钥（只读本地文件；绝不打印/落盘）
# ---------------------------------------------------------------------------
class Secrets:
    pat = None
    api_key = None
    app_id = None

    def __init__(self, pat=None, api_key=None, app_id=None):
        self.pat = pat or None
        self.api_key = api_key or None
        self.app_id = app_id or None

    def masked(self) -> str:
        def m(v):
            return "-" if not v else "set(len=%d)" % len(v)
        return "Secrets(pat=%s, api_key=%s, app_id=%s)" % (m(self.pat), m(self.api_key), m(self.app_id))

    def __repr__(self):
        return self.masked()


_PAT_RE = re.compile(r"(github_pat_[A-Za-z0-9_]+|ghp_[A-Za-z0-9]+)")
_API_KEY_RE = re.compile(r"^\s*API_KEY\s*=\s*(\S+)\s*$", re.M)
# 本机 secrets 行形如 `appId=<24 位 hex> workflow=ios-unsigned branch=main`（后面可跟其它提示），
# 因此只取 `=` 后的第一个 token，不要求行尾（R11-06 实测修正：原先 `\S+\s*$` 读不到 appId）。
_APP_ID_RE = re.compile(r"^\s*appId\s*=\s*([A-Za-z0-9_-]+)", re.M)


def parse_secrets_text(text: str) -> Secrets:
    m_pat = _PAT_RE.search(text or "")
    m_key = _API_KEY_RE.search(text or "")
    m_app = _APP_ID_RE.search(text or "")
    return Secrets(pat=m_pat.group(1) if m_pat else None,
                   api_key=m_key.group(1) if m_key else None,
                   app_id=m_app.group(1) if m_app else None)


def default_secrets_path(repo_root: str) -> str:
    return os.path.normpath(os.path.join(repo_root, "..", "VGEmuTmp", "lead", "secrets_local.txt"))


def load_secrets(path: str) -> Secrets:
    try:
        with open(path, "r", encoding="utf-8", errors="replace") as fh:
            text = fh.read()
    except OSError as e:
        raise WatchError("cannot read secrets file: %s" % e, 2)
    return parse_secrets_text(text)


# ---------------------------------------------------------------------------
# HTTP
# ---------------------------------------------------------------------------
class HttpClient:
    """urllib 传输。GitHub 请求显式禁用代理（与 lead 的 gha_watch.sh `env -u https_proxy` 一致）；
    Codemagic 走环境代理（与 cm_poll_r8.py 一致）。"""

    def __init__(self, log=None):
        self.log = log or (lambda *a: None)

    def request(self, method: str, url: str, headers=None, body=None, binary=False, use_proxy=False,
                retries=3, timeout=45):
        hdrs = {"User-Agent": "vgemu-ci-release-watch/%s" % TOOL_VERSION, "Connection": "close"}
        if headers:
            hdrs.update(headers)
        data = body
        if isinstance(body, (dict, list)):
            data = json.dumps(body).encode("utf-8")
            hdrs.setdefault("Content-Type", "application/json")
        elif isinstance(body, str):
            data = body.encode("utf-8")
        opener = urllib.request.build_opener(urllib.request.ProxyHandler({} if not use_proxy else None))
        last = None
        for attempt in range(max(1, retries)):
            try:
                req = urllib.request.Request(url, data=data, headers=hdrs, method=method)
                with opener.open(req, timeout=timeout) as r:
                    raw = r.read()
                    return r.status, (raw if binary else raw.decode("utf-8", "replace"))
            except urllib.error.HTTPError as e:
                raw = b""
                try:
                    raw = e.read()
                except Exception:
                    pass
                last = (e.code, raw if binary else raw.decode("utf-8", "replace"))
                if e.code in (401, 403, 404, 422):
                    return last
            except Exception as e:  # URLError / timeout / reset
                last = (0, "network error: %s: %s" % (type(e).__name__, e))
            if attempt + 1 < retries:
                time.sleep(1.5)
        return last


# ---------------------------------------------------------------------------
# 纯函数
# ---------------------------------------------------------------------------
def classify_gha_completion(run: dict, jobs: list) -> str:
    """返回 'success' | 'real_failure' | 'capacity'。"""
    if run.get("conclusion") == "success":
        return "success"
    conclusions = [j.get("conclusion") for j in (jobs or [])]
    if run.get("conclusion") in ("cancelled", "stale", None) and not any(c in GHA_TERMINAL_FAIL_CONCLUSIONS for c in conclusions):
        return "capacity"
    if any(c in GHA_TERMINAL_FAIL_CONCLUSIONS for c in conclusions):
        return "real_failure"
    if run.get("conclusion") in GHA_TERMINAL_FAIL_CONCLUSIONS:
        return "real_failure"
    # startup_failure / 无 job：基础设施问题 → 视为容量/可回退
    return "capacity"


def pick_gha_artifact(artifacts: list, preferred_name: str = DEFAULT_ARTIFACT):
    live = [a for a in (artifacts or []) if not a.get("expired")]
    if not live:
        return None
    for a in live:
        if a.get("name") == preferred_name:
            return a
    return live[0]


def pick_codemagic_artifact(artefacts: list):
    for a in artefacts or []:
        if (a.get("type") or "").lower() == "ipa" or (a.get("name") or "").lower().endswith(".ipa"):
            return a
    return None


def extract_ipa_from_artifact(data: bytes, dest_path: str) -> str:
    """GHA artifact 是一个 zip，里面通常就是 Moonreel-unsigned.ipa（嵌套 zip）。返回落盘的 IPA 路径。"""
    try:
        zf = zipfile.ZipFile(io.BytesIO(data))
    except zipfile.BadZipFile as e:
        raise WatchError("GHA artifact is not a zip: %s" % e, 4)
    ipas = [n for n in zf.namelist() if n.lower().endswith(".ipa")]
    if not ipas:
        if any(n.startswith("Payload/") for n in zf.namelist()):
            payload = data  # artifact 本身就是 IPA
        else:
            raise WatchError("GHA artifact zip contains no .ipa (%s)" % zf.namelist()[:10], 4)
    else:
        payload = zf.read(sorted(ipas, key=len)[0])
    if len(payload) < 1024 or not payload.startswith(b"PK"):
        raise WatchError("extracted IPA payload invalid (%d bytes)" % len(payload), 4)
    d = os.path.dirname(os.path.abspath(dest_path))
    os.makedirs(d, exist_ok=True)
    with open(dest_path, "wb") as fh:
        fh.write(payload)
    return dest_path


# ---------------------------------------------------------------------------
# 观察器
# ---------------------------------------------------------------------------
class ReleaseWatcher:
    def __init__(self, args, http=None, secrets=None, clock=None, log_fh=None):
        self.args = args
        self.repo_root = args.repo_root or release_ipa.default_repo_root()
        self.http = http or HttpClient()
        self.secrets = secrets or Secrets()
        self.log_fh = log_fh
        self._clock = clock or (lambda: time.time())
        self._sleep = time.sleep
        self.lines = []
        self.gha_dispatches = 0
        self.gha_redispatches = 0
        self.cm_builds = []
        self.cm_statuses = []
        self.gha_statuses = []

    # -- logging -----------------------------------------------------------
    def log(self, msg: str):
        line = "%s %s" % (datetime.now(timezone.utc).strftime("%H:%M:%S"), msg)
        self.lines.append(line)
        if self.log_fh is not None:
            self.log_fh.write(line + "\n")
            self.log_fh.flush()
        try:
            print(line, flush=True)
        except Exception:
            pass

    # -- paths -------------------------------------------------------------
    def _ipa_dir(self):
        d = os.path.join(self.args.out_dir, "ipa")
        os.makedirs(d, exist_ok=True)
        return d

    # -- GHA ---------------------------------------------------------------
    def _gha_headers(self):
        return {"Authorization": "Bearer %s" % self.secrets.pat, "Accept": "application/vnd.github+json",
                "X-GitHub-Api-Version": "2022-11-28"}

    def _gha_get(self, path, binary=False, retries=3):
        url = self.args.gha_api.rstrip("/") + "/repos/" + self.args.gh_repo + path
        st, data = self.http.request("GET", url, headers=self._gha_headers(), binary=binary, use_proxy=False, retries=retries)
        return st, data

    def _gha_post(self, path, body):
        url = self.args.gha_api.rstrip("/") + "/repos/" + self.args.gh_repo + path
        return self.http.request("POST", url, headers=self._gha_headers(), body=body, use_proxy=False, retries=2)

    def _gha_dispatch(self, why: str):
        st, data = self._gha_post("/actions/workflows/%s/dispatches" % self.args.workflow, {"ref": self.args.branch})
        self.gha_dispatches += 1
        self.log("GHA dispatch workflow=%s ref=%s (%s) -> http=%s" % (self.args.workflow, self.args.branch, why, st))
        return st in (200, 201, 202, 204, 0)

    def _gha_latest_run(self):
        q = "/actions/workflows/%s/runs?per_page=20" % urllib.parse.quote(self.args.workflow)
        if self.args.sha:
            q += "&head_sha=" + urllib.parse.quote(self.args.sha)
        st, data = self._gha_get(q)
        if st != 200 or not isinstance(data, str):
            self.log("GHA list runs failed: http=%s %s" % (st, str(data)[:120]))
            return None
        try:
            runs = json.loads(data).get("workflow_runs", [])
        except Exception:
            return None
        if self.args.sha:
            runs = [r for r in runs if (r.get("head_sha") or "").startswith(self.args.sha)]
        return runs[0] if runs else None

    def _gha_jobs(self, run_id):
        st, data = self._gha_get("/actions/runs/%s/jobs" % run_id)
        if st != 200 or not isinstance(data, str):
            return []
        try:
            return json.loads(data).get("jobs", [])
        except Exception:
            return []

    def _gha_download(self, run_id):
        st, data = self._gha_get("/actions/runs/%s/artifacts" % run_id)
        if st != 200 or not isinstance(data, str):
            raise WatchError("GHA artifacts list failed: http=%s %s" % (st, str(data)[:120]), 4)
        art = pick_gha_artifact(json.loads(data).get("artifacts", []), self.args.gha_artifact)
        if not art:
            raise WatchError("GHA run %s has no non-expired artifact" % run_id, 4)
        self.log("GHA artifact name=%s size=%s archive=%s" % (art.get("name"), art.get("size_in_bytes"), art.get("archive_download_url")))
        st2, blob = self._gha_get("/actions/runs/%s/artifacts/%s/zip" % (run_id, art.get("id")), binary=True, retries=4)
        if st2 != 200 or not isinstance(blob, (bytes, bytearray)):
            # 兼容旧字段 archive_download_url（可能带签名查询串）
            raise WatchError("GHA artifact download failed: http=%s" % st2, 4)
        tag = self.args.label
        raw_path = os.path.join(self._ipa_dir(), "%s-gha-artifact.zip" % tag)
        with open(raw_path, "wb") as fh:
            fh.write(blob)
        dest = os.path.join(self._ipa_dir(), "%s-gha.ipa" % tag)
        extract_ipa_from_artifact(bytes(blob), dest)
        self.log("GHA IPA saved %s (%d bytes)" % (dest, os.path.getsize(dest)))
        return dest

    def gha_flow(self):
        """返回 ('ipa', path) 或 ('fallback', reason)；真实失败抛 GhaFailed。"""
        a = self.args
        deadline = self._clock() + a.gha_max_wait
        queued_since = None
        dispatched = False
        last_sig = None
        while True:
            now = self._clock()
            if now > deadline:
                return ("fallback", "GHA overall wait timeout %ds" % a.gha_max_wait)
            run = self._gha_latest_run()
            if run is None:
                if a.dispatch_gha and not dispatched:
                    self._gha_dispatch("no run found for sha=%s" % (a.sha or "latest"))
                    dispatched = True
                else:
                    self.log("GHA no run yet (sha=%s)" % (a.sha or "latest"))
                self._sleep(a.poll_interval)
                continue
            run_id = run.get("id")
            status = run.get("status")
            conclusion = run.get("conclusion")
            sha7 = (run.get("head_sha") or "")[:7]
            sig = (run_id, status, conclusion)
            if sig != last_sig:
                self.gha_statuses.append("%s:%s:%s" % (run_id, status, conclusion or "-"))
                self.log("GHA run=%s sha=%s status=%s conclusion=%s" % (run_id, sha7, status, conclusion or "-"))
                last_sig = sig
            if status == "completed":
                jobs = self._gha_jobs(run_id)
                concl = [j.get("conclusion") or "none" for j in jobs]
                cls = classify_gha_completion(run, jobs)
                self.log("GHA run=%s jobs conclusions=%s -> %s" % (run_id, ",".join(concl) or "-", cls))
                if cls == "success":
                    return ("ipa", self._gha_download(run_id))
                if cls == "real_failure":
                    raise GhaFailed("GHA build failed (run=%s conclusion=%s jobs=%s)" % (run_id, conclusion, concl),
                                    details={"run_id": run_id, "jobs": concl, "html_url": run.get("html_url")})
                # capacity：先 redispatch（最多 --gha-max-redispatch 次），仍失败则回退 Codemagic
                if self.gha_redispatches < a.gha_max_redispatch:
                    self.gha_redispatches += 1
                    self._gha_dispatch("capacity/cancelled run=%s (redispatch %d/%d)" % (run_id, self.gha_redispatches, a.gha_max_redispatch))
                    queued_since = None
                    last_sig = None
                    self._sleep(a.poll_interval)
                    continue
                return ("fallback", "GHA run=%s %s (jobs=%s) after %d redispatch" % (run_id, conclusion, concl, self.gha_redispatches))
            if status in GHA_QUEUE_STATUSES:
                if queued_since is None:
                    queued_since = now
                waited = now - queued_since
                if waited >= a.gha_queue_timeout:
                    return ("fallback", "GHA run=%s queued %ds >= --gha-queue-timeout %ds (runner capacity)" % (
                        run_id, int(waited), a.gha_queue_timeout))
            else:
                queued_since = None
            self._sleep(a.poll_interval)

    # -- Codemagic ---------------------------------------------------------
    def _cm_headers(self):
        return {"x-auth-token": self.secrets.api_key, "Content-Type": "application/json", "Accept": "application/json"}

    def _cm_download_logs(self, build, build_id):
        if not build_id:
            return None
        lines = []
        for act in build.get("buildActions") or []:
            if act.get("status") == "failed":
                lines.append("== action: %s ==" % act.get("name"))
                subs = [act] + list(act.get("subactions") or [])
                for sa in subs:
                    u = sa.get("logUrl") or act.get("logUrl")
                    if not u:
                        continue
                    st, data = self.http.request("GET", u, headers={"x-auth-token": self.secrets.api_key}, binary=True, use_proxy=True, retries=5)
                    if isinstance(data, (bytes, bytearray)):
                        lines.append("---- %s (http=%s, %d bytes) ----" % (u, st, len(data)))
                        lines.append(bytes(data).decode("utf-8", "replace"))
        if not lines:
            return None
        path = os.path.join(self.args.out_dir, "cm_fail_%s.log" % build_id)
        release_ipa._write_text(path, "\n".join(lines) + "\n")
        return path

    def codemagic_flow(self):
        a = self.args
        if not self.secrets.api_key:
            raise WatchError("Codemagic API_KEY missing in secrets file", 2)
        app_id = a.cm_app_id or self.secrets.app_id
        if not app_id:
            raise WatchError("Codemagic appId missing (secrets appId=... or --cm-app-id)", 2)
        url = a.cm_api.rstrip("/") + "/builds"
        body = {"appId": app_id, "workflowId": a.cm_workflow, "branch": a.branch}
        st, txt = self.http.request("POST", url, headers=self._cm_headers(), body=body, use_proxy=True, retries=3)
        self.log("Codemagic trigger workflow=%s branch=%s -> http=%s" % (a.cm_workflow, a.branch, st))
        if st not in (200, 201):
            raise CmFailed("Codemagic trigger failed: http=%s %s" % (st, str(txt)[:160]))
        try:
            build_id = json.loads(txt)["buildId"]
        except Exception:
            raise CmFailed("Codemagic trigger response has no buildId: %s" % str(txt)[:160])
        self.cm_builds.append(build_id)
        self.log("Codemagic buildId=%s" % build_id)
        deadline = self._clock() + a.cm_timeout
        last_sig = None
        while True:
            if self._clock() > deadline:
                raise CmFailed("Codemagic build %s timeout after %ds" % (build_id, a.cm_timeout), build_id=build_id)
            st, txt = self.http.request("GET", a.cm_api.rstrip("/") + "/builds/" + build_id, headers=self._cm_headers(), use_proxy=True, retries=4)
            if st != 200 or not isinstance(txt, str):
                self.log("Codemagic status fetch failed: http=%s" % st)
                self._sleep(a.cm_poll_interval)
                continue
            try:
                build = json.loads(txt).get("build", json.loads(txt))
            except Exception:
                self._sleep(a.cm_poll_interval)
                continue
            status = build.get("status")
            acts = [(x.get("name"), x.get("status")) for x in build.get("buildActions") or []]
            sig = (status, tuple(acts))
            if sig != last_sig:
                self.cm_statuses.append(status)
                self.log("Codemagic build=%s status=%s actions=%s" % (build_id, status, ", ".join("%s:%s" % t for t in acts) or "-"))
                last_sig = sig
            if status in CM_TERMINAL_STATUSES:
                break
            self._sleep(a.cm_poll_interval)
        if status != "finished":
            log_path = None
            try:
                log_path = self._cm_download_logs(build, build_id)
            except Exception as e:
                self.log("Codemagic failed-log download error: %s" % e)
            raise CmFailed("Codemagic build %s %s" % (build_id, status), build_id=build_id, log_path=log_path)
        art = pick_codemagic_artifact(build.get("artefacts") or build.get("artifacts") or [])
        if not art:
            raise CmFailed("Codemagic build %s finished but has no ipa artefact" % build_id, build_id=build_id)
        self.log("Codemagic artefact name=%s size=%s url=%s" % (art.get("name"), art.get("size"), art.get("url")))
        st, blob = self.http.request("GET", art.get("url"), headers={"x-auth-token": self.secrets.api_key}, binary=True, use_proxy=True, retries=4, timeout=120)
        if st != 200 or not isinstance(blob, (bytes, bytearray)) or len(blob) < 1024:
            raise CmFailed("Codemagic artefact download failed: http=%s size=%s" % (st, len(blob) if isinstance(blob, (bytes, bytearray)) else 0), build_id=build_id)
        if art.get("size") and int(art["size"]) != len(blob):
            self.log("WARN Codemagic artefact size mismatch: header=%s downloaded=%d" % (art.get("size"), len(blob)))
        dest = os.path.join(self._ipa_dir(), "%s-cm.ipa" % a.label)
        with open(dest, "wb") as fh:
            fh.write(bytes(blob))
        self.log("Codemagic IPA saved %s (%d bytes)" % (dest, os.path.getsize(dest)))
        return dest

    # -- post-processing ---------------------------------------------------
    def post_audit(self, ipa_path: str, source: str):
        a = self.args
        self.log("AUDIT ipa=%s (%d bytes) label=%s source=%s profile=%s" % (
            ipa_path, os.path.getsize(ipa_path), a.label, source, a.symbol_profile))
        record, report, text = release_ipa.archive_audit(
            ipa_path, a.label, a.out_dir, symbol_profile=a.symbol_profile, strict=a.strict,
            repo=a.repo_root, source=source, archive_copy_dir=a.archive_copy_dir, note=a.note)
        s = record
        self.log("AUDIT verdict=%s pass=%d fail=%d warn=%d symbols=%d/%d missing=%s forbidden_hit=%s md5=%s" % (
            s["verdict"], s["pass"], s["fail"], s["warn"], s["required_present"], s["required_total"],
            s["missing"], s["forbidden_hit"], s["ipa_md5"]))
        self.log("AUDIT reports: %s , %s ; ledger: %s" % (
            os.path.join(a.out_dir, s["json"]), os.path.join(a.out_dir, s["text"]), s["ledger"]))
        return s["verdict"] == "PASS"

    def run(self) -> int:
        a = self.args
        os.makedirs(a.out_dir, exist_ok=True)
        self.log("release-watch v%s start label=%s repo=%s workflow=%s sha=%s out=%s" % (
            TOOL_VERSION, a.label, a.gh_repo, a.workflow, a.sha or "latest", a.out_dir))
        self.log("secrets: %s" % self.secrets.masked())
        if a.pipeline_test_ipa:
            self.log("pipeline-test: skip network, audit given IPA")
            return EXIT_PASS if self.post_audit(a.pipeline_test_ipa, "pipeline-test") else EXIT_AUDIT_FAIL
        try:
            ipa, source = None, None
            fallback_reason = None
            if not a.codemagic_only and not a.no_gha:
                if not self.secrets.pat:
                    self.log("GHA skipped: no PAT in secrets file")
                    fallback_reason = "no GHA PAT"
                else:
                    try:
                        kind, val = self.gha_flow()
                        if kind == "ipa":
                            ipa, source = val, "gha"
                        else:
                            fallback_reason = val
                    except GhaFailed as e:
                        self.log("GHA REAL FAILURE: %s %s" % (e, e.details))
                        return EXIT_GHA_REAL_FAIL
            if ipa is None:
                if a.no_codemagic or a.no_gha:
                    self.log("No IPA: GHA unavailable (%s) and Codemagic fallback disabled" % fallback_reason)
                    return EXIT_TIMEOUT
                self.log("FALLBACK -> Codemagic: %s" % (fallback_reason or "requested (--codemagic-only)"))
                try:
                    ipa = self.codemagic_flow()
                    source = "cm"
                except CmFailed as e:
                    self.log("CODEMAGIC FAILED: %s (build=%s log=%s)" % (e, e.build_id, e.log_path))
                    return EXIT_CM_FAIL
            ok = self.post_audit(ipa, source)
            return EXIT_PASS if ok else EXIT_AUDIT_FAIL
        except WatchError as e:
            self.log("WATCH ERROR (%d): %s" % (e.code, e))
            return e.code
        finally:
            self.log("release-watch done")


# ---------------------------------------------------------------------------
# 离线自测（假 HTTP + 合成 IPA）
# ---------------------------------------------------------------------------
class _FakeClock:
    def __init__(self, step=10.0):
        self.t = 1000000.0
        self.step = step

    def now(self):
        return self.t

    def sleep(self, s):
        self.t += max(self.step, 0.0)


class _FakeHttp:
    """按路由脚本回放响应；记录全部请求（用于断言）。"""

    def __init__(self, handler):
        self.handler = handler
        self.calls = []

    def request(self, method, url, headers=None, body=None, binary=False, use_proxy=False, retries=3, timeout=45):
        self.calls.append((method, url, dict(headers or {}), body, use_proxy))
        return self.handler(method, url, body, use_proxy)


def _synthetic_ipa_bytes(symbols):
    with tempfile.TemporaryDirectory(prefix="ci_watch_ipa_") as td:
        p = os.path.join(td, "s.ipa")
        audit_ipa.make_synthetic_ipa(p, "\0".join(symbols).encode())
        with open(p, "rb") as fh:
            return fh.read()


def _zip_single(name, data: bytes) -> bytes:
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED) as z:
        z.writestr(name, data)
    return buf.getvalue()


def _selftest() -> int:
    import shutil
    good_ipa = _synthetic_ipa_bytes(audit_ipa.SYMBOL_PROFILES["latest"])
    bad_ipa = _synthetic_ipa_bytes(audit_ipa.R9B_REQUIRED_SYMBOLS)
    gh_artifact = _zip_single("Moonreel-unsigned.ipa", good_ipa)
    tests = []

    def base_args(tmp, **kw):
        ns = argparse.Namespace(
            out_dir=os.path.join(tmp, "out"), label=kw.get("label", "selftest"), symbol_profile="latest", strict=False,
            repo_root=kw.get("repo_root", tmp), archive_copy_dir=None, note="selftest",
            gh_repo="own/repo", workflow="ios-ipa.yml", branch="main", sha=None, gha_api="https://gha.test",
            gha_queue_timeout=kw.get("gha_queue_timeout", 60), gha_max_wait=100000, gha_max_redispatch=kw.get("gha_max_redispatch", 1),
            poll_interval=0, gha_artifact="Moonreel-unsigned-ipa", dispatch_gha=kw.get("dispatch_gha", False),
            cm_api="https://cm.test", cm_workflow="ios-unsigned", cm_app_id=None, cm_poll_interval=0, cm_timeout=100000,
            codemagic_only=kw.get("codemagic_only", False), no_gha=False, no_codemagic=kw.get("no_codemagic", False),
            pipeline_test_ipa=kw.get("pipeline_test_ipa"))
        return ns

    def run_case(name, handler, secrets, tmp, **kw):
        clock = _FakeClock()
        ns = base_args(tmp, **kw)
        http = _FakeHttp(handler)
        w = ReleaseWatcher(ns, http=http, secrets=secrets, clock=clock.now)
        w._sleep = clock.sleep
        rc = w.run()
        logtxt = "\n".join(w.lines)
        return rc, w, http, logtxt

    # 场景 1：GHA 直接成功
    state = {"polls": 0}

    def h_gha_ok(method, url, body, proxy):
        if "/runs?" in url:
            state["polls"] += 1
            st = "in_progress" if state["polls"] == 1 else "completed"
            return 200, json.dumps({"workflow_runs": [{"id": 111, "status": st, "conclusion": None if st != "completed" else "success", "head_sha": "abcdef1234567", "html_url": "https://gha.test/runs/111"}]})
        if url.endswith("/actions/runs/111/jobs"):
            return 200, json.dumps({"jobs": [{"name": "build", "conclusion": "success"}]})
        if url.endswith("/actions/runs/111/artifacts"):
            return 200, json.dumps({"artifacts": [{"id": 9, "name": "Moonreel-unsigned-ipa", "size_in_bytes": len(gh_artifact), "expired": False}]})
        if url.endswith("/actions/runs/111/artifacts/9/zip"):
            return 200, gh_artifact
        return 404, "{}"

    with tempfile.TemporaryDirectory() as tmp:
        sec = Secrets(pat="ghp_SELFTESTPAT0000000000", api_key="cmkey_SELFTEST", app_id="app1")
        rc, w, http, logtxt = run_case("gha_ok", h_gha_ok, sec, tmp)
        tests.append(("S1 GHA success -> download -> audit PASS", rc == 0 and w.gha_dispatches == 0 and w.cm_builds == [] and "AUDIT verdict=PASS" in logtxt and "fail=0" in logtxt,
                      "rc=%d dispatches=%d cm_builds=%d" % (rc, w.gha_dispatches, len(w.cm_builds))))
        tests.append(("S1 artifact extracted to ipa/<label>-gha.ipa", os.path.isfile(os.path.join(tmp, "out", "ipa", "selftest-gha.ipa"))
                      and os.path.isfile(os.path.join(tmp, "out", "release_ledger.json")), "files ok"))
        tests.append(("S1 secrets never logged", "ghp_SELFTESTPAT0000000000" not in logtxt and "cmkey_SELFTEST" not in logtxt
                      and "set(len=" in logtxt, "redacted"))
        tests.append(("S1 GHA requests bypass proxy / CM not called", all(c[4] is False for c in http.calls), "calls=%d" % len(http.calls)))

    # 场景 2：GHA 排队中被取消（capacity）→ redispatch 1 次仍取消 → 回退 Codemagic 成功
    st2 = {"dispatches": 0, "gen": 1, "cm_polls": 0}

    def h_fallback(method, url, body, proxy):
        if url.endswith("/dispatches"):
            st2["dispatches"] += 1
            st2["gen"] += 1
            return 204, ""
        if "/runs?" in url:
            rid = 200 + st2["gen"]
            return 200, json.dumps({"workflow_runs": [{"id": rid, "status": "completed", "conclusion": "cancelled", "head_sha": "abcdef1234567"}]})
        if re.search(r"/actions/runs/\d+/jobs$", url):
            return 200, json.dumps({"jobs": [{"name": "build", "conclusion": "cancelled"}]})
        if url == "https://cm.test/builds" and method == "POST":
            return 200, json.dumps({"buildId": "cmb1"})
        if url == "https://cm.test/builds/cmb1":
            st2["cm_polls"] += 1
            st = "running" if st2["cm_polls"] == 1 else "finished"
            return 200, json.dumps({"build": {"status": st, "artefacts": [{"name": "Moonreel.app.zip", "type": "app", "url": "https://cm.test/a/app"}] if st != "finished" else
                                               [{"name": "Moonreel.app.zip", "type": "app", "url": "https://cm.test/a/app"},
                                                {"name": "Moonreel-unsigned.ipa", "type": "ipa", "url": "https://cm.test/a/ipa", "size": len(good_ipa)}],
                                    "buildActions": [{"name": "Build", "status": "success"}]}})
        if url == "https://cm.test/a/ipa":
            return 200, good_ipa
        return 404, "{}"

    with tempfile.TemporaryDirectory() as tmp:
        sec = Secrets(pat="ghp_SELFTESTPAT0000000000", api_key="cmkey_SELFTEST", app_id="app1")
        rc, w, http, logtxt = run_case("fallback", h_fallback, sec, tmp)
        cm_calls = [c for c in http.calls if c[1].startswith("https://cm.test")]
        tests.append(("S2 GHA all-cancelled -> redispatch -> Codemagic fallback -> PASS",
                      rc == 0 and w.gha_redispatches == 1 and w.gha_dispatches == 1 and w.cm_builds == ["cmb1"] and "FALLBACK -> Codemagic" in logtxt
                      and "AUDIT verdict=PASS" in logtxt and os.path.isfile(os.path.join(tmp, "out", "ipa", "selftest-cm.ipa")),
                      "rc=%d redispatches=%d dispatches=%d cm=%s" % (rc, w.gha_redispatches, w.gha_dispatches, w.cm_builds)))
        tests.append(("S2 Codemagic requests use proxy + x-auth-token header",
                      bool(cm_calls) and all(c[4] is True for c in cm_calls) and all(c[2].get("x-auth-token") == "cmkey_SELFTEST" for c in cm_calls),
                      "cm_calls=%d" % len(cm_calls)))
        with open(os.path.join(tmp, "out", "release_ledger.json"), encoding="utf-8") as fh:
            led = json.load(fh)
        tests.append(("S2 ledger record source=cm", led["records"][-1]["source"] == "cm" and led["records"][-1]["verdict"] == "PASS"
                      and led["records"][-1]["required_total"] == len(audit_ipa.SYMBOL_PROFILES["latest"]), "source=%s" % led["records"][-1]["source"]))
        tests.append(("S2 secrets never logged", "ghp_SELFTESTPAT0000000000" not in logtxt and "cmkey_SELFTEST" not in logtxt, "redacted"))

    # 场景 3：GHA 一直 queued 超过 --gha-queue-timeout → 直接回退 Codemagic（不 redispatch）
    def h_queue_timeout(method, url, body, proxy):
        if "/runs?" in url:
            return 200, json.dumps({"workflow_runs": [{"id": 301, "status": "queued", "conclusion": None, "head_sha": "abcdef1234567"}]})
        if url == "https://cm.test/builds" and method == "POST":
            return 200, json.dumps({"buildId": "cmb2"})
        if url == "https://cm.test/builds/cmb2":
            return 200, json.dumps({"build": {"status": "finished", "artefacts": [{"name": "Moonreel-unsigned.ipa", "type": "ipa", "url": "https://cm.test/a/ipa2", "size": len(good_ipa)}], "buildActions": []}})
        if url == "https://cm.test/a/ipa2":
            return 200, good_ipa
        return 404, "{}"

    with tempfile.TemporaryDirectory() as tmp:
        sec = Secrets(pat="ghp_SELFTESTPAT0000000000", api_key="cmkey_SELFTEST", app_id="app1")
        rc, w, http, logtxt = run_case("qtimeout", h_queue_timeout, sec, tmp, gha_queue_timeout=25)
        tests.append(("S3 GHA queued >= timeout -> fallback Codemagic (no redispatch)",
                      rc == 0 and w.gha_redispatches == 0 and w.gha_dispatches == 0 and "queued" in logtxt and "FALLBACK -> Codemagic" in logtxt
                      and w.cm_builds == ["cmb2"], "rc=%d redispatches=%d cm=%s" % (rc, w.gha_redispatches, w.cm_builds)))
        tests.append(("S3 log explains queue timeout reason", "gha-queue-timeout 25s" in logtxt, "reason logged"))

    # 场景 4：GHA 真实失败（job failure）→ 退出 2，不触发 Codemagic
    def h_real_fail(method, url, body, proxy):
        if "/runs?" in url:
            return 200, json.dumps({"workflow_runs": [{"id": 401, "status": "completed", "conclusion": "failure", "head_sha": "abcdef1234567", "html_url": "https://gha.test/runs/401"}]})
        if url.endswith("/actions/runs/401/jobs"):
            return 200, json.dumps({"jobs": [{"name": "build", "conclusion": "failure"}]})
        return 404, "{}"

    with tempfile.TemporaryDirectory() as tmp:
        sec = Secrets(pat="ghp_SELFTESTPAT0000000000", api_key="cmkey_SELFTEST", app_id="app1")
        rc, w, http, logtxt = run_case("realfail", h_real_fail, sec, tmp)
        tests.append(("S4 GHA real failure -> exit 2, Codemagic NOT triggered",
                      rc == 2 and w.cm_builds == [] and "GHA REAL FAILURE" in logtxt and not any("cm.test" in c[1] for c in http.calls),
                      "rc=%d cm_calls=%d" % (rc, sum(1 for c in http.calls if "cm.test" in c[1]))))

    # 场景 5：GHA 排队超时 → Codemagic 失败 → 下载失败步骤日志，退出 3
    st5 = {"polls": 0}

    def h_cm_fail(method, url, body, proxy):
        if "/runs?" in url:
            return 200, json.dumps({"workflow_runs": [{"id": 501, "status": "queued", "conclusion": None, "head_sha": "abcdef1234567"}]})
        if url == "https://cm.test/builds" and method == "POST":
            return 200, json.dumps({"buildId": "cmb3"})
        if url == "https://cm.test/builds/cmb3":
            st5["polls"] += 1
            if st5["polls"] == 1:
                return 200, json.dumps({"build": {"status": "building", "buildActions": [{"name": "Build unsigned app", "status": "running"}]}})
            return 200, json.dumps({"build": {"status": "failed", "buildActions": [{"name": "Build unsigned app", "status": "failed", "logUrl": "https://cm.test/log/build3"}]}})
        if url == "https://cm.test/log/build3":
            return 200, b"error: no such module 'Foo'\n"
        return 404, "{}"

    with tempfile.TemporaryDirectory() as tmp:
        sec = Secrets(pat="ghp_SELFTESTPAT0000000000", api_key="cmkey_SELFTEST", app_id="app1")
        rc, w, http, logtxt = run_case("cmfail", h_cm_fail, sec, tmp, gha_queue_timeout=25)
        logfile = os.path.join(tmp, "out", "cm_fail_cmb3.log")
        tests.append(("S5 Codemagic failed -> exit 3 + failed step log saved",
                      rc == 3 and os.path.isfile(logfile) and "no such module" in open(logfile, encoding="utf-8").read() and "CODEMAGIC FAILED" in logtxt,
                      "rc=%d log=%s" % (rc, os.path.isfile(logfile))))

    # 场景 6：缺 PAT → 直接 Codemagic；缺 API_KEY → 退出 2
    with tempfile.TemporaryDirectory() as tmp:
        rc, w, http, logtxt = run_case("nopat", h_cm_fail, Secrets(api_key=None, app_id=None), tmp)
        tests.append(("S6 missing PAT skips GHA; missing CM key -> exit 2",
                      rc == 2 and not any("gha.test" in c[1] for c in http.calls) and "Codemagic API_KEY missing" in logtxt, "rc=%d" % rc))

    # 场景 7：回退到的 IPA 审计 FAIL（仅 r9b 符号）→ 退出 1，台账记录 FAIL
    def h_bad_ipa(method, url, body, proxy):
        if "/runs?" in url:
            return 200, json.dumps({"workflow_runs": [{"id": 701, "status": "queued", "conclusion": None, "head_sha": "abcdef1234567"}]})
        if url == "https://cm.test/builds" and method == "POST":
            return 200, json.dumps({"buildId": "cmb4"})
        if url == "https://cm.test/builds/cmb4":
            return 200, json.dumps({"build": {"status": "finished", "artefacts": [{"name": "Moonreel-unsigned.ipa", "type": "ipa", "url": "https://cm.test/a/bad", "size": len(bad_ipa)}], "buildActions": []}})
        if url == "https://cm.test/a/bad":
            return 200, bad_ipa
        return 404, "{}"

    with tempfile.TemporaryDirectory() as tmp:
        sec = Secrets(pat="ghp_SELFTESTPAT0000000000", api_key="cmkey_SELFTEST", app_id="app1")
        rc, w, http, logtxt = run_case("badipa", h_bad_ipa, sec, tmp, gha_queue_timeout=25)
        with open(os.path.join(tmp, "out", "release_ledger.json"), encoding="utf-8") as fh:
            led = json.load(fh)
        tests.append(("S7 audit FAIL on downloaded IPA -> exit 1 + ledger FAIL + missing R10+R11 new",
                      rc == 1 and led["records"][-1]["verdict"] == "FAIL"
                      and len(led["records"][-1]["missing"]) == len(audit_ipa.R10_REQUIRED_SYMBOLS) + len(audit_ipa.R11_REQUIRED_SYMBOLS)
                      and "AUDIT verdict=FAIL" in logtxt, "rc=%d missing=%d" % (rc, len(led["records"][-1]["missing"]))))

    # 场景 8：--codemagic-only（不碰 GHA）
    def h_cm_only(method, url, body, proxy):
        if url == "https://cm.test/builds" and method == "POST":
            return 200, json.dumps({"buildId": "cmb5"})
        if url == "https://cm.test/builds/cmb5":
            return 200, json.dumps({"build": {"status": "finished", "artefacts": [{"name": "Moonreel-unsigned.ipa", "type": "ipa", "url": "https://cm.test/a/ipa5", "size": len(good_ipa)}], "buildActions": []}})
        if url == "https://cm.test/a/ipa5":
            return 200, good_ipa
        return 404, "{}"

    with tempfile.TemporaryDirectory() as tmp:
        sec = Secrets(pat="ghp_SELFTESTPAT0000000000", api_key="cmkey_SELFTEST", app_id="app1")
        rc, w, http, logtxt = run_case("cmonly", h_cm_only, sec, tmp, codemagic_only=True)
        tests.append(("S8 --codemagic-only skips GHA -> PASS",
                      rc == 0 and not any("gha.test" in c[1] for c in http.calls) and w.cm_builds == ["cmb5"], "rc=%d" % rc))

    # 场景 9：密钥解析（脱敏、只读文件）
    with tempfile.TemporaryDirectory() as tmp:
        p = os.path.join(tmp, "secrets_local.txt")
        release_ipa._write_text(p, "[GitHub] user = someone\nPAT = ghp_SELFTESTTOKEN123\n[Codemagic] api\nAPI_KEY=cm_SELFTESTKEY\nappId=cmapp_SELFTEST workflow=ios-unsigned branch=main\n")
        s = load_secrets(p)
        tests.append(("S9 secrets file parsed; repr masked",
                      s.pat == "ghp_SELFTESTTOKEN123" and s.api_key == "cm_SELFTESTKEY" and s.app_id == "cmapp_SELFTEST"
                      and "SELFTEST" not in repr(s) and "SELFTEST" not in s.masked(), repr(s)))
        # 与本机 secrets_local.txt 同形（appId 行尾还有 workflow=/branch= 提示）也必须取到 24 位 appId
        real_shape = parse_secrets_text("[GitHub] user=x repo=o/r branch=main\nPAT=ghp_ABC123\n[Codemagic] api=https://api.codemagic.io\nAPI_KEY=abcdef\nappId=0123456789abcdef01234567 workflow=ios-unsigned branch=main\n")
        tests.append(("S9b appId with trailing workflow/branch tokens", real_shape.app_id == "0123456789abcdef01234567" and real_shape.api_key == "abcdef" and real_shape.pat == "ghp_ABC123", real_shape.masked()))

    # 场景 10：--pipeline-test-ipa（无网络重放真实 IPA）
    with tempfile.TemporaryDirectory() as tmp:
        p = os.path.join(tmp, "replay.ipa")
        with open(p, "wb") as fh:
            fh.write(good_ipa)
        rc, w, http, logtxt = run_case("replay", lambda *a: (_ for _ in ()).throw(AssertionError("no network expected")), Secrets(), tmp, pipeline_test_ipa=p)
        tests.append(("S10 --pipeline-test-ipa audits offline (no HTTP)", rc == 0 and len(http.calls) == 0 and "AUDIT verdict=PASS" in logtxt, "rc=%d http=%d" % (rc, len(http.calls))))

    fails = 0
    print("ci_release_watch selftest (v%s; audit v%d; profiles latest=%d)" % (TOOL_VERSION, audit_ipa.AUDIT_VERSION, len(audit_ipa.SYMBOL_PROFILES["latest"])))
    for name, ok, detail in tests:
        print("  [%s] %-62s %s" % ("PASS" if ok else "FAIL", name, detail))
        fails += 0 if ok else 1
    print("SELFTEST %s (%d/%d)" % ("PASS" if fails == 0 else "FAIL", len(tests) - fails, len(tests)))
    return 0 if fails == 0 else 1


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------
def build_parser():
    ap = argparse.ArgumentParser(description="Moonreel release CI watcher: GHA -> auto fallback Codemagic -> IPA audit/archive")
    ap.add_argument("--label", default="release-watch", help="release label (used for audit files + ipa file names)")
    ap.add_argument("--out-dir", default=None, help="output dir for ipa/, audit_<label>.json/.txt, release_ledger.*, watch.log")
    ap.add_argument("--repo-root", default=None, help="git repo root (default: script parent); git HEAD/dirty recorded in ledger")
    ap.add_argument("--secrets-file", default=None, help="secrets file (default: env VGEMU_SECRETS_FILE or <repo>/../VGEmuTmp/lead/secrets_local.txt)")
    ap.add_argument("--symbol-profile", default=audit_ipa.DEFAULT_SYMBOL_PROFILE, choices=sorted(audit_ipa.SYMBOL_PROFILES.keys()))
    ap.add_argument("--strict", action="store_true")
    ap.add_argument("--note", default=None)
    ap.add_argument("--archive-copy-dir", default=None)
    ap.add_argument("--pipeline-test-ipa", default=None, help="offline: skip network, only run audit/archive on this local IPA")
    ap.add_argument("--gh-repo", default=DEFAULT_GH_REPO, help="GitHub owner/name (default: %s)" % DEFAULT_GH_REPO)
    ap.add_argument("--workflow", default=DEFAULT_WORKFLOW)
    ap.add_argument("--branch", default="main")
    ap.add_argument("--sha", default=None, help="only accept runs whose head_sha starts with this (default: newest run)")
    ap.add_argument("--gha-api", default=GHA_API_DEFAULT, help=argparse.SUPPRESS)
    ap.add_argument("--gha-queue-timeout", type=int, default=900, help="fallback to Codemagic after queued this many seconds (default 900)")
    ap.add_argument("--gha-max-wait", type=int, default=5400, help="overall GHA phase budget seconds (default 5400)")
    ap.add_argument("--gha-max-redispatch", type=int, default=1, help="GHA redispatches when run cancelled/queue-timeout (default 1)")
    ap.add_argument("--poll-interval", type=float, default=30.0, help="GHA poll interval seconds (default 30)")
    ap.add_argument("--gha-artifact", default=DEFAULT_ARTIFACT)
    ap.add_argument("--dispatch-gha", action="store_true", help="dispatch workflow when no run exists for --sha")
    ap.add_argument("--cm-api", default=CM_API_DEFAULT, help=argparse.SUPPRESS)
    ap.add_argument("--cm-workflow", default=DEFAULT_CM_WORKFLOW)
    ap.add_argument("--cm-app-id", default=None, help="override Codemagic appId from secrets")
    ap.add_argument("--cm-poll-interval", type=float, default=20.0, help="Codemagic poll interval seconds (default 20)")
    ap.add_argument("--cm-timeout", type=int, default=3600, help="Codemagic build budget seconds (default 3600)")
    ap.add_argument("--codemagic-only", action="store_true", help="skip GHA, go straight to Codemagic")
    ap.add_argument("--no-gha", action="store_true", help="alias of --codemagic-only")
    ap.add_argument("--no-codemagic", action="store_true", help="disable Codemagic fallback (GHA only)")
    ap.add_argument("--selftest", action="store_true", help="offline state-machine selftest (fake HTTP + synthetic IPA)")
    return ap


def main(argv=None):
    args = build_parser().parse_args(argv)
    if args.selftest:
        return _selftest()
    args.repo_root = args.repo_root or release_ipa.default_repo_root()
    if not args.out_dir:
        args.out_dir = os.path.join(args.repo_root, "ios", "build", "release")
    os.makedirs(args.out_dir, exist_ok=True)
    secrets_file = args.secrets_file or os.environ.get("VGEMU_SECRETS_FILE") or default_secrets_path(args.repo_root)
    log_path = os.path.join(args.out_dir, "watch.log")
    with open(log_path, "a", encoding="utf-8") as log_fh:
        try:
            secrets = Secrets() if args.pipeline_test_ipa else load_secrets(secrets_file)
        except WatchError as e:
            sys.stderr.write("ci_release_watch: %s\n" % e)
            return e.code
        w = ReleaseWatcher(args, secrets=secrets, log_fh=log_fh)
        rc = w.run()
    sys.stderr.write("ci_release_watch: exit=%d log=%s\n" % (rc, log_path))
    return rc


if __name__ == "__main__":
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
        sys.stderr.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass
    sys.exit(main())
