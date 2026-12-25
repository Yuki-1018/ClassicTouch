# ClassicTouch

ClassicTouch is a native multi-engine ARM virtualization and emulation app for modern iOS and iPadOS devices (iOS 15.0+). It supports classic 32-bit and 64-bit iOS versions alongside Android, Firefox OS, Windows RT / Windows 10 ARMv7, Chrome OS, and Ubuntu Touch with Metal rendering, native multitouch, and JIT acceleration.

## Supported Platforms

| Engine | Library | Guest Platforms |
| :--- | :--- | :--- |
| **iPhone 5s (64-bit Darwin/XNU)** | `libios5s.dylib` | iPhone 5s (`n51ap` / `iPhone6,1`) — **iOS 12.x** (`12.0`–`12.5.8`), **iOS 11.x** (`11.0`–`11.4.1`), **iOS 10.x** (`10.0.1`–`10.3.3`) via Purplish-derived usermode Darwin/XNU + Dynarmic A64 + host OpenGLES GPU bridge (`OpenGLES-arm64`) |
| **Classic iOS (Apple SoC QEMU)** | `libqemu-arm.dylib` | iPhone 2G / 3GS / 4 / 5, iPod touch 1G–4G, iPad 1G (iPhone OS 1.0 – iOS 10.3.4; 329+ catalog builds) |
| **Android / Firefox OS (Goldfish)** | `libqemu-android.dylib` | Android ARMv7 (with integrated APK installer) & Firefox OS (B2G) |
| **Virt (QEMU ARM32 `virt`)** | `libqemu-winrt.dylib` | Windows RT / Windows 10 ARMv7, Chrome OS (ARM32), Ubuntu Touch (14.09 / 15.04) |

## Key Features

- **Metal Direct Rendering (`IOSMetalView`)**: Zero-copy `IOSurface` presentation at native 60Hz / 120Hz ProMotion refresh rates with iPad multitasking (Split View, Slide Over, Stage Manager).
- **Audio & Sensors**: Low-latency CoreAudio (`IOSAudioBridge`, 44.1 kHz) and CoreMotion accelerometer/gyroscope forwarding (`IOSMotionManager`).
- **JIT Acceleration**: Dual-mapped RX/RW code cache (`mach_vm_remap`) and `MAP_JIT` / persistent JIT code cache with TXM / StikDebug breakpoint handling (`henge-brk.S`).
- **In-Process Firmware Preparation**: Automated IPSW download, validation, decryption, APFS/HFS+ extraction, and guest setup (`libfirmwarekit.a` / `engines/ios5s/native/ipsw/`).
- **App Sideloading & Connectivity**: Built-in `.ipa` / `.apk` installers, virtual `usbmuxd` USB bridge (`ios_usb_mux.mm`), Wi-Fi emulation, and HTTPS root CA proxy (`ios_network_proxy.mm`).

## Repository Layout

```text
.
├── src/                  # iOS app UI, Metal view, audio/motion/USB/proxy bridges
├── engines/ios5s/        # Isolated 64-bit iPhone 5s engine (Purplish-derived + Dynarmic)
├── patches/              # Patches applied to pinned upstream refs (LightTouch, qemu-ios, Dynarmic)
├── Resources/            # Firmware catalogs, localized strings, app icons, Settings.bundle, LICENSE.txt
├── scripts/              # Cross-compilation, packaging, and CI scripts
├── .github/workflows/    # GitHub Actions CI (macOS runner)
├── LICENSE               # GNU GPL-2.0 full text
└── NOTICE.md             # Upstream attributions & third-party license notices
```

## Building

### GitHub Actions (Recommended)
Pushes to `work/**` trigger `.github/workflows/build.yml` (`scripts/ci.sh`):
- Default push: builds `dist/ClassicTouch.ipa` and `dist/ClassicTouch.tipa` (`ccache`-accelerated).
- Commit message with `[diagnose]`: runs automated headless boot diagnostics.
- Commit message with `[both] [diagnose]`: runs full IPA build + boot diagnostics.
- Add `[ios11]` or `[ios10]` with `[diagnose]` to test iOS 11.4.1 or iOS 10.3.3 instead of iOS 12.5.8.

### Local / Manual Build Order
```sh
sh scripts/build_deps.sh
sh scripts/build_portable.sh
sh scripts/build_firmwarekit.sh
sh scripts/build_engine.sh
sh scripts/build_android_engine.sh
sh scripts/build_winrt_engine.sh
sh scripts/build_ios5s_engine.sh   # required before build_app.sh
sh scripts/build_app.sh            # builds & packages dist/ClassicTouch.{ipa,tipa,deb}
```

### Build Outputs (`dist/`)

| Artifact | Target |
| :--- | :--- |
| `dist/ClassicTouch.tipa` | TrollStore (full entitlements, no revokes) |
| `dist/ClassicTouch.ipa` | AltStore, SideStore, Sideloadly, Xcode |
| `dist/ClassicTouch_2.0.0_iphoneos-arm64.deb` | Jailbroken devices (Sileo, Zebra, Filza, `dpkg`) |

## License & Acknowledgments

- **ClassicTouch app & QEMU/LightTouch engines**: GNU General Public License v2.0 ([LICENSE](LICENSE))
- **iPhone 5s engine (`engines/ios5s/`, `libios5s.dylib`)**: Derived from [Purplish](https://github.com/olliemunday/Purplish) under **GPL-3.0**, using [Dynarmic](https://github.com/azahar-emu/dynarmic) (**0BSD**).
- Full upstream attributions and third-party library licenses are listed in [NOTICE.md](NOTICE.md).
