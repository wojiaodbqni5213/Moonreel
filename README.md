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
