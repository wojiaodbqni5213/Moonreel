// VGEmu core — Enigma Virtual Box (EVB) 只读解析 + aPLib 分块解压（详见 evb.h 顶部说明）
#include "vgemu/evb.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <limits>
#include <mutex>
#include <utility>

#include "vgemu/fsutil.h"

namespace vgemu {
namespace {

uint32_t le32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
uint16_t le16(const uint8_t* p) { return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8)); }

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

bool file_length(std::FILE* fp, uint64_t& out) {
#ifdef _WIN32
    if (_fseeki64(fp, 0, SEEK_END) != 0) return false;
    __int64 n = _ftelli64(fp);
#else
    if (fseeko(fp, 0, SEEK_END) != 0) return false;
    off_t n = ftello(fp);
#endif
    if (n < 0) return false;
    out = (uint64_t)n;
    return true;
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

// UTF-16LE → UTF-8，严格拒绝孤立代理与截断单元。
bool utf16le_to_utf8(const uint8_t* p, size_t bytes, std::string& out, std::string* err) {
    auto emit = [&out](uint32_t cp) {
        if (cp < 0x80) out.push_back((char)cp);
        else if (cp < 0x800) {
            out.push_back((char)(0xC0 | (cp >> 6)));
            out.push_back((char)(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back((char)(0xE0 | (cp >> 12)));
            out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back((char)(0x80 | (cp & 0x3F)));
        } else {
            out.push_back((char)(0xF0 | (cp >> 18)));
            out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back((char)(0x80 | (cp & 0x3F)));
        }
    };
    out.clear();
    size_t i = 0;
    while (i + 1 < bytes) {
        uint32_t u = le16(p + i);
        i += 2;
        if (u >= 0xD800 && u <= 0xDBFF) {
            if (i + 1 >= bytes) { if (err) *err = "truncated UTF-16 surrogate pair in EVB node name"; return false; }
            uint32_t lo = le16(p + i);
            if (lo < 0xDC00 || lo > 0xDFFF) { if (err) *err = "unpaired high surrogate in EVB node name"; return false; }
            i += 2;
            u = 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00);
        } else if (u >= 0xDC00 && u <= 0xDFFF) {
            if (err) *err = "unpaired low surrogate in EVB node name";
            return false;
        }
        emit(u);
    }
    if (i != bytes) { if (err) *err = "odd UTF-16 byte count in EVB node name"; return false; }
    return true;
}

bool valid_node_name(const std::string& name) {
    if (name.empty() || name.size() > 1024) return false;
    if (name == "." || name == "..") return false;
    for (unsigned char c : name) {
        if (c == '/' || c == '\\' || c == ':' || c < 0x20 || c == 0x7F) return false;
    }
    return true;
}

// ---- aPLib 解压（移植自 Sandor Nemes 的纯 Python 实现 / 原始 aPLib-1.1.1 C 源码语义）----
class AplibReader {
public:
    AplibReader(const uint8_t* src, size_t size) : src_(src), size_(size) {}
    bool depack(std::vector<uint8_t>& out, size_t max_out, std::string* err) {
        if (size_ == 0) { if (err) *err = "empty aPLib stream"; return false; }
        out.clear();
        out.push_back(src_[ip_++]);
        int lwm = 0;
        int r0 = -1;
        bool done = false;
        while (!done) {
            int b = getbit();
            if (b < 0) return fail(err, "truncated aPLib bitstream");
            if (b) {
                int b2 = getbit();
                if (b2 < 0) return fail(err, "truncated aPLib bitstream");
                if (b2) {
                    int b3 = getbit();
                    if (b3 < 0) return fail(err, "truncated aPLib bitstream");
                    if (b3) {
                        uint32_t offs = 0;
                        for (int i = 0; i < 4; ++i) {
                            int bb = getbit();
                            if (bb < 0) return fail(err, "truncated aPLib bitstream");
                            offs = (offs << 1) | (uint32_t)bb;
                        }
                        if (offs) {
                            if (offs > out.size()) return fail(err, "aPLib match offset out of range");
                            if (!grow_ok(out, 1, max_out, err)) return false;
                            out.push_back(out[out.size() - offs]);
                        } else {
                            if (!grow_ok(out, 1, max_out, err)) return false;
                            out.push_back(0);
                        }
                        lwm = 0;
                    } else {
                        if (ip_ >= size_) return fail(err, "truncated aPLib literal");
                        uint8_t c = src_[ip_++];
                        uint32_t offs = (uint32_t)c >> 1;
                        size_t length = 2 + (size_t)(c & 1);
                        if (offs) {
                            if (!copy_match(out, offs, length, max_out, err)) return false;
                        } else {
                            done = true;
                        }
                        r0 = (int)offs;
                        lwm = 1;
                    }
                } else {
                    uint32_t g = 0;
                    if (!getgamma(g, err)) return false;
                    if (lwm == 0 && g == 2) {
                        if (r0 <= 0) return fail(err, "aPLib repeat offset without previous match");
                        uint32_t offs = (uint32_t)r0;
                        size_t length = 0;
                        if (!getgamma_wide(length, err)) return false;
                        if (!copy_match(out, offs, length, max_out, err)) return false;
                    } else {
                        uint32_t offs;
                        if (lwm == 0) {
                            if (g < 3) return fail(err, "invalid aPLib gamma offset");
                            offs = g - 3;
                        } else {
                            if (g < 2) return fail(err, "invalid aPLib gamma offset");
                            offs = g - 2;
                        }
                        offs <<= 8;
                        if (ip_ >= size_) return fail(err, "truncated aPLib offset byte");
                        offs += src_[ip_++];
                        size_t length = 0;
                        if (!getgamma_wide(length, err)) return false;
                        if (offs >= 32000) length += 1;
                        if (offs >= 1280) length += 1;
                        if (offs < 128) length += 2;
                        if (!copy_match(out, offs, length, max_out, err)) return false;
                        r0 = (int)offs;
                    }
                    lwm = 1;
                }
            } else {
                if (ip_ >= size_) return fail(err, "truncated aPLib literal");
                if (!grow_ok(out, 1, max_out, err)) return false;
                out.push_back(src_[ip_++]);
                lwm = 0;
            }
        }
        return true;
    }

private:
    int getbit() {
        if (bits_ == 0) {
            if (ip_ >= size_) return -1;
            tag_ = src_[ip_++];
            bits_ = 8;
        }
        int b = (tag_ >> 7) & 1;
        tag_ = (uint8_t)(tag_ << 1);
        --bits_;
        return b;
    }
    bool getgamma(uint32_t& result, std::string* err) {
        uint64_t r = 1;
        for (;;) {
            int b = getbit();
            if (b < 0) return fail(err, "truncated aPLib gamma code");
            r = (r << 1) | (uint64_t)b;
            if (r > 0xFFFFFFFFull) return fail(err, "aPLib gamma overflow");
            int cont = getbit();
            if (cont < 0) return fail(err, "truncated aPLib gamma code");
            if (!cont) break;
        }
        result = (uint32_t)r;
        return true;
    }
    bool getgamma_wide(size_t& result, std::string* err) {
        uint64_t r = 1;
        for (;;) {
            int b = getbit();
            if (b < 0) return fail(err, "truncated aPLib gamma code");
            r = (r << 1) | (uint64_t)b;
            if (r > 0xFFFFFFFFull) return fail(err, "aPLib gamma overflow");
            int cont = getbit();
            if (cont < 0) return fail(err, "truncated aPLib gamma code");
            if (!cont) break;
        }
        result = (size_t)r;
        return true;
    }
    static bool fail(std::string* err, const char* msg) { if (err) *err = msg; return false; }
    bool grow_ok(std::vector<uint8_t>& out, size_t add, size_t max_out, std::string* err) const {
        size_t cap = max_out ? max_out : (size_t)1 << 30;
        if (add > cap || out.size() > cap - add) return fail(err, "aPLib output exceeds expected size");
        return true;
    }
    bool copy_match(std::vector<uint8_t>& out, uint32_t offs, size_t length, size_t max_out, std::string* err) const {
        if (offs == 0 || offs > out.size()) return fail(err, "aPLib match offset out of range");
        if (!grow_ok(out, length, max_out, err)) return false;
        for (size_t i = 0; i < length; ++i) out.push_back(out[out.size() - offs]);
        return true;
    }
    const uint8_t* src_;
    size_t size_;
    size_t ip_ = 0;
    uint8_t tag_ = 0;
    int bits_ = 0;
};

}  // namespace

bool aplib_decompress(const uint8_t* src, size_t src_size, std::vector<uint8_t>& out,
                      size_t max_out, std::string* err) {
    if (!src && src_size) { if (err) *err = "null aPLib input"; return false; }
    AplibReader reader(src, src_size);
    std::string local;
    if (reader.depack(out, max_out, &local)) {
        if (err) err->clear();
        return true;
    }
    out.clear();
    if (err) *err = local;
    return false;
}

bool evb_find_magic(const std::string& path, uint64_t& offset, std::string* err) {
    std::FILE* fp = open_file_utf8(path, "rb");
    if (!fp) { if (err) *err = "cannot open EVB candidate: " + path; return false; }
    const size_t kChunk = 1u << 20;
    std::vector<uint8_t> buf(kChunk + 3);
    uint64_t base = 0;
    size_t carry = 0;
    bool found = false;
    for (;;) {
        size_t got = std::fread(buf.data() + carry, 1, kChunk, fp);
        size_t total = carry + got;
        for (size_t i = 0; i + 4 <= total; ++i) {
            if (buf[i] == 'E' && buf[i + 1] == 'V' && buf[i + 2] == 'B' && buf[i + 3] == 0) {
                offset = base + i;
                found = true;
                break;
            }
        }
        if (found || got == 0) break;
        size_t keep = total >= 3 ? 3 : total;
        base += total - keep;
        std::memmove(buf.data(), buf.data() + (total - keep), keep);
        carry = keep;
    }
    std::fclose(fp);
    if (!found) { if (err) *err = "EVB\\0 magic not found in file (not an Enigma Virtual Box container?)"; return false; }
    if (err) err->clear();
    return true;
}

struct EvbArchive::Impl {
    std::string path;
    EvbInfo info;
    std::vector<EvbEntry> entries;
    std::vector<std::string> keys;  // normalized lookup keys, parallel to entries
    mutable std::mutex mutex;

    struct Parser {
        Impl& self;
        std::FILE* fp;
        uint64_t file_size;
        uint64_t pos;          // node stream cursor
        uint64_t data_cursor;  // running payload offset
        uint32_t folders = 0;
        size_t nodes = 0;
        bool stop = false;
        std::string note;

        Parser(Impl& self_, std::FILE* fp_, uint64_t file_size_, uint64_t pos_, uint64_t data_cursor_)
            : self(self_), fp(fp_), file_size(file_size_), pos(pos_), data_cursor(data_cursor_) {}

        void halt(const std::string& why) {
            if (!stop) note = why;
            stop = true;
        }
        // 读取一个节点并（递归）加入目录树；prefix 为该节点父目录的虚拟路径。
        void parse_node(const std::string& prefix, int depth) {
            if (stop) return;
            if (depth > 64) { halt("EVB tree nesting exceeds 64 levels"); return; }
            if (++nodes > 500000) { halt("EVB tree exceeds 500000 nodes"); return; }
            if (pos > file_size || file_size - pos < 16) { halt("EVB node header runs past end of file"); return; }
            uint8_t h[16];
            if (!read_at(fp, pos, h, 16)) { halt("cannot read EVB node header"); return; }
            uint32_t objects = le32(h + 12);
            uint64_t p = pos + 16;
            // UTF-16LE 名称，u16 0 结尾
            std::string name_bytes;
            name_bytes.reserve(64);
            bool term = false;
            while (p + 2 <= file_size) {
                uint8_t u[2];
                if (!read_at(fp, p, u, 2)) { halt("cannot read EVB node name"); return; }
                p += 2;
                if (u[0] == 0 && u[1] == 0) { term = true; break; }
                if (name_bytes.size() >= 2048) { halt("EVB node name exceeds 1024 UTF-16 units"); return; }
                name_bytes.push_back((char)u[0]);
                name_bytes.push_back((char)u[1]);
            }
            if (!term) { halt("unterminated EVB node name"); return; }
            if (p + 1 > file_size) { halt("truncated EVB node type byte"); return; }
            uint8_t type = 0;
            if (!read_at(fp, p, &type, 1)) { halt("cannot read EVB node type"); return; }
            ++p;
            std::string name, uerr;
            if (!utf16le_to_utf8((const uint8_t*)name_bytes.data(), name_bytes.size(), name, &uerr)) {
                halt(uerr + " at node offset " + std::to_string(pos));
                return;
            }
            if (!valid_node_name(name)) {
                halt("unsupported EVB node name at offset " + std::to_string(pos));
                return;
            }
            if (type == 2) {
                // 文件节点：53 字节可选块
                if (p > file_size || file_size - p < 53) { halt("truncated EVB file node record"); return; }
                uint8_t opt[53];
                if (!read_at(fp, p, opt, 53)) { halt("cannot read EVB file node record"); return; }
                uint64_t orig = le32(opt + 2);
                uint64_t stored = le32(opt + 49);
                p += 53;
                EvbEntry e;
                e.name = prefix.empty() ? name : prefix + "/" + name;
                e.original_size = orig;
                e.stored_size = stored;
                e.data_offset = data_cursor;
                e.node_offset = pos;
                e.compressed = orig != stored;
                if (stored > file_size || data_cursor > file_size || stored > file_size - data_cursor) {
                    // 保留条目（审计可见），读取时会失败；同时标记目录树异常。
                    halt("EVB file entry payload runs past end of file: " + e.name);
                }
                self.entries.push_back(std::move(e));
                data_cursor += stored;
                pos = p;
                return;
            }
            if (type == 3) {
                // 目录节点：跳过 25 字节元数据
                if (p > file_size || file_size - p < 25) { halt("truncated EVB folder node record"); return; }
                p += 25;
                pos = p;
                ++folders;
                if (objects > 1000000) { halt("EVB folder declares implausible child count"); return; }
                std::string child_prefix;
                if (name == "%DEFAULT FOLDER%") child_prefix = prefix;
                else child_prefix = prefix.empty() ? name : prefix + "/" + name;
                for (uint32_t i = 0; i < objects && !stop; ++i) parse_node(child_prefix, depth + 1);
                return;
            }
            halt("unsupported EVB node type " + std::to_string((int)type) + " ('" + name + "') at offset " + std::to_string(pos));
        }
    };
};

EvbArchive::EvbArchive() : impl_(new Impl()) {}
EvbArchive::~EvbArchive() = default;

void EvbArchive::close() {
    if (!impl_) return;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->path.clear();
    impl_->info = EvbInfo();
    impl_->entries.clear();
    impl_->keys.clear();
}

bool EvbArchive::is_open() const { return impl_ && !impl_->path.empty(); }
const std::string& EvbArchive::path() const { return impl_->path; }
const EvbInfo& EvbArchive::info() const { return impl_->info; }
size_t EvbArchive::size() const { return impl_->entries.size(); }
const std::vector<EvbEntry>& EvbArchive::entries() const { return impl_->entries; }

bool EvbArchive::open(const std::string& path, std::string* err) {
    close();
    uint64_t magic = 0;
    std::string local;
    if (!evb_find_magic(path, magic, &local)) { if (err) *err = local; return false; }
    std::FILE* fp = open_file_utf8(path, "rb");
    if (!fp) { if (err) *err = "cannot open EVB container: " + path; return false; }
    uint64_t fsz = 0;
    if (!file_length(fp, fsz)) { std::fclose(fp); if (err) *err = "cannot determine EVB file size"; return false; }
    if (magic > fsz || fsz - magic < 80) { std::fclose(fp); if (err) *err = "EVB header truncated"; return false; }
    uint8_t sig[8];
    if (!read_at(fp, magic, sig, 8) || sig[0] != 'E' || sig[1] != 'V' || sig[2] != 'B' || sig[3] != 0) {
        std::fclose(fp);
        if (err) *err = "EVB signature mismatch";
        return false;
    }
    const uint32_t header_field = le32(sig + 4);
    uint8_t mainb[16];
    if (!read_at(fp, magic + 64, mainb, 16)) { std::fclose(fp); if (err) *err = "EVB main node truncated"; return false; }
    uint32_t main_size = le32(mainb + 0);
    uint32_t top_objects = le32(mainb + 12);
    if (top_objects > 1000000) { std::fclose(fp); if (err) *err = "EVB main node declares implausible object count"; return false; }
    uint64_t data_start = magic + 64 + 16 + (uint64_t)main_size - 12;
    if (data_start < magic + 64 || data_start > fsz) { std::fclose(fp); if (err) *err = "EVB main node size points past end of file"; return false; }

    Impl::Parser parser(*impl_, fp, fsz, magic + 64 + 16 - 1, data_start);
    for (uint32_t i = 0; i < top_objects && !parser.stop; ++i) parser.parse_node("", 0);
    std::fclose(fp);

    impl_->path = path;
    impl_->info.path = path;
    impl_->info.file_size = fsz;
    impl_->info.magic_offset = magic;
    impl_->info.header_field = header_field;
    impl_->info.top_objects = top_objects;
    impl_->info.table_end = parser.pos;
    impl_->info.data_start = data_start;
    impl_->info.data_end = parser.data_cursor;
    impl_->info.folder_count = parser.folders;
    impl_->info.tree_truncated = parser.stop;
    impl_->info.tree_note = parser.note;
    if (top_objects == 0 && parser.note.empty()) impl_->info.tree_note = "EVB tree has no top-level objects (registry/config-only container?)";
    impl_->keys.clear();
    impl_->keys.reserve(impl_->entries.size());
    for (const auto& e : impl_->entries) impl_->keys.push_back(normalize_key(e.name));
    if (err) err->clear();
    return true;
}

int EvbArchive::find(const std::string& name) const {
    std::string key = normalize_key(name);
    for (size_t i = 0; i < impl_->keys.size(); ++i) if (impl_->keys[i] == key) return (int)i;
    return -1;
}

bool EvbArchive::read(size_t index, std::vector<uint8_t>& out, std::string* err) const {
    if (!is_open()) { if (err) *err = "EVB archive not open"; return false; }
    if (index >= impl_->entries.size()) { if (err) *err = "EVB entry index out of range"; return false; }
    const EvbEntry& e = impl_->entries[index];
    const Impl& im = *impl_;
    std::lock_guard<std::mutex> lock(im.mutex);
    if (e.stored_size > im.info.file_size || e.data_offset > im.info.file_size ||
        e.stored_size > im.info.file_size - e.data_offset) {
        if (err) *err = "EVB entry payload runs past end of file: " + e.name;
        return false;
    }
    if (e.original_size > ((uint64_t)1 << 31)) { if (err) *err = "EVB entry original size exceeds 2 GiB safety limit: " + e.name; return false; }
    std::FILE* fp = open_file_utf8(im.path, "rb");
    if (!fp) { if (err) *err = "cannot reopen EVB container: " + im.path; return false; }
    std::vector<uint8_t> buf((size_t)e.stored_size);
    if (e.stored_size && !read_at(fp, e.data_offset, buf.data(), (size_t)e.stored_size)) {
        std::fclose(fp);
        if (err) *err = "cannot read EVB entry payload: " + e.name;
        return false;
    }
    std::fclose(fp);
    if (!e.compressed) {
        out = std::move(buf);
        if (err) err->clear();
        return true;
    }
    // aPLib 分块压缩
    if (buf.size() < 8) { if (err) *err = "EVB compressed entry missing chunk block header: " + e.name; return false; }
    uint32_t block_size = le32(buf.data() + 0);
    if (block_size < 8 || (uint64_t)block_size > buf.size()) {
        if (err) *err = "EVB compressed entry has invalid chunk block size: " + e.name;
        return false;
    }
    std::vector<uint32_t> chunk_sizes;
    for (size_t t = 8; t + 4 <= (size_t)block_size; t += 12) chunk_sizes.push_back(le32(buf.data() + t));
    out.clear();
    out.reserve((size_t)e.original_size);
    size_t p = (size_t)block_size;
    std::string derr;
    for (size_t ci = 0; ci < chunk_sizes.size(); ++ci) {
        uint32_t c = chunk_sizes[ci];
        if (out.size() >= e.original_size) break;
        if (c == 0) { if (err) *err = "EVB compressed entry has zero-length chunk: " + e.name; return false; }
        if ((uint64_t)p + c > buf.size()) { if (err) *err = "EVB compressed chunk runs past stored payload: " + e.name; return false; }
        std::vector<uint8_t> chunk_out;
        size_t remaining = (size_t)(e.original_size - out.size());
        if (!aplib_decompress(buf.data() + p, c, chunk_out, remaining, &derr)) {
            if (err) *err = "aPLib decompression failed for " + e.name + ": " + derr;
            return false;
        }
        out.insert(out.end(), chunk_out.begin(), chunk_out.end());
        p += c;
    }
    if (out.size() != e.original_size) {
        if (err) *err = "EVB decompressed size mismatch for " + e.name + " (got " + std::to_string(out.size()) +
                        ", expected " + std::to_string(e.original_size) + ")";
        return false;
    }
    if (err) err->clear();
    return true;
}

bool EvbArchive::read_by_name(const std::string& name, std::vector<uint8_t>& out, std::string* err) const {
    int idx = find(name);
    if (idx < 0) { if (err) *err = "EVB entry not found: " + name; return false; }
    return read((size_t)idx, out, err);
}

std::shared_ptr<EvbArchive> evb_open_shared(const std::string& path, std::string* err) {
    auto archive = std::make_shared<EvbArchive>();
    if (!archive->open(path, err)) return nullptr;
    return archive;
}

std::vector<OverlayEntry> evb_overlay_entries(const std::shared_ptr<EvbArchive>& archive) {
    std::vector<OverlayEntry> out;
    if (!archive) return out;
    const auto& entries = archive->entries();
    out.reserve(entries.size());
    for (size_t i = 0; i < entries.size(); ++i) {
        OverlayEntry e;
        e.path = entries[i].name;
        e.size = entries[i].original_size;
        e.read = [archive, i](std::vector<uint8_t>& bytes) { return archive->read(i, bytes); };
        out.push_back(std::move(e));
    }
    return out;
}

bool evb_mount(const std::shared_ptr<EvbArchive>& archive, OverlaySource& overlay,
               const std::string& layer_name, int priority, std::string* err) {
    if (!archive || !archive->is_open()) { if (err) *err = "EVB archive is not open"; return false; }
    return overlay.add_entries(layer_name, priority, evb_overlay_entries(archive), err);
}

}  // namespace vgemu
