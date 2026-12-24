// Isolated libios5s.dylib C API entrypoint for ClassicTouch.
// Exports ONLY _ios5s_* symbols (enforced by build_ios5s_engine.sh exported_symbols_list).
#import <Foundation/Foundation.h>
#include "ios5s_api.h"
#include "bio/mesa.h"
#include "cpu/jit_pcache.h"
#include "hid/gps.h"
#include "host/display.h"
#include "ipsw/ipsw.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>
#include <zlib.h>

int ios_user_main(int argc, char **argv);
extern "C" bool ios_user_request_shutdown(void);
extern "C" bool ios_user_request_reboot(int howto);
extern "C" int ios_user_memory_pressure(const char *why);
extern "C" void ios_user_network_resume(void);
extern "C" bool purplish_jit_pool_setup_late(void);
namespace kern {
uint16_t guest_tcp_port_lookup(uint16_t guest_port);
void guest_tcp_port_clear();
}
#ifdef IOS_USER_GLES
extern "C" void gles_host_set_app_active(int active);
#endif

namespace {

std::mutex g_log_mu;
ios5s_log_cb_t g_log_cb = nullptr;
void *g_log_ctx = nullptr;

std::mutex g_life_mu;
std::condition_variable g_session_cv;
std::condition_variable g_warm_cv;
bool g_engine_started = false;
bool g_session_active = false;
bool g_session_done = false;
int g_session_rc = 0;
bool g_warm_parked = false;
bool g_warm_wake = false;
std::string g_active_root;
std::string g_active_overlay;
std::string g_active_profile;

void emit_log(const char *msg) {
    if (!msg) return;
    ios5s_log_cb_t cb = nullptr;
    void *ctx = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_log_mu);
        cb = g_log_cb;
        ctx = g_log_ctx;
    }
    if (cb) cb(msg, ctx);
}

bool install_guest_opengles(const char *overlay_dir) {
    @autoreleasepool {
        NSString *ovStr = [NSString stringWithUTF8String:overlay_dir];
        NSString *dstDir = [ovStr stringByAppendingPathComponent:@"System/Library/Frameworks/OpenGLES.framework"];
        NSString *dstBin = [dstDir stringByAppendingPathComponent:@"OpenGLES"];
        NSString *dstTmp = [dstDir stringByAppendingPathComponent:@".OpenGLES.tmp"];
        NSFileManager *fm = [NSFileManager defaultManager];

        // Prefer gzip-compressed bundle resource (sideloader-safe); fallback to raw OpenGLES-arm64.
        NSString *gzSrc = [[NSBundle mainBundle] pathForResource:@"OpenGLES-arm64" ofType:@"gz"];
        if (!gzSrc.length) {
            gzSrc = [[[NSBundle mainBundle] bundlePath] stringByAppendingPathComponent:@"OpenGLES-arm64.gz"];
        }
        if (gzSrc.length && [fm fileExistsAtPath:gzSrc]) {
            [fm createDirectoryAtPath:dstDir withIntermediateDirectories:YES attributes:nil error:nil];
            // Check marker matching gzip source size + CRC32 so rebuilt shims always refresh the overlay.
            NSString *stampPath = [dstDir stringByAppendingPathComponent:@".OpenGLES.gzsize"];
            NSData *gzData = [NSData dataWithContentsOfFile:gzSrc options:NSDataReadingMappedIfSafe error:nil];
            unsigned long long gzSize = gzData ? (unsigned long long)gzData.length
                                               : [[fm attributesOfItemAtPath:gzSrc error:nil] fileSize];
            uLong gzCrc = gzData ? crc32(0L, (const Bytef *)gzData.bytes, (uInt)gzData.length) : 0;
            NSString *wantStamp = [NSString stringWithFormat:@"%llu:%08lx", gzSize, (unsigned long)gzCrc];
            NSString *curStamp = [NSString stringWithContentsOfFile:stampPath encoding:NSUTF8StringEncoding error:nil];
            if ([fm fileExistsAtPath:dstBin] && [curStamp isEqualToString:wantStamp]) {
                return true;
            }
            gzFile gf = gzopen(gzSrc.fileSystemRepresentation, "rb");
            if (!gf) return false;
            FILE *out = fopen(dstTmp.fileSystemRepresentation, "wb");
            if (!out) {
                gzclose(gf);
                return false;
            }
            uint8_t buf[16384];
            int n = 0;
            bool ok = true;
            while ((n = gzread(gf, buf, sizeof(buf))) > 0) {
                if (fwrite(buf, 1, (size_t)n, out) != (size_t)n) {
                    ok = false;
                    break;
                }
            }
            if (n < 0) ok = false;
            fclose(out);
            gzclose(gf);
            if (!ok) {
                unlink(dstTmp.fileSystemRepresentation);
                return false;
            }
            chmod(dstTmp.fileSystemRepresentation, 0755);
            rename(dstTmp.fileSystemRepresentation, dstBin.fileSystemRepresentation);
            [wantStamp writeToFile:stampPath atomically:YES encoding:NSUTF8StringEncoding error:nil];
            return true;
        }

        NSString *rawSrc = [[NSBundle mainBundle] pathForResource:@"OpenGLES-arm64" ofType:nil];
        if (!rawSrc.length) {
            rawSrc = [[[NSBundle mainBundle] bundlePath] stringByAppendingPathComponent:@"OpenGLES-arm64"];
        }
        if (rawSrc.length && [fm fileExistsAtPath:rawSrc]) {
            [fm createDirectoryAtPath:dstDir withIntermediateDirectories:YES attributes:nil error:nil];
            NSDictionary *sa = [fm attributesOfItemAtPath:rawSrc error:nil];
            NSDictionary *da = [fm attributesOfItemAtPath:dstBin error:nil];
            if (!da || ![sa[NSFileSize] isEqual:da[NSFileSize]]) {
                [fm removeItemAtPath:dstBin error:nil];
                [fm copyItemAtPath:rawSrc toPath:dstBin error:nil];
                chmod(dstBin.fileSystemRepresentation, 0755);
            }
            return true;
        }
    }
    return false;
}

}  // namespace

// Override Purplish weak host hooks so guest shutdown/fatal never calls _exit() and kills ClassicTouch.
extern "C" bool ios_user_fatal_ui(void) {
    return true;
}

extern "C" void ios_user_fatal_hook(int code, const char *why) {
    cpu::jit_pcache_finish();
    fprintf(stderr, "[ios5s] engine ended (code=%d): %s\n", code, why ? why : "unknown");
    emit_log(why ? why : "iPhone 5s engine exited");
    {
        std::lock_guard<std::mutex> lk(g_life_mu);
        g_session_rc = code;
        g_session_done = true;
        g_session_active = false;
    }
    g_session_cv.notify_all();
    // Never return into main.cpp's _exit(code) — keep ClassicTouch alive cleanly.
    for (;;) pause();
}

extern "C" int ios_user_reboot_hook(int howto) {
    const bool halt = (howto & 8) != 0;
    kern::guest_tcp_port_clear();
    cpu::jit_pcache_finish();
    fprintf(stderr, "[ios5s] guest %s (howto=0x%x)\n", halt ? "powered off" : "restarting", howto);
    if (!halt) {
        return 1;  // Guest requested reboot -> restart iOS cleanly inside warm loop.
    }
    std::unique_lock<std::mutex> lk(g_life_mu);
    g_session_rc = 0;
    g_session_done = true;
    g_session_active = false;
    g_warm_parked = true;
    g_warm_wake = false;
    g_session_cv.notify_all();
    // Sleep quietly at 0% CPU until ios5s_run() requests another boot.
    g_warm_cv.wait(lk, [] { return g_warm_wake; });
    g_warm_parked = false;
    g_warm_wake = false;
    return 1;
}

extern "C" void ios5s_set_log_callback(ios5s_log_cb_t cb, void *ctx) {
    std::lock_guard<std::mutex> lk(g_log_mu);
    g_log_cb = cb;
    g_log_ctx = ctx;
}

// Look up iOS 7-9 decryption keys in bundled ios5s-catalog.json if caller did not pass them explicitly
// (e.g. local IPSW imported via Files app). Matches filename or BuildManifest ProductBuildVersion.
static void lookup_catalog_keys(const char *ipsw_path_or_url, ipsw::Keys &keys) {
    if (!ipsw_path_or_url || !*ipsw_path_or_url) return;
    @autoreleasepool {
        NSString *catPath = [[NSBundle mainBundle] pathForResource:@"ios5s-catalog" ofType:@"json"];
        if (!catPath.length) {
            catPath = [[[NSBundle mainBundle] bundlePath] stringByAppendingPathComponent:@"ios5s-catalog.json"];
        }
        NSData *data = catPath.length ? [NSData dataWithContentsOfFile:catPath] : nil;
        NSDictionary *root = data ? [NSJSONSerialization JSONObjectWithData:data options:0 error:nil] : nil;
        NSArray *entries = [root isKindOfClass:[NSDictionary class]] ? root[@"entries"] : nil;
        if (![entries isKindOfClass:[NSArray class]]) return;

        NSString *srcStr = [NSString stringWithUTF8String:ipsw_path_or_url];
        NSString *fname = [srcStr lastPathComponent];

        // Also peek BuildManifest.plist inside local IPSW to find exact ProductBuildVersion
        NSString *detectedBuild = nil;
        if (![srcStr hasPrefix:@"http://"] && ![srcStr hasPrefix:@"https://"]) {
            std::string err;
            ipsw::Zip z;
            if (z.open(ipsw_path_or_url, &err)) {
                if (const ipsw::ZipEntry *bm = z.find("BuildManifest.plist")) {
                    std::vector<uint8_t> raw;
                    if (z.read_all(*bm, &raw, &err)) {
                        NSData *bmData = [NSData dataWithBytes:raw.data() length:raw.size()];
                        NSDictionary *plist = [NSPropertyListSerialization propertyListWithData:bmData options:0 format:nil error:nil];
                        if ([plist isKindOfClass:[NSDictionary class]]) {
                            id b = plist[@"ProductBuildVersion"];
                            if ([b isKindOfClass:[NSString class]]) detectedBuild = b;
                        }
                    }
                }
            }
        }

        for (NSDictionary *d in entries) {
            if (![d isKindOfClass:[NSDictionary class]]) continue;
            NSString *b = [d[@"build"] isKindOfClass:[NSString class]] ? d[@"build"] : @"";
            NSString *ef = [d[@"filename"] isKindOfClass:[NSString class]] ? d[@"filename"] : @"";
            BOOL hit = (detectedBuild.length > 0 && [b isEqualToString:detectedBuild]) ||
                       (fname.length > 0 && ef.length > 0 && [fname caseInsensitiveCompare:ef] == NSOrderedSame) ||
                       (b.length >= 4 && [fname containsString:b]);
            if (!hit) continue;
            NSString *rk = [d[@"rootfs_key"] isKindOfClass:[NSString class]] ? d[@"rootfs_key"] : nil;
            NSString *dk = [d[@"dt_key"] isKindOfClass:[NSString class]] ? d[@"dt_key"] : nil;
            NSString *di = [d[@"dt_iv"] isKindOfClass:[NSString class]] ? d[@"dt_iv"] : nil;
            if (rk.length && keys.rootfs.empty()) ipsw::parse_hex(rk.UTF8String, &keys.rootfs);
            if (dk.length && keys.dt_key.empty()) ipsw::parse_hex(dk.UTF8String, &keys.dt_key);
            if (di.length && keys.dt_iv.empty()) ipsw::parse_hex(di.UTF8String, &keys.dt_iv);
            if (!keys.rootfs.empty()) break;
        }
    }
}

extern "C" int ios5s_prepare_ipsw_ex(const char *ipsw_path_or_url,
                                     const char *pkg_dir,
                                     const char *board,
                                     const char *rootfs_key_hex,
                                     const char *dt_key_hex,
                                     const char *dt_iv_hex,
                                     ios5s_progress_cb_t progress_cb,
                                     void *progress_ctx,
                                     char *err_buf,
                                     size_t err_cap) {
    if (!ipsw_path_or_url || !pkg_dir) {
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "invalid arguments");
        return -1;
    }
    ipsw::BuildOptions opts;
    opts.ipsw = ipsw_path_or_url;
    opts.outdir = pkg_dir;
    opts.board = (board && *board) ? board : "n51ap";
    if (rootfs_key_hex && *rootfs_key_hex) ipsw::parse_hex(rootfs_key_hex, &opts.keys.rootfs);
    if (dt_key_hex && *dt_key_hex) ipsw::parse_hex(dt_key_hex, &opts.keys.dt_key);
    if (dt_iv_hex && *dt_iv_hex) ipsw::parse_hex(dt_iv_hex, &opts.keys.dt_iv);
    if (opts.keys.rootfs.empty()) {
        lookup_catalog_keys(ipsw_path_or_url, opts.keys);
    }
    if (progress_cb) {
        opts.progress = [progress_cb, progress_ctx, last = std::chrono::steady_clock::time_point{},
                         last_stage = std::string{}](const char *stage, uint64_t done, uint64_t total) mutable -> bool {
            // Throttle UI progress to 100 ms (stage change / completion always
            // pass) so per-file callbacks cannot flood the main queue.
            auto now = std::chrono::steady_clock::now();
            if (done < total && last_stage == stage &&
                now - last < std::chrono::milliseconds(100))
                return true;
            last = now;
            last_stage = stage;
            return progress_cb(stage, done, total, progress_ctx) != 0;
        };
    }
    ipsw::BuildResult res = ipsw::build_root(opts);
    if (!res.ok) {
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "%s", res.error.c_str());
        return -1;
    }
    return 0;
}

extern "C" int ios5s_prepare_ipsw(const char *ipsw_path_or_url,
                                  const char *pkg_dir,
                                  const char *board,
                                  ios5s_progress_cb_t progress_cb,
                                  void *progress_ctx,
                                  char *err_buf,
                                  size_t err_cap) {
    return ios5s_prepare_ipsw_ex(ipsw_path_or_url, pkg_dir, board, nullptr, nullptr, nullptr,
                                 progress_cb, progress_ctx, err_buf, err_cap);
}

extern "C" int ios5s_run(const char *root_dir,
                         const char *overlay_dir,
                         const char *devicetree_path,
                         const char *profile_spec,
                         int enable_gl,
                         int enable_net) {
    if (!root_dir || !overlay_dir) return -1;

    const std::string prof = (profile_spec && *profile_spec) ? profile_spec : "";
    mkdir(overlay_dir, 0755);
    // Pre-create mobileactivationd storage (Library/mad) so activation can
    // write its records on first boot instead of failing on a missing dir.
    {
        std::string d = overlay_dir;
        for (const char *part : {"private", "var", "mobile", "Library", "mad"}) {
            d += "/";
            d += part;
            mkdir(d.c_str(), 0755);
        }
    }

    // Persistent JIT block cache FILE path inside overlay so subsequent boots skip re-translating dyld_shared_cache.
    {
        std::string pcacheFile = std::string(overlay_dir) + "/.ios5s_jit_pcache.bin";
        setenv("IOSUSER_JIT_PCACHE", pcacheFile.c_str(), 1);
    }

    // Hardware GPU acceleration: unpack bundled arm64 guest OpenGLES.framework override into overlay.
    if (enable_gl) {
        install_guest_opengles(overlay_dir);
    }

    // Ensure arm64 jailbreak setuid marks (.ios-user-suid) match current host inodes in this overlay
    // (copying jb-overlay into a fresh container assigns new host inodes).
    if (ipsw::overlay_jailbroken(overlay_dir)) {
        std::string suidPath = std::string(overlay_dir) + "/.ios-user-suid";
        FILE *sf = fopen(suidPath.c_str(), "wb");
        if (sf) {
            static const char *kSuidBins[] = {
                "/usr/libexec/cydia/cydo",
                "/bin/su",
                "/usr/bin/login",
                "/usr/bin/passwd",
                "/sbin/umount",
                "/usr/bin/snappy",
                "/usr/bin/quota",
            };
            for (const char *rel : kSuidBins) {
                struct stat sst{};
                std::string full = std::string(overlay_dir) + rel;
                if (stat(full.c_str(), &sst) == 0 && S_ISREG(sst.st_mode)) {
                    fprintf(sf, "%llu\n", (unsigned long long)sst.st_ino);
                }
            }
            fclose(sf);
        }
    }

    // Wire host CoreLocation -> guest /dev/gps (only activates if guest opens /dev/gps).
    gps::set_host_start(&host::start_location);

    // Ensure JIT dual-map/flip/MAP_JIT pool is initialized even if JIT was activated after dlopen().
    purplish_jit_pool_setup_late();

    std::unique_lock<std::mutex> lk(g_life_mu);
    if (g_session_active) return -2;

    if (g_engine_started) {
        // Warm-restart if the previous run halted cleanly with the same container configuration.
        if (g_warm_parked && g_active_root == root_dir && g_active_overlay == overlay_dir && g_active_profile == prof) {
            g_session_active = true;
            g_session_done = false;
            g_session_rc = 0;
            g_warm_wake = true;
            g_warm_cv.notify_one();
            g_session_cv.wait(lk, [] { return g_session_done; });
            return g_session_rc;
        }
        return -3;  // Different VM in same process requires fresh app launch
    }

    g_engine_started = true;
    g_session_active = true;
    g_session_done = false;
    g_session_rc = 0;
    g_active_root = root_dir;
    g_active_overlay = overlay_dir;
    g_active_profile = prof;

    std::vector<std::string> args = {
        "ios-user",
        "--headless",
        "--root", root_dir,
        "--overlay", overlay_dir,
        "--on-reboot", "warm",
        "--gl", enable_gl ? "on" : "off",
        "--net", enable_net ? "on" : "off",
    };
    if (devicetree_path && *devicetree_path) {
        args.push_back("--devicetree");
        args.push_back(devicetree_path);
    }
    if (!prof.empty()) {
        args.push_back("--profile");
        args.push_back(prof);
    }
    args.push_back("/sbin/launchd");

    std::thread([args = std::move(args)]() mutable {
        std::vector<char *> argv;
        argv.reserve(args.size() + 1);
        for (auto &s : args) argv.push_back(s.data());
        argv.push_back(nullptr);
        int rc = ios_user_main((int)args.size(), argv.data());
        {
            std::lock_guard<std::mutex> glk(g_life_mu);
            g_session_rc = rc;
            g_session_done = true;
            g_session_active = false;
        }
        g_session_cv.notify_all();
    }).detach();

    g_session_cv.wait(lk, [] { return g_session_done; });
    return g_session_rc;
}

extern "C" void ios5s_stop(void) {
    if (!ios_user_request_shutdown()) {
        ios_user_request_reboot(8 /* RB_HALT */);
    }
}

extern "C" void ios5s_send_touchid_finger(int down, int known) {
    bio::set_finger_known(known != 0);
    bio::finger(down != 0);
}

extern "C" void ios5s_set_app_active(int active) {
#ifdef IOS_USER_GLES
    gles_host_set_app_active(active ? 1 : 0);
#else
    (void)active;
#endif
    if (active) ios_user_network_resume();
}

extern "C" void ios5s_memory_pressure(const char *why) {
    ios_user_memory_pressure(why ? why : "host");
}

extern "C" void ios5s_set_location(double lat, double lon, double alt, double accuracy, double speed, double course) {
    gps::Fix f{};
    f.lat = lat;
    f.lon = lon;
    f.alt = alt;
    f.accuracy = accuracy;
    f.speed = speed;
    f.course = course;
    gps::set_fix(f);
}

extern "C" uint16_t ios5s_get_guest_tcp_port(uint16_t guest_port) {
    return kern::guest_tcp_port_lookup(guest_port);
}

extern "C" int ios5s_install_bootstrap_arm64(const char *rootfs_dir,
                                             const char *overlay_dir,
                                             const char *cache_dir,
                                             ios5s_progress_cb_t progress_cb,
                                             void *progress_ctx,
                                             char *err_buf,
                                             size_t err_cap) {
    if (!rootfs_dir || !overlay_dir) {
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "invalid arguments");
        return -1;
    }
    ipsw::Arm64JailbreakOptions opts;
    opts.rootfs = rootfs_dir;
    opts.overlay = overlay_dir;
    if (cache_dir && *cache_dir) opts.cache_dir = cache_dir;
    if (progress_cb) {
        opts.progress = [progress_cb, progress_ctx, last = std::chrono::steady_clock::time_point{},
                         last_stage = std::string{}](const char *stage, uint64_t done, uint64_t total) mutable -> bool {
            auto now = std::chrono::steady_clock::now();
            if (done < total && last_stage == stage &&
                now - last < std::chrono::milliseconds(100))
                return true;
            last = now;
            last_stage = stage;
            return progress_cb(stage, done, total, progress_ctx) != 0;
        };
    }
    ipsw::JailbreakResult res = ipsw::install_bootstrap_arm64(opts);
    if (!res.ok) {
        if (err_buf && err_cap) snprintf(err_buf, err_cap, "%s", res.error.c_str());
        return -1;
    }
    return 0;
}
