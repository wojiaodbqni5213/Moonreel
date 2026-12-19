// VGEmu core — krkr 可玩性验证 harness（自写测试 main）
// 用法：harness_krkrplay <game_dir> [--frames=N] [--outdir=DIR] [--name=PFX]
//        [--shot=f1,f2,...] [--click=frame:x:y]... [--down=frame:action]... [--up=frame:action]...
//        [--auto=frame:duration]... [--key=frame:action:duration]... [--log=FILE] [--no-glyph]
//        [--scale=N] [--verbose]
// 坐标：click 的 x,y 为 1280x720 平台逻辑坐标（KrkrEngine::set_pointer 语义）。
// 输出帧：PPM (P6) 写入 outdir/<name>_f<frame>.ppm；stdout 打印每帧图像签名变化摘要与日志增量。
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "vgemu/engine.h"
#include "vgemu/fsutil.h"
#include "vgemu/krkr_engine.h"
#include "vgemu/krkr_gdi_glyph.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

using namespace vgemu;

namespace {

struct Ev {
    int frame = 0;
    int kind = 0;  // 0=click, 1=down, 2=up
    int x = 0, y = 0;
    int action = 0;
};

bool write_ppm(const std::string& path, const Frame& f, int scale) {
    if (f.width <= 0 || f.height <= 0 || f.rgba.size() < (size_t)f.width * f.height * 4) return false;
    if (scale < 1) scale = 1;
    int ow = (f.width + scale - 1) / scale, oh = (f.height + scale - 1) / scale;
    FILE* fp = open_file_utf8(path, "wb");
    if (!fp) return false;
    bool ok = std::fprintf(fp, "P6\n%d %d\n255\n", ow, oh) > 0;
    std::vector<uint8_t> row((size_t)ow * 3);
    for (int y = 0; ok && y < oh; ++y) {
        for (int x = 0; x < ow; ++x) {
            uint32_t r = 0, g = 0, b = 0, n = 0;
            for (int dy = 0; dy < scale; ++dy) {
                int yy = y * scale + dy;
                if (yy >= f.height) break;
                for (int dx = 0; dx < scale; ++dx) {
                    int xx = x * scale + dx;
                    if (xx >= f.width) break;
                    const uint8_t* p = &f.rgba[((size_t)yy * f.width + xx) * 4];
                    r += p[0];
                    g += p[1];
                    b += p[2];
                    ++n;
                }
            }
            if (!n) n = 1;
            row[x * 3 + 0] = (uint8_t)(r / n);
            row[x * 3 + 1] = (uint8_t)(g / n);
            row[x * 3 + 2] = (uint8_t)(b / n);
        }
        ok = std::fwrite(row.data(), 1, row.size(), fp) == row.size();
    }
    if (std::fclose(fp) != 0) ok = false;
    return ok;
}

uint64_t frame_hash(const Frame& f, double& mean_out, double& nonblack_out) {
    uint64_t h = 1469598103934665603ULL;
    double sum = 0;
    size_t n = 0, nb = 0;
    const size_t total = (size_t)f.width * f.height;
    size_t step = std::max<size_t>(1, total / 40000);
    for (size_t i = 0; i < total; i += step) {
        const uint8_t* p = &f.rgba[i * 4];
        uint32_t v = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
        h ^= v;
        h *= 1099511628211ULL;
        double lum = 0.299 * p[0] + 0.587 * p[1] + 0.114 * p[2];
        sum += lum;
        ++n;
        if (lum > 16) ++nb;
    }
    mean_out = n ? sum / n : 0;
    nonblack_out = n ? (double)nb / n : 0;
    return h;
}

}  // namespace

static int run_cli(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr,
                     "usage: harness_krkrplay <game_dir> [--frames=N] [--outdir=DIR] [--name=PFX]\n"
                     "  [--shot=f1,f2,...] [--click=frame:x:y]... [--down=frame:action]... [--up=frame:action]...\n"
                     "  [--auto=frame:duration]... [--key=frame:action:duration]... [--log=FILE] [--no-glyph] [--scale=N]\n");
        return 2;
    }
    std::string dir = argv[1], outdir = "/g/VGEmuTmp/krkrplay", name = "shot", logfile;
    int frames = 600, scale = 1;
    bool verbose = false;
    std::vector<int> shots;
    std::vector<Ev> evs;
    struct AutoEv { int start, dur; };
    std::vector<AutoEv> autos;
    for (int i = 2; i < argc; ++i) {
        std::string a = argv[i];
        if (a.rfind("--frames=", 0) == 0) frames = std::atoi(a.c_str() + 9);
        else if (a.rfind("--outdir=", 0) == 0) outdir = a.substr(9);
        else if (a.rfind("--name=", 0) == 0) name = a.substr(7);
        else if (a.rfind("--log=", 0) == 0) logfile = a.substr(6);
        else if (a.rfind("--scale=", 0) == 0) scale = std::atoi(a.c_str() + 8);
        else if (a == "--no-glyph") {
#ifdef _WIN32
            _putenv("VG_NO_GLYPH=1");
#else
            setenv("VG_NO_GLYPH", "1", 1);
#endif
        } else if (a == "--verbose") verbose = true;
        else if (a.rfind("--shot=", 0) == 0) {
            std::string s = a.substr(7);
            size_t p = 0;
            while (p < s.size()) {
                size_t q = s.find(',', p);
                if (q == std::string::npos) q = s.size();
                if (q > p) shots.push_back(std::atoi(s.substr(p, q - p).c_str()));
                p = q + 1;
            }
        } else if (a.rfind("--click=", 0) == 0) {
            int fr = 0, x = 0, y = 0;
            if (std::sscanf(a.c_str() + 8, "%d:%d:%d", &fr, &x, &y) == 3) evs.push_back({fr, 0, x, y, 0});
        } else if (a.rfind("--down=", 0) == 0) {
            int fr = 0, ac = 0;
            if (std::sscanf(a.c_str() + 7, "%d:%d", &fr, &ac) == 2) evs.push_back({fr, 1, 0, 0, ac});
        } else if (a.rfind("--up=", 0) == 0) {
            int fr = 0, ac = 0;
            if (std::sscanf(a.c_str() + 5, "%d:%d", &fr, &ac) == 2) evs.push_back({fr, 2, 0, 0, ac});
        } else if (a.rfind("--auto=", 0) == 0) {
            int st = 0, du = 0;
            if (std::sscanf(a.c_str() + 7, "%d:%d", &st, &du) == 2) autos.push_back({st, du});
        } else if (a.rfind("--key=", 0) == 0) {
            int fr = 0, ac = 0, du = 0;
            if (std::sscanf(a.c_str() + 6, "%d:%d:%d", &fr, &ac, &du) == 3) {
                evs.push_back({fr, 1, 0, 0, ac});
                evs.push_back({fr + du, 2, 0, 0, ac});
            }
        }
    }
    std::stable_sort(evs.begin(), evs.end(), [](const Ev& a, const Ev& b) { return a.frame < b.frame; });
    std::stable_sort(shots.begin(), shots.end());

    auto engine = EngineRegistry::instance().create("krkr");
    auto* krkr = dynamic_cast<KrkrEngine*>(engine.get());
    if (!krkr) return 1;
    if (std::getenv("VG_NO_GLYPH") == nullptr) krkr->set_glyph_raster(make_krkr_gdi_glyph_raster());
    auto src = make_dir_source(dir);
    std::string err;
    if (!engine->start(src, &err)) {
        std::printf("STARTUP FAIL: %s\n%s", err.c_str(), krkr->log_text().c_str());
        return 1;
    }
    const std::string log_base = krkr->log_text();
    std::printf("STARTUP OK\n%s\n", krkr->status_text().c_str());
    std::fflush(stdout);

    Frame f;
    AudioChunk audio;
    size_t audio_samples = 0, audio_nonzero = 0;
    int audio_peak = 0, audio_rate = 0;
    uint64_t last_hash = 0;
    bool have_hash = false;
    int distinct = 0;
    size_t vi = 0;
    int ran = 0;
    size_t last_log_size = log_base.size();
    bool log_delta_printed = false;
    for (int i = 0; i < frames && !krkr->exited(); ++i) {
        for (; vi < evs.size() && evs[vi].frame == i; ++vi) {
            if (evs[vi].kind == 0) {
                krkr->set_pointer(evs[vi].x, evs[vi].y);
                engine->input(0, true);
                engine->input(0, false);
                std::printf("[ev] f=%d click (%d,%d)\n", i, evs[vi].x, evs[vi].y);
            } else if (evs[vi].kind == 1) {
                engine->input(evs[vi].action, true);
                std::printf("[ev] f=%d down action=%d\n", i, evs[vi].action);
            } else {
                engine->input(evs[vi].action, false);
                std::printf("[ev] f=%d up action=%d\n", i, evs[vi].action);
            }
        }
        for (const auto& a : autos) {
            if (i == a.start) {
                engine->input(8, true);
                std::printf("[ev] f=%d auto on\n", i);
            }
            if (i == a.start + a.dur) {
                engine->input(8, false);
                std::printf("[ev] f=%d auto off\n", i);
            }
        }
        if (!engine->step(f, audio)) {
            std::printf("STEP FAIL: %s\n", engine->last_error().c_str());
            return 1;
        }
        ++ran;
        if (!audio.pcm.empty()) audio_rate = audio.sample_rate;
        audio_samples += audio.pcm.size();
        for (int s : audio.pcm) {
            audio_nonzero += s != 0;
            audio_peak = std::max(audio_peak, std::abs(s));
        }
        double mean = 0, nb = 0;
        uint64_t h = frame_hash(f, mean, nb);
        if (!have_hash || h != last_hash) {
            ++distinct;
            if (verbose) {
                std::printf("[frame] f=%d size=%dx%d mean=%.1f nonblack=%.2f distinct=%d\n", i, f.width, f.height,
                            mean, nb, distinct);
                std::fflush(stdout);
            }
            last_hash = h;
            have_hash = true;
        }
        // 打印新的日志行（每帧增量）
        {
            std::string log = krkr->log_text();
            if (log.size() > last_log_size) {
                std::string delta = log.substr(last_log_size);
                last_log_size = log.size();
                if (!delta.empty()) {
                    std::printf("%s", delta.c_str());
                    std::fflush(stdout);
                }
                log_delta_printed = true;
            } else if (log.size() < last_log_size) {
                // 日志环形截断：重置基线
                last_log_size = log.size();
            }
        }
        while (!shots.empty() && shots.front() < i) shots.erase(shots.begin());
        if (!shots.empty() && shots.front() == i) {
            char fn[1024];
            std::snprintf(fn, sizeof fn, "%s/%s_f%04d.ppm", outdir.c_str(), name.c_str(), i);
            bool ok = write_ppm(fn, f, scale);
            std::printf("[shot] f=%d -> %s %s mean=%.1f nonblack=%.2f\n", i, fn, ok ? "ok" : "FAIL", mean, nb);
            std::fflush(stdout);
            shots.erase(shots.begin());
        }
    }
    (void)log_delta_printed;
    std::printf("RESULT frames=%d size=%dx%d exited=%d distinct=%d audio_samples=%zu audio_nonzero=%zu audio_peak=%d audio_rate=%d\n",
                ran, f.width, f.height, int(krkr->exited()), distinct, audio_samples, audio_nonzero, audio_peak, audio_rate);
    if (!logfile.empty()) {
        std::string log = krkr->log_text();
        FILE* fp = open_file_utf8(logfile, "wb");
        if (fp) {
            std::fwrite(log.data(), 1, log.size(), fp);
            std::fclose(fp);
        }
    }
    return 0;
}

#ifdef _WIN32
int wmain(int argc, wchar_t** wargv) {
    std::vector<std::string> args;
    args.reserve((size_t)argc);
    for (int i = 0; i < argc; ++i) {
        int n = WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, nullptr, 0, nullptr, nullptr);
        std::string s((size_t)(n > 0 ? n - 1 : 0), '\0');
        if (n > 1) WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, s.data(), n, nullptr, nullptr);
        args.push_back(std::move(s));
    }
    std::vector<char*> argv_c;
    for (auto& s : args) argv_c.push_back(s.data());
    return run_cli((int)argv_c.size(), argv_c.data());
}
#else
int main(int argc, char** argv) { return run_cli(argc, argv); }
#endif
