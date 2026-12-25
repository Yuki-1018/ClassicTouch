#!/bin/bash
# ClassicTouch CI entry point (GitHub Actions macOS runner; also runnable locally).
#
# Usage: sh scripts/ci.sh [build|diagnose|both]   (default: build)
#   build    deps -> portable -> firmwarekit -> engines (qemu-arm/android/winrt)
#            -> ios5s -> app -> dist/ClassicTouch.ipa (unsigned, ldid adhoc)
#   diagnose host ios-user harness + automated boot test (iOS 12.5.8 default,
#            or iOS 11.4.1 with [ios11] / iOS 10.3.3 with [ios10] / DIAGNOSE_IOS=...).
#            IPSWs are fetched at runtime from Apple CDN per Resources/ios5s-catalog.json
#            and cached in build/diagnose-cache/; no Apple binaries are stored in git.
set -euo pipefail

MODE="${1:-build}"
if [ "$MODE" = both ]; then
    HEAD_MSG="$(git log -1 --format=%B 2>/dev/null || true)"
    case "$HEAD_MSG" in
        *"[both]"*) ;;
        *"[diagnose]"*)
            MODE=diagnose
            echo "MODE downgraded both->diagnose ([diagnose] commit; add [both] for full build)"
            ;;
    esac
fi

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
export JOBS="${JOBS:-$(sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || echo 4)}"
if command -v ccache >/dev/null 2>&1; then
    export CCACHE_DIR="${CCACHE_DIR:-$ROOT/build/ccache}"
    export CCACHE_MAXSIZE="${CCACHE_MAXSIZE:-2G}"
    export CCACHE_SLOPPINESS="${CCACHE_SLOPPINESS:-include_file_mtime,include_file_ctime,time_macros}"
    mkdir -p "$CCACHE_DIR"
fi

step() { echo "=== STEP $1 $(date +%H:%M:%S) ==="; }
hash_stdin() {
    if command -v shasum >/dev/null 2>&1; then
        shasum -a 256 | cut -d' ' -f1
    else
        sha256sum | cut -d' ' -f1
    fi
}

trap 'rc=$?; if [ $rc -ne 0 ] && [ -f ci.log ]; then tail -15 ci.log | while IFS= read -r l; do echo "::error::$l"; done; fi' EXIT

# Pinned upstream refs (local modifications live in patches/).
LIGHTTOUCH_URL="https://github.com/blake-lucas/LightTouch.git"
LIGHTTOUCH_REV="e9b8d8e2e00014c8911d6c64c9c5c1d081d5a1f0"
QEMU_IOS_URL="https://github.com/blake-lucas/qemu-ios.git"
QEMU_IOS_REV="caccc2bd009c066718695ef20ac83e3541c45fcb"
DYNARMIC_URL="https://github.com/azahar-emu/dynarmic.git"
DYNARMIC_REV="a46601580d5512d324104f985b5f0209dc980ddc"

clone_pinned() { # url rev dir [patch]
    local url="$1" rev="$2" dir="$3" patch="${4:-}"
    local stamp
    stamp="$( { echo "$rev"; cat "$patch" 2>/dev/null; } | hash_stdin )"
    if [ -d "$dir/.git" ] && [ "$(cat "$dir/.ci-clone-stamp" 2>/dev/null)" = "$stamp" ] \
        && [ "$(git -C "$dir" rev-parse HEAD 2>/dev/null)" = "$rev" ]; then
        echo "$dir @ cached $(git -C "$dir" rev-parse --short HEAD) (stamp OK)"
        return 0
    fi
    if [ ! -d "$dir/.git" ]; then
        rm -rf "$dir"
        git clone -q --filter=blob:none "$url" "$dir"
    fi
    git -C "$dir" fetch -q origin "$rev" 2>/dev/null || git -C "$dir" fetch -q origin
    git -C "$dir" checkout -q -f "$rev"
    git -C "$dir" clean -qfd
    git -C "$dir" submodule update -q --init --recursive 2>/dev/null || true
    if [ -n "$patch" ] && [ -s "$patch" ]; then
        git -C "$dir" apply "$ROOT/$patch"
        echo "applied $patch to $dir"
    fi
    echo "$stamp" > "$dir/.ci-clone-stamp"
    echo "$dir @ $(git -C "$dir" rev-parse --short HEAD)"
}

decode_b64() { # file.b64 -> file
    local src="$1" dst="${1%.b64}"
    [ -f "$dst" ] || base64 -d "$src" > "$dst" 2>/dev/null || base64 -D -i "$src" -o "$dst"
}

prepare_dynarmic() {
    clone_pinned "$DYNARMIC_URL" "$DYNARMIC_REV" build/dynarmic patches/dynarmic.patch
    local oak_stamp
    oak_stamp="$(hash_stdin < "$ROOT/patches/dynarmic-oaknut.patch")"
    if [ "$(cat build/dynarmic/externals/oaknut/.ci-oak-stamp 2>/dev/null)" != "$oak_stamp" ]; then
        git -C build/dynarmic/externals/oaknut checkout -q -f -- .
        git -C build/dynarmic/externals/oaknut apply "$ROOT/patches/dynarmic-oaknut.patch"
        echo "$oak_stamp" > build/dynarmic/externals/oaknut/.ci-oak-stamp
        echo "applied patches/dynarmic-oaknut.patch"
    fi
    export DYNARMIC_SRC="$ROOT/build/dynarmic"
    decode_b64 engines/ios5s/native/ipsw/bootstrap/apt7-lib_0.7.25.3-16.tar.gz.b64
    decode_b64 engines/ios5s/native/gles/guest/prebuilt/OpenGLES-armv6-armv7.b64
}

prepare_common() {
    step refs
    clone_pinned "$LIGHTTOUCH_URL" "$LIGHTTOUCH_REV" refs/LightTouch patches/lighttouch.patch
    clone_pinned "$QEMU_IOS_URL" "$QEMU_IOS_REV" refs/qemu-ios-blake patches/qemu-ios.patch
    prepare_dynarmic
}

prepare_diagnose_refs() {
    step refs
    prepare_dynarmic
}

prepare_toolchain() {
    step toolchain
    # shellcheck disable=SC1091
    source scripts/env.sh
    mkdir -p build/wrappers
    printf '#!/bin/sh\nexec "%s/clang" -target %s -isysroot "%s" "$@"\n' "$TC" "$TRIPLE" "$SDK" > build/wrappers/clang-ios
    printf '#!/bin/sh\nexec "%s/clang++" -target %s -isysroot "%s" "$@"\n' "$TC" "$TRIPLE" "$SDK" > build/wrappers/clangxx-ios
    printf '#!/bin/sh\nexec "%s/ar" "$@"\n' "$TC" > build/wrappers/ar-ios
    if [ "$(uname -s)" = Darwin ]; then
        printf '#!/bin/sh\nexec /usr/bin/xcrun "$@"\n' > build/wrappers/xcrun
    else
        printf '#!/bin/sh\nif [ "$1" = ranlib ]; then shift; exec "%s/ranlib" "$@"; fi\nexec "$@"\n' "$TC" > build/wrappers/xcrun
    fi
    chmod +x build/wrappers/*
    echo 'export PATH="$HOME/.cargo/bin:$PATH"' > build/rust-env.sh
    if ! command -v cargo >/dev/null && [ ! -x "$HOME/.cargo/bin/cargo" ]; then
        curl -fsSL https://sh.rustup.rs | sh -s -- -y --profile minimal --default-toolchain stable
    fi
    export PATH="$HOME/.cargo/bin:$PATH"
    rustup target add aarch64-apple-ios >/dev/null 2>&1 || true
    cargo --version; clang --version | head -1; echo "SDK=$SDK JOBS=$JOBS"
}

sysroot_stamp() {
    cat scripts/build_deps.sh scripts/build_portable.sh scripts/build_firmwarekit.sh \
        scripts/env.sh patches/qemu-ios.patch patches/lighttouch.patch 2>/dev/null | hash_stdin || true
}

do_build() {
    prepare_common
    prepare_toolchain
    STAMP="$(sysroot_stamp)"
    if [ "$(cat build/sysroot/.ci-stamp 2>/dev/null)" != "$STAMP" ]; then
        echo "sysroot stamp mismatch; wiping cached sysroot"
        rm -rf build/sysroot
        mkdir -p build/sysroot/lib/pkgconfig build/sysroot/include
    else
        echo "sysroot stamp OK; reusing cached deps"
    fi
    step deps;        sh scripts/build_deps.sh
    step portable;    sh scripts/build_portable.sh
    step firmwarekit; sh scripts/build_firmwarekit.sh
    echo "$STAMP" > build/sysroot/.ci-stamp

    ESTAMP="$(cat scripts/build_engine.sh scripts/build_android_engine.sh \
        scripts/build_winrt_engine.sh scripts/env.sh 2>/dev/null | hash_stdin || true)"
    if [ "$(cat build/qemu-ios/.engine-stamp 2>/dev/null)" != "$ESTAMP" ]; then
        echo "engine stamp mismatch; forcing qemu reconfigure"
        rm -f build/qemu-ios/build.ninja build/qemu-android/build.ninja build/qemu-winrt/build.ninja
        mkdir -p build/qemu-ios && echo "$ESTAMP" > build/qemu-ios/.engine-stamp
    fi
    step engine-ios;     sh scripts/build_engine.sh
    step engine-android; sh scripts/build_android_engine.sh
    step engine-winrt;   sh scripts/build_winrt_engine.sh
    step ios5s;          bash scripts/build_ios5s_engine.sh
    step app;            bash scripts/build_app.sh

    step verify
    ls -lh dist/ClassicTouch.ipa build/Frameworks/
    nm -gU build/Frameworks/libios5s.dylib | awk '$2=="T"{print $3}' | grep -v '^_ios5s_' > build/ios5s-leaked-symbols.txt || true
    if [ -s build/ios5s-leaked-symbols.txt ]; then
        echo "error: libios5s leaks non-_ios5s_ symbols:"
        cat build/ios5s-leaked-symbols.txt
        exit 1
    fi
    echo "libios5s symbol isolation OK"
    if command -v ccache >/dev/null 2>&1; then ccache -s | head -12 || true; fi
    unzip -l dist/ClassicTouch.ipa | tail -5
}

do_diagnose() {
    prepare_diagnose_refs
    step diagnose-build
    unset CFLAGS CXXFLAGS LDFLAGS OPT_CFLAGS PKG_CONFIG_LIBDIR PKG_CONFIG_PATH PKG_CONFIG_SYSROOT_DIR SDKROOT || true
    if [ "$(uname -s)" = Darwin ]; then
        export CC=/usr/bin/clang CXX=/usr/bin/clang++ AR=/usr/bin/ar RANLIB=/usr/bin/ranlib
        export SDKROOT="$(xcrun --sdk macosx --show-sdk-path)"
        mkdir -p build/wrappers-host
        printf '#!/bin/sh\nexec /usr/bin/xcrun --sdk macosx mig "$@"\n' > build/wrappers-host/mig
        chmod +x build/wrappers-host/mig
        export PATH="$ROOT/build/wrappers-host:$PATH"
    else
        unset CC CXX AR RANLIB STRIP NM LIPO || true
    fi

    # Incremental host harness build with ccache: only wipe the CMake build dir when
    # CMakeLists.txt, dynarmic rev/patches, or ccache availability changes.
    mkdir -p build/diagnose-cache
    CCACHE_BIN="$(command -v ccache || true)"
    CCACHE_CMAKE_ARGS=()
    if [ -n "$CCACHE_BIN" ]; then
        CCACHE_CMAKE_ARGS=(
            -DCMAKE_C_COMPILER_LAUNCHER="$CCACHE_BIN"
            -DCMAKE_CXX_COMPILER_LAUNCHER="$CCACHE_BIN"
            -DCMAKE_OBJC_COMPILER_LAUNCHER="$CCACHE_BIN"
            -DCMAKE_OBJCXX_COMPILER_LAUNCHER="$CCACHE_BIN"
        )
    fi
    HARNESS="build/diagnose-cache/harness-build"
    IPSW2ROOT_BUILD="build/diagnose-cache/ipsw2root-build"
    CFG_HASH="$( {
        cat engines/ios5s/native/CMakeLists.txt engines/ios5s/native/gles/CMakeLists.txt \
            engines/ios5s/native/ipsw/CMakeLists.txt patches/dynarmic.patch patches/dynarmic-oaknut.patch 2>/dev/null
        echo "diagnose-gles-on-v2:$DYNARMIC_REV:${CCACHE_BIN:+ccache}"
    } | hash_stdin )"
    if [ "$(cat build/diagnose-cache/.cfg-hash 2>/dev/null)" != "$CFG_HASH" ] \
        || [ ! -f "$HARNESS/build.ninja" ] || [ ! -f "$IPSW2ROOT_BUILD/build.ninja" ]; then
        echo "harness config hash mismatch; reconfiguring harness"
        rm -rf "$HARNESS" "$IPSW2ROOT_BUILD"
        cmake -G Ninja -S engines/ios5s/native -B "$HARNESS" \
            -DCMAKE_BUILD_TYPE=Release \
            -DDYNARMIC_SRC="$ROOT/build/dynarmic" \
            ${CCACHE_CMAKE_ARGS[@]+"${CCACHE_CMAKE_ARGS[@]}"} \
            -DIOS_USER_SOFTMEM=ON -DIOS_USER_GLES=ON -DIOS_USER_GLES_MINIGLIB=ON -DIOS_USER_EMBEDDED_DYLIB=OFF \
            -DIOS_USER_DUAL_MAP=OFF -DIOS_USER_MAPJIT_AUTO=OFF -DIOS_USER_GUEST_VD=OFF \
            -DIOS_USER_ROOTCA=OFF -DIOS_USER_HOST_APP=OFF
        cmake -G Ninja -S engines/ios5s/native/ipsw -B "$IPSW2ROOT_BUILD" \
            -DCMAKE_BUILD_TYPE=Release \
            ${CCACHE_CMAKE_ARGS[@]+"${CCACHE_CMAKE_ARGS[@]}"}
        echo "$CFG_HASH" > build/diagnose-cache/.cfg-hash
    else
        echo "harness config hash OK; incremental ninja + ccache build"
    fi
    ninja -C "$HARNESS" -j"$JOBS" ios-user
    ninja -C "$IPSW2ROOT_BUILD" -j"$JOBS" ipsw2root
    IOS_USER="$(find "$HARNESS" -name ios-user -type f | head -1)"
    IPSW2ROOT="$(find "$IPSW2ROOT_BUILD" -name ipsw2root -type f | head -1)"
    echo "ios-user=$IOS_USER ipsw2root=$IPSW2ROOT"

    step diagnose-ipsw
    mkdir -p build/diagnose build/diagnose-cache
    DIAG_IOS="${DIAGNOSE_IOS:-12.5.8}"
    DIAG_SECS="${DIAGNOSE_SECONDS:-480}"
    case "$(git log -1 --format=%B 2>/dev/null || true)" in
        *"[ios11]"*) DIAG_IOS="${DIAGNOSE_IOS:-11.4.1}" ;;
        *"[ios10]"*) DIAG_IOS="${DIAGNOSE_IOS:-10.3.3}" ;;
    esac
    case "$(git log -1 --format=%B 2>/dev/null || true)" in
        *"[diag30]"*) DIAG_SECS=30; export IOSUSER_WAITDUMP=15 IOSUSER_DUMP_THREADS=1 ;;
        *"[diag90]"*) DIAG_SECS=90; export IOSUSER_WAITDUMP=45 IOSUSER_DUMP_THREADS=1 ;;
    esac
    export DIAG_IOS
    echo "diagnose iOS $DIAG_IOS"
    read -r IPSW_URL IPSW_FILE IPSW_SHA1 <<EOF
$(python3 -c "
import json,sys
d=json.load(open('Resources/ios5s-catalog.json'))
e=[x for x in d['entries'] if x['version']==sys.argv[1] and x['product_type']=='iPhone6,1'][0]
print(e['url'], e['filename'], e['sha1'])" "$DIAG_IOS")
EOF
    IPSW="build/diagnose-cache/$IPSW_FILE"
    PKG_TAR="build/diagnose-cache/pkg-$IPSW_SHA1.tar"
    if [ -f "$PKG_TAR" ]; then
        echo "rootfs tar cache present; skipping IPSW download"
    else
        if [ ! -f "$IPSW" ]; then
            curl -fL --retry 3 -o "$IPSW.part" "$IPSW_URL" && mv "$IPSW.part" "$IPSW"
        fi
        echo "$IPSW_SHA1  $IPSW" | { shasum -a 1 -c - 2>/dev/null || sha1sum -c -; }
    fi

    step diagnose-extract
    rm -rf build/diagnose-pkg && mkdir -p build/diagnose-pkg
    EXTRACT_T0=$(date +%s)
    if [ -f "$PKG_TAR" ]; then
        tar -xf "$PKG_TAR" -C build/diagnose-pkg 2>/dev/null || true
        echo "rootfs tar cache unpacked"
    fi
    if [ ! -f build/diagnose-pkg/rootfs/sbin/launchd ]; then
        rm -rf build/diagnose-pkg && mkdir -p build/diagnose-pkg
        "$IPSW2ROOT" "$IPSW" build/diagnose-pkg --board n51ap --keep-dmg
        rm -rf build/diagnose-pkg/.tmp
        tar -cf "$PKG_TAR.part" -C build/diagnose-pkg . 2>/dev/null && mv "$PKG_TAR.part" "$PKG_TAR" || rm -f "$PKG_TAR.part"
    fi
    echo "extract_seconds=$(( $(date +%s) - EXTRACT_T0 ))"
    if [ -f "$PKG_TAR" ]; then rm -f "$IPSW"; fi

    step diagnose-boot
    rm -rf build/diagnose/overlay build/diagnose/png && mkdir -p build/diagnose/overlay build/diagnose/png
    mkdir -p build/diagnose/overlay/System/Library/Frameworks/OpenGLES.framework
    if [ -f "$ROOT/build/ios5s/OpenGLES-arm64" ] \
        && [ ! "$ROOT/engines/ios5s/native/gles/guest/gles-public/opengles.c" -nt "$ROOT/build/ios5s/OpenGLES-arm64" ]; then
        cp "$ROOT/build/ios5s/OpenGLES-arm64" build/diagnose/overlay/System/Library/Frameworks/OpenGLES.framework/OpenGLES
    else
        bash engines/ios5s/native/gles/guest/build-arm64.sh \
            "$ROOT/engines/ios5s/native/gles/guest/prebuilt/OpenGLES-armv6-armv7" \
            "$ROOT/build/diagnose/OpenGLES"
        cp build/diagnose/OpenGLES build/diagnose/overlay/System/Library/Frameworks/OpenGLES.framework/OpenGLES
    fi

    printf '%s\n' \
        '180 button home 100' '200 png w1' \
        '240 tap 320 568' '260 png w2' \
        '300 swipe 320 1000 320 300 400' '330 png w3' \
        '380 button home 100' '395 button home 100' '410 png w4' \
        '420 tap 320 672' '440 png w5' \
        > build/diagnose/input.script
    if [ "$DIAG_IOS" = "11.4.1" ] || [ "$DIAG_IOS" = "10.3.3" ]; then export IOSUSER_DUMP_SYSLOG=1; fi
    set +e
    PURPLISH_DYLD_NO_CLOSURES=1 IOSUSER_JIT64_CACHE_MB=64 IOSUSER_ECHO_STDERR=1 \
        "$IOS_USER" \
        --profile "ios$DIAG_IOS:n51ap" \
        --root "$ROOT/build/diagnose-pkg/rootfs" \
        --devicetree "$ROOT/build/diagnose-pkg/DeviceTree.bin" \
        --overlay "$ROOT/build/diagnose/overlay" \
        --headless --gl on --seconds "$DIAG_SECS" \
        --png-dir "$ROOT/build/diagnose/png" --png-every 10 --script "$ROOT/build/diagnose/input.script" \
        /sbin/launchd > build/diagnose/boot.log 2>&1
    echo "$?" > build/diagnose/exit.txt
    echo "ios-user exit=$(cat build/diagnose/exit.txt)"
    set -e

    echo "--- boot summary ---"
    python3 - <<'PYEOF' || true
import os, re
from collections import Counter

log = open('build/diagnose/boot.log', errors='replace').read()
lines = log.splitlines()

def cnt(pat):
    return len(re.findall(pat, log, re.I))

frames_m = None
for l in reversed(lines):
    frames_m = re.search(r'(\d+) frames \((\d+) shown', l)
    if frames_m:
        break

ff_m = re.search(r'first frame presented at ([0-9.]+ s)', log)
dt_m = re.search(r'\[iokit\] device tree:[^\n]+', log)
gles_hello = cnt(r'\[gles\] shim hello')
sb_term = cnt(r'SpringBoard.*(?:killed by signal|terminated by signal|exited with [^0])')
setup_term = cnt(r'Setup\.app/Setup.*(?:killed by signal|terminated by signal)')
mig_cnt = cnt(r'migrationpluginwrapper')
crashes = []
for idx, l in enumerate(lines):
    if 'guest fault' in l:
        crashes.extend(x.strip()[:220] for x in lines[idx:idx+8])
    elif 'killed by signal' in l or 'Terminating app' in l:
        crashes.append(l.strip()[:160])
crashes = crashes[-20:]
dyld_gl = cnt(r'\[dyld\] open .*OpenGLES\.framework/OpenGLES')
pngs = sorted(os.listdir('build/diagnose/png')) if os.path.isdir('build/diagnose/png') else []
png_best = max((os.path.getsize(os.path.join('build/diagnose/png', f)) for f in pngs if f.endswith('.png')), default=0)

summary = [
    f"first_frame={ff_m.group(1) if ff_m else 'none'}",
    f"frames={frames_m.group(1) if frames_m else '?'}",
    f"shown={frames_m.group(2) if frames_m else '?'}",
    f"gles={gles_hello}",
    f"dyld_gl={dyld_gl}",
    f"mig={mig_cnt}",
    f"sb_term={sb_term}",
    f"setup_term={setup_term}",
    f"png_best={png_best}",
    f"bootlog_lines={len(lines)}",
]
if dt_m:
    summary.append(f"dt={dt_m.group(0)[:120]}")
print("::notice::DIAG " + " ".join(summary))
if crashes:
    print("::notice::DIAG2 crashes=" + " | ".join(crashes)[:3000])
if not ff_m or gles_hello == 0 or sb_term > 0 or setup_term > 0 or png_best < 20000 or int(frames_m.group(1) if frames_m else 0) < 20:
    if len(lines) <= 200:
        print("::notice::DIAG3 tail=" + " | ".join(l.strip()[:140] for l in lines)[-3800:])
    else:
        procs = []
        for l in lines:
            if 'SETEXEC' in l:
                p = l.split('SETEXEC)')[-1].strip().split()[0]
                pid = l.split()[1]
                procs.append(f"+{pid}:{os.path.basename(p)}")
            elif 'exited with' in l or 'killed by signal' in l:
                if 'CommCenter' not in l:
                    procs.append(l.strip().replace('[proc] ', '')[:80])
        gfx = [
            (l.strip()[:600] if 'swap block' in l else l.strip()[:140]) for l in lines
            if any(k in l for k in ('[gfx]', '[vsync]', '[gles]', 'IOCoreSurfaceRoot', 'AppleCLCD', 'Setup.app', 'abort_with_payload', 'connect_method', '0xe000', 'UNIMPLEMENTED'))
            and not any(s in l for s in ('task_register_dyld', 'io_registry_entry_get_property', 'get_property'))
        ]
        print("::notice::DIAG3 procs=" + " ".join(procs[-40:])[:1700] + " || gfx=" + " | ".join(gfx[:20])[:1800])
        if len(gfx) > 20:
            print("::notice::DIAG3B gfx_tail=" + " | ".join(gfx[-25:])[:3400])
    hid_lines = [l.strip()[:140] for l in lines if '[glue] hid:' in l or '[fail] gfx AppleCLCD' in l or 'SpringBoard' in l and 'SETEXEC' in l or 'Setup.app/Setup' in l and 'SETEXEC' in l]
    if hid_lines:
        print("::notice::DIAG4 hid=" + " | ".join(hid_lines[-12:])[:2000])
    import struct
    cp = "build/diagnose-pkg/rootfs/System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64"
    if os.path.isfile(cp) and os.environ.get("DIAG_IOS") == "10.3.3":
        with open(cp, "rb") as cf:
            h = cf.read(280)
            mo, mc, io, ic = struct.unpack_from("<IIII", h, 16)
            cf.seek(mo)
            maps = [struct.unpack("<QQQII", cf.read(32)) for _ in range(mc)]
            def va2off(va):
                for addr, sz, foff, _, _ in maps:
                    if addr <= va < addr + sz:
                        return foff + (va - addr)
                return None
            def read_cstr(off):
                cf.seek(off)
                return cf.read(256).split(b"\0", 1)[0].decode("ascii", "replace")
            cf.seek(io)
            imgs = sorted(struct.unpack("<QQQII", cf.read(32)) for _ in range(ic))
            def sym_at(va):
                best_img = None
                for a, _, _, poff, _ in imgs:
                    if a <= va:
                        best_img = (a, poff)
                    else:
                        break
                if not best_img:
                    return f"{hex(va)}:?"
                img_a, poff = best_img
                path = os.path.basename(read_cstr(poff))
                foff = va2off(img_a)
                if foff is None:
                    return f"{hex(va)}:{path}+{hex(va-img_a)}"
                cf.seek(foff)
                mh = cf.read(32)
                ncmds = struct.unpack_from("<I", mh, 16)[0]
                lcmds = cf.read(struct.unpack_from("<I", mh, 20)[0])
                pos = 0; symoff = nsyms = stroff = 0
                for _ in range(ncmds):
                    cmd, cmdsz = struct.unpack_from("<II", lcmds, pos)
                    if cmd == 0x2:
                        symoff, nsyms, stroff, _ = struct.unpack_from("<IIII", lcmds, pos+8)
                    pos += cmdsz
                best_s = ("?", 0)
                if symoff and nsyms:
                    cf.seek(symoff)
                    syms = cf.read(nsyms * 16)
                    for i in range(nsyms):
                        n_strx, _, _, _, n_val = struct.unpack_from("<IBBHQ", syms, i*16)
                        if img_a <= n_val <= va and n_val > best_s[1]:
                            best_s = (read_cstr(stroff + n_strx), n_val)
                return f"{hex(va)}={path}!{best_s[0]}+{hex(va-best_s[1])}"
            code_out = []
            # Dump iOS 10 IOSurfaceClientCopyAllValues (0x18325c53c) + find IOSurfaceClientGetBulkAttachments & SetValue & RemoveValue
            for a, _, _, poff, _ in imgs:
                path = read_cstr(poff)
                if not path.endswith("IOSurface.framework/IOSurface"):
                    continue
                foff = va2off(a)
                cf.seek(foff); mh = cf.read(32)
                ncmds = struct.unpack_from("<I", mh, 16)[0]
                lcmds = cf.read(struct.unpack_from("<I", mh, 20)[0])
                pos = 0; symoff = nsyms = stroff = 0
                for _ in range(ncmds):
                    cmd, cmdsz = struct.unpack_from("<II", lcmds, pos)
                    if cmd == 0x2: symoff, nsyms, stroff, _ = struct.unpack_from("<IIII", lcmds, pos+8)
                    pos += cmdsz
                cf.seek(symoff); syms = cf.read(nsyms * 16)
                want = {
                    "_IOSurfaceClientCopyAllValues": 96,
                    "_IOSurfaceClientGetBulkAttachments": 28,
                    "_IOSurfaceClientSetValue": 32,
                    "_IOSurfaceClientRemoveValue": 32,
                }
                for i in range(nsyms):
                    n_strx, _, _, _, n_val = struct.unpack_from("<IBBHQ", syms, i*16)
                    if not n_val: continue
                    nm = read_cstr(stroff + n_strx)
                    if nm in want:
                        nw = want[nm]
                        f = va2off(n_val)
                        if f is not None:
                            cf.seek(f)
                            ws = struct.unpack(f"<{nw}I", cf.read(nw * 4))
                            code_out.append(f"{nm[1:]}@{hex(n_val)}:" + ",".join(f"{w:08x}" for w in ws))
            print("::notice::DIAG4C code=" + " | ".join(code_out)[:3400])
            if len(" | ".join(code_out)) > 3400:
                print("::notice::DIAG4C2 code2=" + " | ".join(code_out)[3400:6800])
PYEOF

    # Embed largest PNG as base64 in boot.log tail for artifact inspection.
    python3 - <<'PYPNG' >> build/diagnose/boot.log || true
import base64, os
d = "build/diagnose/png"
fs = [os.path.join(d, x) for x in os.listdir(d) if x.endswith(".png")] if os.path.isdir(d) else []
if fs:
    f = max(fs, key=os.path.getsize)
    b = base64.b64encode(open(f, "rb").read()).decode()
    print("PNG64_BEGIN", os.path.basename(f), len(b))
    for i in range(0, len(b), 100):
        print(b[i:i+100])
    print("PNG64_END")
PYPNG

    if command -v ccache >/dev/null 2>&1; then ccache -s | head -12 || true; fi
    tail -25 build/diagnose/boot.log
}

case "$MODE" in
    build) do_build ;;
    diagnose) do_diagnose ;;
    both) do_build; do_diagnose ;;
    *) echo "usage: sh scripts/ci.sh [build|diagnose|both]" >&2; exit 2 ;;
esac
step done
