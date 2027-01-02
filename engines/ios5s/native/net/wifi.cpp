// Fake 802.11 driver (see wifi.h). The interface is powered on and associated with one open network
// (config().ssid, channel 6, -45 dBm) from boot, as after a configd restart on a device: WiFiManager
// adopts the current association instead of scanning.
//
// apple80211req (ILP32): {char ifname[16]; int type; int val; uint32 len; void* data} = 32 bytes.
// LP64 (64-bit wifid, iPhone 5s): data is a u64 at 32 (40 bytes); apple80211_scan_result's ie_data
// pointer moves from 0x8c to 0x90 (u64).
// GET results go to `data` (up to len, len updated) and/or `val`. Struct layouts are the
// version-prefixed apple80211_*_data records of IO80211Family (all fields 32-bit).
#include "profile/profile.h"
#include "net/wifi.h"
#include "kern/abi64.h"

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "kern/iokit/user_client.h"
#include "kern/kernel.h"
#include "net/net.h"

namespace net::wifi {

namespace {

const uint8_t kBssid[6] = {0x00, 0x26, 0x08, 0x5a, 0x10, 0xfe};

// User client type 'WiFi' (wifiFirmwareLoader, AppleBCMWLANV2 FirmwareLoader/WiFiUserClient.c): 0 open, 1 close,
// 2 PrepareMapping (in: 8-byte struct; out: 36-byte mapping: u64 firmware buffer, u64 its length, u32 flags,
// u64 NVRAM buffer, u64 its length, buffers mapped into the caller), 3 CompleteMapping (in: that struct back; the
// driver would now push the firmware to the chip). There is no chip: the buffers are accepted and dropped, and the
// loader exits 0 instead of failing and being respawned by launchd every 10 s.
struct WlanClient : kern::iokit::UserClient {
    uint32_t fw = 0, nv = 0;
    static constexpr uint32_t kFwLen = 4u << 20, kNvLen = 64u << 10;
    int externalMethod(uint32_t sel, const uint64_t*, uint32_t nin, const void*, size_t sin, uint64_t*, uint32_t* nout, void* so,
                       size_t* sout) override {
        if (config().trace) fprintf(stderr, "[wifi] AppleBCMWLANCore externalMethod(selector %u, %u scalars, %zu struct bytes) -> ok\n", sel, nin, sin);
        if (nout) *nout = 0;
        if (sel == 2 && so && sout && *sout >= 36 && host && host->map_anywhere) {
            if (!fw) fw = host->map_anywhere(kFwLen);
            if (!nv) nv = host->map_anywhere(kNvLen);
            if (!fw || !nv) { *sout = 0; return (int)0xe00002bd; }   // kIOReturnNoMemory
            uint8_t m[36] = {};
            const uint64_t f = fw, fl = kFwLen, n = nv, nl = kNvLen;
            memcpy(m + 0, &f, 8); memcpy(m + 8, &fl, 8); memcpy(m + 20, &n, 8); memcpy(m + 28, &nl, 8);
            memcpy(so, m, 36);
            *sout = 36;
            return kern::iokit::kIOReturnSuccess;
        }
        if (sout) *sout = 0;
        return kern::iokit::kIOReturnSuccess;
    }
};

const char* type_name(int t) {
    if (t == 103 || t == 201) return "CURRENT_NETWORK";
    static const char* n[] = {"?", "SSID", "AUTH_TYPE", "CIPHER_KEY", "CHANNEL", "POWERSAVE", "PROTMODE", "TXPOWER", "RATE", "BSSID",
                              "SCAN_REQ", "SCAN_RESULT", "CARD_CAPABILITIES", "STATE", "PHY_MODE", "OP_MODE", "RSSI", "NOISE",
                              "INT_MIT", "POWER", "ASSOCIATE", "ASSOCIATE_RESULT", "DISASSOCIATE", "STATUS_DEV_NAME", "IBSS_MODE",
                              "HOST_AP_MODE", "AP_MODE", "SUPPORTED_CHANNELS", "LOCALE", "DEAUTH", "COUNTERMEASURES",
                              "FRAG_THRESHOLD", "RATE_SET", "SHORT_SLOT", "MULTICAST_RATE", "SHORT_RETRY_LIMIT",
                              "LONG_RETRY_LIMIT", "TX_ANTENNA", "RX_ANTENNA", "ANTENNA_DIVERSITY", "ROM", "DTIM_INT",
                              "STATION_LIST", "DRIVER_VERSION", "HARDWARE_VERSION", "RAND", "RSN_IE", "BACKGROUND_SCAN",
                              "AP_IE_LIST", "STATS", "ASSOCIATION_STATUS", "COUNTRY_CODE"};
    return t >= 0 && t < (int)(sizeof n / sizeof *n) ? n[t] : "?";
}

uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

// Entitlements blob (magic 0xfade7171, big endian, header included) of a Mach-O file, or empty.
std::vector<uint8_t> entitlements_of(const std::string& host_path) {
    std::vector<uint8_t> none;
    FILE* f = fopen(host_path.c_str(), "rb");
    if (!f) return none;
    auto rd = [&](long off, void* dst, size_t n) { return fseek(f, off, SEEK_SET) == 0 && fread(dst, 1, n, f) == n; };
    uint8_t h[32];
    long base = 0;
    if (!rd(0, h, 8)) { fclose(f); return none; }
    // A 64-bit device runs the arm64 slice when there is one (Kernel::load_image), so its entitlements apply.
    const bool want64 = profile::dev().arm64 && !getenv("PURPLISH_FORCE32");   // per call: the app may boot several devices
    if (be32(h) == 0xcafebabe) {   // fat: the armv7 slice (else the first ARM one); arm64 on a 64-bit device
        uint32_t n = be32(h + 4);
        long pick = -1, pick64 = -1;
        for (uint32_t i = 0; i < n && i < 16; i++) {
            uint8_t fa[20];
            if (!rd(8 + 20 * i, fa, 20)) break;
            if (be32(fa) == 12 && (pick < 0 || be32(fa + 4) == 9)) pick = be32(fa + 8);
            if (be32(fa) == 0x0100000c && pick64 < 0) pick64 = be32(fa + 8);
        }
        if (want64 && pick64 >= 0) pick = pick64;
        if (pick < 0) { fclose(f); return none; }
        base = pick;
    }
    uint32_t mh[7];
    if (!rd(base, mh, 28) || (mh[0] != 0xfeedface && mh[0] != 0xfeedfacf)) { fclose(f); return none; }
    long hsz = mh[0] == 0xfeedfacf ? 32 : 28;   // mach_header_64 has a reserved word
    long off = base + hsz;
    for (uint32_t i = 0; i < mh[4]; i++) {
        uint32_t lc[4];
        if (!rd(off, lc, 16)) break;
        if (lc[0] == 0x1d /* LC_CODE_SIGNATURE */) {
            std::vector<uint8_t> sig(lc[3]);
            if (lc[3] < 12 || lc[3] > (1u << 24) || !rd(base + lc[2], sig.data(), sig.size()) || be32(sig.data()) != 0xfade0cc0) break;
            uint32_t count = be32(sig.data() + 8);
            for (uint32_t j = 0; j < count && 12 + 8 * j + 8 <= sig.size(); j++) {
                uint32_t type = be32(sig.data() + 12 + 8 * j), bo = be32(sig.data() + 16 + 8 * j);
                if (type != 5 || bo + 8 > sig.size() || be32(sig.data() + bo) != 0xfade7171) continue;
                uint32_t bl = be32(sig.data() + bo + 4);
                if (bo + bl > sig.size()) break;
                fclose(f);
                return std::vector<uint8_t>(sig.begin() + bo, sig.begin() + bo + bl);
            }
            break;
        }
        off += lc[1];
    }
    fclose(f);
    return none;
}

kern::Kernel* g_k = nullptr;
std::atomic<int> g_scan_next{0};
// Association state: -1 = initial (!config().known_network), 0 = disassociated, 1 = associated.
std::atomic<int> g_assoc{-1};
std::atomic<bool> g_wifi_link_posted{false};
std::atomic<bool> g_dl_link_posted{false};
std::atomic<int> g_disassoc_replays{0};
bool associated() {
    int st = g_assoc.load(std::memory_order_relaxed);
    return st < 0 ? !config().known_network : (st != 0);
}
void post_initial_wifi_link() {
    if (!associated() || g_wifi_link_posted.load(std::memory_order_relaxed)) return;
    uint8_t ev[48] = {'e', 'n', '0'};
    int32_t down = 0, rssi = -45;
    memcpy(ev + 16, &down, 4);
    memcpy(ev + 20, &rssi, 4);
    if (post_kev(1, 6, 1, 4, ev, sizeof ev) > 0)
        g_wifi_link_posted.store(true, std::memory_order_relaxed);
}
void post_initial_dl_link() {
    if (!associated() || g_dl_link_posted.load(std::memory_order_relaxed)) return;
    if (post_link_event(true) > 0)
        g_dl_link_posted.store(true, std::memory_order_relaxed);
}

// The entitlements dictionary as IOKit XML (<dict>...</dict>, what IOCFUnserialize reads), or "".
std::string entitlements_xml(const std::string& exe) {
    if (!g_k || exe.empty()) return "";
    std::vector<uint8_t> blob = entitlements_of(g_k->vfs.resolve(exe, "/"));
    if (blob.size() <= 8) return "";
    std::string x((const char*)blob.data() + 8, blob.size() - 8);
    size_t a = x.find("<dict>"), b = x.rfind("</dict>");
    if (a == std::string::npos || b == std::string::npos || b < a) return "";
    return x.substr(a, b + 7 - a);
}

// AppleMobileFileIntegrity: Security's SecTaskLoadEntitlements opens it and calls selector 1 with
// the client's audit token (32 bytes, pid at word 5); the reply is the entitlements as IOKit XML.
// WiFiManager (com.apple.wifi.manager-access) and others check clients this way.
struct AmfiClient : kern::iokit::UserClient {
    int externalMethod(uint32_t sel, const uint64_t*, uint32_t, const void* in, size_t insz, uint64_t*, uint32_t* nout, void* out,
                       size_t* outsz) override {
        if (nout) *nout = 0;
        if (sel != 1 || insz < 32 || !out || !outsz) {
            if (outsz) *outsz = 0;
            return kern::iokit::kIOReturnSuccess;
        }
        uint32_t pid;
        memcpy(&pid, (const uint8_t*)in + 20, 4);
        std::string exe;
        if (g_k)
            if (kern::Task* t = g_k->find_task((int)pid)) exe = t->exe;   // externalMethod runs with Ipc::mu held
        std::string x = entitlements_xml(exe);
        if (config().trace) fprintf(stderr, "[wifi] AMFI entitlements(pid %u %s) -> %zu bytes\n", pid, exe.c_str(), x.size());
        if (x.empty() || x.size() + 1 > *outsz) { *outsz = 0; return kern::iokit::kIOReturnSuccess; }
        memcpy(out, x.c_str(), x.size() + 1);
        *outsz = x.size() + 1;
        return kern::iokit::kIOReturnSuccess;
    }
};

}  // namespace

void attach(kern::Kernel& k) {
    g_k = &k;
    g_assoc.store(-1, std::memory_order_relaxed);
    g_wifi_link_posted.store(false, std::memory_order_relaxed);
    g_dl_link_posted.store(false, std::memory_order_relaxed);
    g_disassoc_replays.store(0, std::memory_order_relaxed);
}

bool is_associated() { return associated(); }

void on_kev_filter_installed(uint32_t vendor, uint32_t cls, uint32_t subcls) {
    if (!associated() || (vendor && vendor != 1)) return;
    if ((!cls || cls == 6) && (!subcls || subcls == 1)) post_initial_wifi_link();
    if ((!cls || cls == 1) && (!subcls || subcls == 2)) post_initial_dl_link();
}

kern::Ret csops_entitlements(kern::Kernel& k, const uint32_t* a) {
    int pid = (int)a[0];
    std::string exe;
    if (pid == 0 || pid == k.task().pid) exe = k.task().exe;
    else {
        std::lock_guard<std::mutex> g(k.ipc.mu);
        if (kern::Task* t = k.find_task(pid)) exe = t->exe;
        else return kern::Ret::fail(ESRCH);
    }
    std::vector<uint8_t> blob = entitlements_of(k.vfs.resolve(exe, "/"));
    uint8_t fake[8] = {0xfa, 0xde, 0x71, 0x71, 0, 0, 0, 8};
    if (blob.empty()) blob.assign(fake, fake + 8);
    uint32_t usize = a[3];
    if (config().trace) fprintf(stderr, "[wifi] csops(%d %s, ENTITLEMENTS_BLOB, %u) -> %zu bytes\n", pid, exe.c_str(), usize, blob.size());
    if (usize < 8) return kern::Ret::fail(ERANGE);
    if (blob.size() > usize) { k.mem().write(a[2], blob.data(), 8); return kern::Ret::fail(ERANGE); }
    k.mem().write(a[2], blob.data(), blob.size());
    return kern::Ret::ok(0);
}

void register_iokit() {
    kern::iokit::register_user_client("AppleBCMWLANCore", [](const std::string&, uint32_t) { return std::make_unique<WlanClient>(); });
}

// Not networking: SecTask entitlement checks need it with --net off too (without it backboardd
// refuses SpringBoard's check-in and kills it).
void register_amfi() {
    kern::iokit::register_service("AppleMobileFileIntegrity", {"AppleMobileFileIntegrity"}, "<dict></dict>");
    kern::iokit::register_user_client("AppleMobileFileIntegrity", [](const std::string&, uint32_t) { return std::make_unique<AmfiClient>(); });
}

kern::Ret ioctl80211(kern::Kernel& k, const char* ifname, bool get, uint32_t a) {
    int32_t type = (int32_t)k.mem().r32(a + 16), val = (int32_t)k.mem().r32(a + 20);
    const bool lp64 = k.mem().is64;
    uint32_t len = k.mem().r32(a + 24);
    uint32_t data = lp64 ? (uint32_t)kern::abi64::win(k.mem().r64(a + 32)) : k.mem().r32(a + 28);
    if (strncmp(ifname, "en0", 16) != 0) return kern::Ret::fail(ENXIO);
    { static std::atomic<int> wlog{0};
      if ((type == 10 || type == 11 || type == 20 || type == 22 || type == 201 || type == 103 || type == 1 || type == 13) && wlog.fetch_add(1) < 60)
          fprintf(stderr, "[wifi] %d %s %s (%d) len %u\n", k.task().pid, get ? "GET" : "SET", type_name(type), type, len); }
    const std::string& ssid = config().ssid;
    if (!get) {   // SET: power, scan, associate, ... all accepted
        if (config().trace) fprintf(stderr, "[wifi] %d SET %s (%d) val %d len %u\n", k.task().pid, type_name(type), type, val, len);
        if (type == 10) {   // SCAN_REQ: results are ready at once; APPLE80211_M_SCAN_DONE (10) on KEV_IEEE80211_CLASS (6) / subclass 1
            g_scan_next = 0;
            uint8_t ev[16] = {'e', 'n', '0'};   // interface name
            post_kev(1, 6, 1, 10, ev, sizeof ev);
            if (config().known_network) post_wifi_status(10, nullptr, 0);
        }
        if (type == 20 && config().known_network) {   // ASSOCIATE: done at once (ASSOCIATE_RESULT reads success)
            g_assoc = 1;
            post_wifi_status(9, nullptr, 0);    // ASSOC_DONE
            post_wifi_status(2, nullptr, 0);    // SSID_CHANGED
            post_wifi_status(3, nullptr, 0);    // BSSID_CHANGED
            post_wifi_status(4, nullptr, 0);    // LINK_CHANGED
            post_link_event(true);
        }
        if (type == 22 && config().known_network && g_assoc.exchange(0) == 1) {   // DISASSOCIATE
            post_wifi_status(4, nullptr, 0);
            post_link_event(false);
        }
        // iOS 4+/10-12: iOS 11/12 wifid issues SET DISASSOCIATE (22) during startup (boot1..13,
        // boot21) without ever following it with SET ASSOCIATE (20). Dropping g_assoc to 0 and
        // posting KEV_DL_LINK_OFF caused configd to receive ENXIO from GET SSID and tear down
        // en0 via SIOCDIFADDR (boot21:1081), leaving mDNSResponder with no active interface
        // (kDNSServiceErr_NoSuchRecord). Keep the virtual card associated (matching pre-2b9e02a)
        // while still delivering LINK_CHANGED(down) to wifid for explicit DISASSOCIATE+ASSOCIATE
        // join flows, and replay LINK_CHANGED(up) on the next CURRENT_NETWORK poll (capped at 3).
        if (!config().known_network && (type == 22 || type == 20)) {
            uint8_t ev[48] = {'e', 'n', '0'};
            int32_t rssi = -45;
            if (type == 22) {
                uint32_t down = 1;
                memcpy(ev + 16, &down, 4);
                post_kev(1, 6, 1, 4, ev, sizeof ev);        // LINK_CHANGED: down (wifid only)
                if (g_disassoc_replays.fetch_add(1, std::memory_order_relaxed) < 3)
                    g_wifi_link_posted.store(false, std::memory_order_relaxed);
            } else {
                g_assoc = 1;
                post_kev(1, 6, 1, 2, ev, 16);               // SSID_CHANGED
                post_kev(1, 6, 1, 3, ev, 16);               // BSSID_CHANGED
                post_kev(1, 6, 1, 9, ev, sizeof ev);        // ASSOC_DONE: status 0 (success) at 16
                memcpy(ev + 20, &rssi, 4);
                g_wifi_link_posted.store(post_kev(1, 6, 1, 4, ev, sizeof ev) > 0, std::memory_order_relaxed); // LINK_CHANGED: up, rssi at 20
                g_dl_link_posted.store(post_link_event(true) > 0, std::memory_order_relaxed);                // KEV_DL_LINK_ON (en0)
            }
        }
        return kern::Ret::ok(0);
    }
    if (!associated() && (type == 201 || type == 103 || type == 1 || type == 9 || type == 50)) {   // not associated: no current network
        if (config().trace) fprintf(stderr, "[wifi] %d GET %s (%d) len %u -> ENXIO (not associated)\n", k.task().pid, type_name(type), type, len);
        return kern::Ret::fail(ENXIO);
    }
    // 201 (iOS 4) / 103 (iOS 6 wifid, polled with a 140-byte buffer): the associated network as one
    // apple80211_scan_result (Apple80211CopyCurrentNetwork).
    if (type == 201 || type == 103) g_scan_next = 0;
    // iOS 6+ wifid takes the link's RSSI only from APPLE80211_M_LINK_CHANGED (4): payload ifname[16],
    // is_linkdown (u32) at 16, rssi (i32) at 20 (__WiFiDeviceProcessLinkEvent: "Initializing lqm rssi
    // value"); it computes SCALED_RSSI from it and SpringBoard draws ceil(3 * scaled) Wi-Fi bars.
    // en0 is associated from boot here, so post both LINK_CHANGED(up) and KEV_DL_LINK_ON once
    // matching PF_SYSTEM sockets exist (and replay in on_kev_filter_installed if wifid registers
    // SIOCSKEVFILT v=1 c=6 s=1 after its first CURRENT_NETWORK poll, as seen in boot18.log).
    if (type == 103) {
        post_initial_wifi_link();
        post_initial_dl_link();
    }
    if (type == 11 || type == 201 || type == 103) {   // SCAN_RESULT / CURRENT_NETWORK: one apple80211_scan_result per call,
                        // then EIO ends the list (Apple80211 treats any other errno as a failed scan)
        if (type == 11 && g_scan_next++ > 0) {
            if (config().trace) fprintf(stderr, "[wifi] %d GET SCAN_RESULT len %u -> end\n", k.task().pid, len);
            return kern::Ret::fail(EIO);
        }
        const uint8_t slen = (uint8_t)std::min<size_t>(ssid.size(), 32);
        const uint32_t rates[8] = {1, 2, 5, 11, 6, 12, 24, 54};
        if (lp64 && data && len >= 152) {
            // 64-bit iOS 10-12 apple80211_scan_result (152 bytes, 0x98; verified from iOS 11/12 wifid):
            //   +0x00 version(u32)=1, +0x04 chan{version=1, chan=6, flags=0xa}
            //   +0x10 noise_valid(u16)=1, +0x12 noise(i16)=-92, +0x14 snr(i16)=47, +0x16 rssi(i16)=-45
            //   +0x18 beacon_int(u16)=100, +0x1a cap(u16)=0x1 (ESS open)
            //   +0x1c bssid[6], +0x22 nrates(u8)=8, +0x24 rates[15](u32)
            //   +0x60 ssid_len(u8), +0x61 ssid[32], +0x84 age(u32)=0
            //   +0x8a ie_len(u16) [in: capacity, out: written], +0x90 ie_data(u64 ptr)
            uint8_t r[0x8a] = {};
            auto put32 = [&](int o, uint32_t v) { memcpy(r + o, &v, 4); };
            auto put16 = [&](int o, int16_t v) { memcpy(r + o, &v, 2); };
            put32(0x00, 1);
            put32(0x04, 1); put32(0x08, 6); put32(0x0c, 0x2 | 0x8);    // channel 6, 20 MHz, 2.4 GHz
            put16(0x10, 1);                                            // asr_noise_valid = 1 (wifid skips NOISE/SNR/RSSI if 0)
            put16(0x12, -92); put16(0x14, 47); put16(0x16, -45);       // noise, snr, rssi (dBm)
            put16(0x18, 100); put16(0x1a, 0x1);                        // beacon interval, cap ESS (open)
            memcpy(r + 0x1c, kBssid, 6);
            r[0x22] = 8;
            memcpy(r + 0x24, rates, sizeof rates);
            r[0x60] = slen;
            memcpy(r + 0x61, ssid.data(), slen);
            uint16_t cap = 0;
            k.mem().read(data + 0x8a, &cap, 2);
            uint32_t ie_ptr = (uint32_t)kern::abi64::win(k.mem().r64(data + 0x90));
            std::vector<uint8_t> ie = {0, slen};
            ie.insert(ie.end(), ssid.begin(), ssid.begin() + slen);
            for (uint8_t b : {1, 8, 0x82, 0x84, 0x8b, 0x96, 0x0c, 0x18, 0x30, 0x6c, 3, 1, 6}) ie.push_back(b);
            k.mem().write(data, r, sizeof r);
            if (ie_ptr && cap >= ie.size()) {
                k.mem().write(ie_ptr, ie.data(), ie.size());
                uint16_t n = (uint16_t)ie.size();
                k.mem().write(data + 0x8a, &n, 2);
            } else {
                uint16_t z = 0;
                k.mem().write(data + 0x8a, &z, 2);
            }
            if (config().trace) fprintf(stderr, "[wifi] %d GET %s len %u (64b) -> \"%s\" ie=%zu/%u\n", k.task().pid,
                                        type == 11 ? "SCAN_RESULT" : "CURRENT_NETWORK", len, ssid.c_str(), ie.size(), cap);
            return kern::Ret::ok(0);
        }
        uint8_t r[140] = {};
        auto put32 = [&](int o, uint32_t v) { memcpy(r + o, &v, 4); };
        auto put16 = [&](int o, int16_t v) { memcpy(r + o, &v, 2); };
        put32(0, 1);
        put32(4, 1); put32(8, 6); put32(12, 0x2 | 0x8);    // channel 6, 20 MHz, 2.4 GHz
        // iOS 4 layout (from Apple80211's parser): noise 16, rssi 18, beacon 20, cap 22, bssid 24,
        // rate count 30, rates[15] 32, ssid_len 92, ssid 93.
        put16(16, -92); put16(18, -45);                     // noise, rssi (dBm)
        // iPhone OS 2.x reports RSSI on a positive scale, not dBm: Apple80211 `_addScanResultToList` drops a result
        // below the caller's minimum (Preferences passes 0, so -45 gave -3), and AirPortSettings
        // `_scanCompletedWithResults:` lists only RSSI >= SignalStrengthThreshold (default 10); its bars are
        // <=10 one, <=35 two, else three.
        if (config().apple80211_v2) put16(18, 60);
        put16(20, 100); put16(22, 0x1);                     // beacon interval, cap ESS (open)
        memcpy(r + 24, kBssid, 6);
        r[30] = 8;
        memcpy(r + 32, rates, sizeof rates);
        r[92] = slen;
        memcpy(r + 93, ssid.data(), slen);
        // iOS 3 layout: same fields to 0x80 (age), then ie_len (u16) at 0x88 and the caller's IE
        // buffer pointer at 0x8c (capacity in ie_len). iPhone OS 1.x: the same 4 bytes earlier (ie_len
        // 0x84, pointer 0x88, 140-byte record); its Apple80211Parse80211dIE fails on a NULL buffer.
        const uint32_t ie_off = config().scan_ie_v1 ? 0x84 : 0x88;
        const uint32_t ptr_off = lp64 ? (ie_off + 8) & ~7u : ie_off + 4;
        if (data && len >= ptr_off + (lp64 ? 8 : 4)) {
            uint16_t cap = (uint16_t)k.mem().r32(data + ie_off);
            uint32_t ie_ptr = lp64 ? (uint32_t)kern::abi64::win(k.mem().r64(data + ptr_off)) : k.mem().r32(data + ie_off + 4);
            std::vector<uint8_t> ie = {0, slen};
            ie.insert(ie.end(), ssid.begin(), ssid.begin() + slen);
            for (uint8_t b : {1, 8, 0x82, 0x84, 0x8b, 0x96, 0x0c, 0x18, 0x30, 0x6c, 3, 1, 6}) ie.push_back(b);
            k.mem().write(data, r, ie_off);
            if (ie_ptr && cap >= ie.size()) {
                k.mem().write(ie_ptr, ie.data(), ie.size());
                { uint16_t n = (uint16_t)ie.size(); k.mem().write(data + ie_off, &n, 2); }
            } else { uint16_t z = 0; k.mem().write(data + ie_off, &z, 2); }
        } else if (data && len) {
            std::vector<uint8_t> buf(len, 0);
            memcpy(buf.data(), r, std::min<size_t>(len, sizeof r));
            k.mem().write(data, buf.data(), len);
        }
        if (config().trace) fprintf(stderr, "[wifi] %d GET %s len %u -> \"%s\"\n", k.task().pid, type == 11 ? "SCAN_RESULT" : "CURRENT_NETWORK", len, ssid.c_str());
        return kern::Ret::ok(0);
    }
    std::vector<uint32_t> w;       // a version-prefixed record, as 32-bit words
    bool raw = false;
    std::vector<uint8_t> bytes;    // raw data (SSID, BSSID)
    int32_t oval = 0;
    bool err = false;
    switch (type) {
    case 1: raw = true; bytes.assign(ssid.begin(), ssid.end()); break;                          // SSID
    case 2: w = {1, 1 /* OPEN */, 0 /* NONE */}; break;                                       // AUTH_TYPE
    case 4: w = {1, 1, 6, 0x2 | 0x8 /* 20 MHz, 2.4 GHz */}; break;                              // CHANNEL
    case 5: w = {1, 0}; break;                                                                // POWERSAVE
    case 7: w = {1, 0, 15}; break;                                                            // TXPOWER
    case 8: if (config().apple80211_v2) oval = 54; w = {1, 1, 54, 0, 0, 0}; break;             // RATE
    case 9:                                                                                   // BSSID
        if (len == 6) { raw = true; bytes.assign(kBssid, kBssid + 6); }
        else { w = {1}; bytes.assign(kBssid, kBssid + 6); }
        break;
    case 12: w = {1}; break;                                                                  // CARD_CAPABILITIES
    case 13: oval = associated() ? 4 : 0; w = {1, (uint32_t)oval}; break;                     // STATE: RUN (INIT before associating)
    case 14: w = {1, 0x2 | 0x4 | 0x8 | 0x10, 0x8}; break;                                     // PHY_MODE: a/b/g/n, active g
    case 15: oval = 1; w = {1, 1}; break;                                                     // OP_MODE: STA
    case 16:                                                                                  // RSSI (dBm)
        // 2.x: {version, num_radios, unit, rssi[4], aggregate, ext[4], ext aggregate}, positive scale
        if (config().apple80211_v2) w = {1, 1, 0, 60, 0, 0, 0, 60, 0, 0, 0, 0, 0};
        else w = {1, 1, (uint32_t)-45, 0, 0, 0, (uint32_t)-45, 0};
        break;
    case 17: w = {1, 1, (uint32_t)-92, 0, 0, 0, (uint32_t)-92, 0}; break;                     // NOISE
    case 19: oval = 1; w = {1, 1, 1, 0, 0, 0}; break;                                         // POWER: on
    case 27: {                                                                                // SUPPORTED_CHANNELS
        w = {1, 11};
        for (uint32_t c = 1; c <= 11; c++) { w.push_back(1); w.push_back(c); w.push_back(0x2 | 0x8); }
        break;
    }
    case 28: oval = 1; w = {1, 1}; break;                                                     // LOCALE: FCC
    case 41: w = {1, 1}; break;                                                               // DTIM_INT
    case 43: case 44: {                                                                       // DRIVER / HARDWARE_VERSION
        const char* s = type == 43 ? "ios-user wlan 1.0" : "BCM4329";
        w = {1, (uint32_t)strlen(s)};
        bytes.assign(s, s + strlen(s) + 1);
        break;
    }
    case 50: oval = 0; w = {1, 0}; break;                                                     // ASSOCIATION_STATUS: success
    case 51: w = {1}; bytes = {'U', 'S', 0, 0}; break;                                        // COUNTRY_CODE
    case 10: case 20: err = true; break;                                                      // scan / associate requests: not gettable
    case 21: oval = 1; w = {1, (uint32_t)oval}; break;   // ASSOCIATE_RESULT: SUCCESS (1; 0 is UNAVAILABLE, which iOS 6 wifid polls until its join times out)
    case 106:   // RSSI bounds {min, max, threshold}: iOS 6 wifid logs them as "Device RSSI bounds" (RSSI_MIN/MAX);
                // real-driver-like values instead of zeros (the Wi-Fi bars come from the link event, not these)
        w = {1, (uint32_t)-90, (uint32_t)-40, (uint32_t)-80};
        break;
    case 204:                                                                                 // RSSI bounds {min, max, threshold}: iOS 3
        if (config().known_network) w = {1, (uint32_t)-90, (uint32_t)-40, (uint32_t)-80};      // scans drop networks below the threshold
        else w = {1};
        break;
    case 23:                                                                                  // STATUS_DEV_NAME (iOS 3 event device)
        if (config().known_network) { raw = true; bytes.assign(kWifiStatusDev, kWifiStatusDev + strlen(kWifiStatusDev) + 1); }
        else w = {1};
        break;
    default: w = {1}; break;
    }
    if (config().trace) fprintf(stderr, "[wifi] %d GET %s (%d) len %u -> %s\n", k.task().pid, type_name(type), type, len, err ? "EOPNOTSUPP" : "ok");
    if (err) return kern::Ret::fail(EOPNOTSUPP);
    std::vector<uint8_t> out;
    if (raw) out = bytes;
    else {
        out.resize(w.size() * 4);
        memcpy(out.data(), w.data(), out.size());
        out.insert(out.end(), bytes.begin(), bytes.end());
    }
    if (data && len) {
        std::vector<uint8_t> buf(len, 0);
        memcpy(buf.data(), out.data(), std::min<size_t>(len, out.size()));
        k.mem().write(data, buf.data(), len);
    }
    if (raw) k.mem().w32(a + 24, (uint32_t)std::min<size_t>(len ? len : out.size(), out.size()));
    k.mem().w32(a + 20, (uint32_t)oval);
    return kern::Ret::ok(0);
}

}  // namespace net::wifi
