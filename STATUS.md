# 当前进度

**最后更新**：2026-12-15 16:46

## 刚做完
- ✅ **桌面壳原型跑起来了**（`tools/player.py`）：1280×720 窗口、等比 letterbox、
  111 张 PNG 可翻页、BGM 自动循环。不是设计稿，是能跑的代码。

## 已完成
- ✅ cpz 头部 100% 破解（checksum + index MD5 双校验通过），13 个包全能读 header
- ✅ `.mai` = PNG，图像管线不用写解码器
- ✅ 从 `cmvs32.exe` 内存 dump 到**解密后的真实目录表**（bg.cpz，173 个文件）→ `out/dir_dump.bin`
- ✅ 从内存实测到真实 Cpz5Secret（24 个值，前 12 个与公开版相同、后 12 个不同）
- ✅ 实测 cmvs[4] = MD5 变体 B 的输出（与内存逐字节一致）

## 卡点（只剩一个）
cpz 索引解密还差最后一步：exe 里 decoder 初始化函数（`0x54D30`）生成的表，
和内存里实际使用的表（`out/table_bg.bin`，已验证是 0..255 的完整排列）对不上。
换 secret、换 MD5 变体、换 key/summand 组合全部试过。

## 参考实现（重要）
- **GARbro** `ArcFormats/Cmvs/`（C#，MIT）—— 主体流程
- **xmoezzz/CMVS-Engine**（C++）—— CPZV6 专用，流程一致但常量是 V6 的，跑 V5 直接崩

## 工具
`tools/cpz_header.py`（头解析，可用）、`cpz_unpack.py`（半通）、`player.py`（原型）
`mem_scan.py` / `dump_mem.py` / `mem_find.py`（内存取证）、`disasm.py`（反汇编）
