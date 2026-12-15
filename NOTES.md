# VGEmu 工程笔记

iOS galgame 多引擎模拟器。第一个引擎：**CMVS**（ぱれっと / Hapymaher）。
算法参考：**GARbro**（MIT）`ArcFormats/Cmvs/` 下 9 个文件。

---

## 进度

### ✅ 已确认

| 项 | 状态 |
|---|---|
| CPU/虚拟化 | i5-12490F，VT-x 在 BIOS 里没开（`VirtualizationFirmwareEnabled: False`） |
| 目标机 | iPad Pro M4 / iPadOS 27 —— TrollStore 无解，走免费 Apple ID 自签 |
| 签名链路 | GitHub Actions 出 unsigned ipa → iLoader 2.4.1（已装）Apple ID 自签 |
| 传输 | LocalSend 1.18.2（已装，E:\新建文件夹 (14)） |
| 游戏资源 | `D:\幸福噩梦\ハピメア` 全套 1.8G |

### 🎉 `.mai` 就是 PNG

`mai/pic/*.pb3.mai` 文件头是 `89 50 4E 47`，文件尾有完整 `IEND`。
`auto_chip.pb3.mai` = 1743352 字节的普通 PNG（1280x720 级）。
→ **不需要写 pb3 解码器**，iOS 上用 UIImage 直接读。省两周。

### ✅ CPZ5 头部：100% 破解（`tools/cpz_header.py`）

```
偏移 0x00  "CPZ5"                         明文
0x04  DirCount        = -0x1C5AC27 ^ i32   (V5)
0x08  DirEntriesSize  =  0x37F298E7 ^ i32
0x0C  FileEntriesSize =  0x7A6F3A2C ^ i32
0x10  IndexMd5        16 字节，md5(index区) 必须相等
0x20  CmvsMd5[0..3]   各 ^ 0x43DE7C19/0xCC65F415/0xD016A93C/0x97A3BA9A
0x30  MasterKey       =  0xAE7D39BF ^ u32
0x34  IsEncrypted     =  0xFB73A955 ^ u32   (=1，全部加密)
0x3C  Checksum        = crc32累加(header[0:0x3C], 初值 0x923A564C)
Index 从 0x40 开始，长度 DirEntriesSize+FileEntriesSize
```

三个包实测全部 **checksum OK + index MD5 OK**：

| 包 | DirSize | FileSize | MasterKey |
|---|---|---|---|
| ps.cpz | 24 | 128 | 0x4A4DB7F3 |
| script.cpz | 24 | 5912 | 0x8D30933B |
| se.cpz | 24 | 5004 | 0x8504D268 |

> 之前看到的"头里某些字节恒定"就是这么来的：`0x34` 恒为 IsEncrypted=1，
> `0x0E-0x0F` 是 FileEntriesSize 的高位常量 `0x7A6F`。不是加密，是 XOR 混淆。

### ⚠️ 卡点：index 体解密

移植链路（`tools/cpz_unpack.py`）：

```
1. decrypt_index_stage1(index, MasterKey ^ 0x3795B39A)   ← secret[24] + shift
2. Decoder(MasterKey, cmvs[1]).decode(index, 0, DirSize, 0x3A)
3. key[0..3] = cmvs[i] ^ (MasterKey + {0x76A3BF29, 0, 0x10000000, 0})
4. decrypt_index_directory(index, DirSize, key, arc_key=0)
5. 期望 index[0:4] = DirSize(24) ← 结果不对
```

**试过**：
- 7 个 CMVS MD5 变体（A / B / Chrono / Memoria / Natsu / Aoi / Mirai）全 fail
- stage1 的起始索引 i₀(0-23) × 移位 shift(0-31) 共 768 组暴力，对着「解析结果必须是 24」这条判据，零命中

→ 说明 **Decoder 的表** 或 **stage1 的 key** 至少有一个不对，或 `DirEntriesSize` 语义与假设不同。

**下一步（明确）**：`C:\Windows\Microsoft.NET\Framework64\v4.0.30319\csc.exe` 可用。
写一份逐字抄 GARbro 的独立 C# 程序（CpzHeader + Cpz5Decoder + 变换函数，不依赖 GARbro 的
Infrastructure），编译跑 `ps.cpz`，拿 ground truth 对照 Python 版 —— 10 分钟能定位。
若 C# 版也解不出，则说明此游戏 CPZ5 用的是自定义 secret（GARbro 侧需外部 schemes 库）。

---

## 算法红宝书（全部常量已抄下）

### CMVS MD5
输入 4 个 uint（16 字节），压一个 64 字节块：`data(16) + 0x80 + 0x00*39 + 长度128(8B)`。
变体只改初值 state 和输出重排（见 `cpz_unpack.py` 的 `_VAR`）。
**Mirai = 标准 MD5**（初值 67452301/EFCDAB89/98BADCFE/10325476，输出不重排）。

### Cpz5Decoder
```
Init(key, summand):
  table[i] = i  (0..255)
  重复 256 次:
    swap(table[(key>>16)&0xFF], table[key&0xFF])
    swap(table[(key>>8)&0xFF],  table[(key>>24)&0xFF])
    key = summand + 0x1A743125 * RotR(key, 2)
Decode(data, off, len, key): data[i] = table[key ^ data[i]]
```

### 方案常量
```
Cpz5Secret[24] = CD90F089 E982B782 A282AB88 CD82718E 52838A83 A882AA82 7592648E B582AB82
                 E182BF82 DC82A282 4281B782 ED82F48E BF82EA82 A282E182 B782DC82 6081E682
                 C6824181 A482A282 E082A982 F48EA482 BF82C182 A282E182 B582DC82 F481BD82
DecoderFactor  = 0x1A743125
EntryInitKey   = 0x2547A39E    EntrySubKey = 0x5C29E87B
EntryTailKey   = 0xBC          EntryKeyPos = 9
IndexSeed      = 0x2A65CB4E    IndexAddend = 0x784C5962    IndexSubtrahend = 0x79
DirKeyAddend   = {0, 0x00112233, 0, 0x34258765}
```
（V7 才需要 arc_key / IndexKeySize / Huffman，本作是 V5，用不到。）

### 条目解析（V5）
```
dir entry:  size(i32) file_count(i32) entries_offset(i32) dir_key(u32) name(cstr @0x10)
file entry: size(i32) offset(i64 @+4) datasize(u32 @+0xC) checksum(u32 @+0x10)
            key(u32 @+0x14) + dir_key   name @ +0x18
base_offset = 0x40 + DirEntriesSize + FileEntriesSize
```

### 条目数据
```
若 IsEncrypted:
  k = ((MasterKey ^ ekey) + DirCount) - 0x5C29E87B     (V5 的 EntryKey/EntryDataKey 都是 0)
  DecryptEntry(data, cmvs, k)   ← 注意解密前 decoder 要重新 Init(cmvs[3], MasterKey)，参数顺序反的
然后:
  "PS2A" → DecryptPs2 + LZSS 解压
  "PB3B" → DecryptPb3（只动 8..0x34 的头）
```

---

## 资源结构（ハピメア）

```
data\pack\   ps.cpz(1.9K) script.cpz(9.2M) se.cpz(7.9M) chip.cpz(92M)
             bg.cpz(167M) balloon.cpz(208M) stand.cpz(354M) event.cpz(993M)
mai\sc\      152 个 .ps3（脚本，start.ps3 已解出明文）
mai\pic\     112 个 .pb3.mai（= PNG）
data\music   59 个 .ogg
data\video   op.cmv(184M) eda.cmv(233M) edb.cmv(115M)
```

## 工具清单

| 文件 | 作用 |
|---|---|
| `tools/cpz_header.py` | 头解析 + checksum + index MD5 验证（**已验证通过**） |
| `tools/cpz_unpack.py` | 完整解包器（头 OK，index 体卡住） |
| `tools/scan_cpz.py` | 熵/压缩魔数/XOR 扫描 |
| `tools/dbg_index.py` | 逐变体打印 index 解密中间值 |
| `tools/brute_stage1.py` | stage1 参数暴力 |
| `tools/cmvs_ps3.py` | PS2A 脚本解码（之前的成果，能解 start.ps3） |
