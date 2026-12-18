// VGEmu core — XP3 归档（KiriKiri）读取实现
#include "vgemu/xp3.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>

#include "vgemu/fsutil.h"
#include "vgemu/hxv4.h"

#ifndef MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#endif
#include "../third_party/miniz.h"

#ifdef _WIN32
#include <direct.h>
#endif

namespace vgemu {

namespace {

const uint8_t kXp3Magic[11] = {'X', 'P', '3', 0x0d, 0x0a, 0x20, 0x0a, 0x1a, 0x8b, 0x67, 0x01};

struct Reader {
    const uint8_t* d = nullptr;
    size_t n = 0, p = 0;
    bool ok = true;
    bool need(size_t k) {
        if (p + k > n) { ok = false; return false; }
        return true;
    }
    uint8_t u8() { if (!need(1)) return 0; return d[p++]; }
    uint16_t u16() { if (!need(2)) return 0; uint16_t v; std::memcpy(&v, d + p, 2); p += 2; return v; }
    uint32_t u32() { if (!need(4)) return 0; uint32_t v; std::memcpy(&v, d + p, 4); p += 4; return v; }
    int32_t i32() { return (int32_t)u32(); }
    int16_t i16() { return (int16_t)u16(); }
    uint64_t u64() { if (!need(8)) return 0; uint64_t v; std::memcpy(&v, d + p, 8); p += 8; return v; }
    int64_t i64() { return (int64_t)u64(); }
    void skip(size_t k) { if (need(k)) p += k; }
};

std::string utf16le_to_utf8(const uint8_t* data, size_t chars) {
    std::string s;
    for (size_t i = 0; i < chars; ++i) {
        uint32_t cp = (uint32_t)data[i * 2] | ((uint32_t)data[i * 2 + 1] << 8);
        if (cp >= 0xD800 && cp < 0xDC00 && i + 1 < chars) {
            uint32_t lo = (uint32_t)data[(i + 1) * 2] | ((uint32_t)data[(i + 1) * 2 + 1] << 8);
            if (lo >= 0xDC00 && lo < 0xE000) {
                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                ++i;
            }
        }
        if (cp < 0x80) {
            s.push_back((char)cp);
        } else if (cp < 0x800) {
            s.push_back((char)(0xC0 | (cp >> 6)));
            s.push_back((char)(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            s.push_back((char)(0xE0 | (cp >> 12)));
            s.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
            s.push_back((char)(0x80 | (cp & 0x3F)));
        } else {
            s.push_back((char)(0xF0 | (cp >> 18)));
            s.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
            s.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
            s.push_back((char)(0x80 | (cp & 0x3F)));
        }
    }
    return s;
}

bool is_md5_name(const std::string& s) {
    if (s.size() != 32) return false;
    for (char c : s)
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return false;
    return true;
}

std::string lower_ascii(const std::string& s) {
    std::string o = s;
    for (auto& c : o) c = (char)std::tolower((unsigned char)c);
    return o;
}

}  // namespace

struct Xp3Archive::Impl {
    std::string path;
    FILE* fp = nullptr;
    std::vector<Xp3Entry> entries;
    uint64_t file_size = 0;
    Xp3Hxv4Info hxv4;
    int hxv4_entry_base = 0;
    std::unique_ptr<Hxv4Program> hxv4_prog;
    bool hxv4_decrypted = false;
    size_t hxv4_protected = 0;
    std::map<std::string, std::string> hxv4_names;  // hash(hex) → 真实文件名

    bool read_at(uint64_t off, void* buf, size_t len) const {
        if (!fp) return false;
#ifdef _WIN32
        if (_fseeki64(fp, (long long)off, SEEK_SET) != 0) return false;
#else
        if (fseeko(fp, (off_t)off, SEEK_SET) != 0) return false;
#endif
        return std::fread(buf, 1, len, fp) == len;
    }
};

Xp3Archive::Xp3Archive() : impl_(new Impl) {}
Xp3Archive::~Xp3Archive() { close(); }

bool Xp3Archive::is_open() const { return impl_ && impl_->fp != nullptr; }
const std::string& Xp3Archive::path() const { return impl_->path; }
size_t Xp3Archive::size() const { return impl_ ? impl_->entries.size() : 0; }
const std::vector<Xp3Entry>& Xp3Archive::entries() const { return impl_->entries; }

void Xp3Archive::close() {
    if (!impl_) return;
    if (impl_->fp) {
        std::fclose(impl_->fp);
        impl_->fp = nullptr;
    }
    impl_->entries.clear();
    impl_->path.clear();
    impl_->file_size = 0;
    impl_->hxv4 = Xp3Hxv4Info{};
    impl_->hxv4_entry_base = 0;
    impl_->hxv4_prog.reset();
    impl_->hxv4_decrypted = false;
    impl_->hxv4_protected = 0;
    impl_->hxv4_names.clear();
}

bool is_xp3_archive(const std::string& path) {
    FILE* f = open_file_utf8(path, "rb");
    if (!f) return false;
    uint8_t buf[11];
    size_t n = std::fread(buf, 1, 11, f);
    std::fclose(f);
    return n == 11 && std::memcmp(buf, kXp3Magic, 11) == 0;
}

bool Xp3Archive::open(const std::string& path, std::string* err) {
    close();
    auto fail = [&](const std::string& msg) {
        if (err) *err = msg;
        close();
        return false;
    };
    FILE* fp = open_file_utf8(path, "rb");
    if (!fp) return fail("cannot open xp3: " + path);
    impl_->fp = fp;
    impl_->path = path;
    // 文件大小
#ifdef _WIN32
    _fseeki64(fp, 0, SEEK_END);
    uint64_t fsz = (uint64_t)_ftelli64(fp);
#else
    fseeko(fp, 0, SEEK_END);
    uint64_t fsz = (uint64_t)ftello(fp);
#endif
    impl_->file_size = fsz;
    uint8_t hdr[11];
    if (fsz < 0x20 || !impl_->read_at(0, hdr, 11) || std::memcmp(hdr, kXp3Magic, 11) != 0)
        return fail("not a valid XP3 archive: " + path);

    uint8_t tmp[32];
    if (!impl_->read_at(0x0b, tmp, 8)) return fail("truncated XP3 header");
    int64_t dir_offset = 0;
    std::memcpy(&dir_offset, tmp, 8);
    if (dir_offset < 0x13 || (uint64_t)dir_offset >= fsz) return fail("XP3 dir offset out of range");

    // 版本 2 的 0x80 头
    if (!impl_->read_at((uint64_t)dir_offset, tmp, 4)) return fail("XP3 dir header unreadable");
    uint32_t tag = 0;
    std::memcpy(&tag, tmp, 4);
    if (tag == 0x80) {
        if (!impl_->read_at((uint64_t)dir_offset + 9, tmp, 8)) return fail("XP3 dir header unreadable");
        int64_t off2 = 0;
        std::memcpy(&off2, tmp, 8);
        if (off2 < 0x13 || (uint64_t)off2 >= fsz) return fail("XP3 dir offset out of range");
        dir_offset = off2;
    }

    std::vector<uint8_t> index;
    uint8_t header_type = 0;
    if (!impl_->read_at((uint64_t)dir_offset, &header_type, 1)) return fail("XP3 index header unreadable");
    if (header_type == 0) {
        if (!impl_->read_at((uint64_t)dir_offset + 1, tmp, 8)) return fail("XP3 index size unreadable");
        int64_t header_size = 0;
        std::memcpy(&header_size, tmp, 8);
        if (header_size <= 0 || (uint64_t)header_size > fsz || (uint64_t)dir_offset + 9 + (uint64_t)header_size > fsz)
            return fail("XP3 index size out of range");
        index.resize((size_t)header_size);
        if (!impl_->read_at((uint64_t)dir_offset + 9, index.data(), index.size()))
            return fail("XP3 index unreadable");
    } else if (header_type == 1) {
        if (!impl_->read_at((uint64_t)dir_offset + 1, tmp, 16)) return fail("XP3 packed index header unreadable");
        int64_t packed_size = 0, unpacked_size = 0;
        std::memcpy(&packed_size, tmp, 8);
        std::memcpy(&unpacked_size, tmp + 8, 8);
        if (packed_size <= 0 || unpacked_size <= 0 || (uint64_t)packed_size > fsz || (uint64_t)unpacked_size > (256ull << 20))
            return fail("XP3 packed index size out of range");
        if ((uint64_t)dir_offset + 17 + (uint64_t)packed_size > fsz) return fail("XP3 packed index truncated");
        std::vector<uint8_t> packed((size_t)packed_size);
        if (!impl_->read_at((uint64_t)dir_offset + 17, packed.data(), packed.size()))
            return fail("XP3 packed index unreadable");
        index.resize((size_t)unpacked_size);
        mz_ulong dest_len = (mz_ulong)unpacked_size;
        if (mz_uncompress(index.data(), &dest_len, packed.data(), (mz_ulong)packed.size()) != MZ_OK)
            return fail("XP3 index zlib decompress failed");
        index.resize((size_t)dest_len);
    } else {
        return fail("unsupported XP3 index header type");
    }

    // ---- 解析目录流 ----
    Reader r;
    r.d = index.data();
    r.n = index.size();
    std::map<uint32_t, std::string> hash_names;
    while (r.p + 12 <= r.n) {
        uint32_t sig = r.u32();
        int64_t entry_size = r.i64();
        if (!r.ok || entry_size < 0) break;
        size_t entry_end = r.p + (size_t)entry_size;
        if (entry_end > r.n) entry_end = r.n;
        if (sig == 0x656C6946) {  // "File"
            Xp3Entry e;
            while (r.p + 12 <= entry_end) {
                uint32_t sec = r.u32();
                int64_t sec_size = r.i64();
                if (!r.ok) break;
                if (sec_size < 0) break;
                size_t sec_start = r.p;
                size_t sec_end = sec_start + (size_t)sec_size;
                if (sec_end > entry_end) sec_end = entry_end;
                if (sec == 0x6f666e69) {  // "info"
                    e.encrypted = r.u32() != 0;
                    uint64_t file_size = r.u64();
                    uint64_t packed_size = r.u64();
                    int16_t name_len = r.i16();
                    if (name_len > 0 && r.p + (size_t)name_len * 2 <= sec_end) {
                        e.name = utf16le_to_utf8(r.d + r.p, (size_t)name_len);
                        r.p += (size_t)name_len * 2;
                    }
                    e.size = file_size;
                    (void)packed_size;
                } else if (sec == 0x6d676573) {  // "segm"
                    size_t count = (size_t)sec_size / 0x1c;
                    if (count > 100000) count = 100000;
                    for (size_t i = 0; i < count; ++i) {
                        Xp3Segment sg;
                        sg.compressed = r.i32() != 0;
                        sg.offset = r.u64();
                        sg.size = r.u64();
                        sg.packed_size = r.u64();
                        e.segments.push_back(sg);
                    }
                } else if (sec == 0x726c6461) {  // "adlr"
                    if (sec_size == 4) e.hash = r.u32();
                }
                r.p = sec_end;
            }
            for (auto& c : e.name)
                if (c == '\\') c = '/';
            if (!e.name.empty() && !e.segments.empty()) impl_->entries.push_back(std::move(e));
        } else if (sig == 0x34767848) {  // "Hxv4"（KrkrZ Hxv4/CxdecV2 描述符：u64 payload_offset + u32 size + u16 flags）
            if (entry_size >= 14 && r.p + 14 <= r.n) {
                impl_->hxv4.present = true;
                impl_->hxv4.payload_offset = r.u64();
                impl_->hxv4.payload_size = r.u32();
                impl_->hxv4.flags = r.u16();
            }
        } else if ((sig >> 24) == 0x3A) {  // "yuz:" / "sen:" / "dls:" 附加信息，跳过
        } else if (entry_size > 7) {
            // 哈希 → 文件名映射（部分游戏 info 里只有 MD5 名）
            uint32_t hash = r.u32();
            int16_t name_size = r.i16();
            if (name_size > 0 && (size_t)name_size * 2 + 6 <= (size_t)entry_size && r.p + (size_t)name_size * 2 <= r.n) {
                std::string nm = utf16le_to_utf8(r.d + r.p, (size_t)name_size);
                for (auto& c : nm)
                    if (c == '\\') c = '/';
                hash_names[hash] = nm;
            }
        }
        r.p = entry_end;
    }
    // 用哈希表补全 MD5 名
    if (!hash_names.empty()) {
        for (auto& e : impl_->entries) {
            if (is_md5_name(e.name)) {
                auto it = hash_names.find(e.hash);
                if (it != hash_names.end()) e.name = it->second;
            }
        }
    }
    if (impl_->entries.empty()) return fail("XP3 archive has no readable entries");
    // Hxv4 条目序号基准：entry 1 字面为 "startup.tjs" 时记录序号整体 +1
    if (impl_->hxv4.present && impl_->entries.size() > 1 && lower_ascii(impl_->entries[1].name) == "startup.tjs")
        impl_->hxv4_entry_base = 1;
    if (err) err->clear();
    return true;
}

int Xp3Archive::find(const std::string& name) const {
    if (!impl_) return -1;
    std::string want = lower_ascii(name);
    for (auto& c : want)
        if (c == '\\') c = '/';
    for (size_t i = 0; i < impl_->entries.size(); ++i) {
        if (lower_ascii(impl_->entries[i].name) == want) return (int)i;
    }
    return -1;
}

bool Xp3Archive::read(size_t index, std::vector<uint8_t>& out, std::string* err) const {
    if (!impl_ || !impl_->fp || index >= impl_->entries.size()) {
        if (err) *err = "invalid xp3 entry index";
        return false;
    }
    const Xp3Entry& e = impl_->entries[index];
    // 注意：info 里的 0x80000000 标志并不代表内容一定被加密（很多游戏的 NoCrypt 包也会置位），
    // 所以这里直接按 zlib/存储读取；真的解不开时再报「可能已加密」。
    out.clear();
    for (const auto& sg : e.segments) {
        if (sg.packed_size > (uint64_t)1 << 32) {
            if (err) *err = "XP3 segment too large: " + e.name;
            return false;
        }
        std::vector<uint8_t> raw((size_t)sg.packed_size);
        if (sg.packed_size && !impl_->read_at(sg.offset, raw.data(), raw.size())) {
            if (err) *err = "XP3 read failed: " + e.name;
            return false;
        }
        if (sg.compressed) {
            size_t old = out.size();
            out.resize(old + (size_t)sg.size);
            mz_ulong dest_len = (mz_ulong)sg.size;
            if (mz_uncompress(out.data() + old, &dest_len, raw.data(), (mz_ulong)raw.size()) != MZ_OK) {
                out.resize(old);
                if (err) *err = "XP3 zlib decompress failed（条目可能被游戏自定义加密）: " + e.name;
                return false;
            }
            out.resize(old + (size_t)dest_len);
        } else {
            out.insert(out.end(), raw.begin(), raw.end());
        }
    }
    if (e.hxv4_protected && impl_->hxv4_prog && impl_->hxv4_decrypted && !out.empty()) {
        if (!impl_->hxv4_prog->apply_filter(e.hxv4_key, impl_->hxv4.flags, out.data(), out.size())) {
            if (err) *err = "Hxv4 filter failed: " + e.name;
            return false;
        }
    }
    return true;
}

bool Xp3Archive::read_by_name(const std::string& name, std::vector<uint8_t>& out, std::string* err) const {
    int idx = find(name);
    if (idx < 0) {
        if (err) *err = "entry not found: " + name;
        return false;
    }
    return read((size_t)idx, out, err);
}

bool Xp3Archive::is_hxv4() const { return impl_ && impl_->hxv4.present; }

const Xp3Hxv4Info& Xp3Archive::hxv4() const {
    static const Xp3Hxv4Info kEmpty{};
    return impl_ ? impl_->hxv4 : kEmpty;
}

int Xp3Archive::hxv4_entry_base() const { return impl_ ? impl_->hxv4_entry_base : 0; }

bool Xp3Archive::load_hxv4_keys(const std::string& drip_json_path, std::string* err) {
    if (!impl_ || !impl_->fp || impl_->entries.empty()) {
        if (err) *err = "xp3 archive not open";
        return false;
    }
    if (!impl_->hxv4.present || impl_->hxv4.payload_size == 0) {
        if (err) *err = "archive has no Hxv4 table";
        return false;
    }
    auto prog = std::make_unique<Hxv4Program>();
    std::string e;
    if (!prog->load_json(drip_json_path, &e)) {
        if (err) *err = e;
        return false;
    }
    if (impl_->hxv4.payload_offset >= impl_->file_size ||
        (uint64_t)impl_->hxv4.payload_size > impl_->file_size - impl_->hxv4.payload_offset) {
        if (err) *err = "Hxv4 payload out of range";
        return false;
    }
    std::vector<uint8_t> payload((size_t)impl_->hxv4.payload_size);
    if (!impl_->read_at(impl_->hxv4.payload_offset, payload.data(), payload.size())) {
        if (err) *err = "Hxv4 payload unreadable";
        return false;
    }
    std::vector<Hxv4Record> recs;
    if (!prog->decrypt_table(payload.data(), payload.size(), impl_->hxv4.flags, recs, &e)) {
        if (err) *err = e;
        return false;
    }
    const int base = impl_->hxv4_entry_base;
    size_t n = 0;
    for (const auto& rec : recs) {
        if (rec.slot != 0) continue;
        long long idx = (long long)rec.flag + base;
        if (idx <= 0 || (size_t)idx >= impl_->entries.size()) continue;
        auto& en = impl_->entries[(size_t)idx];
        en.hxv4_protected = true;
        en.hxv4_key = rec.key;
        en.hxv4_hash = hxv4_hex(rec.file_hash, 32);
        auto it = impl_->hxv4_names.find(en.hxv4_hash);
        if (it != impl_->hxv4_names.end() && !it->second.empty()) en.name = it->second;
        ++n;
    }
    impl_->hxv4_prog = std::move(prog);
    impl_->hxv4_decrypted = true;
    impl_->hxv4_protected = n;
    if (err) err->clear();
    return true;
}

size_t Xp3Archive::load_hxv4_names(const std::string& names_lst_path) {
    if (!impl_) return 0;
    std::vector<uint8_t> bytes;
    if (!read_file_utf8(names_lst_path, bytes)) return 0;
    std::string cur;
    for (size_t i = 0; i <= bytes.size(); ++i) {
        if (i == bytes.size() || bytes[i] == '\n') {
            while (!cur.empty() && (cur.back() == '\r' || cur.back() == ' ' || cur.back() == '\t')) cur.pop_back();
            if (cur.size() > 65 && cur[64] == ':') {
                std::string h = lower_ascii(cur.substr(0, 64));
                std::string nm = cur.substr(65);
                for (auto& c : nm)
                    if (c == '\\') c = '/';
                impl_->hxv4_names[h] = nm;
            }
            cur.clear();
        } else {
            cur.push_back((char)bytes[i]);
        }
    }
    size_t renamed = 0;
    if (impl_->hxv4_decrypted) {
        for (auto& en : impl_->entries) {
            if (!en.hxv4_protected) continue;
            auto it = impl_->hxv4_names.find(en.hxv4_hash);
            if (it != impl_->hxv4_names.end() && !it->second.empty()) {
                en.name = it->second;
                ++renamed;
            }
        }
    }
    return renamed;
}

bool Xp3Archive::hxv4_decrypted() const { return impl_ && impl_->hxv4_decrypted; }
size_t Xp3Archive::hxv4_protected_count() const { return impl_ ? impl_->hxv4_protected : 0; }

}  // namespace vgemu
