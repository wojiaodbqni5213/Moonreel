// VGEmu iOS — Swift ↔ C++ core 桥接实现（ObjC++）
#import "CoreBridge.h"

#include <memory>
#include <string>
#include <vector>

#include "GlyphRaster.h"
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
    return self;
}

- (BOOL)startGame:(NSString * _Nullable * _Nullable)errorOut {
    if (!_holder) {
        if (errorOut) *errorOut = @"游戏引擎未创建";
        return NO;
    }
    try {
        GameSource src = make_dir_source(_root);
        std::string err;
        if (!_holder->start(src, &err)) {
            _lastError = [NSString stringWithUTF8String:err.c_str()] ?: @"游戏启动失败";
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
            _lastError = [NSString stringWithUTF8String:e.c_str()] ?: @"游戏运行失败";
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

NSArray<NSDictionary<NSString *, id> *> *VGScanLibrary(NSString *libraryRoot) {
    NSMutableArray *arr = [NSMutableArray array];
    if (!libraryRoot) return arr;
    for (const auto &g : scan_library(std::string(libraryRoot.UTF8String))) {
        NSString *title = [NSString stringWithUTF8String:g.title.c_str()] ?: @"";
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
