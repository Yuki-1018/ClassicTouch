// Isolated runtime bridge in ClassicTouch for Frameworks/libios5s.dylib (iPhone 5s / iOS 7.0.1-12.5.8).
#pragma once
#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN

typedef void (^ClassicIOS5sFrameBlock)(const uint32_t *bgraPixels, int width, int height, int stridePixels);
typedef void (^ClassicIOS5sIOSurfaceBlock)(void *iosurfaceRef, int width, int height);
typedef BOOL (^ClassicIOS5sProgressBlock)(NSString *stage, uint64_t done, uint64_t total);

@interface ClassicIOS5sBridge : NSObject

+ (nullable NSString *)locateLibraryPath;
+ (BOOL)isEngineAvailable;

// Extracts an iPhone 5s IPSW (iOS 7.0.1-12.5.8, HFS+ or APFS, encrypted or unencrypted) into baseDirPath/{rootfs,DeviceTree.bin}.
+ (BOOL)prepareIPSWAtPathOrURL:(NSString *)ipswPathOrURL
                   intoBaseDir:(NSString *)baseDirPath
                         board:(NSString *)board
                     rootfsKey:(nullable NSString *)rootfsKeyHex
                         dtKey:(nullable NSString *)dtKeyHex
                          dtIV:(nullable NSString *)dtIVHex
                      progress:(nullable ClassicIOS5sProgressBlock)progress
                         error:(NSError * _Nullable * _Nullable)outError;

+ (BOOL)prepareIPSWAtPathOrURL:(NSString *)ipswPathOrURL
                   intoBaseDir:(NSString *)baseDirPath
                         board:(NSString *)board
                      progress:(nullable ClassicIOS5sProgressBlock)progress
                         error:(NSError * _Nullable * _Nullable)outError;

- (BOOL)startWithRootDir:(NSString *)rootDir
              overlayDir:(NSString *)overlayDir
          devicetreePath:(nullable NSString *)devicetreePath
             profileSpec:(nullable NSString *)profileSpec
                enableGL:(BOOL)enableGL
               enableNet:(BOOL)enableNet
        iosurfaceHandler:(nullable ClassicIOS5sIOSurfaceBlock)iosurfaceHandler
            frameHandler:(nullable ClassicIOS5sFrameBlock)frameHandler
             exitHandler:(nullable void (^)(int exitCode))exitHandler
                   error:(NSError * _Nullable * _Nullable)outError;

- (BOOL)startWithRootDir:(NSString *)rootDir
              overlayDir:(NSString *)overlayDir
          devicetreePath:(nullable NSString *)devicetreePath
             profileSpec:(NSString *)profileSpec
                enableGL:(BOOL)enableGL
               enableNet:(BOOL)enableNet
            frameHandler:(ClassicIOS5sFrameBlock)frameHandler
              exitHandler:(nullable void (^)(int exitCode))exitHandler
                   error:(NSError * _Nullable * _Nullable)outError;

- (void)stop;
- (void)sendTouchId:(uint64_t)touchId phase:(int)phase x:(int)x y:(int)y;
- (void)sendButton:(int)buttonId down:(BOOL)down;
- (void)sendTouchIDFingerDown:(BOOL)down known:(BOOL)known;
- (void)sendMotionHasAccel:(BOOL)hasAccel ax:(float)ax ay:(float)ay az:(float)az
                   hasGyro:(BOOL)hasGyro gx:(float)gx gy:(float)gy gz:(float)gz
                    hasMag:(BOOL)hasMag mx:(float)mx my:(float)my mz:(float)mz;
- (void)setLocationLat:(double)lat lon:(double)lon alt:(double)alt accuracy:(double)accuracy speed:(double)speed course:(double)course;
- (void)setAppActive:(BOOL)active;
- (void)notifyMemoryPressure:(NSString *)reason;
- (void)setBatteryPercent:(int)percent charging:(BOOL)charging externalPower:(BOOL)externalPower;
- (uint16_t)guestTcpPortForGuestPort:(uint16_t)guestPort;

+ (BOOL)installArm64BootstrapWithRootfsDir:(NSString *)rootfsDir
                                overlayDir:(NSString *)overlayDir
                                  cacheDir:(nullable NSString *)cacheDir
                                  progress:(nullable ClassicIOS5sProgressBlock)progress
                                     error:(NSError * _Nullable * _Nullable)outError;

@end

NS_ASSUME_NONNULL_END
