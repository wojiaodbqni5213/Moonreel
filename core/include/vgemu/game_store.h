// VGEmu core — 通用存档槽/设置持久化存储（R9，ONS/Tyrano 等轻量引擎共用）
//   - 只写显式配置的保存目录（set_dir；空 = 仅内存模式，不触碰游戏目录）
//   - 存档槽文件：<dir>/<prefix>_slot<N>.vgsv = 头行 "VGSLOT1 <meta_len>\n" + meta 字节 + hash + blob
//   - 设置文件：  <dir>/<prefix>_settings.txt = 每行 key=value（文本，UTF-8）
//   - 写入先写 .tmp 再 rename，避免半截文件
#pragma once

#include <cstdint>
#include <map>
#include <string>

namespace vgemu {

class GameStore {
public:
    void set_dir(const std::string& dir);
    const std::string& dir() const { return dir_; }
    bool enabled() const { return !dir_.empty(); }

    bool save_slot(const std::string& prefix, int slot, const std::string& meta, const std::string& blob,
                   std::string* err = nullptr);
    bool load_slot(const std::string& prefix, int slot, std::string& meta, std::string& blob,
                   std::string* err = nullptr) const;
    bool has_slot(const std::string& prefix, int slot) const;
    bool slot_meta(const std::string& prefix, int slot, std::string& meta) const;
    bool del_slot(const std::string& prefix, int slot);

    bool settings_load(const std::string& prefix, std::map<std::string, std::string>& out) const;
    bool settings_save(const std::string& prefix, const std::map<std::string, std::string>& kv,
                       std::string* err = nullptr) const;

private:
    std::string slot_path(const std::string& prefix, int slot) const;
    std::string settings_path(const std::string& prefix) const;
    std::string dir_;
};

}  // namespace vgemu
