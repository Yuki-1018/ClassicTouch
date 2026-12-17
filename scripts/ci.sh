#!/bin/bash
# ClassicTouch CI entry point (GitHub Actions, macOS runner; also runnable locally).
# All build/diagnose logic lives here so .github/workflows/build.yml rarely changes.
#
# Usage: sh scripts/ci.sh [build|diagnose|both]   (default: build)
#   build    deps -> portable -> firmwarekit -> engines (qemu-arm/android/winrt)
#            -> ios5s -> app -> dist/ClassicTouch.ipa (unsigned, ldid adhoc)
#   diagnose host ios-user harness + iOS 12.5.8 boot test; logs in build/diagnose/
#            The IPSW is downloaded from Apple CDN per Resources/ios5s-catalog.json
#            at run time and cached in build/diagnose-cache/; no Apple binaries
#            are stored in this repository. Boot log + SpringBoard exit count are
#            reported; a crash loop does not fail the job (it is the thing being
#            diagnosed), but harness/IPSW/extraction failures do.
set -euo pipefail
MODE="${1:-build}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
export JOBS="${JOBS:-$(sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || echo 4)}"
step() { echo "=== STEP $1 $(date +%H:%M:%S) ==="; echo "::notice::STEP $1"; }
# On failure, surface the tail as annotations (job logs need auth to read;
# annotations are public). Keep to the last lines, which hold the real error.
trap 'rc=$?; if [ $rc -ne 0 ] && [ -f ci.log ]; then tail -15 ci.log | while IFS= read -r l; do echo "::error::$l"; done; fi' EXIT

# Pinned upstream refs (gitlinks in the repo have no .gitmodules, so clone here
# and apply patches/; local modifications are kept as patches, not forks).
LIGHTTOUCH_URL="https://github.com/blake-lucas/LightTouch.git"
LIGHTTOUCH_REV="e9b8d8e2e00014c8911d6c64c9c5c1d081d5a1f0"
QEMU_IOS_URL="https://github.com/blake-lucas/qemu-ios.git"
QEMU_IOS_REV="caccc2bd009c066718695ef20ac83e3541c45fcb"
DYNARMIC_URL="https://github.com/azahar-emu/dynarmic.git"
DYNARMIC_REV="a46601580d5512d324104f985b5f0209dc980ddc"

clone_pinned() { # url rev dir patch?
    local url="$1" rev="$2" dir="$3" patch="${4:-}"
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
    echo "$dir @ $(git -C "$dir" rev-parse --short HEAD)"
}

decode_b64() { # file.b64 -> file (binary assets kept base64 in git)
    local src="$1" dst="${1%.b64}"
    [ -f "$dst" ] || base64 -d "$src" > "$dst" 2>/dev/null || base64 -D -i "$src" -o "$dst"
}

prepare_common() {
    step refs
    clone_pinned "$LIGHTTOUCH_URL" "$LIGHTTOUCH_REV" refs/LightTouch patches/lighttouch.patch
    clone_pinned "$QEMU_IOS_URL" "$QEMU_IOS_REV" refs/qemu-ios-blake patches/qemu-ios.patch
    clone_pinned "$DYNARMIC_URL" "$DYNARMIC_REV" build/dynarmic patches/dynarmic.patch
    # Local oaknut modifications (wptr etc.) live in the submodule.
    git -C build/dynarmic/externals/oaknut checkout -q -f -- .
    git -C build/dynarmic/externals/oaknut apply "$ROOT/patches/dynarmic-oaknut.patch"
    echo "applied patches/dynarmic-oaknut.patch"
    export DYNARMIC_SRC="$ROOT/build/dynarmic"
    decode_b64 engines/ios5s/native/ipsw/bootstrap/apt7-lib_0.7.25.3-16.tar.gz.b64
    decode_b64 engines/ios5s/native/gles/guest/prebuilt/OpenGLES-armv6-armv7.b64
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

# Cache correctness: the workflow restores build/sysroot by prefix even when
# scripts changed, and the dep scripts skip work when outputs merely exist.
# Stamp the sysroot with a hash of the scripts that produce it; on mismatch
# wipe it so changes always take effect. Stamp is written only after the
# sysroot is fully built, so a failed run never marks a partial sysroot good.
sysroot_stamp() {
    cat scripts/build_deps.sh scripts/build_portable.sh scripts/build_firmwarekit.sh \
        scripts/env.sh patches/qemu-ios.patch patches/lighttouch.patch 2>/dev/null \
        | { shasum -a 256 2>/dev/null || sha256sum; } | cut -d' ' -f1 || true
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
    # Same for qemu configure: cached build dirs skip configure when
    # build.ninja exists, so force reconfigure when engine scripts change.
    ESTAMP="$(cat scripts/build_engine.sh scripts/build_android_engine.sh \
        scripts/build_winrt_engine.sh scripts/env.sh 2>/dev/null \
        | { shasum -a 256 2>/dev/null || sha256sum; } | cut -d' ' -f1 || true)"
    if [ "$(cat build/qemu-ios/.engine-stamp 2>/dev/null)" != "$ESTAMP" ]; then
        echo "engine stamp mismatch; forcing qemu reconfigure"
        rm -f build/qemu-ios/build.ninja build/qemu-android/build.ninja build/qemu-winrt/build.ninja
        mkdir -p build/qemu-ios && echo "$ESTAMP" > build/qemu-ios/.engine-stamp
    fi
    step engine-ios;     sh scripts/build_engine.sh
    step engine-android; sh scripts/build_android_engine.sh
    step engine-winrt;   sh scripts/build_winrt_engine.sh
    step ios5s;       sh scripts/build_ios5s_engine.sh
    step app;         sh scripts/build_app.sh
    step verify
    ls -lh dist/ClassicTouch.ipa build/Frameworks/
    # libios5s must export only _ios5s_* symbols (engine isolation).
    nm -gU build/Frameworks/libios5s.dylib | awk '$2=="T"{print $3}' | grep -v '^_ios5s_' > build/ios5s-leaked-symbols.txt || true
    if [ -s build/ios5s-leaked-symbols.txt ]; then
        echo "error: libios5s leaks non-_ios5s_ symbols:"; cat build/ios5s-leaked-symbols.txt; exit 1
    fi
    echo "libios5s symbol isolation OK"
    unzip -l dist/ClassicTouch.ipa | tail -5
}

do_diagnose() {
    prepare_common
    step diagnose-build
    # Host build: in both mode do_build exported the iOS cross env
    # (CC=clang -target arm64-apple-ios...), which breaks dynarmic's mig
    # step on macOS. Reset to the native toolchain.
    unset CFLAGS CXXFLAGS LDFLAGS OPT_CFLAGS PKG_CONFIG_LIBDIR PKG_CONFIG_PATH PKG_CONFIG_SYSROOT_DIR SDKROOT || true
    if [ "$(uname -s)" = Darwin ]; then
        export CC=/usr/bin/clang CXX=/usr/bin/clang++ AR=/usr/bin/ar RANLIB=/usr/bin/ranlib
        # dynarmic runs plain `mig` at configure time; without the macOS
        # SDKROOT it cannot find mach/std_types.defs. Route mig via xcrun.
        export SDKROOT="$(xcrun --sdk macosx --show-sdk-path)"
        mkdir -p build/wrappers-host
        printf '#!/bin/sh\nexec /usr/bin/xcrun --sdk macosx mig "$@"\n' > build/wrappers-host/mig
        chmod +x build/wrappers-host/mig
        export PATH="$ROOT/build/wrappers-host:$PATH"
    else
        unset CC CXX AR RANLIB STRIP NM LIPO || true
    fi
    # Host harness: same engine code, native build (macOS arm64 on Actions).
    # Never reuse cached harness objects: cache restore can leave object
    # mtimes newer than the checked-out sources, so ninja would skip
    # recompiling changed files and link stale objects.
    rm -rf build/diagnose-harness build/diagnose-ipsw2root
    cmake -G Ninja -S engines/ios5s/native -B build/diagnose-harness \
        -DCMAKE_BUILD_TYPE=Release \
        -DDYNARMIC_SRC="$ROOT/build/dynarmic" \
        -DIOS_USER_SOFTMEM=ON -DIOS_USER_GLES=OFF -DIOS_USER_EMBEDDED_DYLIB=OFF \
        -DIOS_USER_DUAL_MAP=OFF -DIOS_USER_MAPJIT_AUTO=OFF -DIOS_USER_GUEST_VD=OFF \
        -DIOS_USER_ROOTCA=OFF -DIOS_USER_HOST_APP=OFF
    ninja -C build/diagnose-harness -j"$JOBS" ios-user
    # ipsw2root is a standalone cmake project (native/ipsw), not a target
    # of the ios-user build.
    cmake -G Ninja -S engines/ios5s/native/ipsw -B build/diagnose-ipsw2root \
        -DCMAKE_BUILD_TYPE=Release
    ninja -C build/diagnose-ipsw2root -j"$JOBS" ipsw2root
    IOS_USER="$(find build/diagnose-harness -name ios-user -type f | head -1)"
    IPSW2ROOT="$(find build/diagnose-ipsw2root -name ipsw2root -type f | head -1)"
    echo "ios-user=$IOS_USER ipsw2root=$IPSW2ROOT"

    step diagnose-ipsw
    mkdir -p build/diagnose build/diagnose-cache
    # iOS 12.5.8 / iPhone6,1 entry from the catalog (Apple CDN URL + sha1).
    read -r IPSW_URL IPSW_FILE IPSW_SHA1 <<EOF
$(python3 -c "
import json
d=json.load(open('Resources/ios5s-catalog.json'))
e=[x for x in d['entries'] if x['version']=='12.5.8' and x['product_type']=='iPhone6,1'][0]
print(e['url'], e['filename'], e['sha1'])")
EOF
    IPSW="build/diagnose-cache/$IPSW_FILE"
    if [ ! -f "$IPSW" ]; then
        curl -fL --retry 3 -o "$IPSW.part" "$IPSW_URL" && mv "$IPSW.part" "$IPSW"
    fi
    echo "$IPSW_SHA1  $IPSW" | { shasum -a 1 -c - 2>/dev/null || sha1sum -c -; }

    step diagnose-extract
    # Surface IPSW contents: extract failures are otherwise opaque here.
    python3 - "$IPSW" <<'PYEOF' | head -12 | while IFS= read -r l; do echo "::notice::DIAG ipsw $l"; done || true
import sys, zipfile
z = zipfile.ZipFile(sys.argv[1])
for i in sorted(z.infolist(), key=lambda x: -x.file_size)[:12]:
    print(i.file_size, i.compress_type, i.filename)
PYEOF
    if [ ! -d build/diagnose-cache/pkg/rootfs ]; then
        "$IPSW2ROOT" "$IPSW" build/diagnose-cache/pkg --board n51ap --keep-dmg || {
            ls -la build/diagnose-cache/pkg/.tmp 2>/dev/null || true
            python3 - <<'PYEOF' || true
import os
p = 'build/diagnose-cache/pkg/.tmp/root.dmg'
if os.path.exists(p):
    with open(p, 'rb') as f:
        head = f.read(64)
        f.seek(max(0, os.path.getsize(p) - 512))
        tail = f.read(512)
    print('::notice::DIAG root.dmg size=%d head=%s tail512_head=%s' % (os.path.getsize(p), head[:16].hex(), tail[:16].hex()))
PYEOF
            exit 1
        }
    fi
    ls build/diagnose-cache/pkg

    step diagnose-boot
    rm -rf build/diagnose/overlay && mkdir -p build/diagnose/overlay
    set +e
    IOSUSER_JIT64_CACHE_MB=64 "$IOS_USER" \
        --profile ios12.5.8:n51ap \
        --root "$ROOT/build/diagnose-cache/pkg/rootfs" \
        --devicetree "$ROOT/build/diagnose-cache/pkg/DeviceTree.bin" \
        --overlay "$ROOT/build/diagnose/overlay" \
        --headless --gl off --seconds "${DIAGNOSE_SECONDS:-240}" \
        /sbin/launchd > build/diagnose/boot.log 2>&1
    echo "ios-user exit=$?"
    set -e
    echo "--- boot summary ---"
    # Annotations are the only public channel (artifacts/logs need auth),
    # and they are capped, so emit a compact diagnose verdict as notices.
    SB_MENTIONS=$(grep -c "SpringBoard" build/diagnose/boot.log || true)
    SB_TERM=$(grep -ciE "springboard.*(terminat|signal 6|exited)|terminated.*springboard" build/diagnose/boot.log || true)
    SB_ASSERT=$(grep -c "bundleIdentifier" build/diagnose/boot.log || true)
    echo "::notice::DIAG springboard_mentions=$SB_MENTIONS terminations=$SB_TERM bundleIdentifier_lines=$SB_ASSERT"
    grep -iE "springboard.*(terminat|signal)|assertion|bundleIdentifier" build/diagnose/boot.log | head -3 | while IFS= read -r l; do echo "::notice::DIAG $l"; done || true
    grep -iE "enumerate installed apps complete|lsd.*enumerat" build/diagnose/boot.log | head -2 | while IFS= read -r l; do echo "::notice::DIAG $l"; done || true
    # csstore state in overlay: does a LaunchServices store exist, and does
    # it contain a SpringBoard record?
    find build/diagnose/overlay -name "*.csstore" 2>/dev/null | head -5 | while IFS= read -r f; do
        if grep -qa "com.apple.springboard" "$f"; then HAS=yes; else HAS=no; fi
        echo "::notice::DIAG csstore $f size=$(wc -c < "$f") springboard_record=$HAS"
    done || true
    echo "::notice::DIAG bootlog_lines=$(wc -l < build/diagnose/boot.log) overlay_files=$(find build/diagnose/overlay -type f | wc -l)"
    grep -c "SpringBoard" build/diagnose/boot.log || true
    grep -iE "springboard.*(terminat|exit|signal|crash)|terminated.*springboard" build/diagnose/boot.log | head -20 || true
    tail -30 build/diagnose/boot.log
}

case "$MODE" in
    build) do_build ;;
    diagnose) do_diagnose ;;
    both) do_build; do_diagnose ;;
    *) echo "usage: sh scripts/ci.sh [build|diagnose|both]" >&2; exit 2 ;;
esac
step done
