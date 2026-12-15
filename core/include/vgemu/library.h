// VGEmu core — 游戏库：压缩包导入 + 目录扫描 + 引擎指纹识别
#pragma once

#include <string>
#include <vector>

namespace vgemu {

struct LibraryGame {
    std::string path;    // 游戏根目录（含 data/pack 的那层，UTF-8）
    std::string title;   // 库内目录名（显示用）
    std::string engine;  // 命中的引擎 id；未识别为空
    int score = 0;       // 引擎指纹得分
};

// 探测 dir 的游戏根：当前目录指纹命中即返回；否则若只有一个子目录则向下钻（处理压缩包外壳目录）
bool find_game_root(const std::string& dir, std::string& root_out, std::string* engine_out, int* score_out);

// 扫描游戏库根目录（只看一层子目录）
std::vector<LibraryGame> scan_library(const std::string& library_root);

// 导入压缩包（zip）到 library_root/<stem>，解压后探测游戏根。
// rar/7z 或加密 zip 返回 false 并在 err 说明。
bool import_archive(const std::string& archive, const std::string& library_root, LibraryGame* out,
                    std::string* err);

}  // namespace vgemu
