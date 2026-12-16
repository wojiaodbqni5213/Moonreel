// VGEmu core — 多格式压缩包读取（zip / rar / 7z / tar / gzip / xz）
// 说明：
//  - 只做读取/解压；按文件头魔数识别格式（扩展名仅作兜底）。
//  - zip 用 miniz（含 ZipCrypto 解密），rar 用 unrar 7.0.9（RARDLL 接口，含加密头/密码），
//    7z 用 7-Zip LZMA SDK（7zDec：LZMA/LZMA2/BCJ/BCJ2/Delta/PPMd），tar/gzip/xz 为内置实现。
//  - 不支持：zip AES 加密、加密 7z、bzip2（会返回明确错误）。
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace vgemu {

enum class ArchiveFormat { Unknown, Zip, Rar, SevenZip, Tar, Gzip, Xz, Bzip2 };

ArchiveFormat detect_archive_format(const std::string& path);
const char* archive_format_name(ArchiveFormat f);

struct ArchiveProbe {
    ArchiveFormat format = ArchiveFormat::Unknown;
    bool encrypted = false;      // 存在加密条目/加密头
    bool need_password = false;  // 没有密码无法列目录（如 rar 加密头）
    size_t entries = 0;
    uint64_t total_size = 0;
};

enum class ArchiveStatus { Ok, Failed, NeedPassword, BadPassword, Unsupported };

// 读取目录信息（不写盘）。password 可为空。
ArchiveStatus archive_probe(const std::string& path, const std::string& password, ArchiveProbe& out, std::string* err);

// 列出条目名（UTF-8，'/' 分隔）。
ArchiveStatus archive_list(const std::string& path, const std::string& password, std::vector<std::string>& names,
                           std::string* err);

// 解压全部条目到 out_dir（UTF-8 路径，目录会被创建）。
ArchiveStatus archive_extract_all(const std::string& path, const std::string& out_dir, const std::string& password,
                                  std::string* err, int* files_out);

}  // namespace vgemu
