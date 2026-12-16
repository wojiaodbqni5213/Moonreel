// VGEmu core — ZIP 压缩包读取与解压（miniz 3.0.2）
#include "vgemu/zip.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <sys/stat.h>

#include "vgemu/fsutil.h"

#ifndef MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#endif
#include "../third_party/miniz.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <direct.h>
#include <windows.h>
#elif defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <unistd.h>
#else
#include <iconv.h>
#include <unistd.h>
#endif

namespace vgemu {

// ---------------------------------------------------------------- 路径 / 编码工具

#ifdef _WIN32
static std::string wide_to_utf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}

// 指定代码页（932=Shift-JIS, 936=GBK）→ UTF-8；非法字节序列返回空并置 ok=false
static std::string mb_to_utf8(const std::string& s, unsigned cp, bool* ok) {
    if (ok) *ok = true;
    if (s.empty()) return {};
    int n = MultiByteToWideChar(cp, MB_ERR_INVALID_CHARS, s.data(), (int)s.size(), nullptr, 0);
    if (n <= 0) {
        if (ok) *ok = false;
        return {};
    }
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(cp, MB_ERR_INVALID_CHARS, s.data(), (int)s.size(), &w[0], n);
    return wide_to_utf8(w);
}
#elif defined(__APPLE__)
// Apple 平台（iOS/macOS）：用 CoreFoundation 做代码页转换，避免额外链接 libiconv
static std::string cf_to_utf8(const std::string& s, CFStringEncoding enc, bool* ok) {
    if (ok) *ok = true;
    if (s.empty()) return {};
    CFStringRef str = CFStringCreateWithBytes(kCFAllocatorDefault, (const UInt8*)s.data(), (CFIndex)s.size(),
                                              enc, false);
    if (!str) {
        if (ok) *ok = false;
        return {};
    }
    CFIndex len = CFStringGetLength(str);
    CFIndex maxBytes = len * 4 + 1;
    std::string out((size_t)maxBytes, '\0');
    CFIndex used = 0;
    Boolean res = CFStringGetBytes(str, CFRangeMake(0, len), kCFStringEncodingUTF8, 0, false, (UInt8*)&out[0],
                                   maxBytes, &used);
    CFRelease(str);
    if (!res) {
        if (ok) *ok = false;
        return {};
    }
    out.resize((size_t)used);
    return out;
}
#else
// 其他非 Windows 平台（Linux 等）：用 iconv 做 CP932/GBK → UTF-8
static std::string iconv_to_utf8(const std::string& s, const char* encoding, bool* ok) {
    if (ok) *ok = true;
    if (s.empty()) return {};
    iconv_t cd = iconv_open("UTF-8", encoding);
    if (cd == (iconv_t)-1) {
        if (ok) *ok = false;
        return {};
    }
    std::string out(s.size() * 4 + 16, '\0');
    char* inbuf = const_cast<char*>(s.data());
    size_t inleft = s.size();
    char* outbuf = &out[0];
    size_t outleft = out.size();
    size_t r = iconv(cd, &inbuf, &inleft, &outbuf, &outleft);
    iconv_close(cd);
    if (r == (size_t)-1 || inleft != 0) {
        if (ok) *ok = false;
        return {};
    }
    out.resize(out.size() - outleft);
    return out;
}
#endif

std::string cp932_to_utf8(const std::string& bytes, bool* ok) {
#ifdef _WIN32
    return mb_to_utf8(bytes, 932, ok);
#elif defined(__APPLE__)
    bool local = true;
    std::string r = cf_to_utf8(bytes, kCFStringEncodingDOSJapanese, &local);
    if (local) {
        if (ok) *ok = true;
        return r;
    }
    return cf_to_utf8(bytes, kCFStringEncodingShiftJIS, ok);
#else
    bool local = true;
    std::string r = iconv_to_utf8(bytes, "CP932", &local);
    if (local) {
        if (ok) *ok = true;
        return r;
    }
    return iconv_to_utf8(bytes, "SHIFT_JIS", ok);
#endif
}

std::string gbk_to_utf8(const std::string& bytes, bool* ok) {
#ifdef _WIN32
    return mb_to_utf8(bytes, 936, ok);
#elif defined(__APPLE__)
    return cf_to_utf8(bytes, kCFStringEncodingGB_18030_2000, ok);
#else
    bool local = true;
    std::string r = iconv_to_utf8(bytes, "GBK", &local);
    if (local) {
        if (ok) *ok = true;
        return r;
    }
    return iconv_to_utf8(bytes, "CP936", ok);
#endif
}

bool is_valid_utf8(const std::string& s) {
    const unsigned char* p = (const unsigned char*)s.data();
    size_t n = s.size();
    size_t i = 0;
    bool has_mb = false;
    while (i < n) {
        unsigned char c = p[i];
        if (c < 0x80) { ++i; continue; }
        size_t len = 0;
        uint32_t cp = 0;
        if ((c & 0xe0) == 0xc0) { len = 2; cp = c & 0x1f; }
        else if ((c & 0xf0) == 0xe0) { len = 3; cp = c & 0x0f; }
        else if ((c & 0xf8) == 0xf0) { len = 4; cp = c & 0x07; }
        else return false;
        if (i + len > n) return false;
        for (size_t k = 1; k < len; ++k) {
            if ((p[i + k] & 0xc0) != 0x80) return false;
            cp = (cp << 6) | (p[i + k] & 0x3f);
        }
        if (len == 2 && cp < 0x80) return false;
        if (len == 3 && cp < 0x800) return false;
        if (len == 4 && cp < 0x10000) return false;
        if (cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff)) return false;
        has_mb = true;
        i += len;
    }
    (void)has_mb;
    return true;
}

static bool utf8_has_halfwidth_kana(const std::string& s) {
    // U+FF61..U+FF9F（半角片假名）：UTF-8 为 EF BD A1..BF / EF BE 80..9F
    for (size_t i = 0; i + 2 < s.size(); ++i) {
        unsigned char a = (unsigned char)s[i], b = (unsigned char)s[i + 1], c = (unsigned char)s[i + 2];
        if (a == 0xEF && b == 0xBD && c >= 0xA1 && c <= 0xBF) return true;
        if (a == 0xEF && b == 0xBE && c >= 0x80 && c <= 0x9F) return true;
    }
    return false;
}

static bool utf8_has_cjk(const std::string& s) {
    for (size_t i = 0; i + 2 < s.size(); ++i) {
        unsigned char a = (unsigned char)s[i];
        if (a >= 0xE4 && a <= 0xE9) return true;  // CJK 统一表意文字（常用汉字区）
    }
    return false;
}

std::string decode_zip_name(const std::string& raw, bool utf8_flag, bool prefer_gbk) {
    if (raw.empty()) return raw;
    bool ascii = true;
    for (unsigned char c : raw) {
        if (c >= 0x80) { ascii = false; break; }
    }
    if (ascii) return raw;
    if (utf8_flag) return raw;
    if (is_valid_utf8(raw)) return raw;  // 部分打包工具写 UTF-8 但不置 bit 11
    // 日文 galgame 的 zip 绝大多数是 CP932；中文老包是 GBK。
    // 出现平假名/片假名引导字节 0x82/0x83 时强烈偏向 CP932。
    bool sjis_hint = false;
    for (size_t i = 0; i + 1 < raw.size(); ++i) {
        unsigned char c = (unsigned char)raw[i];
        if (c == 0x82 || c == 0x83) { sjis_hint = true; break; }
        if (c >= 0x80) ++i;  // 跳过双字节字符的尾字节，避免误判
    }
    bool ok = false;
    if (prefer_gbk && !sjis_hint) {
        std::string u = gbk_to_utf8(raw, &ok);
        if (ok) return u;
    }
    if (sjis_hint || !prefer_gbk) {
        std::string u = cp932_to_utf8(raw, &ok);
        if (ok) {
            // GBK 中文名被误按 CP932 解码时会变成半角片假名（如 D6D0→ﾖﾐ）：此时改试 GBK
            if (utf8_has_halfwidth_kana(u)) {
                bool gok = false;
                std::string g = gbk_to_utf8(raw, &gok);
                if (gok && utf8_has_cjk(g)) return g;
            }
            return u;
        }
    }
    if (!prefer_gbk) {
        std::string u = gbk_to_utf8(raw, &ok);
        if (ok) return u;
    } else if (!sjis_hint) {
        std::string u = cp932_to_utf8(raw, &ok);
        if (ok) return u;
    }
    return raw;  // 都不合法：保留原始字节
}

std::string sanitize_zip_relpath(const std::string& name) {
    std::string s = name;
    for (auto& c : s)
        if (c == '\\') c = '/';
    // 去掉前导 '/'
    size_t start = 0;
    while (start < s.size() && s[start] == '/') ++start;
    s = s.substr(start);
    // 拆段过滤
    std::vector<std::string> parts;
    size_t i = 0;
    while (i <= s.size()) {
        size_t j = s.find('/', i);
        if (j == std::string::npos) j = s.size();
        std::string seg = s.substr(i, j - i);
        if (!seg.empty() && seg != ".") {
            if (seg == "..") return {};
            if (seg.find(':') != std::string::npos) return {};  // 盘符 / ADS
            parts.push_back(seg);
        }
        if (j == s.size()) break;
        i = j + 1;
    }
    std::string out;
    for (size_t k = 0; k < parts.size(); ++k) {
        if (k) out.push_back('/');
        out += parts[k];
    }
    return out;
}

std::string zip_stem(const std::string& archive_path) {
    size_t slash = archive_path.find_last_of("/\\");
    std::string base = slash == std::string::npos ? archive_path : archive_path.substr(slash + 1);
    size_t dot = base.find_last_of('.');
    if (dot != std::string::npos && dot > 0) base = base.substr(0, dot);
    if (base.empty()) base = "game";
    return base;
}

bool is_zip_archive(const std::string& path) {
    std::vector<uint8_t> head;
    FILE* f = open_file_utf8(path, "rb");
    if (!f) return false;
    uint8_t buf[4] = {0, 0, 0, 0};
    size_t n = fread(buf, 1, 4, f);
    fclose(f);
    if (n < 4 || buf[0] != 'P' || buf[1] != 'K') return false;
    return (buf[2] == 3 && buf[3] == 4) || (buf[2] == 5 && buf[3] == 6) || (buf[2] == 7 && buf[3] == 8);
}

// ---------------------------------------------------------------- ZipArchive

struct ZipArchive::Impl {
    mz_zip_archive zip{};
    FILE* fp = nullptr;
    bool opened = false;
    std::vector<ZipEntry> entries;
    bool has_encrypted = false;
    uint64_t total = 0;
    std::string password;
};

namespace {

// ---- ZipCrypto（传统 PKWARE 加密）----
struct ZipCrypto {
    uint32_t k0 = 0x12345678u, k1 = 0x23456789u, k2 = 0x34567890u;
    static const uint32_t* table() {
        static uint32_t t[256];
        static bool init = false;
        if (!init) {
            for (uint32_t i = 0; i < 256; ++i) {
                uint32_t c = i;
                for (int k = 0; k < 8; ++k) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
                t[i] = c;
            }
            init = true;
        }
        return t;
    }
    static uint32_t crc_byte(uint32_t crc, uint8_t b) { return (crc >> 8) ^ table()[(crc ^ b) & 0xff]; }
    void update(uint8_t c) {
        k0 = crc_byte(k0, c);
        k1 = (k1 + (k0 & 0xff)) * 134775813u + 1;
        k2 = crc_byte(k2, (uint8_t)(k1 >> 24));
    }
    uint8_t decrypt_byte() const {
        uint32_t t = (k2 | 2u) & 0xffffu;
        return (uint8_t)((t * (t ^ 1u)) >> 8);
    }
    void init(const std::string& pwd) {
        k0 = 0x12345678u; k1 = 0x23456789u; k2 = 0x34567890u;
        for (unsigned char c : pwd) update(c);
    }
    void decrypt(uint8_t* data, size_t n) {
        for (size_t i = 0; i < n; ++i) {
            uint8_t c = (uint8_t)(data[i] ^ decrypt_byte());
            update(c);
            data[i] = c;
        }
    }
};

uint32_t zip_crc32(const uint8_t* data, size_t n) {
    uint32_t c = 0xFFFFFFFFu;
    const uint32_t* t = ZipCrypto::table();
    for (size_t i = 0; i < n; ++i) c = (c >> 8) ^ t[(c ^ data[i]) & 0xff];
    return c ^ 0xFFFFFFFFu;
}

#ifdef _WIN32
int zip_seek(FILE* f, int64_t off, int whence) { return _fseeki64(f, off, whence); }
#else
int zip_seek(FILE* f, int64_t off, int whence) { return fseeko(f, (off_t)off, whence); }
#endif

}  // namespace

ZipArchive::ZipArchive() : impl_(new Impl) {}
ZipArchive::~ZipArchive() { close(); }

bool ZipArchive::is_open() const { return impl_ && impl_->opened; }

void ZipArchive::close() {
    if (!impl_) return;
    if (impl_->opened) {
        mz_zip_reader_end(&impl_->zip);
        impl_->opened = false;
    }
    if (impl_->fp) {
        fclose(impl_->fp);
        impl_->fp = nullptr;
    }
    impl_->entries.clear();
    impl_->has_encrypted = false;
    impl_->total = 0;
}

bool ZipArchive::open(const std::string& path, std::string* err) {
    close();
    auto fail = [&](const std::string& msg) {
        if (err) *err = msg;
        close();
        return false;
    };
    if (!path_exists_utf8(path)) return fail("archive not found: " + path);
    FILE* fp = open_file_utf8(path, "rb");
    if (!fp) return fail("cannot open archive: " + path);
    impl_->fp = fp;
    if (!mz_zip_reader_init_cfile(&impl_->zip, fp, 0, 0)) {
        mz_zip_error ze = mz_zip_get_last_error(&impl_->zip);
        return fail(std::string("not a valid zip archive: ") + mz_zip_get_error_string(ze));
    }
    impl_->opened = true;
    mz_uint n = mz_zip_reader_get_num_files(&impl_->zip);
    impl_->entries.reserve(n);
    for (mz_uint i = 0; i < n; ++i) {
        mz_zip_archive_file_stat st;
        if (!mz_zip_reader_file_stat(&impl_->zip, i, &st)) continue;
        ZipEntry e;
        // 用 get_filename 拿完整名字（stat.m_filename 可能被截断到 512 字节）
        std::string raw;
        mz_uint need = mz_zip_reader_get_filename(&impl_->zip, i, nullptr, 0);
        if (need > 1) {
            std::vector<char> buf(need + 1, 0);
            mz_zip_reader_get_filename(&impl_->zip, i, buf.data(), need + 1);
            raw.assign(buf.data());
        } else {
            raw.assign(st.m_filename);
        }
        e.raw_name = raw;
        e.name = decode_zip_name(raw, (st.m_bit_flag & 0x800) != 0);
        for (auto& c : e.name)
            if (c == '\\') c = '/';
        e.size = st.m_uncomp_size;
        e.compressed_size = st.m_comp_size;
        e.crc32 = st.m_crc32;
        e.method = st.m_method;
        e.is_dir = st.m_is_directory != 0;
        if (!e.is_dir && !e.name.empty() && e.name.back() == '/') e.is_dir = true;
        e.encrypted = st.m_is_encrypted != 0 || (st.m_bit_flag & 1) != 0;
        e.supported = st.m_is_supported != 0;
        e.local_header_ofs = st.m_local_header_ofs;
        e.flags = (uint16_t)st.m_bit_flag;
        if (e.encrypted) impl_->has_encrypted = true;
        if (!e.is_dir) impl_->total += e.size;
        impl_->entries.push_back(std::move(e));
    }
    if (err) err->clear();
    return true;
}

size_t ZipArchive::size() const { return impl_ ? impl_->entries.size() : 0; }
const std::vector<ZipEntry>& ZipArchive::entries() const { return impl_->entries; }
bool ZipArchive::has_encrypted() const { return impl_ && impl_->has_encrypted; }
uint64_t ZipArchive::total_uncompressed() const { return impl_ ? impl_->total : 0; }

void ZipArchive::set_password(const std::string& pwd) {
    if (impl_) impl_->password = pwd;
}

bool ZipArchive::has_aes_encryption() const {
    if (!impl_) return false;
    for (const auto& e : impl_->entries)
        if (e.encrypted && e.method == 99) return true;
    return false;
}

bool ZipArchive::verify_password() const {
    if (!impl_ || !impl_->opened || impl_->fp == nullptr || impl_->password.empty()) return false;
    for (const auto& e : impl_->entries) {
        if (!e.encrypted || e.is_dir) continue;
        if (e.method == 99) return false;
        if (e.compressed_size < 12) return false;
        uint8_t lh[30];
        if (zip_seek(impl_->fp, (int64_t)e.local_header_ofs, SEEK_SET) != 0 || fread(lh, 1, 30, impl_->fp) != 30)
            return false;
        if (lh[0] != 'P' || lh[1] != 'K' || lh[2] != 3 || lh[3] != 4) return false;
        uint16_t dos_time = (uint16_t)(lh[10] | (lh[11] << 8));
        uint16_t namelen = (uint16_t)(lh[26] | (lh[27] << 8));
        uint16_t extralen = (uint16_t)(lh[28] | (lh[29] << 8));
        int64_t data_off = (int64_t)e.local_header_ofs + 30 + namelen + extralen;
        uint8_t hdr[12];
        if (zip_seek(impl_->fp, data_off, SEEK_SET) != 0 || fread(hdr, 1, 12, impl_->fp) != 12) return false;
        ZipCrypto zc;
        zc.init(impl_->password);
        zc.decrypt(hdr, 12);
        uint8_t check = (e.flags & 8) ? (uint8_t)(dos_time >> 8) : (uint8_t)(e.crc32 >> 24);
        return hdr[11] == check;
    }
    return true;  // 没有加密条目
}

int ZipArchive::find(const std::string& name) const {
    if (!impl_) return -1;
    std::string norm = name;
    for (auto& c : norm) {
        if (c == '\\') c = '/';
        c = (char)std::tolower((unsigned char)c);
    }
    for (size_t i = 0; i < impl_->entries.size(); ++i) {
        const auto& e = impl_->entries[i];
        if (e.name.size() != norm.size()) continue;
        bool eq = true;
        for (size_t k = 0; k < norm.size(); ++k) {
            if ((char)std::tolower((unsigned char)e.name[k]) != norm[k]) { eq = false; break; }
        }
        if (eq) return (int)i;
    }
    return -1;
}

bool ZipArchive::read(size_t index, std::vector<uint8_t>& out, std::string* err) const {
    if (!impl_ || !impl_->opened || index >= impl_->entries.size()) {
        if (err) *err = "invalid entry index";
        return false;
    }
    const ZipEntry& e = impl_->entries[index];
    if (e.encrypted) {
        if (impl_->password.empty()) {
            if (err) *err = "entry is encrypted (need password): " + e.name;
            return false;
        }
        if (e.method == 99) {
            if (err) *err = "AES 加密条目暂不支持: " + e.name;
            return false;
        }
        if (e.is_dir) {
            out.clear();
            return true;
        }
        if (!impl_->fp) {
            if (err) *err = "archive file handle closed";
            return false;
        }
        if (e.compressed_size < 12) {
            if (err) *err = "bad encrypted entry: " + e.name;
            return false;
        }
        uint8_t lh[30];
        if (zip_seek(impl_->fp, (int64_t)e.local_header_ofs, SEEK_SET) != 0 || fread(lh, 1, 30, impl_->fp) != 30) {
            if (err) *err = "cannot read local header: " + e.name;
            return false;
        }
        if (lh[0] != 'P' || lh[1] != 'K' || lh[2] != 3 || lh[3] != 4) {
            if (err) *err = "bad local header: " + e.name;
            return false;
        }
        uint16_t dos_time = (uint16_t)(lh[10] | (lh[11] << 8));
        uint16_t namelen = (uint16_t)(lh[26] | (lh[27] << 8));
        uint16_t extralen = (uint16_t)(lh[28] | (lh[29] << 8));
        int64_t data_off = (int64_t)e.local_header_ofs + 30 + namelen + extralen;
        std::vector<uint8_t> buf((size_t)e.compressed_size);
        if (zip_seek(impl_->fp, data_off, SEEK_SET) != 0 || fread(buf.data(), 1, buf.size(), impl_->fp) != buf.size()) {
            if (err) *err = "cannot read entry data: " + e.name;
            return false;
        }
        ZipCrypto zc;
        zc.init(impl_->password);
        zc.decrypt(buf.data(), 12);
        uint8_t check = (e.flags & 8) ? (uint8_t)(dos_time >> 8) : (uint8_t)(e.crc32 >> 24);
        if (buf[11] != check) {
            if (err) *err = "zip 密码错误: " + e.name;
            return false;
        }
        zc.decrypt(buf.data() + 12, buf.size() - 12);
        out.assign((size_t)e.size, 0);
        if (e.size == 0) return true;
        if (e.method == 0) {
            size_t n = std::min<size_t>(out.size(), buf.size() - 12);
            if (n) std::memcpy(out.data(), buf.data() + 12, n);
        } else if (e.method == 8) {
            mz_stream s;
            std::memset(&s, 0, sizeof(s));
            if (mz_inflateInit2(&s, -MZ_DEFAULT_WINDOW_BITS) != MZ_OK) {
                if (err) *err = "inflate init failed";
                return false;
            }
            s.next_in = buf.data() + 12;
            s.avail_in = (unsigned)(buf.size() - 12);
            s.next_out = out.data();
            s.avail_out = (unsigned)out.size();
            int rc = mz_inflate(&s, MZ_FINISH);
            size_t produced = (size_t)s.total_out;
            mz_inflateEnd(&s);
            if (rc != MZ_STREAM_END && !(produced == out.size() && rc == MZ_BUF_ERROR)) {
                if (err) *err = "zip 解压失败（密码错误或数据损坏）: " + e.name;
                return false;
            }
        } else {
            if (err) *err = "unsupported encrypted compression method " + std::to_string(e.method) + ": " + e.name;
            return false;
        }
        if (zip_crc32(out.data(), out.size()) != e.crc32) {
            if (err) *err = "zip CRC 校验失败（密码错误或数据损坏）: " + e.name;
            out.clear();
            return false;
        }
        return true;
    }
    if (!e.supported) {
        if (err) *err = "unsupported compression method " + std::to_string(e.method) + ": " + e.name;
        return false;
    }
    if (e.is_dir) {
        out.clear();
        return true;
    }
    out.resize((size_t)e.size);
    if (e.size == 0) return true;
    if (!mz_zip_reader_extract_to_mem(&impl_->zip, (mz_uint)index, out.data(), out.size(), 0)) {
        mz_zip_error ze = mz_zip_get_last_error(&impl_->zip);
        if (err) *err = std::string("extract failed: ") + mz_zip_get_error_string(ze) + " (" + e.name + ")";
        out.clear();
        return false;
    }
    return true;
}

bool ZipArchive::read_by_name(const std::string& name, std::vector<uint8_t>& out, std::string* err) const {
    int idx = find(name);
    if (idx < 0) {
        if (err) *err = "entry not found: " + name;
        return false;
    }
    return read((size_t)idx, out, err);
}

bool ZipArchive::extract_all(const std::string& out_dir, std::string* err, int* files_out) const {
    if (!is_open()) {
        if (err) *err = "archive not open";
        return false;
    }
    if (!ensure_dir_utf8(out_dir)) {
        if (err) *err = "cannot create directory: " + out_dir;
        return false;
    }
    int files = 0;
    for (size_t i = 0; i < impl_->entries.size(); ++i) {
        const ZipEntry& e = impl_->entries[i];
        std::string rel = sanitize_zip_relpath(e.name);
        if (rel.empty()) continue;  // 不安全或空路径，跳过
        std::string low = rel;
        for (auto& c : low) c = (char)std::tolower((unsigned char)c);
        if (low == "__macosx" || low.rfind("__macosx/", 0) == 0) continue;
        size_t sl = low.find_last_of('/');
        std::string base = sl == std::string::npos ? low : low.substr(sl + 1);
        if (base == ".ds_store" || base == "thumbs.db" || base == "desktop.ini") continue;
        std::string full = out_dir + "/" + rel;
        if (e.is_dir) {
            ensure_dir_utf8(full);
            continue;
        }
        size_t ps = full.find_last_of('/');
        if (ps != std::string::npos && !ensure_dir_utf8(full.substr(0, ps))) {
            if (err) *err = "cannot create directory for: " + rel;
            return false;
        }
        std::vector<uint8_t> data;
        std::string e2;
        if (!read(i, data, &e2)) {
            if (err) *err = e2;
            return false;
        }
        if (!write_file_utf8(full, data.data(), data.size())) {
            if (err) *err = "cannot write file: " + full;
            return false;
        }
        ++files;
    }
    if (files_out) *files_out = files;
    if (err) err->clear();
    return true;
}

}  // namespace vgemu
