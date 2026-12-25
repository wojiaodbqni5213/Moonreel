// Standalone CRYSTALiA PAC harness. It never modifies a source game directory.
// Usage: harness_pac --root DIR [--frames N] [--auto] [--shot FRAME:PATH] [--audit]
//        harness_pac --self-test
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

#include "vgemu/fsutil.h"
#include "vgemu/pac_engine.h"

using namespace vgemu;

namespace {

void put_be32(std::vector<uint8_t>& b, uint32_t v) {
    b.push_back((uint8_t)(v >> 24)); b.push_back((uint8_t)(v >> 16));
    b.push_back((uint8_t)(v >> 8)); b.push_back((uint8_t)v);
}
uint32_t crc_step(uint32_t crc, const uint8_t* p, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        crc ^= p[i];
        for (int k = 0; k < 8; ++k) crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)(0 - (crc & 1)));
    }
    return crc;
}
void chunk(std::vector<uint8_t>& out, const char type[4], const uint8_t* data, size_t n) {
    put_be32(out, (uint32_t)n); size_t start = out.size();
    out.insert(out.end(), type, type + 4); if (n) out.insert(out.end(), data, data + n);
    put_be32(out, crc_step(0xffffffffu, out.data() + start, out.size() - start) ^ 0xffffffffu);
}
bool write_png(const std::string& path, const Frame& f) {
    if (f.width <= 0 || f.height <= 0 || f.rgba.size() < (size_t)f.width * f.height * 4) return false;
    std::vector<uint8_t> raw; raw.reserve((size_t)f.height * ((size_t)f.width * 3 + 1));
    for (int y = 0; y < f.height; ++y) {
        raw.push_back(0);
        for (int x = 0; x < f.width; ++x) {
            const uint8_t* p = f.rgba.data() + ((size_t)y * f.width + x) * 4;
            raw.push_back(p[0]); raw.push_back(p[1]); raw.push_back(p[2]);
        }
    }
    std::vector<uint8_t> z = {0x78, 0x01};
    for (size_t pos = 0; pos < raw.size();) {
        const size_t n = std::min<size_t>(65535, raw.size() - pos); const bool last = pos + n == raw.size();
        z.push_back(last ? 1 : 0); z.push_back((uint8_t)n); z.push_back((uint8_t)(n >> 8));
        z.push_back((uint8_t)~n); z.push_back((uint8_t)(~n >> 8));
        z.insert(z.end(), raw.begin() + pos, raw.begin() + pos + n); pos += n;
    }
    uint32_t a = 1, b = 0; for (uint8_t c : raw) { a = (a + c) % 65521; b = (b + a) % 65521; }
    put_be32(z, (b << 16) | a);
    std::vector<uint8_t> out = {0x89, 'P', 'N', 'G', 13, 10, 26, 10}, ihdr;
    put_be32(ihdr, (uint32_t)f.width); put_be32(ihdr, (uint32_t)f.height);
    ihdr.insert(ihdr.end(), {8, 2, 0, 0, 0});
    chunk(out, "IHDR", ihdr.data(), ihdr.size()); chunk(out, "IDAT", z.data(), z.size()); chunk(out, "IEND", nullptr, 0);
    return write_file_utf8(path, out.data(), out.size());
}
bool parse_shot(const std::string& s, int& frame, std::string& path) {
    const size_t colon = s.find(':'); if (colon == std::string::npos) return false;
    char* end = nullptr; long n = std::strtol(s.substr(0, colon).c_str(), &end, 10);
    if (!end || *end || n < 0 || n > 1000000) return false;
    frame = (int)n; path = s.substr(colon + 1); return !path.empty();
}
// Minimal GDI Unicode glyph raster (coverage alpha) for rendering ADV preview frames.
#ifdef _WIN32
static int CALLBACK harness_enum_face(const LOGFONTW*, const TEXTMETRICW*, DWORD, LPARAM lp) {
    std::wstring* out = (std::wstring*)lp;
    if (out->empty()) *out = L"Microsoft YaHei";
    return 0;  // caller reads face from lf below via second variant
}
struct FaceEnumCtx { std::wstring face; };
static int CALLBACK harness_enum_face2(const LOGFONTW* lf, const TEXTMETRICW*, DWORD, LPARAM lp) {
    FaceEnumCtx* c = (FaceEnumCtx*)lp;
    if (c->face.empty()) c->face = lf->lfFaceName;
    return 0;
}
#endif
SoftGlyphRaster make_harness_glyph_raster(const std::string& font_path = std::string()) {
#ifdef _WIN32
    std::wstring face = L"Microsoft YaHei";
    if (!font_path.empty()) {
        const int wn = MultiByteToWideChar(CP_UTF8, 0, font_path.c_str(), -1, nullptr, 0);
        if (wn > 0) {
            std::wstring wp((size_t)wn - 1, L'\0');
            MultiByteToWideChar(CP_UTF8, 0, font_path.c_str(), -1, wp.data(), wn);
            if (AddFontResourceExW(wp.c_str(), FR_PRIVATE, nullptr) > 0) {
                HDC tmp = CreateCompatibleDC(nullptr);
                if (tmp) {
                    LOGFONTW q{}; q.lfCharSet = DEFAULT_CHARSET; q.lfFaceName[0] = 0;
                    FaceEnumCtx ctx;
                    EnumFontFamiliesExW(tmp, &q, harness_enum_face2, (LPARAM)&ctx, 0);
                    if (!ctx.face.empty()) face = ctx.face;
                    DeleteDC(tmp);
                }
            }
        }
    }
    return [face](uint32_t codepoint, int size, SoftGlyph& out) -> bool {
        static HDC hdc = CreateCompatibleDC(nullptr);
        if (!hdc) return false;
        LOGFONTW lf{};
        lf.lfHeight = -size;
        lf.lfWeight = FW_NORMAL;
        lf.lfCharSet = DEFAULT_CHARSET;
        lf.lfQuality = ANTIALIASED_QUALITY;
        wcscpy_s(lf.lfFaceName, face.c_str());
        HFONT font = CreateFontIndirectW(&lf);
        if (!font) return false;
        HFONT old = (HFONT)SelectObject(hdc, font);
        wchar_t wc[2] = {0, 0};
        uint32_t cp = codepoint;
        if (cp < 0x10000) wc[0] = (wchar_t)cp;
        else { cp -= 0x10000; wc[0] = (wchar_t)(0xD800 + (cp >> 10)); wc[1] = (wchar_t)(0xDC00 + (cp & 0x3FF)); }
        GLYPHMETRICS gm{};
        MAT2 mat = {{0, 1}, {0, 0}, {0, 0}, {0, 1}};
        DWORD need = GetGlyphOutlineW(hdc, wc[0], GGO_GRAY8_BITMAP, &gm, 0, nullptr, &mat);
        bool ok = false;
        if (need > 0 && need < (1u << 24) && gm.gmBlackBoxX > 0 && gm.gmBlackBoxY > 0) {
            std::vector<uint8_t> buf(need);
            if (GetGlyphOutlineW(hdc, wc[0], GGO_GRAY8_BITMAP, &gm, need, buf.data(), &mat) != GDI_ERROR) {
                const int bw = (int)((gm.gmBlackBoxX + 3) & ~3);
                out.width = (int)gm.gmBlackBoxX;
                out.height = (int)gm.gmBlackBoxY;
                out.alpha.assign((size_t)out.width * out.height, 0);
                for (int y = 0; y < out.height; ++y)
                    for (int x = 0; x < out.width; ++x) {
                        const uint8_t v = buf[(size_t)y * bw + x];
                        out.alpha[(size_t)y * out.width + x] = (uint8_t)(v >= 64 ? 255 : v * 255 / 64);
                    }
                ok = true;
            }
        }
        SelectObject(hdc, old);
        DeleteObject(font);
        return ok;
    };
#else
    return SoftGlyphRaster();
#endif
}
int self_test() {
    const std::string base = "G:/VGEmuTmp/build_pac4/selftest/base.pac";
    const std::string patch = "G:/VGEmuTmp/build_pac4/selftest/patch.pac";
    const std::string dir = "G:/VGEmuTmp/build_pac4/selftest";
    if (!ensure_dir_utf8(dir)) return 2;
    auto make_pac = [](const std::string& path, const std::string& name, const std::string& payload) {
        std::vector<uint8_t> b(0x804 + 40, 0); std::memcpy(b.data(), "PAC ", 4);
        b[8] = 1; std::memcpy(b.data() + 0x804, name.c_str(), std::min<size_t>(31, name.size()));
        const uint32_t size = (uint32_t)payload.size(), off = (uint32_t)b.size();
        std::memcpy(b.data() + 0x824, &size, 4); std::memcpy(b.data() + 0x828, &off, 4);
        b.insert(b.end(), payload.begin(), payload.end()); return write_file_utf8(path, b.data(), b.size());
    };
    if (!make_pac(base, "A.DAT", "base") || !make_pac(patch, "A.DAT", "patch")) return 3;
    auto a = std::make_shared<PacArchive>(), p = std::make_shared<PacArchive>();
    std::string err;
    if (!a->open(base, &err) || !p->open(patch, &err) || a->find("a.dat") != 0) { std::cerr << err << "\n"; return 4; }
    std::vector<uint8_t> bytes;
    if (!p->read(0, bytes) || std::string(bytes.begin(), bytes.end()) != "patch") return 5;
    OverlaySource overlay;
    auto add = [&](const std::shared_ptr<PacArchive>& arc, const std::string& name, int priority) {
        std::vector<OverlayEntry> es;
        for (size_t i = 0; i < arc->entries().size(); ++i) {
            OverlayEntry e; e.path = arc->entries()[i].name; e.size = arc->entries()[i].size;
            e.read = [arc, i](std::vector<uint8_t>& out) { return arc->read(i, out); }; es.push_back(std::move(e));
        }
        return overlay.add_entries(name, priority, std::move(es), &err);
    };
    if (!add(a, "original", 10) || !add(p, "patch", 20) || !overlay.read_file("a.dat", bytes) ||
        std::string(bytes.begin(), bytes.end()) != "patch") return 6;
    Image image; PacImageInfo meta; const uint8_t invalid[] = {'N', 'O', 'P', 'E'};
    if (pac_pgd_decode(invalid, sizeof(invalid), image, &meta, nullptr)) return 7;
    // One 1x1 method-3 BGR image compressed as a single literal run.
    std::vector<uint8_t> pgd(0x28, 0);
    std::memcpy(pgd.data(), "GE ", 3); pgd[12] = 1; pgd[16] = 1; pgd[28] = 3;
    const uint8_t decoded[] = {0, 0, 24, 0, 1, 0, 1, 0, 1, 0x11, 0x22, 0x33};
    std::vector<uint8_t> packed = {0, (uint8_t)sizeof(decoded)};
    packed.insert(packed.end(), decoded, decoded + sizeof(decoded));
    const uint32_t unpacked_size = (uint32_t)sizeof(decoded), packed_size = (uint32_t)packed.size();
    std::memcpy(pgd.data() + 0x20, &unpacked_size, 4); std::memcpy(pgd.data() + 0x24, &packed_size, 4);
    pgd.insert(pgd.end(), packed.begin(), packed.end());
    if (!pac_pgd_decode(pgd.data(), pgd.size(), image, &meta, &err) || image.width != 1 || image.height != 1 ||
        image.bgra.size() != 4 || image.bgra[0] != 0x11 || image.bgra[1] != 0x22 || image.bgra[2] != 0x33 || image.bgra[3] != 255) {
        std::cerr << "PGD method 3 self-test failed: " << err << "\\n"; return 8;
    }
    std::cout << "PAC_SELF_TEST=PASS\n" << overlay.audit_text();
    return 0;
}

}  // namespace

int run_harness(int argc, char** argv) {
    if (argc == 2 && std::string(argv[1]) == "--self-test") return self_test();
    std::string root, out_dir, shot_path, vm_report, vm_shot; int frames = 180, shot_frame = -1; bool auto_click = false, audit = false; int vm_steps = 0;
    int vm_scene = -1, vm_scene_steps = 0, vm_lines = 0;
    std::vector<std::string> reads;
    std::vector<std::pair<long, uint32_t>> callbacks;
    std::vector<std::pair<long, std::string>> shots_at;
    std::vector<std::pair<int, std::string>> click_frames;   // FRAME:X,Y
    long run_limit = 0;
    int pointer_x = -1, pointer_y = -1;
    bool vm_buttons = false;
    bool vm_scene_full = false;
    std::string save_dir;
    bool save_test = false;
    std::string audio_wav;
    std::vector<std::pair<std::string, std::string>> images;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--root" && i + 1 < argc) root = argv[++i];
        else if (arg == "--frames" && i + 1 < argc) frames = std::max(1, std::atoi(argv[++i]));
        else if (arg == "--auto") auto_click = true;
        else if (arg == "--audit") audit = true;
        else if (arg == "--vm-steps" && i + 1 < argc) vm_steps = std::max(0, std::atoi(argv[++i]));
        else if (arg == "--vm-report" && i + 1 < argc) vm_report = argv[++i];
        else if (arg == "--vm-scene" && i + 1 < argc) vm_scene = std::atoi(argv[++i]);
        else if (arg == "--vm-scene-steps" && i + 1 < argc) vm_scene_steps = std::max(0, std::atoi(argv[++i]));
        else if (arg == "--vm-lines" && i + 1 < argc) vm_lines = std::max(0, std::atoi(argv[++i]));
        else if (arg == "--vm-shot" && i + 1 < argc) vm_shot = argv[++i];
        else if (arg == "--vm-callback" && i + 1 < argc) {
            const std::string v = argv[++i]; const size_t c = v.find(':');
            if (c == std::string::npos) return 2;
            callbacks.emplace_back(std::atol(v.substr(0, c).c_str()), (uint32_t)std::strtoul(v.substr(c + 1).c_str(), nullptr, 0));
        } else if (arg == "--vm-shot-at" && i + 1 < argc) {
            const std::string v = argv[++i]; const size_t c = v.find(':');
            if (c == std::string::npos) return 2;
            shots_at.emplace_back(std::atol(v.substr(0, c).c_str()), v.substr(c + 1));
        } else if (arg == "--vm-until-text" && i + 1 < argc) run_limit = std::atol(argv[++i]);
        else if (arg == "--pointer" && i + 1 < argc) { const std::string v = argv[++i]; const size_t c = v.find(','); if (c == std::string::npos) return 2; pointer_x = std::atoi(v.substr(0, c).c_str()); pointer_y = std::atoi(v.substr(c + 1).c_str()); }
        else if (arg == "--click-frame" && i + 1 < argc) {
            const std::string v = argv[++i]; const size_t c = v.find(':');
            if (c == std::string::npos) return 2;
            click_frames.emplace_back(std::atoi(v.substr(0, c).c_str()), v.substr(c + 1));
        } else if (arg == "--vm-buttons") vm_buttons = true;
        else if (arg == "--vm-scene-full") vm_scene_full = true;
        else if (arg == "--save-dir" && i + 1 < argc) save_dir = argv[++i];
        else if (arg == "--save-test") save_test = true;
        else if (arg == "--audio-wav" && i + 1 < argc) audio_wav = argv[++i];
        else if (arg == "--out" && i + 1 < argc) out_dir = argv[++i];
        else if (arg == "--read" && i + 1 < argc) reads.push_back(argv[++i]);
        else if (arg == "--image" && i + 1 < argc) {
            const std::string v = argv[++i]; const size_t colon = v.find(':');
            if (colon == std::string::npos || colon == 0 || colon + 1 >= v.size()) return 2;
            images.emplace_back(v.substr(0, colon), v.substr(colon + 1));
        } else if (arg == "--shot" && i + 1 < argc) { if (!parse_shot(argv[++i], shot_frame, shot_path)) return 2; }
        else { std::cerr << "Usage: harness_pac --root DIR [--frames N] [--auto] [--shot FRAME:PATH] [--out DIR] [--read NAME] [--image NAME:PATH] [--audit] [--vm-steps N] [--vm-report PATH] [--vm-scene POINT] [--vm-scene-steps N] [--vm-lines K] [--vm-shot PATH] | --self-test\n"; return 2; }
    }
    if (root.empty()) { std::cerr << "--root required\n"; return 2; }
    PacEngine engine; std::string err; GameSource src = make_dir_source(root);
    const int probe = engine.probe(src); std::cout << "PROBE=" << probe << "\n";
    if (!engine.start(src, &err)) { std::cerr << "START_FAIL=" << err << "\n"; return 3; }
    std::cout << "START_OK archives=" << engine.stats().archives << " entries=" << engine.stats().archive_entries
              << " patches=" << engine.stats().patch_archives << ":" << engine.stats().patch_entries
              << " loosePatchDirs=" << engine.stats().loose_patch_files << " loosePatchEntries=" << engine.stats().loose_patch_entries
              << " initial=" << engine.stats().initial_resource << "\n";
    if (!out_dir.empty()) ensure_dir_utf8(out_dir);
    if (!save_dir.empty()) { ensure_dir_utf8(save_dir); if (engine.sv20_loaded()) engine.sv20().set_save_dir(save_dir); }
    if (!shot_path.empty() && !out_dir.empty() && shot_path.find(':') == std::string::npos) ensure_dir_utf8(out_dir);
    engine.set_glyph_raster(make_harness_glyph_raster(engine.configured_font_path()));
    if (!engine.configured_font_path().empty()) std::cout << "VGEMU_FONT_USED=" << engine.configured_font_path() << "\n";
    std::cout << "VGEMU_CONFIG present=" << (engine.game_config().present ? 1 : 0) << " enc=" << engine.game_config().text.encoding_name << " enc_source=" << engine.game_config().text.encoding_source << " font_source=" << engine.game_config().text.font_source << "\n";
    if (vm_steps > 0 || vm_scene >= 0 || !vm_report.empty()) engine.set_vm_runtime(false);
    if (engine.vm_runtime()) {
        if ((pointer_x < 0 || pointer_y < 0) && auto_click) { pointer_x = 170; pointer_y = 180; }
        if (pointer_x >= 0 && pointer_y >= 0) engine.set_pointer(pointer_x, pointer_y);
    }
    for (const auto& name : reads) {
        std::vector<uint8_t> data; OverlayReadProvenance provenance;
        if (engine.read_resource(name, data, &provenance))
            std::cout << "READ_OK path=" << name << " layer=" << provenance.layer << " priority=" << provenance.priority << " bytes=" << data.size() << "\n";
        else std::cout << "READ_FAIL path=" << name << "\n";
    }
    for (const auto& item : images) {
        Image image; PacImageInfo meta; OverlayReadProvenance provenance;
        if (!engine.preview_image(item.first, image, &meta, &provenance)) {
            std::cout << "IMAGE_FAIL path=" << item.first << "\n";
            continue;
        }
        Frame img_frame; img_frame.width = image.width; img_frame.height = image.height;
        img_frame.rgba.resize((size_t)image.width * (size_t)image.height * 4);
        for (size_t p = 0; p < (size_t)image.width * (size_t)image.height; ++p) {
            img_frame.rgba[p * 4] = image.bgra[p * 4 + 2];
            img_frame.rgba[p * 4 + 1] = image.bgra[p * 4 + 1];
            img_frame.rgba[p * 4 + 2] = image.bgra[p * 4];
            img_frame.rgba[p * 4 + 3] = image.bgra[p * 4 + 3];
        }
        const std::filesystem::path parent = std::filesystem::u8path(item.second).parent_path();
        if (!parent.empty()) ensure_dir_utf8(parent.u8string());
        if (!write_png(item.second, img_frame)) { std::cout << "IMAGE_FAIL path=" << item.first << " reason=write\n"; continue; }
        std::cout << "IMAGE_OK path=" << item.first << " layer=" << provenance.layer << " dimensions=" << image.width << "x" << image.height
                  << " origin=" << meta.x << "," << meta.y << " method=" << meta.method
                  << " incremental=" << (meta.incremental ? "yes" : "no") << " out=" << item.second << "\n";
    }
    if ((vm_steps > 0 || run_limit > 0) && engine.sv20_loaded()) {
        Sv20Vm& vm = engine.sv20();
        const uint32_t vs_entry_pc = vm.stats().entry_pc;
        vm.reset(vs_entry_pc);
        const long limit = run_limit > 0 ? run_limit : vm_steps;
        size_t ci = 0; long stop_step = -1;
        for (long s = 0; s < limit; ++s) {
            while (ci < callbacks.size() && callbacks[ci].first <= (long)vm.stats().steps) { vm.queue_gosub(callbacks[ci].second); ++ci; }
            if (!vm.step()) break;
            for (const auto& sa : shots_at) {
                if ((long)vm.stats().steps == sa.first) {
                    const int w = engine.stats().width, h = engine.stats().height;
                    SoftSurface canvas; canvas.reset(w, h); canvas.clear(0, 0, 0, 255);
                    const SoftGlyphRaster raster = make_harness_glyph_raster();
                    const bool drawn = vm.render_dialogue(canvas, raster, w, h);
                    Frame f; canvas.to_frame(f);
                    const std::filesystem::path parent = std::filesystem::u8path(sa.second).parent_path();
                    if (!parent.empty()) ensure_dir_utf8(parent.u8string());
                    if (write_png(sa.second, f)) std::cout << "VM_SHOT_AT step=" << sa.first << " path=" << sa.second << " drawn=" << (drawn ? 1 : 0) << " text=" << vm.cur_text << "\n";
                }
            }
            if (run_limit > 0 && vm.text_visible && !vm.cur_text.empty()) { stop_step = (long)vm.stats().steps; break; }
        }
        vm.run(0);
        if (stop_step >= 0) std::cout << "VM_STOP_AT_TEXT step=" << stop_step << "\n";
        const Sv20Stats& vs = vm.stats();
        std::cout << "SV20_RUN steps=" << vs.steps << " pc=0x" << std::hex << vs.pc << std::dec << " invokes=" << vs.invokes
                  << " distinct=" << vs.distinct_invokes << " frames=" << vs.points << " halted=" << (vs.halted ? 1 : 0)
                  << " reason=" << vs.halt_reason << "\n";
        std::cout << "SV20_TEXT entries=" << vs.text_entries << " layer=" << vs.text_layer << " gbk=" << vs.text_gbk
                  << " cp932=" << vs.text_cp932 << " decodeFailed=" << vs.text_decode_failed << "\n";
        {
            const auto hist = vm.invoke_histogram();
            std::cout << "SV20_INVOKES distinct=" << hist.size() << "\n";
            for (size_t i = 0; i < hist.size() && i < 200; ++i) {
                std::cout << "SV20_INVOKE cmd=0x" << std::hex << hist[i].first << std::dec << " count=" << hist[i].second << "\n";
            }
            std::cout << "SV20_STATE vars0..7=";
            for (int i = 0; i < 8; ++i) std::cout << (i ? "," : "") << vm.debug_var((uint32_t)i);
            std::cout << "\n";
            const auto fr = vm.debug_frames();
            std::cout << "SV20_FRAMES depth=" << fr.size() << " top=";
            for (size_t i = fr.size(); i > 0 && i + 8 > fr.size(); --i) std::cout << "0x" << std::hex << (fr[i - 1] - 4) << std::dec << ",";
            std::cout << "\n";
            const auto as = vm.debug_argstack();
            std::cout << "SV20_TICK=" << vm.debug_tick() << " argstack=" << as.size() << " top=";
            for (size_t i = as.size(); i > 0 && i + 4 > as.size(); --i) std::cout << as[i - 1] << ",";
            std::cout << "\n";
        }
        std::cout << "SV20_PRINTF count=" << vm.printf_log.size() << "\n";
        for (const auto& l : vm.printf_log) std::cout << "SV20_PRINTF_LINE " << l << "\n";
        for (const auto& e : vm.event_log) std::cout << "SV20_EVENT " << e << "\n";
    }
    if (!vm_report.empty() && engine.sv20_loaded()) {
        const Sv20Vm& vm = engine.sv20(); const Sv20Stats& vs = vm.stats();
        std::string r;
        r += "sv20_loaded=1\n";
        r += "script_bytes=" + std::to_string(vs.script_bytes) + " layer=" + vs.script_layer + " entry_pc=" + [&]{ char b[16]; std::snprintf(b, sizeof b, "0x%x", vs.entry_pc); return std::string(b); }() + " points=" + std::to_string(vs.points) + "\n";
        r += "text_entries=" + std::to_string(vs.text_entries) + " text_layer=" + vs.text_layer + " gbk=" + std::to_string(vs.text_gbk) + " cp932=" + std::to_string(vs.text_cp932) + " decode_failed=" + std::to_string(vs.text_decode_failed) + " from_loose=" + std::to_string(vs.text_from_loose_patch) + "\n";
        r += "mem_bytes=" + std::to_string(vs.mem_bytes) + " graphic_entries=" + std::to_string(vs.graphic_entries) + " file_entries=" + std::to_string(vs.file_entries) + "\n";
        r += "TEXT_SAMPLE_BEGIN\n";
        size_t n = vm.texts.size(); size_t step = n > 40 ? n / 20 : 1;
        for (size_t i = 0; i < n; i += step) r += std::to_string(i) + "\t" + (vm.text_is_gbk((uint32_t)i) ? "gbk" : "cp932") + "\t" + vm.texts[i].substr(0, 120) + "\n";
        r += "TEXT_SAMPLE_END\n";
        const std::filesystem::path parent = std::filesystem::u8path(vm_report).parent_path();
        if (!parent.empty()) ensure_dir_utf8(parent.u8string());
        write_file_utf8(vm_report, r.data(), r.size());
    }
    if (vm_scene >= 0 && engine.sv20_loaded()) {
        Sv20Vm& vm = engine.sv20();
        vm.reset_to_point((uint32_t)vm_scene);
        const int steps = vm_scene_steps > 0 ? vm_scene_steps : std::max(vm_steps, 20000);
        // Auto-advance preview: run the real script until the first ADV line is on screen.
        int done = 0;
        for (; done < steps; ++done) {
            if (!vm.step()) { ++done; break; }
            if (!vm_scene_full && vm.text_visible && !vm.cur_text.empty()) break;
        }
        vm.run(0);
        const Sv20Stats& vs = vm.stats();
        std::cout << "SV20_SCENE point=" << vm_scene << " pc=0x" << std::hex << vs.pc << std::dec << " steps=" << vs.steps << " invokes=" << vs.invokes << " distinct=" << vs.distinct_invokes
                  << " text_calls=" << vs.text_calls << " text_shown=" << vs.text_shown << " dialogue_lines=" << vs.dialogue_lines
                  << " wait_clicks=" << vs.wait_clicks << " text_record=" << vs.text_record << " name_record=" << vs.name_record
                  << " halted=" << (vs.halted ? 1 : 0) << " reason=" << vs.halt_reason << "\n";
        const std::vector<std::string>& lines = vm.dialogue_log.empty() ? vm.scene_lines : vm.dialogue_log;
        const size_t show = std::min<size_t>(lines.size(), vm_lines > 0 ? (size_t)vm_lines : lines.size());
        for (size_t i = 0; i < show; ++i) std::cout << "SV20_DIALOGUE_LINE[" << i << "] " << lines[i] << "\n";
        std::cout << "SV20_CURRENT name=" << vm.cur_name << " | text=" << vm.cur_text << "\n";
        if (!vm_shot.empty()) {
            const int w = engine.stats().width, h = engine.stats().height;
            SoftSurface canvas; canvas.reset(w, h); canvas.clear(0, 0, 0, 255);
            const SoftGlyphRaster raster = make_harness_glyph_raster();
            const bool drawn = vm.render_dialogue(canvas, raster, w, h);
            Frame f; canvas.to_frame(f);
            const std::filesystem::path parent = std::filesystem::u8path(vm_shot).parent_path();
            if (!parent.empty()) ensure_dir_utf8(parent.u8string());
            if (write_png(vm_shot, f)) std::cout << "VM_SHOT=" << vm_shot << " drawn=" << (drawn ? 1 : 0) << " size=" << w << "x" << h << "\n";
            else std::cerr << "VM_SHOT_FAIL=" << vm_shot << "\n";
        }
    }
    Frame frame; AudioChunk audio; int shown = 0;
    // R9-03 audio capture: accumulate every AudioChunk the engine emits.
    long long audio_chunks = 0, audio_samples = 0, audio_nonzero = 0, audio_clipped = 0;
    int audio_peak = 0, audio_rate = 0, audio_channels = 0;
    std::vector<int16_t> audio_capture;
    auto capture_audio = [&]() {
        if (audio.pcm.empty()) return;
        ++audio_chunks; audio_rate = audio.sample_rate; audio_channels = audio.channels;
        for (int16_t s : audio.pcm) {
            ++audio_samples;
            if (s) ++audio_nonzero;
            const int v = s < 0 ? -s : s;
            if (v > audio_peak) audio_peak = v;
            if (s == 32767 || s == -32768) ++audio_clipped;
        }
        if (!audio_wav.empty() && audio_capture.size() < (size_t)audio.sample_rate * 2 * 30) audio_capture.insert(audio_capture.end(), audio.pcm.begin(), audio.pcm.end());
    };
    auto write_shot = [&](int i) {
        if (i != shot_frame || shot_path.empty()) return;
        const std::string path = shot_path.find(':') == std::string::npos && !out_dir.empty() ? out_dir + "/" + shot_path : shot_path;
        const std::filesystem::path parent = std::filesystem::u8path(path).parent_path();
        if (!parent.empty()) ensure_dir_utf8(parent.u8string());
        if (!write_png(path, frame)) std::cerr << "SHOT_FAIL=" << path << "\n";
        else std::cout << "SHOT=" << path << " resource=" << engine.current_resource() << "\n";
    };
    if (engine.vm_runtime()) {
        for (int i = 0; i < frames; ++i) {
            if (auto_click && i > 0 && i % 45 == 0) { engine.input(0, true); engine.input(0, false); }
            for (const auto& cf : click_frames) {
                if (cf.first != i) continue;
                const size_t c = cf.second.find(',');
                if (c != std::string::npos) engine.set_pointer(std::atoi(cf.second.substr(0, c).c_str()), std::atoi(cf.second.substr(c + 1).c_str()));
                engine.input(0, true); engine.input(0, false);
            }
            if (!engine.step(frame, audio)) break;
            capture_audio();
            if (frame.width > 0 && frame.height > 0) ++shown;
            write_shot(i);
        }
    } else {
        for (int i = 0; i < frames; ++i) {
            if (auto_click && i % 45 == 44) { engine.input(0, true); engine.input(0, false); }
            if (!engine.step(frame, audio)) break;
            capture_audio();
            if (i == shot_frame) { engine.input(0, true); engine.input(0, false); }
            if (!engine.step(frame, audio)) break;
            capture_audio();
            if (frame.width > 0 && frame.height > 0) ++shown;
            write_shot(i);
        }
    }
    std::cout << "FRAMES=" << shown << " current=" << engine.current_resource() << " images_ok=" << engine.stats().image_decoded
              << " images_failed=" << engine.stats().image_failed << " scripts=" << engine.stats().scripts << " audio=" << engine.stats().audio << "\n";
    std::cout << "AUDIO_PCM chunks=" << audio_chunks << " rate=" << audio_rate << " channels=" << audio_channels
              << " samples=" << audio_samples << " nonzero=" << audio_nonzero << " peak=" << audio_peak
              << " clipped=" << audio_clipped << "\n";
    if (!audio_wav.empty() && audio_rate > 0 && audio_channels > 0 && !audio_capture.empty()) {
        const uint32_t data_bytes = (uint32_t)(audio_capture.size() * 2), riff_size = 36 + data_bytes;
        const uint16_t fmt = 1, ch = (uint16_t)audio_channels, align = (uint16_t)(ch * 2), bits = 16;
        const uint32_t sr = (uint32_t)audio_rate, byte_rate = sr * align, fmt_size = 16;
        std::vector<uint8_t> w;
        auto put = [&](const void* p, size_t n) { const uint8_t* b = (const uint8_t*)p; w.insert(w.end(), b, b + n); };
        put("RIFF", 4); put(&riff_size, 4); put("WAVEfmt ", 8); put(&fmt_size, 4); put(&fmt, 2); put(&ch, 2);
        put(&sr, 4); put(&byte_rate, 4); put(&align, 2); put(&bits, 2); put("data", 4); put(&data_bytes, 4);
        put(audio_capture.data(), audio_capture.size() * 2);
        const std::filesystem::path parent = std::filesystem::u8path(audio_wav).parent_path();
        if (!parent.empty()) ensure_dir_utf8(parent.u8string());
        if (write_file_utf8(audio_wav, w.data(), w.size())) std::cout << "AUDIO_WAV path=" << audio_wav << " bytes=" << w.size() << " frames=" << audio_capture.size() / (size_t)ch << "\n";
        else std::cout << "AUDIO_WAV_FAIL path=" << audio_wav << "\n";
    }
    if (engine.sv20_loaded()) {
        Sv20Vm& vm = engine.sv20(); const Sv20Stats& vs = vm.stats();
        std::cout << "VM_RUNTIME runtime=" << (engine.vm_runtime() ? 1 : 0) << " pc=0x" << std::hex << vs.pc << std::dec
                  << " steps=" << vs.steps << " invokes=" << vs.invokes << " distinct=" << vs.distinct_invokes
                  << " text_calls=" << vs.text_calls << " text_shown=" << vs.text_shown << " dialogue_lines=" << vs.dialogue_lines
                  << " wait_clicks=" << vs.wait_clicks << " buttons=" << vs.buttons_registered << " clicked=" << vs.buttons_clicked
                  << " callbacks=" << vs.callback_points_run << " sprites=" << vs.sprites_loaded
                  << " bgm_plays=" << vs.bgm_plays << " se_plays=" << vs.se_plays << " voice_plays=" << vs.voice_plays
                  << " saves_written=" << vs.saves_written << " saves_read=" << vs.saves_read
                  << " scene=" << (engine.vm_scene_active() ? 1 : 0) << " halted=" << (vs.halted ? 1 : 0) << " reason=" << vs.halt_reason << "\n";
        std::cout << "VM_AUDIO_PCM bgm_decoded=" << vs.bgm_decoded << " voice_decoded=" << vs.voice_decoded << " se_decoded=" << vs.se_decoded
                  << " bgm_failed=" << vs.bgm_decode_failed << " voice_failed=" << vs.voice_decode_failed << " se_failed=" << vs.se_decode_failed
                  << " bgm_frames=" << vs.bgm_pcm_frames << " voice_frames=" << vs.voice_pcm_frames
                  << " mixed_frames=" << vs.audio_mixed_frames << " peak=" << vs.audio_peak << " clipped=" << vs.audio_clipped << "\n";
        std::cout << "VM_FONT pal_ready=" << vs.pal_font_ready << " pal_glyphs=" << vs.pal_font_glyphs << " pal_texts=" << vs.pal_font_texts << "\n";
        if (!vm.cur_name.empty() || !vm.cur_text.empty()) std::cout << "VM_CURRENT name=" << vm.cur_name << " | text=" << vm.cur_text << "\n";
        if (vm_lines > 0) {
            const auto& dl = vm.dialogue_log;
            for (size_t i = 0; i < dl.size() && i < (size_t)vm_lines; ++i) std::cout << "VM_LINE[" << i << "] " << dl[i] << "\n";
        }
        const auto& rn = vm.resource_names;
        for (size_t i = 0; i < rn.size() && i < 80; ++i) std::cout << "VM_RESOURCE " << rn[i] << "\n";
        const auto& ae = vm.audio_events;
        for (size_t i = 0; i < ae.size() && i < 80; ++i) std::cout << "VM_AUDIO " << ae[i] << "\n";
        if (vm_buttons) std::cout << "VM_BUTTONS_BEGIN\n" << vm.buttons_summary() << "VM_BUTTONS_END\n";
        if (save_test && !save_dir.empty()) {
            const uint32_t pc_before = vm.debug_pc();
            const bool wrote = vm.save_slot_to(save_dir, 0);
            const bool loaded = vm.load_slot_from(save_dir, 0);
            const uint32_t pc_after = vm.debug_pc();
            std::cout << "VM_SAVE_TEST wrote=" << (wrote ? 1 : 0) << " loaded=" << (loaded ? 1 : 0)
                      << " pc_before=0x" << std::hex << pc_before << " pc_after=0x" << pc_after << std::dec << "\n";
        }
    }
    std::cout << "ENGINE_LOG_BEGIN\n" << engine.log_text() << "ENGINE_LOG_END\n";
    if (audit) std::cout << "OVERLAY_AUDIT_BEGIN\n" << engine.overlay_audit_text() << "OVERLAY_AUDIT_END\n";
    return 0;
}

#ifdef _WIN32
int wmain(int argc, wchar_t** wargv) {
    std::vector<std::string> args; args.reserve((size_t)argc);
    for (int i = 0; i < argc; ++i) {
        const int n = WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, nullptr, 0, nullptr, nullptr);
        if (n <= 0) return 2;
        std::string s((size_t)n - 1, '\0');
        WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, s.data(), n, nullptr, nullptr); args.push_back(std::move(s));
    }
    std::vector<char*> argv; for (auto& s : args) argv.push_back(s.data());
    return run_harness(argc, argv.data());
}
#else
int main(int argc, char** argv) { return run_harness(argc, argv); }
#endif
