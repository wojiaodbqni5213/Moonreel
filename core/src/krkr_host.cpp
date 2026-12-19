// VGEmu core — KiriKiri (krkr) 运行时宿主实现
#include "vgemu/krkr_host.h"
#include "vgemu/kag_parser.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "vgemu/fsutil.h"
#include "vgemu/jpeg.h"
#include "vgemu/png.h"
#include "vgemu/webp.h"

namespace vgemu {

using tjs2::Object;
using tjs2::Property;
using tjs2::Value;
using tjs2::Vm;

// ============================================================ KrkrBitmap

void KrkrBitmap::resize(int nw, int nh) {
    if (nw < 0) nw = 0;
    if (nh < 0) nh = 0;
    w = nw;
    h = nh;
    bgra.assign((size_t)w * h * 4, 0);
}

void KrkrBitmap::fill(uint32_t color) {
    uint8_t r = (uint8_t)((color >> 16) & 0xFF), g = (uint8_t)((color >> 8) & 0xFF), b = (uint8_t)(color & 0xFF);
    for (size_t i = 0; i < (size_t)w * h; ++i) {
        bgra[i * 4 + 0] = b;
        bgra[i * 4 + 1] = g;
        bgra[i * 4 + 2] = r;
        bgra[i * 4 + 3] = 255;
    }
}

// ============================================================ 工具

namespace {

inline KrkrHost* host_of(Vm& vm) { return static_cast<KrkrHost*>(vm.userdata); }
inline Value S(const std::string& s) { return Value::str(s); }
inline Value I(int64_t v) { return Value::integer(v); }
inline Value R(double v) { return Value::real(v); }

std::string to_lower(std::string s) {
    for (auto& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

std::string norm_slashes(std::string s) {
    for (auto& c : s)
        if (c == '\\') c = '/';
    return s;
}

double prop_num(const std::shared_ptr<Object>& o, const char* name, double def) {
    if (!o) return def;
    auto it = o->props.find(name);
    if (it == o->props.end()) return def;
    return it->second.value.asReal();
}

std::string prop_str(const std::shared_ptr<Object>& o, const char* name, const std::string& def = "") {
    if (!o) return def;
    auto it = o->props.find(name);
    if (it == o->props.end()) return def;
    return it->second.value.asString();
}

void set_prop(Object* o, const char* name, Value v) {
    if (!o) return;
    Property p;
    p.kind = Property::Kind::Data;
    p.value = std::move(v);
    o->props[name] = p;
}

std::string basename_of(const std::string& s) {
    size_t p = s.find_last_of("/\\");
    return p == std::string::npos ? s : s.substr(p + 1);
}

constexpr unsigned krkr_audio_rate = 44100;

// KAG sound effects may use RIFF PCM as well as Vorbis.
bool decode_wave_pcm(const std::vector<uint8_t>& raw, OggPcm& out) {
    if (raw.size() < 12 || std::memcmp(raw.data(), "RIFF", 4) ||
        std::memcmp(raw.data() + 8, "WAVE", 4)) return false;
    auto u16 = [](const uint8_t* p) { return unsigned(p[0]) | (unsigned(p[1]) << 8); };
    auto u32 = [&](const uint8_t* p) { return uint32_t(u16(p)) | (uint32_t(u16(p + 2)) << 16); };
    unsigned channels = 0, rate = 0, bits = 0;
    const uint8_t* data = nullptr;
    size_t bytes = 0;
    for (size_t at = 12; at + 8 <= raw.size();) {
        const uint8_t* tag = raw.data() + at;
        size_t len = u32(tag + 4);
        at += 8;
        if (len > raw.size() - at) return false;
        if (!std::memcmp(tag, "fmt ", 4)) {
            if (len < 16 || u16(tag + 8) != 1) return false;
            channels = u16(tag + 10);
            rate = u32(tag + 12);
            bits = u16(tag + 22);
        } else if (!std::memcmp(tag, "data", 4) && !data) {
            data = tag + 8;
            bytes = len;
        }
        at += len;
        if (at < raw.size()) at += len & 1;
    }
    if (!data || channels < 1 || channels > 2 || rate < 1 || rate > 384000 ||
        (bits != 8 && bits != 16)) return false;
    const size_t stride = bits / 8;
    const size_t samples = bytes / (stride * channels) * channels;
    if (!samples) return false;
    out.pcm.resize(samples);
    for (size_t i = 0; i < samples; ++i) {
        int s = bits == 8 ? (int(data[i]) - 128) * 256 : int(u16(data + i * stride));
        out.pcm[i] = static_cast<int16_t>(s < 32768 ? s : s - 65536);
    }
    out.sample_rate = rate;
    out.channels = channels;
    return true;
}

}  // namespace

void KrkrHost::wave_status(const std::shared_ptr<Object>& owner, const char* status) {
    if (prop_str(owner, "_wave_status") == status) return;
    set_prop(owner.get(), "_wave_status", S(status));
    fire_event(owner, "onStatusChanged", {S(status)});
}

void KrkrHost::mix_audio(unsigned elapsed_ms, AudioChunk& audio) {
    const unsigned scaled = elapsed_ms * krkr_audio_rate + audio_remainder_;
    const unsigned frames = scaled / 1000;
    audio_remainder_ = scaled % 1000;
    std::vector<int64_t> mix;
    struct Event { std::shared_ptr<Object> owner; const char* method; std::vector<Value> args; };
    std::vector<Event> events;
    auto stop = [&](WaveBuffer& wave, const std::shared_ptr<Object>& owner) {
        wave.playing = false;
        wave.cursor = 0;
        if (prop_str(owner, "_wave_status") != "stop") {
            set_prop(owner.get(), "_wave_status", S("stop"));
            events.push_back({owner, "onStatusChanged", {S("stop")}});
        }
    };
    const auto volume = [](const auto& owner, const char* key) {
        return std::clamp(prop_num(owner, key, 100000), 0.0, 100000.0);
    };
    for (auto it = wave_buffers_.begin(); it != wave_buffers_.end();) {
        auto owner = it->second.owner.lock();
        if (!owner) { it = wave_buffers_.erase(it); continue; }
        auto& wave = (it++)->second;
        if (wave.fading && now_ms_ >= wave.fade_start) {
            const uint64_t span = wave.fade_end - wave.fade_start;
            const uint64_t dt = std::min(now_ms_ - wave.fade_start, span);
            const int v = span ? wave.fade_from + int(int64_t(wave.fade_to - wave.fade_from) * int64_t(dt) / int64_t(span))
                               : wave.fade_to;
            set_prop(owner.get(), "_wave_volume", I(v));
            if (dt == span) {
                wave.fading = false;
                if (wave.fade_action == WaveBuffer::FadeAction::Stop) stop(wave, owner);
                if (wave.fade_action == WaveBuffer::FadeAction::Pause) set_prop(owner.get(), "paused", I(1));
                events.push_back({owner, "onFadeCompleted", {}});
            }
        }
        if (!wave.playing || prop_num(owner, "paused", 0) != 0) continue;
        const size_t count = wave.pcm.frames();
        if (!count) { stop(wave, owner); continue; }
        const bool loop = prop_num(owner, "looping", 0) != 0;
        const double gain = volume(owner, "_wave_volume") * volume(owner, "volume2") / 1e10;
        const double pan = std::clamp(prop_num(owner, "pan", 0), -100000.0, 100000.0) / 100000.0;
        const double left = gain * (1.0 - std::max(0.0, pan));
        const double right = gain * (1.0 + std::min(0.0, pan));
        const size_t channels = static_cast<size_t>(wave.pcm.channels);
        const uint64_t end = uint64_t(count) * krkr_audio_rate;
        if (mix.empty()) mix.assign(size_t(frames) * 2, 0);
        for (unsigned i = 0; i < frames; ++i) {
            if (wave.cursor >= end) {
                if (!loop) { stop(wave, owner); break; }
                wave.cursor %= end;
            }
            const size_t pos = size_t(wave.cursor / krkr_audio_rate);
            const size_t next = pos + 1 < count ? pos + 1 : (loop ? 0 : pos);
            const double fraction = (wave.cursor % krkr_audio_rate) / double(krkr_audio_rate);
            auto sample = [&](size_t c) {
                const int a = wave.pcm.pcm[pos * channels + c];
                const int b = wave.pcm.pcm[next * channels + c];
                return a + (b - a) * fraction;
            };
            mix[i * 2] += static_cast<int64_t>(sample(0) * left);
            mix[i * 2 + 1] += static_cast<int64_t>(sample(channels - 1) * right);
            wave.cursor += wave.pcm.sample_rate;
        }
    }
    // Script callbacks may open/close buffers; do not call them during iteration.
    for (auto& ev : events) fire_event(ev.owner, ev.method, std::move(ev.args));
    if (!mix.empty()) {
        audio.sample_rate = krkr_audio_rate;
        audio.channels = 2;
        audio.pcm.resize(mix.size());
        std::transform(mix.begin(), mix.end(), audio.pcm.begin(), [](int64_t sample) {
            return static_cast<int16_t>(std::clamp<int64_t>(sample, -32768, 32767));
        });
    }
}

// ============================================================ 宿主生命周期

KrkrHost::KrkrHost() {
    vm_.userdata = this;
}

KrkrHost::~KrkrHost() { shutdown(); }

void KrkrHost::log_line(const std::string& s) {
    logs_.push_back(s);
    if (logs_.size() > 2000) logs_.erase(logs_.begin(), logs_.begin() + 500);
}

std::string KrkrHost::log_text() const {
    std::string out;
    for (auto& l : logs_) {
        out += l;
        out += "\n";
    }
    return out;
}

bool KrkrHost::decode_image(const uint8_t* data, size_t size, Image& out, std::string* err) {
    if (size >= 8 && data[0] == 0x89 && data[1] == 'P' && data[2] == 'N' && data[3] == 'G')
        return png_decode(data, size, out, err);
    if (is_webp(data, size)) return webp_decode(data, size, out, err);
    if (size >= 2 && data[0] == 0xFF && data[1] == 0xD8) return jpeg_decode(data, size, out, err);
    if (err) *err = "unknown image format";
    return false;
}

bool KrkrHost::init(const std::string& root, const std::vector<std::pair<std::string, Xp3Archive*>>& packs,
                    std::string* err) {
    root_ = root;
    mounts_.clear();
    for (auto& p : packs) mounts_.push_back(Mount{p.first, p.second});
    auto_paths_.clear();
    register_constants();
    register_natives();
    started_ = true;
    if (err) err->clear();
    return true;
}

// ============================================================ 存储（XP3 + 松散文件 + autoPath）

std::string KrkrHost::resolve_loose(const std::string& rel) const {
    std::string p = root_ + "/" + rel;
    uint64_t sz = 0;
    if (file_size_utf8(p, sz)) return p;
    return "";
}

namespace {
struct StorageLoc {
    bool found = false;
    bool loose = false;
    std::string path;
    Xp3Archive* arc = nullptr;
    int entry = -1;
};
}  // namespace

static void split_storage(const std::string& raw, std::string& arc, std::string& inner, bool& has_arc) {
    std::string n = norm_slashes(raw);
    size_t gt = n.find('>');
    if (gt != std::string::npos) {
        has_arc = true;
        arc = n.substr(0, gt);
        inner = n.substr(gt + 1);
    } else {
        has_arc = false;
        arc.clear();
        inner = n;
    }
}

// 省略扩展名时的候选名（KiriKiri 存储搜索会自动补常见扩展名）
static std::vector<std::string> storage_candidates(const std::string& inner) {
    std::vector<std::string> out{inner};
    size_t sl = inner.find_last_of("/\\");
    size_t dot = inner.find_last_of('.');
    bool has_ext = dot != std::string::npos && (sl == std::string::npos || dot > sl);
    if (!has_ext && !inner.empty()) {
        for (const char* ext : {".png", ".jpg", ".jpeg", ".webp", ".bmp", ".tlg", ".gif", ".asd", ".ma"})
            out.push_back(inner + ext);
    }
    return out;
}

bool KrkrHost::read_storage(const std::string& raw, std::vector<uint8_t>& out) {
    std::string arc, inner;
    bool has_arc = false;
    split_storage(raw, arc, inner, has_arc);
    if (has_arc) {
        std::string abase = basename_of(arc);
        for (const auto& cand_inner : storage_candidates(inner)) {
            for (auto it = mounts_.rbegin(); it != mounts_.rend(); ++it) {
                if (to_lower(basename_of(it->rel)) == to_lower(abase)) {
                    int idx = it->arc->find(cand_inner);
                    if (idx >= 0) return it->arc->read((size_t)idx, out, nullptr);
                }
            }
        }
        return false;
    }
    auto cands = storage_candidates(inner);
    // Exact storage names (including root-level localization patches) take precedence
    // over fallback autoPath directories.
    for (const auto& ci : cands) {
        std::string lp = resolve_loose(ci);
        if (!lp.empty() && read_file_utf8(lp, out)) return true;
        for (auto mit = mounts_.rbegin(); mit != mounts_.rend(); ++mit) {
            int idx = mit->arc->find(ci);
            if (idx >= 0) return mit->arc->read((size_t)idx, out, nullptr);
        }
    }
    // Then search KiriKiri autoPath directories (newest first).
    for (auto it = auto_paths_.rbegin(); it != auto_paths_.rend(); ++it) {
        std::string aarc, apref;
        bool ahas = false;
        split_storage(*it, aarc, apref, ahas);
        std::string prefix = apref;
        if (!prefix.empty() && prefix.back() != '/') prefix += '/';
        for (const auto& ci : cands) {
            std::string cand = prefix + ci;
            if (ahas) {
                std::string abase = basename_of(aarc);
                for (auto mit = mounts_.rbegin(); mit != mounts_.rend(); ++mit) {
                    if (to_lower(basename_of(mit->rel)) == to_lower(abase)) {
                        int idx = mit->arc->find(cand);
                        if (idx >= 0) return mit->arc->read((size_t)idx, out, nullptr);
                    }
                }
            } else {
                std::string lp = resolve_loose(cand);
                if (!lp.empty() && read_file_utf8(lp, out)) return true;
                for (auto mit = mounts_.rbegin(); mit != mounts_.rend(); ++mit) {
                    int idx = mit->arc->find(cand);
                    if (idx >= 0) return mit->arc->read((size_t)idx, out, nullptr);
                }
            }
        }
    }
    return false;
}

bool KrkrHost::storage_exists(const std::string& name) {
    std::string arc, inner;
    bool has_arc = false;
    split_storage(name, arc, inner, has_arc);
    if (has_arc) {
        std::string abase = basename_of(arc);
        for (const auto& ci : storage_candidates(inner)) {
            for (auto it = mounts_.rbegin(); it != mounts_.rend(); ++it) {
                if (to_lower(basename_of(it->rel)) == to_lower(abase)) {
                    if (it->arc->find(ci) >= 0) return true;
                }
            }
        }
        return false;
    }
    auto cands = storage_candidates(inner);
    for (const auto& ci : cands) {
        if (!resolve_loose(ci).empty()) return true;
        for (auto mit = mounts_.rbegin(); mit != mounts_.rend(); ++mit)
            if (mit->arc->find(ci) >= 0) return true;
    }
    for (auto it = auto_paths_.rbegin(); it != auto_paths_.rend(); ++it) {
        std::string aarc, apref;
        bool ahas = false;
        split_storage(*it, aarc, apref, ahas);
        std::string prefix = apref;
        if (!prefix.empty() && prefix.back() != '/') prefix += '/';
        for (const auto& ci : cands) {
            std::string cand = prefix + ci;
            if (ahas) {
                std::string abase = basename_of(aarc);
                for (auto mit = mounts_.rbegin(); mit != mounts_.rend(); ++mit) {
                    if (to_lower(basename_of(mit->rel)) == to_lower(abase)) {
                        if (mit->arc->find(cand) >= 0) return true;
                    }
                }
            } else {
                if (!resolve_loose(cand).empty()) return true;
                for (auto mit = mounts_.rbegin(); mit != mounts_.rend(); ++mit)
                    if (mit->arc->find(cand) >= 0) return true;
            }
        }
    }
    return false;
}

// ============================================================ 常量与原生对象

void KrkrHost::register_constants() {
    // 与 KiriKiri2 的 TJS2 初始化常量表一致（见 krkr2 cpp/core/script/ScriptMgnIntf.cpp）
    // tTVPLayerType / tTVPBlendOperationMode
    vm_.set_global("ltBinder", I(0));
    vm_.set_global("ltCoverRect", I(1));
    vm_.set_global("ltOpaque", I(1));
    vm_.set_global("ltTransparent", I(2));
    vm_.set_global("ltAlpha", I(2));
    vm_.set_global("ltAdditive", I(3));
    vm_.set_global("ltSubtractive", I(4));
    vm_.set_global("ltMultiplicative", I(5));
    vm_.set_global("ltEffect", I(6));
    vm_.set_global("ltFilter", I(7));
    vm_.set_global("ltDodge", I(8));
    vm_.set_global("ltDarken", I(9));
    vm_.set_global("ltLighten", I(10));
    vm_.set_global("ltScreen", I(11));
    vm_.set_global("ltAddAlpha", I(12));
    static const char* kLtPs[] = {"ltPsNormal",     "ltPsAdditive",   "ltPsSubtractive", "ltPsMultiplicative",
                                  "ltPsScreen",     "ltPsOverlay",    "ltPsHardLight",   "ltPsSoftLight",
                                  "ltPsColorDodge", "ltPsColorDodge5", "ltPsColorBurn",  "ltPsLighten",
                                  "ltPsDarken",     "ltPsDifference", "ltPsDifference5", "ltPsExclusion"};
    for (int i = 0; i < (int)(sizeof(kLtPs) / sizeof(kLtPs[0])); ++i) vm_.set_global(kLtPs[i], I(13 + i));
    vm_.set_global("omAdditive", I(3));
    vm_.set_global("omSubtractive", I(4));
    vm_.set_global("omMultiplicative", I(5));
    vm_.set_global("omDodge", I(8));
    vm_.set_global("omDarken", I(9));
    vm_.set_global("omLighten", I(10));
    vm_.set_global("omScreen", I(11));
    vm_.set_global("omAddAlpha", I(12));
    vm_.set_global("omOpaque", I(1));
    vm_.set_global("omAlpha", I(2));
    vm_.set_global("omAuto", I(128));
    // tTVPDrawFace
    vm_.set_global("dfBoth", I(0));
    vm_.set_global("dfAlpha", I(0));
    vm_.set_global("dfMain", I(1));
    vm_.set_global("dfOpaque", I(1));
    vm_.set_global("dfMask", I(2));
    vm_.set_global("dfProvince", I(3));
    vm_.set_global("dfAddAlpha", I(4));
    vm_.set_global("dfAuto", I(128));
    // tTVPHitType
    vm_.set_global("htMask", I(0));
    vm_.set_global("htProvince", I(1));
    // 字体选择标志
    vm_.set_global("fsfFixedPitch", I(1));
    vm_.set_global("fsfSameCharSet", I(2));
    vm_.set_global("fsfNoVertical", I(4));
    vm_.set_global("fsfTrueTypeOnly", I(8));
    vm_.set_global("fsfIgnoreSymbol", I(0x10));
    vm_.set_global("fsfUseFontFace", I(0x100));
    // 字体/绘制常量（KAG 兼容保留）
    vm_.set_global("ftAuto", I(0));
    vm_.set_global("ftBitmap", I(1));
    vm_.set_global("ftOutline", I(2));
    vm_.set_global("ftShadow", I(3));
    vm_.set_global("ftPath", I(4));
    vm_.set_global("dtLeft", I(0));
    vm_.set_global("dtCenter", I(1));
    vm_.set_global("dtRight", I(2));
    vm_.set_global("dtTop", I(0));
    vm_.set_global("dtMiddle", I(1));
    vm_.set_global("dtBottom", I(2));
    vm_.set_global("stOpaque", I(0));
    vm_.set_global("stAlpha", I(1));
    vm_.set_global("mbLeft", I(0));
    vm_.set_global("mbRight", I(1));
    vm_.set_global("mbMiddle", I(2));
    vm_.set_global("mbX1", I(3));
    vm_.set_global("mbX2", I(4));
    vm_.set_global("mbShift", I(16));
    vm_.set_global("mbCtrl", I(32));
    vm_.set_global("mbAlt", I(64));
    // KAGParser / AsyncTrigger 常量
    vm_.set_global("tkdlNone", I(0));
    vm_.set_global("tkdlSimple", I(1));
    vm_.set_global("tkdlVerbose", I(2));
    vm_.set_global("atmNormal", I(0));
    vm_.set_global("atmExclusive", I(1));
    vm_.set_global("atmAtIdle", I(2));
    // WindowEx 窗口样式常量（WindowResizable 等插件用）
    vm_.set_global("bsNone", I(0));
    vm_.set_global("bsSingle", I(1));
    vm_.set_global("bsSizeable", I(2));
    vm_.set_global("bsDialog", I(3));
    vm_.set_global("bsToolWindow", I(4));
    vm_.set_global("bsSizeToolWin", I(5));
    vm_.set_global("swHide", I(0));
    vm_.set_global("swShowNormal", I(1));
    vm_.set_global("swShowMinimized", I(2));
    vm_.set_global("swShowMaximized", I(3));
    vm_.set_global("VK_LBUTTON", I(1));
    vm_.set_global("VK_RBUTTON", I(2));
    vm_.set_global("VK_RETURN", I(13));
    vm_.set_global("VK_ESCAPE", I(27));
    vm_.set_global("VK_SPACE", I(32));
    vm_.set_global("VK_LEFT", I(37));
    vm_.set_global("VK_UP", I(38));
    vm_.set_global("VK_RIGHT", I(39));
    vm_.set_global("VK_DOWN", I(40));
    vm_.set_global("VK_CONTROL", I(17));
    vm_.set_global("VK_SHIFT", I(16));
    for (int i = 0; i < 26; ++i) {
        char name[8] = {'V', 'K', '_', char('A' + i), 0};
        vm_.set_global(name, I(0x41 + i));
    }
    for (int i = 0; i < 12; ++i) {
        std::string name = "VK_F" + std::to_string(i + 1);
        vm_.set_global(name, I(0x70 + i));
    }
}

// 事件回调：obj 的 name 属性若为 TJS 函数则调用（需沿类继承链查找，KAGLayer 子类的事件都在类上）
void KrkrHost::fire_event(const std::shared_ptr<Object>& obj, const std::string& name, std::vector<Value> args) {
    if (!obj) return;
    Value fn = vm_.get_property(Value::object(obj), name);
    if (!(fn.isObj() && fn.o->func)) return;
    try {
        vm_.call(fn.o->func, Value::object(obj), std::move(args));
    } catch (tjs2::ThrowSignal& ts) {
        std::string msg = ts.v.asString();
        if (ts.v.isObj()) {
            bool found = false;
            Value m;
            if (vm_.get_property(ts.v, "message").isVoid()) {
                // ignore
            } else {
                msg = vm_.get_property(ts.v, "message").asString();
            }
        }
        log_line("uncaught exception in event " + name + ": " + msg);
    }
}

// ============================================================ 原生类注册

void KrkrHost::register_natives() {
    // ---------------- Debug ----------------
    auto debug_obj = vm_.make_object("Debug");
    vm_.define_native_method(debug_obj, "message", [](Vm& v, const Value&, std::vector<Value>& a) {
        host_of(v)->log_line(a.empty() ? "" : a[0].asString());
        return Value::void_();
    });
    vm_.define_native_method(debug_obj, "notice", [](Vm& v, const Value&, std::vector<Value>& a) {
        host_of(v)->log_line(a.empty() ? "" : a[0].asString());
        return Value::void_();
    });
    vm_.define_native_method(debug_obj, "console", [](Vm& v, const Value&, std::vector<Value>& a) {
        host_of(v)->log_line(a.empty() ? "" : a[0].asString());
        return Value::void_();
    });
    vm_.define_native_method(debug_obj, "logAsError", [](Vm& v, const Value&, std::vector<Value>&) {
        return Value::void_();
    });
    auto dbg_ctrl = vm_.make_object("DebugController");
    vm_.define_native_method(dbg_ctrl, "visible", [](Vm& v, const Value&, std::vector<Value>&) { return Value::void_(); });
    set_prop(debug_obj.get(), "controller", Value::object(dbg_ctrl));
    vm_.set_global("Debug", Value::object(debug_obj));

    // ---------------- System ----------------
    auto sys_obj = vm_.make_object("System");
    vm_.define_native_method(sys_obj, "getTickCount", [](Vm& v, const Value&, std::vector<Value>&) {
        return Value::integer((int64_t)host_of(v)->now_ms_);
    });
    vm_.define_native_method(sys_obj, "getArgument", [](Vm& v, const Value&, std::vector<Value>& a) {
        if (a.empty()) return Value::void_();
        auto* h = host_of(v);
        const std::string name = a[0].asString();
        for (const auto& arg : h->cmdline_args_) {
            if (arg == name) return Value::str("yes");
            if (arg.size() > name.size() && arg.compare(0, name.size(), name) == 0 && arg[name.size()] == '=')
                return Value::str(arg.substr(name.size() + 1));
        }
        return Value::void_();
    });
    vm_.define_native_method(sys_obj, "setArgument", [](Vm& v, const Value&, std::vector<Value>& a) {
        if (a.size() < 2) return Value::void_();
        auto* h = host_of(v);
        const std::string name = a[0].asString(), val = a[1].asString();
        for (auto& arg : h->cmdline_args_) {
            if (arg == name || (arg.size() > name.size() && arg.compare(0, name.size(), name) == 0 && arg[name.size()] == '=')) {
                arg = name + "=" + val;
                return Value::void_();
            }
        }
        h->cmdline_args_.push_back(name + "=" + val);
        return Value::void_();
    });
    vm_.define_native_method(sys_obj, "inform", [](Vm& v, const Value&, std::vector<Value>& a) {
        host_of(v)->log_line("[inform] " + (a.empty() ? "" : a[0].asString()));
        return Value::void_();
    });
    vm_.define_native_method(sys_obj, "exit", [](Vm& v, const Value&, std::vector<Value>&) {
        auto* h = host_of(v);
        if (h->relaunch_pending_) {
            // startup.tjs 的标准模式：shellExecute(自身, 新参数) + System.exit() 表示“带参数重启自身”。
            // 模拟器无法真正重开进程：保留当前进程继续运行，新参数已在 shellExecute 时生效。
            h->relaunch_pending_ = false;
            h->log_line("[krkr] System.exit suppressed (relaunch with args)");
            return Value::void_();
        }
        h->log_line("[krkr] System.exit at://n" + v.stack_trace());
        h->exited_ = true;
        return Value::void_();
    });
    vm_.define_native_method(sys_obj, "createAppLock", [](Vm& v, const Value&, std::vector<Value>&) {
        return Value::integer(1);
    });
    vm_.define_native_method(sys_obj, "createUUID", [](Vm& v, const Value&, std::vector<Value>&) {
        static int n = 0;
        char buf[64];
        std::snprintf(buf, sizeof buf, "00000000-0000-0000-0000-%012d", ++n);
        return Value::str(buf);
    });
    vm_.define_native_method(sys_obj, "getKeyState", [](Vm& v, const Value&, std::vector<Value>& a) {
        int k = a.empty() ? 0 : (int)a[0].asInt();
        auto it = host_of(v)->key_state_.find(k);
        return Value::integer(it != host_of(v)->key_state_.end() && it->second ? 1 : 0);
    });
    vm_.define_native_method(sys_obj, "addContinuousHandler", [](Vm& v, const Value&, std::vector<Value>& a) {
        auto* h = host_of(v);
        if (!a.empty() && a[0].isObj() && a[0].o->func) {
            h->continuous_handlers_.push_back(a[0]);
            return Value::integer(h->next_handler_id_++);
        }
        return Value::integer(0);
    });
    vm_.define_native_method(sys_obj, "removeContinuousHandler", [](Vm& v, const Value&, std::vector<Value>& a) {
        auto* h = host_of(v);
        int id = a.empty() ? 0 : (int)a[0].asInt();
        (void)id;
        return Value::void_();
    });
    vm_.define_native_method(sys_obj, "shellExecute", [](Vm& v, const Value&, std::vector<Value>& a) {
        auto* h = host_of(v);
        if (a.size() >= 2) {
            // 解析参数字符串（空白分隔，支持单/双引号）
            const std::string params = a[1].asString();
            std::string cur;
            char quote = 0;
            auto flush = [&]() {
                if (!cur.empty()) {
                    h->cmdline_args_.push_back(cur);
                    cur.clear();
                }
            };
            for (char c : params) {
                if (quote) {
                    if (c == quote) quote = 0;
                    else cur.push_back(c);
                } else if (c == '"' || c == '\'') {
                    quote = c;
                } else if (c == ' ' || c == '\t') {
                    flush();
                } else {
                    cur.push_back(c);
                }
            }
            flush();
            h->relaunch_pending_ = true;
            h->log_line("[krkr] shellExecute: " + params);
            return Value::integer(1);
        }
        return Value::integer(0);
    });
    vm_.define_native_method(sys_obj, "inputString", [](Vm& v, const Value&, std::vector<Value>&) { return Value::str(""); });
    // windowEx 插件 API：显示器信息（单显示器 1280×720 近似；矩形与显示器不相交返回 void）
    vm_.define_native_method(sys_obj, "getMonitorInfo", [](Vm& v, const Value&, std::vector<Value>& a) {
        auto* h = host_of(v);
        int mw = h->win_w_ > 0 ? h->win_w_ : 1280, mh = h->win_h_ > 0 ? h->win_h_ : 720;
        if (a.size() >= 5) {
            double x = a[1].asReal(), y = a[2].asReal(), w = a[3].asReal(), hh = a[4].asReal();
            if (x + w < 0 || y + hh < 0 || x > mw || y > mh) return Value::void_();
        }
        auto d = v.make_dict();
        set_prop(d.get(), "left", I(0));
        set_prop(d.get(), "top", I(0));
        set_prop(d.get(), "width", I(mw));
        set_prop(d.get(), "height", I(mh));
        set_prop(d.get(), "right", I(mw));
        set_prop(d.get(), "bottom", I(mh));
        set_prop(d.get(), "primary", I(1));
        set_prop(d.get(), "deviceName", S("DISPLAY1"));
        return Value::object(d);
    });
    set_prop(sys_obj.get(), "exePath", S(root_ + "/"));
    set_prop(sys_obj.get(), "exeName", S("krkr.exe"));
    set_prop(sys_obj.get(), "title", S("VGEmu KiriKiri"));
    set_prop(sys_obj.get(), "versionString", S("2.32.2.426"));
    set_prop(sys_obj.get(), "platformName", S("iOS"));
    set_prop(sys_obj.get(), "osName", S("iOS"));
    set_prop(sys_obj.get(), "appDataPath", S(root_ + "/"));
    set_prop(sys_obj.get(), "personalPath", S(root_ + "/"));
    set_prop(sys_obj.get(), "dataPath", S(root_ + "/"));
    set_prop(sys_obj.get(), "screenWidth", I(1280));
    set_prop(sys_obj.get(), "screenHeight", I(720));
    set_prop(sys_obj.get(), "desktopWidth", I(1280));
    set_prop(sys_obj.get(), "desktopHeight", I(720));
    set_prop(sys_obj.get(), "desktopLeft", I(0));
    set_prop(sys_obj.get(), "desktopTop", I(0));
    set_prop(sys_obj.get(), "eventDisabled", I(0));
    set_prop(sys_obj.get(), "exceptionHandler", Value::void_());
    set_prop(sys_obj.get(), "graphicCacheLimit", I(64 * 1024 * 1024));
    vm_.set_global("System", Value::object(sys_obj));

    // ---------------- Storages ----------------
    auto st_obj = vm_.make_object("Storages");
    vm_.define_native_method(st_obj, "addAutoPath", [](Vm& v, const Value&, std::vector<Value>& a) {
        if (!a.empty()) host_of(v)->auto_paths_.push_back(norm_slashes(a[0].asString()));
        return Value::void_();
    });
    vm_.define_native_method(st_obj, "isExistentStorage", [](Vm& v, const Value&, std::vector<Value>& a) {
        if (a.empty()) return Value::integer(0);
        return Value::integer(host_of(v)->storage_exists(a[0].asString()) ? 1 : 0);
    });
    vm_.define_native_method(st_obj, "getLocalName", [](Vm& v, const Value&, std::vector<Value>& a) {
        if (a.empty()) return Value::str("");
        std::string n = norm_slashes(a[0].asString());
        size_t gt = n.find('>');
        if (gt != std::string::npos) n = n.substr(gt + 1);
        return Value::str(basename_of(n));
    });
    vm_.define_native_method(st_obj, "extractStorageName", [](Vm& v, const Value&, std::vector<Value>& a) {
        if (a.empty()) return Value::str("");
        std::string n = norm_slashes(a[0].asString());
        size_t p = n.find_last_of('/');
        return Value::str(p == std::string::npos ? n : n.substr(p + 1));
    });
    vm_.define_native_method(st_obj, "extractStoragePath", [](Vm& v, const Value&, std::vector<Value>& a) {
        if (a.empty()) return Value::str("");
        std::string n = norm_slashes(a[0].asString());
        size_t p = n.find_last_of('/');
        return Value::str(p == std::string::npos ? "" : n.substr(0, p + 1));
    });
    vm_.define_native_method(st_obj, "extractFileName", [](Vm& v, const Value&, std::vector<Value>& a) {
        if (a.empty()) return Value::str("");
        std::string n = norm_slashes(a[0].asString());
        size_t p = n.find_last_of('/');
        return Value::str(p == std::string::npos ? n : n.substr(p + 1));
    });
    vm_.define_native_method(st_obj, "chopStorageExt", [](Vm& v, const Value&, std::vector<Value>& a) {
        if (a.empty()) return Value::str("");
        std::string n = norm_slashes(a[0].asString());
        size_t dot = n.find_last_of('.');
        size_t sl = n.find_last_of('/');
        if (dot != std::string::npos && (sl == std::string::npos || dot > sl)) n = n.substr(0, dot);
        return Value::str(n);
    });
    vm_.define_native_method(st_obj, "getPlacedPath", [](Vm& v, const Value&, std::vector<Value>& a) {
        if (a.empty()) return Value::str("");
        std::string n = a[0].asString();
        return host_of(v)->storage_exists(n) ? Value::str(n) : Value::str("");
    });
    vm_.define_native_method(st_obj, "selectFile", [](Vm& v, const Value&, std::vector<Value>&) { return Value::str(""); });
    vm_.define_native_method(st_obj, "searchCD", [](Vm& v, const Value&, std::vector<Value>&) { return Value::void_(); });
    vm_.set_global("Storages", Value::object(st_obj));

    // ---------------- Scripts ----------------
    auto scr_obj = vm_.make_object("Scripts");
    vm_.define_native_method(scr_obj, "execStorage", [](Vm& v, const Value&, std::vector<Value>& a) {
        auto* h = host_of(v);
        if (a.empty()) return Value::void_();
        std::string name = a[0].asString();
        std::vector<uint8_t> raw;
        if (!h->read_storage(name, raw)) {
            v.raise("Scripts.execStorage: storage not found: " + name);
            return Value::void_();
        }
        std::string src = tjs2::decode_script_text(raw);
        return v.eval_script(src, name);
    });
    vm_.define_native_method(scr_obj, "evalStorage", [](Vm& v, const Value&, std::vector<Value>& a) {
        auto* h = host_of(v);
        if (a.empty()) return Value::void_();
        std::string name = a[0].asString();
        std::vector<uint8_t> raw;
        if (!h->read_storage(name, raw)) {
            v.raise("Scripts.evalStorage: storage not found: " + name);
            return Value::void_();
        }
        std::string src = tjs2::decode_script_text(raw);
        return v.eval_script(src, name);
    });
    vm_.define_native_method(scr_obj, "exec", [](Vm& v, const Value&, std::vector<Value>& a) {
        if (a.empty()) return Value::void_();
        return v.eval_script(a[0].asString(), "<exec>");
    });
    vm_.define_native_method(scr_obj, "eval", [](Vm& v, const Value&, std::vector<Value>& a) {
        if (a.empty()) return Value::void_();
        return v.eval_script(a[0].asString(), "<eval>");
    });
    vm_.define_native_method(scr_obj, "dump", [](Vm& v, const Value&, std::vector<Value>&) { return Value::void_(); });
    vm_.set_global("Scripts", Value::object(scr_obj));

    // ---------------- Plugins ----------------
    auto plg_obj = vm_.make_object("Plugins");
    vm_.define_native_method(plg_obj, "link", [](Vm& v, const Value&, std::vector<Value>& a) {
        // 内建/可选插件：krmovie/wuvorbis 等直接返回已链接
        return Value::integer(1);
    });
    vm_.define_native_method(plg_obj, "getList", [](Vm& v, const Value&, std::vector<Value>& a) {
        return Value::object(v.make_array());
    });
    vm_.define_native_method(plg_obj, "unlink", [](Vm& v, const Value&, std::vector<Value>& a) { return Value::integer(1); });
    vm_.define_native_method(plg_obj, "getModuleInfo", [](Vm& v, const Value&, std::vector<Value>& a) {
        return Value::object(v.make_dict());
    });
    vm_.set_global("Plugins", Value::object(plg_obj));

    // ---------------- Clipboard / Pad ----------------
    auto clip = vm_.make_object("Clipboard");
    vm_.define_native_method(clip, "asText", [](Vm& v, const Value&, std::vector<Value>&) { return Value::str(""); });
    vm_.define_native_method(clip, "hasFormat", [](Vm& v, const Value&, std::vector<Value>&) { return Value::integer(0); });
    vm_.set_global("Clipboard", Value::object(clip));
    auto pad = vm_.make_object("Pad");
    vm_.set_global("Pad", Value::object(pad));

    // ---------------- Timer / AsyncTrigger ----------------
    auto timer_cls = vm_.define_native_class("Timer", [](Vm& v, const Value& tv, std::vector<Value>& a) {
        auto* h = host_of(v);
        int id = h->next_timer_id_++;
        // Timer(action, actionOwner)：action 为函数或方法名字符串
        set_prop(tv.o.get(), "interval", I(1000));
        set_prop(tv.o.get(), "action", a.size() > 0 ? a[0] : Value::void_());
        set_prop(tv.o.get(), "actionOwner", a.size() > 1 ? a[1] : Value::void_());
        set_prop(tv.o.get(), "enabled", I(0));
        set_prop(tv.o.get(), "oneShot", I(0));
        set_prop(tv.o.get(), "mode", I(0));
        set_prop(tv.o.get(), "cached", I(0));
        set_prop(tv.o.get(), "_id", I(id));
        h->timers_.push_back(tv);
        return Value::void_();
    });
    vm_.define_native_method(timer_cls, "setInterval", [](Vm& v, const Value& tv, std::vector<Value>& a) {
        if (!a.empty()) set_prop(tv.o.get(), "interval", a[0]);
        return Value::void_();
    });
    vm_.define_native_method(timer_cls, "setEnabled", [](Vm& v, const Value& tv, std::vector<Value>& a) {
        set_prop(tv.o.get(), "enabled", I(!a.empty() && a[0].truthy() ? 1 : 0));
        return Value::void_();
    });
    vm_.define_native_method(timer_cls, "start", [](Vm& v, const Value& tv, std::vector<Value>& a) {
        set_prop(tv.o.get(), "enabled", I(1));
        return Value::void_();
    });
    vm_.define_native_method(timer_cls, "stop", [](Vm& v, const Value& tv, std::vector<Value>& a) {
        set_prop(tv.o.get(), "enabled", I(0));
        return Value::void_();
    });
    vm_.set_global("Timer", Value::object(timer_cls));

    auto trig_cls = vm_.define_native_class("AsyncTrigger", [](Vm& v, const Value& tv, std::vector<Value>& a) {
        auto* h = host_of(v);
        set_prop(tv.o.get(), "action", a.size() > 0 ? a[0] : Value::void_());
        set_prop(tv.o.get(), "actionOwner", a.size() > 1 ? a[1] : Value::void_());
        set_prop(tv.o.get(), "enabled", I(1));
        set_prop(tv.o.get(), "mode", I(0));
        set_prop(tv.o.get(), "cached", I(0));
        h->async_triggers_.push_back(tv);
        return Value::void_();
    });
    vm_.define_native_method(trig_cls, "trigger", [](Vm& v, const Value& tv, std::vector<Value>& a) {
        auto* h = host_of(v);
        // 不在此处同步调用：排入下一帧派发（Conductor.startProcess(false) 依赖异步语义）
        h->pending_async_.push_back(tv);
        return Value::void_();
    });
    vm_.define_native_method(trig_cls, "cancel", [](Vm& v, const Value& tv, std::vector<Value>& a) {
        auto* h = host_of(v);
        h->pending_async_.erase(
            std::remove_if(h->pending_async_.begin(), h->pending_async_.end(),
                           [&](const Value& x) { return x.o && tv.o && x.o.get() == tv.o.get(); }),
            h->pending_async_.end());
        return Value::void_();
    });
    vm_.set_global("AsyncTrigger", Value::object(trig_cls));

    // ---------------- 基础图形类：Bitmap / Layer / Window ----------------
    // 这些类较复杂，放到 register_graphics() 里（同文件下方定义）
    register_graphics_natives();
}

// （图形/音频/KAGParser 等原生类实现在 krkr_natives.inc）
#include "krkr_natives.inc"

}  // namespace vgemu
