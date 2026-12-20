// VGEmu core — ChihanaPackerVer2.0 `.chs` 只读读取（合成约定 "CHSPACK2"；未对真实包验证，详见 chihanapack.h）
#include "vgemu/chihanapack.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <limits>
#include <utility>

#include "vgemu/fsutil.h"

namespace vgemu {
namespace {

uint32_t le32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
void put32(std::vector<uint8_t>& b, size_t off, uint32_t v) {
    b[off + 0] = (uint8_t)(v & 0xFF);
    b[off + 1] = (uint8_t)((v >> 8) & 0xFF);
    b[off + 2] = (uint8_t)((v >> 16) & 0xFF);
    b[off + 3] = (uint8_t)((v >> 24) & 0xFF);
}
bool seek_abs(std::FILE* fp, uint64_t off) {
#ifdef _WIN32
    return _fseeki64(fp, (long long)off, SEEK_SET) == 0;
#else
    if (off > (uint64_t)std::numeric_limits<long>::max()) return false;
    return fseeko(fp, (off_t)off, SEEK_SET) == 0;
#endif
}
bool read_at(std::FILE* fp, uint64_t off, void* dst, size_t n) {
    if (n == 0) return true;
    if (!seek_abs(fp, off)) return false;
    return std::fread(dst, 1, n, fp) == n;
}
std::string normalize_key(const std::string& path) {
    std::string out;
    out.reserve(path.size());
    for (char c : path) {
        if (c == '\\') out.push_back('/');
        else if (c >= 'A' && c <= 'Z') out.push_back((char)(c - 'A' + 'a'));
        else out.push_back(c);
    }
    while (!out.empty() && out.front() == '/') out.erase(out.begin());
    return out;
}
bool valid_rel_path(const std::string& p) {
    if (p.empty() || p.size() > 1024 || p[0] == '/' || p.find(':') != std::string::npos) return false;
    size_t start = 0;
    while (start <= p.size()) {
        size_t slash = p.find_first_of("/\\", start);
        std::string seg = p.substr(start, slash == std::string::npos ? std::string::npos : slash - start);
        if (seg == ".." || seg == ".") return false;
        for (unsigned char c : seg) if (c < 0x20 || c == 0x7F) return false;
        if (slash == std::string::npos) break;
        start = slash + 1;
    }
    return true;
}
bool str_equal_ci(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        unsigned char x = (unsigned char)a[i], y = (unsigned char)b[i];
        if (x >= 'A' && x <= 'Z') x = (unsigned char)(x - 'A' + 'a');
        if (y >= 'A' && y <= 'Z') y = (unsigned char)(y - 'A' + 'a');
        if (x != y) return false;
    }
    return true;
}

}  // namespace

struct ChihanaPackArchive::Impl {
    ChihanaPackInfo info;
    std::vector<ChihanaPackEntry> entries;
    std::vector<std::string> keys;
};

ChihanaPackArchive::ChihanaPackArchive() : impl_(new Impl()) {}
ChihanaPackArchive::~ChihanaPackArchive() = default;

void ChihanaPackArchive::close() {
    if (!impl_) return;
    *impl_ = Impl();
}

bool ChihanaPackArchive::is_open() const { return impl_ && !impl_->info.path.empty(); }
const ChihanaPackInfo& ChihanaPackArchive::info() const { return impl_->info; }
size_t ChihanaPackArchive::size() const { return impl_->entries.size(); }
const std::vector<ChihanaPackEntry>& ChihanaPackArchive::entries() const { return impl_->entries; }

bool ChihanaPackArchive::open(const std::string& path, std::string* err) {
    close();
    auto fail = [err](const std::string& msg) { if (err) *err = msg; return false; };
    if (path.size() >= 4) {
        std::string tail = path.substr(path.size() - 4);
        for (auto& c : tail) c = (char)std::tolower((unsigned char)c);
        if (tail == ".exe") {
            return fail("chihanapack: .exe is not a CHSPACK2 package (use evb.h for Enigma Virtual Box containers; "
                        "protected executables are out of scope)");
        }
    }
    std::FILE* fp = open_file_utf8(path, "rb");
    if (!fp) return fail("cannot open chs package: " + path);
    uint64_t fsz = 0;
#ifdef _WIN32
    _fseeki64(fp, 0, SEEK_END);
    __int64 n = _ftelli64(fp);
#else
    fseeko(fp, 0, SEEK_END);
    off_t n = ftello(fp);
#endif
    if (n < 0) { std::fclose(fp); return fail("cannot determine chs package size"); }
    fsz = (uint64_t)n;
    auto close_fail = [&](const std::string& msg) { std::fclose(fp); return fail(msg); };
    if (fsz < 64) return close_fail("chs package too small for CHSPACK2 header");
    uint8_t h[64];
    if (!read_at(fp, 0, h, 64)) return close_fail("cannot read CHSPACK2 header");
    if (std::memcmp(h, "CHSPACK2", 8) != 0) {
        return close_fail("not a CHSPACK2 package (no CHSPACK2 magic; real ChihanaPackerVer2.0 layout unknown → unsupported)");
    }
    uint32_t version = le32(h + 8);
    uint32_t header_size = le32(h + 12);
    uint32_t entry_count = le32(h + 16);
    uint32_t entry_table_offset = le32(h + 20);
    uint32_t string_table_offset = le32(h + 24);
    uint32_t string_table_size = le32(h + 28);
    uint32_t flags = le32(h + 36);
    (void)le32(h + 32);  // data_offset：合成约定中条目按绝对偏移引用，此处仅保留头字段语义
    std::string producer((const char*)h + 40, 24);
    while (!producer.empty() && producer.back() == '\0') producer.pop_back();
    if (version != 2 || header_size < 64) return close_fail("unsupported CHSPACK2 version/header size");
    if (entry_count > 200000) return close_fail("CHSPACK2 entry count exceeds 200000");
    uint64_t table_bytes = (uint64_t)entry_count * 40;
    if ((uint64_t)entry_table_offset > fsz || table_bytes > fsz - entry_table_offset)
        return close_fail("CHSPACK2 entry table runs past end of file");
    if ((uint64_t)string_table_offset > fsz || (uint64_t)string_table_size > fsz - string_table_offset)
        return close_fail("CHSPACK2 string table runs past end of file");
    std::vector<uint8_t> table((size_t)table_bytes);
    if (table_bytes && !read_at(fp, entry_table_offset, table.data(), (size_t)table_bytes))
        return close_fail("cannot read CHSPACK2 entry table");
    std::vector<uint8_t> strings((size_t)string_table_size);
    if (string_table_size && !read_at(fp, string_table_offset, strings.data(), (size_t)string_table_size))
        return close_fail("cannot read CHSPACK2 string table");
    auto get_string = [&strings](uint32_t off, std::string& out) -> bool {
        if (off >= strings.size()) return false;
        size_t end = off;
        while (end < strings.size() && strings[end] != 0) ++end;
        if (end >= strings.size()) return false;  // unterminated
        out.assign((const char*)strings.data() + off, end - off);
        return true;
    };
    Impl fresh;
    fresh.info.path = path;
    fresh.info.file_size = fsz;
    fresh.info.version = version;
    fresh.info.producer = producer;
    fresh.info.entry_count = entry_count;
    fresh.info.flags = flags;
    fresh.entries.reserve(entry_count);
    for (uint32_t i = 0; i < entry_count; ++i) {
        const uint8_t* e = table.data() + (size_t)i * 40;
        uint32_t name_off = le32(e + 0), view_off = le32(e + 4), off = le32(e + 8);
        uint32_t stored = le32(e + 12), orig = le32(e + 16), method = le32(e + 20), eflags = le32(e + 24);
        ChihanaPackEntry ce;
        if (!get_string(name_off, ce.name)) return close_fail("CHSPACK2 entry " + std::to_string(i) + " has an invalid name offset");
        if (!get_string(view_off, ce.view)) return close_fail("CHSPACK2 entry " + std::to_string(i) + " has an invalid view offset");
        ce.flags = eflags;
        ce.method = method;
        ce.original_size = orig;
        ce.stored_size = stored;
        ce.data_offset = off;
        if (ce.view.empty()) ce.view = ChihanaPackArchive::default_view();
        if (!valid_rel_path(ce.name)) {
            ce.unavailable_reason = "CHSPACK2 entry has an unsafe virtual path";
        } else if (method != 0) {
            ce.unavailable_reason = "unsupported CHSPACK2 storage method " + std::to_string(method);
        } else if (stored != orig) {
            ce.unavailable_reason = "CHSPACK2 method 0 entry has stored_size != original_size";
        } else if ((uint64_t)off > fsz || (uint64_t)stored > fsz - off) {
            ce.unavailable_reason = "CHSPACK2 entry payload runs past end of file";
        }
        fresh.keys.push_back(normalize_key(ce.name));
        fresh.entries.push_back(std::move(ce));
    }
    std::fclose(fp);
    *impl_ = std::move(fresh);
    if (err) err->clear();
    return true;
}

std::vector<std::string> ChihanaPackArchive::views() const {
    std::vector<std::string> out;
    for (const auto& e : impl_->entries) {
        if (std::find(out.begin(), out.end(), e.view) == out.end()) out.push_back(e.view);
    }
    return out;
}

std::vector<size_t> ChihanaPackArchive::entries_in_view(const std::string& view) const {
    std::string want = view.empty() ? std::string(default_view()) : view;
    std::vector<size_t> out;
    for (size_t i = 0; i < impl_->entries.size(); ++i) {
        if (str_equal_ci(impl_->entries[i].view, want)) out.push_back(i);
    }
    return out;
}

int ChihanaPackArchive::find(const std::string& name) const {
    std::string key = normalize_key(name);
    for (size_t i = 0; i < impl_->keys.size(); ++i) if (impl_->keys[i] == key) return (int)i;
    return -1;
}

bool ChihanaPackArchive::read(size_t index, std::vector<uint8_t>& out, std::string* err) const {
    if (!is_open()) { if (err) *err = "chs package not open"; return false; }
    if (index >= impl_->entries.size()) { if (err) *err = "chs entry index out of range"; return false; }
    const ChihanaPackEntry& e = impl_->entries[index];
    if (!e.unavailable_reason.empty()) { if (err) *err = e.unavailable_reason + ": " + e.name; return false; }
    if (e.original_size > ((uint64_t)1 << 31)) { if (err) *err = "chs entry exceeds 2 GiB safety limit: " + e.name; return false; }
    std::FILE* fp = open_file_utf8(impl_->info.path, "rb");
    if (!fp) { if (err) *err = "cannot reopen chs package"; return false; }
    std::vector<uint8_t> buf((size_t)e.stored_size);
    bool ok = e.stored_size == 0 || read_at(fp, e.data_offset, buf.data(), (size_t)e.stored_size);
    std::fclose(fp);
    if (!ok) { if (err) *err = "cannot read chs entry payload: " + e.name; return false; }
    if (buf.size() != e.original_size) { if (err) *err = "chs entry size mismatch: " + e.name; return false; }
    out = std::move(buf);
    if (err) err->clear();
    return true;
}

bool ChihanaPackArchive::read_by_name(const std::string& name, std::vector<uint8_t>& out, std::string* err) const {
    int idx = find(name);
    if (idx < 0) { if (err) *err = "chs entry not found: " + name; return false; }
    return read((size_t)idx, out, err);
}

std::shared_ptr<ChihanaPackArchive> chihanapack_open_shared(const std::string& path, std::string* err) {
    auto archive = std::make_shared<ChihanaPackArchive>();
    if (!archive->open(path, err)) return nullptr;
    return archive;
}

std::vector<OverlayEntry> chihanapack_overlay_entries(const std::shared_ptr<ChihanaPackArchive>& archive,
                                                      const std::string& view, bool include_optional) {
    std::vector<OverlayEntry> out;
    if (!archive) return out;
    const auto& entries = archive->entries();
    std::vector<size_t> idx;
    if (include_optional) {
        idx.resize(entries.size());
        for (size_t i = 0; i < entries.size(); ++i) idx[i] = i;
    } else {
        idx = archive->entries_in_view(view);
    }
    for (size_t i : idx) {
        const auto& ce = entries[i];
        if (!ce.unavailable_reason.empty()) {
            OverlayEntry e;
            e.path = ce.name.empty() ? ("__audit_unaddressable__/record_" + std::to_string(i)) : ce.name;
            e.size = ce.original_size;
            e.unavailable_reason = ce.unavailable_reason;
            out.push_back(std::move(e));
            continue;
        }
        OverlayEntry e;
        e.path = ce.name;
        e.size = ce.original_size;
        e.read = [archive, i](std::vector<uint8_t>& bytes) { return archive->read(i, bytes); };
        out.push_back(std::move(e));
    }
    return out;
}

bool chihanapack_mount(const std::shared_ptr<ChihanaPackArchive>& archive, OverlaySource& overlay,
                       const std::string& layer_name, int priority, const std::string& view, std::string* err) {
    if (!archive || !archive->is_open()) { if (err) *err = "chs package is not open"; return false; }
    return overlay.add_entries(layer_name, priority, chihanapack_overlay_entries(archive, view, false), err);
}

std::string chihanapack_probe(const std::string& path) {
    std::FILE* fp = open_file_utf8(path, "rb");
    if (!fp) return "not-found";
    uint8_t head[65536];
    size_t got = std::fread(head, 1, sizeof(head), fp);
    std::fclose(fp);
    if (got >= 4 && std::memcmp(head, "EVB\0", 4) == 0) return "evb";
    if (got >= 8 && std::memcmp(head, "CHSPACK2", 8) == 0) return "chihanapack-synthetic";
    if (got >= 12 && std::memcmp(head, "BURIKO ARC20", 12) == 0) return "bgi-arc20";
    static const char kName[] = "ChihanaPacker";
    if (got >= sizeof(kName) - 1) {
        for (size_t i = 0; i + sizeof(kName) - 1 <= got; ++i) {
            if (std::memcmp(head + i, kName, sizeof(kName) - 1) == 0) return "chihanapacker-unrecognized-layout";
        }
    }
    return "unknown";
}

bool chihanapack_build_synthetic(const std::vector<ChihanaPackBuildEntry>& entries,
                                 std::vector<uint8_t>& out, std::string* err) {
    auto fail = [err](const std::string& msg) { if (err) *err = msg; return false; };
    if (entries.size() > 200000) return fail("too many synthetic entries");
    for (const auto& e : entries) {
        if (!valid_rel_path(e.name)) return fail("synthetic entry has invalid name: " + e.name);
        if (e.data.size() > 0xFFFFFFFFull) return fail("synthetic entry data too large");
    }
    std::vector<uint8_t> strings;
    auto add_string = [&strings](const std::string& s) -> uint32_t {
        uint32_t off = (uint32_t)strings.size();
        strings.insert(strings.end(), s.begin(), s.end());
        strings.push_back(0);
        return off;
    };
    std::vector<uint32_t> name_offs, view_offs;
    for (const auto& e : entries) {
        name_offs.push_back(add_string(e.name));
        view_offs.push_back(add_string(e.view.empty() ? std::string(ChihanaPackArchive::default_view()) : e.view));
    }
    uint32_t header_size = 64;
    uint32_t entry_table_offset = header_size;
    uint32_t string_table_offset = entry_table_offset + (uint32_t)entries.size() * 40;
    uint32_t string_table_size = (uint32_t)strings.size();
    uint32_t data_offset = string_table_offset + string_table_size;
    if (data_offset % 16) data_offset += 16 - (data_offset % 16);
    uint64_t total = data_offset;
    for (const auto& e : entries) total += e.data.size();
    if (total > 0xFFFFFFFFull) return fail("synthetic package exceeds 4 GiB offsets");
    out.assign((size_t)total, 0);
    std::memcpy(out.data(), "CHSPACK2", 8);
    put32(out, 8, 2);
    put32(out, 12, header_size);
    put32(out, 16, (uint32_t)entries.size());
    put32(out, 20, entry_table_offset);
    put32(out, 24, string_table_offset);
    put32(out, 28, string_table_size);
    put32(out, 32, data_offset);
    put32(out, 36, 0);
    std::memcpy(out.data() + 40, "ChihanaPackerVer2.0", 19);
    if (string_table_size) std::memcpy(out.data() + string_table_offset, strings.data(), string_table_size);
    uint32_t cursor = data_offset;
    for (size_t i = 0; i < entries.size(); ++i) {
        uint8_t* e = out.data() + entry_table_offset + i * 40;
        put32(out, (size_t)(e - out.data()) + 0, name_offs[i]);
        put32(out, (size_t)(e - out.data()) + 4, view_offs[i]);
        put32(out, (size_t)(e - out.data()) + 8, cursor);
        put32(out, (size_t)(e - out.data()) + 12, (uint32_t)entries[i].data.size());
        put32(out, (size_t)(e - out.data()) + 16, (uint32_t)entries[i].data.size());
        put32(out, (size_t)(e - out.data()) + 20, 0);
        put32(out, (size_t)(e - out.data()) + 24, entries[i].flags);
        put32(out, (size_t)(e - out.data()) + 28, 0);
        if (!entries[i].data.empty()) std::memcpy(out.data() + cursor, entries[i].data.data(), entries[i].data.size());
        cursor += (uint32_t)entries[i].data.size();
    }
    if (err) err->clear();
    return true;
}

}  // namespace vgemu
