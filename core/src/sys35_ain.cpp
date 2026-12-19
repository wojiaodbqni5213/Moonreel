// VGEmu core — sys35 System39.ain (AINI) metadata decoder
#include "vgemu/sys35.h"

#include <cstring>

#include "vgemu/fsutil.h"

namespace vgemu {

bool Sys35Ain::decode(const uint8_t* raw, size_t len, std::vector<uint8_t>& out) {
    if (len < 16 || std::memcmp(raw, "AIN", 3) != 0) return false;
    out.assign(raw, raw + len);
    // Rotate each byte after the first 4: c = (b >> 6) | (b << 2)
    for (size_t i = 4; i < len; ++i) {
        uint8_t b = out[i];
        out[i] = (uint8_t)((b >> 6) | (b << 2));
    }
    if (std::memcmp(out.data() + 8, "HEL0", 4) != 0 && std::memcmp(out.data() + 8, "VERS", 4) != 0) {
        // Some files store other sections first; accept only if HEL0 appears within first 64 bytes
        bool found = false;
        for (size_t i = 8; i + 4 <= len && i < 64; ++i)
            if (std::memcmp(out.data() + i, "HEL0", 4) == 0) { found = true; break; }
        if (!found) return false;
    }
    return true;
}

bool Sys35Ain::parse(const uint8_t* raw, size_t len, std::string* err) {
    std::vector<uint8_t> d;
    if (!decode(raw, len, d)) {
        if (err) *err = "not AIN";
        return false;
    }
    auto r32 = [&](size_t p) -> uint32_t {
        if (p + 4 > d.size()) return 0;
        return (uint32_t)d[p] | ((uint32_t)d[p + 1] << 8) | ((uint32_t)d[p + 2] << 16) | ((uint32_t)d[p + 3] << 24);
    };
    auto r16 = [&](size_t p) -> uint32_t {
        if (p + 2 > d.size()) return 0;
        return (uint32_t)d[p] | ((uint32_t)d[p + 1] << 8);
    };
    auto rstr = [&](size_t& p) -> std::string {
        size_t e = p;
        while (e < d.size() && d[e] != 0) ++e;
        std::string s((const char*)d.data() + p, e - p);
        p = e + 1;
        return s;
    };
    size_t p = 8;
    if (std::memcmp(d.data() + 8, "HEL0", 4) == 0) {
        p += 8;  // skip HEL0 + 4 bytes
        uint32_t dllnum = r32(p);
        p += 4;
        if (dllnum > 4096) dllnum = 0;
        for (uint32_t i = 0; i < dllnum && p < d.size(); ++i) {
            Dll dll;
            dll.name = rstr(p);
            uint32_t fn = r32(p);
            p += 4;
            if (fn > 65536) break;
            for (uint32_t j = 0; j < fn && p < d.size(); ++j) {
                DllFn f;
                f.name = rstr(p);
                uint32_t argc = r32(p);
                p += 4;
                if (argc > 64) argc = 64;
                for (uint32_t k = 0; k < argc; ++k) {
                    f.argv.push_back(r32(p));
                    p += 4;
                }
                dll.fns.push_back(std::move(f));
            }
            dlls.push_back(std::move(dll));
        }
    }
    if (p + 4 <= d.size() && std::memcmp(d.data() + p, "FUNC", 4) == 0) {
        uint32_t n = r32(p + 8);
        p += 12;
        for (uint32_t i = 0; i < n && p < d.size(); ++i) {
            Fnc f;
            f.name = rstr(p);
            f.page = (uint16_t)r16(p);
            f.index = r32(p + 2);
            p += 6;
            fnc.push_back(std::move(f));
        }
    }
    if (p + 4 <= d.size() && std::memcmp(d.data() + p, "VARI", 4) == 0) {
        uint32_t n = r32(p + 8);
        p += 12;
        for (uint32_t i = 0; i < n && p < d.size(); ++i) vars.push_back(rstr(p));
    }
    if (p + 4 <= d.size() && std::memcmp(d.data() + p, "MSGI", 4) == 0) {
        uint32_t n = r32(p + 8);
        p += 12;
        for (uint32_t i = 0; i < n && p < d.size(); ++i) msgs.push_back(rstr(p));
    }
    loaded = true;
    return true;
}

bool Sys35Ain::parse_file(const std::string& path, std::string* err) {
    std::vector<uint8_t> raw;
    if (!read_file_utf8(path, raw)) {
        if (err) *err = "cannot read " + path;
        return false;
    }
    return parse(raw.data(), raw.size(), err);
}

}  // namespace vgemu
