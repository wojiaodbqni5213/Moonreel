# Moonreel iOS 未签名 IPA 发布流程（R12-04 / R12-05 更新）

本地运行手册（脚本纯 Python 标准库，Windows Git Bash / macOS / Linux 均可跑）。
涉及密钥的步骤只从本机 `G:/VGEmuTmp/lead/secrets_local.txt`（或 `--secrets-file` / 环境变量 `VGEMU_SECRETS_FILE`）在运行时读取，
**任何密钥值都不写入仓库、日志或审计报告**；日志只打印 `Secrets(pat=set(len=N), ...)`。

## 0. 组件

| 文件 | 作用 |
|---|---|
| `.github/workflows/ios-ipa.yml` | 主构建（GHA `macos-15`）：preflight → xcodegen → xcodebuild unsigned → 打包 → `release_ipa.py` 审计 → 上传 `Moonreel-unsigned-ipa` 与 `ipa-audit-report` |
| `codemagic.yaml` | 备用构建（Codemagic `mac_mini_m2`，workflow `ios-unsigned`）：同样带 preflight + 审计步骤，产物 `Moonreel-unsigned.ipa` + 审计报告 |
| `tools/ios_preflight.py` | **v1.1.0** 编译前预检：R10 的 5 类 iOS-only 编译坑 + 链接框架 + excludes + CI 接线（C01–C08）+ R11 实编 3 类 Swift/ObjC 坑（C09–C11）；`--selftest` **27 项** |
| `tools/ci_release_watch.py` | 发布观察器：轮询 GHA；**排队超时或 job 全 cancelled → 自动回退 Codemagic**；下载 IPA → 调 `release_ipa` → 退出码分级；`--selftest` 离线状态机 18 断言 |
| `tools/release_ipa.py` | 发布审计归档入口：`audit_ipa` + `audit_<label>.json/.txt` + `release_ledger.json/.md`（记录 git HEAD、IPA/主程序 md5、符号命中、基线） |
| `tools/audit_ipa.py` | IPA 审计（v2）：zip/Info.plist/Mach-O/rpath/多余资源/符号期望表；`--symbol-profile r9b\|r10\|r11\|latest`、`--list-symbols`、`--selftest`（14 项） |

## 1. audit_ipa 符号期望表（R12-04：R11 档）

各档只增不减（前缀关系）：`r9b` ⊂ `r10` ⊂ `r11` = `latest`。

| profile | 项数 | 组成 |
|---|---|---|
| `r9b` | 21 | R9b 基线（引擎注册/桥接/UI/兼容运行时/媒体） |
| `r10` | 30 | r9b + `R10_REQUIRED_SYMBOLS` 9 项 |
| `r11` / `latest`（默认） | **53** | r10 + `R11_REQUIRED_SYMBOLS` **23** 项 |

```
R10 新增（9）：MoonstoneEngine, System3Engine, vg_compat, vg_a64, CompatRuntimeBridge,
              SaveSync, MetadataSources, ArtCNN, CuNNy
R11 新增（23，按 R11 IPA 实测 strings 命中才收；括号为 R11 实测计数 = R11_BASELINE_COUNTS）：
  媒体 R11-13：VGSoftwareVideo(27), VGWebMDemuxer(32), VGDecodeAudioFileAtPath(1), VGWebMHardwarePlayer(49),
              WebMVideoPlayer(3), decodeNextFrameWithError(3), readNextVideoPacket(3), readNextAudioPacket(2),
              decode_audio_file_auto(2), webm_demux(5)
  神经防护 R11-18：MetalNeuralGuard(121), VGNeuralDegradeMode(119)
  同步后端 R11-17：SaveSyncBackends(2), VGSyncHTTP(29), VGSyncURLCodec(6), VGSyncValidation(12),
              VGDAVMultistatusParser(38), VGS3Signer(13), VGS3ListParser(33), VGS3Object(23), VGS3ListResult(15)
  补丁计划 R11-19/20：VGPatchManager(184), patch_plan(11)
禁止（出现即 FAIL，桌面专用/已排除源）：luaL_newstate, luaL_openlibs, lua53, advhd_lua
  （R11-13 起 pl_mpeg 为 iOS MPEG-1 软解依赖，不再禁止；ede666c 已从 forbid 表移除）
```

- 选取口径（R12-04）：对 R11 IPA `G:/VGEmuTmp/lead/Moonreel-unsigned.r11-cm.ipa`（6,106,156 B，md5 `8e172a0fdf29b793c3345bae06e6c4e4`，主程序 19,859,376 B md5 `d6a2f8b464225ef5d13f236af38be37b`）逐符号做 `strings` 子串计数，**命中才收**；再用 R9b / R10 两包并测确认归属：23 项里 22 项在 R10 IPA 为 0（确为 R11 新符号），`VGPatchManager` 是任务点名候选、R10 已有 x6、R11 扩到 x184（R10 期符号 `VGPatchPlan` x81 未重复收）。观测脚本：`G:/VGEmuTmp/r12/R12-04/work/measure_r11_vs_r10.py`。
- `R11_BASELINE_COUNTS`（23 项）与 `R10_BASELINE_COUNTS`（11 项）都只作留档/对比：生效基线 = R11 新符号用 R11 实测计数、R10 期符号沿用 R10 实测计数（`symbols.baseline`）；`below_r11_baseline` / `below_r10_baseline` **只进 JSON/文本备注，不单独判 FAIL**；命中数降为 0 由 `symbols_required` 判 FAIL。
- 分档实测（R12-04，`G:/VGEmuTmp/r12/R12-04/`）：

| IPA | profile | 结果 |
|---|---|---|
| R11 IPA（md5 `8e172a0f…`） | `latest` = r11 | **PASS=12 FAIL=0 WARN=0，符号 53/53**，`below_r11_baseline=[]`，`below_r10_baseline=[]`（`audit_r11-cm_latest.{json,txt}`） |
| R11 IPA | `r10` | **PASS=12 FAIL=0 WARN=0，符号 30/30**（旧档不被收紧；`audit_r11-cm_profile-r10.*`） |
| R11 IPA | `r9b` | PASS，21/21（`audit_r11-cm_profile-r9b.*`） |
| R10 IPA（md5 `c170ae16…`） | `r10` | PASS=12/0/0，30/30（旧基线可复现；`audit_r10-cm_profile-r10.*`） |
| R10 IPA | `latest` = r11 | 按预期 FAIL（缺 22/53 个 R11 新符号；`VGPatchManager` 在 R10 已有 x6 故不列缺；`audit_r10-cm_latest.*`） |
| R9b IPA（md5 `49c73882…`） | `r9b` | PASS，21/21（`audit_r9b-cm_profile-r9b.*`） |

- 下一个档位（R12 发布时）：在 `tools/audit_ipa.py` 的 `R11_REQUIRED_SYMBOLS` 下方追加 `R12_REQUIRED_SYMBOLS` + `R12_BASELINE_COUNTS`，`SYMBOL_PROFILES["r12"] = r11 + R12 新增`，`SYMBOL_PROFILES["latest"] = r12`；保留 r9b/r10/r11；在 `_selftest()` 补正/负例（缺单个新符号 FAIL、旧档审新包 PASS、新档审旧包 FAIL）。`tools/release_ipa.py` 台账行、`ci_release_watch.py --selftest` S7 的缺符号计数也要同步。
- `--selftest`（离线合成 arm64 Mach-O IPA，14 项）：53 项全表 PASS；r10 包在 latest(r11) 下 FAIL 且 missing == 23 个 R11 新符号；r11 包在 r10 档 PASS、r10 包在 r10 档 PASS、r9b 包在 r9b 档 PASS；只缺 `MetalNeuralGuard` 单项 FAIL；基线合并/只提醒不判 FAIL；禁止符号命中 FAIL；`--extra-symbols` 与缺额外符号正负例。

## 2. ios_preflight 规则（v1.1.0，11 项；R12-04 新增 C09–C11）

| 检查 id | 规则 | R11 实编实例（Codemagic `cm_r11_buildstep.log`，修复提交 `c58a87d`） |
|---|---|---|
| C01 `swift_optional_binding` | `if let/guard let x = f(...)` 绑定到非 Optional 返回值 → FAIL | R10 `accff24` MetadataSources.swift |
| C02 `osx_only_pthread_jit` | `pthread_jit_write_protect[_supported]_np` 只能在 `TARGET_OS_OSX && !TARGET_OS_SIMULATOR`（或仅其内定义的宏）分支 | R10 `646fd1f` |
| C03 `condition_scope` | `#if` 块内声明的局部变量在块外/兄弟分支使用 → FAIL | R10 `ebdeab6` |
| C04 `apple_icache` | Apple 分支用 `sys_icache_invalidate` + `<libkern/OSCacheControl.h>`；`__clear_cache` → FAIL | R10 `b27964d` |
| C05 `link_frameworks` | core/ios 用 AudioToolbox/CoreFoundation/iconv/zlib，`ios/project.yml` `OTHER_LDFLAGS` 必须覆盖 | R10 audio AAC |
| C06 `project_ios_excludes` | `ios/project.yml` 保留 `advhd_lua.cpp`、`lua53/**`、`unrar/*.cpp`、`**/*.inc\|md\|txt\|am`、`edge264/src/*.c` 等 excludes | R8/R10 固化 |
| C07 `ci_wiring` | GHA/CM 在 `xcodegen generate` 之前跑 preflight、打包后跑 `release_ipa.py` | 本工具自检 |
| C08 `swift_silgen_pthread_jit`（WARN） | Swift `@_silgen_name("pthread_jit_write_protect_...")` → WARN | R10 基线；R11-05 改 dlsym 后当前树无命中 |
| **C09 `swift_objc_with_error_selector`** | ObjC 头里 `- (ret)xxxWithError:(Out *)out`（Out 非 `NSError`/`CFErrorRef`）→ Swift 导入名是 `xxxWithError(_:)`（整段驼峰保留、参数无标签）；Swift 写 `xxx(withError: &err)` / `xxx(error:)` 或给 `xxxWithError` 加参数标签 → FAIL | `GameScreen.swift:299` `sv.decodeNextFrame(withError: &errOut)` → `error: value of type 'VGSoftwareVideo' has no member 'decodeNextFrame'`；改为 `sv.decodeNextFrameWithError(&errOut)`（`CoreBridge.h` `-decodeNextFrameWithError:`）。`initWithPath:error:`（NSError**）导入为 `throws`，规则不误报 |
| **C10 `swift_urlrequest_setvalue`** | `URLRequest` 的 `setValue/addValue(..., forKey: ...)` → FAIL，应为 `forHTTPHeaderField:`（`UserDefaults.set(_:forKey:)`、NSObject KVC 不误报；支持多行调用与嵌套括号首参） | `SaveSyncBackends.swift:250` `request.setValue(value, forKey: key)` → `incorrect argument label in call (have '_:forKey:', expected '_:forHTTPHeaderField:')`；改为 `forHTTPHeaderField: key` |
| **C11 `vt_ios17_availability`** | `kVTVideoDecoderSpecification_*`（如 `EnableHardwareAcceleratedVideoDecoder`）仅 iOS 17.0+；必须在 `if #available(iOS 17.x, *) { … }`、`guard #available(iOS 17.x, *) else { … }` 之后、或 `@available(iOS 17.x, *)` 声明内；无守卫或 `#available(iOS 16…)`/`#unavailable` 块内 → FAIL | `WebMVideoPlayer.swift:233` 字典字面量直接引用 → `'kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder' is only available in iOS 17.0 or newer`；改为 `if #available(iOS 17.0, *) { decoderSpec[key] = true }` |

```bash
py -3 tools/ios_preflight.py                    # 仓库扫描（退出码 0=PASS，1=FAIL，--strict 把 WARN 也当失败）
py -3 tools/ios_preflight.py --selftest         # 27 项离线正/负 fixture（F0–F8 + R12-04 新增 F9a–F11e）
```

- 自测 27/27 PASS：F9a 正例 `decodeNextFrameWithError(&errOut)` / F9b 反例 R11 原错写法 / F9c 反例带标签 / F9d NSError** 不误报；F10a 正例 `forHTTPHeaderField:` / F10b 反例 R11 原错写法 / F10c 多行 `addValue(f(x), forKey:)` / F10d `UserDefaults.set(forKey:)` 不误报；F11a 正例 `if #available(iOS 17.0, *)` / F11b 反例无守卫 / F11c 反例 `#available(iOS 16.0, *)` 过低 / F11d `@available` + `guard #available` 尾段 / F11e `#unavailable` 块内反例。
- 当前工作树扫描（v1.1.0）：**PASS=11 FAIL=0 WARN=0 → VERDICT=PASS**（`G:/VGEmuTmp/r12/R12-04/ios_preflight.{json,txt}`）：`-xxxWithError:` 声明 1 个（`decodeNextFrameWithError:` @ `ios/Moonreel/CoreBridge.h:112`）且 Swift 正确调用 1 处；URLRequest `setValue/addValue` 3 处全部 `forHTTPHeaderField:`；`kVTVideoDecoderSpecification_*` 引用 1 处且在 iOS 17+ 守卫内。
- 已知边界：纯静态正则 + 词法作用域启发式，不替代真实 `swiftc/clang`（类型检查、SDK 可用性标注、链接期错误仍以 xcodebuild 为准）。

## 3. 一条命令发布（推荐）

```bash
# 1) 先推送到 origin/main（由 lead 执行；仓库成员禁止 commit/push，除非 lead 明确要求）
# 2) 观察 + 自动回退 + 下载 + 审计 + 归档：
py -3 tools/ci_release_watch.py \
  --label r12-cm --sha <短sha或完整sha> \
  --out-dir G:/VGEmuTmp/r12/R12-04/release \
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

只走 Codemagic：`--codemagic-only`；只走 GHA：`--no-codemagic`；离线重放已有 IPA：`--pipeline-test-ipa <ipa>`（不发任何请求、不读密钥文件、跳过网络）；`--symbol-profile r9b|r10|r11|latest` 选期望表（默认 latest = r11）。

## 4. 手动分步 / 离线重放（与一条命令等价）

```bash
# Codemagic 单独触发/取包（等价于 lead 的 cm_poll_r8.py 流程）
py -3 tools/ci_release_watch.py --label r12-cm --codemagic-only --out-dir <dir>
# 已有 IPA 离线重放（走完整 archive_audit → ledger 归档，不发网络请求）
py -3 tools/ci_release_watch.py --pipeline-test-ipa G:/VGEmuTmp/lead/Moonreel-unsigned.r11-cm.ipa \
  --label r11-replay --out-dir G:/VGEmuTmp/r12/R12-04/watch_replay --archive-copy-dir G:/VGEmuTmp/r12/R12-04/ipa
# 旧档旧包复现（例如 R10 IPA 用 r10 档）
py -3 tools/ci_release_watch.py --pipeline-test-ipa <r10.ipa> --symbol-profile r10 --label r10-replay --out-dir <dir>
# 已拿到 IPA 后单独审计归档（CI 步骤与本地共用）
py -3 tools/release_ipa.py --ipa <Moonreel-unsigned.ipa> --label r12-cm --source cm --out-dir <dir>
py -3 tools/release_ipa.py --ipa <ipa> --label r12-gha --source gha --strict
```

`--out-dir` 下的产物：`audit_<label>.json`、`audit_<label>.txt`、`release_ledger.json`、`release_ledger.md`、`watch.log`、`ipa/<label>-(gha|cm).ipa`。
发布完成后把 `--out-dir` 下的报告与 IPA 拷到当轮证据目录（R12：`G:/VGEmuTmp/r12/R12-04/`）留档。

R12-04 离线重放实测（`G:/VGEmuTmp/r12/R12-04/watch_replay/`）：R11 IPA `--pipeline-test-ipa --label r11-replay` → **exit=0**，`AUDIT verdict=PASS pass=12 fail=0 warn=0 symbols=53/53 missing=[] forbidden_hit=[] md5=8e172a0f…`；`release_ledger.json/.md` 记录 `source=pipeline-test`、`ipa_md5=8e172a0f…`、`executable_md5=d6a2f8b4…`、`git_head=ede666c5b63e`（dirty：并行成员工作树改动）、期望表 `r9b 21 + R10 9 + R11 23 = 53`。`--symbol-profile r10` 重放（`watch_replay_r10/`）同样 exit=0、30/30。

## 5. 版本号（R12-05）

- `ios/project.yml` → `info.properties`：`CFBundleShortVersionString: "0.2.0"`、`CFBundleVersion: "2"`（R7–R11 为 `0.1.0` / build `1`；R11 IPA 实测 `0.1.0(1)`）。
- 下一个 IPA（R12 首次出包）Info.plist 应为 `0.2.0` / build `2`；`README.md` 顶部「当前 iOS 版本」与 `ios/README.md` 同步为 `0.2.0` (build 2)。
- `ios/project.yml` 的 `info.properties` 另有 R12-19 加的 `NSLocalNetworkUsageDescription` / `NSBonjourServices: [_moonreel._sync._tcp]`（SaveSync LAN），版本号 bump 时保留。
- 审计不硬编码版本（`DEFAULT_EXPECT_INFO` 不含版本键）；如需锁定：`--expect-version 0.2.0 --expect CFBundleVersion=2`。
- 离线核对（无 macOS）：`py -3 G:/VGEmuTmp/r12/R12-05/check_version.py` 读取 `ios/project.yml`、`README.md`、`RELEASE.md` 断言一致；`tools/ios_preflight.py --root G:/VGEmu` 仍 PASS。

## 6. 密钥文件格式（`G:/VGEmuTmp/lead/secrets_local.txt`，不入库）

```
[GitHub] user = <任意>
PAT = ghp_xxxxxxxx            # 或 github_pat_xxxxxxxx（git ls-remote/推送也可用）
[Codemagic] api
API_KEY=<codemagic api token> # x-auth-token
appId=<codemagic app id>      # 24 位 hex；行尾可跟 workflow=ios-unsigned branch=main 提示
```

- GHA API 请求显式**不走代理**（与 lead `gha_watch.sh` 的 `env -u https_proxy` 一致）；Codemagic 请求走环境代理（与 `cm_poll_r8.py` 一致）。
- 解析器只取 `=` 后第一个 token（`appId=([A-Za-z0-9_-]+)`）；日志仅 `Secrets(pat=set(len=N), api_key=set(len=N), app_id=set(len=N))`。R11-06 实测：本机 secrets 三字段全部读到（长度 40/43/24），值不出现在任何工具源码、文档、YAML、日志、报告中。
- 默认 secrets 路径 = `<repo 上级>/VGEmuTmp/lead/secrets_local.txt`；可用 `--secrets-file` 或 `VGEMU_SECRETS_FILE` 覆盖；`--pipeline-test-ipa` 与 `--selftest` 完全不读 secrets 文件。
- 上线前自测（无网络、无真实密钥）：`py -3 tools/ci_release_watch.py --selftest`（18 断言：GHA 成功、取消→redispatch→Codemagic、排队超时→CM、真实失败 exit2 不触发 CM、CM 失败日志 exit3、缺密钥、审计 FAIL exit1（缺 R10+R11 共 32 项）、codemagic-only、密钥脱敏、S9b appId 行尾 token、S10 pipeline 重放；断言日志不含密钥）。

## 7. R12-04 / R12-05 验证边界与证据索引

- 已做（`G:/VGEmuTmp/r12/R12-04/`）：`audit_ipa --selftest` 14/14；`release_ipa --selftest` 8/8；`ci_release_watch --selftest` 18/18；`ios_preflight --selftest` 27/27；三包（R9b/R10/R11）符号并测 `work/measure_r11_vs_r10.{log,json}`；R11 IPA 分档审计（latest/r10/r9b）与 R10/R9b 旧档回归；`--pipeline-test-ipa` 离线重放 R11 IPA（exit=0、ledger 归档、IPA 副本 `ipa/Moonreel-unsigned.r11-replay.ipa` md5 `8e172a0f…`）；当前树 preflight 扫描 PASS=11/0/0。
- 未做：按本轮约束「不触发真实远端构建」，**未**真实触发 GHA/Codemagic 新构建，也**未**联网冒烟；GHA 排队超时/全取消 → Codemagic 回退路径由 `ci_release_watch --selftest` 的假 HTTP 状态机（S2/S3/S5）离线覆盖。真实触发由 lead 推送后用 §3 一条命令完成。
- 证据目录：`G:/VGEmuTmp/r12/R12-04/`（自测日志、审计报告、重放 ledger、preflight 扫描、符号并测）、`G:/VGEmuTmp/r12/R12-05/`（版本核对日志与 SUMMARY）；R11 基线证据 `G:/VGEmuTmp/r11/R11-06/`、`G:/VGEmuTmp/r11/R11-24/`。
