// Moonreel iOS — Swift ↔ C++ core 桥接（ObjC++）
#import <Foundation/Foundation.h>
#include <stdint.h>

NS_ASSUME_NONNULL_BEGIN

#ifdef __cplusplus
extern "C" {
#endif
void VGApplyFontSettings(void);
// 每游戏外置字体辅助：按 root 计算有效的 iOS 字形回退字体（游戏内显式字体优先；不改游戏文件）
void VGApplyFontSettingsForRoot(NSString *_Nullable root);
// R6-01 外置辅助环境变量通道：启动前设置/清理 VGEMU_TEXT_ENCODING 与 VGEMU_FONT_FILE；
// 参数为 nil 或空串时 unset；返回实际设置的环境变量个数（0/1/2）。
int32_t VGApplyGameAssistEnvironment(NSString *_Nullable encoding, NSString *_Nullable fontFile);
// R8-IOS-2 每游戏 game_config 消费（vgemu_config.json + 外置 env VGEMU_TEXT_ENCODING / VGEMU_FONT_FILE）：
// 只读诊断快照（不写游戏目录）。键：root/loaded/present/valid/path/error/encodingConfigured/encodingName/
// encodingSource/fontConfigured/fontFile/fontSource/fontResolved/fontPath/fontError/envEncoding/envFontFile/notes。
NSDictionary<NSString *, id> *VGInspectGameConfig(NSString *gameRoot);
// 用该游戏的 game_config 严格解码原始文本字节（json 显式编码 > env 兜底 > 自动严格检测）；
// 显式编码失败不回退：返回 nil，usedEncodingOut 给出尝试的编码名，errorOut 给出中文前缀 + 原始诊断。
NSString *_Nullable VGDecodeGameText(NSString *gameRoot, NSData *data,
                                     NSString *_Nullable *_Nullable usedEncodingOut,
                                     NSString *_Nullable *_Nullable errorOut);
// R9-IOS-BRIDGE 外部数据层（App 文档目录 OverlayAssist，经 Swift @objc VGOverlayLookup 只读查询；不写游戏目录）：
// 只读快照。键：root/hasOverlay/layerCount/summary。
NSDictionary<NSString *, id> *VGInspectOverlay(NSString *gameRoot);
// 按相对路径解析外部数据层中的只读文件绝对路径；未命中返回 nil（调用方回退原游戏目录）。
NSString *_Nullable VGResolveOverlayPath(NSString *gameRoot, NSString *relativePath);
#ifdef __cplusplus
}
#endif

// 单个游戏会话：持有 CmvsEngine，主线程调用 step，输入事件也由主线程调用
@interface VGGameSession : NSObject
- (nullable instancetype)initWithRoot:(NSString *)root;
// useCnPatch=NO 时按原版日文运行（不加载 mai/sc 与 mai/pic）
- (nullable instancetype)initWithRoot:(NSString *)root useCnPatch:(BOOL)useCnPatch;
- (BOOL)startGame:(NSString *_Nullable *_Nullable)errorOut;

// 推进一帧（同时产生 framePixels 与 audioPcm）
- (BOOL)stepFrame:(int *_Nullable)rateOut channels:(int *_Nullable)channelsOut;

@property (nonatomic, readonly) const void * _Nullable framePixels;  // RGBA8, frameWidth*frameHeight*4
@property (nonatomic, readonly) int frameWidth;
@property (nonatomic, readonly) int frameHeight;
@property (nonatomic, readonly) int frameSerial;
@property (nonatomic, readonly) BOOL exited;
@property (nonatomic, readonly) int cursorId;
@property (nonatomic, readonly) const void * _Nullable audioPcm;  // int16 交错采样
@property (nonatomic, readonly) NSUInteger audioSamples;        // int16 样本数（含声道）
@property (nonatomic, copy, readonly) NSString *lastError;
// R8-IOS-2：最近一次 startGame 时 CoreBridge 侧加载/交接的 per-game 配置摘要（日志键 [vgemu.config]）。
// 引擎 start() 内部对同一份 vgemu_config.json + env 的消费结果以 core 的 [vgemu_config] 日志为准。
@property (nonatomic, copy, readonly) NSString *configSummary;

// R9-IOS-BRIDGE：外部数据层只读状态（会话创建时经 VGOverlayLookup 探测）。
// 存在外部数据层时，probe/start 的 GameSource 先按相对路径读 overlay，未命中回退游戏目录；不写游戏目录。
// 日志键：[vgemu.overlay]。
@property (nonatomic, readonly) NSInteger overlayLayerCount;
@property (nonatomic, copy, readonly) NSString *overlaySummary;
@property (nonatomic, readonly) NSUInteger overlayHits;

// R9-IOS-BRIDGE：过场视频 URL 转发（供 VGVideoOutput / GameController 轮询；只记录请求，不自行播放）：
//   - requestVideoPlaybackAtPath:loop:muted: 入队（空路径忽略）；
//   - pendingVideoURL 取队首并出队（读后清空；无请求返回 nil），读取时同步更新 pendingVideoLoop/pendingVideoMuted；
//   - 播放结束或停止后由 Swift 侧回调 videoPlaybackDidFinish（清活动项并计数）。日志键：[vgemu.video]。
@property (nonatomic, copy, readonly) NSString *_Nullable pendingVideoURL;
@property (nonatomic, readonly) BOOL pendingVideoLoop;
@property (nonatomic, readonly) BOOL pendingVideoMuted;
@property (nonatomic, readonly) NSUInteger videoRequestCount;
@property (nonatomic, readonly) NSUInteger videoFinishedCount;
- (void)requestVideoPlaybackAtPath:(NSString *)path loop:(BOOL)loop muted:(BOOL)muted;
- (void)videoPlaybackDidFinish;
// 相对路径解析（只读）：overlay 命中优先，其次游戏目录内普通文件；均为绝对路径，不存在返回 nil。
- (NSString *_Nullable)resolveFileAtRelativePath:(NSString *)relativePath;

- (void)setPointerX:(int)x y:(int)y;
- (void)pressAction:(int)action down:(BOOL)down;
- (void)pressFunctionKey:(int)key;
@end

// 游戏库：扫描 / 导入压缩包（zip / rar / 7z / tar / gz / xz，调用 core library）
// 注意：必须用 extern "C"，否则 ObjC++ 下按 C++ 名字修饰导出，Swift 找不到符号
#ifdef __cplusplus
extern "C" {
#endif
NSArray<NSDictionary<NSString *, id> *> *VGScanLibrary(NSString *libraryRoot);
BOOL VGImportArchive(NSString *archivePath, NSString *libraryRoot, NSString *_Nullable *_Nullable errorOut);

// 导入结果码（与 core ImportStatus 对应）
typedef NS_ENUM(NSInteger, VGImportStatus) {
    VGImportStatusOk = 0,
    VGImportStatusFailed = 1,
    VGImportStatusNeedPassword = 2,
    VGImportStatusBadPassword = 3,
    VGImportStatusUnsupported = 4,
};
// 支持密码的导入（加密 rar / zip ZipCrypto）；password 传 nil 或空串表示无密码
VGImportStatus VGImportArchiveEx(NSString *archivePath, NSString *libraryRoot, NSString *_Nullable password,
                                 NSString *_Nullable *_Nullable errorOut);
// 捕获 ObjC 异常（Swift 的 try/catch 抓不到 NSException）
BOOL VGRunCatchingExceptions(void (^block)(void), NSString *_Nullable *_Nullable errorOut);
#ifdef __cplusplus
}
#endif

NS_ASSUME_NONNULL_END
