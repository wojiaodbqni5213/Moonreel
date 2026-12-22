// VGEmu core — 通用存档槽/设置持久化存储（R9）
#include "vgemu/game_store.h"

#include <cstdio>
#include <cstring>
#include <vector>

#include "vgemu/fsutil.h"

namespace vgemu {

void GameStore::set_dir(const std::string& dir) {
    dir_ = dir;
}

std::string GameStore::slot_path(const std::string& prefix, int slot) const {
    return dir_ + "/" + prefix + "_slot" + std::to_string(slot) + ".vgsv";
}

std::string GameStore::settings_path(const std::string& prefix) const {
    return dir_ + "/" + prefix + "_settings.txt";
}

bool GameStore::save_slot(const std::string& prefix, int slot, const std::string& meta, const std::string& blob,
                          std::string* err) {
    if (dir_.empty()) {
        if (err) *err = "save dir not configured";
        return false;
    }
    ensure_dir_utf8(dir_);
    std::string out;
    out.reserve(meta.size() + blob.size() + 32);
    out += "VGSLOT1 " + std::to_string(meta.size()) + "\n";
    out += meta;
    // FNV-1a 64 位校验（meta+blob），读档时验证完整性
    uint64_t h = 1469598103934665603ull;
    for (unsigned char c : meta) { h ^= c; h *= 1099511628211ull; }
    for (unsigned char c : blob) { h ^= c; h *= 1099511628211ull; }
    char hb[32];
    std::snprintf(hb, sizeof(hb), "%016llx", (unsigned long long)h);
    out += hb;
    out += blob;
    std::string path = slot_path(prefix, slot);
    std::string tmp = path + ".tmp";
    if (!write_file_utf8(tmp, out.data(), out.size())) {
        if (err) *err = "write failed: " + tmp;
        return false;
    }
    std::remove(path.c_str());
    if (std::rename(tmp.c_str(), path.c_str()) != 0) {
        if (err) *err = "rename failed: " + path;
        return false;
    }
    return true;
}

bool GameStore::load_slot(const std::string& prefix, int slot, std::string& meta, std::string& blob,
                          std::string* err) const {
    meta.clear();
    blob.clear();
    if (dir_.empty()) {
        if (err) *err = "save dir not configured";
        return false;
    }
    std::vector<uint8_t> data;
    std::string path = slot_path(prefix, slot);
    if (!read_file_utf8(path, data) || data.size() < 32) {
        if (err) *err = "no save slot file";
        return false;
    }
    std::string s((const char*)data.data(), data.size());
    if (s.compare(0, 8, "VGSLOT1 ") != 0) {
        if (err) *err = "bad slot header";
        return false;
    }
    size_t nl = s.find('\n', 8);
    if (nl == std::string::npos) {
        if (err) *err = "bad slot header";
        return false;
    }
    size_t mlen = (size_t)std::strtoull(s.substr(8, nl - 8).c_str(), nullptr, 10);
    if (nl + 1 + mlen + 16 > s.size()) {
        if (err) *err = "slot truncated";
        return false;
    }
    meta = s.substr(nl + 1, mlen);
    std::string hash = s.substr(nl + 1 + mlen, 16);
    blob = s.substr(nl + 1 + mlen + 16);
    uint64_t h = 1469598103934665603ull;
    for (unsigned char c : meta) { h ^= c; h *= 1099511628211ull; }
    for (unsigned char c : blob) { h ^= c; h *= 1099511628211ull; }
    char hb[32];
    std::snprintf(hb, sizeof(hb), "%016llx", (unsigned long long)h);
    if (hash != hb) {
        if (err) *err = "slot checksum mismatch";
        meta.clear();
        blob.clear();
        return false;
    }
    return true;
}

bool GameStore::has_slot(const std::string& prefix, int slot) const {
    std::string meta, blob;
    return load_slot(prefix, slot, meta, blob, nullptr);
}

bool GameStore::slot_meta(const std::string& prefix, int slot, std::string& meta) const {
    std::string blob;
    return load_slot(prefix, slot, meta, blob, nullptr);
}

bool GameStore::del_slot(const std::string& prefix, int slot) {
    if (dir_.empty()) return false;
    return std::remove(slot_path(prefix, slot).c_str()) == 0;
}

bool GameStore::settings_load(const std::string& prefix, std::map<std::string, std::string>& out) const {
    out.clear();
    if (dir_.empty()) return false;
    std::vector<uint8_t> data;
    if (!read_file_utf8(settings_path(prefix), data)) return false;
    std::string s((const char*)data.data(), data.size());
    size_t pos = 0;
    while (pos <= s.size()) {
        size_t nl = s.find('\n', pos);
        std::string line = s.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        size_t eq = line.find('=');
        if (eq != std::string::npos && eq > 0) out[line.substr(0, eq)] = line.substr(eq + 1);
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
    return true;
}

bool GameStore::settings_save(const std::string& prefix, const std::map<std::string, std::string>& kv,
                              std::string* err) const {
    if (dir_.empty()) {
        if (err) *err = "save dir not configured";
        return false;
    }
    ensure_dir_utf8(dir_);
    std::string out;
    for (const auto& p : kv) {
        if (p.first.empty() || p.first.find('=') != std::string::npos || p.first.find('\n') != std::string::npos) continue;
        std::string v = p.second;
        for (char& c : v)
            if (c == '\n' || c == '\r') c = ' ';
        out += p.first + "=" + v + "\n";
    }
    std::string path = settings_path(prefix);
    std::string tmp = path + ".tmp";
    if (!write_file_utf8(tmp, out.data(), out.size())) {
        if (err) *err = "write failed: " + tmp;
        return false;
    }
    std::remove(path.c_str());
    if (std::rename(tmp.c_str(), path.c_str()) != 0) {
        if (err) *err = "rename failed: " + path;
        return false;
    }
    return true;
}

}  // namespace vgemu
