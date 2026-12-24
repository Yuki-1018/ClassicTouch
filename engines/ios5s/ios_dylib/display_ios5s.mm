// Isolated host::Display implementation for ClassicTouch's libios5s.dylib.
// - Dedicated UserInteractive vsync thread running CADisplayLink at locked 60 Hz (zero UIKit jitter).
// - Zero-copy double-buffered Metal IOSurfaceRef delivery straight to ClassicTouch's IOSMetalView
//   (eliminating 174 MB/s redundant CPU copies), with automatic fallback to BGRA pixel callback.
// - Full touch, hardware button, and battery injection via _ios5s_* C API.
#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>
#import <ImageIO/ImageIO.h>
#import <CoreGraphics/CoreGraphics.h>
#import <IOSurface/IOSurfaceRef.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <pthread.h>
#include <vector>

#include "host/display.h"
#include "ios5s_api.h"

extern "C" void purplish_host_vsync(uint64_t ts_ns);
extern "C" double purplish_vsync_hz(void);

@interface IOS5sVsyncTicker : NSObject
- (void)start;
- (void)stop;
@end

@implementation IOS5sVsyncTicker {
    CFRunLoopRef _linkLoop;
    CADisplayLink *_link;
    BOOL _started;
}

- (void)start {
    if (_started) return;
    _started = YES;
    static CFRunLoopRef sSharedLoop = nullptr;
    static dispatch_once_t onceToken;
    dispatch_once(&onceToken, ^{
        dispatch_semaphore_t ready = dispatch_semaphore_create(0);
        NSThread *t = [[NSThread alloc] initWithBlock:^{
            pthread_setname_np("ios5s.vsync-link");
            sSharedLoop = CFRunLoopGetCurrent();
            CFRunLoopSourceContext ctx = {};
            CFRunLoopSourceRef keep = CFRunLoopSourceCreate(nullptr, 0, &ctx);
            CFRunLoopAddSource(sSharedLoop, keep, kCFRunLoopCommonModes);
            dispatch_semaphore_signal(ready);
            CFRunLoopRun();
        }];
        t.qualityOfService = NSQualityOfServiceUserInteractive;
        [t start];
        dispatch_semaphore_wait(ready, DISPATCH_TIME_FOREVER);
    });
    _linkLoop = sSharedLoop;
    CFRunLoopRef loop = _linkLoop;
    CFRunLoopPerformBlock(loop, kCFRunLoopCommonModes, ^{
        if (self->_link) return;
        CADisplayLink *dl = [CADisplayLink displayLinkWithTarget:self selector:@selector(onTick:)];
        if (@available(iOS 15.0, *)) {
            float hz = (float)purplish_vsync_hz();
            if (hz < 30.0f || hz > 120.0f) hz = 60.0f;
            dl.preferredFrameRateRange = CAFrameRateRangeMake(hz, hz, hz);
        }
        [dl addToRunLoop:[NSRunLoop currentRunLoop] forMode:NSRunLoopCommonModes];
        self->_link = dl;
    });
    CFRunLoopWakeUp(loop);
}

- (void)stop {
    if (!_started || !_linkLoop) return;
    _started = NO;
    CFRunLoopRef loop = _linkLoop;
    CFRunLoopPerformBlock(loop, kCFRunLoopCommonModes, ^{
        [self->_link invalidate];
        self->_link = nil;
    });
    CFRunLoopWakeUp(loop);
}

- (void)onTick:(CADisplayLink *)link {
    (void)link;
    auto ns = (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
                  std::chrono::steady_clock::now().time_since_epoch()).count();
    purplish_host_vsync(ns);
}

@end

namespace {
std::mutex g_cb_mu;
ios5s_frame_cb_t g_frame_cb = nullptr;
void *g_frame_ctx = nullptr;
ios5s_iosurface_cb_t g_surf_cb = nullptr;
void *g_surf_ctx = nullptr;
}  // namespace

extern "C" void ios5s_set_frame_callback(ios5s_frame_cb_t cb, void *ctx) {
    std::lock_guard<std::mutex> lk(g_cb_mu);
    g_frame_cb = cb;
    g_frame_ctx = ctx;
}

extern "C" void ios5s_set_iosurface_callback(ios5s_iosurface_cb_t cb, void *ctx) {
    std::lock_guard<std::mutex> lk(g_cb_mu);
    g_surf_cb = cb;
    g_surf_ctx = ctx;
}

namespace host {

class IOS5sDisplay;
static std::mutex g_disp_mu;
static IOS5sDisplay *g_disp = nullptr;

class IOS5sDisplay final : public Display {
public:
    int w, h;
    DisplayCallbacks cb;
    std::mutex mu;
    std::vector<uint32_t> frame;  // populated on demand for savePNG/latestFrame
    IOSurfaceRef surfs[3] = {nullptr, nullptr, nullptr};   // triple: Metal may still sample the previous frame
    int surfIdx = 0;
    int lastIdx = -1;
    std::atomic<uint64_t> frames{0};
    IOS5sVsyncTicker *ticker = nil;

    IOS5sDisplay(int ww, int hh, DisplayCallbacks c)
        : w(ww), h(hh), cb(std::move(c)) {
        {
            std::lock_guard<std::mutex> lk(g_disp_mu);
            g_disp = this;
        }
        initSurfaces();
        ticker = [[IOS5sVsyncTicker alloc] init];
        [ticker start];
    }

    ~IOS5sDisplay() override {
        [ticker stop];
        {
            std::lock_guard<std::mutex> lk(g_disp_mu);
            if (g_disp == this) g_disp = nullptr;
        }
        for (int i = 0; i < 3; ++i) {
            if (surfs[i]) { CFRelease(surfs[i]); surfs[i] = nullptr; }
        }
    }

    void initSurfaces() {
        size_t bpr = (size_t)w * 4;
        NSDictionary *props = @{
            (id)kIOSurfaceWidth: @(w),
            (id)kIOSurfaceHeight: @(h),
            (id)kIOSurfaceBytesPerElement: @(4),
            (id)kIOSurfaceBytesPerRow: @(bpr),
            (id)kIOSurfaceAllocSize: @(bpr * (size_t)h),
            (id)kIOSurfacePixelFormat: @(0x42475241u /* 'BGRA' */),
        };
        for (int i = 0; i < 3; ++i) {
            surfs[i] = IOSurfaceCreate((__bridge CFDictionaryRef)props);
        }
    }

    void present(const uint32_t *px, int stride) override {
        frames.fetch_add(1, std::memory_order_relaxed);
        ios5s_iosurface_cb_t scb = nullptr;
        void *sctx = nullptr;
        ios5s_frame_cb_t fcb = nullptr;
        void *fctx = nullptr;
        {
            std::lock_guard<std::mutex> lk(g_cb_mu);
            scb = g_surf_cb;
            sctx = g_surf_ctx;
            fcb = g_frame_cb;
            fctx = g_frame_ctx;
        }

        // Fast path: single direct copy into ping-pong Metal IOSurface -> zero-copy GPU texture in IOSMetalView.
        if (scb && surfs[0] && surfs[1] && surfs[2]) {
            IOSurfaceRef dst = surfs[surfIdx];
            lastIdx = surfIdx;
            surfIdx = (surfIdx + 1) % 3;
            if (IOSurfaceLock(dst, 0, nullptr) == 0) {  // kIOReturnSuccess
                uint8_t *base = (uint8_t *)IOSurfaceGetBaseAddress(dst);
                size_t dstBpr = IOSurfaceGetBytesPerRow(dst);
                size_t rowBytes = (size_t)w * 4;
                if (stride == w && dstBpr == rowBytes) {
                    memcpy(base, px, rowBytes * (size_t)h);
                } else {
                    for (int y = 0; y < h; ++y) {
                        memcpy(base + (size_t)y * dstBpr, px + (size_t)y * stride, rowBytes);
                    }
                }
                IOSurfaceUnlock(dst, 0, nullptr);
            }
            scb((void *)dst, w, h, sctx);
            return;
        }

        if (fcb) {
            fcb(px, w, h, stride, fctx);
        } else {
            std::lock_guard<std::mutex> lk(mu);
            if (frame.size() != (size_t)w * h) frame.resize((size_t)w * h, 0xff000000u);
            for (int y = 0; y < h; ++y) {
                memcpy(&frame[(size_t)y * w], px + (size_t)y * stride, (size_t)w * 4);
            }
        }
    }

    bool copyLastSurface(std::vector<uint32_t> &out) {
        IOSurfaceRef s = lastIdx >= 0 ? surfs[lastIdx] : nullptr;
        if (!s) return false;
        out.resize((size_t)w * h);
        if (IOSurfaceLock(s, kIOSurfaceLockReadOnly, nullptr) != 0) return false;  // kIOReturnSuccess
        const uint8_t *base = (const uint8_t *)IOSurfaceGetBaseAddress(s);
        size_t bpr = IOSurfaceGetBytesPerRow(s);
        for (int y = 0; y < h; ++y) {
            memcpy(&out[(size_t)y * w], base + (size_t)y * bpr, (size_t)w * 4);
        }
        IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, nullptr);
        return true;
    }

    bool savePNG(const std::string &path) override {
        std::vector<uint32_t> copy;
        if (!copyLastSurface(copy)) {
            std::lock_guard<std::mutex> lk(mu);
            if (frame.empty()) return false;
            copy = frame;
        }
        CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        CFDataRef data = CFDataCreate(nullptr, (const UInt8 *)copy.data(), (CFIndex)(copy.size() * 4));
        CGDataProviderRef dp = CGDataProviderCreateWithCFData(data);
        CGImageRef img = CGImageCreate((size_t)w, (size_t)h, 8, 32, (size_t)w * 4, cs,
                                       (CGBitmapInfo)((uint32_t)kCGBitmapByteOrder32Little | (uint32_t)kCGImageAlphaNoneSkipFirst),
                                       dp, nullptr, false, kCGRenderingIntentDefault);
        CGDataProviderRelease(dp);
        CFRelease(data);
        CGColorSpaceRelease(cs);
        if (!img) return false;
        CFURLRef url = CFURLCreateFromFileSystemRepresentation(nullptr, (const UInt8 *)path.c_str(),
                                                               (CFIndex)path.size(), false);
        CGImageDestinationRef dst = CGImageDestinationCreateWithURL(
            url, (__bridge CFStringRef)UTTypePNG.identifier, 1, nullptr);
        bool ok = false;
        if (dst) {
            CGImageDestinationAddImage(dst, img, nullptr);
            ok = CGImageDestinationFinalize(dst);
            CFRelease(dst);
        }
        CFRelease(url);
        CGImageRelease(img);
        return ok;
    }

    std::mutex runMu;
    std::condition_variable runCv;
    bool quitting = false;
    void run() override {
        std::unique_lock<std::mutex> lk(runMu);
        runCv.wait(lk, [&] { return quitting; });
    }
    void quit() override {
        {
            std::lock_guard<std::mutex> lk(runMu);
            quitting = true;
        }
        runCv.notify_all();
    }
    uint64_t framesPresented() const override { return frames.load(std::memory_order_relaxed); }
    uint64_t framesShown() const override { return frames.load(std::memory_order_relaxed); }
    bool latestFrame(std::vector<uint32_t> &out) override {
        if (copyLastSurface(out)) return true;
        std::lock_guard<std::mutex> lk(mu);
        out = frame;
        return !out.empty();
    }

    void injectTouch(uint64_t tid, TouchPhase ph, int x, int y) {
        if (x < 0) x = 0; else if (x >= w) x = w - 1;
        if (y < 0) y = 0; else if (y >= h) y = h - 1;
        if (cb.touches) {
            std::vector<TouchPoint> pts = {{tid, ph, x, y}};
            cb.touches(pts);
        } else if (cb.touch) {
            cb.touch(ph, x, y);
        }
    }

    void injectButton(Button b, bool down) {
        if (cb.button) cb.button(b, down);
    }

    void injectBattery(int pct, bool charging, bool external) {
        if (cb.battery) cb.battery(pct, charging, external);
    }

    void injectMotion(const MotionSample &m) {
        if (cb.motion) cb.motion(m);
    }
};

std::unique_ptr<Display> Display::create(int width, int height, const std::string &, DisplayCallbacks cb, bool) {
    return std::make_unique<IOS5sDisplay>(width, height, std::move(cb));
}

}  // namespace host

extern "C" void ios5s_send_touch(uint64_t touch_id, int phase, int x, int y) {
    std::lock_guard<std::mutex> lk(host::g_disp_mu);
    if (!host::g_disp) return;
    host::TouchPhase ph = phase == IOS5S_TOUCH_BEGAN ? host::TouchPhase::Began
                        : phase == IOS5S_TOUCH_MOVED ? host::TouchPhase::Moved
                                                     : host::TouchPhase::Ended;
    host::g_disp->injectTouch(touch_id, ph, x, y);
}

extern "C" void ios5s_send_button(int button_id, int down) {
    std::lock_guard<std::mutex> lk(host::g_disp_mu);
    if (!host::g_disp) return;
    host::Button b = host::Button::Home;
    switch (button_id) {
    case IOS5S_BTN_HOME:       b = host::Button::Home; break;
    case IOS5S_BTN_POWER:      b = host::Button::Power; break;
    case IOS5S_BTN_VOL_UP:     b = host::Button::VolumeUp; break;
    case IOS5S_BTN_VOL_DOWN:   b = host::Button::VolumeDown; break;
    case IOS5S_BTN_RINGER:     b = host::Button::Ringer; break;
    case IOS5S_BTN_HOME_PRESS: b = host::Button::HomePress; break;
    default: return;
    }
    host::g_disp->injectButton(b, down != 0);
}

extern "C" void ios5s_set_battery(int percent, int charging, int external) {
    std::lock_guard<std::mutex> lk(host::g_disp_mu);
    if (!host::g_disp) return;
    host::g_disp->injectBattery(percent, charging != 0, external != 0);
}

extern "C" void ios5s_send_motion(int has_accel, float ax, float ay, float az,
                                  int has_gyro, float gx, float gy, float gz,
                                  int has_mag, float mx, float my, float mz) {
    std::lock_guard<std::mutex> lk(host::g_disp_mu);
    if (!host::g_disp) return;
    host::MotionSample m{};
    m.hasAccel = has_accel != 0; m.ax = ax; m.ay = ay; m.az = az;
    m.hasGyro = has_gyro != 0;   m.gx = gx; m.gy = gy; m.gz = gz;
    m.hasMag = has_mag != 0;     m.mx = mx; m.my = my; m.mz = mz;
    host::g_disp->injectMotion(m);
}
