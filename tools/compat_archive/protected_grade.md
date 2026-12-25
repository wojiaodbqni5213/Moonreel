# 受保护 EXE 分级表（41 个：Enigma 19 / VMProtect 4 / UPX 6 / MPRESS 1 / .adata 11）

> 归档：`tools/compat_archive/protected_grade.md`（R10-19 prot-dev 把 R9 prot9 分级表原文入库；只含元数据/哈希/结构摘要，不含游戏数据或二进制。证据脚本与原始 JSON 仍在本地 `G:/VGEmuTmp/prot9/`，不入库。）
> R10-19 复核：`tools/compat_scan.py` v1.1.0 的 TAGGANT 规则已能识别本表 #5/#6 `月彼SSR汉化补丁.exe`（Enigma 新变体，high）与 §二 的 `AdvHD_虜ノ雫gpt.exe`、`秋色恋華.exe`；样本矩阵见 `tools/compat_archive/compat_sample_matrix.md`。

- 生成：2026-12-22（round9 prot-dev，证据目录 `G:/VGEmuTmp/prot9/`）
- 基线清单：`G:/VGEmuTmp/compat7/compat_scan.json`（`protected=true` 的 41 条；逐条复核见 `logs/protected41_full.json`）
- 工具：`prot9/protect_probe.py`（自研只读 PE 解析：节/熵/入口反汇编/导入/资源/TLS/TAGGANT/指纹；不执行、不改原件）
- 分级含义
  - **阻塞 VGEmu 启动**：受保护内容为 VGEmu 启动所必需且无法绕过（本轮 41 条=0）
  - **阻塞中文**：中文数据被锁在受保护 exe 内（或 exe 私有加密容器），VGEmu 原生读盘拿不到中文；分“已解 PASS / 未解 BLOCKED”
  - **可忽略**：保护壳只包启动器/DRM/原版引擎 exe/备份副本；VGEmu 不执行 exe、直接读数据文件，不受影响
  - **待定**：高风险壳（VMProtect/Enigma 新变体）且中文是否在 exe 内/如何在数据层解出尚未定论
- 总览（41 行，重复副本按行计）：**阻塞 VGEmu 启动 0；阻塞中文 18 行 / 10 组** ＝ 已解 PASS **12 行 / 7 组**（SPIRAL_cn、乙女理論_chs、在月之彼岸邂逅、幼女汽水、星相町观光科、red_cherishJF1.0机翻、kakehana_CrackGPT3.5机翻1.3）＋ 未解 BLOCKED **4 行 / 2 组**（月彼SSR、银色遥远V5）＋ 待定 **2 行 / 1 组**（SaDisticBlooD）；**可忽略 23 行**
- 说明：VGEmu 是数据层模拟器，**从不执行游戏 exe**。因此“壳本身”不阻塞 VGEmu 启动，影响落在“中文数据在不在 exe 里”。

## 一、41 行分级表

| # | 路径 | 壳族 | md5 | 结构摘要（protect_probe） | 分级 | 下一步 |
|---|---|---|---|---|---|---|
| 1 | `D:/ATRI/ATRI -My Dear Moments-/ATRI -My Dear Moments-/ATRI-MyDearMoments-.exe` | adata | `7564da0b510923c6b48ab0d89de8f272` | x86 4.51MB；`.adata` 仅 4KB vs/1.5KB raw ent 3.86 常规节；入口 `.text` ent 6.58；imports 314；TLS 否；无 overlay | **可忽略** | `.adata` 非壳（常规编译器节），VGEmu krkr 读 xp3；ATRI 阻塞在 TJS（startup.tjs line2）另案 |
| 2 | `D:/RE：D Cherish!/red_cherishJF1.0机翻.exe` | Enigma | `91397f422d056b076f5a64de4ef8df7e` | x86 8.69MB；`.enigma1/.enigma2`；entry `.text` ent 6.62；imports 0；TLS 是 | **阻塞中文 → 已解 PASS** | evbunpack 得 `patch/{SCRIPT.SRC 5,503,532B; SYSTEM.INI 17,119B; TEXT.DAT 1,592,924B}`；放到游戏目录 `patch/` 即被 VGEmu `pac` 引擎 loose-patch 挂载并解出中文：实测 `build_existing_9/vgtest.exe probe`（最小目录 data.pac/csv.pac/patch.pac+解出 patch）→ `loose patch mounted: patch priority=900`、`sv20: script=5503532B layer=loose-patch:patch entry=0x314 points=9268 textEntries=52368 gbk=52300 cp932=68 decodeFailed=0`（start=FAIL 仅因最小目录缺 PGD 图，非中文数据问题） |
| 3 | `D:/RE：D Cherish!/R：ED Cherish！GPT3.5补丁/red_cherishJF1.0机翻.exe` | Enigma | `91397f422d056b076f5a64de4ef8df7e` | 同 #2（同 md5 备份副本） | **阻塞中文 → 已解 PASS** | 同 #2 |
| 4 | `D:/SPIRAL！！/SPIRAL_cn.exe` | Enigma | `69242bf0f98b8b31d75ce2ecca11168a` | x86 1.61MB；`.text`(1.6KB stub)/`.enigma1`(1.34MB)/`.enigma2`(270KB)；entry `.text` ent 4.15 | **阻塞中文 → 已解 PASS** | evbunpack 解出 217 文件/5.73MB：`scenario/**/*.s` 214 个全部 UTF-16LE BOM 中文（532,644 汉字，含“结束任务/３月３１日…”）；放入游戏目录供 QLIE 引擎（E-01）消费 |
| 5 | `D:/SiglusEngine/月彼SSR汉化补丁.exe` | Enigma（新变体） | `c53aaa8807fc025cd19e76c5200d36f1` | x86 74.82MB；10 节：5 个空名节 ent 7.98–8.00 + `.jdc83ns`(2.04MB) 随机名装载节；TAGGANT=Enigma Protector(CA)；overlay 8384(Authenticode)；TLS；imports 0；资源 155（EFFECT#153 1.18MB 等） | **阻塞中文 / 未解（待定）** | 非 EVB（evbunpack 两模式均报 `EVB filesystem magic not found`）；下一步：OEP 动态脱壳（Enigma 7.x 新变体）或原环境运行观察产物；静态已排除简单 EVB 解包 |
| 6 | `D:/SiglusEngine/补丁/月の彼方で逢いましょうSSR（免认证汉化补丁）/月彼SSR汉化补丁.exe` | Enigma（新变体） | `c53aaa8807fc025cd19e76c5200d36f1` | 同 #5（同 md5 备份） | **阻塞中文 / 未解（待定）** | 同 #5 |
| 7 | `D:/jy/jy2.1/2.1/近月少女的礼仪2.1_v1.1.exe` | adata | `6e79aa1937964ed6c4a858c2ca176b7a` | x86 6.82MB；11 节含 `.adata`(117KB ent 7.54) + `.Silvana`；entry `.adata` idx10；`.text` ent 8.0（原厂加壳）；imports 4；TLS；overlay 4.85MB | **可忽略** | QLIE 引擎自带 `.adata/.Silvana` 原厂壳；VGEmu QLIE 直接读 `data*.pack`（E-01 qlie-dev） |
| 8 | `D:/jy/jy2.2/2.2/近月少女的礼仪2.2_v1.1.exe` | adata | `3262da6237c04126d45b95fa489431b9` | x86 107.6MB；同 #7 结构；overlay 105.66MB | **可忽略** | 同 #7 |
| 9 | `D:/jy/少女1/少女理论及其之后的周边/乙女理論とその後の周辺_chs.exe` | Enigma | `22532998efbb76742e5dcbab8eef3c03` | x86 56.73MB；`.enigma1` raw 54.22MB（EVB 数据）+ `.enigma2` 254KB + `.text` 1.55MB 明文；entry `.itext`；imports 0；TLS | **阻塞中文 → 已解 PASS** | `evbunpack --legacy-fs` 解出 125 文件/51.92MB：84 个 `.s`（scenario/ 69 个，GBK 中文行如“回忆/掏空了夺走了逃走了…”）+35 PNG+`hook.dll`(385KB)+2 dat+1 ogv；文件名 CP932 因工具按 GBK 解码乱码，用 `prot9/fix_legacy_names.py` 还原（エイプリルフール/本編/画像）；放入游戏目录供 QLIE E-01；hook.dll 字体/乱码逻辑待 qlie-dev 评估 |
| 10 | `D:/jy/少女1/少女理论及其之后的周边/少女理论及其之后的周边_FV_v1.0.exe` | adata | `43b17d9890df6c7924ca38009d9fbccb` | x86 51.58MB；`.adata` 117KB；entry `.adata`；overlay 50.08MB | **可忽略** | 同 #7 |
| 11 | `D:/jy/少女2/少女理论及其周边 -Ecole de Paris-/少女理论及其周边_v1.0.exe` | adata | `30c81fcc225252f94d1a50fcec6713b9` | x86 93.34MB；同 #7；overlay 92.40MB | **可忽略** | 同 #7 |
| 12 | `D:/jy/近月1/近月少女的礼仪/近月少女的礼仪_v1.21.exe` | adata | `a689a815aab2516d221bdd4e4b8e50ce` | x86 7.52MB；同 #7；overlay 6.59MB | **可忽略** | 同 #7 |
| 13 | `D:/jy/近月2/近月少女的礼仪2/近月少女的礼仪2_FV_v1.0.exe` | adata | `38755e8235735847376b8cfbd8050537` | x86 96.12MB；同 #7；overlay 94.63MB | **可忽略** | 同 #7 |
| 14 | `D:/jy/近月2/近月少女的礼仪2/补丁/tsuk2FV_cn_1.0/近月少女的礼仪2_FV_v1.0.exe` | adata | `38755e8235735847376b8cfbd8050537` | 同 #13（同 md5 补丁副本） | **可忽略** | 同 #7 |
| 15 | `D:/ls/兰斯全集/Rance4　－教团的遗产－/RANCE4CN.EXE` | Enigma | `592091f179ed18c465bd291affd07ac5` | x86 13.30MB；20 节；entry `.text` ent 6.20；imports 0；TLS；overlay 205,044 | **可忽略** | evbunpack 解出 EVB FS 仅 27 个 DLL（SDL2/SDL2_mixer/SDL2_ttf/libglib 等 mingw 运行时，12MB），无中文数据；VGEmu sys35 已 `start=OK`（probe_round6） |
| 16 | `D:/xilie1/[Guilty] 虜ノ姉妹 対応豪華版/protect.exe` | UPX | `33681f77f0ba9bad810a0d6f9fd1e1d5` | x86 629,368B；UPX0/UPX1/.rsrc；UPX!；entry UPX1 ent 7.93；overlay 302,200（含证书 13KB） | **可忽略** | Guilty 保护/启动 DRM 工具，非引擎；VGEmu artemis/advhd 直接读数据；可选官方 upx -d 独立脱壳（GPL 工具独立使用） |
| 17 | `D:/xilie1/[Guilty] 虜ノ翼 対応豪華版/[Guilty] 虜ノ翼 対応豪華版/protect.exe` | UPX | `89b5b17695d5dbbe521a99b6b0548f28` | 同 #16；overlay 302,208 | **可忽略** | 同 #16 |
| 18 | `D:/xilie1/xx/protect.exe` | UPX | `b4e9572c5372976c30a2d02aa279015d` | 同 #16；overlay 304,640 | **可忽略** | 同 #16 |
| 19 | `D:/xilie1/虏之焰/protect.exe` | UPX | `f6ee059534355d4b1af289d367408353` | 同 #16；overlay 304,664 | **可忽略** | 同 #16 |
| 20 | `D:/xilie1/虜ノ旋律The Motion/protect.exe` | UPX | `9d7d8a0ae95ae43266f85a7c41738c26` | 同 #16；overlay 310,048 | **可忽略** | 同 #16 |
| 21 | `D:/xilie1/虜ノ雫/AdvHD.exe` | MPRESS | `568c37ed25456e765273b40409c7dc25` | x86 552,448B；`.MPRESS1`(vs 1,998,848/raw 543,744 ent 8.0)+`.MPRESS2`(4,608B stub)+`.rsrc`；entry `.MPRESS2` ent 5.61；imports 21（壳占位） | **可忽略**（对 VGEmu）；MPRESS 脱壳 **PARTIAL** | 本轮用 unicorn 模拟 MPRESS stub：完成内联 LZMA 解压 + E8/E9 反过滤 + fixup，得到 2,015,232B 内存镜像 `work/advhd_mpress_dump.bin`（已见 `Script.arc/SysGraphic.arc/…`），停在 IAT 解析（需 PEB/kernel32 导出模拟，入口槽 `[0x5e9258]=0x1e9350` RVA 未重定位）；脚本 `work/unpack_mpress.py`。下一步：补 PEB.Ldr/kernel32 导出或真实调试器 OEP dump；同目录汉化版为 `AdvHD_虜ノ雫gpt.exe`（另行见下） |
| 22 | `D:/xilie1/虜ノ雫/protect.exe` | UPX | `b45c088597f35133ed7b11fcfae38ceb` | 同 #16；overlay 309,720 | **可忽略** | 同 #16 |
| 23 | `D:/ysyy/银色遥远/银色遥远V5（简体中文大陆专用）.exe` | VMProtect | `4dd5127ad2209f034cc534a158de3274` | x86 54.67MB；`.text` 6.21MB ent 6.63 + `.vmp0` 44.07MB ent 7.92 + `.vmp1` 1.76MB ent 7.84 + `.reloc/.rsrc`；entry `.vmp1` ent 7.84；imports 521 保留；TLS；无 overlay | **阻塞中文 / 未解（BLOCKED）** | 静态：原 `.text/.rdata/.data` 明文但无中文数据文件（目录 Scene.pck 22.45MB/Gameexe.dat 19KB 均 2016 原版；补丁目录仅 exe+存档）；evbunpack 负；中文应在 VMP 保护区/虚拟化代码内。下一步：VMProtect 运行时 OEP dump（或沙箱/虚拟机运行后 dump）；代价高。VGEmu siglus 仍可跑原版日文 |
| 24 | `D:/ysyy/银色遥远/补丁/银色遥远V5（简体中文大陆专用）/银色遥远V5（简体中文大陆专用）.exe` | VMProtect | `4dd5127ad2209f034cc534a158de3274` | 同 #23（同 md5 备份） | **阻塞中文 / 未解（BLOCKED）** | 同 #23 |
| 25 | `D:/【PC】献给神明般的你EX/献给神明般的你/kamikimi_ex_chs.exe` | Enigma(+adata) | `1da60a3f18f9402f82605182ee5221fd` | x86 5.07MB；`.enigma1/.enigma2` + `.adata`；entry `.text` ent 6.63；imports 201；TLS | **可忽略** | evbunpack：EVB FS 0 条目（仅壳）；中文数据在目录侧（`kamikimi_ex.chs/`、xp3 等），VGEmu krkr `probe=96 start=OK`（probe_round6） |
| 26 | `D:/【PC】献给神明般的你EX/献给神明般的你/补丁/[220325][1167196][CUBE] … Crack by 2DJGAME/神様のような君へ Extended Edition.exe` | adata | `b9111c710756b6e0f0b1d14c0bf985a8` | x86 4.67MB；`.adata` 仅 80B ent 0.53；entry `.text` ent 6.63；imports 346；TLS | **可忽略** | crack 原版 exe，`.adata` 常规节；VGEmu 不执行 exe |
| 27 | `D:/【PC】献给神明般的你EX/献给神明般的你/补丁/kamikimi_ex_chs/kamikimi_ex_chs.exe` | Enigma(+adata) | `1da60a3f18f9402f82605182ee5221fd` | 同 #25（同 md5 备份） | **可忽略** | 同 #25 |
| 28 | `D:/刹那にかける恋はな/刹那にかける恋はなび/kakehana_CrackGPT3.5机翻1.3.exe` | Enigma | `4090cd625df7249fc7c31a63c4b553f3` | x86 9.42MB；`.enigma1/.enigma2`；entry `.text` ent 6.59；imports 0；TLS | **阻塞中文 → 已解 PASS** | evbunpack 得 `patch/{SCRIPT.SRC 6,316,864B; SYSTEM.INI 17,439B; TEXT.DAT 1,549,779B}`；最小目录 data.pac/csv.pac+kakehana.exe+解出 patch 实测 `vgtest probe` → `loose patch mounted: patch priority=900`、`sv20: script=6316864B layer=loose-patch:patch entry=0x334 points=9949 textEntries=52334 gbk=52271 cp932=63 decodeFailed=0` |
| 29 | `D:/刹那にかける恋はな/刹那にかける恋はなび/dll/kakehana_CrackGPT3.5机翻1.3.exe` | Enigma | `4090cd625df7249fc7c31a63c4b553f3` | 同 #28（同 md5 备份） | **阻塞中文 → 已解 PASS** | 同 #28 |
| 30 | `D:/在月之彼岸邂逅/在月之彼岸邂逅.exe` | Enigma | `b480325de1e6b9217cea6916ba93ad84` | x86 95.62MB；`.enigma1` raw 85.47MB（EVB 数据）+ `.enigma2` 274KB + `.text` 6.95MB 明文；entry `.text` ent 6.64；imports 0；TLS | **阻塞中文 → 已解 PASS** | evbunpack 解出 191 文件/85.33MB：`Scene.chs` 19,874,639B(md5 `031ee2ac92f027ae90e2afbc5bf4bb4b`) + `Gameexe.chs` 33,821B(md5 `b3930f6da768ba797c675ff6c4665b47`) + `g00/*.g01`×189（覆盖原 SE30 25 页 + SE75 164 页）。VGEmu `siglus_engine` 已内建 `.chs/.g01` 覆盖优先级（源码注释即在月 189 页），把解出文件放游戏目录即中文 |
| 31 | `D:/在月之彼岸邂逅/补丁/月の彼方で逢いましょう（免认证汉化补丁）(1)/在月之彼岸邂逅.exe` | Enigma | `b480325de1e6b9217cea6916ba93ad84` | 同 #30（同 md5 备份） | **阻塞中文 → 已解 PASS** | 同 #30 |
| 32 | `D:/少女波子汽水汉化版/EnvSetting.exe` | adata | `2cf3596f787d6e30e4a910a4c9f37169` | x86 3.87MB；`.adata` 864B ent 4.99 常规节；entry `.text` ent 6.63；imports 664；无 TLS | **可忽略** | 环境设置工具（非引擎本体）；VGEmu 不需要 |
| 33 | `D:/少女波子汽水汉化版/幼女汽水.exe` | Enigma(+adata) | `f7083c656c6d12d876aae5d22277c640` | x86 7.02MB；`.enigma1` raw 2.58MB（EVB 数据）+ `.enigma2` 307KB + `.text` 3.01MB 明文；entry `.text` ent 6.57；imports 0；TLS | **阻塞中文 → 已解 PASS** | evbunpack 解出 `datascn.tac/*.bcs` 18 个/2,453,811B，GBK 明文中文 **476,282 汉字**（如“共通部分开头…提到横跨东西直奔市中心的列车…”）；放游戏目录供 VGEmu haison/原引擎读取 |
| 34 | `D:/少女波子汽水汉化版/补丁/汉化补丁/幼女汽水.exe` | Enigma(+adata) | `dc188d1d7cf8f0b1c8e86fd57c401029` | 同 #33 结构（与主副本 **md5 不同**） | **阻塞中文 → 已解 PASS** | evbunpack 解出 18 bcs/2,453,442B、476,246 汉字（与 #33 仅部分文件不同，如 02commonB.bcs） |
| 35 | `D:/廃村少女 弐DL版/haison2_ai.exe` | Enigma | `39d90b8a6fcb9cc3b61119c01c712a7e` | x86 1.80MB；`.enigma1/.enigma2`；entry `.text` ent 6.63；imports 201；TLS | **可忽略** | evbunpack：EVB FS 0 条目；汉化逻辑在旁置 `haison2_ai.dll`(13,859,634B)+`haison2_chs.dll`(38,400B)+数据文件；VGEmu haison 引擎可读数据（exe 壳不影响） |
| 36 | `D:/廃村少女 弐DL版/廃村少女［弐］ ～陰り誘う秘姫の匣～AI翻译补丁/haison2_ai.exe` | Enigma | `39d90b8a6fcb9cc3b61119c01c712a7e` | 同 #35（同 md5 备份） | **可忽略** | 同 #35 |
| 37 | `D:/星相町观光科/amakatsu.exe` | adata | `f7a3ce68115462fa3820ad3e6e426d34` | x86 4.82MB；`.adata` 仅 80B ent 0.53 常规节；entry `.text` ent 6.64；imports 349 | **可忽略** | 常规 krkr exe；VGEmu krkr 已 start=OK |
| 38 | `D:/星相町观光科/星相町观光科.exe` | Enigma | `4a73815358330a0c864f64716f368c48` | x86 21.82MB；`.enigma1/.enigma2` + `.adata`；entry `.text` ent 6.64；imports 0；TLS | **阻塞中文 → 已解 PASS** | evbunpack 解出 EVB FS 单文件 `data.xp3` **16,605,277B**(md5 `37519d6334baec376fe39da0d1e50da0`，原版 data.xp3 仅 319,039B)；zlib 流内解出 UTF-8 中文（“对本次译制的支持”“星湘町观光科”）。实测：把解出 data.xp3 放临时目录（+原 scenario.xp3/plugin/amakatsu.cf）用 `build_krkr9/vgtest.exe probe` → `best=krkr probe=92 start=OK step1=frame 1280x720`。下一步：游戏目录以解出 data.xp3 替换原版即中文（副本验证，不改原目录） |
| 39 | `D:/星相町观光科/补丁/汉化补丁/星相町观光科.exe` | Enigma | `4a73815358330a0c864f64716f368c48` | 同 #38（同 md5 备份） | **阻塞中文 → 已解 PASS** | 同 #38 |
| 40 | `D:/狂之血/SaDistic BlooD/SaDisticBlooD_chs.0110.exe` | VMProtect | `06eb01f61844cb64af4ff7a988e948ee` | x86 13.36MB；9 节：`.vmp0` 103KB、`.vmp1` 9.47MB、`.vmp2` 1.94MB、`.replace` 64KB、`.rsrc`；entry `.vmp2` ent 7.71；imports 325；无 TLS | **待定 / 阻塞中文（未解）** | 静态：中文不在明文 exe；目录数据文件 `dwq/*.gpk`(bg0/ev0/sc0/ta0 等)、`spt/*.spt` 等 mtime 均为 2021-01-11（汉化补丁替换），另加 `Berylium.ttf`(77KB)；`spt/SDB_S01.spt` 1.86MB、`SDB_backscript.spt` 105KB 为加密/自定义格式，CJK 不能直读；`spt/charaname.xtx` 仍 Shift-JIS 日文。未从 VMP exe 解出数据；下一步：配合 extra-engines-dev `blackcyc_engine` 解析 `.spt/.gpk` 解密（VMP 只保护引擎逻辑/或密钥） |
| 41 | `D:/狂之血/SaDistic BlooD/补丁/汉化补丁/SaDisticBlooD_chs.0110.exe` | VMProtect | `06eb01f61844cb64af4ff7a988e948ee` | 同 #40（同 md5 备份） | **待定 / 阻塞中文（未解）** | 同 #40 |

## 二、41 条之外新发现/顺带分析的受保护 EXE（不进 41 计数）

| 路径 | 壳 | md5 | 结构 | 分级 | 结论 |
|---|---|---|---|---|---|
| `E:/新建文件夹 (16)/【PC】色恋華/翻译补丁/秋色恋華.exe`（=游戏目录内同名） | Enigma Protector **新变体** | `ae0f7369542d089cf8a5403b938ac7fa`（sha256 `a01c0e61…4747`） | x86 59.66MB；7 节：5 个空名高熵节(7.99/7.79/7.83/6.75/7.98)+`.rsrc`+`.data`(含 `TAGG` Taggant: `Enigma Protector CA`/`Enigma Protector0`/`Tg…` + 导入表字符串 `mog.dll/kernel32/DDRAW.DINPUT…`，2.22MB ent 7.98)；entry rva 0xa96a18（空名节 idx5，ent 7.98，首字节 `c4 de b8…` 为数据非代码）；imports 0 | **阻塞中文 / 未解（BLOCKED）** | ① evbunpack：`EVB filesystem magic not found`（非 EVB）② 受控运行副本：直接运行缺 DLL（0xC0000135）→ 用 work/ep_aki_game（目录联接原 data，只读使用）运行成功存活；8s 后用自研 `work/memdump_run.py` 读进程内存 dump 330 区域/94.6MB（`work/ep_aki/dump2/`）→ 语义评分扫描未发现明文中文句（最高分命中均为随机错配/系统 UI 字符串“折叠所有组”/用户名）；③ 结论：新变体 EP(7.x) 运行期数据未在 8s 内明文驻留或已加密；需 OEP 级脱壳/更长运行+交互。原版 `game/cvns.exe`（495,616B）可正常作为 CMVS 对照；VGEmu cmvs probe=85 start=OK（已有） |
| `D:/xilie1/虜ノ雫/AdvHD_虜ノ雫gpt.exe` | Enigma Protector **新变体** | `c33ba1b2e93a560502a7a9147facec5f` | x86 3.69MB；14 节：空名高熵节 + `.rsrc` + `.???`(1.88MB) 随机名装载节；`TAGG` Taggant=Enigma Protector；entry `.???` ent 7.98 | **阻塞中文 / 未解（BLOCKED）** | compat_scan 原清单未命中（随机节名 `.???`），本轮 prot_probe 新指纹识别；这是虜ノ雫的 GPT 汉化版 exe（旁有 `lua5.1.dll`、`*.arc`）；未做进一步动态；下一步同月彼SSR |

## 三、结论与下一步建议（按壳族）

1. **Enigma 家族实测分三类**（probe 指纹 `Enigma` / `Enigma-new` 由 `protect_probe.py` 给出）：
   - **EVB 型（.enigma1 为 EVB 虚拟文件系统）**：10 类样本（含重复副本 15 个文件）全部用 `evbunpack`（Apache-2.0，独立工具，未拷源码进仓库；依赖 pefile+aplib 装于 `refs/pylibs`）成功解出：在月之彼岸邂逅（+备份）、幼女汽水（2 个不同 md5 副本）、乙女理論_chs、SPIRAL_cn、red_cherishJF1.0机翻（+备份）、kakehana_CrackGPT3.5机翻1.3（+备份）、星相町观光科（+备份）、RANCE4CN、kamikimi_ex_chs（+备份，空 FS）、haison2_ai（+备份，空 FS）。
   - **Enigma Protector 新变体（空名节+TAGGANT+随机 loader 节，非 EVB）**：月彼SSR汉化补丁（2 副本）、秋色恋華、AdvHD_虜ノ雫gpt —— 未解，阻塞。
   - **经典 Enigma EVB（改档补丁型）**：red_cherish / kakehana 的 EVB 内 `patch/{SCRIPT.SRC,SYSTEM.INI,TEXT.DAT}` 已解出；VGEmu `pac` 引擎 loose-patch + Sv20/TEXT.DAT 解码器（`pac_sv20_decrypt`）实测解出 52,300 / 52,271 条 GBK 中文（decodeFailed=0），PASS。
2. **VMProtect（4）**：银色遥远V5（2 副本）阻塞中文；SaDisticBlooD_chs（2 副本）汉化数据在数据文件层、格式加密待 blackcyc_engine；VMP 本轮只做只读结构，无脱壳。
3. **UPX（6）**：Guilty 系 `protect.exe` 均为 DRM/保护启动器，不阻塞 VGEmu；可用官方 UPX 独立脱壳验证（未做，非必需）。
4. **MPRESS（1）**：虜ノ雫 AdvHD.exe；unicorn 模拟已得解压镜像 dump（PARTIAL），IAT 重建未完成。
5. **.adata（11）**：全部为常规节或 QLIE 原厂 `.adata/.Silvana` 壳节，全部可忽略；不阻塞 VGEmu。
6. 全部 41 条中 **没有一条阻塞 VGEmu 启动**；对 VGEmu 有实际影响的是“中文数据在受保护 exe 内部/私有容器”的 18 行（10 组去重）：其中 12 行（7 组：SPIRAL_cn、乙女理論_chs、在月之彼岸邂逅、幼女汽水、星相町观光科、red_cherish、kakehana）已解出中文/脚本/资源并可被 VGEmu 对应引擎消费（PASS）；4 行（2 组：月彼SSR、银色遥远V5——完全未解）为 BLOCKED；2 行（1 组 SaDisticBlooD）待定。

## 四、许可记录

- `protect_probe.py`、`fix_legacy_names.py`、`work/unpack_mpress.py`、`work/memdump_run.py`、`unpack_evb_all.py`：本轮自研，仅放 `G:/VGEmuTmp/prot9/`，不入库。
- `refs/evbunpack`（github.com/mos9527/evbunpack，**Apache-2.0**，保留 LICENSE/README 原文；未拷入 VGEmu 仓库）；依赖 `pefile`（MIT）、`aplib`（Python 移植，原 aPLib 算法来自 Jørgen Ibsen；pyPI 包 aplib 许可见 `refs/pylibs/aplib-0.8.dist-info`）。
- `refs/pylibs/unicorn`（GPL-2.0）仅作独立本地分析解释器，不链入 VGEmu、不入库。
- 未使用任何 GPL/AGPL/LGPL/MPL 源码拷贝；官方 UPX 未下载未使用；未修改仓库源码、未 commit/push。
