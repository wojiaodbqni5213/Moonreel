#pragma once

#include <array>
#include <unordered_map>
#include "vgemu/engine.h"
#include "vgemu/pb3.h"

namespace vgemu::siglus {

using Bytes = std::vector<uint8_t>;
using Key = std::array<uint8_t, 16>;
extern const Key rewrite_key;
uint16_t le16(const uint8_t* b);
uint32_t le32(const uint8_t* b);
std::string lower_ascii(std::string s);
std::string utf16le(const uint8_t* p, size_t units, uint16_t xor_mask = 0);
bool read_key(const GameSource& src, Key& key);
bool config(const GameSource& src, const Key& key, std::string& out);

struct Scene {
    Bytes code;
    std::vector<std::string> strings;
    std::vector<uint32_t> labels, zlabels, flag_lines;
};
struct Archive {
    bool open(Bytes bytes);
    bool has(const std::string& name) const;
    bool scene(const std::string& name, const Key& key, Scene& out) const;
private:
    Bytes packed;
    std::array<uint32_t, 23> header{};
    std::unordered_map<std::string, uint32_t> ids;
};
struct G00Cut {
    Image image;
    int cx = 0, cy = 0, x = 0, y = 0;
};
bool g00(Bytes data, uint32_t index, G00Cut& out);

}  // namespace vgemu::siglus
