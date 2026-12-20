// VGEmu iOS — Swift ↔ C++ core 桥接（ObjC++）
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
