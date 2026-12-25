# Moonreel

iOS galgame 多引擎模拟器（首个引擎：CMVS / ハピメア）。

- `core/`：纯 C++17 核心（CPZ 包、PB3 图像、PS2A 脚本 VM、软件光栅、Ogg 解码、ZIP 导入/游戏库）+ Win32 桌面播放器与测试工具。
- `ios/`：iPad 外壳（SwiftUI + Metal + CoreText 字形 + AVAudioEngine），XcodeGen 工程描述见 `ios/project.yml`。
- `.github/workflows/ios-ipa.yml`：在 GitHub Actions `macos-15` runner 上构建未签名 IPA（artifact：`Moonreel-unsigned-ipa`）。

构建 iOS 未签名 IPA：Actions 里运行 **iOS unsigned IPA**，下载 artifact 后用 iLoader / AltStore / Sideloadly 自签安装。

桌面构建（Windows / w64devkit）：

```bash
export PATH="/g/dev/w64devkit/bin:$PATH"
cd core && make
```

## 引擎覆盖矩阵（R10）

- 检测规则库 `tools/engine_detect.py`：**98 族 / 342 marker**（`py -3 tools/engine_detect.py --selftest` → 97/97 PASS，1 族 declared-only）。只输出检测提示，不注册引擎、不宣称可玩。
- 运行期引擎 **24 个** `REGISTER_ENGINE`（`core/Makefile` SRC；`vgtest engines` = 24）；`system3` 为 probe-only（start 恒 FAIL，可玩走 `sys35`）。
- 家族对齐：23 个家族 `implemented_in_vgemu=true`（`krkr` 家族同时覆盖 `krkr`/`krkrz`，`cmvs` 家族覆盖 `cmvs`+`cvns`，`system-nnn` → `blackcyc`，`softpal` → `pac`，`system3` → probe-only `system3`；`generic` 为兜底无家族）。
- 状态口径：**PASS** 10（代表游戏桌面 harness 主流程已跑通、自测通过）；**PARTIAL** 14（可启动或部分流程，核心流程未闭合）；**BLOCKED** 0。
- 机读输出与缺口报告：`py -3 tools/engine_coverage.py --json coverage.json --check`（schema `vgemu.engine_coverage/1`，含 24 引擎矩阵 + 已检测未实现 / 已实现 PARTIAL 缺口）。

| 引擎 id | 核心能力 | 状态 | 代表游戏 | 证据路径（相对 G:/VGEmuTmp/） |
|---|---|---|---|---|
| `advhd` | ARC/overlay（zh-CN .lng/NameTable/PTF 字体）、WS2 V1–V3、PNAP、CCST 只读、CASTOFF 映射、VGADV1 存档、桌面 Lua 5.3.6 宿主（14/14 加载） | **PARTIAL** | 献祭 Nightmare×Sisters；有少女唱响的爱之恋曲（changxiang） | `advhd9/SUMMARY.md`；`verify9/logs/advhd_lua_script.log`；`verify7/advhd_flow1700.log`；`verify7/report.md` |
| `artemis` | PF6/PF8 归档、.ast Lua 表解析、文本/背景/立绘/存读档/设置/画廊、MP4 与 ASF/WMV（Win MF）视频 | **PASS** | 虜ノ鎖；虜ノ旋律；世界末日陨落之星（PC） | `existing9/SUMMARY.md`；`existing9/logs/r9_art_pc_wmv.log`；`existing9/logs/r9_reg_art_mei.log`；`verify7/report.md` |
| `bgi` | ARC20/HVL/DSC、BSI 多语言表、BCS 场景 VM、BP/._bp 解释器、BW/Ogg 音频、OTF 字形、3 槽存档 | **PARTIAL** | D:/dgg（liptrip）；riptrip_01 | `verify9/logs/harness_bgi_bptest.log`；`verify9/logs/harness_bgi_enc.log`；`lead/bgi9_dgg.log`；`verify7/report.md` |
| `blackcyc` | xtx Shift-JIS 配置、GTB/GPK→DWQ PNG/JPEG/BMP、VTB/VPK Ogg 语音、标题合成+标题 BGM、自测 10/10 | **PARTIAL** | SaDistic BlooD（D:/狂之血） | `verify9/logs/harness_blackcyc_selftest.log`；`extra9/SUMMARY.md`；`lead/round9_changelog.md` |
| `cmvs` | CPZ/CPZ5、PB3 图像、PS2A 脚本 VM、CVNS 场景、CMV6 视频+Ogg 音轨、中文借字表、存读档 | **PARTIAL** | ハピメア／FD；天津罪；青鸟 | `verify7/report.md`；`existing9/SUMMARY.md`；`existing9/logs/r9_reg_hap.log`；`existing9/logs/r9_cmv3_xilian.log` |
| `cs2` | KIF 归档、HG-3/HF-3 图像、CatScene 解释器子集、BGM/SE/PCM 语音混音（Ogg/WAV） | **PASS** | いきなりあなたに恋している／突然之间发现我已恋上你 | `existing9/SUMMARY.md`；`existing9/logs/r9_cs2_audio_3000.log` |
| `generic` | 未识别目录兜底：图片幻灯片、MP4/OGV 视频、文本分页、Ogg BGM；game_config 严格编码 | **PASS** | generic_smoke；未识别目录（probe≤20） | `existing9/SUMMARY.md`；`core/tests/generic_smoke/text/story.txt` |
| `haison` | ESC-ARC2 归档、EVB overlay、GBK/CP932 脚本（线性字节码扫描）、标题扫光、BGM/语音 | **PASS** | 廃村少女 ～妖し惑ひの籠の郷～；廃村少女［弐］ | `verify9/logs/harness_haison_selftest.log`；`verify7/report.md`；`extra9/SUMMARY.md` |
| `krkr` | XP3+补丁挂载、TJS2 宿主（C++）、KAG/ks、EVB/CHS 汉化、GDI 字形、Ogg Vorbis/Opus、软件光栅 | **PARTIAL** | 献给神明般的你EX；冥契のルペルカリア；甘神様の恋祭；星相町观光科 | `verify9/logs/harness_tjs2_synth_selftest.log`；`lead/krkr9_offer.log`；`lead/krkr9_lupe.log`；`lead/round9_changelog.md`；`verify7/report.md` |
| `krkrz` | XP3 Hxv4/CxdecV2 解密、KAG 解扰、PSB .txt.scn 场景、背景/立绘/转场/文本、外置字体 | **PASS** | 何度目かのはじめまして（lapla.exe） | `verify7/krkrz_reg240.log`；`verify7/report.md`；`existing9/SUMMARY.md` |
| `leaf` | WA1 Filename 容器、WA2 KCAP v2+LZSS、MES.BIN/LSCR 文本解码（CP932/GBK）、标题+正文文本屏 | **PARTIAL** | 白色相簿（WA1）；白色相簿2（WA2） | `verify9/logs/harness_leaf_wa1_selftest.log`；`verify9/logs/harness_leaf_wa2_selftest.log`；`extra9/SUMMARY.md` |
| `moonstone` | DATA$TOP 归档解析（5 包 15,592 条，sig/偏移校验）、PNG/Ogg/WAV 透传、Shift-JIS/GBK 脚本 harvest（199,215+172,534 行）、1280x720 信息页；probe=100；11/11 自测；脚本 VM 未做，.mts 未观测 | **PARTIAL** | 那一天，去往何方（D:/那一天，去往何方） | `r10/R10-11/SUMMARY.md` |
| `ons` | NSA(arc/arc1..9) 读取、0.txt/nscript.dat 等脚本解码、NScripter 子集 VM、系统菜单/3 槽存读档/设置、BGM OGG | **PASS** | 突然之间发现我已恋上你；罚抄 | `existing9/SUMMARY.md`；`existing9/logs/r9_ons_ui2.log`；`existing9/shots/r9_ons_loaded.png` |
| `pac` | PAC/Sv20 脚本、TEXT 解码（CP932/GBK）、PS2A VM 运行、PNAP/图像、按钮、BGM/SE/PCM 音频、补丁覆盖层 | **PARTIAL** | 白刃闪耀的恋之旋律；红月摇曳的恋之星火 | `verify7/report.md`；`verify7/pac_white_click.log`；`verify9/logs/harness_pac_selftest.log`；`verify9/logs/pac_bairen_8f.log` |
| `qlie` | FilePackVer3.0/3.1 解包/解密/1PC/覆盖层、ABMP 静态合成、ImoScript 文本轨道、Ogg 语音、VGQL1 存档、31/31 自测 | **PARTIAL** | 近月少女的礼仪（近月1）；SPIRAL!!；乙女理論とその周辺 | `verify9/logs/harness_qlie_selftest.log`；`qlie9/SUMMARY.md`；`lead/round9_changelog.md` |
| `renpy` | RPA-2/3 归档、RPYC v2 惰性 AST、脚本子集 VM（Say/Translate/Scene/Show/Menu/If 等）、软件渲染、PCM 音频、VGRP1 存读档、画廊、转场 | **PASS** | Sakura Gamer（内置中文） | `verify9/logs/harness_renpy_selftest.log`；`verify7/report.md`；`verify7/renpy_body_zh.log` |
| `siglus` | Scene.pck/g00/OVK 语音/NWA/Ogg、OMV Theora 视频、EVB/CHS overlay、聊天/字形、配套音频 | **PASS** | 在月之彼岸邂逅；银色遥远；終のステラ；罚抄_PLUS | `verify7/report.md`；`verify7/siglus_tsuki.log`；`verify7/siglus_ysyy.log` |
| `silkyplus` | FileInfo.xml、7 归档索引/名称去混淆（14,930 条）、条目分类（AKB/Ogg/RIFF）、信息页渲染、8/8 自测 | **PARTIAL** | Fuyukara Kururu（D:/Fuyukara Kururu） | `verify9/logs/harness_silkyplus_selftest.log`；`extra9/SUMMARY.md` |
| `sys35` | ALD/System39 AINI/S380 VM、VSP/PMS/QNT CG、YM2608 FM（ymfm）/PCM 音频、AMUS 渲染 | **PASS** | 兰斯4.1～拯救制药厂！～；Rance4/5D/4.2/6 | `verify7/report.md`；`verify7/sys35_amus_render.log`；`verify7/sys35_r41_stats.txt` |
| `sys4` | AIN/AI2 VM、HLL、AFA 归档、文本/背景/立绘、Rance 系脚本 | **PARTIAL** | Rance01（paced 出标题）；Rance7（正文 25.8M 指令）；Rance10/03/08/09 | `verify7/report.md`；`sys4_7/logs/r7_story.log` |
| `system3` | probe-only 判据：AISYS.EXE/COM、system3.ini [config]+game=、ACG+ADISK+BCG/CCG.DAT、ASLEEP 存档签名；封顶 75 < sys35 93；start() 恒 FAIL 如实报阻塞 | **PARTIAL** | 兰斯4.1；兰斯4.2（D:/ls/兰斯全集；可玩路径走 sys35） | `r10/R10-14/SUMMARY.md` |
| `tanuki` | TArc1.00/1.10 索引 Blowfish 解密、PNG/JPEG、WAV/Ogg、CP932 文本条目、标题+文本最小闭环、11/11 自测 | **PARTIAL** | 少女波子汽水汉化版（D:/少女波子汽水汉化版） | `verify9/logs/harness_tanuki_selftest.log`；`extra9/SUMMARY.md` |
| `tyrano` | Config.tjs、.ks 词法/语法、KAG 子集（jump/call/if/bg/image/ptext/button/wait/macro）、Ogg BGM、game_config | **PARTIAL** | —（D:/E: 无 tyrano 样本；harness_existing tyrano-run） | `existing9/SUMMARY.md`；`existing7/SUMMARY.md`；`verify7/report.md` |
| `yuris` | YPF 归档、YSTB/YSCM/YSCF 解码、scenario 文本轨道+宏走查、背景/BGM Ogg、backlog、VGEMU_SAVEDIR 存档槽、YSMV 动画叠加、42/42 自测 | **PASS** | long1/long2/long3；候鸟的梦；euphoria HD | `verify9/logs/harness_yuris_selftest.log`；`verify7/report.md`；`verify7/yuris_long1.log` |

**已检测未实现（D:/E: 只读扫描，`engine_detect`）**：无；其余 75 族无样本。

**已实现仍 PARTIAL（14）**：`advhd`、`bgi`、`blackcyc`、`cmvs`、`krkr`、`leaf`、`moonstone`、`pac`、`qlie`、`silkyplus`、`sys4`、`system3`、`tanuki`、`tyrano`；逐引擎缺口见 `tools/engine_coverage.py` 的 `gaps` 字段与 `py -3 tools/engine_coverage.py --check` 输出。
