// VGEmu core — KrkrZ (Hxv4) 内置档名对照表声明
#pragma once

#include <cstddef>
#include <string>

namespace vgemu {

struct KrkrzNameEntry {
    const char* hash;   // BLAKE2s-256(UTF16LE(小写文件名 + "xp3hnp")) 小写十六进制（64 字符）
    const char* name;   // 真实文件名（UTF-8）
};

extern const KrkrzNameEntry kKrkrzNames[];
extern const size_t kKrkrzNameCount;

}  // namespace vgemu
