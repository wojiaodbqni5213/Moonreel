// VGEmu core — CMVS 引擎实现（包挂载 + PS2A 脚本 VM + 软件光栅）
#include "vgemu/cmvs_engine.h"
#include "vgemu/png.h"
#include "vgemu/pb2.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <cstdlib>

#include <algorithm>
#include <cctype>

#include "vgemu/cmvs_render.h"
#include "vgemu/fsutil.h"
#include "vgemu/image_filter.h"

namespace vgemu {
void ps2a_dump_ring(FILE* f);

static const char* kPackNames[] = {"balloon", "bg", "chip", "etc", "event", "ps", "script", "se",
                                   "stand",   "up", "update", "video", "voice", "voice2"};
// 查找优先级：update（补丁）优先，其次 script / chip / bg ...
static const char* kSearchOrder[] = {"update", "script", "chip", "bg", "etc", "event", "stand",
                                     "up",     "balloon", "ps", "video", "se",  "voice", "voice2"};

static std::string lower_ascii(const std::string& s) {
    std::string o = s;
    for (auto& c : o) c = (char)std::tolower((unsigned char)c);
    return o;
}

int CmvsEngine::probe(const GameSource& src) const {
    auto has = [&src](const char* rel) {
        uint64_t sz = 0;
        return src.file_size && src.file_size(rel, sz);
    };
    if (!has("data/pack/script.cpz")) return 0;
    int score = 60;
    if (has("data/pack/ps.cpz")) score += 15;
    if (has("data/pack/stand.cpz")) score += 15;
    if (has("data/pack/bg.cpz")) score += 10;
    return score;
}

bool CmvsEngine::start(const GameSource& src, std::string* err) {
    // 停止上一次运行遗留的 BGM 解码线程（它可能正在访问 packs_）
    {
        std::lock_guard<std::mutex> lk(bgm_mu_);
        bgm_quit_ = true;
        bgm_req_pending_ = false;
        bgm_ready_flag_ = false;
    }
    bgm_cv_.notify_all();
    if (bgm_thread_.joinable()) bgm_thread_.join();
    bgm_quit_ = false;
    bgm_ = AudioTrack{};
    packs_.clear();
    cpz7_params_.clear();
    img_cache_.clear();
    img_missing_.clear();
    vm_.reset();
    exited_ = false;
    root_ = src.root;
    patch_stats_ = PatchStats{};
    // R7-09: per-game 外置配置（json > env > auto）。
    if (!load_vgemu_config(src.root, game_cfg_)) { err_ = "vgemu_config: " + game_cfg_.error; if (err) *err = err_; return false; }
    cfg_note_.clear();
    for (const auto& n : game_cfg_.notes) { cfg_note_ += n + "; "; std::fprintf(stderr, "[vgemu_config] %s\n", n.c_str()); }
    if (game_cfg_.text.has_font_file) {
        std::string fp, fe;
        if (game_config_resolve_font(game_cfg_, src.root, fp, &fe)) { cfg_note_ += "font_file=" + fp + "; "; std::fprintf(stderr, "[vgemu_config] font_file=%s (由平台字形光栅/宿主消费)\n", fp.c_str()); }
        else { cfg_note_ += "font ignored: " + fe + "; "; std::fprintf(stderr, "[vgemu_config] font ignored: %s\n", fe.c_str()); }
    }
    // 编码：仅在非汉化借字表模式（原版/外挂编码）下按显式编码选择字码空间；借字表玩法优先，不被外置设置覆盖。
    if (game_cfg_.text.has_encoding && !cn_patch_) {
        vgemu::TextEncoding enc = game_config_preferred_encoding(game_cfg_);
        if (enc == vgemu::TextEncoding::Gbk || enc == vgemu::TextEncoding::Gb18030) { set_glyph_mode(2); cfg_note_ += "encoding=" + game_cfg_.text.encoding_name + "->glyph_mode2; "; std::fprintf(stderr, "[vgemu_config] %s\n", cfg_note_.c_str()); }
        else if (enc == vgemu::TextEncoding::Cp932) { set_glyph_mode(0); cfg_note_ += "encoding=CP932->glyph_mode0; "; std::fprintf(stderr, "[vgemu_config] %s\n", cfg_note_.c_str()); }
        else { cfg_note_ += "encoding=" + game_cfg_.text.encoding_name + " unsupported by CMVS code space (kept default); "; std::fprintf(stderr, "[vgemu_config] %s\n", cfg_note_.c_str()); }
    }
    // 汉化补丁借字映射表（cn_sjis_map）：默认用 kCnSjisMap（ハピメア）；不同补丁的借字码位分配不同，
    // 可由游戏目录内 mai/cn_sjis_map.bin（65536×uint16 LE）或环境变量 VG_CN_MAP_FILE 覆盖。
    ps2a_reset_cn_map();
    cn_map_note_.clear();
    if (cn_patch_) {
        std::string map_path;
        const char* env_map = std::getenv("VG_CN_MAP_FILE");
        if (env_map && *env_map) map_path = env_map;
        else if (path_exists_utf8(root_ + "/mai/cn_sjis_map.bin")) map_path = root_ + "/mai/cn_sjis_map.bin";
        if (!map_path.empty()) {
            std::string me;
            if (ps2a_load_cn_map_file(map_path, &me)) {
                cn_map_note_ = "cn map override: " + map_path;
                std::fprintf(stderr, "[cmvs] %s\n", cn_map_note_.c_str());
            } else {
                cn_map_note_ = "cn map override FAILED (" + me + "): " + map_path;
                std::fprintf(stderr, "[cmvs] %s\n", cn_map_note_.c_str());
            }
        }
    }
    int opened = 0;
    for (const char* name : kPackNames) {
        std::string path = root_ + "/data/pack/" + name + ".cpz";
        auto arc = std::make_unique<CpzArchive>();
        std::string e;
        if (arc->open(path, &e)) {
            packs_[name] = std::move(arc);
            ++opened;
        }
    }
    // 注意：CPZ7 带非 0 参数的包（REALIVE/SEISHUNF/KUNADO 等）此时还打不开——
    // 参数由 start.ps3 的归档注册命令 0x2268..0x226e 提供，VM 执行到那里时再重开（见 archive_register_cb）
    // 汉化补丁（天津罪 Pk/*.pk = PKP 容器）：Scripts.pk 汉化脚本(GBK)、Graphic.pk 汉化 UI 图(PNG)、Mosic.pk CG(PB3B)
    pkp_scripts_.close();
    pkp_graphic_.close();
    pkp_mosic_.close();
    longinus_.close();
    if (cn_patch_) {
        std::string pe;
        pkp_scripts_.open(root_ + "/Pk/Scripts.pk", &pe);
        pkp_graphic_.open(root_ + "/Pk/Graphic.pk", &pe);
        pkp_mosic_.open(root_ + "/Pk/Mosic.pk", &pe);
        longinus_.open(root_ + "/Longinus.dat", &pe);
    }
    // 读取启动脚本：CMVS 使用 start.ps3/PS2A，早期 CVNS 使用 start.pss/PSS0。
    // 汉化补丁中的入口仍优先；否则先查松散文件，再回退到 CPZ 包内的同名脚本。
    std::vector<uint8_t> raw;
    uint8_t start_mode = 0;
    std::string startup_name;
    bool have_start = false;
    if (cn_patch_ && pkp_scripts_.is_open()) {
        const PkpEntry* pe = pkp_scripts_.find("start.ps3");
        if (pe && pkp_scripts_.extract(*pe, raw)) { have_start = true; startup_name = "start.ps3"; start_mode = 2; }
    }
    if (!have_start && cn_patch_ && longinus_.is_open() && longinus_.find("start.ps3")) {
        if (longinus_.extract("start.ps3", raw)) { have_start = true; startup_name = "start.ps3"; start_mode = 2; }
    }
    if (!have_start) {
        for (const char* candidate : {"start.ps3", "start.pss"}) {
            std::vector<uint8_t> loose;
            if (!read_file_utf8(root_ + "/data/pack/" + candidate, loose) || loose.size() < 0x30) continue;
            bool is_ps2a = memcmp(loose.data(), "PS2A", 4) == 0;
            bool is_pss0 = memcmp(loose.data(), "PSS0", 4) == 0;
            if (!is_ps2a && !is_pss0) continue;
            if (is_ps2a) unpack_ps2a_script(loose);
            else unpack_pss0_script(loose);
            raw.swap(loose);
            have_start = true;
            startup_name = candidate;
            break;
        }
    }
    if (!have_start) {
        for (const char* candidate : {"start.ps3", "start.pss"}) {
            if (read_entry(candidate, raw)) {
                have_start = true;
                startup_name = candidate;
                break;
            }
        }
    }
    if (!have_start) {
        err_ = opened == 0 ? ("no cpz pack found under " + root_ + "/data/pack") : "startup script start.ps3/start.pss not found in packs";
        if (err) *err = err_;
        return false;
    }
    auto sc = std::make_shared<Ps2aScript>();
    std::string e;
    if (!sc->parse(raw.data(), raw.size(), &e)) {
        err_ = startup_name + " parse: " + e;
        if (err) *err = err_;
        return false;
    }
    vm_ = std::make_unique<Ps2aVm>(sc);
    vm_->load_text_mode = start_mode;
    vm_->save_dir = root_ + "/save";
    vm_->image_fetch_cb = [this](const std::string& n) { return fetch_image(n); };
    vm_->movie_load_cb = [this](const std::string& n, std::vector<uint8_t>& out) {
        if (read_entry(n, out)) return true;
        return read_file_utf8(root_ + "/data/video/" + n, out);
    };
    vm_->frame_capture_cb = [this](std::vector<uint8_t>& rgba, int& w, int& h) {
        // 按需渲染当前帧（仅存档缩略图时调用，避免每帧复制整帧）
        Frame f;
        render_vm_frame(*vm_, 1280, 720, f, [this](const std::string& n) { return fetch_image(n); }, glyph_);
        rgba = std::move(f.rgba);
        w = f.width;
        h = f.height;
        return w > 0 && h > 0;
    };
    // 语音是否正在播放（自动送り 0x2e6 语音同步用；当前引擎只有一条语音轨，通道 0..3 共用）
    vm_->voice_playing_cb = [this](int ch) {
        (void)ch;
        return voice_.active && !voice_.pcm.pcm.empty() && voice_.pos < voice_.pcm.frames();
    };
    vm_->load_script_cb = [this](const std::string& name, std::vector<uint8_t>& out) {
        if (cn_patch_) {
            // 汉化补丁（青鸟/アオイトリ，Longinus hook）：Longinus.dat 内的替换脚本（PS2A，文本 GBK → 模式 2）
            if (longinus_.is_open() && longinus_.find(name)) {
                if (longinus_.extract(name, out)) {
                    vm_->load_text_mode = 2;
                    ++patch_stats_.script_longinus;
                    return true;
                }
            }
            // 汉化补丁（ハピメア）：优先加载 mai/sc/<name>（松散 PS2A 脚本，文本按汉化映射表解码 → 模式 1）
            std::string cn_path = root_ + "/mai/sc/" + name;
            if (path_exists_utf8(cn_path) && read_file_utf8(cn_path, out)) {
                vm_->load_text_mode = 1;
                ++patch_stats_.script_mai;
                return true;
            }
            // 汉化补丁（天津罪）：Pk/Scripts.pk（PKP，GBK 文本 → 模式 2）
            if (pkp_scripts_.is_open()) {
                const PkpEntry* pe = pkp_scripts_.find(name);
                if (pe && pkp_scripts_.extract(*pe, out)) {
                    vm_->load_text_mode = 2;
                    ++patch_stats_.script_pkp;
                    return true;
                }
            }
        }
        vm_->load_text_mode = 0;
        ++patch_stats_.script_base;
        bool okd = read_entry(name, out);
        const char* dd = std::getenv("VG_DUMP_SCRIPT");
        if (okd && dd) {
            // 调试：把实际加载到的脚本原始字节落到临时目录（VG_DUMP_SCRIPT=dir），便于离线分析
            std::string path = std::string(dd) + "/" + name;
            for (auto& c : path) if (c == '/' || c == '\\') c = '_';
            if (FILE* fp = std::fopen(path.c_str(), "wb")) { std::fwrite(out.data(), 1, out.size(), fp); std::fclose(fp); }
        }
        return okd;
    };
    vm_->script_redirect_cb = [this](const std::string& name) {
        if (!story_override_.empty()) {
            std::string low = lower_ascii(name);
            if (low == "main.ps3") return story_override_;
        }
        return name;
    };
    vm_->archive_register_cb = [this](uint16_t cmd, int slot, const std::string& path, const uint32_t p[4]) {
        (void)cmd;
        (void)slot;
        // 从注册路径取包名：basename 去 .cpz 小写（如 "data/pack/chip.cpz" → "chip"）
        std::string base = path;
        size_t sl = base.find_last_of("/\\");
        if (sl != std::string::npos) base = base.substr(sl + 1);
        std::string low = lower_ascii(base);
        if (low.size() > 4 && low.compare(low.size() - 4, 4, ".cpz") == 0) low.resize(low.size() - 4);
        if (low.empty()) return;
        reopen_pack_with_params(low, Cpz7Params{p[0], p[1], p[2], p[3]});
    };
    vm_->image_exists_cb = [this](const std::string& name) { return image_exists(name); };
    vm_->image_meta_cb = [this](const std::string& name, int& w, int& h, bool& alpha) {
        const Image* im = fetch_image(name);
        if (!im) return false;
        w = im->width;
        h = im->height;
        alpha = im->has_alpha;
        return true;
    };
    err_.clear();
    return true;
}

static std::string base_name_lower(const std::string& s) {
    size_t p = s.find_last_of("/\\");
    return lower_ascii(p == std::string::npos ? s : s.substr(p + 1));
}

bool CmvsEngine::find_entry(const std::string& name, std::string* pack_out, const CpzEntry** entry_out,
                            const std::string& only_pack) const {
    std::string low = lower_ascii(name);
    std::string base_low = base_name_lower(name);
    auto scan_pack = [&](const char* pn) -> bool {
        auto it = packs_.find(pn);
        if (it == packs_.end()) return false;
        const CpzArchive* arc = it->second.get();
        for (const auto& dir : arc->dirs()) {
            for (const auto& f : dir.files) {
                if (f.name == name || lower_ascii(f.name) == low ||
                    (!base_low.empty() && base_name_lower(f.name) == base_low)) {
                    if (pack_out) *pack_out = pn;
                    if (entry_out) *entry_out = &f;
                    return true;
                }
            }
        }
        return false;
    };
    for (const char* pn : kSearchOrder) {
        if (!only_pack.empty() && only_pack != pn) continue;
        if (scan_pack(pn)) return true;
    }
    if (only_pack.empty()) {
        // 额外包（非标准包名，经 CPZ7 注册命令动态加入）
        for (const auto& kv : packs_) {
            bool known = false;
            for (const char* pn : kSearchOrder)
                if (kv.first == pn) { known = true; break; }
            if (!known && scan_pack(kv.first.c_str())) return true;
        }
    }
    return false;
}

void CmvsEngine::reopen_pack_with_params(const std::string& name, const Cpz7Params& p7) {
    auto it = cpz7_params_.find(name);
    if (it != cpz7_params_.end() && it->second == p7 && packs_.count(name)) return;
    if (p7 == Cpz7Params() && packs_.count(name)) {
        cpz7_params_[name] = p7;
        return;
    }
    cpz7_params_[name] = p7;
    std::string path = root_ + "/data/pack/" + name + ".cpz";
    auto arc = std::make_unique<CpzArchive>();
    std::string e;
    if (arc->open(path, &e, p7)) {
        packs_[name] = std::move(arc);
        img_cache_.clear();
        img_missing_.clear();
    }
}

bool CmvsEngine::read_entry(const std::string& name, std::vector<uint8_t>& out,
                            const std::string& only_pack) const {
    std::string pn;
    const CpzEntry* e = nullptr;
    if (!find_entry(name, &pn, &e, only_pack)) return false;
    auto it = packs_.find(pn);
    if (it == packs_.end()) return false;
    return it->second->extract(*e, out);
}

bool CmvsEngine::image_exists(const std::string& name) {
    if (img_cache_.count(name)) return true;
    if (img_missing_.count(name)) return false;
    // 汉化补丁：mai/pic/<name>.mai（PNG）替换图优先
    if (cn_patch_ && path_exists_utf8(root_ + "/mai/pic/" + name + ".mai")) return true;
    if (cn_patch_) {
        if (pkp_graphic_.is_open() && pkp_graphic_.find(name)) return true;
        if (pkp_graphic_.is_open() && name.size() > 4 && name.compare(name.size() - 4, 4, ".pb3") == 0 &&
            pkp_graphic_.find(name.substr(0, name.size() - 4) + ".png"))
            return true;
        if (pkp_mosic_.is_open() && pkp_mosic_.find(name)) return true;
    }
    std::string pn;
    const CpzEntry* e = nullptr;
    return find_entry(name, &pn, &e);
}

const Image* CmvsEngine::fetch_image(const std::string& name) {
    static const bool trace_img = std::getenv("VG_TRACE_IMG") != nullptr;
    auto it = img_cache_.find(name);
    if (it != img_cache_.end()) return it->second.get();
    if (trace_img) std::fprintf(stderr, "[img] fetch '%s'\n", name.c_str());
    if (img_missing_.count(name)) return nullptr;
    // 图像滤镜键（0x3b）：name\x1f<mode>:<color>:<extra>，解码底图后过滤并缓存结果
    {
        std::string base;
        uint32_t fm = 0, fc = 0, fe = 0;
        if (decode_filtered_image_key(name, base, fm, fc, fe)) {
            const Image* bi = fetch_image(base);
            if (!bi || bi->width <= 0 || bi->height <= 0) {
                img_missing_[name] = true;
                return nullptr;
            }
            auto img = std::make_unique<Image>(*bi);
            if (!apply_image_filter(*img, fm, fc, fe)) {
                img_missing_[name] = true;
                return nullptr;
            }
            const Image* p = img.get();
            img_cache_[name] = std::move(img);
            return p;
        }
    }
    // 汉化补丁：mai/pic/<name>.mai（PNG）替换图优先
    if (cn_patch_) {
        std::string pic = root_ + "/mai/pic/" + name + ".mai";
        std::vector<uint8_t> raw;
        if (path_exists_utf8(pic) && read_file_utf8(pic, raw) && !raw.empty()) {
            auto img = std::make_unique<Image>();
            std::string perr;
            if (png_decode(raw.data(), raw.size(), *img, &perr)) {
                const Image* p = img.get();
                img_cache_[name] = std::move(img);
                ++patch_stats_.img_mai;
                return p;
            }
        }
    }
    // 汉化补丁（天津罪）：Pk/Graphic.pk（.png，脚本里写 xxx.pb3 时按基名找 xxx.png）与 Pk/Mosic.pk（PB3B CG）优先
    if (cn_patch_ && (pkp_graphic_.is_open() || pkp_mosic_.is_open())) {
        PkpArchive* src = nullptr;
        const PkpEntry* pe = nullptr;
        if (pkp_graphic_.is_open()) {
            pe = pkp_graphic_.find(name);
            if (!pe && name.size() > 4 && name.compare(name.size() - 4, 4, ".pb3") == 0) {
                std::string alt = name.substr(0, name.size() - 4) + ".png";
                pe = pkp_graphic_.find(alt);
            }
            if (pe) src = &pkp_graphic_;
        }
        if (!pe && pkp_mosic_.is_open()) {
            pe = pkp_mosic_.find(name);
            if (pe) src = &pkp_mosic_;
        }
        if (pe && src) {
            std::vector<uint8_t> praw;
            if (src->extract(*pe, praw, true)) {
                auto img = std::make_unique<Image>();
                std::string perr;
                bool ok = false;
                if (praw.size() > 8 && praw[0] == 0x89 && praw[1] == 'P' && praw[2] == 'N' && praw[3] == 'G') {
                    ok = png_decode(praw.data(), praw.size(), *img, &perr);
                } else if (praw.size() > 4 && memcmp(praw.data(), "PB3", 3) == 0) {
                    Pb3BaseLoader ploader = [this, src](const std::string& bname, std::vector<uint8_t>& bout) -> bool {
                        const PkpEntry* be = src->find(bname);
                        if (!be) return false;
                        return src->extract(*be, bout, true);
                    };
                    ok = pb3_decode(praw.data(), praw.size(), *img, ploader, &perr);
                }
                if (ok) {
                    if (trace_img) std::fprintf(stderr, "[img] ok '%s' %dx%d (pkp)\n", name.c_str(), img->width, img->height);
                    const Image* p = img.get();
                    img_cache_[name] = std::move(img);
                    ++patch_stats_.img_pkp;
                    return p;
                }
            }
        }
    }
    std::string pn;
    const CpzEntry* e = nullptr;
    if (!find_entry(name, &pn, &e)) {
        img_missing_[name] = true;
        return nullptr;
    }
    CpzArchive* arc = pack(pn);
    std::vector<uint8_t> raw;
    if (!arc || !arc->extract(*e, raw)) {
        img_missing_[name] = true;
        return nullptr;
    }
    auto img = std::make_unique<Image>();
    std::string dir = e->dir;
    Pb3BaseLoader loader = [arc, dir](const std::string& bname, std::vector<uint8_t>& bout) -> bool {
        const CpzEntry* be = arc->find(bname, dir);
        if (!be) be = arc->find(bname);
        if (!be) return false;
        return arc->extract(*be, bout);
    };
    std::string err;
    bool decoded = false;
    if (raw.size() >= 4 && std::memcmp(raw.data(), "PB2A", 4) == 0) {
        decoded = pb2_decode(raw.data(), raw.size(), *img, &err);  // CVNS 时代 PB2 图像
    } else {
        decoded = pb3_decode(raw.data(), raw.size(), *img, loader, &err);
    }
    if (!decoded) {
        if (trace_img) std::fprintf(stderr, "[img] FAIL '%s' %s\n", name.c_str(), err.c_str());
        img_missing_[name] = true;
        return nullptr;
    }
    if (trace_img) std::fprintf(stderr, "[img] ok '%s' %dx%d\n", name.c_str(), img->width, img->height);
    if (apply_longinus_image(name, *img)) ++patch_stats_.img_longinus;
    else ++patch_stats_.img_base;
    const Image* p = img.get();
    img_cache_[name] = std::move(img);
    return p;
}

// 青鸟汉化：Longinus.dat 里的图片条目是原尺寸 w*h*4 的原始像素缓冲（替换解码结果，支持非差分图）
bool CmvsEngine::apply_longinus_image(const std::string& name, Image& img) {
    if (!cn_patch_ || !longinus_.is_open()) return false;
    std::vector<uint8_t> raw;
    if (!longinus_.extract(name, raw)) return false;
    size_t need = (size_t)img.width * (size_t)img.height * 4;
    if (raw.size() != need) return false;
    img.bgra = std::move(raw);
    return true;
}

void CmvsEngine::input(int key, bool down) {
    if (!vm_) return;
    // 键值先按 action 编号直传（0 = 确认/点击，20 = 取消/返回）
    vm_->press(key, down);
}

void CmvsEngine::set_pointer(int x, int y) {
    if (!vm_) return;
    if (vm_->cvns.used) {
        // CVNS（PSS0）场景/消息框命中测试以 800x600 原生逻辑坐标比较；输出帧固定 1280x720
        int lx = (int)((int64_t)x * 800 / 1280);
        int ly = (int)((int64_t)y * 600 / 720);
        vm_->set_pointer(lx, ly);
    } else {
        vm_->set_pointer(x, y);
    }
}

bool CmvsEngine::load_audio(const std::string& name, OggPcm& out) {
    out = OggPcm{};
    if (name.empty()) return false;
    std::vector<uint8_t> bytes;
    if (read_entry(name, bytes) && !bytes.empty()) {
        if (decode_ogg(bytes.data(), bytes.size(), out)) return true;
    }
    // 音乐文件在 data/music 目录
    static const char* kDirs[] = {"/data/music/", "/data/pack/", "/data/", "/"};
    for (const char* d : kDirs) {
        if (decode_ogg_file(root_ + d + name, out)) return true;
    }
    return false;
}

CmvsEngine::~CmvsEngine() {
    {
        std::lock_guard<std::mutex> lk(bgm_mu_);
        bgm_quit_ = true;
        bgm_req_pending_ = false;
    }
    bgm_cv_.notify_all();
    if (bgm_thread_.joinable()) bgm_thread_.join();
    {
        std::lock_guard<std::mutex> lk(movie_mu_);
        movie_quit_ = true;
    }
    movie_cv_.notify_all();
    if (movie_thread_.joinable()) movie_thread_.join();
}

void CmvsEngine::movie_worker() {
    for (;;) {
        std::string name;
        std::vector<uint8_t> bytes;
        {
            std::unique_lock<std::mutex> lk(movie_mu_);
            movie_cv_.wait(lk, [this] { return movie_quit_ || movie_job_pending_; });
            if (movie_quit_) return;
            name = std::move(movie_job_name_);
            bytes = std::move(movie_job_bytes_);
            movie_job_pending_ = false;
        }
        OggPcm pcm;
        bool ok = decode_ogg(bytes.data(), bytes.size(), pcm);
        {
            std::lock_guard<std::mutex> lk(movie_mu_);
            if (ok) {
                movie_ready_pcm_ = std::move(pcm);
                movie_ready_name_ = std::move(name);
                movie_ready_ = true;
            }
        }
    }
}

void CmvsEngine::bgm_worker() {
    for (;;) {
        BgmRequest req;
        {
            std::unique_lock<std::mutex> lk(bgm_mu_);
            bgm_cv_.wait(lk, [this] { return bgm_quit_ || bgm_req_pending_; });
            if (bgm_quit_) return;
            req = bgm_req_;
            bgm_req_pending_ = false;
        }
        AudioTrack track;
        OggPcm first;
        auto w0 = std::chrono::steady_clock::now();
        bool ok = load_audio(req.primary, first);
        double wms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - w0).count();
        if (std::getenv("VG_TRACE_AUDIO"))
            std::fprintf(stderr, "[bgm_worker] primary='%s' ok=%d frames=%zu decode=%.0fms\n", req.primary.c_str(),
                         (int)ok, first.frames(), wms);
        if (ok) {
            OggPcm second;
            bool paired = !req.secondary.empty() && load_audio(req.secondary, second) &&
                          second.channels == first.channels && second.sample_rate == first.sample_rate;
            if (paired) {
                track.loop_from = first.frames();
                track.pcm = std::move(first);
                track.pcm.pcm.insert(track.pcm.pcm.end(), second.pcm.begin(), second.pcm.end());
            } else {
                track.loop_from = 0;
                track.pcm = std::move(first);
            }
            track.loop = req.loop;
            track.active = true;
        }
        {
            std::lock_guard<std::mutex> lk(bgm_mu_);
            if (bgm_quit_) return;
            if (std::getenv("VG_TRACE_AUDIO"))
                std::fprintf(stderr, "[bgm_worker] done gen=%llu cur=%llu active=%d\n", (unsigned long long)req.gen,
                             (unsigned long long)bgm_gen_, (int)track.active);
            if (req.gen == bgm_gen_) {
                bgm_ready_ = std::move(track);
                bgm_ready_flag_ = true;
            }
        }
    }
}

void CmvsEngine::request_bgm(const std::string& primary, const std::string& secondary, bool loop) {
    {
        std::lock_guard<std::mutex> lk(bgm_mu_);
        if (!bgm_thread_.joinable()) {
            bgm_quit_ = false;
            bgm_thread_ = std::thread(&CmvsEngine::bgm_worker, this);
        }
        if (std::getenv("VG_TRACE_AUDIO"))
            std::fprintf(stderr, "[request_bgm] primary='%s' sec='%s' loop=%d gen=%llu\n", primary.c_str(),
                         secondary.c_str(), (int)loop, (unsigned long long)(bgm_gen_ + 1));
        bgm_req_ = BgmRequest{++bgm_gen_, primary, secondary, loop};
        bgm_req_pending_ = true;
        bgm_ready_flag_ = false;
        bgm_ready_ = AudioTrack{};
    }
    bgm_cv_.notify_one();
    bgm_ = AudioTrack{};
}

void CmvsEngine::cancel_bgm() {
    std::lock_guard<std::mutex> lk(bgm_mu_);
    ++bgm_gen_;
    bgm_req_pending_ = false;
    bgm_ready_flag_ = false;
    bgm_ready_ = AudioTrack{};
    bgm_ = AudioTrack{};
}

void CmvsEngine::process_audio_events() {
    if (!vm_) return;
    for (const AudioEvent& e : vm_->audio_events) {
        if (std::getenv("VG_TRACE_AUDIO")) {
            std::fprintf(stderr, "[audio] cmd=%#x ch=%d name='%s' sec='%s' vol=%d loop=%d fade=%d\n", e.cmd,
                         e.channel, e.name.c_str(), e.secondary.c_str(), e.volume, (int)e.loop, e.fade_ms);
        }
        switch (e.cmd) {
            case 0xa0: case 0xa4: {
                request_bgm(e.name, e.cmd == 0xa4 ? e.secondary : std::string(), e.loop);
                break;
            }
            case 0xa1: case 0xa2:
                cancel_bgm();
                break;
            case 0xb0: case 0xba: {
                int ch = e.channel;
                if (ch < 0 || ch >= 6) break;
                se_[ch] = AudioTrack{};
                if (load_audio(e.name, se_[ch].pcm)) {
                    se_[ch].loop = e.loop;
                    se_[ch].active = true;
                }
                break;
            }
            case 0xb1: case 0xb4: {
                int ch = e.channel;
                if (ch >= 0 && ch < 6 && !se_[ch].pcm.pcm.empty()) se_[ch].active = true;
                break;
            }
            case 0xb3: case 0xb6: {
                int ch = e.channel;
                if (ch >= 0 && ch < 6) se_[ch].active = false;
                break;
            }
            case 0xb5:
                for (auto& t : se_) t.active = false;
                break;
            case 0xa6: case 0xaf: {
                voice_ = AudioTrack{};
                if (load_audio(e.name, voice_.pcm)) voice_.active = true;
                break;
            }
            case 0xa8: case 0xa9:
                voice_.active = false;
                break;
            default:
                break;
        }
    }
    vm_->audio_events.clear();
}

void CmvsEngine::mix_audio(AudioChunk& audio, int frames) {
    {
        std::lock_guard<std::mutex> lk(bgm_mu_);
        if (bgm_ready_flag_) {
            bgm_ = std::move(bgm_ready_);
            bgm_ready_ = AudioTrack{};
            bgm_ready_flag_ = false;
        }
    }
    {
        std::lock_guard<std::mutex> lk(movie_mu_);
        if (movie_ready_ && movie_ready_name_ == movie_audio_name_) {
            movie_audio_ = AudioTrack{};
            movie_audio_.pcm = std::move(movie_ready_pcm_);
            movie_audio_.pos = 0;
            movie_audio_.loop = false;
            movie_audio_.active = true;
            movie_audio_.gain = 1.0f;
            movie_ready_ = false;
        }
    }
    audio.sample_rate = 44100;
    audio.channels = 2;
    audio.pcm.assign((size_t)frames * 2, 0);
    std::vector<int32_t> acc((size_t)frames * 2, 0);
    auto add = [&](AudioTrack& t) {
        if (!t.active || t.pcm.pcm.empty() || t.pcm.sample_rate <= 0) return;
        const int ch = t.pcm.channels;
        const size_t total = t.pcm.frames();
        if (total == 0) { t.active = false; return; }
        for (int i = 0; i < frames; ++i) {
            if (t.pos >= total) {
                if (t.loop && t.loop_from < total) {
                    t.pos = t.loop_from;
                } else {
                    t.active = false;
                    break;
                }
            }
            const int16_t* s = &t.pcm.pcm[t.pos * (size_t)ch];
            for (int c = 0; c < 2; ++c) {
                int v = ch == 1 ? s[0] : s[c < ch ? c : 0];
                acc[(size_t)i * 2 + c] += (int32_t)(v * t.gain);
            }
            ++t.pos;
        }
    };
    // 设置项接入混音：相对 cmvs.cfg 默认值(32/160/192/224/224, duck 20%)做比例缩放，默认增益 1.0
    if (vm_) {
        auto clampf = [](float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); };
        float master = clampf((float)vm_->audio_master / 32.0f, 0.0f, 4.0f);
        bgm_.gain = master * (vm_->audio_bgm_enabled ? (float)vm_->audio_bgm / 160.0f : 0.0f);
        if (vm_->duck_include_fading && voice_.active && !voice_.pcm.pcm.empty() &&
            voice_.pos < voice_.pcm.frames()) {
            bgm_.gain *= clampf((float)vm_->duck_percent / 100.0f, 0.0f, 1.0f);
        }
        movie_audio_.gain = master * (float)vm_->audio_movie / 224.0f;
        voice_.gain = master * (vm_->audio_voice_enabled ? (float)vm_->audio_voice / 224.0f : 0.0f);
        float seGain = master * (vm_->audio_se_enabled ? (float)vm_->audio_se / 192.0f : 0.0f);
        for (auto& t : se_) t.gain = seGain;
    }
    add(bgm_);
    add(movie_audio_);
    add(voice_);
    for (auto& t : se_) add(t);
    for (size_t i = 0; i < acc.size(); ++i) {
        int32_t v = acc[i];
        if (v > 32767) v = 32767;
        if (v < -32768) v = -32768;
        audio.pcm[i] = (int16_t)v;
    }
}

bool CmvsEngine::step(Frame& frame, AudioChunk& audio) {
    audio = AudioChunk{};
    if (!vm_) {
        err_ = "CMVS VM not started";
        return false;
    }
    std::string err;
    using clk = std::chrono::steady_clock;
    auto t0 = clk::now();
    // R12-17 诊断：VG_CMVS_PROBE=1 每帧打印 CVNS 渐变等待状态（色恋華 停 logo.pss 根因定位用；默认零开销）
    if (std::getenv("VG_CMVS_PROBE"))
        std::fprintf(stderr, "[probe] pc=%#x img=%s fade_exists=%d to_normal=%d dur=%u el=%u dlg=%d\n", vm_->pc,
                     vm_->img() ? vm_->img()->name.c_str() : "-", (int)vm_->cvns.fade_exists, (int)vm_->cvns.fade_to_normal,
                     vm_->cvns.fade_duration, vm_->cvns.fade_elapsed, (int)vm_->cvns.used);
    // 推进 VM 直到一次 yield（SYSTEM 0000，脚本帧边界）
    uint64_t guard = 0;
    bool yielded = false;
    while (guard++ < 5000000ULL) {
        int r = vm_->step();
        if (r < 0) {
            err_ = "VM error: " + vm_->error;
            return false;
        }
        if (r == 1) {
            yielded = true;
            break;
        }
        if (r == 2) {
            uint16_t cmd = vm_->pending_cmd;
            try {
                vm_->run_system(vm_->pending_pc, cmd, vm_->pending_end, vm_->pending_nargs);
            } catch (const std::exception& ex) {
                err_ = std::string("VM sys error: ") + ex.what();
                return false;
            }
            if (seed_slots_ && !seeded_ && vm_->img() && vm_->img()->name == story_override_) {
                for (int i = 0; i < 8; ++i) vm_->set_int((uint32_t)(0xc8 + i * 0xa), -1);
                seeded_ = true;
            }
            if (vm_->quit_requested) { exited_ = true; break; }
        }
        if (exited_) break;
    }
    if (guard >= 5000000ULL) {
        std::fprintf(stderr, "[step] VM guard exceeded pc=%#x slot=%d img=%s; last sys calls://n", vm_->pc, vm_->slot,
                     vm_->img() ? vm_->img()->name.c_str() : "-");
        ps2a_dump_ring(stderr);
    } else if (std::getenv("VG_TRACE_FRAME")) {
        std::fprintf(stderr, "[step] vm loop done guard=%llu yielded=%d pc=%#x slot=%d waiting=%d img=%s\n", (unsigned long long)guard, (int)yielded, vm_->pc, vm_->slot, (int)vm_->waiting, vm_->img() ? vm_->img()->name.c_str() : "-");
    }
    (void)yielded;
    // 全屏视频音轨：0xc0 打开时从 CMV 内嵌 Ogg 解码（同步一次），0xc1/播完即停
    if (vm_->full_movie.active) {
        if (movie_audio_name_ != vm_->full_movie.name) {
            movie_audio_ = AudioTrack{};
            movie_audio_name_ = vm_->full_movie.name;
            uint32_t aoff = 0, alen = 0;
            const auto& fm = vm_->full_movie;
            if (fm.index.audio_entry(fm.data.data(), fm.data.size(), aoff, alen) &&
                (size_t)aoff + alen <= fm.data.size() && alen > 0) {
                if (!movie_thread_.joinable()) movie_thread_ = std::thread(&CmvsEngine::movie_worker, this);
                std::lock_guard<std::mutex> lk(movie_mu_);
                movie_ready_ = false;
                movie_job_name_ = movie_audio_name_;
                movie_job_bytes_.assign(fm.data.begin() + aoff, fm.data.begin() + aoff + alen);
                movie_job_pending_ = true;
                movie_cv_.notify_one();
            }
        }
    } else if (!movie_audio_name_.empty()) {
        movie_audio_ = AudioTrack{};
        movie_audio_name_.clear();
    }
    auto t1 = clk::now();
    if (std::getenv("VG_TRACE_FRAME")) std::fprintf(stderr, "[step] audio events begin\n");
    process_audio_events();
    auto t2 = clk::now();
    if (std::getenv("VG_TRACE_FRAME")) std::fprintf(stderr, "[step] render begin\n");
    render_vm_frame(*vm_, 1280, 720, frame, [this](const std::string& n) { return fetch_image(n); }, glyph_);
    if (std::getenv("VG_TRACE_FRAME")) std::fprintf(stderr, "[step] render end\n");
    if (vm_) vm_->offer_frame_for_capture(frame.rgba.data(), frame.width, frame.height);
    auto t3 = clk::now();
    mix_audio(audio, 706);  // 16ms @ 44100Hz
    auto t4 = clk::now();
    auto ms = [](auto a, auto b) { return std::chrono::duration<double>(b - a).count(); };
    prof_vm += ms(t0, t1);
    prof_events += ms(t1, t2);
    prof_render += ms(t2, t3);
    prof_mix += ms(t3, t4);
    vm_->clear_input_edges();  // 一帧结束清 pressed/released 边沿，避免残留触发
    return true;
}

CpzArchive* CmvsEngine::pack(const std::string& name) {
    auto it = packs_.find(name);
    return it == packs_.end() ? nullptr : it->second.get();
}

bool CmvsEngine::load_image(const std::string& pack_name, const std::string& entry_name, Image& out,
                            std::string* err) {
    CpzArchive* arc = pack(pack_name);
    if (!arc) {
        if (err) *err = "pack not mounted: " + pack_name;
        return false;
    }
    const CpzEntry* e = arc->find(entry_name);
    if (!e) {
        if (err) *err = "entry not found: " + entry_name;
        return false;
    }
    std::vector<uint8_t> raw;
    if (!arc->extract(*e, raw)) {
        if (err) *err = "extract failed: " + entry_name;
        return false;
    }
    std::string dir = e->dir;
    Pb3BaseLoader loader = [arc, dir](const std::string& bname, std::vector<uint8_t>& bout) -> bool {
        const CpzEntry* be = arc->find(bname, dir);
        if (!be) be = arc->find(bname);
        if (!be) return false;
        return arc->extract(*be, bout);
    };
    return pb3_decode(raw.data(), raw.size(), out, loader, err);
}

REGISTER_ENGINE(CmvsEngine, "cmvs", "CMVS (Purple Software)")

}  // namespace vgemu
