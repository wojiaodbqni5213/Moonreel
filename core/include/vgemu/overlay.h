// VGEmu core — 分层只读资源 + 私有写 overlay / 覆盖审计
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "vgemu/engine.h"

namespace vgemu {

enum class TextEncoding { Unknown, Utf8, Utf16LE, Utf16BE, Gbk, Cp932, Big5 };

const char* text_encoding_name(TextEncoding encoding);
TextEncoding detect_text_encoding(const uint8_t* bytes, size_t size,
                                  TextEncoding fallback = TextEncoding::Unknown);
std::string decode_text_to_utf8(const uint8_t* bytes, size_t size,
                                TextEncoding* encoding_used = nullptr,
                                TextEncoding fallback = TextEncoding::Unknown);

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
