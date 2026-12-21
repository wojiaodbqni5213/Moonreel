// Moonreel iOS — Swift ↔ C++ core 桥接实现（ObjC++）
#import "CoreBridge.h"

#import <dispatch/dispatch.h>

#include <memory>
#include <string>
#include <vector>

#include "GlyphRaster.h"
#include "vgemu/game_config.h"
#include "vgemu/artemis_engine.h"
#include "vgemu/bgi_engine.h"
#include "vgemu/pac_engine.h"
#include "vgemu/advhd_engine.h"
#include "vgemu/cmvs_engine.h"
#include "vgemu/cs2_engine.h"
#include "vgemu/engine.h"
#include "vgemu/generic_engine.h"
#include "vgemu/fsutil.h"
#include "vgemu/library.h"
#include "vgemu/krkr_engine.h"
#include "vgemu/ons_engine.h"
#include "vgemu/tyrano_engine.h"
#include "vgemu/ps2a_vm.h"
#include "vgemu/siglus_engine.h"
#include "vgemu/krkrz_engine.h"
#include "vgemu/sys35.h"
#include "vgemu/sys4.h"
#include "vgemu/yuris_engine.h"
#include "vgemu/renpy_engine.h"
#include "vgemu/haison_engine.h"

using namespace vgemu;

// ---------------------------------------------------------------------------
// R8-IOS-2：per-game game_config 消费（vgemu_config.json + 外置 env 通道）
//   - core 的 17 个引擎中 16 个已在 start() 内调用 load_vgemu_config / game_config_decode_text
//     （generic 兜底引擎未接，见 SUMMARY_bridge.md）；iOS CoreBridge 负责：
//       1) startGame 前只读加载并校验配置（非法 json → 中文诊断并停止启动，不静默吞掉）；
//       2) game_config_resolve_font 解析外置字体文件 → set_ios_font_file_path 交给 CoreText 字形光栅；
//       3) 把 core 的 [vgemu_config] 诊断统一转到 NSLog；
//       4) 给 Swift 侧提供只读快照 VGInspectGameConfig 与严格解码 VGDecodeGameText。
//   - 优先级沿用 core：游戏内/引擎显式 > vgemu_config.json 显式字段 > env（VGEMU_*）> 自动检测。
//   - 全程只读，不写游戏目录。
// ---------------------------------------------------------------------------

// std::string(UTF-8) → NSString；按长度转换（保留内嵌 NUL 之后的诊断/调用栈），非法 UTF-8 用 Latin-1 保底。
static NSString *VGStringFromUTF8(const std::string &s) {
    if (s.empty()) return @"";
    NSString *str = [[NSString alloc] initWithBytes:s.data() length:s.size() encoding:NSUTF8StringEncoding];
    if (str) return str;
    NSString *lossy = [[NSString alloc] initWithBytes:s.data() length:s.size() encoding:NSISOLatin1StringEncoding];
    return lossy ?: @"";
}

// core 的 game_config 日志（notes / 严格解码失败 / font ignored 等）默认写 stderr；iOS 转到 NSLog 便于真机日志复核。
static void VGInstallGameConfigLogSinkOnce(void) {
    static dispatch_once_t onceToken;
    dispatch_once(&onceToken, ^{
        vgemu::game_config_set_log_sink([](const std::string &line) {
            NSLog(@"[vgemu_config] %@", VGStringFromUTF8(line));
        });
    });
}

static NSString *VGConfigSummaryMake(const std::string &root, const vgemu::VgemuConfig &cfg, bool cfg_ok,
                                     const vgemu::GameConfigEnv &env, const std::string &font_path,
                                     const std::string &font_state, bool font_loaded) {
    NSString *encName = cfg.text.has_encoding ? VGStringFromUTF8(cfg.text.encoding_name) : @"auto";
    NSString *fontCfg = cfg.text.has_font_file ? VGStringFromUTF8(cfg.text.font_file) : @"none";
    NSString *envEnc = env.text_encoding.empty() ? @"none" : VGStringFromUTF8(env.text_encoding);
    NSString *envFont = env.font_file.empty() ? @"none" : VGStringFromUTF8(env.font_file);
    return [NSString stringWithFormat:
        @"root=%@ loaded=%d json=%d valid=%d encoding=%@ source=%@ font=%@ source=%@ fontPath=%@ fontState=%@ fontLoaded=%d envEncoding=%@ envFontFile=%@",
        VGStringFromUTF8(root), cfg_ok ? 1 : 0, cfg.present ? 1 : 0, cfg.valid ? 1 : 0, encName,
        VGStringFromUTF8(cfg.text.encoding_source), fontCfg, VGStringFromUTF8(cfg.text.font_source),
        font_path.empty() ? @"none" : VGStringFromUTF8(font_path), VGStringFromUTF8(font_state),
        font_loaded ? 1 : 0, envEnc, envFont];
}

// 库标题解码：正常 UTF-8 路径名直接返回；非 UTF-8 名称且该游戏显式配置了编码时，用 game_config_decode_text
// 严格解码（失败不换编码猜测，回退 Latin-1 容错显示）。
static NSString *VGDecodeLibraryTitle(const std::string &raw, const std::string &root) {
    if (raw.empty()) return @"";
    NSString *utf8 = [NSString stringWithUTF8String:raw.c_str()];
    if (utf8) return utf8;
    vgemu::VgemuConfig cfg;
    vgemu::GameConfigEnv noEnv;  // 库扫描只按该游戏的 vgemu_config.json，不读可能残留在进程里的上一局 env
    if (!root.empty() && vgemu::load_vgemu_config(root, cfg, &noEnv) && cfg.text.has_encoding) {
        std::string out, derr;
        vgemu::TextEncoding used = vgemu::TextEncoding::Unknown;
        if (vgemu::game_config_decode_text(cfg, (const uint8_t *)raw.data(), raw.size(), out, &used, &derr)) {
            NSString *decoded = [NSString stringWithUTF8String:out.c_str()];
            if (decoded) return decoded;
        }
    }
    NSString *lossy = [[NSString alloc] initWithBytes:raw.data() length:raw.size() encoding:NSISOLatin1StringEncoding];
    return lossy ?: @"";
}

// 第七轮新引擎（yuris / renpy / haison）：iOS 侧在探测前兜底登记。
// core 的 REGISTER_ENGINE 若已登记则直接跳过；若尚未补上也不会导致 iOS 无法识别。
// EngineRegistry::add 对同 id 做覆盖更新，不产生重复项。
static void VGEnsureRound7EnginesRegistered(void) {
    EngineRegistry &reg = EngineRegistry::instance();
    std::vector<std::string> ids = reg.ids();
    auto has = [&ids](const char *id) {
        for (const auto &x : ids) if (x == id) return true;
        return false;
    };
    if (!has("yuris")) {
        reg.add("yuris", "Yu-Ris (YS)", []() -> std::unique_ptr<IEngine> { return std::make_unique<YurisEngine>(); });
    }
    if (!has("renpy")) {
        reg.add("renpy", "Ren'Py", []() -> std::unique_ptr<IEngine> { return std::make_unique<RenpyEngine>(); });
    }
    if (!has("haison")) {
        reg.add("haison", "ESCUDE Haison", []() -> std::unique_ptr<IEngine> { return std::make_unique<HaisonEngine>(); });
    }
}

extern "C" void VGApplyFontSettings(void) {
    NSUserDefaults *defaults = [NSUserDefaults standardUserDefaults];
    NSString *font = [defaults stringForKey:@"vgemu.setting.chineseFont"];
    if (!font || font.length == 0) font = @"苹方-简";
    NSInteger preset = [defaults objectForKey:@"vgemu.setting.fontPreset"]
        ? [defaults integerForKey:@"vgemu.setting.fontPreset"] : 0;
    NSInteger smoothing = [defaults objectForKey:@"vgemu.setting.glyphSmoothing"]
        ? [defaults integerForKey:@"vgemu.setting.glyphSmoothing"] : 0;
    set_ios_font_options((int)preset, std::string(font.UTF8String ?: "苹方-简"), (int)smoothing);
}

@implementation VGGameSession {
    std::unique_ptr<IEngine> _holder;
    CmvsEngine *_cmvs;
    KrkrEngine *_krkr;
    OnsEngine *_ons;
    TyranoEngine *_tyrano;
    GenericEngine *_generic;
    Cs2Engine *_cs2;
    SiglusEngine *_siglus;
    Sys35Engine *_sys35;
    Sys4Engine *_sys4;
    KrkrzEngine *_krkrz;
    ArtemisEngine *_artemis;
    BgiEngine *_bgi;
    PacEngine *_pac;
    AdvhdEngine *_advhd;
    YurisEngine *_yuris;
    RenpyEngine *_renpy;
    HaisonEngine *_haison;
    std::string _root;
    Frame _frame;
    AudioChunk _audio;
    int _serial;
    NSString *_lastError;
    NSString *_configSummary;
}

- (nullable instancetype)initWithRoot:(NSString *)root {
    return [self initWithRoot:root useCnPatch:YES];
}

- (nullable instancetype)initWithRoot:(NSString *)root useCnPatch:(BOOL)useCnPatch {
    self = [super init];
    if (!self) return nil;
    _root = std::string(root.UTF8String ?: "");
    // 第七轮：确保新引擎在注册表中（core 已 REGISTER_ENGINE 时为无操作）
    VGEnsureRound7EnginesRegistered();
    // 遍历已注册引擎按 probe 选最佳（cmvs / krkr / ons / tyrano / 第七轮新引擎）
    GameSource src = make_dir_source(_root);
    std::string best_id;
    int best = 0;
    std::unique_ptr<IEngine> best_eng;
    for (const auto &id : EngineRegistry::instance().ids()) {
        auto e = EngineRegistry::instance().create(id);
        if (!e) continue;
        int sc = e->probe(src);
        if (sc > best) {
            best = sc;
            best_id = id;
            best_eng = std::move(e);
        }
    }
    if (!best_eng) {
        _lastError = @"未识别的游戏引擎";
        return nil;
    }
    _holder = std::move(best_eng);
    _cmvs = dynamic_cast<CmvsEngine *>(_holder.get());
    _krkr = dynamic_cast<KrkrEngine *>(_holder.get());
    _ons = dynamic_cast<OnsEngine *>(_holder.get());
    _tyrano = dynamic_cast<TyranoEngine *>(_holder.get());
    _generic = dynamic_cast<GenericEngine *>(_holder.get());
    _cs2 = dynamic_cast<Cs2Engine *>(_holder.get());
    _siglus = dynamic_cast<SiglusEngine *>(_holder.get());
    _sys35 = dynamic_cast<Sys35Engine *>(_holder.get());
    _sys4 = dynamic_cast<Sys4Engine *>(_holder.get());
    _krkrz = dynamic_cast<KrkrzEngine *>(_holder.get());
    _artemis = dynamic_cast<ArtemisEngine *>(_holder.get());
    _bgi = dynamic_cast<BgiEngine *>(_holder.get());
    _pac = dynamic_cast<PacEngine *>(_holder.get());
    _advhd = dynamic_cast<AdvhdEngine *>(_holder.get());
    _yuris = dynamic_cast<YurisEngine *>(_holder.get());
    _renpy = dynamic_cast<RenpyEngine *>(_holder.get());
    _haison = dynamic_cast<HaisonEngine *>(_holder.get());
    if (_cmvs) {
        _cmvs->set_cn_patch(useCnPatch != NO);
        _cmvs->set_glyph_raster(make_ios_glyph_raster());
    }
    if (_krkr) _krkr->set_glyph_raster(make_ios_krkr_glyph_raster());
    if (_ons) _ons->set_glyph_raster(make_ios_soft_glyph_raster());
    if (_tyrano) _tyrano->set_glyph_raster(make_ios_soft_glyph_raster());
    if (_generic) _generic->set_glyph_raster(make_ios_soft_glyph_raster());
    if (_cs2) _cs2->set_glyph_raster(make_ios_soft_glyph_raster());
    // Siglus 必须注入 face-aware 的字体光栅，字体切换才会在 iOS 画面真实生效
    if (_siglus) _siglus->set_font_raster(make_ios_siglus_font_raster());
    if (_sys35) _sys35->set_glyph_raster(make_ios_soft_glyph_raster());
    if (_sys4) _sys4->set_glyph_raster(make_ios_soft_glyph_raster());
    // Artemis：artemis_engine.h 签名为 SoftGlyphRaster（Unicode 码点 + 字号 → SoftGlyph）
    if (_artemis) _artemis->set_glyph_raster(make_ios_soft_glyph_raster());
    if (_bgi) _bgi->set_glyph_raster(make_ios_soft_glyph_raster());
    if (_pac) _pac->set_glyph_raster(make_ios_soft_glyph_raster());
    if (_advhd) _advhd->set_glyph_raster(make_ios_soft_glyph_raster());
    if (_yuris) _yuris->set_glyph_raster(make_ios_soft_glyph_raster());
    if (_renpy) _renpy->set_glyph_raster(make_ios_soft_glyph_raster());
    if (_haison) _haison->set_glyph_raster(make_ios_soft_glyph_raster());
    if (_krkrz) {
        SoftGlyphRaster base = make_ios_soft_glyph_raster();
        _krkrz->set_glyph_raster([base](uint32_t cp, int size, KrkrzEngine::Glyph &g) -> bool {
            SoftGlyph sg;
            if (!base(cp, size, sg)) return false;
            g.width = sg.width;
            g.height = sg.height;
            g.advance = size;
            g.alpha = sg.alpha;
            return true;
        });
    }
    VGApplyFontSettings();
    _serial = 0;
    _configSummary = @"";
    return self;
}

- (BOOL)startGame:(NSString * _Nullable * _Nullable)errorOut {
    if (!_holder) {
        if (errorOut) *errorOut = @"游戏引擎未创建";
        return NO;
    }
    VGInstallGameConfigLogSinkOnce();
    // ---- R8-IOS-2：每游戏外置配置（vgemu_config.json + VGEMU_TEXT_ENCODING / VGEMU_FONT_FILE env）----
    // 只读，不写游戏目录。env 由 App 在会话创建前 setenv（VGApplyGameAssistEnvironment），这里实时 getenv；
    // 优先级（core）：游戏内/引擎显式 > json 显式字段 > env 兜底 > 自动检测。
    const vgemu::GameConfigEnv cfgEnv = vgemu::game_config_env_from_process();
    vgemu::VgemuConfig cfg;
    const bool cfg_ok = vgemu::load_vgemu_config(_root, cfg, &cfgEnv);
    // 字体交接：解析外置字体文件（json > env）→ 交给 iOS CoreText 字形光栅（GlyphRaster 的全局外置字体，
    // 由 GlyphRaster 内部按「游戏内明确字体优先、外置文件作首选/缺字回退、字体方案 preset 次选」处理）。
    // 未配置或解析失败时传空串，清掉上一局的外置字体，避免跨游戏串字体。
    std::string fontPath, fontErr, fontState = "none";
    if (cfg_ok && cfg.text.has_font_file) {
        if (vgemu::game_config_resolve_font(cfg, _root, fontPath, &fontErr)) {
            fontState = "handed-off";
        } else {
            fontState = "ignored: " + (fontErr.empty() ? std::string("resolve failed") : fontErr);
            fontPath.clear();
        }
    }
    vgemu::set_ios_font_file_path(fontPath);
    const bool fontLoaded = vgemu::ios_font_file_loaded();
    // 解析成功但 CoreText 注册失败（魔数/大小/无 face 等）时以 GlyphRaster 的 loaded 结果为准，日志见 [ios.font]。
    if (!fontPath.empty() && !fontLoaded) fontState = "handoff-failed";
    _configSummary = VGConfigSummaryMake(_root, cfg, cfg_ok, cfgEnv, fontPath, fontState, fontLoaded);
    NSDictionary<NSString *, id> *summaryLog = @{
        @"encoding": cfg.text.has_encoding ? VGStringFromUTF8(cfg.text.encoding_name) : @"auto",
        @"encodingSource": VGStringFromUTF8(cfg.text.encoding_source),
        @"fontSource": VGStringFromUTF8(cfg.text.font_source),
        @"fontPath": fontPath.empty() ? @"none" : VGStringFromUTF8(fontPath),
        @"fontState": VGStringFromUTF8(fontState),
        @"fontLoaded": @(fontLoaded),
        @"fontName": VGStringFromUTF8(vgemu::ios_font_file_name()),
        @"envEncoding": cfgEnv.text_encoding.empty() ? @"none" : VGStringFromUTF8(cfgEnv.text_encoding),
        @"envFontFile": cfgEnv.font_file.empty() ? @"none" : VGStringFromUTF8(cfgEnv.font_file),
    };
    NSLog(@"[vgemu.config] %@ %@", _configSummary, summaryLog);
    if (!cfg_ok) {
        // 非法 vgemu_config.json：按 game_config 契约报告诊断并停止启动（core 引擎 start() 同样会拒绝）。
        NSString *detail = VGStringFromUTF8(cfg.error.empty() ? std::string("配置文件内容非法") : cfg.error);
        _lastError = [NSString stringWithFormat:@"外置配置错误（vgemu_config.json）：%@", detail];
        if (errorOut) *errorOut = _lastError;
        return NO;
    }
    try {
        GameSource src = make_dir_source(_root);
        std::string err;
        if (!_holder->start(src, &err)) {
            _lastError = VGStringFromUTF8(err);
            if (_lastError.length == 0) _lastError = @"游戏启动失败";
            if (errorOut) *errorOut = _lastError;
            return NO;
        }
        // 真实交互：关闭自动点击
        if (_cmvs && _cmvs->vm()) _cmvs->vm()->auto_click = false;
        if (_ons) _ons->set_auto_click(false);
        if (_tyrano) _tyrano->set_auto_click(false);
        if (_generic) _generic->set_auto_click(false);
        if (_cs2) _cs2->set_auto_click(false);
        if (_siglus) _siglus->set_auto_click(false);
        if (_sys35) _sys35->set_auto_click(false);
        if (_sys4) _sys4->set_auto_click(false);
        if (_yuris) _yuris->set_auto_click(false);
        if (_renpy) _renpy->set_auto_click(false);
        if (_artemis) {
            _artemis->set_auto_click(false);
            _artemis->set_wait_skippable(true);  // 交互式触屏：点击可跳过计时等待（与桌面默认一致）
        }
        _lastError = @"";
        return YES;
    } catch (const std::exception &e) {
        _lastError = [NSString stringWithFormat:@"游戏启动异常：%s", e.what()];
        if (errorOut) *errorOut = _lastError;
        return NO;
    } catch (...) {
        _lastError = @"游戏启动发生未知异常";
        if (errorOut) *errorOut = _lastError;
        return NO;
    }
}

- (BOOL)stepFrame:(int * _Nullable)rateOut channels:(int * _Nullable)channelsOut {
    if (!_holder) return NO;
    try {
        _frame = Frame{};
        _audio = AudioChunk{};
        if (!_holder->step(_frame, _audio)) {
            std::string e = _holder->last_error();
            _lastError = VGStringFromUTF8(e);
            if (_lastError.length == 0) _lastError = @"游戏运行失败";
            return NO;
        }
    } catch (const std::exception &e) {
        _lastError = [NSString stringWithFormat:@"游戏运行异常：%s", e.what()];
        return NO;
    } catch (...) {
        _lastError = @"游戏运行发生未知异常";
        return NO;
    }
    if (rateOut) *rateOut = _audio.sample_rate > 0 ? _audio.sample_rate : 44100;
    if (channelsOut) *channelsOut = _audio.channels > 0 ? _audio.channels : 2;
    ++_serial;
    return YES;
}

- (const void *)framePixels { return _frame.rgba.empty() ? NULL : _frame.rgba.data(); }
- (int)frameWidth { return _frame.width; }
- (int)frameHeight { return _frame.height; }
- (int)frameSerial { return _serial; }
- (BOOL)exited {
    return (_cmvs && _cmvs->exited()) || (_krkr && _krkr->exited()) || (_ons && _ons->exited()) ||
           (_tyrano && _tyrano->exited()) || (_generic && _generic->exited()) || (_cs2 && _cs2->exited()) ||
           (_siglus && _siglus->exited()) || (_sys35 && _sys35->exited()) || (_sys4 && _sys4->exited()) ||
           (_krkrz && _krkrz->exited()) || (_artemis && _artemis->exited()) ||
           (_bgi && _bgi->exited()) || (_pac && _pac->exited()) || (_advhd && _advhd->exited()) ||
           (_yuris && _yuris->exited()) || (_renpy && _renpy->exited()) || (_haison && _haison->exited());
}
- (int)cursorId { return (_cmvs && _cmvs->vm()) ? _cmvs->vm()->cursor_id : 0; }
- (const void *)audioPcm { return _audio.pcm.empty() ? NULL : _audio.pcm.data(); }
- (NSUInteger)audioSamples { return (NSUInteger)_audio.pcm.size(); }
- (NSString *)lastError { return _lastError ?: @""; }
- (NSString *)configSummary { return _configSummary ?: @""; }

- (void)setPointerX:(int)x y:(int)y {
    if (_cmvs && _cmvs->vm()) _cmvs->vm()->set_pointer(x, y);
    else if (_krkr) _krkr->set_pointer(x, y);
    else if (_ons) _ons->set_pointer(x, y);
    else if (_tyrano) _tyrano->set_pointer(x, y);
    else if (_generic) _generic->set_pointer(x, y);
    else if (_cs2) _cs2->set_pointer(x, y);
    else if (_siglus) _siglus->set_pointer(x, y);
    else if (_sys35) _sys35->set_pointer(x, y);
    else if (_sys4) _sys4->set_pointer(x, y);
    else if (_krkrz) _krkrz->set_pointer(x, y);
    else if (_artemis) _artemis->set_pointer(x, y);
    else if (_bgi) _bgi->set_pointer(x, y);
    else if (_pac) _pac->set_pointer(x, y);
    else if (_advhd) _advhd->set_pointer(x, y);
    else if (_yuris) _yuris->set_pointer(x, y);
    else if (_renpy) _renpy->set_pointer(x, y);
    else if (_haison) _haison->set_pointer(x, y);
}
- (void)pressAction:(int)action down:(BOOL)down {
    if (_cmvs && _cmvs->vm()) _cmvs->vm()->press(action, down);
    else if (_krkr) _krkr->input(action, down);
    else if (_ons) _ons->input(action, down);
    else if (_tyrano) _tyrano->input(action, down);
    else if (_generic) _generic->input(action, down);
    else if (_cs2) _cs2->input(action, down);
    else if (_siglus) _siglus->input(action, down);
    else if (_sys35) _sys35->input(action, down);
    else if (_sys4) _sys4->input(action, down);
    else if (_krkrz) _krkrz->input(action, down);
    else if (_artemis) _artemis->input(action, down);
    else if (_bgi) _bgi->input(action, down);
    else if (_pac) _pac->input(action, down);
    else if (_advhd) _advhd->input(action, down);
    else if (_yuris) _yuris->input(action, down);
    else if (_renpy) _renpy->input(action, down);
    else if (_haison) _haison->input(action, down);
}
- (void)pressFunctionKey:(int)key {
    if (_cmvs && _cmvs->vm()) _cmvs->vm()->press_function_key(key);
    else if (_krkr && key >= 1 && key <= 12) {
        _krkr->input(0x6f + key, true);
        _krkr->input(0x6f + key, false);
    }
    // KrkrZ：input(0) 推进；功能键映射与 krkr 相同的 0x6f+N（引擎忽略未支持键）
    else if (_krkrz && key >= 1 && key <= 12) {
        _krkrz->input(0x6f + key, true);
        _krkrz->input(0x6f + key, false);
    }
    // Siglus：功能键 9 = 循环字体（与桌面 F9 对应）
    else if (_siglus && key == 9) {
        _siglus->input(9, true);
        _siglus->input(9, false);
    }
    // Artemis：artemis_engine.h 只有 input(action, down)，没有 press_function_key；
    // 自动/跳过由 UI 按钮（adv_auto / adv_skip）点击切换，功能键不做映射，避免误推进对白。
    else if (_artemis) {
        (void)key;
    }
    else if (_bgi || _pac || _advhd || _yuris || _renpy || _haison) {
        (void)key;
    }
}

@end

extern "C" NSDictionary<NSString *, id> *VGInspectGameConfig(NSString *gameRoot) {
    VGInstallGameConfigLogSinkOnce();
    const std::string root = gameRoot ? std::string(gameRoot.UTF8String ?: "") : std::string();
    const vgemu::GameConfigEnv env = vgemu::game_config_env_from_process();
    vgemu::VgemuConfig cfg;
    const bool loaded = vgemu::load_vgemu_config(root, cfg, &env);
    std::string fontPath, fontErr;
    bool fontResolved = false;
    if (loaded && cfg.text.has_font_file) {
        fontResolved = vgemu::game_config_resolve_font(cfg, root, fontPath, &fontErr);
    }
    NSMutableArray<NSString *> *notes = [NSMutableArray array];
    for (const auto &n : cfg.notes) [notes addObject:VGStringFromUTF8(n)];
    return @{
        @"root": gameRoot ?: @"",
        @"loaded": @(loaded),
        @"present": @(cfg.present),
        @"valid": @(cfg.valid),
        @"path": VGStringFromUTF8(cfg.path),
        @"error": VGStringFromUTF8(cfg.error),
        @"encodingConfigured": @(cfg.text.has_encoding),
        @"encodingName": cfg.text.has_encoding ? VGStringFromUTF8(cfg.text.encoding_name) : @"auto",
        @"encodingSource": VGStringFromUTF8(cfg.text.encoding_source),
        @"fontConfigured": @(cfg.text.has_font_file),
        @"fontFile": VGStringFromUTF8(cfg.text.font_file),
        @"fontSource": VGStringFromUTF8(cfg.text.font_source),
        @"fontResolved": @(fontResolved),
        @"fontPath": VGStringFromUTF8(fontPath),
        @"fontError": VGStringFromUTF8(fontErr),
        @"envEncoding": VGStringFromUTF8(env.text_encoding),
        @"envFontFile": VGStringFromUTF8(env.font_file),
        @"engineCoverage": @"16/17 core 引擎 start() 已接 game_config（generic 未接）；CoreBridge 负责校验/诊断与字体文件交接",
        @"notes": notes,
    };
}

extern "C" NSString * _Nullable VGDecodeGameText(NSString *gameRoot, NSData *data,
                                                 NSString * _Nullable * _Nullable usedEncodingOut,
                                                 NSString * _Nullable * _Nullable errorOut) {
    VGInstallGameConfigLogSinkOnce();
    if (usedEncodingOut) *usedEncodingOut = nil;
    if (errorOut) *errorOut = nil;
    if (!data) {
        if (errorOut) *errorOut = @"文本数据为空";
        return nil;
    }
    const std::string root = gameRoot ? std::string(gameRoot.UTF8String ?: "") : std::string();
    vgemu::VgemuConfig cfg;
    if (!vgemu::load_vgemu_config(root, cfg)) {
        if (errorOut) {
            *errorOut = [NSString stringWithFormat:@"外置配置错误（vgemu_config.json）：%@",
                         VGStringFromUTF8(cfg.error.empty() ? std::string("配置文件内容非法") : cfg.error)];
        }
        return nil;
    }
    const uint8_t *bytes = data.length > 0 ? (const uint8_t *)data.bytes : (const uint8_t *)"";
    std::string out, derr;
    vgemu::TextEncoding used = vgemu::TextEncoding::Unknown;
    const bool ok = vgemu::game_config_decode_text(cfg, bytes, (size_t)data.length, out, &used, &derr);
    if (usedEncodingOut) {
        const char *name = vgemu::text_encoding_name(used);
        *usedEncodingOut = name ? VGStringFromUTF8(name) : @"unknown";
    }
    if (!ok) {
        // 严格解码失败：不回退到其他编码，只给出诊断（调用方决定如何展示/降级）。
        if (errorOut) {
            *errorOut = [NSString stringWithFormat:@"文本解码失败：%@",
                         VGStringFromUTF8(derr.empty() ? std::string("无法按配置编码严格解码") : derr)];
        }
        return nil;
    }
    NSString *decoded = [[NSString alloc] initWithBytes:out.data() length:out.size() encoding:NSUTF8StringEncoding];
    if (!decoded) {
        if (errorOut) *errorOut = @"文本解码失败：结果不是合法 UTF-8";
        return nil;
    }
    return decoded;
}

NSArray<NSDictionary<NSString *, id> *> *VGScanLibrary(NSString *libraryRoot) {
    NSMutableArray *arr = [NSMutableArray array];
    if (!libraryRoot) return arr;
    VGInstallGameConfigLogSinkOnce();
    for (const auto &g : scan_library(std::string(libraryRoot.UTF8String))) {
        // R8-IOS-2：非 UTF-8 标题按该游戏 game_config 的显式编码严格解码；UTF-8 标题保持原路径。
        NSString *title = VGDecodeLibraryTitle(g.title, g.path);
        NSString *path = [NSString stringWithUTF8String:g.path.c_str()] ?: @"";
        NSString *engine = [NSString stringWithUTF8String:g.engine.c_str()] ?: @"";
        [arr addObject:@{
            @"title": title,
            @"path": path,
            @"engine": engine,
            @"score": @(g.score),
        }];
    }
    return arr;
}

BOOL VGImportArchive(NSString *archivePath, NSString *libraryRoot, NSString * _Nullable * _Nullable errorOut) {
    return VGImportArchiveEx(archivePath, libraryRoot, nil, errorOut) == VGImportStatusOk;
}

VGImportStatus VGImportArchiveEx(NSString *archivePath, NSString *libraryRoot, NSString * _Nullable password,
                                 NSString * _Nullable * _Nullable errorOut) {
    if (!archivePath || !libraryRoot) {
        if (errorOut) *errorOut = @"导入参数无效";
        return VGImportStatusFailed;
    }
    try {
        std::string err;
        std::string pwd = password ? std::string(password.UTF8String) : std::string();
        LibraryGame out;
        ImportStatus st = import_archive(std::string(archivePath.UTF8String), std::string(libraryRoot.UTF8String), &out,
                                         &err, pwd);
        if (st != ImportStatus::Ok) {
            if (errorOut) *errorOut = [NSString stringWithUTF8String:err.c_str()] ?: @"导入失败";
        }
        switch (st) {
            case ImportStatus::Ok: return VGImportStatusOk;
            case ImportStatus::NeedPassword: return VGImportStatusNeedPassword;
            case ImportStatus::BadPassword: return VGImportStatusBadPassword;
            case ImportStatus::Unsupported: return VGImportStatusUnsupported;
            default: return VGImportStatusFailed;
        }
    } catch (const std::exception &e) {
        if (errorOut) *errorOut = [NSString stringWithFormat:@"导入异常：%s", e.what()];
        return VGImportStatusFailed;
    } catch (...) {
        if (errorOut) *errorOut = @"导入发生未知异常";
        return VGImportStatusFailed;
    }
}

BOOL VGRunCatchingExceptions(void (^block)(void), NSString * _Nullable * _Nullable errorOut) {
    @try {
        block();
        return YES;
    } @catch (NSException *e) {
        if (errorOut) *errorOut = [NSString stringWithFormat:@"内部异常：%@：%@", e.name, e.reason ?: @""];
        return NO;
    }
}
