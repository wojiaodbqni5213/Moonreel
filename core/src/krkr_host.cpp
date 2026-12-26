// VGEmu core — KiriKiri (krkr) 运行时宿主实现
#include "vgemu/krkr_host.h"
#include "vgemu/kag_parser.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "vgemu/fsutil.h"
#include "vgemu/zip.h"  // is_valid_utf8
#include "vgemu/jpeg.h"
#include "vgemu/png.h"
#include "vgemu/webp.h"
#include "opus_multistream.h"  // libopus 1.3.1 解码子集（third_party/opus，BSD-3-Clause）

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

#include "krkr_tlg.inc"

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

Value prop_val(const std::shared_ptr<Object>& o, const char* name) {
    if (!o) return Value::void_();
    auto it = o->props.find(name);
    return it != o->props.end() ? it->second.value : Value::void_();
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

// Ogg Opus（RFC 7845）：部分 KiriKiri 2 游戏（如《冥契のルペルカリア》）的 BGM/语音为 Opus 编码。
// 自写 Ogg 页/包拆包器 + libopus 1.3.1（BSD-3-Clause，core/third_party/opus 仅解码子集，定点构建）。
// 输出 48 kHz 交错 int16 PCM；按 granule position - pre_skip 截断，支持头部 output_gain。
bool decode_ogg_opus(const uint8_t* data, size_t size, OggPcm& out) {
    out = OggPcm{};
    if (!data || size < 27) return false;
    struct Packet {
        std::vector<uint8_t> data;
        uint64_t granule = ~0ull;
    };
    std::vector<Packet> packets;
    std::vector<uint8_t> current;
    uint32_t serial = 0;
    bool have_serial = false;
    size_t pos = 0;
    while (pos + 27 <= size) {
        if (std::memcmp(data + pos, "OggS", 4) != 0) {
            // 重新同步到下一个 OggS 页
            size_t q = pos + 1;
            while (q + 4 <= size && std::memcmp(data + q, "OggS", 4) != 0) ++q;
            if (q + 27 > size) break;
            pos = q;
        }
        const uint8_t* h = data + pos;
        if (h[4] != 0) return false;  // 仅支持 Ogg 版本 0
        const uint8_t htype = h[5];
        uint64_t granule = 0;
        for (int i = 0; i < 8; ++i) granule |= uint64_t(h[6 + i]) << (8 * i);
        const uint32_t ser = uint32_t(h[14]) | (uint32_t(h[15]) << 8) | (uint32_t(h[16]) << 16) | (uint32_t(h[17]) << 24);
        const uint8_t nseg = h[26];
        const size_t seg_table = pos + 27;
        if (seg_table + nseg > size) break;
        size_t body = seg_table + nseg, body_len = 0;
        for (uint8_t i = 0; i < nseg; ++i) body_len += h[27 + i];
        if (body + body_len > size) break;  // 截断页：忽略尾部
        if (!have_serial) { serial = ser; have_serial = true; }
        if (ser == serial) {
            if (!(htype & 0x01)) current.clear();
            size_t p = body;
            for (uint8_t i = 0; i < nseg; ++i) {
                const size_t l = h[27 + i];
                current.insert(current.end(), data + p, data + p + l);
                p += l;
                if (l < 255) {
                    Packet pk;
                    pk.data.swap(current);
                    current.clear();
                    if (i + 1 == nseg) pk.granule = granule;  // 页 granule 属于本页最后一个完成的包
                    packets.push_back(std::move(pk));
                }
            }
        }
        pos = body + body_len;
    }
    if (packets.size() < 2 || packets[0].data.size() < 19 ||
        std::memcmp(packets[0].data.data(), "OpusHead", 8) != 0)
        return false;
    const uint8_t* head = packets[0].data.data();
    const int channels = head[9];
    const int pre_skip = int(head[10]) | (int(head[11]) << 8);
    const int16_t gain_q8 = int16_t(uint16_t(head[16]) | (uint16_t(head[17]) << 8));
    const int family = head[18];
    if (channels < 1 || channels > 2) return false;
    int streams = 1, coupled = channels - 1;
    unsigned char mapping[8] = {0, 1, 0, 0, 0, 0, 0, 0};
    if (family != 0) {
        if (packets[0].data.size() < size_t(21 + channels)) return false;
        streams = head[19];
        coupled = head[20];
        if (streams < 1 || coupled < 0 || coupled > streams) return false;
        for (int i = 0; i < channels; ++i) mapping[i] = head[21 + i];
    }
    int err = 0;
    OpusMSDecoder* dec = opus_multistream_decoder_create(48000, channels, streams, coupled, mapping, &err);
    if (!dec || err != OPUS_OK) {
        if (dec) opus_multistream_decoder_destroy(dec);
        return false;
    }
    if (gain_q8 != 0) opus_multistream_decoder_ctl(dec, OPUS_SET_GAIN(int(gain_q8)));
    std::vector<opus_int16> frame_buf(size_t(5760) * (size_t)channels);
    std::vector<int16_t> pcm;
    uint64_t last_granule = ~0ull;
    bool any_ok = false;
    for (size_t i = 1; i < packets.size(); ++i) {
        const auto& pk = packets[i];
        if (pk.data.size() >= 8 && std::memcmp(pk.data.data(), "OpusTags", 8) == 0) continue;
        if (pk.data.empty() || pk.data.size() > 8 * 1024 * 1275) continue;
        const int got = opus_multistream_decode(dec, pk.data.data(), (opus_int32)pk.data.size(), frame_buf.data(), 5760, 0);
        if (got < 0) continue;
        if (pk.granule != ~0ull) last_granule = pk.granule;
        if (got > 0) {
            pcm.insert(pcm.end(), frame_buf.begin(), frame_buf.begin() + size_t(got) * (size_t)channels);
            any_ok = true;
        }
    }
    opus_multistream_decoder_destroy(dec);
    if (!any_ok) return false;
    const size_t decoded = pcm.size() / (size_t)channels;
    const size_t start = std::min<size_t>((size_t)pre_skip, decoded);
    size_t play = decoded - start;
    if (last_granule != ~0ull) {
        const int64_t want = int64_t(last_granule) - pre_skip;
        if (want >= 0 && uint64_t(want) < play) play = size_t(want);
    }
    if (play == 0) return false;
    if (start) std::memmove(pcm.data(), pcm.data() + start * (size_t)channels, play * (size_t)channels * sizeof(int16_t));
    pcm.resize(play * (size_t)channels);
    out.sample_rate = 48000;
    out.channels = channels;
    out.pcm = std::move(pcm);
    return true;
}

// 首个 Ogg 页的包负载是否以 "OpusHead" 开头（区分 Ogg Opus 与 Ogg Vorbis）
bool ogg_first_packet_is_opus(const std::vector<uint8_t>& d) {
    if (d.size() < 28 || std::memcmp(d.data(), "OggS", 4) != 0) return false;
    const size_t nseg = d[26];
    if (nseg == 0) return false;
    const size_t body = 27 + nseg;
    if (body + 8 > d.size()) return false;
    return std::memcmp(d.data() + body, "OpusHead", 8) == 0;
}

}  // namespace

void KrkrHost::wave_status(const std::shared_ptr<Object>& owner, const char* status) {
    if (prop_str(owner, "_wave_status") == status) return;
    set_prop(owner.get(), "_wave_status", S(status));
    fire_event(owner, "onStatusChanged", {S(status)});
    // KiriKiri ActionNotify：把状态变化也派发给构造时传入的 owner.action(ev)（如 AttentionVoice）。
    Value ao = vm_.get_property(Value::object(owner), "_vg_action_owner");
    if (ao.isObj() && ao.o && ao.o != owner) {
        Value act = vm_.get_property(ao, "action");
        if (act.isObj() && act.o->func) {
            auto ev = vm_.make_dict();
            auto put = [&](const char* k, Value v) { ev->dict[k] = v; ev->dict_order.push_back(k); };
            put("type", S("onStatusChanged"));
            put("status", S(status));
            put("target", Value::object(owner));
            try {
                vm_.call_method(ao, "action", {Value::object(ev)});
            } catch (tjs2::ThrowSignal& ts) {
                log_line("sound action(ev) exception: " + ts.v.asString());
            }
        }
    }
}

void KrkrHost::mix_audio(unsigned elapsed_ms, AudioChunk& audio) {
    const auto perf_t0 = std::chrono::steady_clock::now();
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
    for (auto& ev : events) {
        std::string method = ev.method ? ev.method : "";
        Value arg0 = ev.args.empty() ? Value::void_() : ev.args[0];
        fire_event(ev.owner, method, ev.args);
        if (method == "onStatusChanged" && arg0.t == tjs2::VT::String) {
            Value ao = vm_.get_property(Value::object(ev.owner), "_vg_action_owner");
            if (ao.isObj() && ao.o && ao.o != ev.owner) {
                Value act = vm_.get_property(ao, "action");
                if (act.isObj() && act.o->func) {
                    auto evd = vm_.make_dict();
                    evd->dict["type"] = S("onStatusChanged");
                    evd->dict_order.push_back("type");
                    evd->dict["status"] = arg0;
                    evd->dict_order.push_back("status");
                    evd->dict["target"] = Value::object(ev.owner);
                    evd->dict_order.push_back("target");
                    try {
                        vm_.call_method(ao, "action", {Value::object(evd)});
                    } catch (tjs2::ThrowSignal& ts) {
                        log_line("sound action(ev) exception: " + ts.v.asString());
                    }
                }
            }
        }
    }
    if (!mix.empty()) {
        audio.sample_rate = krkr_audio_rate;
        audio.channels = 2;
        audio.pcm.resize(mix.size());
        // R12-03 诊断（env VG_TRACE_CLIP；未设时零额外开销/零输出）：统计混音限幅情况——
        // under/over = 限幅实际生效的样本数（原始 int64 和超出 int16 范围），at_min/at_max = 恰好落在 -32768/+32767 的样本数。
        if (std::getenv("VG_TRACE_CLIP")) {
            struct ClipStats {
                unsigned long long n = 0, under = 0, over = 0, at_min = 0, at_max = 0, knee = 0;
                long long raw_min = 0, raw_max = 0;
            };
            static ClipStats cs;
            static bool cs_reg = []() {
                std::atexit([]() {
                    std::fprintf(stderr,
                                 "[clip] samples=%llu under=%llu over=%llu at_min=%llu at_max=%llu knee=%llu raw_min=%lld raw_max=%lld\n",
                                 cs.n, cs.under, cs.over, cs.at_min, cs.at_max, cs.knee, cs.raw_min, cs.raw_max);
                });
                return true;
            }();
            (void)cs_reg;
            unsigned long long u0 = cs.under, o0 = cs.over;
            for (int64_t raw : mix) {
                ++cs.n;
                if (raw < cs.raw_min) cs.raw_min = raw;
                if (raw > cs.raw_max) cs.raw_max = raw;
                if (raw < -32768) ++cs.under;
                else if (raw > 32767) ++cs.over;
                else if (raw == -32768) ++cs.at_min;
                else if (raw == 32767) ++cs.at_max;
                if (raw > 32000 || raw < -32000) ++cs.knee;
            }
            if ((cs.under != u0 || cs.over != o0) && cs.under + cs.over <= 16)
                log_line("[clip.event] t_ms=" + std::to_string((unsigned long long)now_ms_) + " under=" +
                         std::to_string(cs.under) + " over=" + std::to_string(cs.over) + " raw_min=" +
                         std::to_string(cs.raw_min) + " raw_max=" + std::to_string(cs.raw_max));
        }
        std::transform(mix.begin(), mix.end(), audio.pcm.begin(), [](int64_t sample) {
            // R12-03 抗削波：|sum| <= 32000 保持原值（献神/星相町实测原始峰 30017/25888 完全不受影响）；
            // 超过 32000 的极峰用 tanh 软拐点压入 (32000, 32767)，不再硬截断。
            // 甘神同机 R10/R12 复现：7,675,518 样本中 2 个负峰原始和 -33018（硬截断为 -32768 → audio_peak=32768）。
            constexpr double kKnee = 32000.0;
            constexpr double kHead = 767.0;  // 32767 - 32000
            if (sample > 32000) {
                return static_cast<int16_t>(kKnee + kHead * std::tanh(((double)sample - kKnee) / kHead));
            }
            if (sample < -32000) {
                return static_cast<int16_t>(-(kKnee + kHead * std::tanh((-(double)sample - kKnee) / kHead)));
            }
            return static_cast<int16_t>(sample);
        });
    }
    perf_mix_ns_ += (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now() - perf_t0)
                        .count();
}

// ============================================================ 图层转场（异步 beginTransition）

void KrkrHost::complete_transition(PendingTransition pt) {
    auto self = pt.self_layer.lock();
    auto src = pt.src_layer.lock();
    const bool have_layers = self && src && self != src && self->tjs;
    if (std::getenv("VG_TRACE_KAG_TAGS"))
        std::fprintf(stderr, "[layer] transition complete self=%d src=%d have_layers=%d with_children=%d method=%s\n",
                     self ? self->id : -1, src ? src->id : -1, (int)have_layers, (int)pt.with_children, pt.method.c_str());
    if (have_layers) exchange_layers(self, src, pt.with_children);
    if (pt.self_obj.isObj() && self && self->tjs) {
        Value m = vm_.get_property(pt.self_obj, "onTransitionCompleted");
        if (std::getenv("VG_TRACE_KAG_TAGS"))
            std::fprintf(stderr, "[layer] onTransitionCompleted callable=%d\n", (int)(m.isObj() && (m.o->func || m.o->native)));
        if (m.isObj() && (m.o->func || m.o->native)) {
            try {
                vm_.call_method(pt.self_obj, "onTransitionCompleted", {pt.self_obj, pt.src_obj});
            } catch (tjs2::ThrowSignal& ts) {
                std::string msg = ts.v.asString();
                if (ts.v.isObj()) {
                    Value mm = vm_.get_property(ts.v, "message");
                    if (!mm.isVoid()) msg = mm.asString();
                }
                log_line("onTransitionCompleted exception: " + msg);
            } catch (const std::exception& ex) {
                log_line(std::string("onTransitionCompleted exception: ") + ex.what());
            }
        }
    }
}

void KrkrHost::process_transitions() {
    if (pending_transitions_.empty()) return;
    std::vector<PendingTransition> due, keep;
    due.reserve(pending_transitions_.size());
    for (auto& p : pending_transitions_) {
        if (p.end_ms <= now_ms_) due.push_back(std::move(p));
        else keep.push_back(std::move(p));
    }
    pending_transitions_ = std::move(keep);
    for (auto& p : due) {
        try {
            complete_transition(std::move(p));
        } catch (const std::exception& ex) {
            log_line(std::string("transition completion exception: ") + ex.what());
        } catch (...) {
            log_line("transition completion exception");
        }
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
    if (size >= 12 && data[0] == 'T' && data[1] == 'L' && data[2] == 'G') {
        std::string terr;
        if (tlg_detail::tlg_decode(data, size, out, &terr)) return true;
        if (err) *err = "TLG: " + terr;
        return false;
    }
    if (std::getenv("VG_TRACE_IMG")) {
        std::fprintf(stderr, "[img] unknown format size=%zu head=", size);
        for (size_t i = 0; i < size && i < 24; ++i) std::fprintf(stderr, "%02x", data[i]);
        std::fprintf(stderr, "\n");
    }
    if (err) *err = "unknown image format";
    return false;
}

// ============================================================ 旧式 XP3 内容加密（Xor / HashCrypt / CxEncryption）

namespace {

// CxEncryption 程序生成器：逐操作与 GARbro.CxProgram（x86 字节码解释器）对照。
struct CxBuilder {
    const KrkrPackCipher* c = nullptr;
    uint32_t seed = 0;
    std::vector<uint32_t> code;
    int len = 0;
    uint32_t rnd() {
        uint32_t s = seed;
        seed = 1103515245u * s + 12345u;
        return seed ^ (s << 16) ^ (s >> 16);
    }
    bool nop(int n) { if (len + n > 0x80) return false; len += n; return true; }
    bool emit(uint32_t op, int l = 1) { if (len + l > 0x80) return false; len += l; code.push_back(op); return true; }
    bool u32(uint32_t v) { if (len + 4 > 0x80) return false; len += 4; code.push_back(v); return true; }
    bool rndu() { return u32(rnd()); }
    enum : uint32_t {
        _NOP = 0, RETN, MOV_EDI_ARG, PUSH_EBX, POP_EBX, PUSH_ECX, POP_ECX, MOV_EAX_EBX, MOV_EBX_EAX, MOV_ECX_EBX,
        MOV_EAX_CONTROL_BLOCK, MOV_EAX_EDI, MOV_EAX_INDIRECT, ADD_EAX_EBX, SUB_EAX_EBX, IMUL_EAX_EBX, AND_ECX_0F,
        SHR_EBX_1, SHL_EAX_1, SHR_EAX_CL, SHL_EAX_CL, OR_EAX_EBX, NOT_EAX, NEG_EAX, DEC_EAX, INC_EAX,
        _IMMED = 0x100, MOV_EAX_IMMED, AND_EBX_IMMED, AND_EAX_IMMED, XOR_EAX_IMMED, ADD_EAX_IMMED, SUB_EAX_IMMED,
    };
    bool prolog() {
        switch (c->prolog[rnd() % 3]) {
            case 2: return nop(5) && emit(MOV_EAX_IMMED, 2) && u32(rnd() & 0x3ff) && emit(MOV_EAX_INDIRECT, 0);
            case 1: return emit(MOV_EAX_EDI, 2);
            default: return emit(MOV_EAX_IMMED) && rndu();
        }
    }
    bool even() {
        switch (c->even[rnd() & 7]) {
            case 0: return emit(NOT_EAX, 2);
            case 1: return emit(DEC_EAX);
            case 2: return emit(NEG_EAX, 2);
            case 3: return emit(INC_EAX);
            case 4: return nop(5) && emit(AND_EAX_IMMED) && u32(0x3ff) && emit(MOV_EAX_INDIRECT, 3);
            case 5: return emit(PUSH_EBX) && emit(MOV_EBX_EAX, 2) && emit(AND_EBX_IMMED, 2) && u32(0xaaaaaaaa) &&
                           emit(AND_EAX_IMMED) && u32(0x55555555) && emit(SHR_EBX_1, 2) && emit(SHL_EAX_1, 2) &&
                           emit(OR_EAX_EBX, 2) && emit(POP_EBX);
            case 6: return emit(XOR_EAX_IMMED) && rndu();
            default: {
                bool rc = (rnd() & 1) ? emit(ADD_EAX_IMMED) : emit(SUB_EAX_IMMED);
                return rc && rndu();
            }
        }
    }
    bool odd() {
        switch (c->odd[rnd() % 6]) {
            case 0: return emit(PUSH_ECX) && emit(MOV_ECX_EBX, 2) && emit(AND_ECX_0F, 3) && emit(SHR_EAX_CL, 2) && emit(POP_ECX);
            case 1: return emit(PUSH_ECX) && emit(MOV_ECX_EBX, 2) && emit(AND_ECX_0F, 3) && emit(SHL_EAX_CL, 2) && emit(POP_ECX);
            case 2: return emit(ADD_EAX_EBX, 2);
            case 3: return emit(NEG_EAX, 2) && emit(ADD_EAX_EBX, 2);
            case 4: return emit(IMUL_EAX_EBX, 3);
            default: return emit(SUB_EAX_EBX, 2);
        }
    }
    bool body2(int stage) {
        if (stage == 1) return prolog();
        bool rc = (rnd() & 1) ? body(stage - 1) : body2(stage - 1);
        return rc && even();
    }
    bool body(int stage) {
        if (stage == 1) return prolog();
        if (!emit(PUSH_EBX)) return false;
        bool rc = (rnd() & 1) ? body(stage - 1) : body2(stage - 1);
        if (!rc) return false;
        if (!emit(MOV_EBX_EAX, 2)) return false;
        rc = (rnd() & 1) ? body(stage - 1) : body2(stage - 1);
        if (!rc) return false;
        return odd() && emit(POP_EBX);
    }
    bool generate(uint32_t sd) {
        seed = sd;
        for (int stage = 5; stage > 0; --stage) {
            code.clear();
            len = 0;
            if (nop(5) && emit(MOV_EDI_ARG, 4) && body(stage) && nop(5) && emit(RETN)) return true;
        }
        return false;
    }
};

uint32_t cx_execute(const std::vector<uint32_t>& code, uint32_t hash, const std::vector<uint32_t>& cb) {
    uint32_t eax = 0, ebx = 0, ecx = 0, edi = 0, im = 0;
    uint32_t st[64];
    int sp = 0;
    for (size_t i = 0; i < code.size(); ++i) {
        uint32_t b = code[i];
        if (b & 0x100) im = code[++i];
        switch (b) {
            case CxBuilder::_NOP: case CxBuilder::_IMMED: break;
            case CxBuilder::MOV_EDI_ARG: edi = hash; break;
            case CxBuilder::PUSH_EBX: st[sp++] = ebx; break;
            case CxBuilder::POP_EBX: ebx = st[--sp]; break;
            case CxBuilder::PUSH_ECX: st[sp++] = ecx; break;
            case CxBuilder::POP_ECX: ecx = st[--sp]; break;
            case CxBuilder::MOV_EBX_EAX: ebx = eax; break;
            case CxBuilder::MOV_EAX_EDI: eax = edi; break;
            case CxBuilder::MOV_ECX_EBX: ecx = ebx; break;
            case CxBuilder::MOV_EAX_EBX: eax = ebx; break;
            case CxBuilder::AND_ECX_0F: ecx &= 0xf; break;
            case CxBuilder::SHR_EBX_1: ebx >>= 1; break;
            case CxBuilder::SHL_EAX_1: eax <<= 1; break;
            case CxBuilder::SHR_EAX_CL: eax >>= (ecx & 31); break;
            case CxBuilder::SHL_EAX_CL: eax <<= (ecx & 31); break;
            case CxBuilder::OR_EAX_EBX: eax |= ebx; break;
            case CxBuilder::NOT_EAX: eax = ~eax; break;
            case CxBuilder::NEG_EAX: eax = -eax; break;
            case CxBuilder::DEC_EAX: eax--; break;
            case CxBuilder::INC_EAX: eax++; break;
            case CxBuilder::ADD_EAX_EBX: eax += ebx; break;
            case CxBuilder::SUB_EAX_EBX: eax -= ebx; break;
            case CxBuilder::IMUL_EAX_EBX: eax *= ebx; break;
            case CxBuilder::ADD_EAX_IMMED: eax += im; break;
            case CxBuilder::SUB_EAX_IMMED: eax -= im; break;
            case CxBuilder::AND_EBX_IMMED: ebx &= im; break;
            case CxBuilder::AND_EAX_IMMED: eax &= im; break;
            case CxBuilder::XOR_EAX_IMMED: eax ^= im; break;
            case CxBuilder::MOV_EAX_IMMED: eax = im; break;
            case CxBuilder::MOV_EAX_INDIRECT:
                if (cb.empty()) return 0;
                eax = ~cb[eax & 1023];
                break;
            case CxBuilder::RETN: return eax;
            default: return 0;
        }
    }
    return 0;
}

void cx_xcode(KrkrPackCipher& c, uint32_t hash, uint32_t& r1, uint32_t& r2) {
    uint32_t seed = hash & 0x7f;
    auto it = c.program_cache.find(seed);
    if (it == c.program_cache.end()) {
        CxBuilder b;
        b.c = &c;
        std::vector<uint32_t> code;
        if (b.generate(seed)) code = b.code;
        it = c.program_cache.emplace(seed, std::move(code)).first;
    }
    uint32_t hs = hash >> 7;
    r1 = cx_execute(it->second, hs, c.control_block);
    r2 = cx_execute(it->second, ~hs, c.control_block);
}

void cx_decode_region(KrkrPackCipher& c, uint32_t hash, uint8_t* buf, size_t start, size_t end) {
    if (end <= start) return;
    uint32_t r1 = 0, r2 = 0;
    cx_xcode(c, hash, r1, r2);
    uint32_t k1 = r2 >> 16, k2 = r2 & 0xffff, k3 = r1 & 0xff;
    if (k1 == k2) k2 += 1;
    if (k3 == 0) k3 = 1;
    // 完整 CxEncryption：主字节 XOR + 两个位置单字节扰动（例如 ButtonLayer.tjs 的 k1=3071 必须修正，否则 getter 行乱码）。
    if (k2 >= start && k2 < end) buf[k2] ^= (uint8_t)(r1 >> 16);
    if (k1 >= start && k1 < end) buf[k1] ^= (uint8_t)(r1 >> 8);
    for (size_t i = start; i < end; ++i) buf[i] ^= (uint8_t)k3;
}

// ============================================================ TJS2 文本预处理器（KiriKiri @set/@if/@endif）
struct TjsPreprocEval {
    const std::string& s;
    size_t p = 0;
    const std::map<std::string, double>& vars;
    void ws() { while (p < s.size() && (s[p] == ' ' || s[p] == '\t' || s[p] == '\r')) ++p; }
    bool eat(const char* op) {
        ws();
        size_t n = std::strlen(op);
        if (s.compare(p, n, op) == 0) { p += n; return true; }
        return false;
    }
    double primary() {
        ws();
        if (p >= s.size()) return 0;
        char c = s[p];
        if (c == '(') { ++p; double v = expr(); if (!eat(")")) {} return v; }
        if (c == '!') { ++p; return primary() == 0 ? 1 : 0; }
        if (c == '~') { ++p; return (double)~(int)primary(); }
        if (c == '-') { ++p; return -primary(); }
        if (c == '+') { ++p; return primary(); }
        if (c >= '0' && c <= '9') {
            char* endp = nullptr;
            double v = std::strtod(s.c_str() + p, &endp);
            if (endp && endp > s.c_str() + p) { p = (size_t)(endp - s.c_str()); return v; }
        }
        if (std::isalpha((unsigned char)c) || c == '_') {
            size_t b = p;
            while (p < s.size() && (std::isalnum((unsigned char)s[p]) || s[p] == '_')) ++p;
            std::string id = s.substr(b, p - b);
            ws();
            if (p < s.size() && s[p] == '(') {
                ++p;
                double arg = 0;
                if (id == "defined") {
                    ws(); size_t nb = p;
                    while (p < s.size() && (std::isalnum((unsigned char)s[p]) || s[p] == '_')) ++p;
                    std::string nm = s.substr(nb, p - nb);
                    bool has = vars.count(nm) != 0;
                    ws(); if (p < s.size() && s[p] == ')') ++p;
                    return has ? 1 : 0;
                }
                arg = expr();
                ws(); if (p < s.size() && s[p] == ')') ++p;
                (void)arg;
                return 0;
            }
            if (id == "true") return 1;
            if (id == "false") return 0;
            auto it = vars.find(id);
            return it == vars.end() ? 0 : it->second;
        }
        return 0;
    }
    double mul() {
        double v = primary();
        for (;;) {
            if (eat("*")) v *= primary();
            else if (eat("/")) { double d = primary(); v = d != 0 ? v / d : 0; }
            else if (eat("%")) { int d = (int)primary(); v = d != 0 ? (double)((int)v % d) : 0; }
            else break;
        }
        return v;
    }
    double add() {
        double v = mul();
        for (;;) {
            ws();
            if (p < s.size() && s[p] == '+') { ++p; v += mul(); }
            else if (p < s.size() && s[p] == '-') { ++p; v -= mul(); }
            else break;
        }
        return v;
    }
    double rel() {
        double v = add();
        for (;;) {
            ws();
            if (s.compare(p, 2, "<=") == 0) { p += 2; v = v <= add(); }
            else if (s.compare(p, 2, ">=") == 0) { p += 2; v = v >= add(); }
            else if (p < s.size() && s[p] == '<') { ++p; v = v < add(); }
            else if (p < s.size() && s[p] == '>') { ++p; v = v > add(); }
            else break;
        }
        return v;
    }
    double eq() {
        double v = rel();
        for (;;) {
            ws();
            if (s.compare(p, 2, "==") == 0) { p += 2; v = v == rel(); }
            else if (s.compare(p, 2, "!=") == 0) { p += 2; v = v != rel(); }
            else break;
        }
        return v;
    }
    double band() {
        double v = eq();
        for (;;) {
            ws();
            if (p < s.size() && s[p] == '&' && s.compare(p, 2, "&&") != 0) { ++p; v = (double)((int)v & (int)band()); }
            else break;
        }
        return v;
    }
    double bxor() {
        double v = band();
        for (;;) {
            ws();
            if (p < s.size() && s[p] == '^') { ++p; v = (double)((int)v ^ (int)bxor()); }
            else break;
        }
        return v;
    }
    double bor() {
        double v = bxor();
        for (;;) {
            ws();
            if (p < s.size() && s[p] == '|' && s.compare(p, 2, "||") != 0) { ++p; v = (double)((int)v | (int)bor()); }
            else break;
        }
        return v;
    }
    double land() {
        double v = bor() != 0 ? 1 : 0;
        for (;;) {
            ws();
            if (s.compare(p, 2, "&&") == 0) { p += 2; bool r = bor() != 0; v = (v != 0 && r) ? 1 : 0; }
            else break;
        }
        return v;
    }
    double expr() {
        double v = land() != 0 ? 1 : 0;
        for (;;) {
            ws();
            if (s.compare(p, 2, "||") == 0) { p += 2; bool r = land() != 0; v = (v != 0 || r) ? 1 : 0; }
            else break;
        }
        return v;
    }
};

// 将典型的 `变量.load(路径)` / `变量.save(路径)` 改写为宿主补全的全局函数调用（TJS2 内置 Array 表尚缺这两个方法）。
std::string krkr_rewrite_array_calls(const std::string& line) {
    std::string out;
    size_t i = 0;
    size_t n = line.size();
    while (i < n) {
        char c = line[i];
        if (c == '"' || c == '\'') {
            char q = c;
            out.push_back(c);
            ++i;
            while (i < n) {
                out.push_back(line[i]);
                if (line[i] == '\\' && i + 1 < n) { out.push_back(line[i + 1]); i += 2; continue; }
                if (line[i] == q) { ++i; break; }
                ++i;
            }
            continue;
        }
        if (std::isalpha((unsigned char)c) || c == '_' || c == '$') {
            size_t b = i;
            while (i < n && (std::isalnum((unsigned char)line[i]) || line[i] == '_' || line[i] == '$')) ++i;
            std::string id = line.substr(b, i - b);
            bool member = !out.empty() && (out.back() == '.' || out.back() == '$' || std::isalnum((unsigned char)out.back()) || out.back() == '_');
            size_t j = i;
            while (j < n && (line[j] == ' ' || line[j] == '\t')) ++j;
            bool rewritten = false;
            if (!member && j < n && line[j] == '.') {
                for (const char* meth : {"load", "save"}) {
                    size_t ml = std::strlen(meth);
                    if (line.compare(j + 1, ml, meth) == 0) {
                        size_t k = j + 1 + ml;
                        while (k < n && (line[k] == ' ' || line[k] == '\t')) ++k;
                        if (k < n && line[k] == '(') {
                            out += std::string("__vg_array_") + meth + "(" + id + ", ";
                            i = k + 1;
                            rewritten = true;
                            break;
                        }
                    }
                }
            }
            if (!rewritten) out += id;
            continue;
        }
        out.push_back(c);
        ++i;
    }
    return out;
}

// TJS2 嵌套类 `class X extends Layer{}` 写在父类体内的 `extends Layer` 需显式走 global：
// 父类上下文里 `Layer` 会先解析到继承链上同名构造器函数而不是类对象（原生类 Layer/Sprite）。
std::string krkr_rewrite_extends(const std::string& line) {
    size_t cl = line.find("class ");
    size_t p = line.find("extends ", cl == std::string::npos ? 0 : cl);
    if (p == std::string::npos || cl == std::string::npos) return line;
    std::string out = line.substr(0, p + 8);
    size_t i = p + 8;
    size_t n = line.size();
    bool expect_base = true;
    while (i < n) {
        if (expect_base) {
            while (i < n && (line[i] == ' ' || line[i] == '\t')) { out.push_back(line[i]); ++i; }
            if (i < n && (std::isalpha((unsigned char)line[i]) || line[i] == '_')) {
                size_t b = i;
                while (i < n && (std::isalnum((unsigned char)line[i]) || line[i] == '_')) ++i;
                std::string id = line.substr(b, i - b);
                // 点号成员（global.X / obj.x）保持原样；简单标识符显式走 global，避免父类体上下文解析到继承链同名构造器
                if (i < n && line[i] == '.') { out += id; }
                else out += "global." + id;
                expect_base = false;
                continue;
            }
            expect_base = false;
        }
        if (line[i] == ',') expect_base = true;
        out.push_back(line[i]);
        ++i;
    }
    return out;
}

// TJS2 `&obj.member = value`（忽略访问器的直接属性写入）左侧的 & 暂不被解析器当作合法左值；
// 对语句起始的 `&ident.member = ...` 去掉前缀 &（宿主对象上直接赋值等价）。
std::string krkr_rewrite_amp_lvalue(const std::string& line) {
    size_t i = 0;
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
    if (i >= line.size() || line[i] != '&') return line;
    size_t j = i + 1;
    if (j >= line.size() || !(std::isalpha((unsigned char)line[j]) || line[j] == '_' || line[j] == '$')) return line;
    while (j < line.size() && (std::isalnum((unsigned char)line[j]) || line[j] == '_' || line[j] == '$' || line[j] == '.')) ++j;
    size_t k = j;
    while (k < line.size() && (line[k] == ' ' || line[k] == '\t')) ++k;
    if (k < line.size() && line[k] == '=' && !(k + 1 < line.size() && line[k + 1] == '='))
        return line.substr(0, i) + line.substr(i + 1);
    return line;
}

std::string krkr_preprocess_tjs(const std::string& src, std::map<std::string, double>& vars) {
    struct Frame { bool parent, taken, active; };
    std::vector<Frame> st;
    auto active = [&]() { return st.empty() ? true : st.back().active; };
    auto eval = [&](const std::string& e) -> bool {
        TjsPreprocEval ev{e, 0, vars};
        return ev.expr() != 0;
    };
    auto paren_inner = [](const std::string& e) -> std::string {
        size_t a = e.find('('), b = e.rfind(')');
        if (a == std::string::npos) return std::string();
        return e.substr(a + 1, b == std::string::npos || b <= a ? std::string::npos : b - a - 1);
    };
    auto trim = [](std::string x) {
        size_t a = x.find_first_not_of(" \t\r"), b = x.find_last_not_of(" \t\r");
        return a == std::string::npos ? std::string() : x.substr(a, b - a + 1);
    };
    std::string out;
    out.reserve(src.size());
    bool in_mstr = false;
    size_t pos = 0;
    while (pos < src.size()) {
        size_t nl = src.find('\n', pos);
        bool has_nl = nl != std::string::npos;
        std::string line = src.substr(pos, has_nl ? nl - pos : std::string::npos);
        size_t ws = line.find_first_not_of(" \t\r");
        std::string trimmed = ws == std::string::npos ? std::string() : line.substr(ws);
        bool handled = false;
        if (!trimmed.empty() && trimmed[0] == '@') {
            size_t ne = 1;
            while (ne < trimmed.size() && (std::isalpha((unsigned char)trimmed[ne]) || trimmed[ne] == '_')) ++ne;
            std::string name = trimmed.substr(1, ne - 1);
            std::string rest = trim(trimmed.substr(ne));
            if (name == "if") {
                bool par = active();
                bool c = par && eval(paren_inner(rest));
                if (std::getenv("VG_TRACE_PREPROC"))
                    std::fprintf(stderr, "[preproc] if (%s) par=%d -> %d vars(TRIAL=%g TRIAL2=%g)\n",
                                 paren_inner(rest).c_str(), (int)par, (int)c,
                                 vars.count("__TRIAL__") ? vars["__TRIAL__"] : -999.0,
                                 vars.count("__TRIAL2__") ? vars["__TRIAL2__"] : -999.0);
                st.push_back(Frame{par, c, c});
                handled = true;
            } else if (name == "elsif" || name == "elif") {
                if (!st.empty()) {
                    Frame& f = st.back();
                    bool c = f.parent && !f.taken && eval(paren_inner(rest));
                    f.active = c;
                    if (c) f.taken = true;
                }
                handled = true;
            } else if (name == "else") {
                if (!st.empty()) {
                    Frame& f = st.back();
                    f.active = f.parent && !f.taken;
                    f.taken = true;
                }
                handled = true;
            } else if (name == "endif") {
                if (!st.empty()) st.pop_back();
                handled = true;
            } else if (name == "ignore") {
                st.push_back(Frame{false, true, false});
                handled = true;
            } else if (name == "endignore") {
                if (!st.empty()) st.pop_back();
                handled = true;
            } else if (name == "set") {
                if (active()) {
                    std::string inner = paren_inner(rest);
                    size_t eqp = inner.find('=');
                    std::string lhs = trim(inner);
                    if (eqp != std::string::npos && !(eqp + 1 < inner.size() && inner[eqp + 1] == '=') &&
                        !(eqp > 0 && (inner[eqp - 1] == '=' || inner[eqp - 1] == '!' || inner[eqp - 1] == '<' || inner[eqp - 1] == '>'))) {
                        lhs = trim(inner.substr(0, eqp));
                        std::string rhs = trim(inner.substr(eqp + 1));
                        if (!lhs.empty()) vars[lhs] = eval(rhs) ? 1 : 0;  // 条件表达式结果 0/1
                        // 数值常量/简单算术：直接求值保持原值
                        {
                            TjsPreprocEval ev2{rhs, 0, vars};
                            double v = ev2.expr();
                            vars[lhs] = v;
                        }
                    } else if (!lhs.empty()) {
                        vars[lhs] = 1;
                    }
                    if (std::getenv("VG_TRACE_PREPROC"))
                        std::fprintf(stderr, "[preproc] set (%s) -> %g\n", inner.c_str(), vars.count(lhs) ? vars[lhs] : -999.0);
                }
                handled = true;
            }
        }
        if (handled) {
            if (has_nl) out.push_back('\n');
        } else {
            if (active()) {
                bool skip_line = false;
                // Confirm.tjs 继承 SettingWindowBase，而其在 SystemWindow.tjs 才定义（原脚本加载顺序在其后）：
                // 预加载 SystemWindow.tjs 并跳过原后续重复加载。
                if (line.find("LoadScript(\"Confirm.tjs\")") != std::string::npos)
                    out += "LoadScript(\"SystemWindow.tjs\");\n";
                if (line.find("LoadScript(\"SystemWindow.tjs\")") != std::string::npos) skip_line = true;
                if (!skip_line) {
                    // `\=` 已由 tjs2 词法/语法/求值原生支持（含 `x \= 2 if (cond);` 后缀 if），不再做文本改写。
                    std::string ol = krkr_rewrite_extends(krkr_rewrite_amp_lvalue(krkr_rewrite_array_calls(line)));
                    // Godlike 启动选项小窗（BootSetup.tjs，需交互）在无头验证时跳过，直接显示主窗口并执行 begin.tjs。
                    size_t bp = ol.find("if(CONFIG.bootSettingWindow)");
                    if (bp != std::string::npos) ol.replace(bp, std::strlen("if(CONFIG.bootSettingWindow)"), "if(false)");
                    out += ol;
                }
            }
            if (has_nl) out.push_back('\n');
            if (active()) {
                for (size_t i = 0; i < line.size(); ++i) {
                    if (!in_mstr) {
                        if (line[i] == '@' && i + 1 < line.size() && line[i + 1] == '"') { in_mstr = true; ++i; }
                    } else {
                        if (line[i] == '"' && i + 1 < line.size() && line[i + 1] == '@') { in_mstr = false; ++i; }
                    }
                }
            }
        }
        if (!has_nl) break;
        pos = nl + 1;
    }
    return out;
}

}  // namespace

void KrkrHost::set_pack_cipher(size_t idx, KrkrPackCipher cipher) {
    if (idx < mounts_.size()) mounts_[idx].cipher = std::move(cipher);
}

// ============================================================ EVB（Enigma Virtual Box）只读补丁层

namespace {
std::string evb_norm_key(const std::string& raw) {
    std::string n = norm_slashes(raw);
    while (!n.empty() && n[0] == '/') n.erase(0, 1);
    while (n.size() >= 2 && n[0] == '.' && n[1] == '/') n.erase(0, 2);
    return to_lower(n);
}
}  // namespace

bool KrkrHost::add_evb_patch(const std::string& path, const std::string& rel, std::string* err) {
    std::shared_ptr<EvbArchive> arc = evb_open_shared(path, err);
    if (!arc) return false;
    if (arc->size() == 0) {
        if (err) *err = "EVB container has no file entries";
        return false;
    }
    EvbMount m;
    m.rel = rel;
    m.arc = arc;
    m.entry_reads.assign(arc->size(), 0);
    const size_t mi = evb_mounts_.size();
    for (size_t i = 0; i < arc->size(); ++i) {
        std::string n = norm_slashes(arc->entries()[i].name);
        if (n.empty()) continue;
        evb_index_[evb_norm_key(n)] = {mi, i};
        // EVB 外部补丁把游戏根目录放在 "data/" 虚拟文件夹；data.xp3 内条目无该前缀。
        if (n.size() > 5 && evb_norm_key(n.substr(0, 5)) == "data/") {
            std::string inner = n.substr(5);
            if (!inner.empty()) evb_index_[evb_norm_key(inner)] = {mi, i};
        }
    }
    evb_mounts_.push_back(std::move(m));
    return true;
}

size_t KrkrHost::evb_entry_count() const {
    size_t n = 0;
    for (const auto& m : evb_mounts_) n += m.entry_reads.size();
    return n;
}

bool KrkrHost::evb_lookup(const std::string& name, size_t* mi, size_t* ei) const {
    if (evb_index_.empty() || name.empty()) return false;
    std::string k = evb_norm_key(name);
    auto it = evb_index_.find(k);
    if (it == evb_index_.end() && k.rfind("data/", 0) != 0) it = evb_index_.find("data/" + k);
    if (it == evb_index_.end()) return false;
    if (mi) *mi = it->second.first;
    if (ei) *ei = it->second.second;
    return true;
}

bool KrkrHost::read_evb_entry(size_t mi, size_t ei, std::vector<uint8_t>& out) {
    if (mi >= evb_mounts_.size() || ei >= evb_mounts_[mi].arc->size()) return false;
    std::string err;
    if (!evb_mounts_[mi].arc->read(ei, out, &err)) return false;
    auto& m = evb_mounts_[mi];
    if (m.entry_reads[ei]++ == 0) ++m.hit_entries;
    ++m.hits;
    return true;
}

std::string KrkrHost::evb_audit_text() const {
    if (evb_mounts_.empty()) return {};
    std::string out = "EVB overlay audit (read-only patch container layer, highest priority)\n";
    for (const auto& m : evb_mounts_) {
        out += "Layer evb:" + m.rel + " entries=" + std::to_string(m.entry_reads.size()) +
               " hit_entries=" + std::to_string(m.hit_entries) + " reads=" + std::to_string(m.hits) +
               " unused=" + std::to_string(m.entry_reads.size() - m.hit_entries) + "\n";
        for (size_t i = 0; i < m.entry_reads.size(); ++i) {
            if (m.entry_reads[i])
                out += "  read " + m.arc->entries()[i].name + " x" + std::to_string(m.entry_reads[i]) + "\n";
        }
    }
    return out;
}

bool KrkrHost::decrypt_pack_entry(KrkrPackCipher& cipher, const Xp3Entry& entry, std::vector<uint8_t>& data) {
    if (cipher.kind == KrkrPackCipher::Kind::None || data.empty()) return true;
    if (!entry.encrypted) return true;
    switch (cipher.kind) {
        case KrkrPackCipher::Kind::Xor:
            for (auto& b : data) b ^= cipher.key;
            return true;
        case KrkrPackCipher::Kind::Hash: {
            uint8_t k = (uint8_t)(entry.hash & 0xff);
            for (auto& b : data) b ^= k;
            return true;
        }
        case KrkrPackCipher::Kind::Cx: {
            if (cipher.control_block.size() < 1024) return false;
            uint32_t h = entry.hash;
            size_t bound = (size_t)((h & cipher.mask) + cipher.offset);
            if (bound >= data.size()) {
                cx_decode_region(cipher, h, data.data(), 0, data.size());
            } else {
                cx_decode_region(cipher, h, data.data(), 0, bound);
                cx_decode_region(cipher, h ^ (h >> 16), data.data(), bound, data.size());
            }
            return true;
        }
        default: return true;
    }
}

bool KrkrHost::read_pack_entry(Mount& m, size_t idx, std::vector<uint8_t>& out) {
    if (!m.arc || !m.arc->read(idx, out, nullptr)) return false;
    const auto& entries = m.arc->entries();
    if (idx < entries.size()) decrypt_pack_entry(m.cipher, entries[idx], out);
    if (pack_read_observer_) pack_read_observer_(m.index, idx);
    return true;
}

bool KrkrHost::init(const std::string& root, const std::vector<std::pair<std::string, Xp3Archive*>>& packs,
                    std::string* err) {
    root_ = root;
    // 脚本对 layer.visible 的显式赋值跟踪（命中测试按 krkr2 默认 Visible=false 语义跳过从未赋值的图层）
    vm_.prop_write_hook = [this](tjs2::Object* o, const std::string& name) {
        if (name != "visible" || !o) return;
        auto it = layer_by_obj_.find(o);
        if (it != layer_by_obj_.end())
            if (auto l = it->second.lock()) l->explicit_visible = true;
    };
    mounts_.clear();
    for (size_t i = 0; i < packs.size(); ++i)
        mounts_.push_back(Mount{packs[i].first, packs[i].second, KrkrPackCipher{}, i});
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
    // EVB 补丁容器为最高优先级存储层（只读）；同时支持绝对路径（System.exePath + 相对名）映射到容器内路径。
    auto try_evb = [&](const std::string& nm) -> bool {
        if (evb_index_.empty() || nm.empty()) return false;
        size_t mi = 0, ei = 0;
        if (evb_lookup(nm, &mi, &ei) && read_evb_entry(mi, ei, out)) return true;
        std::string nn = norm_slashes(nm);
        std::string rp = norm_slashes(root_) + "/";
        if (nn.size() > rp.size() && to_lower(nn.substr(0, rp.size())) == to_lower(rp)) {
            if (evb_lookup(nn.substr(rp.size()), &mi, &ei) && read_evb_entry(mi, ei, out)) return true;
        }
        return false;
    };
    if (!raw.empty() && try_evb(raw)) return true;
    // 绝对路径（System.exePath + 文件名 / 松散插件或脚本）：直接按真实文件读取。
    if (!raw.empty() && (raw[0] == '/' || raw.find('>') == std::string::npos) &&
        (raw[0] == '/' || (raw.size() > 2 && raw[1] == ':'))) {
        std::string np = norm_slashes(raw);
        uint64_t sz = 0;
        if (file_size_utf8(np, sz) && read_file_utf8(np, out)) return true;
    }
    split_storage(raw, arc, inner, has_arc);
    if (has_arc) {
        std::string abase = basename_of(arc);
        for (const auto& cand_inner : storage_candidates(inner)) {
            if (try_evb(cand_inner)) return true;
            for (auto it = mounts_.rbegin(); it != mounts_.rend(); ++it) {
                if (to_lower(basename_of(it->rel)) == to_lower(abase)) {
                    int idx = it->arc->find(cand_inner);
                    if (idx >= 0) return read_pack_entry(*it, (size_t)idx, out);
                }
            }
        }
        return false;
    }
    auto cands = storage_candidates(inner);
    // Exact storage names (including root-level localization patches) take precedence
    // over fallback autoPath directories.
    for (const auto& ci : cands) {
        if (try_evb(ci)) return true;
        std::string lp = resolve_loose(ci);
        if (!lp.empty() && read_file_utf8(lp, out)) return true;
        for (auto mit = mounts_.rbegin(); mit != mounts_.rend(); ++mit) {
            int idx = mit->arc->find(ci);
            if (idx >= 0) return read_pack_entry(*mit, (size_t)idx, out);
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
            if (try_evb(cand)) return true;
            if (ahas) {
                std::string abase = basename_of(aarc);
                for (auto mit = mounts_.rbegin(); mit != mounts_.rend(); ++mit) {
                    if (to_lower(basename_of(mit->rel)) == to_lower(abase)) {
                        int idx = mit->arc->find(cand);
                        if (idx >= 0) return read_pack_entry(*mit, (size_t)idx, out);
                    }
                }
            } else {
                std::string lp = resolve_loose(cand);
                if (!lp.empty() && read_file_utf8(lp, out)) return true;
                for (auto mit = mounts_.rbegin(); mit != mounts_.rend(); ++mit) {
                    int idx = mit->arc->find(cand);
                    if (idx >= 0) return read_pack_entry(*mit, (size_t)idx, out);
                }
            }
        }
    }
    return false;
}

bool KrkrHost::storage_exists(const std::string& name) {
    if (name.empty()) return false;
    auto evb_exists = [&](const std::string& nm) -> bool {
        if (evb_index_.empty() || nm.empty()) return false;
        size_t mi = 0, ei = 0;
        if (evb_lookup(nm, &mi, &ei)) return true;
        std::string nn = norm_slashes(nm);
        std::string rp = norm_slashes(root_) + "/";
        if (nn.size() > rp.size() && to_lower(nn.substr(0, rp.size())) == to_lower(rp))
            return evb_lookup(nn.substr(rp.size()), &mi, &ei);
        return false;
    };
    if (!name.empty() && evb_exists(name)) return true;
    if (!name.empty() && name.find('>') == std::string::npos && (name[0] == '/' || (name.size() > 2 && name[1] == ':'))) {
        uint64_t sz = 0;
        if (file_size_utf8(norm_slashes(name), sz)) return true;
    }
    std::string arc, inner;
    bool has_arc = false;
    split_storage(name, arc, inner, has_arc);
    if (has_arc) {
        std::string abase = basename_of(arc);
        for (const auto& ci : storage_candidates(inner)) {
            if (evb_exists(ci)) return true;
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
        if (evb_exists(ci)) return true;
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
            if (evb_exists(cand)) return true;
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
    // tTVPBBStretchType（Layer.affineCopy / stretchCopy 等的插值类型；AffineLayer 默认 stFastLinear|stRefNoClip）
    vm_.set_global("stNearest", I(0));
    vm_.set_global("stFastLinear", I(1));
    vm_.set_global("stLinear", I(2));
    vm_.set_global("stCubic", I(3));
    vm_.set_global("stTypeMask", I(0xf));
    vm_.set_global("stFlagMask", I(0xf0));
    vm_.set_global("stRefNoClip", I(0x10));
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

namespace {

// Scripts.clone：Array/Dictionary 递归深拷贝（其它对象/函数保持引用）
Value krkr_deep_clone(Vm& v, const Value& src, int depth = 0) {
    if (depth > 64 || !src.isObj() || !src.o) return src;
    auto& so = src.o;
    if (so->type_tag == "Array") {
        auto a = v.make_array();
        a->arr.reserve(so->arr.size());
        for (auto& el : so->arr) a->arr.push_back(krkr_deep_clone(v, el, depth + 1));
        return Value::object(a);
    }
    if (so->type_tag == "Dictionary") {
        auto d = v.make_dict();
        for (auto& k : so->dict_order) {
            auto it = so->dict.find(k);
            if (d->dict.find(k) == d->dict.end()) d->dict_order.push_back(k);
            d->dict[k] = it != so->dict.end() ? krkr_deep_clone(v, it->second, depth + 1) : Value::void_();
        }
        for (auto& kv : so->dict) {
            if (std::find(d->dict_order.begin(), d->dict_order.end(), kv.first) != d->dict_order.end()) continue;
            d->dict_order.push_back(kv.first);
            d->dict[kv.first] = krkr_deep_clone(v, kv.second, depth + 1);
        }
        return Value::object(d);
    }
    return src;
}

// Scripts.equalStruct：Array 逐元素 / Dictionary 按键值（顺序无关）的结构相等
bool krkr_equal_struct(const Value& a, const Value& b, int depth = 0) {
    if (depth > 64) return true;
    if (a.t != b.t) {
        if (a.isNum() && b.isNum()) return a.asReal() == b.asReal();
        if ((a.t == tjs2::VT::String || a.t == tjs2::VT::Octet) && (b.t == tjs2::VT::String || b.t == tjs2::VT::Octet)) return a.asString() == b.asString();
        return false;
    }
    switch (a.t) {
        case tjs2::VT::Void: return true;
        case tjs2::VT::Int: return a.i == b.i;
        case tjs2::VT::Real: return a.r == b.r;
        case tjs2::VT::String: case tjs2::VT::Octet: return a.s == b.s;
        case tjs2::VT::Object: break;
    }
    if (!a.o || !b.o) return a.o == b.o;
    if (a.o.get() == b.o.get()) return true;
    auto& ao = a.o;
    auto& bo = b.o;
    if (ao->type_tag == "Array" && bo->type_tag == "Array") {
        if (ao->arr.size() != bo->arr.size()) return false;
        for (size_t i = 0; i < ao->arr.size(); ++i)
            if (!krkr_equal_struct(ao->arr[i], bo->arr[i], depth + 1)) return false;
        return true;
    }
    if (ao->type_tag == "Dictionary" && bo->type_tag == "Dictionary") {
        if (ao->dict.size() != bo->dict.size()) return false;
        for (auto& kv : ao->dict) {
            auto it = bo->dict.find(kv.first);
            if (it == bo->dict.end()) return false;
            if (!krkr_equal_struct(kv.second, it->second, depth + 1)) return false;
        }
        return true;
    }
    return false;
}

// 收集 container 的键（Array: 整数下标；Dictionary: 插入顺序键；其它对象: 成员名）
void krkr_collect_keys(const Value& container, std::vector<Value>& keys) {
    if (!container.isObj() || !container.o) return;
    auto& o = container.o;
    if (o->type_tag == "Array") {
        for (size_t i = 0; i < o->arr.size(); ++i) keys.push_back(Value::integer((int64_t)i));
    } else if (o->type_tag == "Dictionary") {
        for (auto& k : o->dict_order) keys.push_back(Value::str(k));
        for (auto& kv : o->dict)
            if (std::find(o->dict_order.begin(), o->dict_order.end(), kv.first) == o->dict_order.end())
                keys.push_back(Value::str(kv.first));
    } else {
        auto has_key = [&keys](const std::string& nm) {
            for (auto& k : keys)
                if (k.t == tjs2::VT::String && k.s == nm) return true;
            return false;
        };
        for (auto& kv : o->props) keys.push_back(Value::str(kv.first));
        if (o->cls && o->cls->class_obj) {
            std::function<void(const std::shared_ptr<Object>&)> walk = [&](const std::shared_ptr<Object>& c) {
                if (!c) return;
                for (auto& kv : c->props)
                    if (!has_key(kv.first)) keys.push_back(Value::str(kv.first));
                if (c->cls)
                    for (auto& b : c->cls->bases) walk(b);
            };
            walk(o->cls->class_obj);
        }
    }
}

Value krkr_keys_value(Vm& v, const Value& container) {
    auto arr = v.make_array();
    krkr_collect_keys(container, arr->arr);
    return Value::object(arr);
}

// 旧 KAG EX 的 csvParser.dll 语义复刻（自有实现）：逗号/制表符 CSV 行解析与逐行回调。
std::vector<std::string> krkr_csv_split_line(const std::string& line, char sep) {
    std::vector<std::string> out;
    std::string cur;
    bool inq = false;
    for (size_t i = 0; i < line.size(); ++i) {
        char c = line[i];
        if (inq) {
            if (c == '"') {
                if (i + 1 < line.size() && line[i + 1] == '"') { cur.push_back('"'); ++i; }
                else inq = false;
            } else {
                cur.push_back(c);
            }
        } else if (c == '"' && cur.empty()) {
            inq = true;
        } else if (c == sep) {
            out.push_back(cur);
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    out.push_back(cur);
    return out;
}

}  // namespace

void KrkrHost::register_natives() {
    // TJS2 标准 Math.RandomGenerator（Utility.tjs: var RANDOM = new Math.RandomGenerator(); randomize/random32）
    {
        Value mathv = vm_.get_property(Value::object(vm_.global), "Math");
        auto rg_cls = vm_.define_native_class("Math.RandomGenerator", [](Vm& v, const Value& tv, std::vector<Value>& a) {
            uint32_t sd = a.empty() ? 1u : (uint32_t)a[0].asInt();
            if (tv.isObj()) {
                set_prop(tv.o.get(), "seed", I((int64_t)sd));
                set_prop(tv.o.get(), "_state", I((int64_t)(sd ? sd : 1u)));
            }
            (void)v;
            return Value::void_();
        });
        vm_.define_native_method(rg_cls, "randomize", [](Vm&, const Value& tv, std::vector<Value>& a) {
            uint32_t sd = a.empty() ? 1u : (uint32_t)a[0].asInt();
            if (tv.isObj()) {
                set_prop(tv.o.get(), "seed", I((int64_t)sd));
                set_prop(tv.o.get(), "_state", I((int64_t)(sd ? sd : 1u)));
            }
            return Value::void_();
        });
        vm_.define_native_method(rg_cls, "random32", [](Vm&, const Value& tv, std::vector<Value>&) {
            if (!tv.isObj()) return Value::integer(0);
            uint32_t s = (uint32_t)prop_num(tv.o, "_state", 1.0);
            if (s == 0) s = 1;
            s ^= s << 13; s ^= s >> 17; s ^= s << 5;
            set_prop(tv.o.get(), "_state", I((int64_t)s));
            // TJS2 random32() returns an unsigned 32-bit value (0..4294967295), not a sign-extended int32.
            return Value::integer((int64_t)s);
        });
        vm_.define_native_method(rg_cls, "random", [](Vm&, const Value& tv, std::vector<Value>&) {
            if (!tv.isObj()) return Value::real(0.0);
            uint32_t s = (uint32_t)prop_num(tv.o, "_state", 1.0);
            if (s == 0) s = 1;
            s ^= s << 13; s ^= s >> 17; s ^= s << 5;
            set_prop(tv.o.get(), "_state", I((int64_t)s));
            return Value::real((double)(s & 0xffff) / 65536.0);
        });
        if (mathv.isObj()) vm_.set_property(mathv, "RandomGenerator", Value::object(rg_cls));
        else vm_.set_global("RandomGenerator", Value::object(rg_cls));
    }
    // csvParser.dll 插件替代：CSVParser（initStorage/getNextLine，返回逐行字符串 Array）
    {
        auto csv_cls = vm_.define_native_class("CSVParser", [](Vm& v, const Value& tv, std::vector<Value>&) {
            if (tv.isObj()) {
                set_prop(tv.o.get(), "_rows", Value::object(v.make_array()));
                set_prop(tv.o.get(), "_idx", I(0));
            }
            return Value::void_();
        });
        vm_.define_native_method(csv_cls, "initStorage", [](Vm& v, const Value& tv, std::vector<Value>& a) {
            if (!tv.isObj() || a.empty()) return Value::void_();
            auto* h = host_of(v);
            std::vector<uint8_t> raw;
            std::string name = a[0].asString();
            if (!h->read_storage(name, raw)) v.raise("CSVParser.initStorage: not found: " + name);
            std::string s = tjs2::decode_script_text(raw);
            if (s.size() >= 3 && (uint8_t)s[0] == 0xEF && (uint8_t)s[1] == 0xBB && (uint8_t)s[2] == 0xBF) s.erase(0, 3);
            auto rows = v.make_array();
            size_t pos = 0;
            while (pos <= s.size()) {
                size_t nl = s.find('\n', pos);
                std::string line = nl == std::string::npos ? s.substr(pos) : s.substr(pos, nl - pos);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (!(nl == std::string::npos && line.empty())) {
                    auto row = v.make_array();
                    std::string cur;
                    bool inq = false;
                    for (size_t i = 0; i < line.size(); ++i) {
                        char c = line[i];
                        if (inq) {
                            if (c == '"') {
                                if (i + 1 < line.size() && line[i + 1] == '"') { cur.push_back('"'); ++i; }
                                else inq = false;
                            } else cur.push_back(c);
                        } else if (c == '"') inq = true;
                        else if (c == ',') { row->arr.push_back(Value::str(cur)); cur.clear(); }
                        else cur.push_back(c);
                    }
                    row->arr.push_back(Value::str(cur));
                    rows->arr.push_back(Value::object(row));
                }
                if (nl == std::string::npos) break;
                pos = nl + 1;
            }
            set_prop(tv.o.get(), "_rows", Value::object(rows));
            set_prop(tv.o.get(), "_idx", I(0));
            return Value::void_();
        });
        vm_.define_native_method(csv_cls, "getNextLine", [](Vm& v, const Value& tv, std::vector<Value>&) {
            if (!tv.isObj()) return Value::void_();
            uint64_t idx = (uint64_t)prop_num(tv.o, "_idx", 0);
            Value rows = v.get_property(tv, "_rows");
            if (!rows.isObj() || rows.o->type_tag != "Array" || idx >= rows.o->arr.size()) return Value::void_();
            set_prop(tv.o.get(), "_idx", I((int64_t)(idx + 1)));
            return rows.o->arr[(size_t)idx];
        });
        vm_.set_global("CSVParser", Value::object(csv_cls));
    }
    // TJS2 标准 Array.load / Array.save（宿主侧补全，TJS2 内建表之外的常用文件行读写）
    {
        Value arr_cls = vm_.get_property(Value::object(vm_.global), "Array");
        if (arr_cls.isObj()) {
            vm_.define_native_method(arr_cls.o, "load", [](Vm& v, const Value& tv, std::vector<Value>& a) {
                if (!tv.isObj() || tv.o->type_tag != "Array" || a.empty()) return Value::integer(0);
                std::vector<uint8_t> raw;
                if (!read_file_utf8(a[0].asString(), raw)) return Value::integer(0);
                std::string s = tjs2::decode_script_text(raw);
                if (s.size() >= 3 && (uint8_t)s[0] == 0xEF && (uint8_t)s[1] == 0xBB && (uint8_t)s[2] == 0xBF) s.erase(0, 3);
                if (s.size() >= 2 && ((uint8_t)s[0] == 0xFF && (uint8_t)s[1] == 0xFE)) s.erase(0, 2);
                tv.o->arr.clear();
                size_t pos = 0;
                while (pos <= s.size()) {
                    size_t nl = s.find('\n', pos);
                    std::string line = nl == std::string::npos ? s.substr(pos) : s.substr(pos, nl - pos);
                    if (!line.empty() && line.back() == '\r') line.pop_back();
                    if (nl == std::string::npos) {
                        if (!line.empty()) tv.o->arr.push_back(Value::str(line));
                        break;
                    }
                    tv.o->arr.push_back(Value::str(line));
                    pos = nl + 1;
                }
                (void)v;
                return Value::integer((int64_t)tv.o->arr.size());
            });
            vm_.define_native_method(arr_cls.o, "save", [](Vm& v, const Value& tv, std::vector<Value>& a) {
                if (!tv.isObj() || tv.o->type_tag != "Array" || a.empty()) return Value::integer(0);
                std::string out;
                for (auto& e : tv.o->arr) { out += e.asString(); out += "\r\n"; }
                return Value::integer(write_file_utf8(a[0].asString(), out.data(), out.size()) ? 1 : 0);
            });
        }
    }
    vm_.set_global("__vg_array_load", vm_.make_native_value("__vg_array_load", [](Vm& v, const Value&, std::vector<Value>& a) {
        if (a.size() < 2 || !a[0].isObj() || a[0].o->type_tag != "Array") return Value::integer(0);
        std::vector<uint8_t> raw;
        if (!read_file_utf8(a[1].asString(), raw)) return Value::integer(0);
        std::string s = tjs2::decode_script_text(raw);
        if (s.size() >= 3 && (uint8_t)s[0] == 0xEF && (uint8_t)s[1] == 0xBB && (uint8_t)s[2] == 0xBF) s.erase(0, 3);
        auto& arr = a[0].o->arr;
        arr.clear();
        size_t pos = 0;
        while (pos <= s.size()) {
            size_t nl = s.find('\n', pos);
            std::string line = nl == std::string::npos ? s.substr(pos) : s.substr(pos, nl - pos);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (nl == std::string::npos) {
                if (!line.empty()) arr.push_back(Value::str(line));
                break;
            }
            arr.push_back(Value::str(line));
            pos = nl + 1;
        }
        (void)v;
        return Value::integer((int64_t)arr.size());
    }));
    vm_.set_global("__vg_array_save", vm_.make_native_value("__vg_array_save", [](Vm& v, const Value&, std::vector<Value>& a) {
        if (a.size() < 2 || !a[0].isObj() || a[0].o->type_tag != "Array") return Value::integer(0);
        std::string out;
        for (auto& e : a[0].o->arr) { out += e.asString(); out += "\r\n"; }
        (void)v;
        return Value::integer(write_file_utf8(a[1].asString(), out.data(), out.size()) ? 1 : 0);
    }));
    vm_.set_global("__vg_idiv", vm_.make_native_value("__vg_idiv", [](Vm& v, const Value&, std::vector<Value>& a) {
        (void)v;
        double x = a.size() > 0 ? a[0].asReal() : 0.0;
        double y = a.size() > 1 ? a[1].asReal() : 0.0;
        if (y == 0.0) return Value::integer(0);
        return Value::integer((int64_t)(x / y));
    }));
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
    // System.getTickCount：KiriKiri 返回真实经过毫秒。KAGEX 系作品（星相町 Utility.tjs 的 Wait()）
    // 以 `while ((t0 + time) < System.getTickCount())` 忙等；若返回每帧 +16ms 的虚拟时钟则永不前进而死循环。
    vm_.define_native_method(sys_obj, "getTickCount", [](Vm& v, const Value&, std::vector<Value>&) {
        static const auto tick_origin = std::chrono::steady_clock::now();
        const int64_t real_ms = (int64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - tick_origin)
                                    .count();
        const int64_t virt_ms = (int64_t)host_of(v)->now_ms_;
        return Value::integer(real_ms > virt_ms ? real_ms : virt_ms);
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
    vm_.define_native_method(sys_obj, "doCompact", [](Vm&, const Value&, std::vector<Value>&) { return Value::void_(); });
    vm_.define_native_method(sys_obj, "doFontSelect", [](Vm&, const Value&, std::vector<Value>&) { return Value::void_(); });
    vm_.define_native_method(sys_obj, "terminate", [](Vm& v, const Value&, std::vector<Value>&) {
        host_of(v)->log_line("[krkr] System.terminate at://n" + v.stack_trace());
        host_of(v)->exited_ = true;
        return Value::void_();
    });
    vm_.define_native_method(sys_obj, "getDisplayMonitors", [](Vm& v, const Value&, std::vector<Value>&) {
        auto* h = host_of(v);
        auto arr = v.make_array();
        auto d = v.make_dict();
        set_prop(d.get(), "left", I(0)); set_prop(d.get(), "top", I(0));
        set_prop(d.get(), "width", I(h->win_w_)); set_prop(d.get(), "height", I(h->win_h_));
        set_prop(d.get(), "right", I(h->win_w_)); set_prop(d.get(), "bottom", I(h->win_h_));
        set_prop(d.get(), "primary", I(1)); set_prop(d.get(), "deviceName", S("DISPLAY1"));
        arr->arr.push_back(Value::object(d));
        return Value::object(arr);
    });
    vm_.define_native_method(sys_obj, "toActualColor", [](Vm&, const Value&, std::vector<Value>& a) {
        return a.empty() ? Value::integer(0) : a[0];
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
        if (!a.empty() && a[0].isObj() && a[0].o->func) {
            // 每次读取方法名都会生成新的 bound Function 拷贝（body 等容器被复制），因此按
            // (name, 闭包, 所属类, bound_this, 首语句地址) 判定同一方法，而不是比较 Function 对象指针。
            const auto& want = a[0].o->func;
            auto same = [](const std::shared_ptr<tjs2::Function>& x, const std::shared_ptr<tjs2::Function>& y) {
                if (!x || !y) return false;
                if (x->bound_this != y->bound_this || x->closure != y->closure) return false;
                if (x->owner_class != y->owner_class || x->name != y->name) return false;
                if (x->body.size() != y->body.size()) return false;
                if (!x->body.empty() && x->body.front().get() != y->body.front().get()) return false;
                return true;
            };
            auto& vec = h->continuous_handlers_;
            vec.erase(std::remove_if(vec.begin(), vec.end(), [&](const Value& x) {
                if (!(x.isObj() && x.o->func)) return false;
                return same(x.o->func, want);
            }), vec.end());
            return Value::void_();
        }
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
    // 旧 KAG EX（krkr2）脚本常见的附加 System API：无头/沙箱环境下给出安全默认值
    vm_.define_native_method(sys_obj, "readRegValue", [](Vm&, const Value&, std::vector<Value>&) {
        return Value::str("");  // 注册表项不存在
    });
    vm_.define_native_method(sys_obj, "writeRegValue", [](Vm&, const Value&, std::vector<Value>&) {
        return Value::integer(0);
    });
    vm_.define_native_method(sys_obj, "expandEnvString", [](Vm&, const Value&, std::vector<Value>& a) {
        return a.empty() ? Value::str("") : Value::str(a[0].asString());
    });
    vm_.define_native_method(sys_obj, "flush", [](Vm&, const Value&, std::vector<Value>&) { return Value::void_(); });
    vm_.define_native_method(sys_obj, "breathe", [](Vm&, const Value&, std::vector<Value>&) { return Value::void_(); });
    vm_.define_native_method(sys_obj, "getCursorPos", [](Vm& v, const Value&, std::vector<Value>&) {
        auto d = v.make_dict();
        set_prop(d.get(), "x", I(host_of(v)->mouse_x_));
        set_prop(d.get(), "y", I(host_of(v)->mouse_y_));
        return Value::object(d);
    });
    vm_.define_native_method(sys_obj, "getSystemMetrics", [](Vm&, const Value&, std::vector<Value>&) {
        return Value::integer(0);
    });
    vm_.define_native_method(sys_obj, "addFont", [](Vm&, const Value&, std::vector<Value>&) {
        return Value::integer(1);
    });
    vm_.define_native_method(sys_obj, "waitForAppLock", [](Vm&, const Value&, std::vector<Value>&) {
        return Value::integer(1);
    });
    vm_.define_native_method(sys_obj, "confirm", [](Vm&, const Value&, std::vector<Value>&) {
        return Value::integer(0);
    });
    vm_.define_native_method(sys_obj, "commandExecute", [](Vm&, const Value&, std::vector<Value>&) {
        return Value::integer(0);
    });
    vm_.define_native_method(sys_obj, "touchImages", [](Vm&, const Value&, std::vector<Value>&) {
        return Value::void_();
    });
    vm_.define_native_method(sys_obj, "setIconicPreview", [](Vm&, const Value&, std::vector<Value>&) {
        return Value::void_();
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
        bool ok = host_of(v)->storage_exists(a[0].asString());
        if (std::getenv("VG_TRACE_VIDEO") && a[0].asString().find(".mpg") != std::string::npos)
            std::fprintf(stderr, "[storages] isExistentStorage('%s')=%d\n", a[0].asString().c_str(), (int)ok);
        return Value::integer(ok ? 1 : 0);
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
    // 旧 KAG EX（krkr2 / fstat.dll 系）常用 Storages 附加 API
    vm_.define_native_method(st_obj, "extractStorageExt", [](Vm&, const Value&, std::vector<Value>& a) {
        if (a.empty()) return Value::str("");
        std::string n = norm_slashes(a[0].asString());
        size_t dot = n.find_last_of('.');
        size_t sl = n.find_last_of('/');
        if (dot == std::string::npos || (sl != std::string::npos && dot < sl)) return Value::str("");
        return Value::str(n.substr(dot));  // 含点：".ks"
    });
    vm_.define_native_method(st_obj, "getStorageName", [](Vm&, const Value&, std::vector<Value>& a) {
        return a.empty() ? Value::str("") : Value::str(norm_slashes(a[0].asString()));
    });
    vm_.define_native_method(st_obj, "getFullPath", [](Vm& v, const Value&, std::vector<Value>& a) {
        if (a.empty()) return Value::str("");
        std::string n = norm_slashes(a[0].asString());
        if (n.find(':') != std::string::npos || (!n.empty() && n[0] == '/')) return Value::str(n);
        std::string root = norm_slashes(host_of(v)->root_);
        if (!root.empty() && root.back() != '/') root += '/';
        return Value::str(root + n);
    });
    vm_.define_native_method(st_obj, "isExistentDirectory", [](Vm& v, const Value&, std::vector<Value>& a) {
        if (a.empty()) return Value::integer(0);
        std::vector<DirEntry> ents;
        return Value::integer(list_dir_utf8(a[0].asString(), ents) ? 1 : 0);
    });
    vm_.define_native_method(st_obj, "dirlist", [](Vm& v, const Value&, std::vector<Value>& a) {
        auto arr = v.make_array();
        if (a.empty()) return Value::object(arr);
        std::vector<DirEntry> ents;
        if (list_dir_utf8(a[0].asString(), ents)) {
            for (auto& de : ents) arr->arr.push_back(Value::str(de.name));
        }
        return Value::object(arr);
    });
    vm_.define_native_method(st_obj, "getTime", [](Vm&, const Value&, std::vector<Value>&) { return Value::void_(); });
    vm_.define_native_method(st_obj, "getLastModifiedFileTime", [](Vm&, const Value&, std::vector<Value>&) { return Value::integer(0); });
    vm_.define_native_method(st_obj, "diffOrigIsExistentStorage", [](Vm& v, const Value&, std::vector<Value>& a) {
        if (a.empty()) return Value::integer(0);
        return Value::integer(host_of(v)->storage_exists(a[0].asString()) ? 1 : 0);
    });
    vm_.define_native_method(st_obj, "clearStorageCaches", [](Vm&, const Value&, std::vector<Value>&) { return Value::void_(); });
    vm_.define_native_method(st_obj, "createDirectory", [](Vm&, const Value&, std::vector<Value>&) { return Value::integer(1); });
    vm_.define_native_method(st_obj, "copyFile", [](Vm&, const Value&, std::vector<Value>&) { return Value::integer(1); });
    vm_.define_native_method(st_obj, "moveFile", [](Vm&, const Value&, std::vector<Value>&) { return Value::integer(1); });
    vm_.define_native_method(st_obj, "deleteFile", [](Vm&, const Value&, std::vector<Value>&) { return Value::integer(1); });
    vm_.define_native_method(st_obj, "truncateFile", [](Vm&, const Value&, std::vector<Value>&) { return Value::integer(1); });
    vm_.define_native_method(st_obj, "selectDirectory", [](Vm&, const Value&, std::vector<Value>&) { return Value::str(""); });
    vm_.set_global("Storages", Value::object(st_obj));

    // ---------------- Scripts ----------------
    auto scr_obj = vm_.make_object("Scripts");
    vm_.define_native_method(scr_obj, "execStorage", [](Vm& v, const Value&, std::vector<Value>& a) {
        auto* h = host_of(v);
        if (a.empty()) return Value::void_();
        std::string name = a[0].asString();
        std::vector<uint8_t> raw;
        if (std::getenv("VG_TRACE_SCRIPT")) std::fprintf(stderr, "[script] execStorage %s\n", name.c_str());
        if (!h->read_storage(name, raw)) {
            std::string st = v.stack_trace();
            size_t cut = 0; int lines = 0;
            while (cut < st.size() && lines < 3) { if (st[cut] == '\n') ++lines; ++cut; }
            st.resize(cut);
            // 存储名可能含 NUL/控制字符（旧版 NSString 转换会在 NUL 截断，导致日志只剩前缀）：转义后再报告
            std::string safeName;
            for (unsigned char c : name) {
                if (c >= 0x20 && c != 0x7f) safeName += (char)c;
                else { char buf[8]; std::snprintf(buf, sizeof(buf), "\\x%02x", c); safeName += buf; }
            }
            v.raise("Scripts.execStorage: storage not found: [" + safeName + "] [len=" + std::to_string(name.size()) +
                    (st.empty() ? "" : " | " + st) + "]");
            return Value::void_();
        }
        std::string src = krkr_preprocess_tjs(tjs2::decode_script_text(raw), h->tjs_preproc_vars_);
        if (const char* dd = std::getenv("VG_DUMP_TJS")) {
            std::string safe = name;
            for (auto& c : safe) if (!std::isalnum((unsigned char)c) && c != '.' && c != '_') c = '_';
            write_file_utf8(std::string(dd) + "/" + safe + ".txt", src.data(), src.size());
        }
        std::string prev_err = v.last_error;
        Value ret = v.eval_script(src, name);
        if (v.last_error != prev_err && !v.last_error.empty())
            h->log_line("[krkr] script error: " + v.last_error);
        return ret;
    });
    vm_.define_native_method(scr_obj, "evalStorage", [](Vm& v, const Value&, std::vector<Value>& a) {
        auto* h = host_of(v);
        if (a.empty()) return Value::void_();
        std::string name = a[0].asString();
        std::vector<uint8_t> raw;
        if (std::getenv("VG_TRACE_SCRIPT")) std::fprintf(stderr, "[script] evalStorage %s\n", name.c_str());
        if (!h->read_storage(name, raw)) {
            std::string st = v.stack_trace();
            size_t cut = 0; int lines = 0;
            while (cut < st.size() && lines < 3) { if (st[cut] == '\n') ++lines; ++cut; }
            st.resize(cut);
            std::string safeName;
            for (unsigned char c : name) {
                if (c >= 0x20 && c != 0x7f) safeName += (char)c;
                else { char buf[8]; std::snprintf(buf, sizeof(buf), "\\x%02x", c); safeName += buf; }
            }
            v.raise("Scripts.evalStorage: storage not found: [" + safeName + "] [len=" + std::to_string(name.size()) +
                    (st.empty() ? "" : " | " + st) + "]");
            return Value::void_();
        }
        std::string src = krkr_preprocess_tjs(tjs2::decode_script_text(raw), h->tjs_preproc_vars_);
        if (const char* dd = std::getenv("VG_DUMP_TJS")) {
            std::string safe = name;
            for (auto& c : safe) if (!std::isalnum((unsigned char)c) && c != '.' && c != '_') c = '_';
            write_file_utf8(std::string(dd) + "/" + safe + ".txt", src.data(), src.size());
        }
        std::string prev_err = v.last_error;
        Value ret = v.eval_script(src, name);
        if (v.last_error != prev_err && !v.last_error.empty())
            h->log_line("[krkr] script error: " + v.last_error);
        return ret;
    });
    vm_.define_native_method(scr_obj, "exec", [](Vm& v, const Value&, std::vector<Value>& a) {
        if (a.empty()) return Value::void_();
        auto* h = host_of(v);
        std::string src = krkr_preprocess_tjs(a[0].asString(), h->tjs_preproc_vars_);
        std::string prev_err = v.last_error;
        Value ret = v.eval_script(src, "<exec>");
        if (v.last_error != prev_err && !v.last_error.empty())
            h->log_line("[krkr] script error: " + v.last_error);
        return ret;
    });
    vm_.define_native_method(scr_obj, "eval", [](Vm& v, const Value&, std::vector<Value>& a) {
        if (a.empty()) return Value::void_();
        auto* h = host_of(v);
        std::string src = krkr_preprocess_tjs(a[0].asString(), h->tjs_preproc_vars_);
        std::string prev_err = v.last_error;
        Value ret = v.eval_script(src, "<eval>");
        if (v.last_error != prev_err && !v.last_error.empty())
            h->log_line("[krkr] script error: " + v.last_error);
        return ret;
    });
    vm_.define_native_method(scr_obj, "dump", [](Vm& v, const Value&, std::vector<Value>&) { return Value::void_(); });
    // Scripts.foreach(container, callback, *extra)：回调 (key, value, container, *extra)
    vm_.define_native_method(scr_obj, "foreach", [](Vm& v, const Value&, std::vector<Value>& a) {
        if (a.size() < 2 || !a[0].isObj() || !a[0].o) return Value::void_();
        Value fn = a[1];
        if (!(fn.isObj() && (fn.o->func || fn.o->native))) return Value::void_();
        std::vector<Value> keys;
        krkr_collect_keys(a[0], keys);
        auto& o = a[0].o;
        bool is_arr = o->type_tag == "Array";
        bool is_dict = o->type_tag == "Dictionary";
        for (auto& k : keys) {
            Value val;
            if (is_arr) {
                int64_t idx = k.asInt();
                val = (idx >= 0 && (size_t)idx < o->arr.size()) ? o->arr[(size_t)idx] : Value::void_();
            } else if (is_dict) {
                auto it = o->dict.find(k.asString());
                val = it != o->dict.end() ? it->second : Value::void_();
            } else {
                Value pv = v.get_property(a[0], k.asString());
                val = pv;
            }
            std::vector<Value> args;
            args.push_back(k);
            args.push_back(val);
            args.push_back(a[0]);
            for (size_t i = 2; i < a.size(); ++i) args.push_back(a[i]);
            if (fn.o->func) v.call(fn.o->func, Value::object(v.global), std::move(args));
            else fn.o->native(v, Value::object(v.global), args);
        }
        return Value::void_();
    });
    vm_.define_native_method(scr_obj, "getObjectKeys", [](Vm& v, const Value&, std::vector<Value>& a) {
        if (a.empty()) return Value::object(v.make_array());
        return krkr_keys_value(v, a[0]);
    });
    vm_.define_native_method(scr_obj, "getObjectCount", [](Vm& v, const Value&, std::vector<Value>& a) {
        if (a.empty() || !a[0].isObj() || !a[0].o) return Value::integer(0);
        auto& o = a[0].o;
        if (o->type_tag == "Array") return Value::integer((int64_t)o->arr.size());
        if (o->type_tag == "Dictionary") return Value::integer((int64_t)o->dict.size());
        std::vector<Value> keys;
        krkr_collect_keys(a[0], keys);
        return Value::integer((int64_t)keys.size());
    });
    vm_.define_native_method(scr_obj, "clone", [](Vm& v, const Value&, std::vector<Value>& a) {
        if (a.empty()) return Value::void_();
        return krkr_deep_clone(v, a[0]);
    });
    vm_.define_native_method(scr_obj, "equalStruct", [](Vm&, const Value&, std::vector<Value>& a) {
        if (a.size() < 2) return Value::integer(0);
        return Value::integer(krkr_equal_struct(a[0], a[1]) ? 1 : 0);
    });
    vm_.define_native_method(scr_obj, "getObjectContext", [](Vm& v, const Value&, std::vector<Value>& a) {
        (void)v;
        if (a.empty() || !a[0].isObj() || !a[0].o->func) return Value::void_();
        auto b = a[0].o->func->bound_this;
        return b ? Value::object(b) : Value::void_();
    });
    vm_.define_native_method(scr_obj, "getClassNames", [](Vm& v, const Value&, std::vector<Value>& a) {
        auto arr = v.make_array();
        if (a.empty() || !a[0].isObj() || !a[0].o) return Value::object(arr);
        auto& o = a[0].o;
        if (o->cls && o->cls->class_obj) {
            std::function<void(const std::shared_ptr<Object>&)> walk = [&](const std::shared_ptr<Object>& c) {
                if (!c) return;
                std::string nm = !c->cls_name.empty() ? c->cls_name : (c->cls ? c->cls->name : "");
                if (!nm.empty()) {
                    bool dup = false;
                    for (auto& e : arr->arr) if (e.asString() == nm) { dup = true; break; }
                    if (!dup) arr->arr.push_back(Value::str(nm));
                }
                if (c->cls)
                    for (auto& b : c->cls->bases) walk(b);
            };
            walk(o->cls->class_obj);
        } else {
            if (!o->cls_name.empty()) arr->arr.push_back(Value::str(o->cls_name));
            if (!o->type_tag.empty() && o->type_tag != o->cls_name) arr->arr.push_back(Value::str(o->type_tag));
        }
        return Value::object(arr);
    });
    vm_.define_native_method(scr_obj, "getTraceString", [](Vm& v, const Value&, std::vector<Value>&) {
        return Value::str(v.stack_trace());
    });
    vm_.define_native_method(scr_obj, "setEvalErrorLog", [](Vm&, const Value&, std::vector<Value>&) {
        return Value::integer(0);
    });
    vm_.define_native_method(scr_obj, "setCallMissing", [](Vm& v, const Value&, std::vector<Value>& a) {
        (void)v;
        (void)a;
        return Value::void_();
    });
    vm_.set_global("Scripts", Value::object(scr_obj));

    // Dictionary/Array 实例方法形式的 Scripts 辅助（KAG EX 的 `infolist.getObjectKeys()` 等）
    if (Value dict_cls = vm_.get_property(Value::object(vm_.global), "Dictionary"); dict_cls.isObj() && dict_cls.o) {
        vm_.define_native_method(dict_cls.o, "getObjectKeys", [](Vm& v, const Value& tv, std::vector<Value>&) {
            return krkr_keys_value(v, tv);
        });
        vm_.define_native_method(dict_cls.o, "getObjectCount", [](Vm&, const Value& tv, std::vector<Value>&) {
            if (!tv.isObj() || !tv.o) return Value::integer(0);
            return Value::integer(tv.o->type_tag == "Dictionary" ? (int64_t)tv.o->dict.size() : (int64_t)tv.o->arr.size());
        });
        vm_.define_native_method(dict_cls.o, "foreach", [](Vm& v, const Value& tv, std::vector<Value>& a) {
            // dict.foreach(function(key, value, dict, *extra) ... [, extra...])
            Value scripts = v.get_property(Value::object(v.global), "Scripts");
            std::vector<Value> args;
            args.push_back(tv);
            for (auto& x : a) args.push_back(x);
            return v.call_method(scripts, "foreach", args);
        });
    }
    if (Value arr_cls = vm_.get_property(Value::object(vm_.global), "Array"); arr_cls.isObj() && arr_cls.o) {
        vm_.define_native_method(arr_cls.o, "getObjectKeys", [](Vm& v, const Value& tv, std::vector<Value>&) {
            return krkr_keys_value(v, tv);
        });
        vm_.define_native_method(arr_cls.o, "getObjectCount", [](Vm&, const Value& tv, std::vector<Value>&) {
            if (!tv.isObj() || !tv.o) return Value::integer(0);
            return Value::integer((int64_t)tv.o->arr.size());
        });
        vm_.define_native_method(arr_cls.o, "foreach", [](Vm& v, const Value& tv, std::vector<Value>& a) {
            Value scripts = v.get_property(Value::object(v.global), "Scripts");
            std::vector<Value> args;
            args.push_back(tv);
            for (auto& x : a) args.push_back(x);
            return v.call_method(scripts, "foreach", args);
        });
    }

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
    // 旧 KAG EX 的 CSV 解析插件（csvParser.dll）常用接口：CSVParser(owner, separator)
    {
        auto csv_cls = vm_.define_native_class("CSVParser", [](Vm& v, const Value& tv, std::vector<Value>& a) {
            set_prop(tv.o.get(), "owner", a.size() > 0 ? a[0] : Value::void_());
            int sep = a.size() > 1 ? (int)a[1].asInt() : ',';
            if (sep <= 0) sep = ',';
            set_prop(tv.o.get(), "separator", I(sep));
            set_prop(tv.o.get(), "currentLineNumber", I(0));
            set_prop(tv.o.get(), "_vg_lines", Value::object(v.make_array()));
            set_prop(tv.o.get(), "_vg_pos", I(0));
            return Value::void_();
        });
        auto csv_load = [](Vm& v, const Value& tv, const std::string& filename, bool utf8) -> bool {
            auto* h = host_of(v);
            std::vector<uint8_t> raw;
            if (!h->read_storage(filename, raw)) return false;
            std::string text;
            if (utf8 && is_valid_utf8(std::string(raw.begin(), raw.end()))) {
                text.assign(raw.begin(), raw.end());
                if (text.size() >= 3 && (uint8_t)text[0] == 0xEF && (uint8_t)text[1] == 0xBB && (uint8_t)text[2] == 0xBF)
                    text.erase(0, 3);
            } else {
                text = tjs2::decode_script_text(raw);
            }
            int sep = (int)prop_num(tv.o, "separator", ',');
            if (sep <= 0) sep = ',';
            auto lines = v.make_array();
            size_t pos = 0;
            int line_no = 0;
            while (pos <= text.size()) {
                size_t nl = text.find('\n', pos);
                std::string line = nl == std::string::npos ? text.substr(pos) : text.substr(pos, nl - pos);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                ++line_no;
                if (!line.empty()) {
                    auto row = v.make_array();
                    for (auto& cell : krkr_csv_split_line(line, (char)sep)) row->arr.push_back(Value::str(cell));
                    lines->dict["line_" + std::to_string(lines->arr.size())] = Value::integer(line_no);
                    lines->dict_order.push_back("line_" + std::to_string(lines->arr.size()));
                    lines->arr.push_back(Value::object(row));
                }
                if (nl == std::string::npos) break;
                pos = nl + 1;
            }
            set_prop(tv.o.get(), "_vg_lines", Value::object(lines));
            set_prop(tv.o.get(), "_vg_pos", I(0));
            return true;
        };
        auto csv_call_doline = [](Vm& v, const Value& tv, const Value& columns, int line_no) {
            Value cb = v.get_property(tv, "doLine");
            Value receiver = tv;
            if (!(cb.isObj() && (cb.o->func || cb.o->native))) {
                Value owner = prop_val(tv.o, "owner");
                if (owner.isObj()) {
                    cb = v.get_property(owner, "doLine");
                    receiver = owner;
                }
            }
            if (cb.isObj() && cb.o->func) {
                v.call(cb.o->func, receiver, {columns, Value::integer(line_no)});
            } else if (cb.isObj() && cb.o->native) {
                std::vector<Value> args{columns, Value::integer(line_no)};
                cb.o->native(v, receiver, args);
            }
        };
        vm_.define_native_method(csv_cls, "parseStorage", [csv_load, csv_call_doline](Vm& v, const Value& tv, std::vector<Value>& a) {
            if (a.empty()) return Value::void_();
            bool utf8 = a.size() > 1 && a[1].truthy();
            csv_load(v, tv, a[0].asString(), utf8);
            Value lines = prop_val(tv.o, "_vg_lines");
            if (!lines.isObj() || !lines.o) return Value::void_();
            for (size_t i = 0; i < lines.o->arr.size(); ++i) {
                auto ln = lines.o->dict.find("line_" + std::to_string(i));
                int line_no = ln != lines.o->dict.end() ? (int)ln->second.asInt() : (int)i + 1;
                set_prop(tv.o.get(), "currentLineNumber", I(line_no));
                csv_call_doline(v, tv, lines.o->arr[i], line_no);
            }
            return Value::void_();
        });
        vm_.define_native_method(csv_cls, "initStorage", [csv_load](Vm& v, const Value& tv, std::vector<Value>& a) {
            if (a.empty()) return Value::integer(0);
            bool utf8 = a.size() > 1 && a[1].truthy();
            return Value::integer(csv_load(v, tv, a[0].asString(), utf8) ? 1 : 0);
        });
        vm_.define_native_method(csv_cls, "getNextLine", [](Vm& v, const Value& tv, std::vector<Value>&) {
            Value lines = prop_val(tv.o, "_vg_lines");
            if (!lines.isObj() || !lines.o) return Value::void_();
            int64_t pos = (int64_t)prop_num(tv.o, "_vg_pos", 0);
            if (pos < 0 || (size_t)pos >= lines.o->arr.size()) return Value::void_();
            auto ln = lines.o->dict.find("line_" + std::to_string(pos));
            int line_no = ln != lines.o->dict.end() ? (int)ln->second.asInt() : (int)pos + 1;
            set_prop(tv.o.get(), "currentLineNumber", I(line_no));
            set_prop(tv.o.get(), "_vg_pos", I(pos + 1));
            return lines.o->arr[(size_t)pos];
        });
        vm_.define_native_method(csv_cls, "closeStorage", [](Vm&, const Value&, std::vector<Value>&) { return Value::void_(); });
        vm_.set_global("CSVParser", Value::object(csv_cls));
    }
    register_graphics_natives();
}

// （图形/音频/KAGParser 等原生类实现在 krkr_natives.inc）
#include "krkr_natives.inc"

}  // namespace vgemu
