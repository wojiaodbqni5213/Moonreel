# VGEmu iOS 外壳

支持 iPad / iPhone（`TARGETED_DEVICE_FAMILY=1,2`），未签名 IPA 由 GitHub Actions `macos-15` / Codemagic 云端构建，
再用 iLoader / AltStore / Sideloadly 免费 Apple ID 自签安装。

## 结构

```
ios/
  project.yml            XcodeGen 工程描述（直接编译 ../core 的 C++17 core）
  VGEmu/
    VGEmuApp.swift       App 入口
    LibraryView.swift    游戏库：扫描 / 导入 ZIP（fileImporter + onOpenURL）/ 启动 / 详情页补丁清单与每游戏外置辅助
    SettingsView.swift   中文设置界面（外置辅助：主音量总增益 / 文字速度辅助 / 默认启动模式 / 画质 / 触屏手势 / 诊断入口）
    DiagnosticsView.swift 诊断与日志：App/构建信息、最近启动与引擎面包屑、导出 VGLog 报告（ShareLink）
    AppSettings.swift    外置设置键、枚举与读取（@AppStorage + UserDefaults；外置仅作辅助，游戏内设置优先；含每游戏编码/字体偏好）
    Log.swift            轻量日志 vgemu.log（2 MB 轮转）+ 启动面包屑 + 诊断报告导出
    ChineseError.swift   core / 系统英文错误 → 中文映射
    GameScreen.swift     CADisplayLink 驱动 core 步进、Metal 画面、互斥触屏手势 + 安全区浮层
    VirtualMouse.swift   虚拟鼠标面板（触控板 / 左键 / 右键 / 滚轮 / 功能键，按钮 ≥44pt，横竖屏自适应）
    MetalRenderer.swift  RGBA8 帧 → MTLTexture → 等比 letterbox 全屏四边形（viewportRect 与触摸映射共用）
    AudioOutput.swift    AVAudioEngine + AVAudioSourceNode + 环形缓冲（2s）+ 外置总输出增益（只衰减）
    CoreBridge.h/.mm     Swift ↔ core 的 ObjC++ 桥接（VGGameSession / VGScanLibrary / VGImportArchive）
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
   - 「诊断 → 诊断与日志」（侧栏或设置页也可进入）：查看 App 版本/构建、最近启动与引擎面包屑、每游戏外置辅助记录；一键生成诊断报告并通过系统分享面板导出 VGLog 文本（`Documents/Diagnostics/vgemu-diagnostics-*.txt`，保留最近 6 份）。
5. 游戏详情页的「每游戏外置辅助」：文本编码（跟随游戏 / UTF-8 / GBK / CP932 / Big5 / UTF-16LE）与字体辅助（跟随游戏 / 跟随全局 / MS Gothic / MS Mincho / 中文字体映射）。默认跟随游戏，选择只写入 UserDefaults 并记入 VGLog（`game.assist.set`），当前仅记录偏好，不修改游戏文件或覆盖游戏内设置；待后续 core 接入后再生效。
6. 存档/配置写在 `Documents/Library/<游戏>/save/`（system.dat + saveNNN.dat）。

## 与桌面 core 的差异

- 非 Windows 平台 `fsutil.cpp` 用 POSIX 文件接口；`zip.cpp` / `ps2a_vm.cpp` 的 CP932/GBK → UTF-8 转换改用系统 `iconv`
  （iOS/macOS 自带 libiconv，CP932 失败时回退 SHIFT_JIS / CP936）。
- 音频由 core 每步固定产出 706 帧 @44100Hz（16.009ms），`GameController` 用 CADisplayLink 累计时间按 16.009ms 步进，
  `AudioOutput` 的 2 秒环形缓冲吸收渲染/解码尖峰。

## 注意

- 本工程在 Windows 上只写了源码与工程描述，**尚未在 macOS 上实际编译过**；首次云端构建可能需要根据 Xcode 版本微调
  （例如 Swift 并发检查、XcodeGen 版本、`project.yml` 的 settings）。
- 首次进入游戏时会加载 `start.ps3` 并打开 CPZ 包，1.8G 游戏数据放在沙盒内需要几秒；如遇卡顿可观察控制台日志。
