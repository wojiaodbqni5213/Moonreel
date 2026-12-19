// Standalone BGI/Ethornell format/runtime harness.
// Usage: harness_bgi.exe <game_dir> [--frames N] [--dump-prefix path]
#include "vgemu/bgi_engine.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include "vgemu/engine.h"
#include "vgemu/fsutil.h"
#include "vgemu/overlay.h"

namespace {
std::string arg_utf8(const char* s) {
    if (!s) return {};
#ifdef _WIN32
    int n = MultiByteToWideChar(CP_ACP, 0, s, -1, nullptr, 0);
    if (n <= 1) return s;
    std::wstring w((size_t)n, L'\0'); MultiByteToWideChar(CP_ACP, 0, s, -1, w.data(), n);
    int m = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (m <= 1) return s;
    std::string out((size_t)m, '\0'); WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, out.data(), m, nullptr, nullptr);
    out.resize((size_t)m - 1); return out;
#else
    return s;
#endif
}

void put_be32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back((uint8_t)(v >> 24)); out.push_back((uint8_t)(v >> 16));
    out.push_back((uint8_t)(v >> 8)); out.push_back((uint8_t)v);
}
uint32_t crc32_bytes(const uint8_t* p, size_t n) {
    uint32_t crc = 0xffffffffu;
    for (size_t i = 0; i < n; ++i) {
        crc ^= p[i];
        for (int k = 0; k < 8; ++k) crc = (crc >> 1) ^ (0xedb88320u & (uint32_t)(0u - (crc & 1u)));
    }
    return crc ^ 0xffffffffu;
}
void png_chunk(std::vector<uint8_t>& out, const char type[4], const std::vector<uint8_t>& data) {
    put_be32(out, (uint32_t)data.size());
    const size_t begin = out.size();
    out.insert(out.end(), type, type + 4); out.insert(out.end(), data.begin(), data.end());
    put_be32(out, crc32_bytes(out.data() + begin, out.size() - begin));
}
bool save_rgba_png(const std::string& path, int width, int height, const uint8_t* rgba) {
    if (width <= 0 || height <= 0 || !rgba) return false;
    std::vector<uint8_t> raw; raw.reserve((size_t)height * ((size_t)width * 3 + 1));
    for (int y = 0; y < height; ++y) {
        raw.push_back(0);
        for (int x = 0; x < width; ++x) {
            const uint8_t* px = rgba + ((size_t)y * width + x) * 4;
            raw.push_back(px[0]); raw.push_back(px[1]); raw.push_back(px[2]);
        }
    }
    std::vector<uint8_t> z = {0x78, 0x01}; size_t pos = 0;
    while (pos < raw.size()) {
        const size_t n = std::min<size_t>(65535, raw.size() - pos);
        z.push_back(pos + n == raw.size() ? 1 : 0);
        z.push_back((uint8_t)n); z.push_back((uint8_t)(n >> 8));
        z.push_back((uint8_t)~n); z.push_back((uint8_t)(~n >> 8));
        z.insert(z.end(), raw.begin() + pos, raw.begin() + pos + n); pos += n;
    }
    uint32_t a = 1, b = 0; for (uint8_t c : raw) { a = (a + c) % 65521; b = (b + a) % 65521; }
    put_be32(z, (b << 16) | a);
    std::vector<uint8_t> out = {0x89, 'P', 'N', 'G', 13, 10, 26, 10};
    std::vector<uint8_t> ihdr; put_be32(ihdr, (uint32_t)width); put_be32(ihdr, (uint32_t)height);
    ihdr.insert(ihdr.end(), {8, 2, 0, 0, 0});
    png_chunk(out, "IHDR", ihdr); png_chunk(out, "IDAT", z); png_chunk(out, "IEND", {});
    return vgemu::write_file_utf8(path, out.data(), out.size());
}
void save_frame(const std::string& path, const vgemu::Frame& f) {
    if (f.width <= 0 || f.height <= 0 || f.rgba.size() < (size_t)f.width * f.height * 4) return;
    save_rgba_png(path, f.width, f.height, f.rgba.data());
}
bool decode_hex(const std::string& hex, std::vector<uint8_t>& out) {
    if (hex.size() % 2) return false;
    auto digit = [](char c) { if (c >= '0' && c <= '9') return c - '0'; if (c >= 'a' && c <= 'f') return c - 'a' + 10; if (c >= 'A' && c <= 'F') return c - 'A' + 10; return -1; };
    out.clear(); out.reserve(hex.size() / 2);
    for (size_t i = 0; i < hex.size(); i += 2) { const int hi = digit(hex[i]), lo = digit(hex[i + 1]); if (hi < 0 || lo < 0) return false; out.push_back((uint8_t)((hi << 4) | lo)); }
    return true;
}
int run_encoding_test() {
    struct Case { const char* name; const char* hex; const char* layer; const char* expected; } cases[] = {
        {"gbk_patch_ui", "BF AA CA BC D3 CE CF B7", "loose-patch:patch", "开始游戏"},
        {"gbk_patch_dialogue", "D7 DC B1 E0 CE AA CE D2 CD CB B8 DF C9 D5", "loose-patch:patch", "总编为我退高烧"},
        {"cp932_native", "94 AD 8F EE", "data02000.arc", "発情"},
        {"utf8_per_string", "E6 B5 8B E8 AF 95", "loose-patch:patch", "测试"},
        {"utf16le_bom", "FF FE 2D 4E 87 65 4B 6D D5 8B", "data02000.arc", "中文测试"},
        {"utf16be_bom", "FE FF 4E 2D 65 87", "loose-patch:patch", "中文"},
        {"utf16le_zero_extended", "41 00 42 00 43 00", "data02000.arc", "ABC"},
    };
    int failed = 0;
    for (const auto& c : cases) {
        std::string hex(c.hex); hex.erase(std::remove(hex.begin(), hex.end(), ' '), hex.end());
        std::vector<uint8_t> bytes; decode_hex(hex, bytes);
        const std::string actual = vgemu::bgi_decode_text(bytes.data(), bytes.size(), c.layer);
        const bool ok = actual == c.expected;
        if (!ok) ++failed;
        std::printf("ENCODING_TEST name=%s status=%s layer=%s expected=[%s] actual=[%s]\n", c.name, ok ? "PASS" : "FAIL",
                    c.layer, c.expected, actual.c_str());
    }
    std::printf("ENCODING_TEST_SUMMARY total=7 failed=%d\n", failed);
    return failed ? 1 : 0;
}
}

#ifdef _WIN32
int wmain(int argc, wchar_t** wargv) {
    std::vector<std::string> args;
    for (int i = 0; i < argc; ++i) {
        int n = WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, nullptr, 0, nullptr, nullptr);
        std::string s((size_t)n, '\0'); WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, s.data(), n, nullptr, nullptr);
        s.resize((size_t)n - 1); args.push_back(std::move(s));
    }
    std::vector<char*> argv; for (auto& s : args) argv.push_back(s.data());
    argc = (int)argv.size();
#else
int main(int argc, char** argv) {
#endif
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--encoding-test") == 0) return run_encoding_test();
    }
    if (argc < 2) {
        std::fprintf(stderr, "usage: harness_bgi <game_dir> [--frames N] [--dump-prefix path]\n");
        return 2;
    }
    const std::string root = arg_utf8(argv[1]);
    int max_frames = 120, frames = 0;
    std::string dump_prefix;
    std::vector<std::string> inspect;
    std::vector<std::pair<std::string, std::string>> dump_images;
    for (int i = 2; i < argc; ++i) {
        if (std::strcmp(argv[i], "--frames") == 0 && i + 1 < argc) max_frames = std::max(1, std::atoi(argv[++i]));
        else if (std::strcmp(argv[i], "--dump-prefix") == 0 && i + 1 < argc) dump_prefix = arg_utf8(argv[++i]);
        else if (std::strcmp(argv[i], "--inspect") == 0 && i + 1 < argc) inspect.push_back(arg_utf8(argv[++i]));
        else if (std::strcmp(argv[i], "--dump-image") == 0 && i + 2 < argc) {
            const std::string image_name = arg_utf8(argv[++i]);
            const std::string image_path = arg_utf8(argv[++i]);
            dump_images.emplace_back(image_name, image_path);
        }
    }
    vgemu::GameSource src = vgemu::make_dir_source(root);
    vgemu::BgiEngine engine;
    int probe = engine.probe(src);
    std::printf("PROBE %d\n", probe);
    std::string err;
    if (!engine.start(src, &err)) { std::printf("START FAIL %s\n", err.c_str()); return 1; }
    std::printf("START OK title=%s archives=%d entries=%d scripts=%d hvl_archives=%d size=%dx%d\n",
                engine.stats().game_title.c_str(), engine.stats().archives, engine.stats().entries,
                engine.stats().scripts, engine.stats().hvl_ordered_archives, engine.stats().width, engine.stats().height);
    for (const auto& name : inspect) {
        std::vector<uint8_t> raw; vgemu::OverlayReadProvenance origin;
        if (!engine.read_resource(name, raw, &origin)) { std::printf("INSPECT %s read=MISS\n", name.c_str()); continue; }
        std::printf("INSPECT %s read=OK bytes=%zu layer=%s priority=%d\n", name.c_str(), raw.size(), origin.layer.c_str(), origin.priority);
        bool printable = !raw.empty() && raw.size() <= 256;
        for (uint8_t byte : raw) if (byte < 0x20 || byte > 0x7e) { printable = false; break; }
        if (printable) std::printf("INSPECT_ASCII %s text=%.*s\n", name.c_str(), (int)raw.size(), (const char*)raw.data());
        vgemu::BgiImage image; std::string image_error;
        if (vgemu::bgi_image_decode(raw.data(), raw.size(), image, &image_error)) {
            int alpha_min = 255, alpha_max = 0;
            for (size_t i = 3; i < image.rgba.size(); i += 4) { alpha_min = std::min(alpha_min, (int)image.rgba[i]); alpha_max = std::max(alpha_max, (int)image.rgba[i]); }
            std::printf("INSPECT_IMAGE %s status=OK size=%dx%d bpp=%d alpha_range=%d..%d\n", name.c_str(), image.width, image.height, image.bpp, alpha_min, alpha_max);
        } else
            std::printf("INSPECT_IMAGE %s status=UNSUPPORTED reason=%s\n", name.c_str(), image_error.c_str());
        if (raw.size() >= 16 && std::memcmp(raw.data(), "DSC FORMAT 1.00\0", 16) == 0) {
            std::vector<uint8_t> unpacked; std::string de;
            if (vgemu::bgi_dsc_decode(raw.data(), raw.size(), unpacked, &de)) {
                std::printf("INSPECT_DECODE %s status=OK bytes=%zu\n", name.c_str(), unpacked.size());
                vgemu::TextEncoding used = vgemu::TextEncoding::Unknown;
                std::string text = vgemu::decode_text_to_utf8(unpacked.data(), unpacked.size(), &used, vgemu::TextEncoding::Cp932);
                size_t shown = 0;
                for (unsigned char c : text) {
                    if (c == 0) break;
                    std::putchar(c);
                    if (++shown >= 300) break;
                }
                std::putchar('\n');
                std::printf("INSPECT_ENCODING %s encoding=%s\n", name.c_str(), vgemu::text_encoding_name(used));
            } else std::printf("INSPECT_DECODE %s status=FAIL reason=%s\n", name.c_str(), de.c_str());
        }
    }
    for (const auto& item : dump_images) {
        std::vector<uint8_t> raw; vgemu::OverlayReadProvenance origin;
        vgemu::BgiImage image; std::string image_error;
        if (!engine.read_resource(item.first, raw, &origin) ||
            !vgemu::bgi_image_decode(raw.data(), raw.size(), image, &image_error)) {
            std::printf("DUMP_IMAGE %s status=FAIL reason=%s\n", item.first.c_str(), image_error.c_str());
            continue;
        }
        const bool ok = save_rgba_png(item.second, image.width, image.height, image.rgba.data());
        std::printf("DUMP_IMAGE %s status=%s path=%s size=%dx%d bpp=%d\n", item.first.c_str(), ok ? "OK" : "WRITE_FAIL",
                    item.second.c_str(), image.width, image.height, image.bpp);
    }
    std::printf("OVERLAY AUDIT BEGIN\n%sOVERLAY AUDIT END\n", engine.overlay_audit_text().c_str());
    vgemu::Frame frame; vgemu::AudioChunk audio;
    int audio_chunks = 0; size_t audio_samples = 0; uint64_t distinct = 1469598103934665603ULL;
    for (; frames < max_frames; ++frames) {
        if (!engine.step(frame, audio)) break;
        if (frames == 0 && !dump_prefix.empty()) save_frame(dump_prefix + "_title.png", frame);
        if (!audio.pcm.empty()) { ++audio_chunks; audio_samples += audio.pcm.size(); }
        for (uint8_t byte : frame.rgba) { distinct ^= byte; distinct *= 1099511628211ULL; }
        if (frames == 1) engine.input(0, true);
        if (frames == 2) engine.input(0, false);
        if (frames == 3 && !dump_prefix.empty()) save_frame(dump_prefix + "_story.png", frame);
    }
    std::printf("SUMMARY frames=%d scenes=%d messages=%d images=%d image_fail=%d audio_rate=%d audio_channels=%d audio_chunks=%d audio_samples=%zu distinct=%016llx exited=%d\n",
                frames, engine.stats().scenes, engine.stats().messages, engine.stats().images_decoded,
                engine.stats().images_failed, engine.stats().sample_rate, engine.stats().channels, audio_chunks,
                audio_samples, (unsigned long long)distinct, engine.exited() ? 1 : 0);
    std::printf("STATUS %s\nLOG BEGIN\n%sLOG END\n", engine.status_text().c_str(), engine.log_text().c_str());
    return 0;
}
