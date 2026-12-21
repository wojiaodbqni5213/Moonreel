# VGEmu iOS 外壳

支持 iPad / iPhone（`TARGETED_DEVICE_FAMILY=1,2`），未签名 IPA 由 GitHub Actions `macos-15` / Codemagic 云端构建，
再用 iLoader / AltStore / Sideloadly 免费 Apple ID 自签安装。

## 结构

```
ios/
  project.yml            XcodeGen 工程描述（直接编译 ../core 的 C++17 core）
  VGEmu/
    VGEmuApp.swift       App 入口
    LibraryView.swift    游戏库：扫描 / 导入 ZIP（fileImporter + onOpenURL）/ 启动 / 详情页补丁清单与每游戏外置辅助（引擎中文标签含 14 个既有引擎 + 第七轮 yuris/renpy/haison）
    SettingsView.swift   中文设置界面（外置辅助：主音量总增益 / 文字速度辅助 / 默认启动模式 / 画质 / 触屏手势 / 诊断入口）
    DiagnosticsView.swift 诊断与日志：App/构建信息、最近启动与引擎面包屑、导出 VGLog 报告（ShareLink）
    PlayStats.swift      本地游玩统计：累计时长/次数/近 30 天/14 天趋势（UserDefaults，不写游戏目录）
    AppSettings.swift    外置设置键、枚举与读取（@AppStorage + UserDefaults；外置仅作辅助，游戏内设置优先；含每游戏编码/字体偏好、字体文件存储与启动前环境变量通道）
    Log.swift            轻量日志 vgemu.log（2 MB 轮转）+ 启动面包屑 + 诊断报告导出
    ChineseError.swift   core / 系统英文错误 → 中文映射
    GameScreen.swift     CADisplayLink 驱动 core 步进、Metal 画面、互斥触屏手势 + 安全区浮层
    VirtualMouse.swift   虚拟鼠标面板（触控板 / 左键 / 右键 / 滚轮 / 功能键，按钮 ≥44pt，横竖屏自适应）
    MetalRenderer.swift  RGBA8 帧 → MTLTexture → 等比 letterbox 全屏四边形（viewportRect 与触摸映射共用）
    AudioOutput.swift    AVAudioEngine + AVAudioSourceNode + 环形缓冲（2s）+ 外置总输出增益（只衰减）
    CoreBridge.h/.mm     Swift ↔ core 的 ObjC++ 桥接（VGGameSession / VGScanLibrary / VGImportArchive；含 Yu-Ris / Ren'Py / Haison 新引擎分支）
    GlyphRaster.h/.mm    CoreText 字形光栅（CP932 → Hiragino Sans → alpha 位图）
    VGEmu-Bridging-Header.h
.github/workflows/ios-ipa.yml   macOS runner 构建 unsigned IPA 并上传 artifact
```

> XcodeGen 的 `sources: - path: VGEmu` 自动包含目录下新增的 `.swift` 文件，无需修改 `project.yml`。

## 构建

- 云端：把仓库推到 GitHub，Actions 里手动运行 **iOS unsigned IPA**（或 push 触发），
  下载 artifact `VGEmu-unsigned-ipa`，用 iLoader 自签安装到 iPad。
- 本地（需 macOS + Xcode）：`brew install xcodegen && cd ios && xcodegen generate`，
  然后 `open VGEmu.xcodeproj` 或用 workflow 里的 `xcodebuild` 命令。

## 使用

1. 在「文件」App 里把游戏压缩包（zip，例如 ハピメア 的打包）分享到 VGEmu，或在 App 内点「+」选择 zip。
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

## 与桌面 core 的差异

- 非 Windows 平台 `fsutil.cpp` 用 POSIX 文件接口；`zip.cpp` / `ps2a_vm.cpp` 的 CP932/GBK → UTF-8 转换改用系统 `iconv`
  （iOS/macOS 自带 libiconv，CP932 失败时回退 SHIFT_JIS / CP936）。
- 音频由 core 每步固定产出 706 帧 @44100Hz（16.009ms），`GameController` 用 CADisplayLink 累计时间按 16.009ms 步进，
  `AudioOutput` 的 2 秒环形缓冲吸收渲染/解码尖峰。

## 注意

- 本工程在 Windows 上只写了源码与工程描述，**尚未在 macOS 上实际编译过**；首次云端构建可能需要根据 Xcode 版本微调
  （例如 Swift 并发检查、XcodeGen 版本、`project.yml` 的 settings）。
- 首次进入游戏时会加载 `start.ps3` 并打开 CPZ 包，1.8G 游戏数据放在沙盒内需要几秒；如遇卡顿可观察控制台日志。
