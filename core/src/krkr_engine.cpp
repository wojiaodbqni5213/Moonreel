// VGEmu core — KiriKiri (krkr / XP3) 引擎实现
#include "vgemu/krkr_engine.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <tuple>

#include <exception>
#include <map>
#include <sstream>
#include <unordered_set>
#include <utility>

#include "vgemu/fsutil.h"
#include "vgemu/game_config.h"
#include "vgemu/krkr_host.h"
#include "vgemu/krkr_gdi_glyph.h"
#include "vgemu/patch_plan.h"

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
    if (base == "data2.xp3" || base == "data3.xp3") return base == "data2.xp3" ? 1 : 2;
    if (base.rfind("patch", 0) == 0 && base.size() >= 9 && base.substr(base.size() - 4) == ".xp3") {
        int n = 0;
        for (size_t i = 5; i + 4 < base.size() && std::isdigit((unsigned char)base[i]); ++i) n = n * 10 + (base[i] - '0');
        return 100 + n;
    }
    if (base.rfind("chs", 0) == 0 && base.size() >= 7 && base.substr(base.size() - 4) == ".xp3") {
        int n = 0;
        for (size_t i = 3; i + 4 < base.size() && std::isdigit((unsigned char)base[i]); ++i) n = n * 10 + (base[i] - '0');
        return 200 + n;
    }
    // XP3 archives outside the named data/patch/localization groups are ordinary
    // resource packs and retain deterministic alphabetical order before patches.
    return 10;
}

std::string audit_json_escape(const std::string& value) {
    std::string result;
    for (unsigned char c : value) {
        switch (c) {
        case '"': result += "\\\""; break;
        case '\\': result += "\\\\"; break;
        case '\b': result += "\\b"; break;
        case '\f': result += "\\f"; break;
        case '\n': result += "\\n"; break;
        case '\r': result += "\\r"; break;
        case '\t': result += "\\t"; break;
        default:
            if (c < 0x20) {
                static const char* hex = "0123456789abcdef";
                result += "\\u00";
                result.push_back(hex[c >> 4]);
                result.push_back(hex[c & 15]);
            } else result.push_back((char)c);
        }
    }
    return result;
}

std::string pack_audit_json(const std::vector<OverlayLayerAudit>& layers,
                            const std::vector<size_t>& unaddressable_counts,
                            const std::vector<int>& priorities) {
    std::ostringstream out;
    out << "{\"mappingScope\":\"XP3 archive mount precedence only; excludes loose files, autoPath prefix remapping and explicit archive-qualified requests\",\"layers\":[";
    bool first_winner = true;
    std::ostringstream mapping;
    mapping << "[";
    for (size_t i = 0; i < layers.size(); ++i) {
        if (i) out << ',';
        const auto& layer = layers[i];
        out << "{\"name\":\"" << audit_json_escape(layer.name) << "\",\"priority\":"
            << (i < priorities.size() ? priorities[i] : layer.priority)
            << ",\"entries\":" << layer.entries << ",\"reads\":" << layer.reads
            << ",\"overrides\":" << layer.overrides << ",\"overridden\":" << layer.overridden
            << ",\"unused\":" << layer.unused << ",\"unavailable\":" << layer.unavailable
            << ",\"unaddressableEntries\":" << (i < unaddressable_counts.size() ? unaddressable_counts[i] : 0)
            << ",\"detail\":[";
        for (size_t j = 0; j < layer.detail.size(); ++j) {
            if (j) out << ',';
            const auto& entry = layer.detail[j];
            out << "{\"path\":\"" << audit_json_escape(entry.path) << "\",\"winner\":"
                << (entry.winner ? "true" : "false") << ",\"reads\":" << entry.reads
                << ",\"reason\":\"" << audit_json_escape(entry.reason) << "\"}";
            if (entry.winner) {
                if (!first_winner) mapping << ',';
                first_winner = false;
                mapping << "{\"path\":\"" << audit_json_escape(entry.path) << "\",\"layer\":\""
                        << audit_json_escape(layer.name) << "\",\"priority\":"
                        << (i < priorities.size() ? priorities[i] : layer.priority) << "}";
            }
        }
        out << "]}";
    }
    mapping << "]";
    out << "],\"effectiveMapping\":" << mapping.str() << "}";
    return out.str();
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
KrkrEngine::~KrkrEngine() { tjs2::set_script_text_config(nullptr); }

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
    pack_audit_.clear();
    pack_overlay_ = OverlaySource{};
    overlay_audit_text_.clear();
    overlay_audit_json_.clear();
    pack_priorities_.clear();
    pack_unaddressable_entries_.clear();
    pack_source_to_audit_entry_.clear();
    stats_ = Stats{};
    status_.clear();
    err_.clear();
    hxv4_protected_ = false;
    if (src.root.empty()) {
        err_ = "empty game root";
        if (err) *err = err_;
        return false;
    }
    // per-game 外置辅助配置（vgemu_config.json > VGEMU_TEXT_ENCODING/VGEMU_FONT_FILE > 自动检测）：
    // 只读、不改写游戏文件；游戏内/补丁自带的显式编码与字体优先，外置配置仅作兜底/回退。
    game_cfg_ = VgemuConfig{};
    game_font_family_.clear();
    if (!load_vgemu_config(src.root, game_cfg_)) {
        err_ = "vgemu_config: " + game_cfg_.error;
        tjs2::set_script_text_config(nullptr);
        if (err) *err = err_;
        return false;
    }
    tjs2::set_script_text_config(&game_cfg_);
    if (game_cfg_.text.has_font_file) {
        std::string fpath, ferr;
        if (game_config_resolve_font(game_cfg_, src.root, fpath, &ferr)) {
            std::string fam;
            if (krkr_gdi_register_private_font(fpath, &fam)) game_font_family_ = fam;
        } else {
            game_cfg_.notes.push_back("font ignored: " + ferr);
        }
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
        // Exact runtime precedence is the actual mount order: read_storage searches back-to-front.
        pack_priorities_.push_back((int)packs_.size());
        packs_.push_back(std::move(arc));
    };
    // 根目录所有 *.xp3 都挂载（不少游戏把立绘/事件/语音拆成 char.xp3/parts.xp3/voice01.xp3 等），
    // 优先级：data < 其它基础包/附加包装 < patch* < chs*（后挂载覆盖先挂载）。
    // 注意：mount 必须使用磁盘上的真实文件名大小写（iOS/APFS 区分大小写；过去用 low 会打不开 Data.XP3 之类）。
    struct RootPack { int prio; std::string low; std::string actual; };
    std::vector<RootPack> root_packs;
    std::vector<DirEntry> root_entries;
    if (list_dir_utf8(src.root, root_entries)) {
        for (const auto& de : root_entries) {
            if (de.is_dir) continue;
            std::string low = lower_copy(de.name);
            if (low.size() <= 4 || low.substr(low.size() - 4) != ".xp3") continue;
            root_packs.push_back({krkr_priority(de.name), low, de.name});
        }
    }
    // R11-19：每游戏补丁清单（PatchManager → VGEMU_PATCH_PLAN）最小消费（仅 KrkrEngine；未设置清单时行为与之前完全一致）：
    //   enabled=false 的补丁包不挂载；清单 reorder=true 时，列出的补丁包按 App 顺序重排优先级（第 1 位最后挂载 → 覆盖优先）。
    {
        const vgemu::PatchPlan& plan = vgemu::active_patch_plan();
        if (plan.active || !plan.error.empty()) game_cfg_.notes.push_back("patch-plan: " + vgemu::patch_plan_status_line());
    }
    const bool plan_reorder = vgemu::patch_plan_reorder_enabled();
    {
        std::vector<RootPack> kept;
        kept.reserve(root_packs.size());
        for (const auto& rp : root_packs) {
            if (!vgemu::patch_plan_allows(rp.actual)) {
                game_cfg_.notes.push_back("patch-plan: skip disabled pack " + rp.actual);
                continue;
            }
            RootPack adj = rp;
            if (plan_reorder) {
                const int ord = vgemu::patch_plan_order(rp.actual);
                if (ord >= 0) adj.prio = 1000 - std::min(ord, 900);  // order 越小 → 优先级越大 → 越后挂载（覆盖优先）
            }
            kept.push_back(std::move(adj));
        }
        root_packs.swap(kept);
    }
    std::stable_sort(root_packs.begin(), root_packs.end(), [](const RootPack& a, const RootPack& b) {
        if (a.prio != b.prio) return a.prio < b.prio;
        return a.low < b.low;
    });
    for (const auto& rp : root_packs) mount(rp.actual);
    // 兼容旧布局：语音/附加资源包常放在子目录（如 sys/voice01.xp3 ... sys/voice07.xp3）
    for (int i = 1; i <= 20; ++i) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "sys/voice%02d.xp3", i);
        mount(buf);
    }
    for (const char* sub : {"sys/se.xp3", "sys/bgm.xp3", "sys/patch.xp3", "sys/patch2.xp3", "sys/data.xp3"}) {
        if (!vgemu::patch_plan_allows(sub)) {
            game_cfg_.notes.push_back(std::string("patch-plan: skip disabled pack ") + sub);
            continue;
        }
        mount(sub);
    }
    // 部分重打包把补丁放在一级子目录（如 升级补丁/patch.xp3、patch/chs.xp3）：只挂载 patch*/chs* 的 .xp3，按高优先级追加。
    for (const auto& de : root_entries) {
        if (!de.is_dir) continue;
        std::vector<DirEntry> subs;
        if (!list_dir_utf8(src.root + "/" + de.name, subs)) continue;
        // R11-19：同样的补丁清单规则（禁用跳过；reorder=true 时列出的包按 App 顺序排在后面挂载）。
        std::vector<std::pair<std::string, int>> subpacks;  // (相对路径, 清单顺序；-1=未列出)
        for (const auto& se : subs) {
            if (se.is_dir) continue;
            std::string low = lower_copy(se.name);
            if (low.size() <= 4 || low.substr(low.size() - 4) != ".xp3") continue;
            if (low.rfind("patch", 0) != 0 && low.rfind("chs", 0) != 0) continue;
            std::string rel = de.name + "/" + se.name;
            if (!vgemu::patch_plan_allows(rel)) {
                game_cfg_.notes.push_back("patch-plan: skip disabled pack " + rel);
                continue;
            }
            subpacks.emplace_back(rel, plan_reorder ? vgemu::patch_plan_order(rel) : -1);
        }
        std::sort(subpacks.begin(), subpacks.end(), [](const std::pair<std::string, int>& a, const std::pair<std::string, int>& b) {
            const bool al = a.second >= 0, bl = b.second >= 0;
            if (al != bl) return !al;                              // 未列出的先挂载
            if (al && bl && a.second != b.second) return a.second > b.second;  // 清单顺序大的先挂载 → 第 1 位最后挂载（优先）
            return lower_copy(a.first) < lower_copy(b.first);
        });
        for (const auto& sp : subpacks) mount(sp.first);
    }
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
    for (const auto& n : game_cfg_.notes) host_->log_line("[vgemu_config] " + n);
    if (!game_font_family_.empty())
        host_->log_line("[vgemu_config] external font registered as fallback family: " + game_font_family_);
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
    // 调试：VG_DUMP_ALL_TJS=<dir> 将所有挂载包中的 .tjs/.ks 解密解码后转储（仅诊断，不影响运行）。
    if (const char* dd = std::getenv("VG_DUMP_ALL_TJS")) {
        for (size_t i = 0; i < packs_.size(); ++i) {
            KrkrPackCipher c = pack_cipher;
            for (size_t n = 0; n < packs_[i]->entries().size(); ++n) {
                const Xp3Entry& entry = packs_[i]->entries()[n];
                std::string ext = ext_of(entry.name);
                bool is_script = (ext == "tjs" || ext == "ks");
                bool want_bin = std::getenv("VG_DUMP_ALL_TLG") && (ext == "tlg" || ext == "png" || ext == "jpg");
                if (!is_script && !want_bin) continue;
                std::vector<uint8_t> raw;
                if (!packs_[i]->read(n, raw, nullptr)) continue;
                host_->decrypt_pack_entry(c, entry, raw);
                std::string src = is_script ? tjs2::decode_script_text(raw)
                                            : std::string((const char*)raw.data(), raw.size());
                std::string safe = mounts_[i] + "__" + entry.name;
                for (auto& ch : safe)
                    if (ch == '/' || ch == '\\' || ch == ':' || ch == '>' || ch == '*' || ch == '?' || ch == '"' || ch == '|')
                        ch = '_';
                write_file_utf8(std::string(dd) + "/" + safe, src.data(), src.size());
            }
        }
    }
    // EVB（Enigma Virtual Box）只读补丁容器：根目录中的 *.chs / *evb* 文件若含 "EVB\0" 魔数，
    // 作为最高优先级虚拟存储层挂载（条目 data/xxx → xxx，覆盖 data.xp3 同名资源，中文脚本生效）。
    {
        std::vector<std::string> evb_candidates;
        for (const auto& de : root_entries) {
            if (de.is_dir) continue;
            std::string low = lower_copy(de.name);
            if (ext_of(de.name) == "chs" || low.find("evb") != std::string::npos || ext_of(de.name) == "evb")
                evb_candidates.push_back(de.name);
        }
        std::sort(evb_candidates.begin(), evb_candidates.end());
        for (const auto& nm : evb_candidates) {
            std::string ee;
            if (host_->add_evb_patch(src.root + "/" + nm, nm, &ee)) {
                host_->log_line("[krkr] EVB patch layer: " + nm + " entries=" +
                                std::to_string(host_->evb_entry_count()) + " (highest priority, read-only)");
            } else if (std::getenv("VG_TRACE_EVB")) {
                host_->log_line("[krkr] EVB candidate skipped: " + nm + " (" + ee + ")");
            }
        }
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
    // Build the XP3 metadata-only overlay report and install its read observer
    // before startup opens scripts/resources, so successful runtime reads are counted.
    refresh_pack_audit(src.root);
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
    if (host_ && host_->evb_entry_count())
        status_ += ", EVB patch layer (" + std::to_string(host_->evb_entry_count()) + " entries)";
    update_pack_audit_reports();
    return running_;
}

void KrkrEngine::refresh_pack_audit(const std::string& game_root) {
    pack_source_to_audit_entry_.clear();
    pack_unaddressable_entries_.assign(packs_.size(), 0);
    pack_source_to_audit_entry_.resize(packs_.size());
    OverlaySource next_overlay;
    std::string error;

    for (size_t pack_index = 0; pack_index < packs_.size(); ++pack_index) {
        const Xp3Archive* archive = packs_[pack_index].get();
        std::vector<OverlayEntry> entries;
        pack_source_to_audit_entry_[pack_index].assign(archive ? archive->entries().size() : 0, (size_t)-1);
        if (archive) {
            entries.reserve(archive->entries().size());
            // OverlaySource breaks same-layer ties in insertion order. Add XP3 records
            // backwards so duplicate names match Xp3Archive::find(), which returns first.
            for (size_t n = archive->entries().size(); n > 0; --n) {
                const size_t entry_index = n - 1;
                const Xp3Entry& entry = archive->entries()[entry_index];
                // Hxv4 records may expose placeholder names; do not treat them as logical
                // filenames or try to access protected data in this metadata-only report.
                if (entry.name.empty() || entry.hxv4_protected) {
                    ++pack_unaddressable_entries_[pack_index];
                    continue;
                }
                OverlayEntry layer_entry;
                layer_entry.path = entry.name;
                layer_entry.size = entry.size;
                layer_entry.read = [archive, entry_index](std::vector<uint8_t>& out) {
                    return archive->read(entry_index, out, nullptr);
                };
                if (entry.hxv4_protected)
                    layer_entry.unavailable_reason = "protected entry; payload access is not attempted by audit";
                entries.push_back(std::move(layer_entry));
                pack_source_to_audit_entry_[pack_index][entry_index] = entries.size() - 1;
            }
        }
        std::ostringstream layer_name;
        layer_name << mounts_[pack_index];
        if (!next_overlay.add_entries(layer_name.str(), pack_priorities_[pack_index], std::move(entries), &error)) {
            overlay_audit_text_ += "WARN cannot register pack layer " + layer_name.str() + ": " + error + "\n";
        }
    }

    // Loose files are resolved before XP3 archives by KrkrHost::read_storage(), but
    // the pack report intentionally enumerates XP3 metadata only and does not recurse
    // through the game directory. Document that separate source class explicitly.
    (void)game_root;
    pack_overlay_ = std::move(next_overlay);
    pack_audit_ = pack_overlay_.audit();
    for (size_t i = 0; i < packs_.size() && i < pack_audit_.size(); ++i) {
        pack_audit_[i].name = mounts_[i];
        pack_audit_[i].unavailable += pack_unaddressable_entries_[i];
        pack_audit_[i].entries += pack_unaddressable_entries_[i];
        std::unordered_set<std::string> first_names;
        for (const auto& entry : pack_audit_[i].detail) first_names.insert(lower_copy(entry.path));
        std::unordered_set<std::string> seen_lower_priority_names;
        for (size_t n = packs_[i]->entries().size(); n > 0; --n) {
            const size_t source_index = n - 1;
            const size_t audit_index = pack_source_to_audit_entry_[i][source_index];
            const std::string key = lower_copy(packs_[i]->entries()[source_index].name);
            if (audit_index == (size_t)-1) continue;
            const bool duplicate = !seen_lower_priority_names.insert(key).second;
            if (!first_names.insert(key).second && duplicate && audit_index < pack_audit_[i].detail.size())
                pack_audit_[i].detail[audit_index].reason = "shadowed by same-layer duplicate name";
        }
    }
    for (size_t i = 0; i < pack_audit_.size(); ++i) {
        pack_audit_[i].reads = 0;
        pack_audit_[i].unused = 0;
        pack_audit_[i].overridden = 0;
        for (const auto& detail : pack_audit_[i].detail) {
            pack_audit_[i].reads += detail.reads;
            if (!detail.reads && !detail.winner && detail.reason.find("never requested") != std::string::npos)
                ++pack_audit_[i].unused;
        }
        for (const auto& detail : pack_audit_[i].detail) {
            const bool runtime_winner = detail.reads != 0 ||
                (i + 1 == pack_audit_.size() && detail.winner && pack_priorities_[i] < 300);
            if (detail.winner && !runtime_winner) ++pack_audit_[i].overridden;
        }
    }
    update_pack_audit_reports();

    if (host_) {
        host_->set_pack_read_observer([this](size_t mount_index, size_t entry_index) {
            if (mount_index >= pack_source_to_audit_entry_.size() ||
                entry_index >= pack_source_to_audit_entry_[mount_index].size()) return;
            const size_t audit_index = pack_source_to_audit_entry_[mount_index][entry_index];
            if (audit_index == (size_t)-1 || mount_index >= pack_audit_.size() ||
                audit_index >= pack_audit_[mount_index].detail.size()) return;
            auto& detail = pack_audit_[mount_index].detail[audit_index];
            ++detail.reads;
            detail.reason = "read";
            pack_audit_[mount_index].reads = 0;
            for (const auto& item : pack_audit_[mount_index].detail) pack_audit_[mount_index].reads += item.reads;
            update_pack_audit_reports();
        });
    }
}

void KrkrEngine::update_pack_audit_reports() {
    overlay_audit_text_ = "KiriKiri XP3 overlay audit (entry names/counts; runtime winner is reported when successfully read)\n";
    for (const auto& layer : pack_audit_) {
        overlay_audit_text_ += "Layer " + layer.name + " priority=" + std::to_string(layer.priority) +
            " entries=" + std::to_string(layer.entries) + " reads=" + std::to_string(layer.reads) +
            " overrides=" + std::to_string(layer.overrides) + " overridden=" + std::to_string(layer.overridden) +
            " unused=" + std::to_string(layer.unused) + " unavailable=" + std::to_string(layer.unavailable) + "\n";
        for (const auto& entry : layer.detail)
            overlay_audit_text_ += "  " + entry.path + " reads=" + std::to_string(entry.reads) +
                (entry.winner ? " priority-winner" : "") + " reason=" + entry.reason + "\n";
    }
    overlay_audit_json_ = pack_audit_json(pack_audit_, pack_unaddressable_entries_, pack_priorities_);
    if (host_) overlay_audit_text_ += host_->evb_audit_text();
}

const std::string& KrkrEngine::overlay_audit_text() const { return overlay_audit_text_; }
const std::string& KrkrEngine::overlay_audit_json() const { return overlay_audit_json_; }

bool KrkrEngine::write_overlay_audit(const std::string& text_path, const std::string& json_path,
                                     std::string* err) const {
    bool ok = true;
    if (!text_path.empty()) ok = write_file_utf8(text_path, overlay_audit_text_.data(), overlay_audit_text_.size());
    if (ok && !json_path.empty()) ok = write_file_utf8(json_path, overlay_audit_json_.data(), overlay_audit_json_.size());
    if (!ok && err) *err = "failed to write KiriKiri overlay audit";
    else if (err) err->clear();
    return ok;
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
            else if (action >= 1 && action <= 0xff) vk = action;  // 其它 VK（VK_RETURN=13 / VK_ESCAPE=27 等）
            else return;
    }
    if (down) host_->key_down(vk);
    else host_->key_up(vk);
}

}  // namespace vgemu

using vgemu::KrkrEngine;
REGISTER_ENGINE(KrkrEngine, "krkr", "KiriKiri (XP3)")
