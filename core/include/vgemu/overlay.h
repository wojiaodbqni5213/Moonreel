// VGEmu core — 分层只读资源 + 私有写 overlay / 覆盖审计
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "vgemu/engine.h"

namespace vgemu {

enum class TextEncoding { Unknown, Utf8, Utf16LE, Utf16BE, Gbk, Cp932, Big5, Gb18030 };

const char* text_encoding_name(TextEncoding encoding);
TextEncoding detect_text_encoding(const uint8_t* bytes, size_t size,
                                  TextEncoding fallback = TextEncoding::Unknown);
std::string decode_text_to_utf8(const uint8_t* bytes, size_t size,
                                TextEncoding* encoding_used = nullptr,
                                TextEncoding fallback = TextEncoding::Unknown);

// ---- 严格编码工具（补丁文本 / per-game 配置用；旧版 detect/decode 保持宽松语义不变）----
// 编码名解析（大小写不敏感，忽略 '-'、'_'、空格）：
//   ""/"auto"/"detect" → true 且 out = TextEncoding::Unknown（表示自动检测）
//   "UTF-8"/"utf8" → Utf8；"UTF-16LE"/"utf16le"/"ucs-2le"/"utf-16" → Utf16LE；
//   "UTF-16BE"/"utf16be" → Utf16BE；"GBK"/"CP936"/"GB2312" → Gbk；"GB18030" → Gb18030；
//   "CP932"/"SHIFT-JIS"/"SHIFT_JIS"/"SJIS"/"WINDOWS-31J" → Cp932；"BIG5"/"CP950" → Big5。
//   其他名称返回 false。
bool text_encoding_from_name(const std::string& name, TextEncoding& out);
// 规范名："UTF-8"/"UTF-16LE"/"UTF-16BE"/"GBK"/"GB18030"/"CP932"/"Big5"；Unknown → "auto"。
const char* text_encoding_canonical_name(TextEncoding encoding);

// 严格解码为 UTF-8：遇到非法字节序列、截断的多字节字符、孤立代理项、奇数长度 UTF-16、
// 或 Windows/iconv 不可表示的码位时返回 false 并给出 err；绝不输出 U+FFFD 替代、绝不回退为原始字节。
// encoding 必须是具体编码（Unknown/不支持的返回 false）。BOM 仅在与所选编码一致时剥离。
bool decode_text_strict(const uint8_t* bytes, size_t size, TextEncoding encoding,
                        std::string& out_utf8, std::string* err = nullptr);

// 严格检测：
//   1) preferred 为具体编码且全部字节可严格解码 → 直接返回 preferred（显式用户选择优先于自动检测/BOM）；
//   2) BOM 优先：UTF-8 BOM → Utf8；UTF-16LE/BE BOM → 对应编码；
//   3) 零字节启发 UTF-16（仅在严格可解时采用）；
//   4) 严格合法 UTF-8 → Utf8；
//   5) 依次尝严格解码 CP932/GBK/Big5/GB18030 并按字符类别打分；仅全部字节严格可解的候选参与；
//      得分相同优先 GBK（其次 GB18030/Big5/CP932 顺序中的最高分先到者）；
//   6) 都不合法 → Unknown（err 说明）。
TextEncoding detect_text_encoding_strict(const uint8_t* bytes, size_t size,
                                         TextEncoding preferred = TextEncoding::Unknown,
                                         std::string* err = nullptr);

// 严格自动/按用户首选解码：
//   preferred != Unknown：只按 preferred 严格解码；失败即返回 false（不悄悄回退到其他编码）。
//   preferred == Unknown：先 detect_text_encoding_strict；Unknown → false；否则严格解码。
// used（可选）返回实际使用的编码；成功时 out_utf8 为结果，失败时 err 有原因。
bool decode_text_auto_strict(const uint8_t* bytes, size_t size, TextEncoding preferred,
                             std::string& out_utf8, TextEncoding* used = nullptr,
                             std::string* err = nullptr);

// A logical archive member. The callback should capture a stable archive owner.
struct OverlayEntry {
    std::string path;  // Virtual path; '/' and '\\' are equivalent.
    uint64_t size = 0;
    std::function<bool(std::vector<uint8_t>& out)> read;
    std::string unavailable_reason;  // Preserve non-addressable/unreadable archive records in audit only.
};

struct OverlayReadProvenance {
    std::string layer;
    std::string path;
    int priority = 0;
    uint64_t size = 0;
};

struct OverlayEntryAudit {
    std::string path;
    uint64_t size = 0;
    uint64_t reads = 0;  // Successful reads resolved to this exact layer entry.
    bool winner = false;
    std::string reason;  // read / shadowed / not requested / unavailable, with details.
};

struct OverlayLayerAudit {
    std::string name;
    int priority = 0;
    uint64_t entries = 0;
    uint64_t reads = 0;
    uint64_t overrides = 0;    // Lower-priority definitions hidden by entries in this layer.
    uint64_t overridden = 0;   // Entries in this layer hidden by a higher-priority definition.
    uint64_t unused = 0;       // Entries never read and not counted as overridden.
    uint64_t hidden = 0;       // Entries masked by a private whiteout.
    uint64_t unavailable = 0;  // Records with known but unsupported/unreadable data.
    std::vector<OverlayEntryAudit> detail;
};

class OverlaySource {
public:
    struct Impl;
    OverlaySource();
    ~OverlaySource();
    OverlaySource(OverlaySource&&) noexcept;
    OverlaySource& operator=(OverlaySource&&) noexcept;
    OverlaySource(const OverlaySource&) = delete;
    OverlaySource& operator=(const OverlaySource&) = delete;

    // Read-only directory layer. Higher priority wins; insertion order breaks ties (later wins).
    bool add_directory(const std::string& name, const std::string& root, int priority,
                       std::string* err = nullptr);
    // Register virtual archive entries (XP3/ARC/etc.); archive callbacks must remain valid.
    bool add_entries(const std::string& name, int priority, std::vector<OverlayEntry> entries,
                     std::string* err = nullptr);
    // Explicitly designate a private write root. Never writes to read-only game/patch layers.
    bool set_private_overlay(const std::string& name, const std::string& root, int priority,
                             std::string* err = nullptr);

    bool read_file(const std::string& path, std::vector<uint8_t>& out,
                   OverlayReadProvenance* provenance = nullptr, std::string* err = nullptr) const;
    bool file_size(const std::string& path, uint64_t& size) const;
    bool exists(const std::string& path) const;
    bool write_file(const std::string& path, const void* data, size_t size, std::string* err = nullptr);
    bool whiteout(const std::string& path, std::string* err = nullptr);

    // Adapter for existing engines accepting GameSource callbacks.
    GameSource game_source() const;

    std::vector<OverlayLayerAudit> audit() const;
    std::string audit_text() const;
    std::string audit_json() const;

private:
    std::shared_ptr<Impl> impl_;
};

}  // namespace vgemu
