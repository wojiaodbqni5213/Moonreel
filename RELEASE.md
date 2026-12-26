# Moonreel iOS 未签名 IPA 发布流程（R11-06）

本地运行手册（脚本纯 Python 标准库，Windows Git Bash / macOS / Linux 均可跑）。
涉及密钥的步骤只从本机 `G:/VGEmuTmp/lead/secrets_local.txt`（或 `--secrets-file` / 环境变量 `VGEMU_SECRETS_FILE`）在运行时读取，
**任何密钥值都不写入仓库、日志或审计报告**；日志只打印 `Secrets(pat=set(len=N), ...)`。

## 0. 组件

| 文件 | 作用 |
|---|---|
| `.github/workflows/ios-ipa.yml` | 主构建（GHA `macos-15`）：preflight → xcodegen → xcodebuild unsigned → 打包 → `release_ipa.py` 审计 → 上传 `Moonreel-unsigned-ipa` 与 `ipa-audit-report` |
| `codemagic.yaml` | 备用构建（Codemagic `mac_mini_m2`，workflow `ios-unsigned`）：同样带 preflight + 审计步骤，产物 `Moonreel-unsigned.ipa` + 审计报告 |
| `tools/ios_preflight.py` | R11-24 编译前预检（R10 的 5 类 iOS-only 编译坑 + 链接框架 + excludes + CI 接线），`--selftest` 14 项 |
| `tools/ci_release_watch.py` | 发布观察器：轮询 GHA；**排队超时或 job 全 cancelled → 自动回退 Codemagic**；下载 IPA → 调 `release_ipa` → 退出码分级；`--selftest` 离线状态机 |
| `tools/release_ipa.py` | 发布审计归档入口：`audit_ipa` + `audit_<label>.json/.txt` + `release_ledger.json/.md`（记录 git HEAD、IPA/主程序 md5、符号命中） |
| `tools/audit_ipa.py` | IPA 审计（v2）：zip/Info.plist/Mach-O/rpath/多余资源/符号期望表；`--symbol-profile r9b\|r10\|latest`、`--list-symbols`、`--selftest` |

## 1. audit_ipa 符号期望表（R11-06）

`latest`（默认）= `r9b` 21 项 + `R10_REQUIRED_SYMBOLS` 9 项 = **30 项**，只增不减：

```
R10 新增：MoonstoneEngine, System3Engine, vg_compat, vg_a64, CompatRuntimeBridge,
          SaveSync, MetadataSources, ArtCNN, CuNNy
（SilkyPlusEngine / BlackCycEngine 已在 r9b 基线内）
禁止（出现即 FAIL，桌面专用/已排除源）：luaL_newstate, luaL_openlibs, lua53, advhd_lua（R11-13 起 pl_mpeg 为 iOS MPEG-1 软解依赖，不再禁止）
```

- 复核旧基线：`py -3 tools/audit_ipa.py <r9b.ipa> --symbol-profile r9b` → PASS；用 `latest` 审 r9b IPA 会因缺 R10 新符号 FAIL（预期）。
- 实测基线（R10 IPA `md5 c170ae160cf43dc213f60a30d9e10286`）：30/30 命中，PASS=12 FAIL=0 WARN=0；R10 新符号计数已存入 `R10_BASELINE_COUNTS`（`vg_a64 x1`、`ArtCNN x3`、`CuNNy x3`、`CompatRuntimeBridge x5`、`vg_compat x7`、`System3Engine x13`、`MoonstoneEngine x19`、`SaveSync x226`、`MetadataSources x262`）。
- 新增期望：在 `tools/audit_ipa.py` 的 `R10_REQUIRED_SYMBOLS` 下方追加新列表并把它并入 `SYMBOL_PROFILES["r11"]` / `latest`；`--selftest` 用合成 IPA 验证正负样例。

## 2. 一条命令发布（推荐）

```bash
# 1) 先推送到 origin/main（由 lead 执行；本仓库禁止成员 push/commit）
# 2) 观察 + 自动回退 + 下载 + 审计 + 归档：
py -3 tools/ci_release_watch.py \
  --label r11-cm --sha <短sha或完整sha> \
  --out-dir G:/VGEmuTmp/r11/R11-06/release \
  --archive-copy-dir G:/VGEmuTmp/lead/backup
```

状态机（`tools/ci_release_watch.py` 顶部注释与 `--help` 同）：

1. 轮询 GHA `ios-ipa.yml` 最新 run（`--sha` 过滤 `head_sha`；找不到且给 `--dispatch-gha` 则 workflow_dispatch）。
2. `completed + success` → 下载 artifact zip → 解出 `Moonreel-unsigned.ipa` → 审计归档，退出码 0/1。
3. `queued` 超过 `--gha-queue-timeout`（默认 900s，macos-15 容量不足）→ 直接回退 Codemagic。
4. `completed` 但 job 结论全为 `cancelled/skipped` → 先 redispatch `--gha-max-redispatch` 次（默认 1），仍取消 → 回退 Codemagic。
5. `failure`/`timeout` 等**真实失败** → 退出码 2，**不**触发 Codemagic（保留真实错误，避免掩盖）。
6. Codemagic：`POST /builds {appId, workflowId: ios-unsigned, branch}` → 轮询 `/builds/{id}` → `finished` 时下载 `type=ipa` artefact → 审计归档；失败则下载失败步骤日志 `cm_fail_<buildId>.log`，退出码 3。
7. 退出码：0 = IPA 审计 PASS；1 = 审计 FAIL；2 = GHA 真实失败 / 参数或密钥错误；3 = Codemagic 失败/超时；4 = 总超时未拿到 IPA。

只走 Codemagic：`--codemagic-only`；只走 GHA：`--no-codemagic`；离线重放已有 IPA：`--pipeline-test-ipa <ipa>`（不发任何请求）。

## 3. 手动分步（与一条命令等价）

```bash
# Codemagic 单独触发/取包（等价于 lead 的 cm_poll_r8.py 流程）
py -3 tools/ci_release_watch.py --label r11-cm --codemagic-only --out-dir <dir>
# 已拿到 IPA 后单独审计归档（CI 步骤与本地共用）
py -3 tools/release_ipa.py --ipa <Moonreel-unsigned.ipa> --label r11-cm --source cm --out-dir <dir>
py -3 tools/release_ipa.py --ipa <ipa> --label r11-gha --source gha --strict
```

`ios/build/release/` 下的产物：`audit_<label>.json`、`audit_<label>.txt`、`release_ledger.json`、`release_ledger.md`、`watch.log`、`ipa/<label>-(gha|cm).ipa`。
发布完成后把 `--out-dir` 下的报告与 IPA 拷到 `G:/VGEmuTmp/r11/R11-06/`（或当轮证据目录）留档。

## 4. 密钥文件格式（`G:/VGEmuTmp/lead/secrets_local.txt`，不入库）

```
[GitHub] user = <任意>
PAT = ghp_xxxxxxxx            # 或 github_pat_xxxxxxxx（git ls-remote/推送也可用）
[Codemagic] api
API_KEY=<codemagic api token> # x-auth-token
appId=<codemagic app id>
```

- GHA API 请求显式**不走代理**（与 lead `gha_watch.sh` 的 `env -u https_proxy` 一致）；Codemagic 请求走环境代理（与 `cm_poll_r8.py` 一致）。
- 本机文件里 `appId=` 行尾还带 `workflow=ios-unsigned branch=main`，解析器只取 `=` 后第一个 token（R11-06 实测修正：`load_secrets(G:/VGEmuTmp/lead/secrets_local.txt)` → `Secrets(pat=set(len=40), api_key=set(len=43), app_id=set(len=24))`）。
- 默认 secrets 路径 = `<repo 上级>/VGEmuTmp/lead/secrets_local.txt`；可用 `--secrets-file` 或 `VGEMU_SECRETS_FILE` 覆盖。
- 上线前自测（无网络、无真实密钥）：`py -3 tools/ci_release_watch.py --selftest`（10 个场景 / 18 断言：GHA 成功、取消→redispatch→Codemagic、排队超时、真实失败、Codemagic 失败日志、缺密钥、审计 FAIL、codemagic-only、密钥脱敏（含 appId 行尾 token 变体）、pipeline 重放；断言日志不含密钥）。

## 5. 本次 R11-06 的验证边界

- 已做：`audit_ipa --selftest` 6/6；`release_ipa --selftest` 8/8（含不调用 git 的 `git_head_fallback`：loose ref → packed-refs）；`ci_release_watch --selftest` 18/18；用新表重审 R10 IPA（`Moonreel-unsigned.r10-cm.ipa`）PASS 12/0/0、30/30 符号；r9b IPA 在 `--symbol-profile r9b` 下 PASS 12/0/0、在 `latest` 下按预期 FAIL（R10 新增 9 项中缺 8 项；`MoonstoneEngine` 在 r9b 主程序已有 13 处命中）；`--pipeline-test-ipa` 离线重放 R10 IPA → `exit=0`、`release_ledger.json/.md` 记录 `git_head=b27964d5…` / `ipa_md5=c170ae16…`；4 个负例仍全部被检出；两份 YAML 经 PyYAML 解析通过；真实 secrets 文件解析通过（`Secrets(pat=set(len=40), api_key=set(len=43), app_id=set(len=24))`，值不落盘，仓库/日志/报告已核查不含真实密钥值）。
- 未做（按本轮约束「不 push / 不触发远端」）：一次真实的 GHA/Codemagic 远端触发、真实新 IPA 的端到端 `ci_release_watch` 运行。由 lead 推送 R11 提交后执行 §2 一条命令即可完成；验收点「一次真实触发成功、IPA 审计 PASS 归档」待该步补证。
