# VGEmu iOS 外壳

iPad 专用（`TARGETED_DEVICE_FAMILY=2`，无 iPhone），未签名 IPA 由 GitHub Actions `macos-15` 云端构建，
再用 iLoader / AltStore / Sideloadly 免费 Apple ID 自签安装。

## 结构

```
ios/
  project.yml            XcodeGen 工程描述（直接编译 ../core 的 C++17 core）
  VGEmu/
    VGEmuApp.swift       App 入口
    LibraryView.swift    游戏库：扫描 / 导入 ZIP（fileImporter + onOpenURL）/ 启动
    GameScreen.swift     CADisplayLink 驱动 core 步进、Metal 画面、触摸输入
    MetalRenderer.swift  RGBA8 帧 → MTLTexture → 等比 letterbox 全屏四边形
    Shaders.metal        顶点/片元着色器
    AudioOutput.swift    AVAudioEngine + AVAudioSourceNode + 环形缓冲（2s）
    CoreBridge.h/.mm     Swift ↔ core 的 ObjC++ 桥接（VGGameSession / VGScanLibrary / VGImportArchive）
    GlyphRaster.h/.mm    CoreText 字形光栅（CP932 → Hiragino Sans → alpha 位图）
    VGEmu-Bridging-Header.h
.github/workflows/ios-ipa.yml   macOS runner 构建 unsigned IPA 并上传 artifact
```

## 构建

- 云端：把仓库推到 GitHub，Actions 里手动运行 **iOS unsigned IPA**（或 push 触发），
  下载 artifact `VGEmu-unsigned-ipa`，用 iLoader 自签安装到 iPad。
- 本地（需 macOS + Xcode）：`brew install xcodegen && cd ios && xcodegen generate`，
  然后 `open VGEmu.xcodeproj` 或用 workflow 里的 `xcodebuild` 命令。

## 使用

1. 在「文件」App 里把游戏压缩包（zip，例如 ハピメア 的打包）分享到 VGEmu，或在 App 内点「+」选择 zip。
2. App 调用 core 的 `import_archive` 解压到 `Documents/Library/<包名>` 并识别引擎（CMVS 指纹）。
3. 点游戏条目进入画面：
   - 单指点击/拖动 = 鼠标移动 + 左键（action 0）；点顶部工具栏按钮可直接操作工具栏；
   - 双指触摸 = 右键（action 1 + 6，取消/返回/菜单）；
   - 右下角「⋯」按钮 = 右键（返回/菜单）。
4. 存档/配置写在 `Documents/Library/<游戏>/save/`（system.dat + saveNNN.dat）。

## 与桌面 core 的差异

- 非 Windows 平台 `fsutil.cpp` 用 POSIX 文件接口；`zip.cpp` / `ps2a_vm.cpp` 的 CP932/GBK → UTF-8 转换改用系统 `iconv`
  （iOS/macOS 自带 libiconv，CP932 失败时回退 SHIFT_JIS / CP936）。
- 音频由 core 每步固定产出 706 帧 @44100Hz（16.009ms），`GameController` 用 CADisplayLink 累计时间按 16.009ms 步进，
  `AudioOutput` 的 2 秒环形缓冲吸收渲染/解码尖峰。

## 注意

- 本工程在 Windows 上只写了源码与工程描述，**尚未在 macOS 上实际编译过**；首次云端构建可能需要根据 Xcode 版本微调
  （例如 Swift 并发检查、XcodeGen 版本、`project.yml` 的 settings）。
- 首次进入游戏时会加载 `start.ps3` 并打开 CPZ 包，1.8G 游戏数据放在沙盒内需要几秒；如遇卡顿可观察控制台日志。
