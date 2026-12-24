// Isolated runtime loader/bridge for Frameworks/libios5s.dylib.
#import "ios5s_bridge.h"
#include <dlfcn.h>
#include <pthread.h>
#include "../engines/ios5s/ios_dylib/ios5s_api.h"

namespace {

struct IOS5sFns {
    void *handle = nullptr;
    decltype(&ios5s_prepare_ipsw) prepare_ipsw = nullptr;
    decltype(&ios5s_prepare_ipsw_ex) prepare_ipsw_ex = nullptr;
    decltype(&ios5s_set_frame_callback) set_frame_callback = nullptr;
    decltype(&ios5s_set_iosurface_callback) set_iosurface_callback = nullptr;
    decltype(&ios5s_set_log_callback) set_log_callback = nullptr;
    decltype(&ios5s_run) run = nullptr;
    decltype(&ios5s_stop) stop = nullptr;
    decltype(&ios5s_send_touch) send_touch = nullptr;
    decltype(&ios5s_send_button) send_button = nullptr;
    decltype(&ios5s_send_touchid_finger) send_touchid_finger = nullptr;
    decltype(&ios5s_send_motion) send_motion = nullptr;
    decltype(&ios5s_set_location) set_location = nullptr;
    decltype(&ios5s_set_app_active) set_app_active = nullptr;
    decltype(&ios5s_memory_pressure) memory_pressure = nullptr;
    decltype(&ios5s_set_battery) set_battery = nullptr;
    decltype(&ios5s_get_guest_tcp_port) get_guest_tcp_port = nullptr;
    decltype(&ios5s_install_bootstrap_arm64) install_bootstrap_arm64 = nullptr;
};

static IOS5sFns g_fns;
static dispatch_once_t g_load_once;
static NSString *g_load_err = nil;

static BOOL ensure_loaded(NSError **outError) {
    dispatch_once(&g_load_once, ^{
        NSString *path = [ClassicIOS5sBridge locateLibraryPath];
        if (!path.length) {
            g_load_err = @"Frameworks/libios5s.dylib not found";
            return;
        }
        void *h = dlopen(path.fileSystemRepresentation, RTLD_NOW | RTLD_LOCAL);
        if (!h) {
            const char *de = dlerror();
            g_load_err = [NSString stringWithFormat:@"dlopen(libios5s.dylib) failed: %s", de ? de : "unknown"];
            return;
        }
        g_fns.handle = h;
        g_fns.prepare_ipsw = (decltype(&ios5s_prepare_ipsw))dlsym(h, "ios5s_prepare_ipsw");
        g_fns.prepare_ipsw_ex = (decltype(&ios5s_prepare_ipsw_ex))dlsym(h, "ios5s_prepare_ipsw_ex");
        g_fns.set_frame_callback = (decltype(&ios5s_set_frame_callback))dlsym(h, "ios5s_set_frame_callback");
        g_fns.set_iosurface_callback = (decltype(&ios5s_set_iosurface_callback))dlsym(h, "ios5s_set_iosurface_callback");
        g_fns.set_log_callback = (decltype(&ios5s_set_log_callback))dlsym(h, "ios5s_set_log_callback");
        g_fns.run = (decltype(&ios5s_run))dlsym(h, "ios5s_run");
        g_fns.stop = (decltype(&ios5s_stop))dlsym(h, "ios5s_stop");
        g_fns.send_touch = (decltype(&ios5s_send_touch))dlsym(h, "ios5s_send_touch");
        g_fns.send_button = (decltype(&ios5s_send_button))dlsym(h, "ios5s_send_button");
        g_fns.send_touchid_finger = (decltype(&ios5s_send_touchid_finger))dlsym(h, "ios5s_send_touchid_finger");
        g_fns.send_motion = (decltype(&ios5s_send_motion))dlsym(h, "ios5s_send_motion");
        g_fns.set_location = (decltype(&ios5s_set_location))dlsym(h, "ios5s_set_location");
        g_fns.set_app_active = (decltype(&ios5s_set_app_active))dlsym(h, "ios5s_set_app_active");
        g_fns.memory_pressure = (decltype(&ios5s_memory_pressure))dlsym(h, "ios5s_memory_pressure");
        g_fns.set_battery = (decltype(&ios5s_set_battery))dlsym(h, "ios5s_set_battery");
        g_fns.get_guest_tcp_port = (decltype(&ios5s_get_guest_tcp_port))dlsym(h, "ios5s_get_guest_tcp_port");
        g_fns.install_bootstrap_arm64 = (decltype(&ios5s_install_bootstrap_arm64))dlsym(h, "ios5s_install_bootstrap_arm64");
        if (!g_fns.prepare_ipsw || !g_fns.run || !g_fns.set_frame_callback) {
            g_load_err = @"libios5s.dylib missing required exported symbols";
            g_fns.handle = nullptr;
        }
    });
    if (!g_fns.handle) {
        if (outError) {
            *outError = [NSError errorWithDomain:@"ClassicIOS5s"
                                            code:1
                                        userInfo:@{NSLocalizedDescriptionKey: g_load_err ?: @"libios5s.dylib unavailable"}];
        }
        return NO;
    }
    return YES;
}

static int progress_trampoline(const char *stage, uint64_t done, uint64_t total, void *ctx) {
    ClassicIOS5sProgressBlock blk = (__bridge ClassicIOS5sProgressBlock)ctx;
    if (!blk) return 1;
    return blk(stage ? [NSString stringWithUTF8String:stage] : @"", done, total) ? 1 : 0;
}

static void frame_trampoline(const uint32_t *px, int w, int h, int stride, void *ctx) {
    ClassicIOS5sFrameBlock blk = (__bridge ClassicIOS5sFrameBlock)ctx;
    if (blk) blk(px, w, h, stride);
}

static void iosurface_trampoline(void *iosurfaceRef, int w, int h, void *ctx) {
    ClassicIOS5sIOSurfaceBlock blk = (__bridge ClassicIOS5sIOSurfaceBlock)ctx;
    if (blk) blk(iosurfaceRef, w, h);
}

}  // namespace

@interface ClassicIOS5sBridge ()
@property (nonatomic, copy, nullable) ClassicIOS5sFrameBlock frameBlock;
@property (nonatomic, copy, nullable) ClassicIOS5sIOSurfaceBlock iosurfaceBlock;
@property (nonatomic, assign) BOOL running;
@end

@implementation ClassicIOS5sBridge

+ (nullable NSString *)locateLibraryPath {
    NSFileManager *fm = [NSFileManager defaultManager];
    NSString *fw = [[NSBundle mainBundle] privateFrameworksPath];
    if (fw.length > 0) {
        NSString *p = [fw stringByAppendingPathComponent:@"libios5s.dylib"];
        if ([fm fileExistsAtPath:p]) return p;
    }
    NSString *res = [[NSBundle mainBundle] resourcePath];
    if (res.length > 0) {
        NSString *p = [res stringByAppendingPathComponent:@"Frameworks/libios5s.dylib"];
        if ([fm fileExistsAtPath:p]) return p;
        p = [res stringByAppendingPathComponent:@"libios5s.dylib"];
        if ([fm fileExistsAtPath:p]) return p;
    }
    NSString *bp = [[NSBundle mainBundle] bundlePath];
    if (bp.length > 0) {
        NSString *p = [bp stringByAppendingPathComponent:@"Frameworks/libios5s.dylib"];
        if ([fm fileExistsAtPath:p]) return p;
    }
    return @"@rpath/libios5s.dylib";
}

+ (BOOL)isEngineAvailable {
    NSFileManager *fm = [NSFileManager defaultManager];
    NSString *p = [self locateLibraryPath];
    return p.length > 0 && ![p hasPrefix:@"@rpath"] && [fm fileExistsAtPath:p];
}

+ (BOOL)prepareIPSWAtPathOrURL:(NSString *)ipswPathOrURL
                   intoBaseDir:(NSString *)baseDirPath
                         board:(NSString *)board
                     rootfsKey:(nullable NSString *)rootfsKeyHex
                         dtKey:(nullable NSString *)dtKeyHex
                          dtIV:(nullable NSString *)dtIVHex
                      progress:(nullable ClassicIOS5sProgressBlock)progress
                         error:(NSError * _Nullable * _Nullable)outError {
    if (!ensure_loaded(outError)) return NO;
    char errBuf[512] = {};
    int rc = 0;
    const char *b = board.length > 0 ? board.UTF8String : "n51ap";
    if (g_fns.prepare_ipsw_ex) {
        rc = g_fns.prepare_ipsw_ex(ipswPathOrURL.UTF8String,
                                   baseDirPath.fileSystemRepresentation,
                                   b,
                                   rootfsKeyHex.length > 0 ? rootfsKeyHex.UTF8String : nullptr,
                                   dtKeyHex.length > 0 ? dtKeyHex.UTF8String : nullptr,
                                   dtIVHex.length > 0 ? dtIVHex.UTF8String : nullptr,
                                   progress ? progress_trampoline : nullptr,
                                   (__bridge void *)progress,
                                   errBuf,
                                   sizeof(errBuf));
    } else {
        rc = g_fns.prepare_ipsw(ipswPathOrURL.UTF8String,
                                baseDirPath.fileSystemRepresentation,
                                b,
                                progress ? progress_trampoline : nullptr,
                                (__bridge void *)progress,
                                errBuf,
                                sizeof(errBuf));
    }
    if (rc != 0) {
        if (outError) {
            NSString *msg = errBuf[0] ? [NSString stringWithUTF8String:errBuf] : @"iPhone 5s IPSW preparation failed";
            *outError = [NSError errorWithDomain:@"ClassicIOS5s" code:2 userInfo:@{NSLocalizedDescriptionKey: msg}];
        }
        return NO;
    }
    return YES;
}

+ (BOOL)prepareIPSWAtPathOrURL:(NSString *)ipswPathOrURL
                   intoBaseDir:(NSString *)baseDirPath
                         board:(NSString *)board
                      progress:(nullable ClassicIOS5sProgressBlock)progress
                         error:(NSError * _Nullable * _Nullable)outError {
    return [self prepareIPSWAtPathOrURL:ipswPathOrURL
                            intoBaseDir:baseDirPath
                                  board:board
                              rootfsKey:nil
                                  dtKey:nil
                                   dtIV:nil
                               progress:progress
                                  error:outError];
}

- (BOOL)startWithRootDir:(NSString *)rootDir
              overlayDir:(NSString *)overlayDir
          devicetreePath:(nullable NSString *)devicetreePath
             profileSpec:(nullable NSString *)profileSpec
                enableGL:(BOOL)enableGL
               enableNet:(BOOL)enableNet
        iosurfaceHandler:(nullable ClassicIOS5sIOSurfaceBlock)iosurfaceHandler
            frameHandler:(nullable ClassicIOS5sFrameBlock)frameHandler
             exitHandler:(nullable void (^)(int exitCode))exitHandler
                   error:(NSError * _Nullable * _Nullable)outError {
    if (!ensure_loaded(outError)) return NO;
    if (self.running) return YES;
    self.running = YES;
    self.frameBlock = frameHandler;
    self.iosurfaceBlock = iosurfaceHandler;
    if (g_fns.set_iosurface_callback) {
        if (iosurfaceHandler) {
            g_fns.set_iosurface_callback(iosurface_trampoline, (__bridge void *)self.iosurfaceBlock);
        } else {
            g_fns.set_iosurface_callback(nullptr, nullptr);
        }
    }
    if (frameHandler) {
        g_fns.set_frame_callback(frame_trampoline, (__bridge void *)self.frameBlock);
    } else {
        g_fns.set_frame_callback(nullptr, nullptr);
    }

    NSString *rDir = [rootDir copy];
    NSString *oDir = [overlayDir copy];
    NSString *dtPath = [devicetreePath copy];
    NSString *prof = [profileSpec copy];
    void (^onExit)(int) = [exitHandler copy];

    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^{
        // Empty profileSpec lets libios5s auto-detect exact iOS 7.0.1-12.5.8 version from rootfs SystemVersion.plist.
        int rc = g_fns.run(rDir.fileSystemRepresentation,
                           oDir.fileSystemRepresentation,
                           dtPath.length > 0 ? dtPath.fileSystemRepresentation : nullptr,
                           prof.length > 0 ? prof.UTF8String : "",
                           enableGL ? 1 : 0,
                           enableNet ? 1 : 0);
        self.running = NO;
        if (g_fns.set_iosurface_callback) g_fns.set_iosurface_callback(nullptr, nullptr);
        g_fns.set_frame_callback(nullptr, nullptr);
        if (onExit) {
            dispatch_async(dispatch_get_main_queue(), ^{
                onExit(rc);
            });
        }
    });
    return YES;
}

- (BOOL)startWithRootDir:(NSString *)rootDir
              overlayDir:(NSString *)overlayDir
          devicetreePath:(nullable NSString *)devicetreePath
             profileSpec:(NSString *)profileSpec
                enableGL:(BOOL)enableGL
               enableNet:(BOOL)enableNet
            frameHandler:(ClassicIOS5sFrameBlock)frameHandler
              exitHandler:(nullable void (^)(int exitCode))exitHandler
                   error:(NSError * _Nullable * _Nullable)outError {
    return [self startWithRootDir:rootDir
                       overlayDir:overlayDir
                   devicetreePath:devicetreePath
                      profileSpec:profileSpec
                         enableGL:enableGL
                        enableNet:enableNet
                 iosurfaceHandler:nil
                     frameHandler:frameHandler
                      exitHandler:exitHandler
                            error:outError];
}

- (void)stop {
    if (g_fns.stop) g_fns.stop();
}

- (void)sendTouchId:(uint64_t)touchId phase:(int)phase x:(int)x y:(int)y {
    if (g_fns.send_touch) g_fns.send_touch(touchId, phase, x, y);
}

- (void)sendButton:(int)buttonId down:(BOOL)down {
    if (g_fns.send_button) g_fns.send_button(buttonId, down ? 1 : 0);
}

- (void)sendTouchIDFingerDown:(BOOL)down known:(BOOL)known {
    if (g_fns.send_touchid_finger) g_fns.send_touchid_finger(down ? 1 : 0, known ? 1 : 0);
}

- (void)setAppActive:(BOOL)active {
    if (g_fns.set_app_active) g_fns.set_app_active(active ? 1 : 0);
}

- (void)notifyMemoryPressure:(NSString *)reason {
    if (g_fns.memory_pressure) g_fns.memory_pressure(reason.UTF8String);
}

- (void)setBatteryPercent:(int)percent charging:(BOOL)charging externalPower:(BOOL)externalPower {
    if (g_fns.set_battery) g_fns.set_battery(percent, charging ? 1 : 0, externalPower ? 1 : 0);
}

- (void)sendMotionHasAccel:(BOOL)hasAccel ax:(float)ax ay:(float)ay az:(float)az
                   hasGyro:(BOOL)hasGyro gx:(float)gx gy:(float)gy gz:(float)gz
                    hasMag:(BOOL)hasMag mx:(float)mx my:(float)my mz:(float)mz {
    if (g_fns.send_motion) {
        g_fns.send_motion(hasAccel ? 1 : 0, ax, ay, az,
                          hasGyro ? 1 : 0, gx, gy, gz,
                          hasMag ? 1 : 0, mx, my, mz);
    }
}

- (void)setLocationLat:(double)lat lon:(double)lon alt:(double)alt accuracy:(double)accuracy speed:(double)speed course:(double)course {
    if (g_fns.set_location) g_fns.set_location(lat, lon, alt, accuracy, speed, course);
}

- (uint16_t)guestTcpPortForGuestPort:(uint16_t)guestPort {
    return g_fns.get_guest_tcp_port ? g_fns.get_guest_tcp_port(guestPort) : 0;
}

+ (BOOL)installArm64BootstrapWithRootfsDir:(NSString *)rootfsDir
                                overlayDir:(NSString *)overlayDir
                                  cacheDir:(nullable NSString *)cacheDir
                                  progress:(nullable ClassicIOS5sProgressBlock)progress
                                     error:(NSError * _Nullable * _Nullable)outError {
    if (!ensure_loaded(outError)) return NO;
    if (!g_fns.install_bootstrap_arm64) {
        if (outError) {
            *outError = [NSError errorWithDomain:@"ClassicIOS5s" code:3 userInfo:@{NSLocalizedDescriptionKey: @"libios5s.dylib does not export ios5s_install_bootstrap_arm64"}];
        }
        return NO;
    }
    char errBuf[512] = {};
    int rc = g_fns.install_bootstrap_arm64(rootfsDir.fileSystemRepresentation,
                                           overlayDir.fileSystemRepresentation,
                                           cacheDir.length > 0 ? cacheDir.fileSystemRepresentation : nullptr,
                                           progress ? progress_trampoline : nullptr,
                                           (__bridge void *)progress,
                                           errBuf,
                                           sizeof(errBuf));
    if (rc != 0) {
        if (outError) {
            NSString *msg = errBuf[0] ? [NSString stringWithUTF8String:errBuf] : @"iPhone 5s arm64 bootstrap install failed";
            *outError = [NSError errorWithDomain:@"ClassicIOS5s" code:4 userInfo:@{NSLocalizedDescriptionKey: msg}];
        }
        return NO;
    }
    return YES;
}

@end
