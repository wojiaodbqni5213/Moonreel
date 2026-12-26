// Moonreel iOS — Swift ↔ C++ core 桥接实现（ObjC++）
#import "CoreBridge.h"

#import <dispatch/dispatch.h>

#include <sys/stat.h>

#include <atomic>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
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
#include "vgemu/qlie_engine.h"
#include "vgemu/blackcyc_engine.h"
// R11-05：R10 新增四引擎（tanuki / leaf / silkyplus / moonstone）补 iOS 桥接（R11-04 静态发现 F1）
#include "vgemu/tanuki_engine.h"
#include "vgemu/leaf_engine.h"
#include "vgemu/silkyplus_engine.h"
#include "vgemu/moonstone_engine.h"
#include "vgemu/audio_codecs.h"
#include "vgemu/mpeg_video.h"
#include "vgemu/webm_demux.h"

using namespace vgemu;

// ---------------------------------------------------------------------------
// R9-IOS-BRIDGE：外部数据层（OverlayAssist）+ 过场视频 URL 转发
//   - Swift 侧 @objc(VGOverlayLookup)（ImportSupport.swift）是只读查询入口；这里仅声明 selector 直接消息发送。
//     类由 Swift 运行时注册；若某构建裁剪了该文件，发给 nil 类返回 0/nil，自动降级为无 overlay。
//   - 会话 GameSource：有 overlay 时「先读 overlay，未命中回退游戏目录」，与 make_dir_source 语义一致（只读）。
//   - 过场视频：CoreBridge 只做 URL 请求队列转发（入队 / 取队首出队 / 结束回调），实际播放由 Swift
//     VGVideoOutput（AVPlayer / AVSampleBufferDisplayLayer）负责；不写游戏目录。
// ---------------------------------------------------------------------------
@interface VGOverlayLookup : NSObject
+ (BOOL)hasOverlayForGameRoot:(NSString *)gameRoot;
+ (NSString * _Nullable)resolvePathForGameRoot:(NSString *)gameRoot relativePath:(NSString *)relativePath;
+ (NSInteger)layerCountForGameRoot:(NSString *)gameRoot;
+ (NSString *)overlaySummaryForGameRoot:(NSString *)gameRoot;
@end

static NSString *VGStringFromUTF8(const std::string &s);  // 定义见下方 R8 辅助

struct VGOverlayStats {
    std::atomic<uint64_t> hits{0};     // overlay read_file 命中次数
    std::atomic<uint64_t> lookups{0};  // 实际向 VGOverlayLookup 查询的次数（去重后）
    std::mutex mu;
    std::unordered_map<std::string, std::string> cache;  // rel -> overlay 绝对路径（"" = 未命中）
};

struct VGVideoRequest {
    std::string path;
    bool loop = false;
    bool muted = false;
};

static BOOL VGOverlayHasLayer(NSString * _Nullable root) {
    if (!root || root.length == 0) return NO;
    return [VGOverlayLookup hasOverlayForGameRoot:root] ? YES : NO;
}

static NSString * _Nullable VGOverlayResolve(NSString * _Nullable root, const std::string &rel) {
    if (rel.empty() || !root || root.length == 0) return nil;
    NSString *relNS = VGStringFromUTF8(rel);
    if (relNS.length == 0) return nil;
    return [VGOverlayLookup resolvePathForGameRoot:root relativePath:relNS];
}

// 带会话级缓存的 overlay 解析：同一相对路径只向 VGOverlayLookup 查询一次（命中/未命中都缓存）。
// 缓存只在本会话生命周期内有效（App 内 OverlayAssist 安装层后需重进游戏会话才可见）。
static std::string VGOverlayResolveCached(NSString *root, const std::string &rel,
                                          const std::shared_ptr<VGOverlayStats> &stats) {
    {
        std::lock_guard<std::mutex> lk(stats->mu);
        auto it = stats->cache.find(rel);
        if (it != stats->cache.end()) return it->second;
    }
    std::string resolved;
    @autoreleasepool {
        NSString *ov = VGOverlayResolve(root, rel);
        if (ov.length > 0) resolved = std::string(ov.UTF8String ?: "");
    }
    stats->lookups.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lk(stats->mu);
    auto ins = stats->cache.emplace(rel, resolved);
    return ins.first->second;
}

// 会话 GameSource：overlayAware 时按相对路径先查 overlay（只读），命中即读 overlay 文件；否则回退 make_dir_source。
static GameSource VGMakeSessionSource(const std::string &root, bool overlayAware,
                                      const std::shared_ptr<VGOverlayStats> &stats) {
    GameSource base = make_dir_source(root);
    if (!overlayAware || !stats) return base;
    NSString *rootNS = VGStringFromUTF8(root);
    GameSource src = base;
    src.read_file = [rootNS, base, stats](const std::string &rel, std::vector<uint8_t> &out) -> bool {
        if (!rel.empty()) {
            std::string p = VGOverlayResolveCached(rootNS, rel, stats);
            std::vector<uint8_t> tmp;
            if (!p.empty() && read_file_utf8(p, tmp)) {
                uint64_t n = stats->hits.fetch_add(1, std::memory_order_relaxed) + 1;
                if (n <= 32) NSLog(@"[vgemu.overlay] hit rel=%@ -> %@", VGStringFromUTF8(rel), VGStringFromUTF8(p));
                out.swap(tmp);
                return true;
            }
        }
        return base.read_file(rel, out);
    };
    src.file_size = [rootNS, base, stats](const std::string &rel, uint64_t &size) -> bool {
        if (!rel.empty()) {
            std::string p = VGOverlayResolveCached(rootNS, rel, stats);
            uint64_t sz = 0;
            if (!p.empty() && file_size_utf8(p, sz)) {
                size = sz;
                return true;
            }
        }
        return base.file_size(rel, size);
    };
    return src;
}

// ---------------------------------------------------------------------------
// R8-IOS-2：per-game game_config 消费（vgemu_config.json + 外置 env 通道）
//   - core 的 17 个引擎中 16 个已在 start() 内调用 load_vgemu_config / game_config_decode_text
//     （R8 时 generic 兜底引擎未接，见 SUMMARY_bridge.md；R9 generic 已由 existing-dev 接入）；iOS CoreBridge 负责：
//       1) startGame 前只读加载并校验配置（非法 json → 中文诊断并停止启动，不静默吞掉）；
//       2) R9：实际调用 GlyphRaster 的 ios_font_load_for_game(root) 完成外置字体解析/交接
//          （json 显式 > 进程 env VGEMU_FONT_FILE（单游戏/全局外置辅助）> 无；未配置/非法即清除，跨局不串字体）；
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
    if (!has("qlie")) {
        reg.add("qlie", "QLIE (Warmth/Ko-Ta)", []() -> std::unique_ptr<IEngine> { return std::make_unique<QlieEngine>(); });
    }
    if (!has("blackcyc")) {
        reg.add("blackcyc", "Black Cyc (SaDistic BlooD)", []() -> std::unique_ptr<IEngine> { return std::make_unique<BlackCycEngine>(); });
    }
    // R11-05：R10 四引擎兜底登记（正常情况下已由各自 REGISTER_ENGINE 静态登记，此处仅防御）
    if (!has("tanuki")) {
        reg.add("tanuki", "TanukiSoft TArc1.10", []() -> std::unique_ptr<IEngine> { return std::make_unique<TanukiEngine>(); });
    }
    if (!has("leaf")) {
        reg.add("leaf", "Leaf / AQUAPLUS (WHITE ALBUM)", []() -> std::unique_ptr<IEngine> { return std::make_unique<LeafEngine>(); });
    }
    if (!has("silkyplus")) {
        reg.add("silkyplus", "Silky's PLUS (FileInfo.xml/ARC/AKB)", []() -> std::unique_ptr<IEngine> { return std::make_unique<SilkyPlusEngine>(); });
    }
    if (!has("moonstone")) {
        reg.add("moonstone", "Moonstone (DATA$TOP)", []() -> std::unique_ptr<IEngine> { return std::make_unique<MoonstoneEngine>(); });
    }
}

// R11-05：平台 action 码 → 文本页引擎的原始按键码。
//   平台约定（与 krkr / siglus / advhd 等一致）：0=左键/确认，1|6=右键/取消，2=上一页，3=下一页，8=自动。
//   tanuki / leaf / silkyplus / moonstone 的 input() 只认原始键码：13/10=Enter，32=Space，27=Esc，38=上，40=下。
//   其余 action 原样透传（这些引擎对未知键码直接忽略，不会误推进对白）。
static int VGTextKeyForAction(int action) {
    switch (action) {
        case 0: return 13;            // 左键 / 确认 → Enter
        case 1: case 6: return 27;    // 右键 / 取消 → Esc（回标题 / 退出信息页）
        case 2: return 38;            // 滚轮上 / 上一页 → Up
        case 3: return 40;            // 滚轮下 / 下一页 → Down
        default: return action;
    }
}

// ---- R12-23：核心引擎日志转发（引擎内部 log_text() → NSLog + App 日志 vgemu.log）----
// 背景：qlie / blackcyc / tanuki / leaf / silkyplus / moonstone / krkr… 的 log_line() 只把行追加到内存缓冲，
//       桌面 harness 直接打印 log_text()，iOS 侧此前无人读取 → 真机 vgemu.log 没有任何引擎日志行
//       （R12-18 清单 H1/H2/H6 预期的 [chara] / voice / [save] slot / [load] VGQL2 / scenario: … overlay= /
//        [vgemu_config] patch-plan: 等行不会出现）。这里在 startGame 之后与每次 stepFrame 之后把新增的完整行转发出去。
static void (^gVGEngineLogSink)(NSString *line) = nil;

void VGSetEngineLogSink(void (^sink)(NSString *line)) {
    gVGEngineLogSink = sink ? [sink copy] : nil;
}

// 只转发以 '\n' 结尾的完整行；游标停在本轮最后一条完整行末尾（半行留到下次，避免重复/截断）。
// 日志被引擎裁剪（size < cursor，如 KrkrHost 的 2000 行 / KrkrzEngine 的 512 行上限）→ 游标对齐到当前长度，本轮不重放旧行。
// 单次最多转发 maxLines 行（余下由后续调用续传），防止长会话一次性灌满 vgemu.log。
static void VGDrainEngineLog(const char *tag, const std::string &log, size_t &cursor, size_t maxLines) {
    if (log.size() < cursor) { cursor = log.size(); return; }
    if (log.size() == cursor) return;
    const size_t lastNl = log.rfind('\n');
    if (lastNl == std::string::npos || lastNl < cursor) return;
    const size_t stop = lastNl + 1;
    NSString *nsTag = [NSString stringWithUTF8String:tag] ?: @"engine";
    size_t pos = cursor;
    size_t emitted = 0;
    while (pos < stop && emitted < maxLines) {
        size_t nl = log.find('\n', pos);
        if (nl == std::string::npos || nl >= stop) nl = stop - 1;
        std::string line = log.substr(pos, nl - pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty()) {
            NSString *s = VGStringFromUTF8(line);
            NSLog(@"[vgemu.engine:%@] %@", nsTag, s);
            void (^sink)(NSString *) = gVGEngineLogSink;
            if (sink) sink(s);
            ++emitted;
        }
        pos = nl + 1;
    }
    cursor = pos;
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
    QlieEngine *_qlie;
    BlackCycEngine *_blackcyc;
    // R11-05：R10 四引擎（Tanuki / Leaf / Silky's PLUS / Moonstone）
    TanukiEngine *_tanuki;
    LeafEngine *_leaf;
    SilkyPlusEngine *_silkyplus;
    MoonstoneEngine *_moonstone;
    // R12-23：引擎日志转发游标（各引擎 log_text() 已转发的字节数；alloc 时零初始化，从 0 开始）
    size_t _krkrLogSent;
    size_t _krkrzLogSent;
    size_t _genericLogSent;
    size_t _cs2LogSent;
    size_t _onsLogSent;
    size_t _tyranoLogSent;
    size_t _artemisLogSent;
    size_t _bgiLogSent;
    size_t _pacLogSent;
    size_t _advhdLogSent;
    size_t _yurisLogSent;
    size_t _renpyLogSent;
    size_t _haisonLogSent;
    size_t _qlieLogSent;
    size_t _blackcycLogSent;
    size_t _tanukiLogSent;
    size_t _leafLogSent;
    size_t _silkyplusLogSent;
    size_t _moonstoneLogSent;
    std::string _root;
    Frame _frame;
    AudioChunk _audio;
    int _serial;
    NSString *_lastError;
    NSString *_configSummary;
    // R9-IOS-BRIDGE：外部数据层 + 过场视频转发
    std::shared_ptr<VGOverlayStats> _overlayStats;
    bool _overlayAware;
    NSInteger _overlayLayerCount;
    NSString *_overlaySummary;
    std::deque<VGVideoRequest> _videoQueue;
    std::string _activeVideoPath;
    bool _pendingVideoLoop;
    bool _pendingVideoMuted;
    uint64_t _videoRequestCount;
    uint64_t _videoFinishedCount;
}

- (nullable instancetype)initWithRoot:(NSString *)root {
    return [self initWithRoot:root useCnPatch:YES];
}

- (nullable instancetype)initWithRoot:(NSString *)root useCnPatch:(BOOL)useCnPatch {
    self = [super init];
    if (!self) return nil;
    _root = std::string(root.UTF8String ?: "");
    // R9-IOS-BRIDGE：外部数据层（OverlayAssist）只读探测（hasOverlay / layerCount / overlaySummary）。
    _overlayStats = std::make_shared<VGOverlayStats>();
    _overlayLayerCount = 0;
    _overlaySummary = @"";
    _videoRequestCount = 0;
    _videoFinishedCount = 0;
    _pendingVideoLoop = false;
    _pendingVideoMuted = false;
    _overlayAware = VGOverlayHasLayer(root) ? true : false;
    if (_overlayAware) {
        _overlayLayerCount = (NSInteger)[VGOverlayLookup layerCountForGameRoot:root];
        _overlaySummary = [VGOverlayLookup overlaySummaryForGameRoot:root] ?: @"";
    }
    NSLog(@"[vgemu.overlay] root=%@ layers=%ld mode=%@ summary=%@", root, (long)_overlayLayerCount,
          _overlayAware ? @"overlay-first" : @"dir-only", _overlaySummary);
    // 第七轮：确保新引擎在注册表中（core 已 REGISTER_ENGINE 时为无操作）
    VGEnsureRound7EnginesRegistered();
    // 遍历已注册引擎按 probe 选最佳（cmvs / krkr / ons / tyrano / 第七轮新引擎）
    // R9：有 overlay 时 probe 也走 overlay 优先的 GameSource（补丁新增/替换的文件参与识别）。
    GameSource src = VGMakeSessionSource(_root, _overlayAware, _overlayStats);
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
    if (_overlayStats) {
        NSLog(@"[vgemu.overlay] probe engine=%@ score=%d hits=%llu lookups=%llu", VGStringFromUTF8(best_id), best,
              (unsigned long long)_overlayStats->hits.load(), (unsigned long long)_overlayStats->lookups.load());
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
    _qlie = dynamic_cast<QlieEngine *>(_holder.get());
    _blackcyc = dynamic_cast<BlackCycEngine *>(_holder.get());
    _tanuki = dynamic_cast<TanukiEngine *>(_holder.get());
    _leaf = dynamic_cast<LeafEngine *>(_holder.get());
    _silkyplus = dynamic_cast<SilkyPlusEngine *>(_holder.get());
    _moonstone = dynamic_cast<MoonstoneEngine *>(_holder.get());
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
    if (_qlie) _qlie->set_glyph_raster(make_ios_soft_glyph_raster());
    if (_blackcyc) _blackcyc->set_glyph_raster(make_ios_soft_glyph_raster());
    // R11-05：R10 四引擎注入 CoreText 软光栅（中文/日文字形由 iOS 字体渲染；不注入则正文无字）
    if (_tanuki) _tanuki->set_glyph_raster(make_ios_soft_glyph_raster());
    if (_leaf) _leaf->set_glyph_raster(make_ios_soft_glyph_raster());
    if (_silkyplus) _silkyplus->set_glyph_raster(make_ios_soft_glyph_raster());
    if (_moonstone) _moonstone->set_glyph_raster(make_ios_soft_glyph_raster());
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

// R12-23：把各核心引擎 log_text() 的新增完整行转发到 NSLog + App 日志（VGSetEngineLogSink）。
//   增量：每引擎一个游标，只发上次之后新增的行；startGame 成功后立即发一次（force:YES，最多 2000 行/引擎），
//   之后每次 stepFrame 发一次（最多 200 行/引擎）。krkr / krkrz 的 log_text() 每次按值重建整段字符串，
//   只在 force 或每 30 帧调用一次。CMVS / Siglus / Sys35 / Sys4 无 log_text() 接口，不在此列。
- (void)forwardEngineLogs:(BOOL)force {
    const size_t cap = force ? 2000 : 200;
    const BOOL slowDue = force || (_serial % 30) == 0;
    if (slowDue && _krkr) { std::string t = _krkr->log_text(); VGDrainEngineLog("krkr", t, _krkrLogSent, cap); }
    if (slowDue && _krkrz) { std::string t = _krkrz->log_text(); VGDrainEngineLog("krkrz", t, _krkrzLogSent, cap); }
    if (_generic) VGDrainEngineLog("generic", _generic->log_text(), _genericLogSent, cap);
    if (_cs2) VGDrainEngineLog("cs2", _cs2->log_text(), _cs2LogSent, cap);
    if (_ons) VGDrainEngineLog("ons", _ons->log_text(), _onsLogSent, cap);
    if (_tyrano) VGDrainEngineLog("tyrano", _tyrano->log_text(), _tyranoLogSent, cap);
    if (_artemis) VGDrainEngineLog("artemis", _artemis->log_text(), _artemisLogSent, cap);
    if (_bgi) VGDrainEngineLog("bgi", _bgi->log_text(), _bgiLogSent, cap);
    if (_pac) VGDrainEngineLog("pac", _pac->log_text(), _pacLogSent, cap);
    if (_advhd) VGDrainEngineLog("advhd", _advhd->log_text(), _advhdLogSent, cap);
    if (_yuris) VGDrainEngineLog("yuris", _yuris->log_text(), _yurisLogSent, cap);
    if (_renpy) VGDrainEngineLog("renpy", _renpy->log_text(), _renpyLogSent, cap);
    if (_haison) VGDrainEngineLog("haison", _haison->log_text(), _haisonLogSent, cap);
    if (_qlie) VGDrainEngineLog("qlie", _qlie->log_text(), _qlieLogSent, cap);
    if (_blackcyc) VGDrainEngineLog("blackcyc", _blackcyc->log_text(), _blackcycLogSent, cap);
    if (_tanuki) VGDrainEngineLog("tanuki", _tanuki->log_text(), _tanukiLogSent, cap);
    if (_leaf) VGDrainEngineLog("leaf", _leaf->log_text(), _leafLogSent, cap);
    if (_silkyplus) VGDrainEngineLog("silkyplus", _silkyplus->log_text(), _silkyplusLogSent, cap);
    if (_moonstone) VGDrainEngineLog("moonstone", _moonstone->log_text(), _moonstoneLogSent, cap);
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
    // R9-IOS-BRIDGE：字体交接改为实际调用 GlyphRaster 的 ios_font_load_for_game(_root)。
    // 该入口按 core game_config 规则解析（json 显式 > 进程 env VGEMU_FONT_FILE（单游戏/全局外置辅助）> 无），
    // 成功 → set_ios_font_file_path(resolved) 并记 `ios.font.game resolved=1`；未配置/非法 → 清除外置字体
    // （跨游戏不串字体）并记 `ios.font.game resolved=0 note=..`。全程只读，不写游戏目录。
    const bool fontOk = vgemu::ios_font_load_for_game(_root);
    const std::string fontPath = vgemu::ios_font_file_path();
    const bool fontLoaded = vgemu::ios_font_file_loaded();
    std::string fontErr, fontState = "none";
    if (fontLoaded) {
        // 解析并成功注册到 CoreText：外置字体生效（无明确游戏字体路径首选，其余作缺字回退）。
        fontState = "handed-off";
    } else if (!fontPath.empty()) {
        // 解析成功但注册失败（魔数/大小/无 face 等）：以 GlyphRaster 的 loaded 结果为准，日志见 [ios.font]。
        fontState = "handoff-failed";
    } else if (cfg_ok && cfg.text.has_font_file) {
        // json 显式指定但解析失败：补一条原因，便于诊断（不改变已清除的状态）。
        std::string ignoredPath;
        vgemu::game_config_resolve_font(cfg, _root, ignoredPath, &fontErr);
        fontState = "ignored: " + (fontErr.empty() ? std::string("resolve failed") : fontErr);
    }
    _configSummary = VGConfigSummaryMake(_root, cfg, cfg_ok, cfgEnv, fontPath, fontState, fontLoaded);
    NSDictionary<NSString *, id> *summaryLog = @{
        @"encoding": cfg.text.has_encoding ? VGStringFromUTF8(cfg.text.encoding_name) : @"auto",
        @"encodingSource": VGStringFromUTF8(cfg.text.encoding_source),
        @"fontSource": VGStringFromUTF8(cfg.text.font_source),
        @"fontPath": fontPath.empty() ? @"none" : VGStringFromUTF8(fontPath),
        @"fontState": VGStringFromUTF8(fontState),
        @"fontResolved": @(fontOk),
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
        // R9：有 overlay 时 start 的 GameSource 同样 overlay 优先、未命中回退游戏目录（只读）。
        GameSource src = VGMakeSessionSource(_root, _overlayAware, _overlayStats);
        std::string err;
        if (!_holder->start(src, &err)) {
            _lastError = VGStringFromUTF8(err);
            if (_lastError.length == 0) _lastError = @"游戏启动失败";
            if (errorOut) *errorOut = _lastError;
            // R12-23：启动失败前引擎已写的日志（[config]/scenario/vm/title/… 诊断）也转发出来
            @autoreleasepool { [self forwardEngineLogs:YES]; }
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
        if (_qlie) _qlie->set_auto_click(false);
        if (_artemis) {
            _artemis->set_auto_click(false);
            _artemis->set_wait_skippable(true);  // 交互式触屏：点击可跳过计时等待（与桌面默认一致）
        }
        _lastError = @"";
        // R12-23：start() 期间的引擎日志（[config] / scenario: … overlay= / vm: loaded … / title / [chara] / …）立即转发
        @autoreleasepool { [self forwardEngineLogs:YES]; }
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
            // R12-23：步进失败时把引擎刚写的诊断行转发出来
            @autoreleasepool { [self forwardEngineLogs:NO]; }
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
    // R12-23：转发本帧新增的引擎日志（增量；krkr / krkrz 每 30 帧一次）
    @autoreleasepool { [self forwardEngineLogs:NO]; }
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
           (_yuris && _yuris->exited()) || (_renpy && _renpy->exited()) || (_haison && _haison->exited()) ||
           (_blackcyc && _blackcyc->exited()) ||
           // R11-05：R10 四引擎中 tanuki / leaf / silkyplus 提供 exited()；MoonstoneEngine 无此接口（不走退出判定）
           (_tanuki && _tanuki->exited()) || (_leaf && _leaf->exited()) || (_silkyplus && _silkyplus->exited());
}
- (int)cursorId { return (_cmvs && _cmvs->vm()) ? _cmvs->vm()->cursor_id : 0; }
- (const void *)audioPcm { return _audio.pcm.empty() ? NULL : _audio.pcm.data(); }
- (NSUInteger)audioSamples { return (NSUInteger)_audio.pcm.size(); }
- (NSString *)lastError { return _lastError ?: @""; }
- (NSString *)configSummary { return _configSummary ?: @""; }

// ---- R9-IOS-BRIDGE：外部数据层只读状态 ----
- (NSInteger)overlayLayerCount { return _overlayLayerCount; }
- (NSString *)overlaySummary { return _overlaySummary ?: @""; }
- (NSUInteger)overlayHits { return (NSUInteger)(_overlayStats ? _overlayStats->hits.load() : 0); }

// ---- R9-IOS-BRIDGE：过场视频 URL 转发（队列，读后清空）----
- (void)requestVideoPlaybackAtPath:(NSString *)path loop:(BOOL)loop muted:(BOOL)muted {
    if (!path || path.length == 0) return;
    VGVideoRequest req;
    req.path = std::string(path.UTF8String ?: "");
    if (req.path.empty()) return;
    req.loop = loop != NO;
    req.muted = muted != NO;
    _videoQueue.push_back(req);
    ++_videoRequestCount;
    NSLog(@"[vgemu.video] enqueue path=%@ loop=%d muted=%d queued=%zu", path, req.loop ? 1 : 0, req.muted ? 1 : 0,
          _videoQueue.size());
}

- (nullable NSString *)pendingVideoURL {
    if (_videoQueue.empty()) return nil;
    VGVideoRequest req = _videoQueue.front();
    _videoQueue.pop_front();
    _activeVideoPath = req.path;
    _pendingVideoLoop = req.loop;
    _pendingVideoMuted = req.muted;
    NSString *url = VGStringFromUTF8(req.path);
    NSLog(@"[vgemu.video] dequeue path=%@ loop=%d muted=%d remaining=%zu", url, req.loop ? 1 : 0, req.muted ? 1 : 0,
          _videoQueue.size());
    return url;
}
- (BOOL)pendingVideoLoop { return _pendingVideoLoop; }
- (BOOL)pendingVideoMuted { return _pendingVideoMuted; }
- (NSUInteger)videoRequestCount { return (NSUInteger)_videoRequestCount; }
- (NSUInteger)videoFinishedCount { return (NSUInteger)_videoFinishedCount; }

- (void)videoPlaybackDidFinish {
    NSString *was = _activeVideoPath.empty() ? @"none" : VGStringFromUTF8(_activeVideoPath);
    _activeVideoPath.clear();
    ++_videoFinishedCount;
    NSLog(@"[vgemu.video] finish path=%@ finished=%llu remaining=%zu", was, (unsigned long long)_videoFinishedCount,
          _videoQueue.size());
}

- (nullable NSString *)resolveFileAtRelativePath:(NSString *)relativePath {
    if (!relativePath || relativePath.length == 0) return nil;
    // 1) 外部数据层（OverlayAssist，只读）优先：经 VGOverlayLookup 解析。
    NSString *rootNS = VGStringFromUTF8(_root);
    NSString *ov = [VGOverlayLookup resolvePathForGameRoot:rootNS relativePath:relativePath];
    if (ov.length > 0) return ov;
    // 2) 回退游戏目录内普通文件（拒绝绝对路径 / ".."）。
    std::string rel(relativePath.UTF8String ?: "");
    if (rel.empty() || rel[0] == '/' || rel.find("..") != std::string::npos) return nil;
    std::string full = _root + "/" + rel;
    struct stat st;
    if (::stat(full.c_str(), &st) == 0 && S_ISREG(st.st_mode)) return VGStringFromUTF8(full);
    return nil;
}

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
    else if (_qlie) _qlie->set_pointer(x, y);
    else if (_blackcyc) _blackcyc->set_pointer(x, y);
    // R11-05：R10 四引擎（Moonstone 会按 800x600 菜单矩形更新 hover）
    else if (_tanuki) _tanuki->set_pointer(x, y);
    else if (_leaf) _leaf->set_pointer(x, y);
    else if (_silkyplus) _silkyplus->set_pointer(x, y);
    else if (_moonstone) _moonstone->set_pointer(x, y);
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
    else if (_qlie) _qlie->input(action, down);
    else if (_blackcyc) _blackcyc->input(action, down);
    // R11-05：R10 四引擎接受原始键码（Enter/Space/Esc/Up/Down），平台 action 码先经 VGTextKeyForAction 转换。
    // 触摸点按（action 0）→ Enter：tanuki/leaf 切标题↔正文；silkyplus 标题→正文→信息页循环；moonstone 标题激活高亮菜单/正文翻页。
    else if (_tanuki) _tanuki->input(VGTextKeyForAction(action), down);
    else if (_leaf) _leaf->input(VGTextKeyForAction(action), down);
    else if (_silkyplus) _silkyplus->input(VGTextKeyForAction(action), down);
    else if (_moonstone) _moonstone->input(VGTextKeyForAction(action), down);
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
    else if (_bgi || _pac || _advhd || _yuris || _renpy || _haison || _qlie || _blackcyc ||
             _tanuki || _leaf || _silkyplus || _moonstone) {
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
        @"overlayLayers": @(VGOverlayHasLayer(gameRoot) ? (NSInteger)[VGOverlayLookup layerCountForGameRoot:(gameRoot ?: @"")] : 0),
        @"overlaySummary": VGOverlayHasLayer(gameRoot) ? ([VGOverlayLookup overlaySummaryForGameRoot:(gameRoot ?: @"")] ?: @"") : @"未安装外部数据层（游戏按原目录运行）",
        @"engineCoverage": @"CoreBridge 负责校验/诊断与字体交接（ios_font_load_for_game）；各引擎 start() 内的 game_config 消费以 core 源码为准（R8 16/17，R9 generic 已由 existing-dev 接入）",
        @"notes": notes,
    };
}

extern "C" NSDictionary<NSString *, id> *VGInspectOverlay(NSString *gameRoot) {
    NSString *root = gameRoot ?: @"";
    BOOL has = VGOverlayHasLayer(root);
    NSInteger layers = has ? (NSInteger)[VGOverlayLookup layerCountForGameRoot:root] : 0;
    NSString *summary = has ? ([VGOverlayLookup overlaySummaryForGameRoot:root] ?: @"") : @"未安装外部数据层（游戏按原目录运行）";
    return @{
        @"root": root,
        @"hasOverlay": @(has),
        @"layerCount": @(layers),
        @"summary": summary,
    };
}

extern "C" NSString * _Nullable VGResolveOverlayPath(NSString *gameRoot, NSString *relativePath) {
    if (!gameRoot || gameRoot.length == 0 || !relativePath || relativePath.length == 0) return nil;
    return [VGOverlayLookup resolvePathForGameRoot:gameRoot relativePath:relativePath];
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

// ============================ R11-IOS-BRIDGE：媒体接线（R11-13） ============================

// R12 修复：这两个 C 函数在 CoreBridge.h 中位于 extern "C" 块之外；.mm 里若按 C++ 链接定义会被改名（__Z25VGDecode…），
// Swift 按 C 名引用 → 链接期 Undefined symbols _VGDecodeWebMAudioAtPath。显式 extern "C" 导出（与头文件注释约定一致）。
extern "C" NSData * _Nullable VGDecodeAudioFileAtPath(NSString *path, int * _Nullable sampleRateOut, int * _Nullable channelsOut,
                                           NSString * _Nullable * _Nullable errorOut) {
    if (!path || path.length == 0) {
        if (errorOut) *errorOut = @"音频解码失败：路径为空";
        return nil;
    }
    @autoreleasepool {
        vgemu::OggPcm pcm;
        std::string err;
        const std::string p(path.UTF8String ?: "");
        const bool ok = vgemu::decode_audio_file_auto(p, pcm, &err);
        if (!ok || pcm.pcm.empty() || pcm.sample_rate <= 0 || pcm.channels <= 0) {
            if (errorOut)
                *errorOut = err.empty() ? @"音频解码失败（格式不支持或解码器不可用）" : VGStringFromUTF8(err);
            return nil;
        }
        if (sampleRateOut) *sampleRateOut = pcm.sample_rate;
        if (channelsOut) *channelsOut = pcm.channels;
        NSLog(@"[vgemu.audio] decode path=%@ sr=%d ch=%d frames=%zu", path.lastPathComponent, pcm.sample_rate,
              pcm.channels, pcm.frames());
        return [NSData dataWithBytes:pcm.pcm.data() length:pcm.pcm.size() * sizeof(int16_t)];
    }
}

// R12：WebM/Matroska A_OPUS 音轨 → libopus 解码 → 交错 int16 PCM（48000Hz）。
// 独立打开一份流式 WebmDemuxer（不触碰主线程播放中的 VGWebMDemuxer），供后台线程调用。
extern "C" NSData * _Nullable VGDecodeWebMAudioAtPath(NSString *path, int * _Nullable sampleRateOut, int * _Nullable channelsOut,
                                           NSString * _Nullable * _Nullable errorOut) {
    if (!path || path.length == 0) {
        if (errorOut) *errorOut = @"WebM 音频解码失败：路径为空";
        return nil;
    }
    @autoreleasepool {
        vgemu::WebmDemuxer dm;
        std::string err;
        const std::string p(path.UTF8String ?: "");
        if (!dm.open_file(p, &err)) {
            if (errorOut) *errorOut = err.empty() ? @"WebM 打开失败" : VGStringFromUTF8(err);
            return nil;
        }
        vgemu::OggPcm pcm;
        if (!vgemu::webm_decode_opus(dm, 0, pcm, 0.0, &err) || pcm.pcm.empty() || pcm.sample_rate <= 0 || pcm.channels <= 0) {
            if (errorOut) *errorOut = err.empty() ? @"WebM 无 A_OPUS 音轨或解码失败" : VGStringFromUTF8(err);
            return nil;
        }
        if (sampleRateOut) *sampleRateOut = pcm.sample_rate;
        if (channelsOut) *channelsOut = pcm.channels;
        NSLog(@"[vgemu.audio] decode webm path=%@ codec=A_OPUS sr=%d ch=%d frames=%zu", path.lastPathComponent,
              pcm.sample_rate, pcm.channels, pcm.frames());
        return [NSData dataWithBytes:pcm.pcm.data() length:pcm.pcm.size() * sizeof(int16_t)];
    }
}

@implementation VGSoftwareVideo {
    std::unique_ptr<vgemu::MpegVideoFile> _mpeg;
    int _decoded;
}

- (nullable instancetype)initWithPath:(NSString *)path error:(NSString *_Nullable *_Nullable)errorOut {
    self = [super init];
    if (!self) return nil;
    _mpeg.reset(new vgemu::MpegVideoFile());
    std::string err;
    if (!path || path.length == 0 || !_mpeg->open_file(std::string(path.UTF8String ?: ""), &err)) {
        if (errorOut) *errorOut = err.empty() ? @"MPEG-1 打开失败" : VGStringFromUTF8(err);
        _mpeg.reset();
        return nil;
    }
    _decoded = 0;
    return self;
}

- (int)width { return _mpeg ? _mpeg->width() : 0; }
- (int)height { return _mpeg ? _mpeg->height() : 0; }
- (double)frameRate { return _mpeg ? _mpeg->fps() : 0.0; }
- (double)durationMs { return _mpeg ? _mpeg->duration_ms() : 0.0; }
- (int)audioSampleRate { return _mpeg ? _mpeg->audio_sample_rate() : 0; }
- (int)decodedFrames { return _decoded; }

- (const void * _Nullable)decodeNextFrameWithError:(NSString *_Nullable *_Nullable)errorOut {
    if (!_mpeg) return NULL;
    std::string err;
    if (!_mpeg->decode_next(&err)) {
        if (errorOut && !err.empty()) *errorOut = VGStringFromUTF8(err);
        return NULL;
    }
    ++_decoded;
    return _mpeg->frame_bgra();
}

- (void)rewind {
    if (_mpeg) {
        _mpeg->rewind();
        _decoded = 0;
    }
}

- (NSData * _Nullable)decodeAllAudioPCM:(int *_Nullable)sampleRateOut
                               channels:(int *_Nullable)channelsOut
                                  error:(NSString *_Nullable *_Nullable)errorOut {
    if (!_mpeg) return nil;
    vgemu::OggPcm pcm;
    std::string err;
    if (!_mpeg->decode_all_audio(pcm, &err) || pcm.pcm.empty() || pcm.sample_rate <= 0 || pcm.channels <= 0) {
        if (errorOut) *errorOut = err.empty() ? @"无 MP2 音轨或音频解码失败" : VGStringFromUTF8(err);
        return nil;
    }
    if (sampleRateOut) *sampleRateOut = pcm.sample_rate;
    if (channelsOut) *channelsOut = pcm.channels;
    return [NSData dataWithBytes:pcm.pcm.data() length:pcm.pcm.size() * sizeof(int16_t)];
}
@end

static const vgemu::WebmTrackInfo *VGWebmTrackOf(const std::unique_ptr<vgemu::WebmDemuxer> &dm, int num) {
    if (!dm || num == 0) return nullptr;
    return dm->find_track((uint32_t)num);
}

@implementation VGWebMDemuxer {
    std::unique_ptr<vgemu::WebmDemuxer> _dm;
    int _vnum;
    int _anum;
}

- (nullable instancetype)initWithPath:(NSString *)path error:(NSString *_Nullable *_Nullable)errorOut {
    self = [super init];
    if (!self) return nil;
    _dm.reset(new vgemu::WebmDemuxer());
    std::string err;
    if (!path || path.length == 0 || !_dm->open_file(std::string(path.UTF8String ?: ""), &err)) {
        if (errorOut) *errorOut = err.empty() ? @"WebM 打开失败" : VGStringFromUTF8(err);
        _dm.reset();
        return nil;
    }
    _vnum = _dm->video_track_number();
    _anum = _dm->audio_track_number();
    return self;
}

- (int)videoTrackNumber { return _vnum; }
- (int)audioTrackNumber { return _anum; }

- (NSString *)videoCodec {
    const vgemu::WebmTrackInfo *t = VGWebmTrackOf(_dm, _vnum);
    return t ? VGStringFromUTF8(t->codec_id) : @"";
}

- (NSString *)videoFourcc {
    const vgemu::WebmTrackInfo *t = VGWebmTrackOf(_dm, _vnum);
    return t ? VGStringFromUTF8(vgemu::webm_codec_fourcc(t->codec_id)) : @"";
}

- (int)videoWidth {
    const vgemu::WebmTrackInfo *t = VGWebmTrackOf(_dm, _vnum);
    return t ? t->width : 0;
}

- (int)videoHeight {
    const vgemu::WebmTrackInfo *t = VGWebmTrackOf(_dm, _vnum);
    return t ? t->height : 0;
}

- (double)videoDefaultDurationMs {
    const vgemu::WebmTrackInfo *t = VGWebmTrackOf(_dm, _vnum);
    return t ? (double)t->default_duration_ns / 1e6 : 0.0;
}

- (NSUInteger)videoPacketCount { return (_dm && _vnum) ? (NSUInteger)_dm->packet_count((uint32_t)_vnum) : 0; }
- (NSUInteger)videoKeyframeCount { return (_dm && _vnum) ? (NSUInteger)_dm->keyframe_count((uint32_t)_vnum) : 0; }
- (BOOL)isStreaming { return (_dm && _dm->is_streaming()) ? YES : NO; }
- (NSUInteger)bufferedBytes { return _dm ? (NSUInteger)_dm->buffered_bytes() : 0; }
- (NSUInteger)indexBytes { return _dm ? (NSUInteger)_dm->index_bytes() : 0; }

- (NSData * _Nullable)videoCodecConfig {
    const vgemu::WebmTrackInfo *t = VGWebmTrackOf(_dm, _vnum);
    if (!t) return nil;
    std::vector<uint8_t> cfg;
    bool ok = false;
    if (t->codec_id == "V_VP9") ok = vgemu::webm_build_vpcC(*t, cfg);
    else if (t->codec_id == "V_AV1") ok = vgemu::webm_build_av1C(*t, cfg);
    if (!ok || cfg.empty()) return nil;
    return [NSData dataWithBytes:cfg.data() length:cfg.size()];
}

- (int)audioSampleRate {
    const vgemu::WebmTrackInfo *t = VGWebmTrackOf(_dm, _anum);
    return t ? (int)(t->sample_rate + 0.5) : 0;
}

- (int)audioChannels {
    const vgemu::WebmTrackInfo *t = VGWebmTrackOf(_dm, _anum);
    return t ? t->channels : 0;
}

- (NSString *)audioCodec {
    const vgemu::WebmTrackInfo *t = VGWebmTrackOf(_dm, _anum);
    return t ? VGStringFromUTF8(t->codec_id) : @"";
}

- (const void * _Nullable)readNextVideoPacket:(int64_t *_Nullable)ptsOut
                                    keyframe:(BOOL *_Nullable)keyOut
                                        size:(size_t *_Nullable)sizeOut
                                       error:(NSString *_Nullable *_Nullable)errorOut {
    if (!_dm || _vnum == 0) return NULL;
    vgemu::WebmPacket p;
    if (!_dm->read_next_track((uint32_t)_vnum, p)) return NULL;
    if (ptsOut) *ptsOut = p.pts_ns;
    if (keyOut) *keyOut = p.keyframe ? YES : NO;
    if (sizeOut) *sizeOut = p.size;
    return p.data;
}

- (const void * _Nullable)readNextAudioPacket:(int64_t *_Nullable)ptsOut
                                        size:(size_t *_Nullable)sizeOut
                                       error:(NSString *_Nullable *_Nullable)errorOut {
    if (!_dm || _anum == 0) return NULL;
    vgemu::WebmPacket p;
    if (!_dm->read_next_track((uint32_t)_anum, p)) return NULL;
    if (ptsOut) *ptsOut = p.pts_ns;
    if (sizeOut) *sizeOut = p.size;
    return p.data;
}

- (void)rewindVideo {
    if (_dm && _vnum) _dm->rewind_track((uint32_t)_vnum);
}
@end
