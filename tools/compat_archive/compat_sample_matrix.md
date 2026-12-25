# compat 样本矩阵（受保护 EXE 分级 × 指纹 × 兼容运行时路由）

- 生成：2026-12-23（R10-19 prot-dev 整理；基线 main `6112d59`）
- 数据文件：`tools/compat_archive/compat_sample_matrix.json`（schema `vgemu.compat_samples/1`）
- 受保护 EXE 逐条明细：`tools/compat_archive/protected_grade.md`（来自 R9 prot9，41 行 + 2 个新发现）
- 来源（本地证据目录，均不入库）：`G:/VGEmuTmp/prot9/`、`G:/VGEmuTmp/compat7/`、`G:/VGEmuTmp/compat9/`、`G:/VGEmuTmp/r10/R10-19/`
- **只含元数据 / 哈希 / 结构摘要**：不含游戏数据、译文字句、EXE/DLL 二进制或第三方源码。
- 只读重申：`compat_scan.py` 仅以 `rb` 打开被扫描文件读取 PE 头/节表/导入/版本资源与节内容抽样，不执行、不加载、不改写样本；仅写显式 `--out-json/--out-md` 路径。

## 1. compat_scan 扫描总览（`D:/`，`--max-depth 5 --key-dlls`）

| 指标 | v1.0.0（R7 compat7，2026-12-20） | v1.1.0（R10-19，2026-12-23） | 变化 |
|---|---:|---:|---|
| EXE 文件 | 304 | 305 | +1（`D:/_vgemu_noevb/launch/launch.exe`，新文件，非指纹变化） |
| PE 解析成功 / 失败 | 304 / 0 | 305 / 0 | - |
| 位宽 x64 / x86 / arm64 | 11 / 293 / 0 | 11 / 294 / 0 | +1 x86 |
| 命中壳/保护 primary | 41 | 52 | +11（全部 TAGGANT Enigma 新变体） |
| packer_counts | Enigma=19, MPRESS=1, UPX=6, VMProtect=4, adata=11 | Enigma=30, MPRESS=1, UPX=6, VMProtect=4, adata=11 | Enigma 19→30 |
| known_check | 15/15 PASS | 16/16 PASS（新增 `AdvHD_虜ノ雫gpt.exe`→Enigma） | 无退化 |
| TAGGANT(Enigma Protector) 命中 | -（v1.0.0 无此规则） | 13 个（D:/） | 月彼SSR×2 medium→high；11 个原 none→Enigma high |

> v1.0.0 → v1.1.0 对 304 个既有 EXE 的 primary 判定：除上表 13 个 TAGGANT 新变体外全部一致（逐条 diff，见 `G:/VGEmuTmp/r10/R10-19/`）。

## 2. 受保护 EXE 样本矩阵（41 行，按 prot9 分级）

分级：**pass**=阻塞中文→已解 PASS；**blocked**=阻塞中文→未解 BLOCKED；**pending**=待定；**ignore**=可忽略。

| # | 样本 | 壳族 | 大小(B) | md5 | 分级 | compat_scan v1.1.0 | TAGGANT 节 |
|---:|---|---|---:|---|---|---|---|
| 1 | `ATRI-MyDearMoments-.exe` | adata | 4508160 | `7564da0b510923c6b48ab0d89de8f272` | 可忽略 | adata/low | - |
| 2 | `red_cherishJF1.0机翻.exe` | Enigma | 8686080 | `91397f422d056b076f5a64de4ef8df7e` | PASS | Enigma/high | - |
| 3 | `red_cherishJF1.0机翻.exe` | Enigma | 8686080 | `91397f422d056b076f5a64de4ef8df7e` | PASS | Enigma/high | - |
| 4 | `SPIRAL_cn.exe` | Enigma | 1609728 | `69242bf0f98b8b31d75ce2ecca11168a` | PASS | Enigma/high | - |
| 5 | `月彼SSR汉化补丁.exe` | Enigma（新变体） | 74818240 | `c53aaa8807fc025cd19e76c5200d36f1` | BLOCKED | Enigma/high | .jdc83ns |
| 6 | `月彼SSR汉化补丁.exe` | Enigma（新变体） | 74818240 | `c53aaa8807fc025cd19e76c5200d36f1` | BLOCKED | Enigma/high | .jdc83ns |
| 7 | `近月少女的礼仪2.1_v1.1.exe` | adata | 6819840 | `6e79aa1937964ed6c4a858c2ca176b7a` | 可忽略 | adata/low | - |
| 8 | `近月少女的礼仪2.2_v1.1.exe` | adata | 107632329 | `3262da6237c04126d45b95fa489431b9` | 可忽略 | adata/low | - |
| 9 | `乙女理論とその後の周辺_chs.exe` | Enigma | 56730624 | `22532998efbb76742e5dcbab8eef3c03` | PASS | Enigma/high | - |
| 10 | `少女理论及其之后的周边_FV_v1.0.exe` | adata | 51579735 | `43b17d9890df6c7924ca38009d9fbccb` | 可忽略 | adata/low | - |
| 11 | `少女理论及其周边_v1.0.exe` | adata | 93339414 | `30c81fcc225252f94d1a50fcec6713b9` | 可忽略 | adata/low | - |
| 12 | `近月少女的礼仪_v1.21.exe` | adata | 7522619 | `a689a815aab2516d221bdd4e4b8e50ce` | 可忽略 | adata/low | - |
| 13 | `近月少女的礼仪2_FV_v1.0.exe` | adata | 96115645 | `38755e8235735847376b8cfbd8050537` | 可忽略 | adata/low | - |
| 14 | `近月少女的礼仪2_FV_v1.0.exe` | adata | 96115645 | `38755e8235735847376b8cfbd8050537` | 可忽略 | adata/low | - |
| 15 | `RANCE4CN.EXE` | Enigma | 13302004 | `592091f179ed18c465bd291affd07ac5` | 可忽略 | Enigma/high | - |
| 16 | `protect.exe` | UPX | 629368 | `33681f77f0ba9bad810a0d6f9fd1e1d5` | 可忽略 | UPX/high | - |
| 17 | `protect.exe` | UPX | 629376 | `89b5b17695d5dbbe521a99b6b0548f28` | 可忽略 | UPX/high | - |
| 18 | `protect.exe` | UPX | 632320 | `b4e9572c5372976c30a2d02aa279015d` | 可忽略 | UPX/high | - |
| 19 | `protect.exe` | UPX | 632344 | `f6ee059534355d4b1af289d367408353` | 可忽略 | UPX/high | - |
| 20 | `protect.exe` | UPX | 637728 | `9d7d8a0ae95ae43266f85a7c41738c26` | 可忽略 | UPX/high | - |
| 21 | `AdvHD.exe` | MPRESS | 552448 | `568c37ed25456e765273b40409c7dc25` | 可忽略 | MPRESS/medium | - |
| 22 | `protect.exe` | UPX | 637400 | `b45c088597f35133ed7b11fcfae38ceb` | 可忽略 | UPX/high | - |
| 23 | `银色遥远V5（简体中文大陆专用）.exe` | VMProtect | 54674944 | `4dd5127ad2209f034cc534a158de3274` | BLOCKED | VMProtect/high | - |
| 24 | `银色遥远V5（简体中文大陆专用）.exe` | VMProtect | 54674944 | `4dd5127ad2209f034cc534a158de3274` | BLOCKED | VMProtect/high | - |
| 25 | `kamikimi_ex_chs.exe` | Enigma(+adata) | 5072896 | `1da60a3f18f9402f82605182ee5221fd` | 可忽略 | Enigma/high | - |
| 26 | `神様のような君へ Extended Edition.exe` | adata | 4671488 | `b9111c710756b6e0f0b1d14c0bf985a8` | 可忽略 | adata/low | - |
| 27 | `kamikimi_ex_chs.exe` | Enigma(+adata) | 5072896 | `1da60a3f18f9402f82605182ee5221fd` | 可忽略 | Enigma/high | - |
| 28 | `kakehana_CrackGPT3.5机翻1.3.exe` | Enigma | 9421312 | `4090cd625df7249fc7c31a63c4b553f3` | PASS | Enigma/high | - |
| 29 | `kakehana_CrackGPT3.5机翻1.3.exe` | Enigma | 9421312 | `4090cd625df7249fc7c31a63c4b553f3` | PASS | Enigma/high | - |
| 30 | `在月之彼岸邂逅.exe` | Enigma | 95618560 | `b480325de1e6b9217cea6916ba93ad84` | PASS | Enigma/high | - |
| 31 | `在月之彼岸邂逅.exe` | Enigma | 95618560 | `b480325de1e6b9217cea6916ba93ad84` | PASS | Enigma/high | - |
| 32 | `EnvSetting.exe` | adata | 3874304 | `2cf3596f787d6e30e4a910a4c9f37169` | 可忽略 | adata/low | - |
| 33 | `幼女汽水.exe` | Enigma(+adata) | 7016448 | `f7083c656c6d12d876aae5d22277c640` | PASS | Enigma/high | - |
| 34 | `幼女汽水.exe` | Enigma(+adata) | 7016448 | `dc188d1d7cf8f0b1c8e86fd57c401029` | PASS | Enigma/high | - |
| 35 | `haison2_ai.exe` | Enigma | 1801728 | `39d90b8a6fcb9cc3b61119c01c712a7e` | 可忽略 | Enigma/high | - |
| 36 | `haison2_ai.exe` | Enigma | 1801728 | `39d90b8a6fcb9cc3b61119c01c712a7e` | 可忽略 | Enigma/high | - |
| 37 | `amakatsu.exe` | adata | 4816896 | `f7a3ce68115462fa3820ad3e6e426d34` | 可忽略 | adata/low | - |
| 38 | `星相町观光科.exe` | Enigma | 21815296 | `4a73815358330a0c864f64716f368c48` | PASS | Enigma/high | - |
| 39 | `星相町观光科.exe` | Enigma | 21815296 | `4a73815358330a0c864f64716f368c48` | PASS | Enigma/high | - |
| 40 | `SaDisticBlooD_chs.0110.exe` | VMProtect | 13355520 | `06eb01f61844cb64af4ff7a988e948ee` | 待定 | VMProtect/high | - |
| 41 | `SaDisticBlooD_chs.0110.exe` | VMProtect | 13355520 | `06eb01f61844cb64af4ff7a988e948ee` | 待定 | VMProtect/high | - |

分级汇总：**阻塞 VGEmu 启动 0；阻塞中文 18 行 / 10 组** ＝ 已解 PASS **12 行 / 7 组** ＋ 未解 BLOCKED **4 行 / 2 组**（月彼SSR×2、银色遥远V5×2）＋ 待定 **2 行 / 1 组**（SaDisticBlooD_chs×2）；**可忽略 23 行**（adata 11 + UPX 6 + MPRESS 1 + 空 EVB 壳 4 + RANCE4 1）。

分组：PASS 7 组 = SPIRAL_cn、乙女理論_chs、在月之彼岸邂逅、幼女汽水、星相町观光科、red_cherishJF1.0机翻、kakehana_CrackGPT3.5机翻1.3；BLOCKED 2 组 = 月彼SSR汉化补丁、银色遥远V5；待定 1 组 = SaDisticBlooD_chs.0110。

## 3. 41 行之外新发现（Enigma 新变体）

| 样本 | md5 | 大小(B) | 分级/结果 | compat_scan v1.1.0 |
|---|---|---:|---|---|
| `秋色恋華.exe` | `ae0f7369542d089cf8a5403b938ac7fa` | 59658240 | 阻塞中文 / 未解（BLOCKED）；① evbunpack：EVB filesystem magic not found（非 EVB）② 受控运行副本：直接运行缺 DLL（0xC0000135）→ 用 work/ep_aki_game（目录联接原 data，只读使用）运行成功存活；8s 后用自研 work/memdump_run.py 读进程内存 dump 330 区域/94.6MB（work/ep_aki/dump2/）→ 语义评分扫描未发现明文中文句（最高分命中均为随机错配/系统 UI 字符串“折叠所有组”/用户名）；③ 结论：新变体 EP(7.x) 运行期数据未在 8s 内明文驻留或已加密；需 OEP 级脱壳/更长运行+交互。原版 game/cvns.exe（495,616B）可正常作为 CMVS 对照；VGEmu cmvs probe=85 start=OK（已有） | Enigma/high TAGGANT@.data |
| `AdvHD_虜ノ雫gpt.exe` | `c33ba1b2e93a560502a7a9147facec5f` | 3693056 | 阻塞中文 / 未解（BLOCKED）；compat_scan 原清单未命中（随机节名 .???），本轮 prot_probe 新指纹识别；这是虜ノ雫的 GPT 汉化版 exe（旁有 lua5.1.dll、*.arc）；未做进一步动态；下一步同月彼SSR | Enigma/high TAGGANT@.??? |

## 4. Enigma 新变体指纹（compat_scan v1.1.0）与 TAGGANT 命中

规则（按顺序，见 `tools/compat_scan.py` `classify_packer`）：

1. 经典: 节名 .enigma1/.enigma2/.enigma -> Enigma (high)
2. 新变体/TAGGANT: 某节起始 4 字节为 'TAGG' 且节内前 32KB 含 'Enigma Protector'/'enigmaprotector'/'TAGGANT' -> Enigma Protector(新变体/TAGGANT) (high)
3. 新变体/结构: 空名节 >=3 且最大节熵 >=7.5 且存在 loader 节（随机字母数字 .xxxxx 或标点 .???）-> Enigma Protector(新变体/随机节名，结构判定疑似) (medium)

TAGGANT 命中 15 个文件（13 个不同 md5；含 2 个 SSR 副本、2 个秋色恋華副本）：

| 样本 | 路径 | md5 | 大小(B) | TAGGANT 节 | 节数 | v1.0.0 | v1.1.0 | prot9 分级 |
|---|---|---|---:|---|---:|---|---|---|
| `月彼SSR汉化补丁.exe` | `D:/SiglusEngine/月彼SSR汉化补丁.exe` | `c53aaa8807fc025cd19e76c5200d36f1` | 74818240 | `.jdc83ns` | 10 | Enigma/medium | Enigma/high | blocked |
| `月彼SSR汉化补丁.exe` | `D:/SiglusEngine/补丁/月の彼方で逢いましょうSSR（免认证汉化补丁）/月彼SSR汉化补丁.exe` | `c53aaa8807fc025cd19e76c5200d36f1` | 74818240 | `.jdc83ns` | 10 | Enigma/medium | Enigma/high | blocked |
| `liptrip.exe` | `D:/dgg/liptrip.exe` | `027d61b5d03a4d0812278dde55e1eb33` | 3123456 | `.data` | 9 | none/none | Enigma/high | 未分级（R10 仅指纹） |
| `startup.exe` | `D:/dgg/startup.exe` | `89eb6a9f4c46b6fde34ff7b020dc7366` | 32040704 | `.data` | 11 | none/none | Enigma/high | 未分级（R10 仅指纹） |
| `Rance10.exe` | `D:/ls/兰斯全集/Rance10_CN/Rance10.exe` | `4adf126e5281ead2020665768749fb46` | 4003864 | `.data` | 10 | none/none | Enigma/high | 未分级（R10 仅指纹） |
| `startup.exe` | `D:/ls/兰斯全集/Rance10_CN/startup.exe` | `b9b5b2ae975c4703ded3b039b4bd9504` | 31837208 | `.data` | 11 | none/none | Enigma/high | 未分级（R10 仅指纹） |
| `Rance10.exe` | `D:/ls/兰斯全集/Rance10_CN/补丁/原版备份/Rance10.exe` | `d359de4635ddffc6afe0beab76d02908` | 4003864 | `.data` | 10 | none/none | Enigma/high | 未分级（R10 仅指纹） |
| `AdvHD_虜ノ姉gpt.exe` | `D:/xilie1/[Guilty] 虜ノ姉妹 対応豪華版/AdvHD_虜ノ姉gpt.exe` | `fac168744285d82f0681b46b93cad74a` | 3902976 | `.???` | 8 | none/none | Enigma/high | 未分级（R10 仅指纹） |
| `虜ノ誓_gpt+DLC.exe` | `D:/xilie1/[Guilty] 虜ノ誓/虜ノ誓_gpt+DLC.exe` | `edb80675b312a06b3f0f0c86dc4ea7a0` | 3042304 | `.???` | 8 | none/none | Enigma/high | 未分级（R10 仅指纹） |
| `虜ノ麗～claude-3-5-sonnet.exe` | `D:/xilie1/xx/虜ノ麗～claude-3-5-sonnet.exe` | `5f991be19e5201626547d0f627748ba6` | 4268544 | `.data` | 9 | none/none | Enigma/high | 未分级（R10 仅指纹） |
| `AdvHD_虜ノ歪gpt.exe` | `D:/xilie1/虜ノ歪/AdvHD_虜ノ歪gpt.exe` | `503f2ebccc887e32424587efc8543a88` | 2723328 | `.???` | 8 | none/none | Enigma/high | 未分级（R10 仅指纹） |
| `AdvHD_虜ノ雫gpt.exe` | `D:/xilie1/虜ノ雫/AdvHD_虜ノ雫gpt.exe` | `c33ba1b2e93a560502a7a9147facec5f` | 3693056 | `.???` | 14 | none/none | Enigma/high | blocked（§3） |
| `AdvHD.exe` | `D:/献祭/Nightmare×Sisters/AdvHD.exe` | `5541bbdc4ee8b61e5cb3352a43f99938` | 2973440 | `.data` | 7 | none/none | Enigma/high | 未分级（R10 仅指纹） |
| `秋色恋華.exe` | `E:/新建文件夹 (16)/【PC】色恋華/game/秋色恋華.exe` | `ae0f7369542d089cf8a5403b938ac7fa` | 59658240 | `.data` | 7 | 未扫描 | Enigma/high | blocked（§3） |
| `秋色恋華.exe` | `E:/新建文件夹 (16)/【PC】色恋華/翻译补丁/秋色恋華.exe` | `ae0f7369542d089cf8a5403b938ac7fa` | 59658240 | `.data` | 7 | 未扫描 | Enigma/high | blocked（§3） |

说明：11 个原 `none` 的新命中均在汉化/GPT 版 exe 或 `startup.exe`/`liptrip.exe` 等旁置启动器上，TAGGANT 证书含 `Enigma Protector`/`Enigma Protector CA`，与月彼SSR/秋色恋華/AdvHD_虜ノ雫gpt 同一指纹；R10 只做识别，分级/是否阻塞中文未逐条评估。`秋色恋華.exe` 仅存在于 E:（定向扫描 `E:/新建文件夹 (16)/【PC】色恋華`：9 EXE / 2 protected，game 与 翻译补丁 各 1 个、同 md5）。

## 5. 兼容运行时路由样本矩阵（compat9 J-08，R9）

| 样本 | 实测 PE | 规则结论（route） | 现实结论 | 优先级 |
|---|---|---|---|---|
| `SHIROKURO.exe` | PE32+ x86-64 (0x8664), 672,256 B, 7 sections | BLOCKED_UNITY_IL2CPP (priority 3) | 超范围；只做资产/文本离线工具 | 不做 |
| `Aokana.exe` | PE32 x86 (0x014c), 637,952 B, 6 sections | COMPAT_X86_32 (priority 1) | PARTIAL：Unity Mono/D3D11 未实现；仅理论路径 | P3 备用 |
| `AokanaEXTRA2.exe` | PE32 x86 (0x014c) | COMPAT_X86_32 (priority 1) | PARTIAL：同 Aokana.exe | P3 备用 |
| `Sakura Gamer.exe` | PE32 x86 (0x014c), 386,048 B, 8 sections | COMPAT_X86_32 (priority 1); --engine renpy -> NATIVE_ENGINE (priority 0) | 原生 renpy 引擎优先；兼容层仅备用 | P0 原生 |
| `cmvs64.exe` | PE32+ x86-64 (0x8664), 1,192,448 B, 7 sections | COMPAT_X64_LATER (priority 2); --engine cmvs -> NATIVE_ENGINE (priority 0) | 原生 cmvs 引擎已覆盖（无需兼容层） | P0 原生 |
| `cmvs32.exe` | PE32 x86 (0x014c), 1,737,216 B, 5 sections | COMPAT_X86_32 (priority 1); --engine cmvs -> NATIVE_ENGINE (priority 0) | 原生 cmvs 引擎覆盖；兼容层备用 | P0 原生 |
| `zsyncmake.exe` | PE32 x86, 2011, 119 imports / 4 DLLs; sha256 bb9c90f996a54a6c697f41a7897eb924e90e18a07746b612bcb5e034892f260f | COMPAT_X86_32 (priority 1) | PASS 实跑：-V / 空输入 / .zsync 生成 byte-identical；11,839,282 insns，~30-37 M insn/s；x86_selftest 22/0 | P1 已验证 |
| `SPIRAL_cn.exe` | PE32 x86 protected (Enigma) | BLOCKED_PROTECTED / run_pe32 NOT_RUNNABLE_CLASS | 不经解释器执行；走原生 QLIE 引擎数据路径 / 离线 EVB 解包 | 阻断 |
| `kamikimi_ex_chs.exe` | PE32 x86 protected (Enigma + .adata) | BLOCKED_PROTECTED / run_pe32 NOT_RUNNABLE_CLASS | 不经解释器执行；走原生 krkr 引擎数据路径 | 阻断 |

- 规则顺序：原生引擎（P0）→ 32 位 x86 兼容运行时（P1）→ x64 未来（P2）→ 保护壳/CLR/IL2CPP/16 位/32 位 D3D12 阻断（P3）。
- 受保护样本（SPIRAL_cn、kamikimi_ex_chs）被 loader 明确拒载（NOT_RUNNABLE_CLASS）；兼容运行时只跑未保护的 32 位 exe（zsyncmake.exe 为唯一端到端 PASS 样本）。

## 6. 自测 / 回归状态（2026-12-23）

- `py -3 tools/compat_scan.py --selftest` → `fixtures_total=18 passed=18 failed=0 real_ok=3 real_skip=0`，`SELFTEST_RC=0`。18 个合成 fixture：经典壳节名 8（Enigma/VMProtect/UPX×2/MPRESS/adata/Themida/ASPack）+ Enigma 新变体 5（TAGGANT×3：`.???`/`.data`/`.jdc83ns`；结构 medium×2：`.jdc83ns`/`.???`）+ 负例 5（明文 PE、空名低熵+随机节、空名高熵无 loader/无 TAGGANT、高熵 `.data`、非 Enigma 厂商 TAGGANT）。3 个本机真实样本可选核对：AdvHD_虜ノ雫gpt.exe、秋色恋華.exe、月彼SSR汉化补丁.exe → Enigma/high。
- `py -3 tools/engine_detect.py --selftest --quiet` → `families_total=98 tested=97 passed=97 failed=0 markerless=1 markers=342 negative_empty_ok=True`，`SELFTEST_RC=0`（与 R9 基线一致；`engine_detect.py` 未改动）。
- `py -3 tools/compat_scan.py D:/ --key-dlls` → 305 EXE / 305 PE ok / protected 52 / known_check 16/16 PASS（见 §1）。

## 7. 复现命令

```bash
py -3 tools/compat_scan.py --selftest
py -3 tools/compat_scan.py D:/ --max-depth 5 --key-dlls \
    --out-json G:/VGEmuTmp/r10/R10-19/compat_scan_r10.json \
    --out-md   G:/VGEmuTmp/r10/R10-19/protected_readonly_r10.md
py -3 tools/compat_scan.py "E:/新建文件夹 (16)/【PC】色恋華" --max-depth 3 \
    --out-json G:/VGEmuTmp/r10/R10-19/compat_scan_aki.json
py -3 tools/engine_detect.py --selftest --quiet
```

## 8. 许可 / 合规

- 本目录文件：自研整理，纯元数据/哈希/结构摘要；无第三方代码、无 GPL/AGPL/LGPL/MPL 源码、无游戏数据或二进制。
- prot9 证据工具（`protect_probe.py`、`unpack_evb_all.py`、`work/unpack_mpress.py` 等）为自研只读分析，留在 `G:/VGEmuTmp/prot9/`，不入库；`evbunpack`(Apache-2.0) 为独立工具不拷入仓库；`unicorn`(GPL-2.0) 仅独立分析解释器不链入。

