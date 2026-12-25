# Open Source Notices & Licenses

ClassicTouch incorporates and builds upon multiple open-source projects. Each component remains subject to its respective license terms:

- **ClassicTouch App & QEMU / LightTouch Engines** (`src/`, `libqemu-*.dylib`, `libfirmwarekit.a`, `liblighttouch.a`): **GNU General Public License Version 2 (GPL-2.0)**. See [LICENSE](LICENSE).
- **iPhone 5s Usermode Engine** (`engines/ios5s/`, `libios5s.dylib`): Derived from **Purplish** and licensed under **GNU General Public License Version 3 (GPL-3.0)**; built as an isolated dynamic library (`RTLD_LOCAL`, exporting only `_ios5s_*`).
- **Dynarmic Recompiler**: Licensed under the **BSD Zero Clause License (0BSD)**.

Copyright (C) 2026 ClassicTouch Authors.

---

## 1. Upstream & Referenced Projects

| Project | Authors / Maintainers | License | Role in ClassicTouch |
| :--- | :--- | :--- | :--- |
| **[Purplish](https://github.com/olliemunday/Purplish)** | Ollie Munday & contributors | GPL-3.0 | Base for the isolated iPhone 5s usermode Darwin/XNU engine (`engines/ios5s/`, `libios5s.dylib`) |
| **[Dynarmic](https://github.com/azahar-emu/dynarmic)** | MerryMage & Azahar contributors | 0BSD | ARM A32/A64 dynamic recompiler used by `libios5s.dylib` |
| **[LightTouch](https://github.com/blake-lucas/LightTouch)** | Blake Lucas & contributors (2024–2026) | GPL-2.0 | Mobile emulation architecture, firmware preparation (`lighttouch-firmware`), and portable runtime |
| **[QEMU](https://github.com/qemu/qemu) & qemu-ios** ([blake-lucas](https://github.com/blake-lucas/qemu-ios), [devos50](https://github.com/devos50/qemu-ios), [samhenrigold](https://github.com/samhenrigold/qemu-ios)) | Fabrice Bellard, QEMU Project, devos50, Blake Lucas, Sam Henri Gold (2003–2026) | GPL-2.0 / LGPL-2.1 | Apple SoC, Goldfish, and ARM `virt` engines (`libqemu-arm`, `libqemu-android`, `libqemu-winrt`) |
| **[LightTouchMac](https://github.com/samhenrigold/LightTouchMac)** | Sam Henri Gold (2024–2026) | GPL-2.0 | Metal `MTKView` rendering pipeline and shader architecture |
| **[Henge](https://github.com/Leviidev/Henge)** | Leviidev | GPL-2.0-or-later | iOS JIT/TXM research and StikDebug breakpoint trap handler (`henge-brk.S`) |
| **[Podium](https://github.com/Leviidev/Podium)** | Leviidev | GPL-2.0-or-later | Mobile emulation framework and system bridge reference |
| **[Inferno](https://github.com/MakrSas/Inferno)** | MakrSas / ChefKiss (2021–2026) | GPL-3.0 / AGPL-3.0 | iOS kernel virtualization research reference |
| **[Kernarium](https://github.com/imxieyi/Kernarium)** | imxieyi (2021–2026) | GPL-2.0 | Apple SoC / S5L8960X hardware emulation reference |
| **[iphone-1-emulator](https://github.com/kelindi/iphone-1-emulator)** | kelindi (2020–2026) | GPL-2.0 | Early S5L8900 iPhone OS 1.x emulation research reference |
| **[WindowsiOS](https://github.com/ammaarreshi/WindowsiOS)** | Ammaar Reshi | MIT | iOS JIT acceleration & VM execution techniques |
| **[LinuxRunner](https://github.com/mxhm11cr/LinuxRunner)** | mxhm11cr | MIT | iOS JIT compilation & VM execution reference |

---

## 2. Bundled & Linked Third-Party Libraries

| Library | License | Copyright |
| :--- | :--- | :--- |
| **libslirp** | BSD-2-Clause / BSD-4-Clause / MIT | Copyright (c) 1995–1996 Danny Gasparovski; 2018–2026 Slirp contributors |
| **pixman** | MIT | Copyright (c) 2000–2026 Keith Packard, Red Hat, Inc., and contributors |
| **GLib (`libglib-2.0`)** | LGPL-2.1-or-later | Copyright (c) 1995–2026 Peter Mattis, Spencer Kimball, Josh MacDonald, GNOME contributors |
| **OpenSSL (`libcrypto`, `libssl`)** | Apache-2.0 | Copyright (c) 1998–2026 The OpenSSL Project Authors |
| **PCRE2 (`libpcre2-8`)** | BSD-3-Clause | Copyright (c) 1997–2026 University of Cambridge and Zoltan Herczeg |
| **libffi** | MIT | Copyright (c) 1996–2026 Anthony Green, Red Hat, Inc., and contributors |
| **zlib** | Zlib | Copyright (c) 1995–2026 Jean-loup Gailly and Mark Adler |
