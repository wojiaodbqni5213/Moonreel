# Moonreel iOS 外壳

支持 iPad / iPhone（`TARGETED_DEVICE_FAMILY=1,2`），未签名 IPA 由 GitHub Actions `macos-15` / Codemagic 云端构建，
再用 iLoader / AltStore / Sideloadly 免费 Apple ID 自签安装。

## 结构

```
ios/
  project.yml            XcodeGen 工程描述（直接编译 ../core 的 C++17 core；R8 起 excludes 排除 .inc/.md/.txt 等非运行资源，见「打包与 Info.plist」）
  Moonreel/
    MoonreelApp.swift       App 入口（启动面包屑 / 旧统计迁移 / 前后台生命周期日志 / 浅色外观）
    LibraryView.swift    游戏库：扫描 / 导入 ZIP（fileImporter + onOpenURL）/ 启动 / 详情页补丁清单与每游戏外置辅助（引擎中文标签含 14 个既有引擎 + 第七轮 yuris/renpy/haison）
    SettingsView.swift   中文设置界面（外置辅助：主音量 / 文字速度辅助 / 默认启动模式 / 画质 / 显示缩放与滤镜后处理 / 编码与字体文件全局兜底 / 触屏手势 / 诊断入口）
    DiagnosticsView.swift 诊断与日志：App/构建/设备环境、Metal 渲染后端、外置设置与统计摘要、最近启动与引擎面包屑、导出 VGLog 报告（ShareLink）
    PlayStats.swift      本地游玩统计：累计时长/次数/近 30 天/每日趋势/今日/连续天数（UserDefaults，不写游戏目录）
    AppSettings.swift    外置设置键、枚举与读取（@AppStorage + UserDefaults；外置仅作辅助，游戏内设置优先；每游戏/全局编码与字体文件、显示滤镜与后处理、触控、音量键、字体文件存储与启动前环境变量通道）
    Log.swift            轻量日志 vgemu.log（2 MB 轮转）+ 启动面包屑 + 诊断报告导出
    ChineseError.swift   core / 系统英文错误 → 中文映射
    GameScreen.swift     CADisplayLink 驱动 core 步进、Metal 画面、互斥触屏手势 + 硬件键盘/安全区浮层 + 音频暂停恢复协调
    TouchControls.swift  R8：硬件键盘 → 游戏输入动作映射、触控手感参数、虚拟指针光标浮层
    VirtualMouse.swift   虚拟鼠标面板（触控板加速度/灵敏度 / 轻点=左键 / 左键 / 右键 / 滚轮 / 功能键，按钮 ≥44pt，横竖屏自适应）
    MetalRenderer.swift  RGBA8 帧 → MTLTexture → 滤镜/缩放/超分（nearest/bilinear/bicubic/Lanczos3/sharp-bilinear/FSR1）→ 可选后处理 → letterbox 全屏四边形（viewportRect 与触摸映射共用）
    MetalFilterSettings.swift R8：显示滤镜/后处理外置键与枚举（vgemu.setting.scaleFilter 等；缺省等同旧行为）
    RenderMetrics.swift  R8：渲染性能/功耗可观测模块（帧时间/FPS/掉帧/纹理上传/帧差/空闲节流/中文调试浮层；独立新文件，尚未接入 GameScreen/MetalRenderer）
    AudioOutput.swift    AVAudioEngine + AVAudioSourceNode + 环形缓冲（容量 2s，积压上限 ≤0.25s）+ PCM 转换/会话/中断/路由/前后台 + 外置总输出增益（只衰减）
    AudioPCM.swift       R8：PCM 声道整理（mono/stereo/>2）+ AVAudioConverter 流式重采样（int16 → float32 立体声）
    AudioSession.swift   R8：AVAudioSession 类别/激活/低延迟 IO 缓冲、中断与路由变化解析（中文描述）
    AudioVolumePolicy.swift R8：每游戏附加音量/静音只读键（只衰减，不写 AppSettings）
    VideoOutput.swift    R8：视频输出原型（AVPlayer / AVSampleBufferDisplayLayer；独立新文件，尚未接入 CoreBridge/GameScreen）
    ImportSupport.swift  R8：导入支撑库（security-scoped bookmark、iCloud 分块暂存、外部补丁/字体 overlay 数据层，只写 App 文档目录）
    LayeredImport.swift  分层导入 7z/zip/rar/tar/gz/xz（R8：先分块暂存本地临时目录再整理移入游戏库，不写源目录）
    CoreBridge.h/.mm     Swift ↔ core 的 ObjC++ 桥接（VGGameSession / VGScanLibrary / VGImportArchive；17 个引擎分支；R8：只读消费 vgemu_config.json / game_config env）
    GlyphRaster.h/.mm    CoreText 字形光栅（R8：统一单字形光栅 + 显式 CJK 回退链 + 外置 TTF/OTF/TTC 注册 + 线程安全字形缓存）
    Moonreel-Bridging-Header.h
.github/workflows/ios-ipa.yml   macOS runner 构建 unsigned IPA 并上传 artifact
```

> XcodeGen 的 `sources: - path: Moonreel` 自动包含目录下新增的 `.swift`/`.mm` 文件，无需修改 `project.yml`；`Moonreel/` 只放代码，文档/文本/`.inc` 由 `excludes` 排除，不会进入 `.app`。

## 构建

- 云端：把仓库推到 GitHub，Actions 里手动运行 **iOS unsigned IPA**（或 push 触发），
  下载 artifact `Moonreel-unsigned-ipa`，用 iLoader 自签安装到 iPad。
- 本地（需 macOS + Xcode）：`brew install xcodegen && cd ios && xcodegen generate`，
  然后 `open Moonreel.xcodeproj` 或用 workflow 里的 `xcodebuild` 命令。
- 出包后核对（第八轮打包清理）：`ls ios/build/dd/Build/Products/Release-iphoneos/Moonreel.app` 根目录不应出现 `.inc` / `.md` / `.txt`；
  `grep -c 'cn_sjis_map.inc' ios/Moonreel.xcodeproj/project.pbxproj` 应为 0（详见下文「打包与 Info.plist」）。

## 使用

1. 在「文件」App 里把游戏压缩包（zip，例如 ハピメア 的打包）分享到 Moonreel，或在 App 内点「+」选择 zip。
2. App 调用 core 的 `import_archive` 解压到 `Documents/Library/<包名>` 并识别引擎（CMVS 指纹）。
3. 点游戏条目进入画面（触屏手势互斥）：
   - 点按 = 左键（action 0，12pt 位移容错、抬手处再校正指针防漏触）；
   - 长按约 0.5 秒不动 = 右键 / 取消菜单（action 1 + 6）；
   - 拖动 = 只移动指针（可在设置中可选开启「拖动时按住左键」，默认关闭）；
   - 垂直滑动（快速） = 滚轮（action 2/3，翻页 / 推进）；水平滑动 = 菜单 / 取消；
   - 双指按住 = 保持右键（全部抬起后释放）；
   - 右上角：设置齿轮 + 虚拟鼠标开关；右下角「⋯」= 右键；左上角「×」= 关闭并返回游戏库；
     所有浮层按钮点击区 ≥ 44×44pt，浮层挂在安全区布局层上避让刘海与 Home 指示条（画面层全屏渲染）。
4. 工具栏「设置」齿轮（游戏画面右上角也有齿轮，可在游戏内即时调整）：
   - 主音量（外置总增益 0–100% + 静音，只衰减/静音不放大，实时作用于 `AudioOutput`）；
   - 文字速度 / 自动推进（外置辅助，默认关闭，跟随游戏内设置）；
   - 默认启动模式（汉化优先 / 原版日文，仅作默认值，可被单游戏卡片菜单覆盖）；
   - 画质（高 / 标准 / 低，映射到 MTKView drawable 分辨率缩放与 CADisplayLink 帧率上限，默认标准）；
   - **外置设置仅作辅助，游戏内设置优先。**
   - 「诊断 → 诊断与日志」（侧栏、iPhone 工具栏或设置页也可进入）：查看 App 版本/构建、最近启动与引擎面包屑、每游戏外置辅助记录；一键生成诊断报告并通过系统分享面板导出 VGLog 文本（`Documents/Diagnostics/vgemu-diagnostics-*.txt`，保留最近 6 份）。
5. 游戏库（第六轮）：分区含「全部游戏 / 未开始 / 最近游玩 / 我的收藏 / 统计概览」，筛选含「全部 / 未开始 / 有汉化 / 原版 / 有补丁」；排序默认「最近游玩」（按最近成功启动时间，另可选最近添加/名称/引擎）。**「未开始」/ 统计以成功启动的会话为准，启动失败不计入次数。**
6. 游戏详情页：
   - 「游玩记录与外置编码状态」：上次游玩、累计时长、累计游玩次数、近 30 天次数、当前编码辅助状态；
   - 「每游戏外置辅助」：文本编码（跟随游戏 / UTF-8 / GBK / CP932 / Big5 / UTF-16LE）、字体辅助（跟随游戏 / 跟随全局 / MS Gothic / MS Mincho / 中文字体映射）与可选的**外置字体文件**（TTF/OTF/TTC，≤32 MB）。字体文件只复制到 App 文档目录 `Documents/FontAssist/`，**不写入游戏目录**。
   - 启动前（`VGGameSession` 创建与 `startGame` 之前）设置 R6-01 环境变量通道：`VGEMU_TEXT_ENCODING`（仅显式选择编码时）与 `VGEMU_FONT_FILE`（仅有效的字体文件绝对路径），跟随游戏时 unset；字体方案还会按游戏作用于 iOS 字形回退映射（`VGApplyFontSettingsForRoot`）。每次启动写 `game.assist.apply`，退出/失败写 `game.assist.clear`；游戏内/`vgemu_config.json` 显式设置优先、外置仅最低优先级兜底；**当前多数 core 引擎尚未调用 `load_vgemu_config` 消费 env，未接入时仅保留记录，实际生效以引擎接入与 `game.assist.apply` 日志为准**。
7. 统计概览：卡片显示游戏总数、已开始游戏、收藏、已检测补丁、累计时长、累计游玩次数、近 30 天次数与时长；「近 14 天游玩趋势」可用分段开关切换**时长（分钟）/次数**柱状图（自绘 SwiftUI，不依赖 Swift Charts）。判定统计：每游戏保留最近 240 次会话；时长只累计 App 前台时间（DisplayLink 暂停不计），每 15 秒写检查点，异常退出最多丢失约 15 秒；第五轮之前的 `lastPlayedRoot/lastPlayedAt` 首次启动迁移为 1 条历史记录（不虚构其他游戏次数）。
8. 存档/配置写在 `Documents/Library/<游戏>/save/`（system.dat + saveNNN.dat）。

## 第七轮新引擎（Yu-Ris / Ren'Py / Haison）

- 识别：游戏库扫描直接遍历 core `EngineRegistry`，新增注册 `yuris`（Yu-Ris）、`renpy`（Ren'Py）、`haison`（ESCUDE Haison）后卡片自动显示中文/品牌标签「Yu-Ris / Ren'Py / Haison」并带独立配色；筛选、按引擎排序与搜索同步生效，无需改动 `project.yml`（`sources` 自动编译 `../core/src` 与 `../core/include`）。`CoreBridge.mm` 另在探测前 `VGEnsureRound7EnginesRegistered()` 兜底 `EngineRegistry::add`（core 已 `REGISTER_ENGINE` 时跳过，同 id 覆盖更新不重复），core 侧注册尚未补上时 iOS 仍可识别新引擎。
- 桥接：`VGGameSession` 为三个新引擎注入 iOS CoreText 字形光栅（`make_ios_soft_glyph_raster()`，并遵守每游戏字体辅助回退方案）、`set_pointer` 触屏/虚拟鼠标坐标、`input` 左键/右键/滚轮动作与 `exited` 退出检测；`yuris` / `renpy` 在启动后关闭自动点击（`set_auto_click(false)`），`haison` 无该接口不调用；无功能键接口的引擎按现有模式忽略功能键。
- 外置辅助：三个新引擎启动前同样经 `VGApplyGameAssistEnvironment` 注入 `VGEMU_TEXT_ENCODING` / `VGEMU_FONT_FILE`；`vgemu_config.json` 与游戏内显式设置始终优先，App 不写游戏目录。引擎侧消费情况：`yuris_engine.cpp` 已在 `start()` 调 `load_vgemu_config`（编码严格解码，字体路径解析/记录，iOS 字体文件未注册 CoreText）；`renpy` / `haison` 源码续跑中，消费点待其落盘后核对。**14 个既有引擎尚未接入 `load_vgemu_config`，其外置编码/字体 env 仍仅为记录（PARTIAL）**；详见本地 `G:/VGEmuTmp/ios7/SUMMARY.md`。

## 第八轮（iOS-only，R8）

> 本机为 Windows，无 Xcode/swiftc：以下为源码与静态检查层面的说明，**未在本地编译、未真机验证**；出包（Codemagic `ios-unsigned`）与真机手测由 lead/用户完成。各模块细节与已知限制以 `G:/VGEmuTmp/ios8/SUMMARY_*.md` 为准。

- **Metal 滤镜 / 缩放 / 超分**（`MetalRenderer.swift`、`MetalFilterSettings.swift`）：GPU 缩放滤镜 nearest / bilinear / bicubic(Catmull-Rom) / Lanczos3 / sharp-bilinear / FSR1(EASU+RCAS，参考 MIT 许可的 AMD FidelityFX FSR1 算法自写 MSL)，可选后处理（锐化 / 扫描线 / 暗角 / gamma / 4×4 有序抖动），整数缩放 / letterbox / aspect；外置键 `vgemu.setting.scaleFilter`（0 自动 / 1 最近邻 / 2 双线性 / 3 双三次 / 4 Lanczos3 / 5 锐利双线性 / 6 FSR1）、`fsrSharpness`、`sharpen`、`scanline`、`vignette`、`gamma`、`dither`（设置页可调）。缺省 = 旧行为（最近邻；超分开关开时 FSR1），只影响显示，不改帧数据、不写游戏目录。
- **CoreBridge / game_config**（`CoreBridge.mm/.h`）：`startGame` 前只读 `load_vgemu_config`（`vgemu_config.json` + `VGEMU_TEXT_ENCODING` / `VGEMU_FONT_FILE` env；优先级：游戏内/引擎显式 > json 显式字段 > env > 自动检测）；外置字体经 `game_config_resolve_font` 解析后交给 CoreText 字形层（`set_ios_font_file_path`）；非法配置/严格解码失败输出中文诊断并中止启动；`game_config_set_log_sink` 把 core 配置日志转到 NSLog（`[vgemu_config]`）；另向 Swift 提供只读快照 `VGInspectGameConfig` 与严格解码接口。各引擎消费情况以 `SUMMARY_bridge.md` 为准（`generic` 兜底引擎未接 `load_vgemu_config`）。
- **外置辅助设置**（`AppSettings.swift`、`AssistBridge.mm`、`SettingsView.swift`）：全局兜底编码（`vgemu.setting.defaultEncoding`）与外置字体文件（`vgemu.setting.defaultFontFile`）、每游戏编码/字体方案/字体文件、显示滤镜与后处理、触控与音频键；外置字体仅接受合法 TTF/OTF/TTC（魔数校验、≤32 MB），只复制到 `Documents/FontAssist/`，不写游戏目录；单游戏 > 全局兜底 > 跟随游戏，游戏内/`vgemu_config.json` 始终优先，外置只作最低优先级兜底。
- **字形光栅**（`GlyphRaster.h/.mm`）：CoreText 统一单字形光栅（关闭亚像素定位）+ 显式 CJK 回退链（Hiragino Sans / 苹方-简 / 宋体 / 黑体 / 系统 ja、zh-Hans / Apple Symbols 等）、外置 TTF/OTF/TTC 进程级注册（多 face）、按 generation 的字体链与字形位图缓存、递归互斥锁保证线程安全。
- **输入与游戏画面**（`GameScreen.swift`、`TouchControls.swift`、`VirtualMouse.swift`）：硬件键盘映射（Enter/空格=左键、Esc/Delete=右键、方向键=指针、PageUp/Home 与 PageDown/End=滚轮、F1–F12 功能键、Tab 开关虚拟鼠标；Command/Control 组合键不做游戏输入）、虚拟鼠标触控板加速度/灵敏度/轻点=左键/光标浮层、UIKit 真实 `safeAreaInsets` 避让、切后台/回前台与音频暂停恢复协调。
- **音频输出**（`AudioOutput.swift`、`AudioPCM.swift`、`AudioSession.swift`、`AudioVolumePolicy.swift`）：int16 任意声道/采样率 PCM → float32 立体声（AVAudioConverter 流式重采样）→ 环形缓冲（积压上限 0.25 s）；`.playback` 会话与低延迟 IO 缓冲；中断（来电等）、路由变化（耳机/蓝牙）、媒体服务重置、前后台切换自动暂停/恢复/重建并写入 `vgemu.log`（`audio.*`）；增益平滑；每游戏附加衰减/静音只读键（`vgemu.game.audio.volumePercent.<root>`、`vgemu.game.audio.muted.<root>`，只衰减不放大）。
- **导入与分层数据**（`LayeredImport.swift`、`ImportSupport.swift`）：security-scoped bookmark 持久化与失效重建、iCloud 占位文件分块暂存本地临时目录、7z/zip/rar/tar/gz/xz 分层解压；外部补丁/字体 overlay 数据层只写 App 文档目录 `OverlayAssist/`，不写原游戏目录。
- **库 / 统计 / 诊断 / 文案 / 应用壳**（`LibraryView.swift`、`DiagnosticsView.swift`、`PlayStats.swift`、`ChineseError.swift`、`MoonreelApp.swift`、`Log.swift`）：诊断页补充设备环境、Metal 渲染后端、外置设置摘要、游玩统计摘要与中文文案；统计含每日趋势/今日/连续天数；错误中文化补充系统域错误码；启动日志含版本/构建/设备/外置快照与前后台生命周期。
- **性能可观测（独立模块，待接线）**（`RenderMetrics.swift`）：`VGRenderMetrics`（帧间隔 / FPS / 掉帧 / 步进耗时 / 纹理上传字节 / GPU 耗时 / 帧复用命中率 / 内存估算）、`VGFrameDiffDetector` 帧差检测、`VGIdleThrottler` 空闲节流、`VGPerfOverlayModel` 中文调试浮层。**当前未被 `GameScreen`/`MetalRenderer` 引用**，集成片段见 `G:/VGEmuTmp/ios8/SUMMARY_perf.md`。
- **视频输出（原型，待接线）**（`VideoOutput.swift`）：MP4/MOV（H.264/HEVC/MPEG-4 Part 2）走 `AVPlayer`/`AVPlayerLayer`；core 软解的 OGV(Theora) 等帧注入走 `AVSampleBufferDisplayLayer`；WMV3/MPEG-1/2/AVI/MKV/WebM 等 iOS 无原生解码器，建议外部转码 MP4（不引入 FFmpeg）。**当前未被 CoreBridge/GameScreen 引用**，为静态设计原型，未编译未真机验证。
- **打包清理**（`project.yml`）：见下节「打包与 Info.plist」。

## 打包与 Info.plist（第八轮 R8-IOS-3）

XcodeGen 按扩展名决定构建阶段（`FileType.defaultFileTypes` / `SourceGenerator.getDefaultBuildPhase`）：`.swift/.m/.mm/.c/.cpp` 等 → Sources，`.h/.hpp/.ipp/.def` → Headers，**未知扩展名（`.inc/.md/.txt/.am` 等）默认归入 Copy Bundle Resources 并被平铺拷进 `Moonreel.app` 根目录**，无扩展名文件（`LICENSE`/`COPYING`）不进入任何构建阶段。`project.yml` 的 `sources` 因此为各路径补充 `excludes`（相对各 `path` 的 glob；XcodeGen 使用 Bash v4 globstar，`**` 匹配任意层含 0 层）：

- `Moonreel/`：防御性排除 `**/*.md`、`**/*.txt`、`**/*.inc`（该目录只放代码；`Moonreel/Info.plist` 由 XcodeGen 生成并自动不进 Resources）。
- `../core/src`：排除 `**/*.inc`（5 个仅编译期被 `#include` 的只读表：`cn_sjis_map`、`cvns_map`、`krkr_natives`、`krkr_tlg`、`tjs2_builtins`，合计 675,037 字节 ≈ 659 KiB）与 `**/*.md`、`**/*.txt`。
- `../core/include`：防御性排除 `**/*.inc`、`**/*.md`、`**/*.txt`。
- `../core/third_party`：在既有 `unrar/*.cpp|*.def|*.rc`、`**/Makefile.am`、`edge264/src/*.c` 之外，新增 `**/*.md`、`**/*.txt`（`ymfm/README.md`、`ymfm/GeneralInfo.md`、`ymfm/UPSTREAM.txt`、`edge264/LICENSE_BSD.txt`，合计 23,130 字节 ≈ 23 KiB）、`**/*.inc`、`**/*.am`，以及无扩展名的 `**/LICENSE`、`**/LICENSE.*`、`**/COPYING`、`**/COPYING.*`。`ymfm/ymfm_fm.ipp` 由 XcodeGen 归入 Headers 阶段（不进 bundle），不排除，Headers 输入与第七轮一致。
- 排除只影响 Xcode 工程成员关系，文件仍保留在仓库：clang 按 `#include "..."` 相对路径从磁盘读取（`ps2a_vm.cpp`、`krkr_host.cpp`、`tjs2_vm.cpp`、`ymfm_*.cpp` 与对应 `.inc/.ipp` 同目录），不依赖工程引用。运行期资源仅剩 `Info.plist`、`PkgInfo`、内嵌 `Frameworks/PLzmaSDK-Dynamic.framework` 与 SwiftPM 资源包 `PLzmaSDK_PLzmaSDK.bundle`（`PrivacyInfo.xcprivacy`）。
- 依据：第七轮 IPA（`G:/VGEmuTmp/lead/VGEmu-unsigned.r7.ipa`）`.app` 根目录实测多出 9 个文件（上述 5 个 `.inc` + 4 个 `.md/.txt`）；清理后这些文件不再进入 bundle。
- 本地验证（Windows，无需 macOS）：`py -3 G:/VGEmuTmp/ios8/validate_packaging.py` —— 按 XcodeGen 源码规则模拟 `sources/excludes`，基线模型预测与 r7 IPA 实测 9/9 一致；清理后 Copy Bundle Resources = 0；Sources(278)/Headers(232) 编译输入集合与基线完全一致；所有 `#include "*.inc|*.ipp"` 文件均在磁盘。macOS 上复核：`cd ios && xcodegen generate` 后 `Moonreel.xcodeproj/project.pbxproj` 中不应再出现 `cn_sjis_map.inc` / `*.md` 的 PBXBuildFile；构建后 `ls Moonreel.app` 无 `.inc/.md/.txt`。
- `Info.plist`：`ios/Moonreel/Info.plist` 不入库（`.gitignore` 已忽略），由 `xcodegen generate` 按 `project.yml` 的 `info.properties` 生成。第七轮 IPA 内实测：`CFBundleIdentifier=com.moonreel.app`、`CFBundleName=Moonreel`、`CFBundleDisplayName=Moonreel`、`CFBundleShortVersionString=0.1.0`、`CFBundleVersion=1`、`MinimumOSVersion=16.0`、`CFBundleDevelopmentRegion=zh-Hans`、`CFBundleLocalizations=[zh-Hans]`、`UIRequiredDeviceCapabilities=[arm64]`、`UIDeviceFamily=[1,2]`、`UIRequiresFullScreen=true`、`UIFileSharingEnabled=true`、`LSSupportsOpeningDocumentsInPlace=true`。本轮在 `info.properties` 显式写出 `CFBundleName: Moonreel`（与默认 `$(PRODUCT_NAME)` 结果一致），并保持 `deploymentTarget.iOS = 16.0`、Release iphoneos 默认 arm64。

## 与桌面 core 的差异

- 非 Windows 平台 `fsutil.cpp` 用 POSIX 文件接口；`zip.cpp` / `ps2a_vm.cpp` 的 CP932/GBK → UTF-8 转换改用系统 `iconv`
  （iOS/macOS 自带 libiconv，CP932 失败时回退 SHIFT_JIS / CP936）。
- 音频由 core 每步固定产出 706 帧 @44100Hz（16.009ms），`GameController` 用 CADisplayLink 累计时间按 16.009ms 步进，
  `AudioOutput` 的 2 秒环形缓冲吸收渲染/解码尖峰。

## 注意

- 本工程在 Windows 上只写了源码与工程描述，**尚未在 macOS 上实际编译过**；首次云端构建可能需要根据 Xcode 版本微调
  （例如 Swift 并发检查、XcodeGen 版本、`project.yml` 的 settings）。
- 第八轮（iOS-only）同样只在 Windows 上做了 Python 静态检查（`py -3 G:/VGEmuTmp/ios8/static_check.py`）与打包模型验证（`py -3 G:/VGEmuTmp/ios8/validate_packaging.py`），**未本地编译、未真机验证**；新增 Swift 文件由 `sources: - path: Moonreel` 自动收录，无需改 `project.yml`。
- 出包后（macOS/CI）核对 `Moonreel.app` 根目录：应只有 `Moonreel`、`Info.plist`、`PkgInfo`、`Frameworks/PLzmaSDK-Dynamic.framework/` 与 `PLzmaSDK_PLzmaSDK.bundle/`，不应再有 `.inc` / `.md` / `.txt`。
- 首次进入游戏时会加载 `start.ps3` 并打开 CPZ 包，1.8G 游戏数据放在沙盒内需要几秒；如遇卡顿可观察控制台日志。

## R11-24 iOS 编译预检（tools/ios_preflight.py）

R10 首次在真实 macOS 工具链（Codemagic）上编译时暴露了 5 个「Windows 桌面构建发现不了」的错误（`accff24`/`646fd1f`/`ebdeab6`/`b27964d` + audio 链接框架）。本地 `G:/VGEmuTmp/ios8/static_check.py` 只查词法/符号，挡不住这些；R11 起居中到 `tools/ios_preflight.py`（纯 Python 标准库，Windows/macOS/Linux 均可跑，<2s），已作为 `.github/workflows/ios-ipa.yml` 与 `codemagic.yaml` 在 `xcodegen generate` **之前**的必跑步骤（失败即中止，不浪费 macOS 分钟数）：

| 检查 | 拦截的 R10 编译坑 |
|---|---|
| `swift_optional_binding` | `if let s = localizedString(...)`：函数已声明返回非 Optional `String`（`accff24` MetadataSources.swift）→ 改为先 `let s = ...` 再判断 |
| `osx_only_pthread_jit` | `pthread_jit_write_protect[_supported]_np` 在 iOS 不可用；`(TARGET_OS_IPHONE \|\| TARGET_OS_OSX)` 在 iOS 也为真（`646fd1f`）→ 必须 `#if TARGET_OS_OSX && !TARGET_OS_SIMULATOR` 或仅在其内定义的宏（`VG_HAVE_APPLE_JIT`）内使用 |
| `condition_scope` | 在 `#if/#ifdef` 块内（或某个分支内）声明的局部变量在 `#endif` 之后 / 兄弟分支被使用但未在外层声明（`ebdeab6` `jit_ok`；同型：`#if` 分支里声明的 `ok` 在 `#else` 分支使用）→ 声明移到 `#if` 之前，或各分支都声明 |
| `apple_icache` | `__builtin___clear_cache`/`__clear_cache` 在 Apple/非 Windows 分支会编入 iOS（`b27964d`）→ `#if defined(__APPLE__)` 用 `sys_icache_invalidate` + `#include <libkern/OSCacheControl.h>`，仅 `#else` 非 Apple 保留 clear_cache；`sys_icache_invalidate` 缺 `libkern/OSCacheControl.h` 也报 FAIL |
| `link_frameworks` | core C/C++ 使用 ExtAudioFile/AudioConverter（AudioToolbox）、CF*（CoreFoundation）、iconv → `ios/project.yml` 的 `OTHER_LDFLAGS` 必须有 `-framework AudioToolbox -framework CoreFoundation` / `-liconv`（仅 `_WIN32` 等非 iOS 分支里的调用不计） |
| `project_ios_excludes` | `project.yml` 必须保留 `advhd_lua.cpp`、`lua53/**`、`unrar/*.cpp`、`**/*.inc` / `**/*.md` / `**/*.txt` / `**/*.am`、`edge264/src/*.c` 等 excludes |
| `ci_wiring` | `ios-ipa.yml` 与 `codemagic.yaml` 必须在 `xcodegen generate` 前调用 `tools/ios_preflight.py`、打包后调用 `tools/release_ipa.py` |
| `swift_silgen_pthread_jit`（WARN） | Swift `@_silgen_name("pthread_jit_write_protect_...")` 会把 `_pthread_jit_write_protect_supported_np` 写进 N_UNDF 导入表（设备不导出即 dyld 闪退）→ 改用 `dlsym(RTLD_DEFAULT, ...)`（R11-05 已修 `CompatRuntimeView.swift`）；命中只 WARN 不阻塞 |

```bash
py -3 tools/ios_preflight.py                    # 仓库扫描（退出码 0=PASS，1=FAIL，--strict 把 WARN 也当失败）
py -3 tools/ios_preflight.py --selftest         # 14 项离线正/负 fixture（R10 的 5 个错 + 2 个变体 + 缺 include + 错误链接/ excludes / CI 接线 / swizzle WARN）
```

复核（证据 `G:/VGEmuTmp/r11/R11-24/`）：`--selftest` **14/14 PASS**；`r10_replay.log` 用 `git show <commit>^/<commit>` 把 R10 的历史错误版本（`accff24^`、`646fd1f^`、`ebdeab6^`、`b27964d^`、无 AudioToolbox 的 `project.yml`）喂给预检，全部 `rc=1` 并命中对应规则；R10 IPA 实编成功的最终写法（a64_jit.c / compat_runtime.c / MetadataSources.swift / project.yml）作为正样例全部 PASS。当前工作树扫描 **PASS=8 FAIL=0 WARN=0 → VERDICT=PASS**（R11-05 改为 `dlsym` 后 `swift_silgen_pthread_jit` 也已是 PASS；只有把旧版 `@_silgen_name` 写法放回去才会 WARN）。发布流程（GHA → 排队自动回退 Codemagic → `tools/release_ipa.py` 审计归档）见仓库根 `RELEASE.md`。

## R12-04 / R12-05 预检 3 条新规则（tools/ios_preflight.py v1.1.0）与版本号

R11 首次用 `c58a87d` 修掉的 3 个 Swift 编译错（Codemagic `cm_r11_buildstep.log`）已固化为 C09–C11（总 11 项检查，`--selftest` **27 项**）：

| 检查 | 拦截的 R11 编译坑 | 正确写法 |
|---|---|---|
| `swift_objc_with_error_selector` | ObjC 头 `- (ret)xxxWithError:(Out *)out`（Out 非 `NSError`）导入为 Swift `xxxWithError(_:)`；写 `xxx(withError: &err)` → `has no member 'xxx'`（`GameScreen.swift` `decodeNextFrame(withError:)`） | `sv.decodeNextFrameWithError(&errOut)`（`CoreBridge.h` `-decodeNextFrameWithError:`）；`initWithPath:error:`（NSError**）是 `throws`，不受此规则影响 |
| `swift_urlrequest_setvalue` | `URLRequest` 没有 `setValue(_:forKey:)`（`SaveSyncBackends.swift` `request.setValue(value, forKey: key)` → `incorrect argument label in call`） | `request.setValue(value, forHTTPHeaderField: key)`；`addValue(_:forHTTPHeaderField:)` 同理 |
| `vt_ios17_availability` | `kVTVideoDecoderSpecification_*` 仅 iOS 17.0+（`WebMVideoPlayer.swift` 字典字面量直接引用 → `only available in iOS 17.0 or newer`） | `if #available(iOS 17.0, *) { decoderSpec[kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder] = true }`（低版本用默认解码器选择） |

当前工作树扫描 **PASS=11 FAIL=0 WARN=0 → VERDICT=PASS**，证据 `G:/VGEmuTmp/r12/R12-04/`（`selftest_ios_preflight.log` 27/27、`ios_preflight.{json,txt}`）。

版本号（R12-05）：`ios/project.yml` `CFBundleShortVersionString = 0.2.0`、`CFBundleVersion = 2`（R7–R11 为 `0.1.0` / build `1`；下文「第七轮 IPA 内实测 `0.1.0` / `1`」为历史记录）。下一个出包的 IPA Info.plist 应为 `0.2.0(2)`。`info.properties` 中 R12-19 的 `NSLocalNetworkUsageDescription` / `NSBonjourServices: [_moonreel._sync._tcp]`（SaveSync LAN）保留不变。符号期望表（`latest = r11`，53 项）与发布流程见 `RELEASE.md`。
