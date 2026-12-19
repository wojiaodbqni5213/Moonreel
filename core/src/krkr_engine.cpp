// VGEmu core — KiriKiri (krkr / XP3) 引擎实现
#include "vgemu/krkr_engine.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <tuple>

#include <exception>
#include <unordered_set>

#include "vgemu/fsutil.h"
#include "vgemu/krkr_host.h"

namespace vgemu {

namespace {

// 按优先级从低到高挂载：data → 附加包 → patch（后挂载的覆盖先挂载的）
const char* kXp3Candidates[] = {
    "data.xp3",     "data2.xp3",  "data3.xp3",   "bgimage.xp3", "fgimage.xp3", "image.xp3",  "scn.xp3",
    "voice.xp3",    "sound.xp3",  "audio.xp3",   "video.xp3",   "movie.xp3",   "rule.xp3",   "extra.xp3",
    "steam.xp3",    "vol1.xp3",   "vol2.xp3",    "patch.xp3",   "patch2.xp3",  "patch3.xp3", "patch4.xp3",
    "patch5.xp3",   "patch6.xp3", "patch7.xp3",  "patch8.xp3",  "patch9.xp3",  "patch10.xp3",
};

std::string lower_copy(const std::string& s) {
    std::string o = s;
    for (auto& c : o) c = (char)std::tolower((unsigned char)c);
    return o;
}

std::string ext_of(const std::string& name) {
    size_t dot = name.find_last_of('.');
    if (dot == std::string::npos) return "";
    return lower_copy(name.substr(dot + 1));
}

// 明文/解密后文本粗检：UTF-16 BOM 直接视为文本；否则不得含控制字符（保留 \t\r\n）。
bool krkr_looks_text(const std::vector<uint8_t>& raw) {
    if (raw.empty()) return false;
    if (raw.size() >= 2 && ((raw[0] == 0xFF && raw[1] == 0xFE) || (raw[0] == 0xFE && raw[1] == 0xFF))) return true;
    size_t n = std::min<size_t>(raw.size(), 4096);
    for (size_t i = 0; i < n; ++i) {
        uint8_t b = raw[i];
        if (b < 32 && b != 9 && b != 10 && b != 13) return false;
    }
    return true;
}

// 旧式单字节 XOR 的密钥探测：明文为 CP932/UTF-8 文本，高字节任意，控制字节应全部消失。
int krkr_best_xor_key(const std::vector<uint8_t>& raw, size_t* bad_out = nullptr) {
    size_t n = std::min<size_t>(raw.size(), 4096);
    int best = -1;
    size_t best_bad = (size_t)-1, best_print = 0;
    for (int k = 0; k < 256; ++k) {
        size_t bad = 0, pr = 0;
        for (size_t i = 0; i < n; ++i) {
            uint8_t b = raw[i] ^ (uint8_t)k;
            if (b < 32 && b != 9 && b != 10 && b != 13) ++bad;
            if ((b >= 32 && b < 127) || b == 9 || b == 10 || b == 13) ++pr;
        }
        if (bad < best_bad || (bad == best_bad && pr > best_print)) {
            best_bad = bad;
            best_print = pr;
            best = k;
        }
    }
    if (bad_out) *bad_out = best_bad;
    return best;
}

int krkr_priority(const std::string& rel) {
    std::string low = lower_copy(rel);
    std::string base = low;
    size_t sl = base.find_last_of('/');
    if (sl != std::string::npos) base = base.substr(sl + 1);
    if (base == "data.xp3") return 0;
    if (base.rfind("patch", 0) == 0) {
        int n = 0;
        for (size_t i = 5; i < base.size() && std::isdigit((unsigned char)base[i]); ++i) n = n * 10 + (base[i] - '0');
        return 100 + n;
    }
    if (base.rfind("chs", 0) == 0) {
        int n = 0;
        for (size_t i = 3; i < base.size() && std::isdigit((unsigned char)base[i]); ++i) n = n * 10 + (base[i] - '0');
        return 200 + n;
    }
    return 10;
}

// 读取 game/plugin 下首个含 Cx 控制块签名的 TPM/插件，返回取反后的控制块（与 GARbro 一致）。
bool krkr_load_cx_control(const std::string& root, std::vector<uint32_t>& cb) {
    std::vector<DirEntry> ents;
    if (!list_dir_utf8(root + "/plugin", ents)) return false;
    static const char sig[] = " Encryption control block";
    const size_t siglen = sizeof(sig) - 1;
    for (const auto& de : ents) {
        if (de.is_dir) continue;
        std::string low = lower_copy(de.name);
        if (low.size() < 4 || (low.substr(low.size() - 4) != ".tpm" && low.substr(low.size() - 4) != ".dll")) continue;
        std::vector<uint8_t> d;
        if (!read_file_utf8(root + "/plugin/" + de.name, d) || d.size() < 4096) continue;
        for (size_t i = 0; i + siglen <= d.size(); i += 4) {
            if (std::memcmp(d.data() + i, sig, siglen) != 0) continue;
            if (i + 0x1000 > d.size()) return false;
            cb.resize(1024);
            for (int k = 0; k < 1024; ++k) {
                uint32_t v;
                std::memcpy(&v, d.data() + i + k * 4, 4);
                cb[k] = ~v;
            }
            return true;
        }
    }
    return false;
}

// 旧式 XP3 内容加密方案探测（一次探测作用于该游戏全部归档）：
//   1) 主归档文本可读 → None；
//   2) 逐条密钥等于 adlr 低字节 → HashCrypt；
//   3) 同包内不同文本同一单字节 XOR 密钥 → XorCrypt；
//   4) Palette 系 CxEncryption（control block 来自 plugin/*.tpm）。
KrkrPackCipher krkr_detect_cipher(const std::string& root, const std::vector<std::unique_ptr<Xp3Archive>>& packs) {
    KrkrPackCipher out;
    Xp3Archive* primary = nullptr;
    for (auto& p : packs)
        if (!p->is_hxv4()) {
            primary = p.get();
            break;
        }
    if (!primary) return out;
    auto& ents = primary->entries();
    int idx_first = -1;
    const char* preferred[] = {"startup.tjs", "begin.tjs", "system/initialize.tjs"};
    for (const char* want : preferred) {
        int idx = primary->find(want);
        if (idx >= 0) {
            idx_first = idx;
            break;
        }
    }
    if (idx_first < 0) {
        for (size_t i = 0; i < ents.size(); ++i) {
            std::string low = lower_copy(ents[i].name);
            if (low.size() > 4 && (low.substr(low.size() - 4) == ".tjs" || low.substr(low.size() - 3) == ".ks")) {
                idx_first = (int)i;
                break;
            }
        }
    }
    if (idx_first < 0) return out;
    std::vector<uint8_t> raw1;
    if (!primary->read((size_t)idx_first, raw1, nullptr) || raw1.empty()) return out;
    // 明文包（部分游戏仅在 info 中置 encrypted 标志）：UTF-16 BOM 或密钥探测为 0 的可读文本。
    bool bom_plain = raw1.size() >= 2 && ((raw1[0] == 0xFF && raw1[1] == 0xFE) || (raw1[0] == 0xFE && raw1[1] == 0xFF));
    if (bom_plain) return out;
    // CxEncryption 候选（Palette / Cxdec 系）
    {
        KrkrPackCipher cx;
        cx.kind = KrkrPackCipher::Kind::Cx;
        cx.mask = 526;
        cx.offset = 1609;
        int pro[3] = {1, 0, 2}, odd[6] = {0, 1, 3, 5, 4, 2}, even[8] = {4, 3, 7, 0, 2, 5, 6, 1};
        std::memcpy(cx.prolog, pro, sizeof(pro));
        std::memcpy(cx.odd, odd, sizeof(odd));
        std::memcpy(cx.even, even, sizeof(even));
        int key = krkr_best_xor_key(raw1);
        std::vector<uint8_t> dec = raw1;
        if (key > 0)
            for (auto& b : dec) b ^= (uint8_t)key;
        bool plain = key == 0 && krkr_looks_text(raw1);
        if (plain) return out;
        if (krkr_load_cx_control(root, cx.control_block) && key != (int)(ents[idx_first].hash & 0xff)) {
            // 仅当同包其它文本用同一单字节 XOR 密钥解不开时启用 Cx（XOR 常量包的多个脚本共享同一 key）。
            bool constant_ok = false;
            int checked = 0;
            for (size_t i = 0; i < ents.size() && checked < 3; ++i) {
                if ((int)i == idx_first || !ents[i].encrypted) continue;
                std::string low = lower_copy(ents[i].name);
                if (low.size() < 4 || (low.substr(low.size() - 4) != ".tjs" && low.substr(low.size() - 3) != ".ks")) continue;
                if (ents[i].size > 1024 * 1024) continue;
                std::vector<uint8_t> raw;
                if (!primary->read(i, raw, nullptr) || raw.size() < 64) continue;
                for (auto& b : raw) b ^= (uint8_t)key;
                if (krkr_looks_text(raw)) constant_ok = true;
                ++checked;
                if (constant_ok) break;
            }
            if (!constant_ok) {
                out = std::move(cx);
                return out;
            }
        }
    }
    int key = krkr_best_xor_key(raw1);
    if (key > 0) {
        std::vector<uint8_t> dec = raw1;
        for (auto& b : dec) b ^= (uint8_t)key;
        if (krkr_looks_text(dec)) {
            bool hash_match1 = key == (int)(ents[idx_first].hash & 0xff);
            int second_idx = -1;
            for (size_t i = 0; i < ents.size(); ++i) {
                if ((int)i == idx_first) continue;
                std::string low = lower_copy(ents[i].name);
                if (low.size() < 4 || (low.substr(low.size() - 4) != ".tjs" && low.substr(low.size() - 3) != ".ks")) continue;
                if (ents[i].size > 512 * 1024) continue;
                second_idx = (int)i;
                break;
            }
            if (second_idx >= 0) {
                std::vector<uint8_t> raw2;
                if (primary->read((size_t)second_idx, raw2, nullptr) && !raw2.empty()) {
                    int key2 = krkr_best_xor_key(raw2);
                    std::vector<uint8_t> d2 = raw2;
                    if (key2 > 0)
                        for (auto& b : d2) b ^= (uint8_t)key2;
                    bool second_valid = key2 > 0 && krkr_looks_text(d2);
                    if (hash_match1 && second_valid && key2 == (int)(ents[second_idx].hash & 0xff)) {
                        out.kind = KrkrPackCipher::Kind::Hash;
                        return out;
                    }
                    std::vector<uint8_t> same = raw2;
                    for (auto& b : same) b ^= (uint8_t)key;
                    if (krkr_looks_text(same)) {
                        out.kind = KrkrPackCipher::Kind::Xor;
                        out.key = (uint8_t)key;
                        return out;
                    }
                    if (hash_match1 && second_valid) {
                        out.kind = KrkrPackCipher::Kind::Hash;
                        return out;
                    }
                }
            }
            out.kind = KrkrPackCipher::Kind::Xor;
            out.key = (uint8_t)key;
            return out;
        }
    }
    return out;
}

}  // namespace

KrkrEngine::KrkrEngine() = default;
KrkrEngine::~KrkrEngine() = default;

int KrkrEngine::probe(const GameSource& src) const {
    if (!src.file_size) return 0;
    uint64_t sz = 0;
    // 标准 KiriKiri 游戏：根目录有 data.xp3（常见还有 patch*.xp3 / bgimage.xp3 / voice.xp3 等）
    if (src.file_size("data.xp3", sz) && sz >= 0x20) {
        int score = 92;
        uint64_t s2 = 0;
        if (src.file_size("patch.xp3", s2) || src.file_size("patch2.xp3", s2) || src.file_size("bgimage.xp3", s2) ||
            src.file_size("voice.xp3", s2) || src.file_size("image.xp3", s2))
            score = 96;
        return score;
    }
    // 没有 data.xp3：只有若干附加 xp3 的情况（少见）
    int extra = 0;
    for (const char* n : kXp3Candidates) {
        if (std::strcmp(n, "data.xp3") == 0) continue;
        uint64_t s = 0;
        if (src.file_size(n, s) && s >= 0x20) ++extra;
    }
    if (extra >= 2) return 60;
    if (extra == 1) return 45;
    return 0;
}

bool KrkrEngine::start(const GameSource& src, std::string* err) {
    running_ = false;
    host_.reset();
    elapsed_ms_ = 0;
    pointer_x_ = pointer_y_ = 0;
    packs_.clear();
    mounts_.clear();
    stats_ = Stats{};
    status_.clear();
    err_.clear();
    hxv4_protected_ = false;
    if (src.root.empty()) {
        err_ = "empty game root";
        if (err) *err = err_;
        return false;
    }
    std::string e;
    auto mount = [&](const std::string& rel) {
        std::string path = src.root + "/" + rel;
        uint64_t sz = 0;
        if (!file_size_utf8(path, sz) || sz < 0x20) return;
        auto arc = std::make_unique<Xp3Archive>();
        if (!arc->open(path, &e)) {
            // 不是合法 XP3（例如某些游戏把 exe 改名）就跳过
            return;
        }
        mounts_.push_back(rel);
        packs_.push_back(std::move(arc));
    };
    // 根目录所有 *.xp3 都挂载（不少游戏把立绘/事件/语音拆成 char.xp3/parts.xp3/voice01.xp3 等），
    // 优先级：data < 其它基础包/附加包装 < patch* < chs*（后挂载覆盖先挂载）。
    std::vector<std::pair<int, std::string>> root_packs;
    std::vector<DirEntry> root_entries;
    if (list_dir_utf8(src.root, root_entries)) {
        for (const auto& de : root_entries) {
            if (de.is_dir) continue;
            std::string low = lower_copy(de.name);
            if (low.size() <= 4 || low.substr(low.size() - 4) != ".xp3") continue;
            root_packs.emplace_back(krkr_priority(de.name), low);
        }
    }
    std::stable_sort(root_packs.begin(), root_packs.end(), [](const std::pair<int, std::string>& a,
                                                              const std::pair<int, std::string>& b) {
        if (a.first != b.first) return a.first < b.first;
        return a.second < b.second;
    });
    for (const auto& rp : root_packs) mount(rp.second);
    // 兼容旧布局：语音/附加资源包常放在子目录（如 sys/voice01.xp3 ... sys/voice07.xp3）
    for (int i = 1; i <= 20; ++i) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "sys/voice%02d.xp3", i);
        mount(buf);
    }
    for (const char* sub : {"sys/se.xp3", "sys/bgm.xp3", "sys/patch.xp3", "sys/patch2.xp3", "sys/data.xp3"}) mount(sub);
    uint64_t loose_size = 0;
    if (packs_.empty() && !file_size_utf8(src.root + "/startup.tjs", loose_size)) {
        err_ = "未找到可用的 XP3 资源包（data.xp3 等）";
        if (err) *err = err_;
        return false;
    }
    // 统计（同名以最后挂载的包为准）
    std::unordered_set<std::string> seen;
    seen.reserve(4096);
    for (auto it = packs_.rbegin(); it != packs_.rend(); ++it) {
        for (const auto& en : (*it)->entries()) {
            std::string low = lower_copy(en.name);
            if (!seen.insert(low).second) continue;
            ++stats_.files;
            std::string ext = ext_of(en.name);
            if (ext == "tjs") ++stats_.tjs;
            else if (ext == "ks") ++stats_.ks;
            else if (ext == "png" || ext == "jpg" || ext == "jpeg" || ext == "bmp" || ext == "tlg" || ext == "webp" || ext == "psd")
                ++stats_.images;
            else if (ext == "ogg" || ext == "wav" || ext == "mp3" || ext == "opus" || ext == "m4a") ++stats_.audio;
            else ++stats_.other;
        }
    }
    for (const auto& p : packs_) {
        if (p->is_hxv4()) {
            hxv4_protected_ = true;
            ++stats_.hxv4;
        }
    }
    // Hxv4 解密：游戏目录下放 drip_program.json（Key）与可选 hxnames.lst（档名对照表）即可自动启用
    if (hxv4_protected_) {
        const std::string keys_path = src.root + "/drip_program.json";
        const std::string names_path = src.root + "/hxnames.lst";
        uint64_t ksz = 0;
        if (file_size_utf8(keys_path, ksz) && ksz > 0) {
            for (auto& p : packs_) {
                if (!p->is_hxv4()) continue;
                std::string ke;
                if (p->load_hxv4_keys(keys_path, &ke)) {
                    ++stats_.hxv4_decrypted;
                    p->load_hxv4_names(names_path);
                }
            }
        }
    }
    std::vector<std::pair<std::string, Xp3Archive*>> mounts;
    for (size_t i = 0; i < packs_.size(); ++i) mounts.emplace_back(mounts_[i], packs_[i].get());
    host_ = std::make_unique<KrkrHost>();
    if (glyph_raster_) host_->set_glyph_raster(glyph_raster_);
    try {
        if (!host_->init(src.root, mounts, &err_)) running_ = false;
    } catch (const std::exception& ex) {
        err_ = std::string("init: ") + ex.what();
    }
    KrkrPackCipher pack_cipher = krkr_detect_cipher(src.root, packs_);
    if (pack_cipher.kind != KrkrPackCipher::Kind::None) {
        for (size_t i = 0; i < packs_.size(); ++i) host_->set_pack_cipher(i, pack_cipher);
        const char* kind = pack_cipher.kind == KrkrPackCipher::Kind::Xor ? "xor"
                           : pack_cipher.kind == KrkrPackCipher::Kind::Hash ? "hash" : "cx";
        char msg[96];
        std::snprintf(msg, sizeof msg, "[krkr] legacy XP3 content cipher: %s key=%02x", kind, (unsigned)pack_cipher.key);
        host_->log_line(msg);
    }
    // 甘神様の恋祭 汉化：chs.xp3 内使用 amakoi_cn/ 前缀的脚本/字体资源，按自动搜索路径挂接。
    for (size_t i = 0; i < packs_.size(); ++i) {
        if (lower_copy(mounts_[i]) != "chs.xp3") continue;
        bool prefixed = false;
        for (const auto& en : packs_[i]->entries())
            if (en.name.rfind("amakoi_cn/", 0) == 0) { prefixed = true; break; }
        if (prefixed) {
            host_->add_auto_path("chs.xp3>amakoi_cn/");
            host_->log_line("[krkr] chs.xp3 autoPath: amakoi_cn/");
        }
    }
    try {
        running_ = host_->run_startup(&err_);
    } catch (const tjs2::ThrowSignal& ts) {
        err_ = "startup.tjs: " + ts.v.asString();
    } catch (const std::exception& ex) {
        err_ = std::string("startup.tjs: ") + ex.what();
    }
    if (!running_ && hxv4_protected_ && err_.find("字节码") != std::string::npos) {
        // Wamsoft Hxv4 / CxdecV2（KrkrZ）：脚本编译为 TJS2 字节码，归档含 Hxv4 加密映射表与内容过滤器
        err_ = "Hxv4/CxdecV2（KrkrZ）加密游戏：脚本为 TJS2 字节码，归档为 Hxv4 加密，当前 krkr 引擎不支持";
    }
    if (err) *err = err_;
    status_ = "KiriKiri (XP3): " + std::to_string(packs_.size()) + " packs, " +
              std::to_string(stats_.files) + " files, startup.tjs " + (running_ ? "OK" : "failed");
    if (hxv4_protected_)
        status_ += ", Hxv4/CxdecV2 protected (" + std::to_string(stats_.hxv4) + " packs)";
    if (stats_.hxv4_decrypted)
        status_ += ", Hxv4 decrypted (" + std::to_string(stats_.hxv4_decrypted) + " packs)";
    return running_;
}

bool KrkrEngine::exited() const { return host_ && host_->exited(); }
std::string KrkrEngine::log_text() const { return host_ ? host_->log_text() : std::string{}; }

void KrkrEngine::set_glyph_raster(KrkrGlyphRaster r) {
    glyph_raster_ = std::move(r);
    if (host_) host_->set_glyph_raster(glyph_raster_);
}

bool KrkrEngine::step(Frame& frame, AudioChunk& audio) {
    audio = AudioChunk{};
    if (!running_) {
        if (err_.empty() && !exited()) err_ = "krkr engine not started";
        return false;
    }
    try {
        if (!exited()) {
            constexpr unsigned step_ms = 16;
            host_->tick(elapsed_ms_ += step_ms);
            if (!exited()) host_->mix_audio(step_ms, audio);
        }
        host_->render(frame);
        // iOS 在成功取帧后查询退出标志，保留终帧。
        if (exited()) running_ = false;
        return true;
    } catch (const tjs2::ThrowSignal& ts) {
        err_ = "krkr tick: " + ts.v.asString();
    } catch (const std::exception& ex) {
        err_ = std::string("krkr step: ") + ex.what();
    }
    running_ = false;
    return false;
}

void KrkrEngine::set_pointer(int x, int y) {
    if (!running_ || exited()) return;
    pointer_x_ = int(int64_t(std::clamp(x, 0, 1279)) * host_->width() / 1280);
    pointer_y_ = int(int64_t(std::clamp(y, 0, 719)) * host_->height() / 720);
    host_->mouse_move(pointer_x_, pointer_y_);
}

void KrkrEngine::input(int action, bool down) {
    if (!running_ || exited()) return;
    if (action == 0 || action == 1) {
        if (down) host_->mouse_down(pointer_x_, pointer_y_, action);
        else host_->mouse_up(pointer_x_, pointer_y_, action);
        return;
    }
    // 平台 action 6 是右键的 CMVS 别名，不能重复派发。
    int vk;
    switch (action) {
        case 2: vk = 0x26; break;  // Up
        case 3: vk = 0x28; break;  // Down
        case 8: vk = 0x41; break;  // A (KAG toggle auto mode)
        default:
            // Raw virtual-key codes for letter keys allow history etc. in tests/UI.
            if (action >= 0x41 && action <= 0x5a) vk = action;
            else if (action >= 0x70 && action <= 0x7b) vk = action;
            else return;
    }
    if (down) host_->key_down(vk);
    else host_->key_up(vk);
}

}  // namespace vgemu

using vgemu::KrkrEngine;
REGISTER_ENGINE(KrkrEngine, "krkr", "KiriKiri (XP3)")
