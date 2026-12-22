// VGEmu core — System4 archives (AFA / ALD) + QNT image codec
#include <algorithm>
#include <cstdio>
#include <cstring>

#include "vgemu/fsutil.h"
#include "vgemu/image_io.h"
#include "vgemu/sys4_internal.h"
#include "vgemu/zip.h"

namespace vgemu {
namespace sys4 {

bool sys4_zlib_inflate_impl(const uint8_t* src, size_t n, std::vector<uint8_t>& out, size_t hint);

static uint32_t get_le32(const uint8_t* p) {
    uint32_t v;
    std::memcpy(&v, p, 4);
    return v;
}
static uint32_t get_le24(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16); }
static uint16_t get_le16(const uint8_t* p) { return (uint16_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8)); }

std::string sys4_norm_name(const std::string& utf8) {
    std::string out;
    out.reserve(utf8.size());
    // full-width solidus U+FF0F (EF BC 8F) -> '/'
    for (size_t i = 0; i < utf8.size();) {
        unsigned char c = (unsigned char)utf8[i];
        if (c == 0xEF && i + 2 < utf8.size() && (unsigned char)utf8[i + 1] == 0xBC && (unsigned char)utf8[i + 2] == 0x8F) {
            out.push_back('/');
            i += 3;
            continue;
        }
        if (c == '\\') { out.push_back('/'); i++; continue; }
        if (c >= 'A' && c <= 'Z') out.push_back((char)(c - 'A' + 'a'));
        else out.push_back((char)c);
        i++;
    }
    return out;
}

static std::string decode_name_any(const std::string& raw) {
    if (raw.empty()) return raw;
    bool ok = false;
    std::string u = cp932_to_utf8(raw, &ok);
    if (ok) return u;
    u = gbk_to_utf8(raw, &ok);
    if (ok) return u;
    return raw;
}

static std::string dirname_of(const std::string& p) {
    size_t s = p.find_last_of("/\\");
    return s == std::string::npos ? std::string() : p.substr(0, s);
}
static std::string basename_of(const std::string& p) {
    size_t s = p.find_last_of("/\\");
    return s == std::string::npos ? p : p.substr(s + 1);
}
static bool seek64(std::FILE* f, uint64_t off) {
#ifdef _WIN32
    return _fseeki64(f, (__int64)off, SEEK_SET) == 0;
#else
    return fseeko(f, (off_t)off, SEEK_SET) == 0;
#endif
}
static uint64_t tell64(std::FILE* f) {
#ifdef _WIN32
    return (uint64_t)_ftelli64(f);
#else
    return (uint64_t)ftello(f);
#endif
}

static std::string lower_ext(const std::string& p) {
    size_t s = p.find_last_of('.');
    if (s == std::string::npos) return "";
    std::string e = p.substr(s);
    for (char& c : e) c = (char)tolower((unsigned char)c);
    return e;
}

// ---------------------------------------------------------------- AFA
static bool parse_afa(const std::vector<uint8_t>& buf, Archive& ar, bool has_no) {
    size_t i = 0;
    for (int k = 0; k < (int)ar.afa.size(); k++) {
        if (i + 8 > buf.size()) return false;
        uint32_t name_len = get_le32(buf.data() + i);
        i += 4;
        uint32_t plen = get_le32(buf.data() + i);
        i += 4;
        if (plen > 4096 || i + plen + (has_no ? 20 : 16) > buf.size()) return false;
        std::string raw((const char*)buf.data() + i, plen);
        i += plen;
        while (!raw.empty() && raw.back() == '\0') raw.pop_back();
        int32_t no = k;
        if (has_no) {
            int32_t n = (int32_t)get_le32(buf.data() + i);
            i += 4;
            if (n - 1 >= 0) no = n - 1;
        }
        uint32_t u0 = get_le32(buf.data() + i);
        uint32_t u1 = get_le32(buf.data() + i + 4);
        uint32_t off = get_le32(buf.data() + i + 8);
        uint32_t size = get_le32(buf.data() + i + 12);
        i += 16;
        (void)name_len;
        (void)u0;
        (void)u1;
        AfaEntry& e = ar.afa[k];
        e.no = no;
        e.off = off;
        e.size = size;
        e.name_raw = raw;
        e.name = decode_name_any(raw);
    }
    return i == buf.size() || i == buf.size() - 0;
}

static bool load_afa(Archive& ar, std::string* err) {
    std::FILE* fp0 = open_file_utf8(ar.path.c_str(), "rb");
    if (!fp0) {
        if (err) *err = "cannot read " + ar.path;
        return false;
    }
#ifdef _WIN32
    _fseeki64(fp0, 0, SEEK_END);
    ar.file_size = (uint64_t)_ftelli64(fp0);
    _fseeki64(fp0, 0, SEEK_SET);
#else
    fseeko(fp0, 0, SEEK_END);
    ar.file_size = (uint64_t)ftello(fp0);
    fseeko(fp0, 0, SEEK_SET);
#endif
    std::vector<uint8_t> data;
    if (ar.file_size < 44 || ar.file_size > 0x7fffffffULL) {
        std::fclose(fp0);
        if (err) *err = "AFA too small/large: " + ar.path;
        return false;
    }
    size_t csz_probe = 0;
    {
        uint8_t h44[44];
        if (std::fread(h44, 1, 44, fp0) != 44) {
            std::fclose(fp0);
            if (err) *err = "AFA header read failed";
            return false;
        }
        csz_probe = (size_t)get_le32(h44 + 32);
    }
    size_t head_len = 44 + (csz_probe >= 16 ? csz_probe : 0) + 8;
    if (head_len > ar.file_size) head_len = (size_t)ar.file_size;
    data.resize(head_len);
    std::fseek(fp0, 0, SEEK_SET);
    data.resize(std::fread(data.data(), 1, data.size(), fp0));
    std::fclose(fp0);
    if (data.size() < 44 || std::memcmp(data.data(), "AFAH", 4) != 0) {
        if (err) *err = "not AFAH: " + ar.path;
        return false;
    }
    if (std::memcmp(data.data() + 8, "AlicArch", 8) != 0) {
        if (err) *err = "unsupported AFA3: " + ar.path;
        return false;
    }
    if (get_le32(data.data() + 4) != 0x1c || std::memcmp(data.data() + 28, "INFO", 4) != 0) {
        if (err) *err = "bad AFA header: " + ar.path;
        return false;
    }
    ar.version = (int)get_le32(data.data() + 16);
    ar.data_start = get_le32(data.data() + 24);
    uint32_t csz = get_le32(data.data() + 32) - 16;
    uint32_t usz = get_le32(data.data() + 36);
    uint32_t n = get_le32(data.data() + 40);
    if ((uint64_t)44 + csz > data.size() || n > 2000000) {
        if (err) *err = "bad AFA table: " + ar.path;
        return false;
    }
    std::vector<uint8_t> table;
    if (!sys4_zlib_inflate_impl(data.data() + 44, csz, table, usz) || table.size() != usz) {
        if (err) *err = "AFA table inflate failed: " + ar.path;
        return false;
    }
    ar.afa.resize(n);
    bool ok = parse_afa(table, ar, ar.version == 1);
    if (!ok) {
        // retry alternate layout
        for (auto& e : ar.afa) e = AfaEntry();
        ok = parse_afa(table, ar, ar.version != 1);
    }
    if (!ok) {
        // best-effort: parse as many as possible without "no"
        for (auto& e : ar.afa) e = AfaEntry();
        parse_afa(table, ar, false);
    }
    for (int k = 0; k < (int)ar.afa.size(); k++) {
        const AfaEntry& e = ar.afa[k];
        if (e.off == 0 && e.size == 0 && e.name.empty()) continue;
        ar.afa_name[sys4_norm_name(e.name)] = k;
        ar.afa_name[sys4_norm_name(basename_of(e.name))] = k;
        if (!ar.afa_num.count(e.no)) ar.afa_num[e.no] = k;
    }
    return true;
}

// ---------------------------------------------------------------- ALD
static bool load_ald(Archive& ar, std::string* err) {
    std::FILE* fp = open_file_utf8(ar.path.c_str(), "rb");
    if (!fp) {
        if (err) *err = "cannot open " + ar.path;
        return false;
    }
    std::fseek(fp, 0, SEEK_END);
    long long fsz = (long long)tell64(fp);
    ar.file_size = (uint64_t)fsz;
    std::fseek(fp, 0, SEEK_SET);
    uint8_t header[6] = {0};
    if (fsz < 6 || std::fread(header, 1, 6, fp) != 6) {
        std::fclose(fp);
        if (err) *err = "ALD too small";
        return false;
    }
    uint8_t magic[6] = {0, 0, 0, 0, 0, 0};
    if (header[2] != 0) {
        // detect obfuscation magic
        uint32_t link_end = get_le24(header + 3) << 8;
        int64_t prev = -1;
        std::vector<uint8_t> tbl((size_t)std::min<uint64_t>(link_end, (uint64_t)fsz));
        std::fseek(fp, 0, SEEK_SET);
        if (tbl.size() >= 6 && std::fread(tbl.data(), 1, tbl.size(), fp) == tbl.size()) {
            for (size_t i = 6; i + 3 <= tbl.size(); i += 3) {
                int64_t n = get_le24(tbl.data() + i);
                if (prev < n) {
                    prev = n;
                    continue;
                }
                uint32_t v = (uint32_t)((i + 0xff) >> 8);
                uint8_t b[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24)};
                magic[0] = (uint8_t)(header[0] - b[0]);
                magic[1] = (uint8_t)(header[1] - b[1]);
                magic[2] = (uint8_t)(header[2] - b[2]);
                break;
            }
        }
    }
    uint8_t h[6];
    for (int i = 0; i < 6; i++) h[i] = (uint8_t)(header[i] - magic[i]);
    uint32_t ptrsize = get_le24(h);
    int64_t mapend = (int64_t)get_le24(h + 3);
    int64_t mapsize = mapend - ptrsize;
    uint64_t filesize256 = ((uint64_t)fsz + 255) >> 8;
    if ((int64_t)ptrsize < 0 || mapsize < 0 || ptrsize > filesize256 + 8 || (uint64_t)mapsize > filesize256 + 8) {
        std::fclose(fp);
        if (err) *err = "bad ALD table sizes";
        return false;
    }
    // pointer table
    std::vector<uint8_t> pt((size_t)ptrsize * 256);
    std::fseek(fp, 0, SEEK_SET);
    if (!pt.empty() && std::fread(pt.data(), 1, pt.size(), fp) != pt.size()) {
        std::fclose(fp);
        if (err) *err = "ALD ptr table read failed";
        return false;
    }
    std::vector<uint32_t> ptrs(pt.size() / 3);
    for (size_t i = 0; i < ptrs.size(); i++) ptrs[i] = get_le24(pt.data() + i * 3) * 256u;
    // map table
    std::vector<uint8_t> mp((size_t)mapsize * 256);
    std::fseek(fp, (long)(ptrsize * 256), SEEK_SET);
    if (!mp.empty() && std::fread(mp.data(), 1, mp.size(), fp) != mp.size()) {
        std::fclose(fp);
        if (err) *err = "ALD map table read failed";
        return false;
    }
    size_t maxfile = mp.size() / 3;
    std::vector<int32_t> todo;
    todo.reserve(maxfile);
    for (size_t no = 0; no < maxfile; no++) {
        int disk = (int)mp[no * 3] - 1;
        int ptr = (int)get_le16(mp.data() + no * 3 + 1) - 1;
        if (disk < 0 || ptr < 0) continue;
        if ((size_t)ptr + 1 >= ptrs.size()) continue;
        uint32_t off = ptrs[ptr];
        uint32_t end = ptrs[ptr + 1];
        if (off == 0 || end <= off || (uint64_t)end > (uint64_t)fsz) continue;
        if ((uint64_t)off + 16 > (uint64_t)fsz) continue;
        todo.push_back((int32_t)no);
    }
    ar.ald.reserve(todo.size());
    for (int32_t no : todo) {
        int disk = (int)mp[(size_t)no * 3] - 1;
        int ptr = (int)get_le16(mp.data() + (size_t)no * 3 + 1) - 1;
        uint32_t off = ptrs[ptr];
        uint32_t end = ptrs[ptr + 1];
        uint8_t ih[16];
        seek64(fp, off);
        if (std::fread(ih, 1, 16, fp) != 16) continue;
        uint32_t hdr_size = get_le32(ih);
        uint32_t size = get_le32(ih + 4);
        if (hdr_size < 16 || hdr_size > 4096 || (uint64_t)off + hdr_size + size > (uint64_t)fsz || size > end - off) {
            // tolerate slightly loose sizes
            if (hdr_size < 16 || hdr_size > 4096) continue;
            if ((uint64_t)off + hdr_size > (uint64_t)fsz) continue;
        }
        std::string nm;
        if (hdr_size > 16) {
            nm.resize(hdr_size - 16);
            seek64(fp, off + 16);
            if (std::fread(&nm[0], 1, nm.size(), fp) != nm.size()) nm.clear();
        }
        size_t z = nm.find('\0');
        if (z != std::string::npos) nm.resize(z);
        AldEntry e;
        e.disk = (uint32_t)disk;
        e.no = (uint32_t)no;
        e.off = off + hdr_size;
        e.size = size;
        e.hdr_size = hdr_size;
        e.name_raw = nm;
        e.name = decode_name_any(nm);
        ar.ald.push_back(e);
    }
    std::fclose(fp);
    for (int k = 0; k < (int)ar.ald.size(); k++) {
        const AldEntry& e = ar.ald[k];
        if (!e.name.empty()) {
            ar.ald_name[sys4_norm_name(e.name)] = k;
            ar.ald_name[sys4_norm_name(basename_of(e.name))] = k;
        }
        ar.ald_num[(int)e.no] = k;
    }
    return true;
}

// ---------------------------------------------------------------- ArchiveSet
static bool read_file_region(const std::string& path, uint64_t off, uint32_t size, std::vector<uint8_t>& out) {
    std::FILE* fp = open_file_utf8(path.c_str(), "rb");
    if (!fp) return false;
#ifdef _WIN32
    if (_fseeki64(fp, (__int64)off, SEEK_SET) != 0) {
#else
    if (fseeko(fp, (off_t)off, SEEK_SET) != 0) {
#endif
        std::fclose(fp);
        return false;
    }
    out.resize(size);
    bool ok = size == 0 || std::fread(out.data(), 1, size, fp) == size;
    std::fclose(fp);
    if (!ok) out.clear();
    return ok;
}

bool ArchiveSet::read_range(const std::string& path, uint64_t off, uint32_t size, std::vector<uint8_t>& out) const {
    return read_file_region(path, off, size, out);
}

bool ArchiveSet::scan_dir(const std::string& dir_in, std::string* err) {
    root = dir_in;
    archives.clear();
    loose_.clear();
    // recursive listing of loose files (depth <= 2) via fsutil
    struct Item { std::string rel; int depth; };
    std::vector<Item> stack;
    stack.push_back({"", 0});
    std::vector<std::string> names;
    while (!stack.empty()) {
        Item it = stack.back();
        stack.pop_back();
        std::string full = it.rel.empty() ? root : root + "/" + it.rel;
        std::vector<DirEntry> ents;
        if (!list_dir_utf8(full, ents)) continue;
        std::sort(ents.begin(), ents.end(), [](const DirEntry& a, const DirEntry& b) { return a.name < b.name; });
        for (const DirEntry& e : ents) {
            std::string rel = it.rel.empty() ? e.name : it.rel + "/" + e.name;
            if (e.is_dir) {
                if (it.depth < 2) stack.push_back({rel, it.depth + 1});
                continue;
            }
            names.push_back(rel);
        }
    }
    std::vector<std::string> files;
    for (const auto& rel : names) {
        std::string ext = lower_ext(rel);
        std::string base = basename_of(rel);
        if (ext == ".afa") {
            Archive ar;
            ar.path = root + "/" + rel;
            ar.kind = 0;
            std::string e2;
            if (load_afa(ar, &e2)) archives.push_back(std::move(ar));
            continue;
        }
        if (ext == ".ald") {
            Archive ar;
            ar.path = root + "/" + rel;
            ar.kind = 1;
            std::string e2;
            if (load_ald(ar, &e2)) archives.push_back(std::move(ar));
            continue;
        }
        (void)base;
        loose_[sys4_norm_name(rel)].push_back(rel);
        std::string bn = sys4_norm_name(basename_of(rel));
        if (sys4_norm_name(rel) != bn) loose_[bn].push_back(rel);
    }
    if (archives.empty() && names.empty()) {
        if (err) *err = "no files in " + root;
        return false;
    }
    return true;
}

const Archive* ArchiveSet::find_archive(const std::string& base) const {
    std::string want = sys4_norm_name(base);
    for (const auto& a : archives) {
        std::string fn = sys4_norm_name(basename_of(a.path));
        if (fn == want) return &a;
        // allow "Rance01BA" match "Rance01BA.ald"
        size_t dot = fn.find_last_of('.');
        if (dot != std::string::npos && fn.substr(0, dot) == want) return &a;
    }
    return nullptr;
}

bool ArchiveSet::read_loose(const std::string& name, std::vector<uint8_t>& out) {
    std::string key = sys4_norm_name(name);
    auto it = loose_.find(key);
    if (it == loose_.end()) {
        // try basename
        std::string bn = sys4_norm_name(basename_of(name));
        if (bn != key) it = loose_.find(bn);
    }
    if (it == loose_.end() || it->second.empty()) return false;
    for (const auto& rel : it->second) {
        if (read_file_utf8(root + "/" + rel, out)) return true;
    }
    return false;
}

bool ArchiveSet::file_exists(const std::string& name) {
    std::string key = sys4_norm_name(name);
    for (const auto& a : archives) {
        if (a.kind == 0 && a.afa_name.count(key)) return true;
        if (a.kind == 1 && a.ald_name.count(key)) return true;
    }
    auto it = loose_.find(key);
    if (it != loose_.end() && !it->second.empty()) return true;
    std::string bn = sys4_norm_name(basename_of(name));
    it = loose_.find(bn);
    return it != loose_.end() && !it->second.empty();
}

bool ArchiveSet::read_file(const std::string& name, std::vector<uint8_t>& out) {
    std::string key = sys4_norm_name(name);
    std::string bn = sys4_norm_name(basename_of(name));
    // 1) loose files first (patches override archive data)
    if (read_loose(name, out)) return true;
    // 2) AFA / ALD
    for (const auto& a : archives) {
        if (a.kind == 0) {
            auto it = a.afa_name.find(key);
            if (it == a.afa_name.end() && bn != key) it = a.afa_name.find(bn);
            if (it != a.afa_name.end()) {
                const AfaEntry& e = a.afa[it->second];
                if (read_range(a.path, a.data_start + e.off, e.size, out)) return true;
            }
        } else {
            auto it = a.ald_name.find(key);
            if (it == a.ald_name.end() && bn != key) it = a.ald_name.find(bn);
            if (it != a.ald_name.end()) {
                const AldEntry& e = a.ald[it->second];
                if (read_range(a.path, e.off, e.size, out)) return true;
            }
        }
    }
    return false;
}

bool ArchiveSet::read_afa_number(const std::string& archive_base, int no, std::vector<uint8_t>& out) {
    const Archive* ar = find_archive(archive_base);
    if (!ar || ar->kind != 0) {
        // fallback: search all afa archives
        for (const auto& a : archives) {
            if (a.kind != 0) continue;
            auto it = a.afa_num.find(no);
            if (it != a.afa_num.end()) return read_range(a.path, a.data_start + a.afa[it->second].off, a.afa[it->second].size, out);
        }
        return false;
    }
    auto it = ar->afa_num.find(no);
    if (it == ar->afa_num.end()) return false;
    return read_range(ar->path, ar->data_start + ar->afa[it->second].off, ar->afa[it->second].size, out);
}

bool ArchiveSet::read_ald_number(const std::string& archive_base, int no, std::vector<uint8_t>& out) {
    const Archive* ar = find_archive(archive_base);
    if (ar && ar->kind == 1) {
        auto it = ar->ald_num.find(no);
        if (it != ar->ald_num.end()) return read_range(ar->path, ar->ald[it->second].off, ar->ald[it->second].size, out);
        return false;
    }
    for (const auto& a : archives) {
        if (a.kind != 1) continue;
        auto it = a.ald_num.find(no);
        if (it != a.ald_num.end()) return read_range(a.path, a.ald[it->second].off, a.ald[it->second].size, out);
    }
    return false;
}

// ---------------------------------------------------------------- QNT codec
bool decode_qnt(const uint8_t* data, size_t size, Image& out, std::string* err) {
    if (size < 48 || std::memcmp(data, "QNT\0", 4) != 0) {
        if (err) *err = "not QNT";
        return false;
    }
    uint32_t rsv0 = get_le32(data + 4);
    uint32_t hdr_size, w, h, bpp, pixel_size, alpha_size;
    if (rsv0 == 0) {
        hdr_size = 48;
        w = get_le32(data + 16);
        h = get_le32(data + 20);
        bpp = get_le32(data + 24);
        pixel_size = get_le32(data + 32);
        alpha_size = get_le32(data + 36);
    } else {
        hdr_size = get_le32(data + 8);
        w = get_le32(data + 20);
        h = get_le32(data + 24);
        bpp = get_le32(data + 28);
        pixel_size = get_le32(data + 36);
        alpha_size = get_le32(data + 40);
    }
    if (w == 0 || h == 0 || w > 8192 || h > 8192) {
        if (err) *err = "QNT bad size";
        return false;
    }
    if (hdr_size < 16 || (uint64_t)hdr_size + pixel_size + alpha_size > size) {
        if (err) *err = "QNT truncated";
        return false;
    }
    std::vector<uint8_t> raw;
    size_t hint = (size_t)(w + 1) * (h + 1) * 3 + 5 * 1024;
    if (!sys4_zlib_inflate_impl(data + hdr_size, pixel_size, raw, hint)) {
        if (err) *err = "QNT pixel inflate failed";
        return false;
    }
    std::vector<uint8_t> pic((size_t)w * h * 3, 0);
    size_t j = 0;
    auto at = [&](size_t idx) -> uint8_t { return idx < raw.size() ? raw[idx] : 0; };
    for (int i = 2; i >= 0; i--) {
        int y = 0;
        for (; y < (int)h - 1; y += 2) {
            int x = 0;
            for (; x < (int)w - 1; x += 2) {
                pic[((size_t)y * w + x) * 3 + i] = at(j);
                pic[((size_t)(y + 1) * w + x) * 3 + i] = at(j + 1);
                pic[((size_t)y * w + x + 1) * 3 + i] = at(j + 2);
                pic[((size_t)(y + 1) * w + x + 1) * 3 + i] = at(j + 3);
                j += 4;
            }
            if (x != (int)w) {
                pic[((size_t)y * w + x) * 3 + i] = at(j);
                pic[((size_t)(y + 1) * w + x) * 3 + i] = at(j + 1);
                j += 4;
            }
        }
        if (y != (int)h) {
            int x = 0;
            for (; x < (int)w - 1; x += 2) {
                pic[((size_t)y * w + x) * 3 + i] = at(j);
                pic[((size_t)y * w + x + 1) * 3 + i] = at(j + 2);
                j += 4;
            }
            if (x != (int)w) {
                pic[((size_t)y * w + x) * 3 + i] = at(j);
                j += 4;
            }
        }
    }
    if (w > 1) {
        for (uint32_t x = 1; x < w; x++)
            for (int c = 0; c < 3; c++) {
                uint8_t& p = pic[(x * 3) + c];
                p = (uint8_t)(pic[((x - 1) * 3) + c] - p);
            }
    }
    if (h > 1) {
        for (uint32_t y = 1; y < h; y++) {
            for (int c = 0; c < 3; c++) {
                size_t idx = ((size_t)y * w) * 3 + c;
                uint8_t p = pic[idx];
                pic[idx] = (uint8_t)(pic[idx - (size_t)w * 3] - p);
            }
            for (uint32_t x = 1; x < w; x++) {
                for (int c = 0; c < 3; c++) {
                    size_t idx = ((size_t)y * w + x) * 3 + c;
                    int py = pic[idx - (size_t)w * 3];
                    int px = pic[idx - 3];
                    pic[idx] = (uint8_t)(((py + px) >> 1) - pic[idx]);
                }
            }
        }
    }
    std::vector<uint8_t> alpha;
    if (alpha_size) {
        std::vector<uint8_t> araw;
        if (!sys4_zlib_inflate_impl(data + hdr_size + pixel_size, alpha_size, araw, (size_t)(w + 1) * (h + 1) + 5 * 1024)) {
            if (err) *err = "QNT alpha inflate failed";
            return false;
        }
        alpha.assign((size_t)w * h, 0);
        auto aat = [&](size_t idx) -> uint8_t { return idx < araw.size() ? araw[idx] : 0; };
        size_t i = 1;
        if (w > 1) {
            alpha[0] = aat(0);
            for (uint32_t x = 1; x < w; x++) {
                alpha[x] = (uint8_t)(alpha[x - 1] - aat(i));
                i++;
            }
            if (w % 2) i++;
        }
        if (h > 1) {
            for (uint32_t y = 1; y < h; y++) {
                alpha[(size_t)y * w] = (uint8_t)(alpha[(size_t)(y - 1) * w] - aat(i));
                i++;
                for (uint32_t x = 1; x < w; x++) {
                    int pax = alpha[(size_t)y * w + x - 1];
                    int pay = alpha[(size_t)(y - 1) * w + x];
                    alpha[(size_t)y * w + x] = (uint8_t)(((pax + pay) >> 1) - aat(i));
                    i++;
                }
                if (w % 2) i++;
            }
        }
    }
    out.width = (int)w;
    out.height = (int)h;
    out.has_alpha = alpha_size > 0;
    out.bgra.assign((size_t)w * h * 4, 255);
    for (size_t p = 0; p < (size_t)w * h; p++) {
        out.bgra[p * 4 + 0] = pic[p * 3 + 2];
        out.bgra[p * 4 + 1] = pic[p * 3 + 1];
        out.bgra[p * 4 + 2] = pic[p * 3 + 0];
        out.bgra[p * 4 + 3] = alpha.empty() ? 255 : alpha[p];
    }
    return true;
}

// Truevision TGA: Rance8/Rance9 CG archives ship CG*.tga (24/32-bit truecolor,
// RLE or uncompressed, optionally colormapped). Output BGRA with top-down rows.
static bool decode_tga(const std::vector<uint8_t>& d, Image& out) {
    if (d.size() < 18) return false;
    int idlen = d[0], cmap = d[1], type = d[2];
    if (!(type == 1 || type == 2 || type == 3 || type == 9 || type == 10 || type == 11)) return false;
    if (cmap != 0 && cmap != 1) return false;
    int cmap_first = d[3] | (d[4] << 8);
    int cmap_len = d[5] | (d[6] << 8);
    int cmap_bits = d[7];
    int w = d[12] | (d[13] << 8), h = d[14] | (d[15] << 8);
    int bpp = d[16], desc = d[17];
    if (w <= 0 || h <= 0 || w > 8192 || h > 8192) return false;
    if (bpp != 8 && bpp != 15 && bpp != 16 && bpp != 24 && bpp != 32) return false;
    bool rle = type >= 9;
    int base_type = type >= 9 ? type - 8 : type;
    size_t pos = 18 + (size_t)idlen;
    if (pos > d.size()) return false;
    std::vector<uint8_t> pal;
    if (cmap) {
        if (cmap_bits != 15 && cmap_bits != 16 && cmap_bits != 24 && cmap_bits != 32) return false;
        size_t cb = (size_t)cmap_len * (cmap_bits / 8);
        if (pos + cb > d.size()) return false;
        pal.resize((size_t)cmap_len * 4);
        for (int i = 0; i < cmap_len; i++) {
            const uint8_t* p = &d[pos + (size_t)i * (cmap_bits / 8)];
            if (cmap_bits == 24 || cmap_bits == 32) {
                pal[i * 4 + 0] = p[0]; pal[i * 4 + 1] = p[1]; pal[i * 4 + 2] = p[2];
                pal[i * 4 + 3] = cmap_bits == 32 ? p[3] : 255;
            } else {
                int v = p[0] | (p[1] << 8);
                pal[i * 4 + 0] = (uint8_t)((v & 31) * 255 / 31);
                pal[i * 4 + 1] = (uint8_t)(((v >> 5) & 31) * 255 / 31);
                pal[i * 4 + 2] = (uint8_t)(((v >> 10) & 31) * 255 / 31);
                pal[i * 4 + 3] = 255;
            }
        }
        pos += cb;
    }
    int bypp = (bpp + 7) / 8;
    size_t npx = (size_t)w * h;
    std::vector<uint8_t> raw(npx * 4, 0);
    auto decode_px = [&](const uint8_t* p, uint8_t* o) {
        if (base_type == 3) { o[0] = o[1] = o[2] = p[0]; o[3] = 255; return; }
        if (base_type == 1) {
            int idx = bpp == 8 ? p[0] : (p[0] | (p[1] << 8));
            idx -= cmap_first;
            if (idx < 0 || idx >= (int)pal.size() / 4) { o[0] = o[1] = o[2] = 0; o[3] = 255; return; }
            std::memcpy(o, &pal[(size_t)idx * 4], 4);
            return;
        }
        if (bpp == 15 || bpp == 16) {
            int v = p[0] | (p[1] << 8);
            o[0] = (uint8_t)((v & 31) * 255 / 31);
            o[1] = (uint8_t)(((v >> 5) & 31) * 255 / 31);
            o[2] = (uint8_t)(((v >> 10) & 31) * 255 / 31);
            o[3] = 255;
        } else if (bpp == 24) {
            o[0] = p[0]; o[1] = p[1]; o[2] = p[2]; o[3] = 255;
        } else {
            o[0] = p[0]; o[1] = p[1]; o[2] = p[2]; o[3] = p[3];
        }
    };
    size_t idx = 0;
    if (!rle) {
        if (pos + npx * (size_t)bypp > d.size()) return false;
        for (size_t i = 0; i < npx; i++) decode_px(&d[pos + i * (size_t)bypp], &raw[i * 4]);
    } else {
        while (idx < npx) {
            if (pos >= d.size()) return false;
            uint8_t hd = d[pos++];
            int cnt = (hd & 0x7f) + 1;
            if (hd & 0x80) {
                if (pos + (size_t)bypp > d.size()) return false;
                uint8_t px[4];
                decode_px(&d[pos], px);
                pos += bypp;
                for (int c = 0; c < cnt && idx < npx; c++, idx++) std::memcpy(&raw[idx * 4], px, 4);
            } else {
                if (pos + (size_t)cnt * (size_t)bypp > d.size()) return false;
                for (int c = 0; c < cnt && idx < npx; c++, idx++) { decode_px(&d[pos], &raw[idx * 4]); pos += bypp; }
            }
        }
    }
    bool top = (desc & 0x20) != 0;
    bool right = (desc & 0x10) != 0;
    out.width = w;
    out.height = h;
    out.has_alpha = bpp == 32 && (desc & 0x0f) != 0;
    out.bgra.assign(npx * 4, 255);
    for (int y = 0; y < h; y++) {
        int sy = top ? y : (h - 1 - y);
        for (int x = 0; x < w; x++) {
            int sx = right ? (w - 1 - x) : x;
            std::memcpy(&out.bgra[((size_t)y * w + x) * 4], &raw[((size_t)sy * w + sx) * 4], 4);
        }
    }
    if (bpp == 32 && !out.has_alpha)
        for (size_t i = 0; i < npx; i++) out.bgra[i * 4 + 3] = 255;
    return true;
}

bool decode_sys4_image(const std::vector<uint8_t>& data, Image& out, std::string* err) {
    if (data.size() >= 4 && std::memcmp(data.data(), "QNT\0", 4) == 0) return decode_qnt(data.data(), data.size(), out, err);
    if (decode_image_auto(data.data(), data.size(), out, err)) return true;
    // "CG" raw format (System4 uncompressed 24/32bpp): header "CG\0\0" ...
    if (data.size() >= 32 && data[0] == 'C' && data[1] == 'G' && data[2] == 0 && data[3] == 0) {
        uint32_t hdr = get_le32(data.data() + 4);
        uint32_t w = get_le32(data.data() + 8);
        uint32_t h = get_le32(data.data() + 12);
        uint32_t bpp = get_le32(data.data() + 16);
        if (w > 0 && h > 0 && w <= 8192 && h <= 8192 && (bpp == 24 || bpp == 32) && hdr < data.size()) {
            size_t need = (size_t)w * h * (bpp / 8);
            if (hdr + need <= data.size()) {
                out.width = (int)w;
                out.height = (int)h;
                out.has_alpha = bpp == 32;
                out.bgra.resize((size_t)w * h * 4);
                const uint8_t* src = data.data() + hdr;
                for (size_t p = 0; p < (size_t)w * h; p++) {
                    out.bgra[p * 4 + 0] = src[p * (bpp / 8) + 0];
                    out.bgra[p * 4 + 1] = src[p * (bpp / 8) + 1];
                    out.bgra[p * 4 + 2] = src[p * (bpp / 8) + 2];
                    out.bgra[p * 4 + 3] = bpp == 32 ? src[p * 4 + 3] : 255;
                }
                return true;
            }
        }
    }
    if (decode_tga(data, out)) return true;
    if (err) *err = "unsupported image format";
    return false;
}

bool decode_bgi_file(const std::vector<uint8_t>&, Image&, std::string*) { return false; }

}  // namespace sys4
}  // namespace vgemu
