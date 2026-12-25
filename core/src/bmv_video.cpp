// VGEmu core — BGI BF_Movie（.bm）容器解析（帧解码 blocked，见头文件说明）
//   头部布局参考：
//     - vanilla-translation-group/BFMovieDumper (WTFPL) dllmain.cpp 的 BMHeader 结构（magic + 12×int32）
//     - bgi9 对 D:/dgg data02000.arc 内 heat5.bm 的只读探针：magic "BF_Movie_______"，
//       width=1920 height=1080 bpp=32 dword5=2 dword6=25 frame_count=150 dword8=5，
//       u32@0xC0 起为递增帧偏移（首项 792 = 0xC0 + 150*4，即帧数据起点）。
//   帧数据本身为 BGI 私有压缩；现有公开工具（BFMovieDumper）靠注入进程调用游戏 EXE 内的解码函数，
//   无独立规格，故这里只做容器探测，不虚报解码能力。
#include "vgemu/bmv_video.h"

#include <cstdio>
#include <cstring>

#ifdef _WIN32
#include <windows.h>
#endif

namespace vgemu {

namespace {

inline uint32_t rd32le(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
inline int32_t rd32s(const uint8_t* p) { return (int32_t)rd32le(p); }

// JPEG Annex K 标准量化表（行优先，8x8）：与 heat5.bm @0x40/@0x80 实测逐字节满足 bmv = std / 5（向下取整）
const uint8_t kJpegLumaStd[64] = {
    16, 11, 10, 16, 24, 40, 51, 61,  12, 12, 14, 19, 26, 58, 60, 55,  14, 13, 16, 24, 40, 57, 69, 56,
    14, 17, 22, 29, 51, 87, 80, 62,  18, 22, 37, 56, 68, 109, 103, 77, 24, 35, 55, 64, 81, 104, 113, 92,
    49, 64, 78, 87, 103, 121, 120, 101, 72, 92, 95, 98, 112, 100, 103, 99};
const uint8_t kJpegChromaStd[64] = {
    17, 18, 24, 47, 99, 99, 99, 99,  18, 21, 26, 66, 99, 99, 99, 99,  24, 26, 56, 99, 99, 99, 99, 99,
    47, 66, 99, 99, 99, 99, 99, 99,  99, 99, 99, 99, 99, 99, 99, 99,  99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99,  99, 99, 99, 99, 99, 99, 99, 99};

}  // namespace

bool probe_bmv(const uint8_t* data, size_t size, BmvHeaderInfo& info, std::string* err, uint64_t total_size) {
    const uint64_t eff_size = total_size ? total_size : (uint64_t)size;
    info = BmvHeaderInfo{};
    static const char kMagic[16] = {'B', 'F', '_', 'M', 'o', 'v', 'i', 'e', '_', '_', '_', '_', '_', '_', '_', '\0'};
    if (!data || size < 64) {
        if (err) *err = "bmv: too small";
        return false;
    }
    if (std::memcmp(data, kMagic, 16) != 0) {
        if (err) *err = "bmv: bad magic (expect BF_Movie_______)";
        return false;
    }
    info.magic.assign((const char*)data, 15);
    info.dword1 = rd32le(data + 16);
    info.width = rd32s(data + 20);
    info.height = rd32s(data + 24);
    info.bpp = rd32s(data + 28);
    info.dword5 = rd32s(data + 32);
    info.fps = rd32s(data + 36);
    info.frame_count = rd32s(data + 40);
    info.dword8 = rd32s(data + 44);
    info.dword9 = rd32s(data + 48);
    info.dword10 = rd32s(data + 52);
    info.dword11 = rd32s(data + 56);
    info.dword12 = rd32s(data + 60);
    info.file_size = eff_size;
    if (info.width <= 0 || info.height <= 0 || info.width > 16384 || info.height > 16384 || info.frame_count < 0 ||
        info.frame_count > 1000000) {
        if (err) *err = "bmv: bad header dimensions/frame_count";
        return false;
    }
    // R10 取证：@0x40 / @0x80 两张 8x8 量化表（头 64..191 字节）。只记录，不作为合法性条件。
    if (size >= 0xC0) {
        std::memcpy(info.quant_tables[0], data + 0x40, 64);
        std::memcpy(info.quant_tables[1], data + 0x80, 64);
        info.has_quant_tables = true;
        bool match = true;
        for (int i = 0; i < 64 && match; ++i) {
            if (info.quant_tables[0][i] != (uint8_t)(kJpegLumaStd[i] / 5)) match = false;
            if (info.quant_tables[1][i] != (uint8_t)(kJpegChromaStd[i] / 5)) match = false;
        }
        info.quant_tables_jpeg_div5 = match;
    }
    info.key_interval = info.dword8;
    // 帧偏移表：@0xC0 起 frame_count 个 u32（小端），需严格递增且 < 文件大小
    const size_t kTableOff = 0xC0;
    if (info.frame_count > 0 && kTableOff + (size_t)info.frame_count * 4 <= size) {
        std::vector<uint64_t> offs;
        offs.reserve((size_t)info.frame_count);
        bool ok = true;
        uint64_t prev = 0;
        for (int i = 0; i < info.frame_count; ++i) {
            uint64_t v = rd32le(data + kTableOff + (size_t)i * 4);
            if (v < prev || v >= eff_size) {
                ok = false;
                break;
            }
            prev = v;
            offs.push_back(v);
        }
        if (ok && !offs.empty()) {
            info.has_offset_table = true;
            info.frame_offsets = std::move(offs);
        }
    }
    return true;
}

bool probe_bmv_file(const std::string& path, BmvHeaderInfo& info, std::string* err) {
    info = BmvHeaderInfo{};
    FILE* f = nullptr;
#ifdef _WIN32
    int n = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    if (n > 0) {
        std::wstring w((size_t)n, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, &w[0], n);
        f = _wfopen(w.c_str(), L"rb");
    }
#endif
    if (!f) f = std::fopen(path.c_str(), "rb");
    if (!f) {
        if (err) *err = "bmv: cannot open " + path;
        return false;
    }
    // 只读头部 + 偏移表（帧数据不解，不整读）
    if (fseek(f, 0, SEEK_END) != 0) {
        std::fclose(f);
        if (err) *err = "bmv: seek failed";
        return false;
    }
    long sz = std::ftell(f);
    if (sz < 64) {
        std::fclose(f);
        if (err) *err = "bmv: too small";
        return false;
    }
    size_t want = 64;
    size_t table_bytes = 0;
    if (fseek(f, 0, SEEK_SET) == 0) {
        uint8_t hdr[64];
        if (std::fread(hdr, 1, 64, f) == 64) {
            int fc = rd32s(hdr + 40);
            if (fc > 0 && fc <= 1000000 && 0xC0 + (size_t)fc * 4 <= (size_t)sz) {
                table_bytes = 0xC0 + (size_t)fc * 4 - 64;
                want = 0xC0 + (size_t)fc * 4;
            }
        }
    }
    std::vector<uint8_t> buf(want);
    if (fseek(f, 0, SEEK_SET) != 0 || std::fread(buf.data(), 1, want, f) != want) {
        std::fclose(f);
        if (err) *err = "bmv: short read header";
        return false;
    }
    std::fclose(f);
    if (!probe_bmv(buf.data(), buf.size(), info, err, (uint64_t)sz)) return false;
    (void)table_bytes;
    return true;
}

BmvVideoFile::BmvVideoFile() = default;
BmvVideoFile::~BmvVideoFile() = default;

const std::string& BmvVideoFile::format() const {
    static const std::string kFmt = "bmv/bf_movie(unimplemented)";
    return kFmt;
}

bool BmvVideoFile::open_file(const std::string& path, std::string* err) {
    close();
    if (!probe_bmv_file(path, info_, err)) return false;
    valid_ = true;
    return true;
}

void BmvVideoFile::close() {
    valid_ = false;
    info_ = BmvHeaderInfo{};
}

bool BmvVideoFile::decode_next(std::string* err) {
    if (err) *err = "bmv: frame codec not implemented (BGI BF_Movie private codec; only container probe supported)";
    return false;
}

}  // namespace vgemu
