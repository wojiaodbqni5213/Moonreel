// VGEmu core — CatSystem2 (cs2) 资源格式：KIF(.int) 加密归档 / HG-3(.hg3) 图像 / CatScene(.cst) 脚本 / 文本解码
// 逆向依据：GARbro (ArcFormats/CatSystem/ArcINT.cs, ImageHG3.cs, MIT) 与 CatSystemKit (OWCramer, MPL-2.0)
// 及本项目对 いきなりあなたに恋している 的实测验证。
#pragma once

#include <array>
#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

#include "vgemu/game_config.h"

namespace vgemu {
namespace cs2 {

// ---------------- 文本 ----------------
// CatSystem2 文本可能是 UTF-8（原版）或 GBK/CP932（汉化/日文原版）。自动识别并转 UTF-8。
std::string decode_text_bytes(const uint8_t* p, size_t n, const char** enc_out = nullptr);
// R7-09: 外置编码辅助（vgemu_config.json / VGEMU_TEXT_ENCODING）。cfg 生命周期由 Cs2Engine 持有；nullptr=清除。
void set_text_config(const VgemuConfig* cfg);

// 汉化 v_code → 32 位名称密钥（CRC-32 变体，初值 0xffffffff，无终异或）
uint32_t name_key_from_vcode(const std::string& vcode);

// 文件名反转（字母在 52 字符反向表上循环移位）
std::string unscramble_name(const uint8_t* raw, size_t n, int shift);

// ---------------- KIF 归档 ----------------
struct KifEntry {
    std::string name;                // 已解码名称（小写查找时忽略大小写）；无法判定时为 "#N"
    uint8_t shift = 0;               // 从内容推断出的名称移位（mod 26）
    bool named = false;              // name 是否有效
    uint64_t offset = 0;
    uint32_t size = 0;
};

class KifArchive {
public:
    KifArchive();
    ~KifArchive();
    KifArchive(const KifArchive&) = delete;
    KifArchive& operator=(const KifArchive&) = delete;

    // 打开 KIF 归档。vcode_key 非 0 时用它解全部名称；否则从内容魔数推断每个条目的移位来恢复名称。
    bool open(const std::string& path, uint32_t vcode_key, std::string* err = nullptr);
    void close();

    bool is_open() const { return fp_ != nullptr; }
    bool encrypted() const { return encrypted_; }
    const std::string& path() const { return path_; }
    const std::vector<KifEntry>& entries() const { return entries_; }

    int find(const std::string& name) const;  // 忽略大小写；-1 未找到
    bool read(int index, std::vector<uint8_t>& out) const;
    // 读取条目 [off, off+len) 的已解密字节（整块对齐解密）
    bool read_range(int index, uint64_t off, uint64_t len, uint8_t* out) const;
    // 只读取开头 n 字节
    bool read_head(int index, uint8_t* out, size_t n) const;

private:
    bool decipher(const uint8_t* src, uint8_t* dst, size_t n, uint64_t entry_off, uint32_t entry_size) const;

    std::FILE* fp_ = nullptr;
    std::string path_;
    std::vector<KifEntry> entries_;
    std::map<std::string, int> by_name_;
    bool encrypted_ = false;
    struct Blowfish;
    Blowfish* bf_ = nullptr;
};

// ---------------- HG-3 图像 ----------------
struct Hg3Frame {
    int id = 0;
    int width = 0, height = 0, bpp = 0;
    int offset_x = 0, offset_y = 0;
    int canvas_w = 0, canvas_h = 0;
    int base_x = 0, base_y = 0;
    std::vector<uint8_t> rgba;  // 非预乘 RGBA，顶部在前；pixels=false 时为空
};

// 解码全部帧；pixels=false 只读头（不分配像素）
bool hg3_decode(const uint8_t* data, size_t size, std::vector<Hg3Frame>& frames, bool pixels,
                std::string* err = nullptr);
// 只解码指定 id 的帧（其余帧仍解析头部但不解像素，节省时间）
bool hg3_decode_ids(const uint8_t* data, size_t size, const std::vector<int>& ids, std::vector<Hg3Frame>& frames,
                    std::string* err = nullptr);

// ---------------- CatScene (.cst) ----------------
struct CstLine {
    uint8_t kind = 0;    // 0x02 click, 0x03 page, 0x20 message, 0x21 name, 0x30 command, 0xF0 file, 0xF1 line
    std::string text;    // 已转 UTF-8
};
struct CstScene {
    std::vector<CstLine> lines;
    int block_count = 0;
    bool parse(const uint8_t* data, size_t size, std::string* err = nullptr);
};

}  // namespace cs2
}  // namespace vgemu
