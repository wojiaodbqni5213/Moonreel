// VGEmu core — 跨平台文件路径工具（统一用 UTF-8 字符串；Windows 内部转宽字符，中文/日文路径不乱码）
#pragma once

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace vgemu {

bool path_exists_utf8(const std::string& path);
bool ensure_dir_utf8(const std::string& dir);
bool write_file_utf8(const std::string& path, const void* data, size_t size);
bool read_file_utf8(const std::string& path, std::vector<uint8_t>& out);
bool file_size_utf8(const std::string& path, uint64_t& size);
// mode 仅支持 "rb" / "wb"（Windows 下会以二进制宽字符方式打开）
std::FILE* open_file_utf8(const std::string& path, const char* mode);
bool remove_file_utf8(const std::string& path);

// 单层目录列举（UTF-8 路径；name 为 UTF-8 名称，含子目录，不含 . / ..）
struct DirEntry {
    std::string name;
    bool is_dir = false;
};
bool list_dir_utf8(const std::string& dir, std::vector<DirEntry>& out);

}  // namespace vgemu
