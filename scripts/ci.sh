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
# Speed: the workflow maps a [diagnose] commit to MODE=both, which rebuilds
# all engines + IPA (~20 min) before diagnosing. A [diagnose] commit only
# wants the boot test; [both] in the message opts back into the full build.
# Manual dispatch with mode=both has no [diagnose] head commit, so it is
# unaffected. This keeps the workflow file unchanged.
if [ "$MODE" = both ]; then
    HEAD_MSG="$(git log -1 --format=%B 2>/dev/null || true)"
    case "$HEAD_MSG" in
        *"[both]"*) ;;
        *"[diagnose]"*) MODE=diagnose; echo "MODE downgraded both->diagnose ([diagnose] commit; add [both] for full build)" ;;
    esac
fi
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
export JOBS="${JOBS:-$(sysctl -n hw.ncpu 2>/dev/null || nproc 2>/dev/null || echo 4)}"
step() { echo "=== STEP $1 $(date +%H:%M:%S) ==="; }  # no ::notice: STEP notices ate the annotation budget, DIAG was dropped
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
    # Skip fetch/checkout/clean when the cached tree already is rev+patch.
    # The stamp hashes rev and patch contents, so any change redoes it.
    local stamp=""
    stamp="$( { echo "$rev"; cat "$patch" 2>/dev/null; } | { shasum -a 256 2>/dev/null || sha256sum; } | cut -d' ' -f1 )"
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

# Diagnose needs only dynarmic (host harness), not LightTouch/qemu-ios.
prepare_diagnose_refs() {
    step refs
    clone_pinned "$DYNARMIC_URL" "$DYNARMIC_REV" build/dynarmic patches/dynarmic.patch
    git -C build/dynarmic/externals/oaknut checkout -q -f -- .
    git -C build/dynarmic/externals/oaknut apply "$ROOT/patches/dynarmic-oaknut.patch"
    echo "applied patches/dynarmic-oaknut.patch"
    export DYNARMIC_SRC="$ROOT/build/dynarmic"
    # ipsw/jailbreak.cpp #embeds this; prepare_common decodes it for build.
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
    prepare_diagnose_refs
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
    # Build dirs live in build/diagnose-cache/ (the workflow-cached path) and
    # are reused only when a content hash of all native sources + dynarmic
    # patch state matches; then objects are touched so ninja is a no-op.
    # Any source change changes the hash and forces a clean rebuild, so a
    # stale-object link cannot happen (checkout mtimes are never trusted).
    mkdir -p build/diagnose-cache
    SRC_HASH="$( { find engines/ios5s/native -type f \( -name '*.cpp' -o -name '*.h' -o -name '*.mm' -o -name '*.c' -o -name '*.inc' -o -name 'CMakeLists.txt' \) -print0 | sort -z | xargs -0 cat; cat patches/dynarmic.patch patches/dynarmic-oaknut.patch; echo diagnose-gles-on-v1; echo "$DYNARMIC_REV"; } | { shasum -a 256 2>/dev/null || sha256sum; } | cut -d' ' -f1 )"
    HARNESS=build/diagnose-cache/harness-build
    IPSW2ROOT_BUILD=build/diagnose-cache/ipsw2root-build
    if [ "$(cat build/diagnose-cache/.src-hash 2>/dev/null)" = "$SRC_HASH" ] \
        && [ -f "$HARNESS/build.ninja" ] && [ -f "$IPSW2ROOT_BUILD/build.ninja" ]; then
        echo "harness source hash OK; reusing cached harness build"
        find "$HARNESS" "$IPSW2ROOT_BUILD" -type f -exec touch {} +
    else
        echo "harness source hash mismatch; clean harness rebuild"
        rm -rf "$HARNESS" "$IPSW2ROOT_BUILD"
    fi
    cmake -G Ninja -S engines/ios5s/native -B "$HARNESS" \
        -DCMAKE_BUILD_TYPE=Release \
        -DDYNARMIC_SRC="$ROOT/build/dynarmic" \
        -DIOS_USER_SOFTMEM=ON -DIOS_USER_GLES=ON -DIOS_USER_GLES_MINIGLIB=ON -DIOS_USER_EMBEDDED_DYLIB=OFF \
        -DIOS_USER_DUAL_MAP=OFF -DIOS_USER_MAPJIT_AUTO=OFF -DIOS_USER_GUEST_VD=OFF \
        -DIOS_USER_ROOTCA=OFF -DIOS_USER_HOST_APP=OFF
    ninja -C "$HARNESS" -j"$JOBS" ios-user
    # ipsw2root is a standalone cmake project (native/ipsw), not a target
    # of the ios-user build.
    cmake -G Ninja -S engines/ios5s/native/ipsw -B "$IPSW2ROOT_BUILD" \
        -DCMAKE_BUILD_TYPE=Release
    ninja -C "$IPSW2ROOT_BUILD" -j"$JOBS" ipsw2root
    echo "$SRC_HASH" > build/diagnose-cache/.src-hash
    IOS_USER="$(find "$HARNESS" -name ios-user -type f | head -1)"
    IPSW2ROOT="$(find "$IPSW2ROOT_BUILD" -name ipsw2root -type f | head -1)"
    echo "ios-user=$IOS_USER ipsw2root=$IPSW2ROOT"

    step diagnose-ipsw
    mkdir -p build/diagnose build/diagnose-cache
    # Diagnose target: iOS 12.5.8 default; DIAGNOSE_IOS=11.4.1 (or a
    # ios11-tagged commit) selects iOS 11. Both are supported targets.
    DIAG_IOS="${DIAGNOSE_IOS:-12.5.8}"
    case "$(git log -1 --format=%B 2>/dev/null || true)" in
        *"[ios11]"*) DIAG_IOS="${DIAGNOSE_IOS:-11.4.1}" ;;
    esac
    echo "diagnose iOS $DIAG_IOS"
    read -r IPSW_URL IPSW_FILE IPSW_SHA1 <<EOF
$(python3 -c "
import json,sys
d=json.load(open('Resources/ios5s-catalog.json'))
e=[x for x in d['entries'] if x['version']==sys.argv[1] and x['product_type']=='iPhone6,1'][0]
print(e['url'], e['filename'], e['sha1'])" "$DIAG_IOS")
EOF
    IPSW="build/diagnose-cache/$IPSW_FILE"
    if [ -f "build/diagnose-cache/pkg-$IPSW_SHA1.tar" ]; then
        echo "rootfs tar cache present; skipping IPSW download"
    else
        if [ ! -f "$IPSW" ]; then
            curl -fL --retry 3 -o "$IPSW.part" "$IPSW_URL" && mv "$IPSW.part" "$IPSW"
        fi
        echo "$IPSW_SHA1  $IPSW" | { shasum -a 1 -c - 2>/dev/null || sha1sum -c -; }
    fi

    step diagnose-extract
    # Extracted rootfs stays OUT of the cached diagnose-cache dir: it holds
    # device nodes/sockets that make the cache action's gtar fail (exit 2,
    # runs #20/#21), so the cache never saved. Only the IPSW (one file) and
    # harness builds are cached; extraction from the cached IPSW is cheap.
    # Rootfs tar cache (single file in diagnose-cache, gtar-safe): keyed by
    # IPSW sha1, so a catalog/IPSW change re-extracts. Unpack errors on
    # device nodes are ignored; launchd presence is the validity check.
    PKG_TAR="build/diagnose-cache/pkg-$IPSW_SHA1.tar"
    rm -rf build/diagnose-pkg && mkdir -p build/diagnose-pkg
    EXTRACT_T0=$(date +%s)
    if [ -f "$PKG_TAR" ]; then
        tar -xf "$PKG_TAR" -C build/diagnose-pkg 2>/dev/null || true
        echo "rootfs tar cache unpacked"
    fi
    if [ ! -f build/diagnose-pkg/rootfs/sbin/launchd ]; then
        rm -rf build/diagnose-pkg && mkdir -p build/diagnose-pkg
        "$IPSW2ROOT" "$IPSW" build/diagnose-pkg --board n51ap --keep-dmg || {
            ls -la build/diagnose-pkg/.tmp 2>/dev/null || true
            python3 - <<'PYEOF' || true
import os
p = 'build/diagnose-pkg/.tmp/root.dmg'
if os.path.exists(p):
    with open(p, 'rb') as f:
        head = f.read(64)
        f.seek(max(0, os.path.getsize(p) - 512))
        tail = f.read(512)
    print('::notice::DIAG root.dmg size=%d head=%s tail512_head=%s' % (os.path.getsize(p), head[:16].hex(), tail[:16].hex()))
PYEOF
            exit 1
        }
        rm -rf build/diagnose-pkg/.tmp
        tar -cf "$PKG_TAR.part" -C build/diagnose-pkg . 2>/dev/null && mv "$PKG_TAR.part" "$PKG_TAR" || rm -f "$PKG_TAR.part"
    fi
    echo "extract_seconds=$(( $(date +%s) - EXTRACT_T0 ))"
    # IPSW no longer needed once the tar cache exists; keep cache small.
    if [ -f "$PKG_TAR" ]; then rm -f "$IPSW"; fi
    ls build/diagnose-pkg

    step diagnose-boot
    rm -rf build/diagnose/overlay build/diagnose/png && mkdir -p build/diagnose/overlay build/diagnose/png
    # Guest OpenGLES override (arm64 slice built from source) + host GLES:
    # without it QuartzCore falls to the cached AGXGLDriver and asserts.
    bash engines/ios5s/native/gles/guest/build-arm64.sh \
        "$ROOT/engines/ios5s/native/gles/guest/prebuilt/OpenGLES-armv6-armv7" \
        "$ROOT/build/diagnose/OpenGLES"
    mkdir -p build/diagnose/overlay/System/Library/Frameworks/OpenGLES.framework
    cp build/diagnose/OpenGLES build/diagnose/overlay/System/Library/Frameworks/OpenGLES.framework/OpenGLES
    set +e
    # Wake/input: run #329 sequence (home/tap/swipe/home/tap) is the only
    # one that produced a full nonblack direct frame (pixstat 11250/11360);
    # power/home-only (#330/#331/#333) stayed logo/black, tap crashes
    # backboardd ("shouldn't be hit testing an update subevent", strings
    # in backboardd binary). Replicate #329 with dense png to capture it.
    # Setup language list appears late (~470s in #342); tap Japanese row y=672, capture next screen.
    printf '%s\n' '180 button home 100' '200 png w1' '240 tap 320 568' '260 png w2' '300 swipe 320 1000 320 300 400' '330 png w3' '380 button home 100' '395 button home 100' '410 png w4' '420 tap 320 672' '440 png w5' '490 button home 100' '505 button home 100' '520 png w6' '530 tap 320 672' '550 png w7' '640 button home 100' '655 button home 100' '670 png w8' '680 tap 320 672' '700 png w9' > build/diagnose/input.script
    if [ "$DIAG_IOS" = "11.4.1" ]; then export IOSUSER_TRACE_EXE=fud; export IOSUSER_DUMP_SYSLOG=1; export DIAGNOSE_SECONDS="${DIAGNOSE_SECONDS:-180}"; fi
    PURPLISH_DYLD_NO_CLOSURES=1 IOSUSER_JIT64_CACHE_MB=64 IOSUSER_DUMP_THREADS=1 IOSUSER_IOKIT_PID=123 IOSUSER_ECHO_STDERR=1 IOSUSER_ECHO_ASL=1 IOSUSER_FAULT_MEM=1 "$IOS_USER" \
        --profile "ios$DIAG_IOS:n51ap" \
        --root "$ROOT/build/diagnose-pkg/rootfs" \
        --devicetree "$ROOT/build/diagnose-pkg/DeviceTree.bin" \
        --overlay "$ROOT/build/diagnose/overlay" \
        --headless --gl on --seconds "${DIAGNOSE_SECONDS:-760}" \
        --png-dir "$ROOT/build/diagnose/png" --png-every 10 --script "$ROOT/build/diagnose/input.script" \
        /sbin/launchd > build/diagnose/boot.log 2>&1
    echo "$?" > build/diagnose/exit.txt; echo "ios-user exit=$(cat build/diagnose/exit.txt)"
    set -e
    echo "--- boot summary ---"
    # Annotations are the only public channel (logs need auth), each capped
    # ~4KB and ~10 notices survive: emit DIAG..DIAG4 chunked at 3400 chars
    # (head verdict fields first) so dump fields are not cut mid-line.
    python3 - <<'PYEOF' || true
import os, re
log = open('build/diagnose/boot.log', errors='replace').read()
def cnt(pat): return len(re.findall(pat, log, re.I))
frames = re.search(r'(\d+) frames \((\d+) shown', log)
cs = []
for root, dirs, files in os.walk('build/diagnose/overlay'):
    for f in files:
        if f.endswith('.csstore'):
            path = os.path.join(root, f)
            try: has = b'SpringBoard.app' in open(path,'rb').read()
            except Exception: has = False
            cs.append('%s:%d:sb=%s' % (f, os.path.getsize(path), 'yes' if has else 'no'))
pngs = os.listdir('build/diagnose/png') if os.path.isdir('build/diagnose/png') else []
overlay_files = sum(len(f) for _,_,f in os.walk('build/diagnose/overlay'))
fields = [
 ('frames', frames.group(1) if frames else '?'),
 ('shown', frames.group(2) if frames else '?'),
 ('sb_mentions', cnt(r'SpringBoard')),
 ('sb_term', cnt(r'springboard.*(terminat|signal 6|exited)|terminated.*springboard')),
 ('bundleId_lines', cnt(r'bundleIdentifier')),
 ('first_frame', cnt(r'first frame')),
 ('backboardd', cnt(r'backboardd')),
 ('agx', cnt(r'\[agx\]')),
 ('agx_lookup0', cnt(r'get_matching_service AGXAccelerator -> 0')),
 ('abort', cnt(r'Abort trap|libc\+\+abi: terminating|assertion failed')),
 ('mobileactivationd', cnt(r'mobileactivation')),
 ('activation', cnt(r'activation')),
 ('setup', cnt(r'setup')),
 ('datamigrator', cnt(r'datamigrator|data migrat')),
 ('lsd_enum', cnt(r'enumerate installed apps complete')),
 ('installd', cnt(r'installd')),
 ('assertion', cnt(r'assertion failed|Assertion failed')),
 ('panic', cnt(r'panic')),
 ('pngs', len(pngs)),
 ('csstore', ','.join(cs) if cs else 'none'),
 ('bootlog_lines', log.count(chr(10))),
 ('overlay_files', overlay_files),
]
lines = log.strip().splitlines()
# run #53 evidence (no guessed fix): who asserts, and which guest image
# references BaseAddressAlignmentRequirement. actx = unfiltered lines right
# before the first assertion (logging-plist noise dropped); ev = AGX bundle/
# kext personalities from rootfs + dyld-cache string owners + neighbour
# cstrings. Evidence fields go first after the verdict numbers so the ~4KB
# annotation cap cannot truncate them.
# run #70: align_reads=0, align_values=32,32,4,4 (init never ran), but
# backboardd pid123 + SpringBoard pid122 died signal 6 and respawned
# (136/137); asserts=none. The pc/frame chain printed after [sig]
# terminated was dropped by DIAG. Capture context around the first
# backboardd/SpringBoard deaths first, before the 4KB cap.
sigctx = []
for i, l in enumerate(lines):
    if '[sig]' in l and 'terminated by signal' in l and ('backboardd' in l or 'SpringBoard' in l):
        prev = [re.sub(r'\s+', '_', x.strip())[:80] for x in lines[max(0,i-40):i]
                if 'Preferences/Logging' not in x and '[krpc]' not in x and 'BSD_Name' not in x][-4:]
        nxt = [re.sub(r'\s+', '_', x.strip())[:80] for x in lines[i:i+10]]
        sigctx.append(' >> '.join(prev + nxt))
        if len(sigctx) >= 2: break
fields.append(('sigctx', ' || '.join(sigctx) or 'none'))
# run #71: first deaths are NSException (THRD) in backboardd+SpringBoard,
# same pc/frames; reason line was cut at 80 chars. Capture full stderr
# exception lines + full frames64 for pid122/123 deaths.
exc = [re.sub(r"\s+", "_", l.strip())[:280] for l in lines
       if ("[stderr 122]" in l or "[stderr 123]" in l or "[asl" in l or "exception" in l.lower() or "reason" in l.lower()) and len(l.strip()) > 14 and ('reason' in l.lower() or 'Terminating' in l)][:4]
fr = [re.sub(r'\s+', '_', l.strip())[:220] for l in lines if '[frames64]' in l][:2]
fields.append(('exc', ' | '.join(x[:460] for x in exc[:2]) or 'none'))
fields.append(('frames', ' | '.join(fr) or 'none'))
# run #73: exc reason absent from stderr; frimg shows dispatch->main exe.
# Capture last pid123 lines before first death to see what it was doing.
pre=[]
for i,l in enumerate(lines):
    if '[sig]' in l and 'pid 123' in l and 'terminated' in l:
        pre=[re.sub(r'\s+','_',x.strip())[:100] for x in lines[max(0,i-220):i]
             if ('123' in x or 'backboardd' in x) and 'Preferences/Logging' not in x and '[krpc]' not in x][-14:]
        break
fields.append(('pre123',' >> '.join(pre) or 'none'))
bb = [re.sub(r'\s+', '_', l.strip())[:90] for l in lines if ('backboardd' in l or 'SpringBoard' in l) and ('get_property' in l or 'get_matching' in l or 'service_open' in l)][-4:]
fields.append(('bbprop', ' | '.join(bb) or 'none'))
sc=[]
for _i,_l in enumerate(lines):
 if "artwork-" in _l or "product-description" in _l or '"display-scale"' in _l or "display-scale_filled" in _l:
  sc.append(re.sub(r"\s+","_",_l.strip())[:140])
  for _j in range(_i+1,min(_i+4,len(lines))):
   if "ool_xml" in lines[_j]: sc.append(re.sub(r"\s+","_",lines[_j].strip())[:140]); break
sc=sc[:10]
fields.append(('scale', ' | '.join(sc) or 'none'))
_gfx=[]
for _l in lines:
 if any(('[gfx] AppleCLCD sel %d '%_n) in _l for _n in (8,18,28,74)):
  _v=_l.strip()[:110]
  if _v not in _gfx: _gfx.append(_v)
fields.append(('gfxsel', ' | '.join(_gfx[:6]) or 'none'))
fields.append(('gfxn', str(cnt(r"\[gfx\] AppleCLCD sel"))))
_sv=[]
for _l in lines:
 _m=re.search(r"service_open_extended\(([^)]+)\)",_l)
 if _m and _m.group(1) not in _sv: _sv.append(_m.group(1))
fields.append(('svcopen_u', ','.join(_sv[:24]) or 'none'))
fields.append(('mss', str(cnt(r"MainScreenScale"))))
from collections import Counter as _C
_top=_C(re.sub(r"\d+","#",_l.strip())[:90] for _l in lines if _l.strip())
fields.append(('topdup', ' | '.join("%dx%s"%(n,t) for t,n in _top.most_common(4))))
# run #107: sel74 (nIn=1,in0=0,stcap=64, all-zero struct) is the scale
# suspect. Guest evidence: IOMobileFramebuffer exported Get* names +
# instruction words around mov w1,#74 call sites in its __TEXT.
_s74=[]
try:
 import glob as _g74, struct as _st74
 _cache=[c for c in sorted(_g74.glob("build/diagnose-pkg/rootfs/System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64*")) if not c.endswith(".symbols")][0]
 _cd=open(_cache,"rb").read()
 _mo,_mc,_io,_ic=_st74.unpack_from("<IIII",_cd,16)
 _maps=[_st74.unpack_from("<QQQII",_cd,_mo+32*i) for i in range(_mc)]
 _imgs=[]
 for i in range(_ic):
  _a,=_st74.unpack_from("<Q",_cd,_io+32*i); _po,=_st74.unpack_from("<I",_cd,_io+32*i+24)
  _e=_cd.find(b"\0",_po); _imgs.append((_a,_cd[_po:_e].decode("utf-8","replace")))
 def _off(va):
  for a,sz,fo,_mx,_ip in _maps:
   if a<=va<a+sz: return fo+(va-a)
 _iom=[a for a,pth in _imgs if pth.endswith("/IOMobileFramebuffer.framework/IOMobileFramebuffer")][0]
 _o=_off(_iom); _nc,_sc=_st74.unpack_from("<II",_cd,_o+16); _pos=_o+32; _text=None
 for _ in range(_nc):
  _cmd,_cs=_st74.unpack_from("<II",_cd,_pos)
  if _cmd==0x19:
   _sn=_cd[_pos+8:_pos+24].split(b"\0")[0]
   _va,_vs,_fo,_fs=_st74.unpack_from("<QQQQ",_cd,_pos+24)
   if _sn==b"__TEXT": _text=(_va,_fo,_fs)
  _pos+=_cs
 _names=sorted(set(m.group().decode() for m in re.finditer(rb"IOMobileFramebuffer[A-Za-z0-9_]{3,60}",_cd[_off(_iom):_off(_iom)+0x400000])))
 _s74.append("names="+",".join(n.replace("IOMobileFramebuffer","") for n in _names if any(k in n for k in ("Display","Scale","Param","Mode","Info")))[:500])
 _tva,_toff,_tsz=_text
 _words=_st74.unpack_from("<%dI"%(_tsz//4),_cd,_toff)
 _hits=[i for i,w in enumerate(_words) if w in (0x52800941,0x52800942,0x52800940)]
 _s74.append("mov74=%d"%len(_hits))
 for i in _hits[:3]:
  _s74.append("%x:"%(_tva+4*i)+"".join("%08x"%w for w in _words[max(0,i-24):i+40]))
 del _cd
except Exception as _e: _s74=["err:"+repr(_e)[:80]]
fields.append(('sel74ev',' | '.join(_s74)[:1600]))
# run #108: sel74 wrapper at 0x1840c8760 (fb,w1,x2 scalarOut,x3 structOut).
# Find BL callers in IOMobileFramebuffer/BackBoardServices/QuartzCore and
# dump caller words: param id + which struct fields are read after return.
_c74=[]
try:
 import glob as _g8, struct as _st8
 _cache=[c for c in sorted(_g8.glob("build/diagnose-pkg/rootfs/System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64*")) if not c.endswith(".symbols")][0]
 _cd=open(_cache,"rb").read()
 _mo,_mc,_io,_ic=_st8.unpack_from("<IIII",_cd,16)
 _maps=[_st8.unpack_from("<QQQII",_cd,_mo+32*i) for i in range(_mc)]
 _imgs=[]
 for i in range(_ic):
  _a,=_st8.unpack_from("<Q",_cd,_io+32*i); _po,=_st8.unpack_from("<I",_cd,_io+32*i+24)
  _e=_cd.find(b"\0",_po); _imgs.append((_a,_cd[_po:_e].decode("utf-8","replace")))
 def _off8(va):
  for a,sz,fo,_mx,_ip in _maps:
   if a<=va<a+sz: return fo+(va-a)
 for _want in ("",):
  for _base,_pth in _imgs:
   if _want and _want not in _pth: continue
   _o=_off8(_base); _nc,_sc=_st8.unpack_from("<II",_cd,_o+16); _pos=_o+32; _text=None
   for _ in range(_nc):
    _cmd,_cs=_st8.unpack_from("<II",_cd,_pos)
    if _cmd==0x19:
     _sn=_cd[_pos+8:_pos+24].split(b"\0")[0]
     _va,_vs,_fo,_fs=_st8.unpack_from("<QQQQ",_cd,_pos+24)
     if _sn==b"__TEXT": _text=(_va,_fo,_fs)
    _pos+=_cs
   if not _text: continue
   _tva,_toff,_tsz=_text
   _words=_st8.unpack_from("<%dI"%(_tsz//4),_cd,_toff)
   for i,w in enumerate(_words):
    if w & 0xFC000000 != 0x94000000: continue
    _offv=w & 0x3FFFFFF
    if _offv & (1<<25): _offv-=1<<26
    if _tva+4*i+4*_offv==0x1840c8760:
     _c74.append("%s@%x:"%(_pth.rsplit("/",1)[-1],_tva+4*i)+"".join("%08x"%x for x in _words[max(0,i-20):i+28]))
     if len(_c74)>=4: break
   if len(_c74)>=4: break
  if len(_c74)>=4: break
 del _cd
except Exception as _e: _c74=["err:"+repr(_e)[:80]]
fields.append(('sel74caller',' | '.join(_c74)[:1700] or 'none'))
# run #112: sel74 probes inert. Find MainScreenScale/BKMainDisplay string
# owners in dyld cache + ADRP/ADD xrefs + surrounding words in owner image.
_mss=[]
try:
 import glob as _gm, struct as _stm
 _cache=[c for c in sorted(_gm.glob("build/diagnose-pkg/rootfs/System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64*")) if not c.endswith(".symbols")][0]
 _cd=open(_cache,"rb").read()
 _mo,_mc,_io,_ic=_stm.unpack_from("<IIII",_cd,16)
 _maps=[_stm.unpack_from("<QQQII",_cd,_mo+32*i) for i in range(_mc)]
 _imgs=[]
 for i in range(_ic):
  _a,=_stm.unpack_from("<Q",_cd,_io+32*i); _po,=_stm.unpack_from("<I",_cd,_io+32*i+24)
  _e=_cd.find(b"\0",_po); _imgs.append((_a,_cd[_po:_e].decode("utf-8","replace")))
 _imgs.sort()
 def _va(off):
  for a,sz,fo,_mx,_ip in _maps:
   if fo<=off<fo+sz: return a+(off-fo)
 def _offm(va):
  for a,sz,fo,_mx,_ip in _maps:
   if a<=va<a+sz: return fo+(va-a)
 def _owner(va):
  import bisect as _b
  i=_b.bisect_right([a for a,_ in _imgs],va)-1
  return _imgs[i] if i>=0 else (0,"?")
 for _needle in (b"MainScreenScale is not valid",b"BKMainDisplay"):
  _pos=0; _found=0
  while _found<3:
   _pos=_cd.find(_needle,_pos)
   if _pos<0: break
   _v=_va(_pos); _ob,_op=_owner(_v)
   _mss.append("%s@%s+%x"%(_needle.decode()[:18],_op.rsplit("/",1)[-1],_v-_ob))
   # xref scan in owner __TEXT
   _o=_offm(_ob); _nc,_sc=_stm.unpack_from("<II",_cd,_o+16); _pp=_o+32; _text=None
   for _ in range(_nc):
    _cmd,_cs=_stm.unpack_from("<II",_cd,_pp)
    if _cmd==0x19:
     _sn=_cd[_pp+8:_pp+24].split(b"\0")[0]
     _tva,_tvs,_tfo,_tfs=_stm.unpack_from("<QQQQ",_cd,_pp+24)
     if _sn==b"__TEXT": _text=(_tva,_tfo,_tfs)
    _pp+=_cs
   if _text:
    _tva,_tfo,_tfs=_text
    _words=_stm.unpack_from("<%dI"%(_tfs//4),_cd,_tfo)
    for i in range(len(_words)-1):
     w=_words[i]
     if w & 0x9F000000 != 0x90000000: continue
     _imm=(((w>>5)&0x7FFFF)<<2)|((w>>29)&3)
     if _imm & (1<<20): _imm-=1<<21
     _base=((_tva+4*i)&~0xFFF)+(_imm<<12)
     w2=_words[i+1]
     if w2 & 0xFFC00000 != 0x91000000: continue
     if ((w2>>5)&31)!=(w&31): continue
     _tgt=_base+(((w2>>10)&0xFFF)<<(12 if (w2>>22)&3 else 0))
     if _tgt==_v:
      _mss.append("xref%x:"%(_tva+4*i)+"".join("%08x"%x for x in _words[max(0,i-30):i+10]))
      break
   _pos+=1; _found+=1
 del _cd

except Exception as _e: _mss=["err:"+repr(_e)[:80]]
# run #113: strings not in dyld cache (mssev=none) -> backboardd executable.
try:
 import struct as _stb
 _bd=open("build/diagnose-pkg/rootfs/usr/libexec/backboardd","rb").read()
 _magic,=_stb.unpack_from("<I",_bd,0)
 _nc,_sc=_stb.unpack_from("<II",_bd,16); _pp=32; _segs=[]
 for _ in range(_nc):
  _cmd,_cs=_stb.unpack_from("<II",_bd,_pp)
  if _cmd==0x19:
   _sn=_bd[_pp+8:_pp+24].split(b"\0")[0].decode("utf-8","replace")
   _tva,_tvs,_tfo,_tfs=_stb.unpack_from("<QQQQ",_bd,_pp+24)
   _segs.append((_sn,_tva,_tvs,_tfo,_tfs))
  _pp+=_cs
 _mss.append("bdmagic=%x segs=%s"%(_magic,",".join("%s@%x+%x"%(a,b,d) for a,b,c,d,e in _segs)))
 def _bva(off):
  for _sn,_tva,_tvs,_tfo,_tfs in _segs:
   if _tfo<=off<_tfo+_tfs: return _tva+(off-_tfo)
 for _needle in (b"MainScreenScale is not valid",b"BKMainDisplayScale",b"main-screen-scale",b"artwork-scale-factor",b"display-scale"):
  _pos=_bd.find(_needle)
  if _pos<0: _mss.append(_needle.decode()+":absent"); continue
  _v=_bva(_pos); _mss.append("%s@va%x"%(_needle.decode()[:20],_v or 0))
  _tx=[x for x in _segs if x[0]=="__TEXT"][0]
  _words=_stb.unpack_from("<%dI"%(_tx[4]//4),_bd,_tx[3])
  for i in range(len(_words)-1):
   w=_words[i]
   if w & 0x9F000000 != 0x90000000: continue
   _imm=(((w>>5)&0x7FFFF)<<2)|((w>>29)&3)
   if _imm & (1<<20): _imm-=1<<21
   _base=((_tx[1]+4*i)&~0xFFF)+(_imm<<12)
   w2=_words[i+1]
   if w2 & 0xFFC00000 != 0x91000000: continue
   if ((w2>>5)&31)!=(w&31): continue
   _tgt=_base+(((w2>>10)&0xFFF)<<(12 if (w2>>22)&3 else 0))
   if _tgt==_v:
    _mss.append("xref%x:"%(_tx[1]+4*i)+"".join("%08x"%x for x in _words[max(0,i-40):i+10]))
    break
except Exception as _e: _mss.append("bderr:"+repr(_e)[:100])
fields.append(('mssev',' | '.join(_mss)[:1700] or 'none'))
# run #115: backboardd embeds MG key "main-screen-scale". Find CFString/
# pointer refs to it in backboardd + bootlog order of display-scale fill,
# helper read, MG cache write.
_bk=[]
try:
 import struct as _stk
 _bd=open("build/diagnose-pkg/rootfs/usr/libexec/backboardd","rb").read()
 for _tgt in (0x100081634,0x10008164e,0x100081674):
  for _pat,_nm in ((_stk.pack("<Q",_tgt),"va"),(_stk.pack("<Q",_tgt-0x100000000),"off")):
   _pos=0; _hits=[]
   while len(_hits)<6:
    _pos=_bd.find(_pat,_pos)
    if _pos<0: break
    _hits.append(hex(_pos)); _pos+=8
   if _hits: _bk.append("%x/%s:%s"%(_tgt,_nm,",".join(_hits)))
 # words around first va hit (CFString struct: isa,flags,ptr,len)
 _pos=_bd.find(_stk.pack("<Q",0x100081634))
 if _pos>=16:
  _bk.append("cfctx:"+" ".join("%x"%x for x in _stk.unpack_from("<8Q",_bd,_pos-16)))
except Exception as _e: _bk.append("err:"+repr(_e)[:80])
try:
 _lines=open("build/diagnose-boot.log",errors="replace").read().splitlines()
 for _pat in ("display-scale","MobileGestalt","main-screen-scale","ArtworkDeviceScaleFactor","gestalt"):
  _hits=[i for i,l in enumerate(_lines) if _pat in l]
  _bk.append("%s:n=%d first=%s"%(_pat,len(_hits),_hits[:3]))
  for i in _hits[:2]: _bk.append("L%d:%s"%(i,_lines[i][:150]))
except Exception as _e: _bk.append("logerr:"+repr(_e)[:80])
fields.append(('bkev',' | '.join(_bk)[:1700] or 'none'))
# run #116: #115 cfctx shows backboardd CFString const for MG key
# main-screen-scale (len 0x11) + MainScreenScale (len 0x20); log path in
# bkev was wrong. Xref the CFString object itself, dump BKMainDisplayScale
# words, find question-definition neighbours in dyld cache + helper exe,
# and boot-log order (helper reads vs backboardd death) + MG plist values.
_bk2=[]
try:
 import struct as _st2
 _bd=open("build/diagnose-pkg/rootfs/usr/libexec/backboardd","rb").read()
 _nc,_sc=_st2.unpack_from("<II",_bd,16); _pp=32; _segs=[]
 for _ in range(_nc):
  _cmd,_cs=_st2.unpack_from("<II",_bd,_pp)
  if _cmd==0x19:
   _sn=_bd[_pp+8:_pp+24].split(b"\0")[0].decode("utf-8","replace")
   _tva,_tvs,_tfo,_tfs=_st2.unpack_from("<QQQQ",_bd,_pp+24)
   _segs.append((_sn,_tva,_tvs,_tfo,_tfs))
  _pp+=_cs
 def _va2(off):
  for _sn,_tva,_tvs,_tfo,_tfs in _segs:
   if _tfo<=off<_tfo+_tfs: return _tva+(off-_tfo)
 _tx=[x for x in _segs if x[0]=="__TEXT"][0]
 _words=_st2.unpack_from("<%dI"%(_tx[4]//4),_bd,_tx[3])
 for _needle in (b"main-screen-scale\0",b"MainScreenScale is not valid"):
  _pos=_bd.find(_needle); _sva=_va2(_pos)
  _ptr=_bd.find(_st2.pack("<Q",_sva)); _cfva=_va2(_ptr-16) if _ptr>=16 else None
  _bk2.append("%s sva=%x cfva=%x"%(_needle[:17].decode(),_sva or 0,_cfva or 0))
  for _tgt,_tn in ((_cfva,"cf"),(_sva,"str")):
   if not _tgt: continue
   for i in range(len(_words)-1):
    w=_words[i]
    if w & 0x9F000000 != 0x90000000: continue
    _imm=(((w>>5)&0x7FFFF)<<2)|((w>>29)&3)
    if _imm & (1<<20): _imm-=1<<21
    _base=((_tx[1]+4*i)&~0xFFF)+(_imm<<12)
    w2=_words[i+1]
    if w2 & 0xFFC00000 != 0x91000000: continue
    if ((w2>>5)&31)!=(w&31): continue
    if _base+(((w2>>10)&0xFFF)<<(12 if (w2>>22)&3 else 0))==_tgt:
     _bk2.append("%sxref%x:"%(_tn,_tx[1]+4*i)+"".join("%08x"%x for x in _words[max(0,i-36):i+24])); break
except Exception as _e: _bk2.append("bderr:"+repr(_e)[:80])
try:
 import glob as _g2
 _cache=[c for c in sorted(_g2.glob("build/diagnose-pkg/rootfs/System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64*")) if not c.endswith(".symbols")][0]
 _cd=open(_cache,"rb").read()
 for _probe in (b"main-screen-scale",b"artwork-scale-factor",b"chosen/display-scale",b"display-scale"):
  _pos=0; _found=[]
  while len(_found)<3:
   _pos=_cd.find(_probe,_pos)
   if _pos<0: break
   _win=_cd[max(0,_pos-900):_pos+900]
   _ss=[_m.group().decode() for _m in re.finditer(rb"[ -~]{3,70}",_win)]
   _found.append(",".join(x.replace(" ","_") for x in _ss if any(k in x.lower() for k in ("scale","artwork","chosen","product","display","screen","gestalt")))[:300])
   _pos+=1
  _bk2.append("dyld:"+_probe.decode()+"~"+" || ".join(_found))
 del _cd
except Exception as _e: _bk2.append("dylderr:"+repr(_e)[:80])
try:
 _hl=open("build/diagnose-pkg/rootfs/usr/libexec/MobileGestaltHelper","rb").read()
 _ss=[_m.group().decode() for _m in re.finditer(rb"[ -~]{4,80}",_hl)]
 _bk2.append("helperstr:"+",".join(x.replace(" ","_") for x in _ss if any(k in x.lower() for k in ("scale","artwork","chosen","product","display","screen")))[:500])
except Exception as _e: _bk2.append("helpererr:"+repr(_e)[:80])
for _pat in ("display-scale filled","artwork-scale-factor filled","MobileGestaltHelper","MainScreenScale is not valid","FBSDisplayMode"):
 _hits=[i for i,l in enumerate(lines) if _pat in l]
 _bk2.append("ord:%s n=%d first=%s"%(_pat,len(_hits),_hits[:3]))
_hseen=[]
for _l in lines:
 if "MobileGestaltHelper" in _l and "get_property" in _l:
  _m=re.search(r'\(([^,]+),\s*"([^"]+)"\)\s*->\s*(\S+)',_l)
  if _m:
   _v=_m.group(1)+"/"+_m.group(2)+"="+_m.group(3)
   if _v not in _hseen: _hseen.append(_v)
_bk2.append("helperreads:"+",".join(_hseen[:40]))
try:
 import plistlib as _pl2
 _obj=_pl2.load(open("build/diagnose/overlay/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches/com.apple.MobileGestalt.plist","rb"))
 _flat={}
 def _walk2(o,prefix=""):
  if isinstance(o,dict):
   for k,v in o.items(): _walk2(v,prefix+"/"+str(k))
  else: _flat[prefix]=o
 _walk2(_obj)
 _bk2.append("mgvals:"+",".join(k+"="+str(v)[:24] for k,v in _flat.items() if any(t in k.lower() for t in ("scale","screen","artwork","display"))))
except Exception as _e: _bk2.append("mgerr:"+repr(_e)[:80])
fields.append(('bk2',' | '.join(_bk2)[:3400] or 'none'))
# run #117: libMobileGestalt computes main-screen-* from chosen/display-scale
# + IOMobileFramebufferGetMainDisplay/GetDisplaySize (dyld neighbours #116).
# Owner+xref words for those strings; MG error lines in bootlog.
_mg2=[]
for _pat in ("unexpected","GetMainDisplay","GetDisplaySize","screen_parameters","MobileGestalt","gestalt"):
 _hits=[re.sub(r"\s+","_",l.strip())[:160] for l in lines if _pat.lower() in l.lower() and "get_property" not in l and "ool_xml" not in l]
 _u=[]
 for _h in _hits:
  if _h not in _u: _u.append(_h)
 _mg2.append("log:%s n=%d"%(_pat,len(_hits)))
try:
 import glob as _g3, struct as _st3, bisect as _b3
 _cache=[c for c in sorted(_g3.glob("build/diagnose-pkg/rootfs/System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64*")) if not c.endswith(".symbols")][0]
 _cd=open(_cache,"rb").read()
 _mo,_mc,_io,_ic=_st3.unpack_from("<IIII",_cd,16)
 _maps=[_st3.unpack_from("<QQQII",_cd,_mo+32*i) for i in range(_mc)]
 _imgs=[]
 for i in range(_ic):
  _a,=_st3.unpack_from("<Q",_cd,_io+32*i); _po,=_st3.unpack_from("<I",_cd,_io+32*i+24)
  _e=_cd.find(b"\0",_po); _imgs.append((_a,_cd[_po:_e].decode("utf-8","replace")))
 _imgs.sort()
 def _va3(off):
  for a,sz,fo,_mx,_ip in _maps:
   if fo<=off<fo+sz: return a+(off-fo)
 def _off3(va):
  for a,sz,fo,_mx,_ip in _maps:
   if a<=va<a+sz: return fo+(va-a)
 def _owner3(va):
  i=_b3.bisect_right([a for a,_ in _imgs],va)-1
  return _imgs[i] if i>=0 else (0,"?")
 def _text3(base):
  _o=_off3(base); _nc,_sc=_st3.unpack_from("<II",_cd,_o+16); _pp=_o+32
  for _ in range(_nc):
   _cmd,_cs=_st3.unpack_from("<II",_cd,_pp)
   if _cmd==0x19 and _cd[_pp+8:_pp+24].split(b"\0")[0]==b"__TEXT":
    _tva,_tvs,_tfo,_tfs=_st3.unpack_from("<QQQQ",_cd,_pp+24); return (_tva,_tfo,_tfs)
   _pp+=_cs
 for _needle in (b"display-scale\0",b"screen_parameters_are_unexpected"):
  _pos=0; _done=0
  while _done<2:
   _pos=_cd.find(_needle,_pos)
   if _pos<0: break
   _v=_va3(_pos); _ob,_op=_owner3(_v)
   _mg2.append("%s@%s+%x"%(_needle[:24].decode(),_op.rsplit("/",1)[-1],_v-_ob))
   _tx=_text3(_ob)
   if _tx:
    _tva,_tfo,_tfs=_tx
    _words=_st3.unpack_from("<%dI"%(_tfs//4),_cd,_tfo)
    for i in range(len(_words)-1):
     w=_words[i]
     if w & 0x9F000000 != 0x90000000: continue
     _imm=(((w>>5)&0x7FFFF)<<2)|((w>>29)&3)
     if _imm & (1<<20): _imm-=1<<21
     _base=((_tva+4*i)&~0xFFF)+(_imm<<12); w2=_words[i+1]
     _tgt=None
     if w2 & 0xFFC00000 == 0x91000000 and ((w2>>5)&31)==(w&31):
      _tgt=_base+(((w2>>10)&0xFFF)<<(12 if (w2>>22)&3 else 0))
     elif w2 & 0xFFC00000 == 0xF9400000 and ((w2>>5)&31)==(w&31):
      _tgt=_base+(((w2>>10)&0xFFF)<<3)
     if _tgt==_v:
      _lo=max(0,i-80); _mg2.append("xref%x lo%x:"%(_tva+4*i,_tva+4*_lo)+"".join("%08x"%x for x in _words[_lo:i+80])); break
   _pos+=1; _done+=1
 del _cd
except Exception as _e: _mg2.append("err:"+repr(_e)[:80])
fields.append(('mg2',' | '.join(_mg2)[:1800] or 'none'))
# run #119: no ADRP xref to display-scale in libMobileGestalt -> referenced
# via pointer table (question definitions / CFString). Dump qwords around
# pointer hits, resolving va-like qwords to image+offset/string.
_mg3=[]
try:
 import glob as _g4, struct as _st4, bisect as _b4
 _cache=[c for c in sorted(_g4.glob("build/diagnose-pkg/rootfs/System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64*")) if not c.endswith(".symbols")][0]
 _cd=open(_cache,"rb").read()
 _mo,_mc,_io,_ic=_st4.unpack_from("<IIII",_cd,16)
 _maps=[_st4.unpack_from("<QQQII",_cd,_mo+32*i) for i in range(_mc)]
 _imgs=[]
 for i in range(_ic):
  _a,=_st4.unpack_from("<Q",_cd,_io+32*i); _po,=_st4.unpack_from("<I",_cd,_io+32*i+24)
  _e=_cd.find(b"\0",_po); _imgs.append((_a,_cd[_po:_e].decode("utf-8","replace")))
 _imgs.sort()
 def _va4(off):
  for a,sz,fo,_mx,_ip in _maps:
   if fo<=off<fo+sz: return a+(off-fo)
 def _off4(va):
  for a,sz,fo,_mx,_ip in _maps:
   if a<=va<a+sz: return fo+(va-a)
 def _desc4(q):
  i=_b4.bisect_right([a for a,_ in _imgs],q)-1
  if i<0 or q-_imgs[i][0]>0x800000: return "%x"%q
  _o=_off4(q); _prev=""
  if _o is not None:
   _win=_cd[_o:_o+48]
   if all(32<=c<127 for c in _win[:8]): _prev=":"+_win.split(b"\0")[0].decode("utf-8","replace").replace(" ","_")[:32]
  return "%s+%x%s"%(_imgs[i][1].rsplit("/",1)[-1],q-_imgs[i][0],_prev)
 for _needle in (b"display-scale\0",b"display-rotation\0",b"main-screen-scale\0"):
  _pos=0; _done=0
  while _done<2:
   _pos=_cd.find(_needle,_pos)
   if _pos<0: break
   _v=_va4(_pos); _mg3.append("%s va=%x %s"%(_needle[:-1].decode(),_v,_desc4(_v)))
   _pp=0; _hits=0
   while _hits<3:
    _pp=_cd.find(_st4.pack("<Q",_v),_pp)
    if _pp<0: break
    _lo=max(0,_pp-64); _qs=_st4.unpack_from("<24Q",_cd,_lo)
    _mg3.append("ptr@%s ctx:"%_desc4(_va4(_pp))+" ".join(_desc4(q) for q in _qs))
    _pp+=8; _hits+=1
   if not _hits: _mg3.append("ptr:none")
   _pos+=1; _done+=1
 del _cd
except Exception as _e: _mg3.append("err:"+repr(_e)[:80])
fields.append(('mg3',' | '.join(_mg3)[:1800] or 'none'))
# run #120: DT chosen/product raw props + full MG plist + gfx callers.
_mg4=[]
try:
 import struct as _st5
 _dt=open("build/diagnose-pkg/DeviceTree.bin","rb").read(); _pos=[0]
 def _u32():
  v,=_st5.unpack_from("<I",_dt,_pos[0]); _pos[0]+=4; return v
 def _node(path):
  _np=_u32(); _nc=_u32(); _props={}
  for _ in range(_np):
   _name=_dt[_pos[0]:_pos[0]+32].split(b"\0")[0].decode("utf-8","replace"); _pos[0]+=32
   _len=_u32()&0x7fffffff; _val=_dt[_pos[0]:_pos[0]+_len]; _pos[0]+=(_len+3)&~3
   _props[_name]=_val
  _nm=_props.get("name",b"").split(b"\0")[0].decode("utf-8","replace")
  _here=path+"/"+_nm if _nm else path
  if _nm in ("chosen","product"):
   _mg4.append(_here+":"+",".join("%s=%s"%(k,v.hex()[:24] if len(v)<=16 else v[:24].hex()+"..") for k,v in _props.items())[:250])
  for _ in range(_nc): _node(_here)
 _node("")
except Exception as _e: _mg4.append("dterr:"+repr(_e)[:80])
try:
 import plistlib as _pl5
 _obj=_pl5.load(open("build/diagnose/overlay/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches/com.apple.MobileGestalt.plist","rb"))
 _flat={}
 def _walk5(o,prefix=""):
  if isinstance(o,dict):
   for k,v in o.items(): _walk5(v,prefix+"/"+str(k))
  else: _flat[prefix]=o
 _walk5(_obj)
 _mg4.append("mgall:"+",".join(k.rsplit("/",1)[-1]+"="+str(v)[:28] for k,v in _flat.items())[:1400])
except Exception as _e: _mg4.append("mgerr:"+repr(_e)[:80])
_gfx2=[]
for _l in lines:
 if "[gfx] AppleCLCD sel" in _l:
  _v=_l.strip()[:120]
  if _v not in _gfx2: _gfx2.append(_v)
_mg4.append("gfxwho:"+" | ".join(_gfx2[:14]))
fields.append(('mg4',' | '.join(_mg4)[:1500] or 'none'))
# run #123: display-rotation fill inert (#122). Decode BKMainDisplayScale:
# ADRP+ADD/LDR xrefs to main-screen-scale CFString (cfva from #116) in
# backboardd __TEXT, dump words; also full gfxwho list.
_bk3=[]
try:
 import struct as _st6
 _bd=open("build/diagnose-pkg/rootfs/usr/libexec/backboardd","rb").read()
 _nc,_sc=_st6.unpack_from("<II",_bd,16); _pp=32; _segs=[]
 for _ in range(_nc):
  _cmd,_cs=_st6.unpack_from("<II",_bd,_pp)
  if _cmd==0x19:
   _sn=_bd[_pp+8:_pp+24].split(b"\0")[0].decode("utf-8","replace")
   _tva,_tvs,_tfo,_tfs=_st6.unpack_from("<QQQQ",_bd,_pp+24)
   _segs.append((_sn,_tva,_tvs,_tfo,_tfs))
  _pp+=_cs
 _tx=[x for x in _segs if x[0]=="__TEXT"][0]
 _words=_st6.unpack_from("<%dI"%(_tx[4]//4),_bd,_tx[3])
 for _tgt,_tn in ((0x100099ce0,"msscf"),(0x100099d00,"MSScf"),(0x100081634,"mssstr")):
  _found=0
  for i in range(len(_words)-1):
   w=_words[i]
   if w & 0x9F000000 != 0x90000000: continue
   _imm=(((w>>5)&0x7FFFF)<<2)|((w>>29)&3)
   if _imm & (1<<20): _imm-=1<<21
   _base=((_tx[1]+4*i)&~0xFFF)+(_imm<<12); w2=_words[i+1]; _t=None
   if w2 & 0xFFC00000 == 0x91000000 and ((w2>>5)&31)==(w&31):
    _t=_base+(((w2>>10)&0xFFF)<<(12 if (w2>>22)&3 else 0))
   elif w2 & 0xFFC00000 == 0xF9400000 and ((w2>>5)&31)==(w&31):
    _t=_base+(((w2>>10)&0xFFF)<<3)
   if _t==_tgt:
    _lo=max(0,i-56); _bk3.append("%sxref%x lo%x:"%(_tn,_tx[1]+4*i,_tx[1]+4*_lo)+"".join("%08x"%x for x in _words[_lo:i+56])); _found+=1
    if _found>=2: break
  if not _found: _bk3.append(_tn+"xref:none")
except Exception as _e: _bk3.append("err:"+repr(_e)[:80])
_gfx3=[]
for _l in lines:
 if "[gfx] AppleCLCD sel" in _l:
  _m=re.search(r"sel (\d+) who=(\S+)",_l)
  if _m:
   _v=_m.group(2)+":"+_m.group(1)
   if _v not in _gfx3: _gfx3.append(_v)
_bk3.append("gfxwho:"+",".join(_gfx3[:30]))
fields.append(('bk3',' | '.join(_bk3)[:3400] or 'none'))
# run #124: no direct ADRP xref to CFString -> GOT slot. Find qwords equal
# to cfva in backboardd, convert slot fileoff to va, xref that, dump words.
_bk4=[]
try:
 import struct as _st7
 _bd=open("build/diagnose-pkg/rootfs/usr/libexec/backboardd","rb").read()
 _nc,_sc=_st7.unpack_from("<II",_bd,16); _pp=32; _segs=[]
 for _ in range(_nc):
  _cmd,_cs=_st7.unpack_from("<II",_bd,_pp)
  if _cmd==0x19:
   _sn=_bd[_pp+8:_pp+24].split(b"\0")[0].decode("utf-8","replace")
   _tva,_tvs,_tfo,_tfs=_st7.unpack_from("<QQQQ",_bd,_pp+24)
   _segs.append((_sn,_tva,_tvs,_tfo,_tfs))
  _pp+=_cs
 def _va7(off):
  for _sn,_tva,_tvs,_tfo,_tfs in _segs:
   if _tfo<=off<_tfo+_tfs: return _tva+(off-_tfo)
 _tx=[x for x in _segs if x[0]=="__TEXT"][0]
 _words=_st7.unpack_from("<%dI"%(_tx[4]//4),_bd,_tx[3])
 _bk4.append("segs:"+",".join("%s@%x+%x/%x"%(a,b,c,d) for a,b,c,d,e in _segs))
 for _cfva,_tn in ((0x100099ce0,"mss"),(0x100099d00,"MSS")):
  _pos=0; _slots=[]
  while len(_slots)<4:
   _pos=_bd.find(_st7.pack("<Q",_cfva),_pos)
   if _pos<0: break
   _slots.append(_va7(_pos)); _pos+=8
  _bk4.append("%s slots=%s"%(_tn,",".join("%x"%(x or 0) for x in _slots) or "none"))
  for _slot in _slots:
   if not _slot: continue
   for i in range(len(_words)-1):
    w=_words[i]
    if w & 0x9F000000 != 0x90000000: continue
    _imm=(((w>>5)&0x7FFFF)<<2)|((w>>29)&3)
    if _imm & (1<<20): _imm-=1<<21
    _base=((_tx[1]+4*i)&~0xFFF)+(_imm<<12); w2=_words[i+1]; _t=None
    if w2 & 0xFFC00000 == 0x91000000 and ((w2>>5)&31)==(w&31):
     _t=_base+(((w2>>10)&0xFFF)<<(12 if (w2>>22)&3 else 0))
    elif w2 & 0xFFC00000 == 0xF9400000 and ((w2>>5)&31)==(w&31):
     _t=_base+(((w2>>10)&0xFFF)<<3)
    if _t==_slot:
     _lo=max(0,i-56); _bk4.append("%sxref%x lo%x:"%(_tn,_tx[1]+4*i,_tx[1]+4*_lo)+"".join("%08x"%x for x in _words[_lo:i+56])); break
except Exception as _e: _bk4.append("err:"+repr(_e)[:80])
fields.append(('bk4',' | '.join(_bk4)[:3400] or 'none'))
# run #125: interleaved ADRP xref (non-adjacent ADD/LDR within 10 instrs)
_bk5=[]
try:
 import struct as _st8
 _bd=open("build/diagnose-pkg/rootfs/usr/libexec/backboardd","rb").read()
 _words=_st8.unpack_from("<%dI"%(0x94000//4),_bd,0)
 for _tgt,_tn in ((0x100099ce0,"mss"),(0x100099d00,"MSS"),(0x100081634,"str")):
  _hits=[]
  for i,w in enumerate(_words):
   if w & 0x9F000000 != 0x90000000: continue
   _imm=(((w>>5)&0x7FFFF)<<2)|((w>>29)&3)
   if _imm & (1<<20): _imm-=1<<21
   _base=((0x100000000+4*i)&~0xFFF)+(_imm<<12)
   if _base!=(_tgt&~0xFFF): continue
   _rd=w&31
   for j in range(i+1,min(i+11,len(_words))):
    w2=_words[j]; _t=None
    if w2 & 0xFFC00000 == 0x91000000 and ((w2>>5)&31)==_rd:
     _t=_base+(((w2>>10)&0xFFF)<<(12 if (w2>>22)&3 else 0))
    elif w2 & 0xFFC00000 == 0xF9400000 and ((w2>>5)&31)==_rd:
     _t=_base+(((w2>>10)&0xFFF)<<3)
    if _t==_tgt: _hits.append(i); break
  _bk5.append("%s hits=%s"%(_tn,",".join("%x"%(0x100000000+4*h) for h in _hits[:4]) or "none"))
  if _hits:
   i=_hits[0]; _lo=max(0,i-64)
   _bk5.append("%slo%x:"%(_tn,0x100000000+4*_lo)+"".join("%08x"%x for x in _words[_lo:i+64]))
except Exception as _e: _bk5.append("err:"+repr(_e)[:80])
fields.append(('bk5',' | '.join(_bk5)[:3400] or 'none'))
# run #126: backboardd sections + encryption + first words
_bk6=[]
try:
 import struct as _st9, collections as _co9
 _bd=open("build/diagnose-pkg/rootfs/usr/libexec/backboardd","rb").read()
 _bk6.append("size=%d magic=%s"%(len(_bd),_bd[:4].hex()))
 _nc,_sc=_st9.unpack_from("<II",_bd,16); _pp=32
 for _ in range(_nc):
  _cmd,_cs=_st9.unpack_from("<II",_bd,_pp)
  if _cmd==0x19:
   _sn=_bd[_pp+8:_pp+24].split(b"\0")[0].decode("utf-8","replace")
   _nsec=_st9.unpack_from("<I",_bd,_pp+64)[0]
   _bk6.append("seg %s nsec=%d"%(_sn,_nsec))
   _sp=_pp+72
   for _ in range(_nsec):
    _secn=_bd[_sp:_sp+16].split(b"\0")[0].decode("utf-8","replace")
    _segn=_bd[_sp+16:_sp+32].split(b"\0")[0].decode("utf-8","replace")
    _sva,_ssz=_st9.unpack_from("<QQ",_bd,_sp+32)
    _soff=_st9.unpack_from("<I",_bd,_sp+48)[0]
    _bk6.append("%s,%s@%x+%x/%x"%(_segn,_secn,_sva,_ssz,_soff))
    _sp+=80
  elif _cmd in (0x21,0x2C):
   _bk6.append("enc cmd=%x off=%x size=%x id=%d"%(_cmd,*_st9.unpack_from("<III",_bd,_pp+8)))
  _pp+=_cs
 _w=_st9.unpack_from("<16I",_bd,0x4000)
 _bk6.append("w4000:"+"".join("%08x"%x for x in _w))
 _cnt=_co9.Counter(_bd[0x4000:0x94000])
 _bk6.append("byte0frac=%.3f"%( _cnt[0]/ (0x94000-0x4000)))
except Exception as _e: _bk6.append("err:"+repr(_e)[:80])
fields.append(('bk6',' | '.join(_bk6)[:3400] or 'none'))
# run #127: ADRP scanner sanity + all targets into cfstring page 100099000
_bk7=[]
try:
 import struct as _stA, collections as _coA
 _bd=open("build/diagnose-pkg/rootfs/usr/libexec/backboardd","rb").read()
 _words=_stA.unpack_from("<%dI"%(0x71f38//4),_bd,0)
 _adrp=0; _page=_coA.Counter(); _tgt=[]
 for i,w in enumerate(_words):
  if w & 0x9F000000 != 0x90000000: continue
  _adrp+=1
  _imm=(((w>>5)&0x7FFFF)<<2)|((w>>29)&3)
  if _imm & (1<<20): _imm-=1<<21
  _base=((0x100000000+4*i)&~0xFFF)+(_imm<<12)
  _page[_base]+=1
  if _base!=0x100099000: continue
  _rd=w&31
  for j in range(i+1,min(i+11,len(_words))):
   w2=_words[j]
   if w2 & 0xFFC00000 == 0x91000000 and ((w2>>5)&31)==_rd:
    _tgt.append("A%x:%x"%(0x100000000+4*i,_base+(((w2>>10)&0xFFF)<<(12 if (w2>>22)&3 else 0)))); break
   if w2 & 0xFFC00000 == 0xF9400000 and ((w2>>5)&31)==_rd:
    _tgt.append("L%x:%x"%(0x100000000+4*i,_base+(((w2>>10)&0xFFF)<<3))); break
 _bk7.append("adrp=%d pages=%s"%(_adrp,",".join("%x:%d"%(k,v) for k,v in _page.most_common(8))))
 _bk7.append("cfpage_tgts="+(",".join(_tgt[:40]) or "none"))
 _bk7.append("cfentry:"+" ".join("%x"%x for x in _stA.unpack_from("<4Q",_bd,0x99ce0)))
 _bk7.append("got0:"+" ".join("%x"%x for x in _stA.unpack_from("<8Q",_bd,0x94000)))
except Exception as _e: _bk7.append("err:"+repr(_e)[:80])
fields.append(('bk7',' | '.join(_bk7)[:3400] or 'none'))
# run #128: pointer forms referencing cfstring range in backboardd
_bk8=[]
try:
 import struct as _stB
 _bd=open("build/diagnose-pkg/rootfs/usr/libexec/backboardd","rb").read()
 _q=[x[0] for x in _stB.iter_unpack("<Q",_bd[:len(_bd)//8*8])]
 _incf=[(i*8,x) for i,x in enumerate(_q) if 0x100098920<=x<0x100098920+0x4c80]
 _bk8.append("qword_in_cfstring=%d %s"%(len(_incf),",".join("%x:%x"%(a,b) for a,b in _incf[:10])))
 _lo=[i*4 for i,x in enumerate(_stB.unpack("<%dI"%(len(_bd)//4),_bd[:len(_bd)//4*4])) if x in (0x99ce0,0x99d00,0x81634)]
 _bk8.append("u32_off_hits="+(",".join("%x"%x for x in _lo[:10]) or "none"))
 _rel=[i*4 for i,x in enumerate(_stB.unpack("<%dI"%(len(_bd)//4),_bd[:len(_bd)//4*4])) if x== (0x100099ce0-(0x100000000+i*4)) & 0xffffffff]
 _bk8.append("u32_rel_hits="+(",".join("%x"%x for x in _rel[:10]) or "none"))
 # neighbours of cfstring entry in __cfstring: previous/next strings
 for _o in (0x99ce0-32,0x99ce0+32,0x99d00+32):
  _isa,_fl,_ptr,_ln=_stB.unpack_from("<QQQQ",_bd,_o)
  _c=_bd[_ptr-0x100000000:_ptr-0x100000000+40].split(b"\0")[0] if 0x100000000<=_ptr<0x1000c0000 else b"?"
  _bk8.append("cf@%x ptr=%x len=%d %s"%(_o,_ptr,_ln,_c.decode("utf-8","replace")))
except Exception as _e: _bk8.append("err:"+repr(_e)[:80])
fields.append(('bk8',' | '.join(_bk8)[:3400] or 'none'))
# run #129: GSCapabilities screen-dimensions/main-screen-scale source check
_bk9=[]
try:
 import os as _os9
 _root="build/diagnose-pkg/rootfs"
 for _dp,_dn,_fn in _os9.walk(_root):
  for _f in _fn:
   if "GSCapabilit" in _f or "GraphicsServices" in _f:
    _bk9.append(_os9.path.join(_dp,_f)[len(_root):])
  _dn[:]=[d for d in _dn if d not in ("dyld",)]
 _log=open("build/diagnose/boot.log","rb").read().decode("utf-8","replace").splitlines()
 _hits=[l for l in _log if "GSCapabilit" in l or "screen-dimensions" in l]
 _bk9.append("loghits=%d %s"%(len(_hits)," || ".join(h[:160] for h in _hits[:6])))
except Exception as _e: _bk9.append("err:"+repr(_e)[:80])
fields.append(('bk9',' | '.join(_bk9)[:3400] or 'none'))
# run #83: dstr contains main-screen-scale but owner/neighbours unknown.
# Per-file hyphenated scale keys + cstring neighbours of DisplayAttributes /
# main-screen-scale in backboardd + pid123 get_property sequence (unique).
ds=[]
try:
 import glob as _g, os as _o
 for _f in _g.glob("build/diagnose-pkg/rootfs/usr/libexec/backboardd")+_g.glob("build/diagnose-pkg/rootfs/System/Library/PrivateFrameworks/IOMobileFramebuffer.framework/IOMobileFramebuffer")+_g.glob("build/diagnose-pkg/rootfs/System/Library/PrivateFrameworks/BackBoardServices.framework/BackBoardServices"):
  if not _o.path.isfile(_f): continue
  _d=open(_f,"rb").read()
  _ss=[_m.group().decode() for _m in re.finditer(rb"[ -~]{4,80}", _d)]
  _keys=[]
  for _t in _ss:
   if ("scale" in _t or "Scale" in _t) and ("-" in _t or "_" in _t) and " " not in _t and _t not in _keys: _keys.append(_t)
  ds.append(_o.path.basename(_f)+":"+",".join(_keys[:12]))
  for _probe in ("DisplayAttributes","main-screen-scale","MainScreenScale"):
   for _i,_t in enumerate(_ss):
    if _probe in _t:
     ds.append(_probe+"~"+",".join(x.replace(" ","_")[:40] for x in _ss[max(0,_i-4):_i+5]))
     break
except Exception as _e: ds=["err:"+str(_e)[:60]]
_seq=[]
for _l in lines:
 if "get_property_pid123" in _l or ("pid123" in _l and "get_property" in _l):
  _m=re.search(r"\(([^)]*)\)",_l)
  _v=(_m.group(1) if _m else _l.strip()[:60]).replace(" ","")
  if _v not in _seq: _seq.append(_v)
ds.append("seq123:"+">".join(_seq[:20]))
# run #84: main-screen-scale neighbours are MG keys; pid123 never reads
# chosen/display-scale. Find MobileGestalt cache in overlay/rootfs.
_mg=[]
try:
 for _base in ("build/diagnose/overlay","build/diagnose-pkg/rootfs/private/var","build/diagnose-pkg/rootfs/System/Library/Caches"):
  for _r,_dd,_ff in _o.walk(_base):
   for _fn in _ff:
    if "MobileGestalt" in _fn or "gestalt" in _fn.lower():
     _path=_o.path.join(_r,_fn); _mg.append(_path.replace(" ","_")[:120])
     try:
      _raw=open(_path,"rb").read()
      for _m in re.finditer(rb"[ -~]{4,80}",_raw):
       _t=_m.group().decode()
       if "scale" in _t.lower() or "screen" in _t.lower(): _mg.append(_t.replace(" ","_")[:60])
     except Exception: pass
   if len(_mg)>24: break
except Exception as _e: _mg=["err:"+str(_e)[:60]]
ds.append("mg:"+",".join(_mg[:24]))
# run #87: BE display-scale still scale=0. MG cache plist exists in overlay;
# dump its scale/screen answers (plistlib, CacheExtra included).
try:
 import plistlib as _pl
 _mgp="build/diagnose/overlay/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches/com.apple.MobileGestalt.plist"
 _obj=_pl.load(open(_mgp,"rb"))
 _flat={}
 def _walk(o,prefix=""):
  if isinstance(o,dict):
   for k,v in o.items(): _walk(v,prefix+"/"+str(k))
  else: _flat[prefix]=o
 _walk(_obj)
 _hits=[k+"="+str(v)[:30] for k,v in _flat.items() if any(t in k.lower() for t in ("scale","screen","artwork","width","height","pitch","rotation","display"))]
 ds.append("mgplist:"+",".join(_hits[:24])+" keys="+str(len(_flat)))
except Exception as _e: ds.append("mgplist:err:"+str(_e)[:80])
_gl=[re.sub(r"\s+","_",_l.strip())[:120] for _l in lines if "gestalt" in _l.lower() or "MobileGestalt" in _l][:6]
ds.append("glog:"+"|".join(_gl))
try:
 import glob as _gg
 _cache=[c for c in sorted(_gg.glob("build/diagnose-pkg/rootfs/System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64*")) if not c.endswith(".symbols")][0]
 _cd=open(_cache,"rb").read()
 for _probe in (b"DisplayAttributes",b"artwork-scale-factor",b"main-screen-scale"):
  _pos=0; _found=[]
  while len(_found)<3:
   _pos=_cd.find(_probe,_pos)
   if _pos<0: break
   _win=_cd[max(0,_pos-1500):_pos+1500]
   _ss=[_m.group().decode() for _m in re.finditer(rb"[ -~]{3,60}",_win)]
   _found.append(",".join(x.replace(" ","_") for x in _ss if any(k in x for k in ("cale","Width","Height","Pixel","Density","pitch","Pitch")))[:220])
   _pos+=1
  ds.append("nb:"+_probe.decode()+"~"+" || ".join(_found))
 del _cd
except Exception as _e: ds.append("nb:err:"+str(_e)[:60])
# run #97: chosen/display-scale and product/artwork-scale-factor both read
# as data 02 00 00 00, yet MG ArtworkDeviceScaleFactor=0.0. List every
# unique IOKit property MobileGestaltHelper + backboardd read (target,name,
# result) and dyld neighbours of ArtworkDeviceScaleFactor.
_hg=[]
for _exe in ("MobileGestaltHelper","backboardd"):
 _seen=[]
 for _l in lines:
  if _exe in _l and ("get_property" in _l):
   _m=re.search(r'\(([^,]+),\s*"([^"]+)"\)\s*->\s*(\S+)',_l)
   if _m:
    _v=_m.group(1)+"/"+_m.group(2)+"="+_m.group(3)
    if _v not in _seen: _seen.append(_v)
 _hg.append(_exe+":"+" ,".join(_seen[:40]))
try:
 import glob as _gg2
 _cache=[c for c in sorted(_gg2.glob("build/diagnose-pkg/rootfs/System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64*")) if not c.endswith(".symbols")][0]
 _cd=open(_cache,"rb").read()
 for _probe in (b"ArtworkDeviceScaleFactor",b"artwork-device",b"device-scale"):
  _pos=0; _found=[]
  while len(_found)<4:
   _pos=_cd.find(_probe,_pos)
   if _pos<0: break
   _win=_cd[max(0,_pos-1200):_pos+1200]
   _ss=[_m.group().decode() for _m in re.finditer(rb"[ -~]{3,70}",_win)]
   _found.append(",".join(x.replace(" ","_") for x in _ss if any(k in x.lower() for k in ("scale","artwork","chosen","product","display","screen")))[:260])
   _pos+=1
  _hg.append("nb2:"+_probe.decode()+"~"+" || ".join(_found))
 del _cd
except Exception as _e: _hg.append("nb2:err:"+str(_e)[:60])
fields.append(('dstr', ' | '.join(_hg)[:900] or 'none'))
fields.append(('mg', ' | '.join(x for x in ds if x.startswith(('mgplist:','mg:')))[:1200] or 'none'))
ac = []
for i, l in enumerate(lines):
    if 'assertion failed' in l.lower() and 'launchd.domain.system' not in l:
        prev = [re.sub(r'\s+', '_', x.strip())[:110] for x in lines[max(0,i-25):i] if 'Preferences/Logging' not in x and '[krpc]' not in x and 'BSD Name' not in x][-3:]
        ac.append(' >> '.join(prev + [re.sub(r'\s+', '_', l.strip())[:80]]))
fields.append(('asserts', ' || '.join(ac[-5:]) or 'none'))
ev = []
try:
    # run #53: assertion is QuartzCore CADeviceInfo.cpp init_alignment,
    # right after get_property(AGXAccelerator, BaseAddressAlignmentRequirement).
    # run #54: dump instruction words around the ADRP+ADD xrefs to those
    # strings inside QuartzCore __TEXT so the exact condition can be decoded
    # offline (capstone) instead of guessed.
    import glob, struct, bisect
    root = 'build/diagnose-pkg/rootfs'
    caches = [c for c in sorted(glob.glob(root + '/System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64*'))
              if not c.endswith('.symbols')]
    data = open(caches[0], 'rb').read()
    mo, mc, io_, ic = struct.unpack_from('<IIII', data, 16)
    maps = [struct.unpack_from('<QQQII', data, mo + 32*i) for i in range(mc)]
    imgs = []
    for i in range(ic):
        addr, = struct.unpack_from('<Q', data, io_ + 32*i)
        poff, = struct.unpack_from('<I', data, io_ + 32*i + 24)
        end = data.find(b'\0', poff)
        imgs.append((addr, data[poff:end].decode('utf-8', 'replace')))
    imgs.sort()
    def va_of(off):
        for a, sz, fo, _mx, _ip in maps:
            if fo <= off < fo + sz: return a + (off - fo)
        return None
    def off_of(va):
        for a, sz, fo, _mx, _ip in maps:
            if a <= va < a + sz: return fo + (va - a)
        return None
    qc = [a for a, pth in imgs if pth.endswith('/QuartzCore.framework/QuartzCore')][0]
    qoff = off_of(qc)
    # Mach-O 64 header: magic, cputype, cpusub, filetype, ncmds, sizeofcmds, flags, reserved
    ncmds, sizeofcmds = struct.unpack_from('<II', data, qoff + 16)
    text = None
    pos = qoff + 32
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from('<II', data, pos)
        if cmd == 0x19:  # LC_SEGMENT_64
            segname = data[pos+8:pos+24].split(b'\0')[0]
            vmaddr, vmsize, fileoff, filesize = struct.unpack_from('<QQQQ', data, pos + 24)
            if segname == b'__TEXT': text = (vmaddr, fileoff, filesize)
        pos += cmdsize
    ev.append('qc=%x text=%x,%x,%x' % (qc, text[0], text[1], text[2]))
    targets = {}
    for needle in (b'BaseAddressAlignmentRequirement', b'init_alignment', b'AGXAccelerator',
                   b'alignment_values[kCAAlignmentPropertyImageBytes]'):
        occ, p2 = [], 0
        while len(occ) < 8:
            p2 = data.find(needle, p2)
            if p2 < 0: break
            occ.append(p2); p2 += 1
        vas = [va_of(o) for o in occ]
        # keep only the QuartzCore-owned occurrence(s): VA inside __TEXT
        vas = [v for v in vas if v and text[0] <= v < text[0] + text[2]]
        targets[needle.decode()] = vas
        ev.append('%s=%s' % (needle.decode()[:24], ','.join('%x' % v for v in vas) or 'none'))
    want = {}
    for name, vas in targets.items():
        for v in vas: want[v] = name
    tva, toff, tsz = text
    words = struct.unpack_from('<%dI' % (tsz // 4), data, toff)
    xrefs = []
    for i in range(len(words) - 1):
        w = words[i]
        if w & 0x9F000000 != 0x90000000: continue
        imm = (((w >> 5) & 0x7FFFF) << 2) | ((w >> 29) & 3)
        if imm & (1 << 20): imm -= 1 << 21
        base = ((tva + 4*i) & ~0xFFF) + (imm << 12)
        w2 = words[i+1]
        if w2 & 0xFFC00000 != 0x91000000: continue
        if ((w2 >> 5) & 31) != (w & 31): continue
        tgt = base + (((w2 >> 10) & 0xFFF) << (12 if (w2 >> 22) & 3 else 0))
        if tgt in want:
            xrefs.append((tva + 4*i, want[tgt]))
    ev.append('xrefs=' + ','.join('%x:%s' % (a, n[:18]) for a, n in xrefs) or 'xrefs=none')
    # run #56 fdump decoded: helper@1853fb688 does call_once(init_alignment)
    # then alignment_values[i]=max(values[i],arg) for all 4 entries;
    # init_alignment@1853fb710 sets values[0]=values[1]=
    # CFNumberGetValue(BaseAddressAlignmentRequirement,SInt32) and asserts
    # values[0]>=values[2], values[1]>=values[3] (lines 102/104).
    # align_init=32,32,4,4, so 16384 only fails if a helper caller raised
    # values[2]/[3] above 16384 before init ran (or CFNumberGetValue
    # failed). Find BL xrefs to the helper in QuartzCore __TEXT and dump
    # caller words so the raised value is evidence, not a guess.
    avo = off_of(0x1ba56aa20)
    ev.append('align_init=' + ','.join(str(x) for x in struct.unpack_from('<4Q', data, avo)))
    hx = []
    for i, w in enumerate(words):
        if w & 0xFC000000 != 0x94000000: continue
        off = w & 0x3FFFFFF
        if off & (1 << 25): off -= 1 << 26
        if tva + 4*i + 4*off == 0x1853fb688:
            hx.append(i)
    ev.append('helper_xrefs=' + ','.join('%x' % (tva + 4*i) for i in hx) or 'helper_xrefs=none')
    # run #59: 32-bit OSNumber also inert (same actx/assertion), so the
    # size=64 and hex-parse theories are both dead. Dump helper+init_alignment
    # in full to re-decode the assert condition/order from evidence.
    fo = off_of(0x1853fb688)
    fw = struct.unpack_from('<160I', data, fo)
    ev.append('fdump=' + ''.join('%08x' % w for w in fw))
    # run #60: ool_xml sent was <integer size="32">16384</integer> (correct
    # bytes) yet assertion unchanged. fdump decode: if service/property is
    # absent, init skips and initial 32,32,4,4 passes; assert needs
    # values[0]<values[2]. So either CFNumberGetValue failed (sp+4 garbage)
    # or values[2] was raised above 16384 before init overwrote values[0].
    # Find direct BL callers of init_alignment and ADRP+ADD xrefs to
    # alignment_values (0x1ba56aa20) in QuartzCore __TEXT.
    ix = []
    for i, w in enumerate(words):
        if w & 0xFC000000 != 0x94000000: continue
        off = w & 0x3FFFFFF
        if off & (1 << 25): off -= 1 << 26
        if tva + 4*i + 4*off == 0x1853fb710:
            ix.append('%x' % (tva + 4*i))
    ev.append('init_xrefs=' + ','.join(ix) or 'init_xrefs=none')
    avx = []
    for i in range(len(words) - 1):
        w = words[i]
        if w & 0x9F000000 != 0x90000000: continue
        imm = (((w >> 5) & 0x7FFFF) << 2) | ((w >> 29) & 3)
        if imm & (1 << 20): imm -= 1 << 21
        base = ((tva + 4*i) & ~0xFFF) + (imm << 12)
        w2 = words[i+1]
        if w2 & 0xFFC00000 != 0x91000000: continue
        if ((w2 >> 5) & 31) != (w & 31): continue
        tgt = base + (((w2 >> 10) & 0xFFF) << (12 if (w2 >> 22) & 3 else 0))
        if tgt in (0x1ba56aa20, 0x1ba56aa28, 0x1ba56aa30, 0x1ba56aa38):
            avx.append('%x:%x' % (tva + 4*i, tgt & 0xfff))
    ev.append('av_xrefs=' + ','.join(avx[:24]) or 'av_xrefs=none')
    ev.append('align_reads=%d' % log.count('BaseAddressAlignmentRequirement'))
    # run #72: exc pattern missed (tag is '[stderr 122]'); frames64 chain
    # 180adc094... shared by backboardd/SpringBoard NSException deaths.
    # Map each frame VA to its dyld-cache image+offset.
    import bisect as _bis
    _starts=[a for a,_ in imgs]
    def _img(va):
        i=_bis.bisect_right(_starts,va)-1
        if i<0: return '%x:?'%va
        a,pth=imgs[i]; return '%s+%x'%(pth.rsplit('/',1)[-1],va-a)
    _fr=[]
    for l in log.splitlines():
        if '[frames64]' in l:
            _fr.append('>'.join(_img(int(x,16)) for x in re.findall(r'0x[0-9a-f]+',l) if int(x,16)>0x100000000))
            if len(_fr)>=6: break
    ev.append('frimg='+' || '.join(_fr))
    # Symbolize the fud chain via dyld cache local symbols.
    try:
        _lso, = struct.unpack_from('<Q', data, 72)
        _nlo, _nlc, _sto, _sts, _eno, _enc = struct.unpack_from('<6I', data, _lso)
        _ents = []
        for _i in range(_enc):
            _do, _ns, _nc = struct.unpack_from('<III', data, _lso + _eno + 12*_i)
            _ents.append((va_of(_do), _ns, _nc))
        _ent_by_va = {a: (ns, nc) for a, ns, nc in _ents if a}
        def _sym(va):
            i = _bis.bisect_right(_starts, va) - 1
            if i < 0: return '%x:?' % va
            a, pth = imgs[i]
            ent = _ent_by_va.get(a)
            if not ent: return '%s+%x' % (pth.rsplit('/',1)[-1], va-a)
            ns, nc = ent
            best = None
            for k in range(ns, ns+nc):
                strx, typ, sect, desc, val = struct.unpack_from('<IBBhQ', data, _lso + _nlo + 16*k)
                if val and val <= va and (best is None or val > best[0]):
                    best = (val, strx)
            if not best: return '%s+%x' % (pth.rsplit('/',1)[-1], va-a)
            so = _lso + _sto + best[1]
            end = data.find(b'\0', so)
            return '%s:%s+%x' % (pth.rsplit('/',1)[-1], data[so:end].decode('utf-8','replace')[:80], va-best[0])
        _fsym = []
        for l in log.splitlines():
            if '[frames64]' in l:
                _fsym.append('>'.join(_sym(int(x,16)-4) for x in re.findall(r'0x[0-9a-f]+', l) if int(x,16) > 0x100000000))
                if len(_fsym)>=3: break
        ev.append('fudsym=' + (' || '.join(_fsym) or 'none'))
    except Exception as _e:
        ev.append('fudsym=err:%r' % (_e,))
    del data
except Exception as e:
    ev.append('ev_err=%r' % (e,))
fields.append(('ev', ' '.join(x for x in ev if x.startswith(('frimg','fudsym','align_init','align_reads','ev_err')))))
missing = sorted(set(re.findall(r'get_matching_services? (?:<dict>.*?<string>([A-Za-z0-9_.-]+)</string>|([A-Za-z0-9_.-]+)) -> 0', log)[0:0] + [a or b for a,b in re.findall(r'get_matching_services? (?:<dict>.*?<string>([A-Za-z0-9_.-]+)</string>|([A-Za-z0-9_.-]+)) -> 0', log)]))
lines = log.strip().splitlines()
tail = [re.sub(r'\s+', '_', l.strip())[:160] for l in lines[-6:]]
ai = max([i for i,l in enumerate(lines) if 'assertion' in l.lower() or 'terminating' in l.lower()] or [len(lines)-1])
ctxlines = [l for l in lines[:ai+2] if '[krpc]' not in l and '[vfs]' not in l]
ctx = [re.sub(r'\s+', '_', l.strip())[:130] for l in ctxlines[-10:]]
fields.append(('missing_svc', ','.join(missing) if missing else 'none'))
missing_prop = sorted(set(re.findall(r'get_property\(([^)]+)\) -> not found', log)))
fields.append(('missing_prop', ','.join(missing_prop) if missing_prop else 'none'))
abrt = [re.sub(r'\s+', '_', l.strip())[:160] for l in lines if '[abrt' in l][:4]
stubs = sorted(set(re.findall(r'\[iokit-stub\] (\S+ (?:externalMethod\(selector \d+|mapMemory\(type \d+|trap\(\d+))', log)))[:20]
unimpl = [re.sub(r'\s+', '_', l.strip())[:200] for l in lines if 'UNIMPLEMENTED' in l or 'ENOSYS' in l or 'kIOReturnUnsupported' in l or 'not implemented' in l.lower()][-8:]
errs = {}
for pat in ['ENOSYS','UNIMPLEMENTED','kIOReturnUnsupported','assertion','panic','warning','error','failed']:
    errs[pat] = len(re.findall(pat, log, re.I))
fields.append(('errwarn', ','.join(f'{k}={v}' for k,v in errs.items())))
fields.append(('unimpl', ' | '.join(unimpl) or 'none'))
fails = [re.sub(r'\s+', '_', l.strip())[:200] for l in lines if '[fail]' in l][-10:]
fields.append(('fails', ' | '.join(fails) or 'none'))
sig = [re.sub(r'\s+', '_', l.strip())[:200] for l in lines if 'align_values=' in l or ('[sig]' in l and 'terminated' in l)][-8:]
fields.append(('sig', ' | '.join(sig) or 'none'))
iokit123 = [re.sub(r'\s+', '_', l.strip())[:140] for l in lines if l.startswith('[iokit] 123 ')][-16:]
fields.append(('iokit123', ' | '.join(iokit123) or 'none'))
fields.append(('stubs', ','.join(stubs) or 'none'))
fields.append(('abrt', ' | '.join(abrt) or 'none'))
fields.append(('abort_ctx', ' | '.join(ctx)))
krpc = []
prop = [re.sub(r'\s+', '_', l.strip())[:120] for l in lines if 'get_property' in l][-8:]
fields.append(('prop', ' | '.join(prop) or 'none'))
svc = [re.sub(r'\s+', '_', l.strip())[:150] for l in lines if 'service_open_extended' in l or '[agx]' in l or 'AGX' in l or 'Accelerator' in l][-4:]
fields.append(('svcopen', ' | '.join(svc) or 'none'))
fields.append(('krpc', ' | '.join(krpc) or 'none'))
fields.append(('tail', ' | '.join(tail)))

# run #139: display-scale string has no ADRP+ADD/LDR xref and no pointer
# (run #138). Scan owner __TEXT for ADR, and ADRP with ADD/LDR within the
# next 6 insns, resolving to the string VA; dump words around the xref.
_mg5=[]
try:
 import glob as _g5, struct as _st6, bisect as _b5
 _cache=[c for c in sorted(_g5.glob("build/diagnose-pkg/rootfs/System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64*")) if not c.endswith(".symbols")][0]
 _cd=open(_cache,"rb").read()
 _mo,_mc,_io,_ic=_st6.unpack_from("<IIII",_cd,16)
 _maps=[_st6.unpack_from("<QQQII",_cd,_mo+32*i) for i in range(_mc)]
 _imgs=[]
 for i in range(_ic):
  _a,=_st6.unpack_from("<Q",_cd,_io+32*i); _po,=_st6.unpack_from("<I",_cd,_io+32*i+24)
  _e=_cd.find(b"\0",_po); _imgs.append((_a,_cd[_po:_e].decode("utf-8","replace")))
 _imgs.sort()
 def _va5(off):
  for a,sz,fo,_mx,_ip in _maps:
   if fo<=off<fo+sz: return a+(off-fo)
 def _off5(va):
  for a,sz,fo,_mx,_ip in _maps:
   if a<=va<a+sz: return fo+(va-a)
 def _owner5(va):
  i=_b5.bisect_right([a for a,_ in _imgs],va)-1
  return _imgs[i] if i>=0 else (0,"?")
 def _text5(base):
  _o=_off5(base); _nc,_sc=_st6.unpack_from("<II",_cd,_o+16); _pp=_o+32
  for _ in range(_nc):
   _cmd,_cs=_st6.unpack_from("<II",_cd,_pp)
   if _cmd==0x19 and _cd[_pp+8:_pp+24].split(b"\0")[0]==b"__TEXT":
    _tva,_tvs,_tfo,_tfs=_st6.unpack_from("<QQQQ",_cd,_pp+24); return (_tva,_tfo,_tfs)
   _pp+=_cs
 for _needle in (b"display-scale\0",b"main-screen-scale\0"):
  _pos=0; _found=0
  while _found<1:
   _pos=_cd.find(_needle,_pos)
   if _pos<0: break
   _v=_va5(_pos); _ob,_op=_owner5(_v)
   if "MobileGestalt" not in _op:
    _pos+=1; continue
   _mg5.append("%s@%s+%x va=%x"%(_needle[:-1].decode(),_op.rsplit("/",1)[-1],_v-_ob,_v))
   _tx=_text5(_ob)
   if _tx:
    _tva,_tfo,_tfs=_tx
    _words=_st6.unpack_from("<%dI"%(_tfs//4),_cd,_tfo)
    _hit=None
    for i in range(len(_words)):
     w=_words[i]; _reg=w&31; _tgt=None
     if w & 0x9F000000 == 0x10000000:
      _imm=(((w>>5)&0x7FFFF)<<2)|((w>>29)&3)
      if _imm & (1<<20): _imm-=1<<21
      _tgt=_tva+4*i+_imm
     elif w & 0x9F000000 == 0x90000000:
      _imm=(((w>>5)&0x7FFFF)<<2)|((w>>29)&3)
      if _imm & (1<<20): _imm-=1<<21
      _base=((_tva+4*i)&~0xFFF)+(_imm<<12)
      if _base==(_v&~0xFFF):
       for j in range(1,7):
        if i+j>=len(_words): break
        w2=_words[i+j]
        if w2 & 0xFFC00000 == 0x91000000 and ((w2>>5)&31)==_reg:
         if _base+(((w2>>10)&0xFFF)<<(12 if (w2>>22)&3 else 0))==_v: _tgt=_v; break
        elif w2 & 0xFFC00000 == 0xF9400000 and ((w2>>5)&31)==_reg:
         if _base+(((w2>>10)&0xFFF)<<3)==_v: _tgt=_v; break
     if _tgt==_v:
      _hit=i; break
    if _hit is not None:
     _lo=max(0,_hit-60)
     _mg5.append("xref%x lo%x:"%(_tva+4*_hit,_tva+4*_lo)+"".join("%08x"%x for x in _words[_lo:_hit+80]))
    else:
     _mg5.append("xref:none")
   _found+=1; _pos+=1
 del _cd
except Exception as _e: _mg5.append("err:"+repr(_e)[:80])
fields.append(('mg5',' | '.join(_mg5)[:1800] or 'none'))
# run #140: no ADR/ADRP xref to display-scale/main-screen-scale strings
# (run #139). Dump owner sections, neighbouring strings, and search for
# encoded references (image offset / low VA as u32/u64, chained fixups).
_mg6=[]
try:
 import glob as _g6, struct as _st7, bisect as _b6, re as _re6
 _cache=[c for c in sorted(_g6.glob("build/diagnose-pkg/rootfs/System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64*")) if not c.endswith(".symbols")][0]
 _cd=open(_cache,"rb").read()
 _mo,_mc,_io,_ic=_st7.unpack_from("<IIII",_cd,16)
 _maps=[_st7.unpack_from("<QQQII",_cd,_mo+32*i) for i in range(_mc)]
 _imgs=[]
 for i in range(_ic):
  _a,=_st7.unpack_from("<Q",_cd,_io+32*i); _po,=_st7.unpack_from("<I",_cd,_io+32*i+24)
  _e=_cd.find(b"\0",_po); _imgs.append((_a,_cd[_po:_e].decode("utf-8","replace")))
 _imgs.sort()
 def _va6(off):
  for a,sz,fo,_mx,_ip in _maps:
   if fo<=off<fo+sz: return a+(off-fo)
 def _off6(va):
  for a,sz,fo,_mx,_ip in _maps:
   if a<=va<a+sz: return fo+(va-a)
 def _owner6(va):
  i=_b6.bisect_right([a for a,_ in _imgs],va)-1
  return _imgs[i] if i>=0 else (0,"?")
 _pos=_cd.find(b"display-scale\0")
 _v=_va6(_pos); _ob,_op=_owner6(_v)
 _mg6.append("str va=%x off=%x owner=%s"%(_v,_v-_ob,_op.rsplit("/",1)[-1]))
 _win=_cd[_pos-320:_pos+320]
 _strs=[s.decode("utf-8","replace") for s in _re6.findall(rb"[ -~]{4,}",_win)]
 _mg6.append("near:"+"|".join(_strs)[:700])
 _o=_off6(_ob); _nc,_sc=_st7.unpack_from("<II",_cd,_o+16); _pp=_o+32; _secs=[]
 for _ in range(_nc):
  _cmd,_cs=_st7.unpack_from("<II",_cd,_pp)
  if _cmd==0x19:
   _seg=_cd[_pp+8:_pp+24].split(b"\0")[0].decode("utf-8","replace")
   _tva,_tvs,_tfo,_tfs=_st7.unpack_from("<QQQQ",_cd,_pp+24)
   _ns,=_st7.unpack_from("<I",_cd,_pp+64)
   _sp=_pp+72
   for _s in range(_ns):
    _sn=_cd[_sp:_sp+16].split(b"\0")[0].decode("utf-8","replace")
    _sa,_ss=_st7.unpack_from("<QQ",_cd,_sp+32)
    if _sa<=_v<_sa+_ss: _secs.append("%s,%s@%x+%x"%(_seg,_sn,_sa-_ob,_ss))
    _sp+=80
  _pp+=_cs
 _mg6.append("sec:"+"|".join(_secs))
 for _label,_pat in (("u32off",_st7.pack("<I",_v-_ob)),("u64off",_st7.pack("<Q",_v-_ob)),("u32va",_st7.pack("<I",_v&0xFFFFFFFF)),("u64va",_st7.pack("<Q",_v))):
  _hits=[]; _p=0
  while len(_hits)<6:
   _p=_cd.find(_pat,_p)
   if _p<0: break
   _hv=_va6(_p)
   if _hv is not None:
    _hb,_hp=_owner6(_hv)
    _hits.append("%s+%x"%(_hp.rsplit("/",1)[-1],_hv-_hb))
   _p+=1
  _mg6.append("%s:%s"%(_label,",".join(_hits) or "none"))
 del _cd
except Exception as _e: _mg6.append("err:"+repr(_e)[:80])
fields.append(('mg6',' | '.join(_mg6)[:1800] or 'none'))
# run #141: MGIOMFBSupport.c strings confirmed (run #140) but no direct
# xref. List every ADRP in libMobileGestalt __text targeting the
# display-scale cstring page, with following words; also search encoded
# cache-relative references.
_mg7=[]
try:
 import glob as _g7, struct as _st8, bisect as _b7
 _cache=[c for c in sorted(_g7.glob("build/diagnose-pkg/rootfs/System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64*")) if not c.endswith(".symbols")][0]
 _cd=open(_cache,"rb").read()
 _mo,_mc,_io,_ic=_st8.unpack_from("<IIII",_cd,16)
 _maps=[_st8.unpack_from("<QQQII",_cd,_mo+32*i) for i in range(_mc)]
 _imgs=[]
 for i in range(_ic):
  _a,=_st8.unpack_from("<Q",_cd,_io+32*i); _po,=_st8.unpack_from("<I",_cd,_io+32*i+24)
  _e=_cd.find(b"\0",_po); _imgs.append((_a,_cd[_po:_e].decode("utf-8","replace")))
 _imgs.sort()
 def _va7(off):
  for a,sz,fo,_mx,_ip in _maps:
   if fo<=off<fo+sz: return a+(off-fo)
 def _off7(va):
  for a,sz,fo,_mx,_ip in _maps:
   if a<=va<a+sz: return fo+(va-a)
 def _owner7(va):
  i=_b7.bisect_right([a for a,_ in _imgs],va)-1
  return _imgs[i] if i>=0 else (0,"?")
 _pos=_cd.find(b"display-scale\0")
 _v=_va7(_pos); _ob,_op=_owner7(_v)
 _mg7.append("str va=%x page=%x"%(_v,_v&~0xFFF))
 _o=_off7(_ob); _nc,_sc=_st8.unpack_from("<II",_cd,_o+16); _pp=_o+32; _tx=None
 for _ in range(_nc):
  _cmd,_cs=_st8.unpack_from("<II",_cd,_pp)
  if _cmd==0x19 and _cd[_pp+8:_pp+24].split(b"\0")[0]==b"__TEXT":
   _tva,_tvs,_tfo,_tfs=_st8.unpack_from("<QQQQ",_cd,_pp+24); _tx=(_tva,_tfo,_tfs)
  _pp+=_cs
 if _tx:
  _tva,_tfo,_tfs=_tx
  _words=_st8.unpack_from("<%dI"%(_tfs//4),_cd,_tfo)
  _hits=[]
  for i in range(len(_words)):
   w=_words[i]
   if w & 0x9F000000 != 0x90000000: continue
   _imm=(((w>>5)&0x7FFFF)<<2)|((w>>29)&3)
   if _imm & (1<<20): _imm-=1<<21
   _base=((_tva+4*i)&~0xFFF)+(_imm<<12)
   if _base==(_v&~0xFFF):
    _hits.append("%x:r%d:%s"%(_tva+4*i-_ob,w&31,"".join("%08x"%x for x in _words[i:i+8])))
  _mg7.append("adrp_page n=%d "%len(_hits)+" ".join(_hits[:10]))
 for _label,_val in (("cacheoff",_v-0x180000000),("cacheoff2",_v-_maps[0][0])):
  for _fmt,_nm in (("<I","u32"),("<Q","u64")):
   _pat=_st8.pack(_fmt,_val); _hits=[]; _p=0
   while len(_hits)<6:
    _p=_cd.find(_pat,_p)
    if _p<0: break
    _hv=_va7(_p)
    if _hv is not None:
     _hb,_hp=_owner7(_hv); _hits.append("%s+%x"%(_hp.rsplit("/",1)[-1],_hv-_hb))
    _p+=1
   _mg7.append("%s%s=%x:%s"%(_label,_nm,_val,",".join(_hits) or "none"))
 del _cd
except Exception as _e: _mg7.append("err:"+repr(_e)[:80])
fields.append(('mg7',' | '.join(_mg7)[:1800] or 'none'))
# run #142: 41 ADRP hits to the display-scale cstring page (run #141),
# none with ADD imm == string offset. Decode every hit's following
# ADD/LDR target offset to find the string-table base reference.
_mg8=[]
try:
 import glob as _g8, struct as _st9, bisect as _b8
 _cache=[c for c in sorted(_g8.glob("build/diagnose-pkg/rootfs/System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64*")) if not c.endswith(".symbols")][0]
 _cd=open(_cache,"rb").read()
 _mo,_mc,_io,_ic=_st9.unpack_from("<IIII",_cd,16)
 _maps=[_st9.unpack_from("<QQQII",_cd,_mo+32*i) for i in range(_mc)]
 _imgs=[]
 for i in range(_ic):
  _a,=_st9.unpack_from("<Q",_cd,_io+32*i); _po,=_st9.unpack_from("<I",_cd,_io+32*i+24)
  _e=_cd.find(b"\0",_po); _imgs.append((_a,_cd[_po:_e].decode("utf-8","replace")))
 _imgs.sort()
 def _va8(off):
  for a,sz,fo,_mx,_ip in _maps:
   if fo<=off<fo+sz: return a+(off-fo)
 def _off8(va):
  for a,sz,fo,_mx,_ip in _maps:
   if a<=va<a+sz: return fo+(va-a)
 def _owner8(va):
  i=_b8.bisect_right([a for a,_ in _imgs],va)-1
  return _imgs[i] if i>=0 else (0,"?")
 _pos=_cd.find(b"display-scale\0")
 _v=_va8(_pos); _ob,_op=_owner8(_v)
 _mg8.append("str off=%x"%(_v-_ob))
 _o=_off8(_ob); _nc,_sc=_st9.unpack_from("<II",_cd,_o+16); _pp=_o+32; _tx=None
 for _ in range(_nc):
  _cmd,_cs=_st9.unpack_from("<II",_cd,_pp)
  if _cmd==0x19 and _cd[_pp+8:_pp+24].split(b"\0")[0]==b"__TEXT":
   _tva,_tvs,_tfo,_tfs=_st9.unpack_from("<QQQQ",_cd,_pp+24); _tx=(_tva,_tfo,_tfs)
  _pp+=_cs
 if _tx:
  _tva,_tfo,_tfs=_tx
  _words=_st9.unpack_from("<%dI"%(_tfs//4),_cd,_tfo)
  _hits=[]
  for i in range(len(_words)):
   w=_words[i]
   if w & 0x9F000000 != 0x90000000: continue
   _imm=(((w>>5)&0x7FFFF)<<2)|((w>>29)&3)
   if _imm & (1<<20): _imm-=1<<21
   _base=((_tva+4*i)&~0xFFF)+(_imm<<12)
   if _base!=(_v&~0xFFF): continue
   _reg=w&31; _tgts=[]
   for j in range(1,9):
    if i+j>=len(_words): break
    w2=_words[i+j]
    if w2 & 0xFFC00000 == 0x91000000 and ((w2>>5)&31)==_reg:
     _tgts.append("add%x"%(_base+(((w2>>10)&0xFFF)<<(12 if (w2>>22)&3 else 0))-_ob))
    elif w2 & 0xFFC00000 == 0xF9400000 and ((w2>>5)&31)==_reg:
     _tgts.append("ldr%x"%(_base+(((w2>>10)&0xFFF)<<3)-_ob))
   _hits.append("%x:%s"%(_tva+4*i-_ob,",".join(_tgts) or "-"))
  _mg8.append("hits n=%d "%len(_hits)+" ".join(_hits))
 del _cd
except Exception as _e: _mg8.append("err:"+repr(_e)[:80])
fields.append(('mg8',' | '.join(_mg8)[:1800] or 'none'))
# run #179: scale fixed, no swap yet. Capture backboardd/SpringBoard
# tail lines and assertion lines.
_mg9=[]
try:
 _b=[_l.strip()[:120] for _l in lines if "backboardd" in _l or "SpringBoard" in _l]
 _mg9.append("bbtail:"+" | ".join(_b[-14:]))
 _a=[_l.strip()[:140] for _l in lines if "ssertion" in _l or "Unimplemented" in _l]
 _mg9.append("assert:"+" | ".join(_a[:10]))
except Exception as _e: _mg9.append("err:"+repr(_e)[:120])
fields.append(('mg9',' | '.join(_mg9)[:3000] or 'none'))
# run #75: 4KB cap cut ev/frimg in #74. Emit frimg/exc/pre123 first, drop verbose sigctx/frames.
# run #181: minimal DIAG. MG scale direct, swap counts, crashes, not-found.
try:
 import plistlib as _pl, struct as _st, zlib as _zl
 from collections import Counter as _C
 _mgp="build/diagnose/overlay/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches/com.apple.MobileGestalt.plist"
 _ce=_pl.load(open(_mgp,"rb")).get("CacheExtra",{}) if os.path.exists(_mgp) else {}
 _raw=_ce.get("oBbtJ8x+s1q0OkaiocPuog",b"")
 _mgs=("w=%d,h=%d,p=%d,sc=%.1f,rot=%.1f,cls=%d"%_st.unpack("<iiiffi",_raw)) if len(_raw)==24 else "len=%d"%len(_raw)
 _art=_ce.get("oPeik/9e8lQWMszEjbPzng",{}).get("ArtworkDeviceScaleFactor","?")
 fields.append(("mg_ok","%s_art=%s"%(_mgs,_art)))
 _lp="build/diagnose/png/last.png"; _nb="nopng"
 if os.path.exists(_lp):
  _d=open(_lp,"rb").read(); _p=8; _idat=b""; _w=_h=_ct=0
  while _p<len(_d):
   _ln,_tp=_st.unpack(">I4s",_d[_p:_p+8]); _ch=_d[_p+8:_p+8+_ln]
   if _tp==b"IHDR": _w,_h,_,_ct=_st.unpack(">IIBB",_ch[:10])
   elif _tp==b"IDAT": _idat+=_ch
   _p+=12+_ln
  _px=_zl.decompress(_idat); _bpp=4 if _ct==6 else 3; _stride=_w*_bpp+1
  _cnt=sum(1 for _y in range(0,_h,8) for _x in range(0,_w,8) if _px[_y*_stride+1+_x*_bpp:_y*_stride+1+_x*_bpp+3]!=b"\0\0\0")
  _nb="%d/%d"%(_cnt,(_h//8)*(_w//8))
 fields.append(("nonblack",_nb))
 def _png_nb(_path):
  try:
   _d=open(_path,"rb").read(); _p=8; _idat=b""; _w=_h=_ct=0; _bd=8
   while _p<len(_d):
    _ln,_tp=_st.unpack(">I4s",_d[_p:_p+8]); _ch=_d[_p+8:_p+8+_ln]
    if _tp==b"IHDR": _w,_h,_bd,_ct=_st.unpack(">IIBB",_ch[:10])
    elif _tp==b"IDAT": _idat+=_ch
    _p+=12+_ln
   if _bd!=8 or _ct not in (2,6): return -1
   _bpp=4 if _ct==6 else 3; _raw=_zl.decompress(_idat); _stride=_w*_bpp
   _prev=bytearray(_stride); _cnt=0; _o=0
   for _y in range(_h):
    _ft=_raw[_o]; _row=bytearray(_raw[_o+1:_o+1+_stride]); _o+=1+_stride
    if _ft==1:
     for _i in range(_bpp,_stride): _row[_i]=(_row[_i]+_row[_i-_bpp])&255
    elif _ft==2:
     for _i in range(_stride): _row[_i]=(_row[_i]+_prev[_i])&255
    elif _ft==3:
     for _i in range(_stride): _row[_i]=(_row[_i]+(((_row[_i-_bpp] if _i>=_bpp else 0)+_prev[_i])//2))&255
    elif _ft==4:
     for _i in range(_stride):
      _a=_row[_i-_bpp] if _i>=_bpp else 0; _b=_prev[_i]; _c=_prev[_i-_bpp] if _i>=_bpp else 0
      _pp=_a+_b-_c; _pa,_pb,_pc=abs(_pp-_a),abs(_pp-_b),abs(_pp-_c)
      _row[_i]=(_row[_i]+(_a if _pa<=_pb and _pa<=_pc else _b if _pb<=_pc else _c))&255
    if _y%8==0:
     for _x in range(0,_w,8):
      if _row[_x*_bpp:_x*_bpp+3]!=b"\0\0\0": _cnt+=1
    _prev=_row
   return _cnt
  except Exception:
   return -1
 _pngs=sorted(os.listdir("build/diagnose/png")) if os.path.isdir("build/diagnose/png") else []
 _cand=[_f for _f in _pngs if _f.endswith(".png") and not _f.startswith("frame-")]
 _cand+=sorted([_f for _f in _pngs if _f.startswith("frame-")],key=lambda _f:os.path.getsize("build/diagnose/png/"+_f))[-24:]
 _scored=[(_png_nb("build/diagnose/png/"+_f),_f) for _f in _cand]
 _scored=[_s for _s in _scored if _s[0]>=0]
 _best=max(_scored) if _scored else (-1,"none")
 _w=[_s for _s in _scored if _s[1].startswith("w") and _s[0]>1000]
 if _w: _best=sorted(_w,key=lambda _s:_s[1])[-1]
 fields.append(("pngbest","%s:%d"%(_best[1],_best[0])))
 fields.append(("pngall",",".join("%s:%d"%(_f,_c) for _c,_f in sorted(_scored)[-8:]) or "none"))
 _sels=_C(re.findall(r"\[gfx\] AppleCLCD sel (\d+)",log))
 fields.append(("clcd_sel",",".join("%s:%d"%kv for kv in _sels.most_common(12)) or "none"))
 _sw=[_l.strip()[:150] for _l in lines if "[gfx] swap#" in _l][:6] or [_l.strip()[:120] for _l in lines if "[gfx] swap block" in _l or "first frame" in _l][:2]
 fields.append(("swap"," | ".join(_sw) or "none"))
 _cr=[]
 for _i,_l in enumerate(lines):
  if "[sig]" in _l and "terminated by signal" in _l:
   _rsn=[_x.strip()[:140] for _x in lines[max(0,_i-30):_i] if "reason" in _x.lower() or "Terminating" in _x][-1:]
   _cr.append(_l.strip()[:70]+" "+(_rsn[0] if _rsn else ""))
 fields.append(("crashes"," || ".join(_cr[:4]) or "none"))
 _nf=_C(re.findall(r'get_property[^\n]*\(([^,]+, "[^"]+")\) -> not found',log))
 fields.append(("iokit_nf",",".join("%s:%d"%kv for kv in _nf.most_common(8)) or "none"))
 fields.append(("autostub",cnt(r"auto-stub")))
 _sbx=_C(re.findall(r'__mac_syscall\("Sandbox", (\d+),[^)]*\) -> (ok|ENOSYS)',log))
 fields.append(("sbx",",".join("%s%s:%d"%(k[0],k[1],v) for k,v in sorted(_sbx.items())) or "none"))
 fields.append(("cmgr_neg1",cnt(r"setSandboxContainerMappingForUser.*: -1")))
except Exception as _e:
 fields.append(("mg_ok","err:"+repr(_e)[:100]))
try:
 _mgf=[]
 for _r,_ds,_fs in os.walk("build/diagnose/overlay"):
  for _f in _fs:
   if "MobileGestalt" in _f or _f.endswith(".csstore"): _mgf.append(os.path.join(_r,_f)[-90:])
 fields.append(("mgfiles"," | ".join(_mgf[:4]) or "none"))
 _a=[_l.strip()[:150] for _l in lines if "assertion failed" in _l.lower() or "unimplemented" in _l.lower()]
 fields.append(("assertctx"," | ".join(_a[:6]) or "none"))
 _ld=[_l.strip()[:220] for _l in lines if any(_k in _l for _k in ("assertion failed","guest reboot","shutdown","halt","power","exit status","exited"))]
 _fud=[re.sub(r"\s+","_",_l.strip())[:420] for _l in lines if any(_k in _l for _k in ("mach_msg send","[bootstrap]","posix_spawn","[fudsend","[ipc] destroy","[xpc-lookup]","[fudxpc]","[syslog 113]","[fudkrpc]","[kq-wl]","[kq-id]","[fudwl]","spawn port action","[special]","invalid dest","invalid reply")) and "Preferences/Logging" not in _l]
 _fud=[_l for _l in _fud if 'fud' in _l or 'special' in _l or 'spawn_port' in _l][-26:]
 try:
  _dc=sorted(os.listdir("build/diagnose-pkg/rootfs/System/Library/Caches/com.apple.dyld"))
 except Exception as _e:
  _dc=["err:"+repr(_e)[:60]]
 fields.append(("dycache",",".join(_dc)[:300]))
 try:
  import glob as _g, plistlib as _pl
  _fp=[]
  for _f in _g.glob("build/diagnose-pkg/rootfs/System/Library/LaunchDaemons/*.plist"):
   if "fud" in _f.lower() or "accessory" in _f.lower():
    try: _fp.append(_f.split("/")[-1]+":"+repr(_pl.load(open(_f,"rb")))[:500])
    except Exception as _e: _fp.append(_f+":err"+repr(_e)[:60])
  fields.append(("fudplist"," | ".join(_fp)[:900] or "none"))
 except Exception as _e:
  fields.append(("fudplist","err:"+repr(_e)[:80]))
 try:
  _bundles=sorted(os.listdir("build/diagnose-pkg/rootfs/System/Library/AccessoryUpdaterBundles"))
 except Exception as _e:
  _bundles=["err:"+repr(_e)[:60]]
 fields.append(("fudbundles",",".join(_bundles)[:300]))
 _spawn=[re.sub(r"\s+","_",_l.strip())[:420] for _l in lines if ("special4=" in _l or "spawn port action" in _l) and ("fud" in _l or "xpcproxy" in _l or "launchd" in _l)]
 fields.append(("fudspawn"," | ".join(_spawn[-14:]) or "none"))
 fields.append(("fudctx"," | ".join(_fud[-14:]) or "none"))
 _fw=[re.sub(r"\s+","_",_l.strip())[:200] for _l in lines if "113/t" in _l and any(_k in _l for _k in ("kevent","iokit","notify","matching","timer","dispatch","xpc","bootstrap","IOService","get_matching","service_open"))]
 fields.append(("fudwait"," | ".join(_fw[-12:]) or "none"))
 _ft=_C(re.findall(r"\[mach\] t\d+ trap (-\d+)",log))
 fields.append(("fudtraps",",".join("%s:%d"%kv for kv in _ft.most_common(20)) or "none"))
 try:
  _fb=open("build/diagnose-pkg/rootfs/System/Library/PrivateFrameworks/MobileAccessoryUpdater.framework/Support/fud","rb").read()
  _fs=[_s.decode() for _s in re.findall(rb"[ -~]{6,}",_fb) if any(_k in _s for _k in (b"com.apple",b"/private",b"/var",b"early",b"IOKit",b"Accessory",b"plugin",b"Plugin"))]
  fields.append(("fudstr"," | ".join(_fs[70:110]) or "none"))
 except Exception as _e:
  fields.append(("fudstr","err:"+repr(_e)[:80]))
 fields.append(("ldctx"," | ".join(_ld[-8:]) or "none"))
 _b=[_l.strip()[:110] for _l in lines if "backboardd" in _l or "SpringBoard" in _l]
 fields.append(("bbtail"," | ".join(_b[-8:]) or "none"))
 _ag=[_l.strip()[:110] for _l in lines if "AGXAccelerator" in _l or "IOAcceleratorES" in _l]
 fields.append(("agxev"," | ".join(_ag[:6]) or "none"))
except Exception as _e:
 fields.append(("assertctx","err:"+repr(_e)[:80]))
try:
 _idx=[_i for _i,_l in enumerate(lines) if "UNIMPLEMENTED" in _l.upper()]
 _ctx=[]
 for _i in _idx[:1]:
  _ctx=[_l.strip()[:130] for _l in lines[max(0,_i-6):_i+6] if "Preferences/Logging" not in _l]
 _un=sorted(set(_l.strip()[:110] for _l in lines if "UNIMPLEMENTED" in _l.upper()))
 fields.append(("unimplctx",("n=%d "%len(_idx))+(" | ".join(_un[:4]) or "none")+" || "+(" | ".join(_ctx)[:400] or "none")))
except Exception as _e:
 fields.append(("unimplctx","err:"+repr(_e)[:80]))
try:
 _ex=open("build/diagnose/exit.txt").read().strip()
except Exception: _ex="?"
fields.append(("host_exit",_ex))
_hi=[_i for _i,_l in enumerate(lines) if "[host] fatal" in _l]
fields.append(("hostbt"," | ".join(_l.strip()[:220] for _l in lines[_hi[0]+1:_hi[0]+15]) if _hi else "none"))
fields.append(("boottail"," | ".join(_l.strip()[:130] for _l in lines[-6:]) or "none"))
fields.append(("sysctx"," | ".join(_l.strip()[:120] for _l in lines if ("[bsd]" in _l or "[mach]" in _l or "[trap]" in _l))[-3200:] or "none"))
fields.append(("memctx"," | ".join(_l.strip()[:200] for _l in lines if _l.startswith("[mem]"))[:3000] or "none"))
fields.append(("boothead"," | ".join(_l.strip()[:110] for _l in lines[:45]) if len(lines)<300 else "big"))
try:
 _si=[_i for _i,_l in enumerate(lines) if "SBApplicationInfo" in _l]
 _sc=[_l.strip()[:220] for _l in lines[_si[0]:_si[0]+3]]+[_l.strip()[:160] for _l in lines[max(0,_si[0]-200):_si[0]] if "stderr 122" in _l][-6:] if _si else [_l.strip()[:120] for _l in lines if ("SpringBoard" in _l or "stderr 122" in _l) and ("special_reply" in _l or "stderr" in _l)][-6:]
 fields.append(("sbctx"," | ".join(_sc) or "none"))
 _ms=[_l.strip()[:120] for _l in lines if "mediaserverd" in _l and ("signal" in _l or "exception" in _l.lower() or "assert" in _l.lower() or "abort" in _l.lower() or "crash" in _l.lower() or "stderr" in _l)]
 fields.append(("msctx"," | ".join(_ms[-2:]) or "none"))
 _cv=[_l.strip()[:120] for _l in lines if "CoreVideo" in _l or "CVPixelBuffer" in _l or "CVDisplayLink" in _l]
 fields.append(("cvctx","n=%d "%len(_cv)+(" | ".join(_cv[-4:]) or "none")))
 _sf=[_l.strip() for _l in lines if "[gfx] IOSurface create" in _l and "create r=" not in _l]
 import collections as _c3, re as _r3
 _sd=_c3.Counter(); _sw=_c3.Counter()
 for _l in _sf:
  _m=_r3.search(r"create id=(\d+) (\d+x\d+).*who=(\S+)",_l)
  if _m: _sd[_m.group(2)]+=1; _sw[_m.group(3).rsplit(".",1)[0]]+=1
 fields.append(("surfctx","n=%d dims=%s who=%s last=%s"%(len(_sf),",".join("%s:%d"%kv for kv in _sd.most_common(6)),",".join("%s:%d"%kv for kv in _sw.most_common(6))," | ".join(x[:150] for x in _sf[-3:]) or "none")))
 _xi=[_i for _i,_l in enumerate(lines) if "XPC connection interrupted" in _l]
 _xc=_c3.Counter()
 for _i in _xi:
  _m=_r3.search(r"\[stderr (\d+)\] \S+ (\S+)\[",lines[_i]); _xc[_m.group(2) if _m else "?"]+=1
 _xctx=[]
 for _i in _xi[-3:]:
  _pid=_r3.search(r"\[stderr (\d+)\]",lines[_i])
  _prev=[_l.strip()[:130] for _l in lines[max(0,_i-300):_i] if _pid and ("[stderr %s]"%_pid.group(1)) in _l]
  _xctx.append((_prev[-1]+" >> " if _prev else "")+lines[_i].strip()[:130])
 fields.append(("xpcint","n=%d %s %s"%(len(_xi),",".join("%s:%d"%kv for kv in _xc.most_common(6))," | ".join(_xctx) or "none")))
 import re as _re, collections as _col
 _cls=_col.Counter()
 for _l in lines:
  if "mediaserverd" in _l and "get_matching_service" in _l:
   _m=_re.search(r"IOProviderClass</key><string>([^<]+)",_l)
   if _m: _cls[_m.group(1)+("0" if "-> 0" in _l else "+")]+=1
 fields.append(("mscls",",".join("%s:%d"%(k,v) for k,v in sorted(_cls.items()))[:700] or "none"))
 _op=sorted(set(_l.strip()[:140] for _l in lines if "service_open_extended" in _l and "mediaserverd" in _l))
 fields.append(("msopen","n=%d "%len(_op)+(" | ".join(_op[:6]) or "none")))
 _esc=_col.Counter()
 for _l in lines:
  if "IOAcceleratorES" in _l and ("get_matching" in _l or "service_open" in _l):
   _m=_re.search(r"pid\d+ (\S+)",_l); _esc[(_m.group(1).rsplit("/",1)[-1] if _m else "?")+("open" if "service_open" in _l else "match")]+=1
 fields.append(("eswho",",".join("%s:%d"%(k,v) for k,v in sorted(_esc.items()))[:400] or "none"))
 _es=[_l.strip()[:150] for _l in lines if "[accel-es]" in _l]
 fields.append(("esctx","n=%d "%len(_es)+(" | ".join(_es[:6]) or "none")))
 _ff=sorted(set(_l.strip()[:160] for _l in lines if any(x in _l for x in ("Wallpaper","wallpaper",".aif",".caf",".m4a","AVAudio")) and "Preferences/Logging" not in _l))
 fields.append(("figfile","n=%d "%len(_ff)+(" | ".join(_ff[:5]) or "none")))
 _bio=sorted(set(_l.strip()[:150] for _l in lines if "biometric" in _l.lower() and "Preferences/Logging" not in _l))
 _flt=[]
 for _i,_l in enumerate(lines):
  if "guest fault" in _l or "[cpu64] exception" in _l or "[cpu] exception" in _l or "interpreter fallback" in _l:
   _flt.append(_l.strip()[:220])
   for _j in range(_i+1,min(_i+4,len(lines))):
    if "[regs64]" in lines[_j] or "[frames64]" in lines[_j]: _flt.append(lines[_j].strip()[:500])
 fields.append(("faultctx","n=%d "%len(_flt)+(" | ".join(_flt[-6:])[:1600] or "none")))
 fields.append(("bioctx","n=%d "%len(_bio)+(" | ".join(_bio[:5]) or "none")))
 _rn=[_l.strip()[:120] for _l in lines if "[dump]" in _l and " running " in _l]
 fields.append(("runctx","n=%d "%len(_rn)+(" | ".join(_rn[:6]) or "none")))
 _sb=[_l.strip()[:150] for _l in lines if ("[122]" in _l or "stderr 122" in _l) and "Preferences/Logging" not in _l]
 fields.append(("sbtail"," | ".join(_sb[-8:]) or "none"))
except Exception as _e:
 fields.append(("sbctx","err:"+repr(_e)[:80]))
try:
 _ls=[_l.strip()[:120] for _l in lines if ("lsd" in _l or "installd" in _l) and "[krpc]" not in _l and "posix_spawn" not in _l and ("[vfs]" not in _l or "Applications" in _l or "CoreServices" in _l or "AppPlaceholders" in _l)]
 fields.append(("lsctx"," | ".join(_ls[-8:]) or "none"))
except Exception as _e:
 fields.append(("lsctx","err:"+repr(_e)[:80]))
try:
 import glob as _gl2, re as _re2
 _cs=_gl2.glob("build/diagnose/overlay/**/com.apple.LaunchServices-*.csstore",recursive=True)
 _cnt=0
 for _f in _cs:
  _cnt+=len(set(_re2.findall(rb"com\.apple\.[A-Za-z0-9_.-]+",open(_f,"rb").read())))
 fields.append(("csapps",str(_cnt)))
 _blob=b"".join(open(_f,"rb").read() for _f in _cs)
 fields.append(("csstr",",".join(k for k in ["/Applications/","CoreServices","SpringBoard","Setup.app","com.apple.springboard","/System/Library"] if k.encode() in _blob) or "none"))
 fields.append(("csid",",".join(k for k in ["com.apple.Preferences","com.apple.mobilesafari","com.apple.mobilephone","com.apple.MobileSMS","com.apple.springboard","com.apple.setupapp","com.apple.calculator"] if k.encode() in _blob) or "none"))
 _mig=_gl2.glob("build/diagnose/overlay/**/*[Mm]igration*",recursive=True)
 fields.append(("migfiles"," | ".join(_mig[:6]) or "none"))
except Exception as _e:
 fields.append(("csapps","err:"+repr(_e)[:80]))
try:
 import glob as _gl3
 _mi=_gl3.glob("build/diagnose/overlay/**/mobile_installation*.log*",recursive=True)
 _tail=[]
 for _f in _mi[:2]:
  _ls2=open(_f,errors="replace").read().splitlines()
  _key=[x for x in _ls2 if any(k in x for k in ("Scanned","Enumerate","complete","MCM","Gather","Partial"))]
  _tail.append(_f.split("overlay/")[-1]+":"+str(len(_ls2)))
  _tail+=_key[-5:]
 fields.append(("milog"," | ".join(x.strip()[:110] for x in _tail) or "none"))
except Exception as _e:
 fields.append(("milog","err:"+repr(_e)[:80]))
try:
 _m=re.search(r"time limit after ([0-9.]+) s wall, ([0-9.]+) s cpu \((\d+)%[^,]*, (\d+) frames[^,]*, (\d+) tasks, (\d+) threads",log)
 fields.append(("stall",("wall=%s,cpu=%s,pct=%s,tasks=%s,threads=%s"%(_m.group(1),_m.group(2),_m.group(3),_m.group(5),_m.group(6))) if _m else "none"))
except Exception as _e:
 fields.append(("stall","err"))
def _short(_l):
 # basename the exe path after "pid N" / in topcpu so kqstate port/headid/sender fit
 _l=re.sub(r"(pid \d+ )/[\w./-]+/([\w.-]+)",r"\1\2",_l.strip())
 _l=re.sub(r"(pid=\d+ )/[\w./-]+/([\w.-]+)",r"\1\2",_l)
 _l=re.sub(r"(rcv pset\(\d+\):(?:\s+\S+\s+q=\d+){1,3}).*",r"\1 ...",_l)
 return _l[:240]
try:
 _tc=[]
 for _i,_l in enumerate(lines):
  if "[topcpu]" in _l:
   _tc.append(_short(_l))
   if _i+1<len(lines) and "[frames64]" in lines[_i+1]: _tc.append(lines[_i+1].strip()[:240])
 fields.append(("topcpu"," | ".join(_tc)[:900] or "none"))
except Exception:
 fields.append(("topcpu","err"))
try:
 _tk=[_l.strip()[:500] for _l in lines if "[taskcpu]" in _l]
 fields.append(("taskcpu",_tk[-1].split("[taskcpu]",1)[-1].strip()[:500] if _tk else "none"))
except Exception:
 fields.append(("taskcpu","err"))
try:
 _blk={}; _cur=None; _pid={}; _skipfr=False
 for _l in lines:
  if _l.startswith("[dump] pid"):
   # mediaserverd/notifyd: keep the LATEST incarnation, others first
   _cur=next((k for k in ("backboardd","mobileassetd","SpringBoard","notifyd","mediaserverd","Setup") if ((" "+k+" (") in _l or ("/"+k+" (") in _l or ("/"+k+".app/") in _l) and (k in ("notifyd","mediaserverd","Setup") or k not in _blk)),None)
   _skipfr=False
   if _cur:
    _blk[_cur]=[_short(_l)]
    _m=re.search(r"pid (\d+)",_l); _pid[_cur]=_m.group(1) if _m else ""
  elif _cur and (_l.startswith("[dump]") or _l.startswith("[frames64]") or "[wqstate]" in _l or "[kqstate]" in _l):
   if "workq_kernreturn 368" in _l: _skipfr=True; continue
   if _skipfr and _l.startswith("[frames64]"): _skipfr=False; continue
   _skipfr=False
   _blk[_cur].append(_short(_l))
 for _k in ("backboardd","mobileassetd","SpringBoard","notifyd","mediaserverd","Setup"):
  for _l in lines:
   if _k in _l and ("[wqstate]" in _l or "[kqstate]" in _l) and (not _pid.get(_k) or ("pid "+_pid[_k]+" ") in _l) and _short(_l) not in _blk.get(_k,[]):
    _blk.setdefault(_k,[]).append(_short(_l))
 def _ordblk(_b):
  # head, wq/kq state, then servicer (stids=) threads + their frames, then rest
  _st=set()
  for _x in _b:
   _m=re.search(r"stids=([^ ]+)",_x)
   if _m: _st.update(re.findall(r"t(\d+):",_m.group(1)))
  _head=_b[:1]+[_x for _x in _b[1:] if "[wqstate]" in _x or "[kqstate]" in _x]
  _rest=[_x for _x in _b[1:] if "[wqstate]" not in _x and "[kqstate]" not in _x]
  _svc=[]; _oth=[]; _take=False
  for _x in _rest:
   _m=re.search(r"\[dump\]\s+t(\d+)\b",_x)
   if _m: _take=_m.group(1) in _st
   (_svc if _take else _oth).append(_x)
   if "[frames64]" in _x: _take=False
  return _head+_svc+_oth
 _ma=_ordblk(_blk.get("mobileassetd",[]))+[_l.strip()[:200] for _l in lines if _pid.get("mobileassetd") and ("[stderr "+_pid["mobileassetd"]+"]") in _l][-5:]
 fields.append(("bbdump"," | ".join(_ordblk(_blk.get("backboardd",[])))[:2000] or "none"))
 fields.append(("madump"," | ".join(_ma)[:1200] or "none"))
 fields.append(("sbdump"," | ".join(_ordblk(_blk.get("SpringBoard",[])))[:2000] or "none"))
 fields.append(("sudump"," | ".join(_ordblk(_blk.get("Setup",[])))[:2400] or "none"))
 _mesa=[_l.strip()[:160] for _l in lines if "[mesa]" in _l]
 _grow=sum(1 for _l in lines if "Failed to grow buffer" in _l)
 fields.append(("mesactx",("grow=%d n=%d "%(_grow,len(_mesa))+" | ".join(_mesa[:24]))[:2200] or "none"))
 fields.append(("ntdump"," | ".join(_ordblk(_blk.get("notifyd",[])))[:1200] or "none"))
 _ms=_ordblk(_blk.get("mediaserverd",[]))
 _ms+=[_l.strip()[:200] for _l in lines if "[proc] pid 117" in _l][-6:]
 fields.append(("msdump"," | ".join(_ms)[:1200] or "none"))
except Exception:
 fields.append(("bbdump","err")); fields.append(("madump","err")); fields.append(("sbdump","err")); fields.append(("sudump","err")); fields.append(("ntdump","err")); fields.append(("msdump","err"))
try:
 _xs=sorted([_l.strip()[:260] for _l in lines if "[mach-spin]" in _l or "[ulock-spin]" in _l or "[sys-spin]" in _l],key=lambda _l:0 if "SpringBoard" in _l else 1)+[_l.strip()[:90] for _l in lines if "[xpc-lookup]" in _l and not _l.split()[1] in ("123","124")][:60]+[_l.strip()[:90] for _l in lines if "[xpc-lookup]" in _l and any(k in _l for k in ("CARender","backboard","springboard","display","frontboard","FrontBoard"))][:20]+[_l.strip()[:200] for _l in lines if "[madvise]" in _l and "n=1 " not in _l][-8:]+[_l.strip()[:260] for _l in lines if "[xpc-spin]" in _l or "[xpc-spin-rep]" in _l]
 fields.append(("xpcspin"," | ".join(_xs)[:800] or "none"))
except Exception:
 fields.append(("xpcspin","err"))
try:
 _ui=[_l.strip()[:120] for _l in lines if "[uimsg]" in _l]
 def _uik(_l):
  _m=re.search(r" n=(\d+)",_l)
  return (0 if " Setup ->" in _l else 1,-(int(_m.group(1)) if _m else 0))
 _ui=sorted(_ui,key=_uik)
 fields.append(("uimsg"," | ".join(_ui)[:1200] or "none"))
 _hc={}
 for _l in _ui:
  _m=re.search(r"\[uimsg\] \d+ (\S+) -> \d+ (\S+) .* n=(\d+)",_l)
  if _m: _hc[(_m.group(1),_m.group(2))]=_hc.get((_m.group(1),_m.group(2)),0)+int(_m.group(3))
 fields.append(("hidipc","bb->SB=%d bb->Setup=%d SB->bb=%d Setup->bb=%d"%(_hc.get(("backboardd","SpringBoard"),0),_hc.get(("backboardd","Setup"),0),_hc.get(("SpringBoard","backboardd"),0),_hc.get(("Setup","backboardd"),0))))
 _tc=[_l.strip()[:160] for _l in lines if "[touch]" in _l][:8]+[_l.strip()[:160] for _l in lines if "id=40400" in _l][-6:]+[_l.strip()[:160] for _l in lines if "[vsync] client armed" in _l or "[vsync] notify port" in _l][-6:]
 fields.append(("touchctx"," | ".join(_tc)[:1600] or "none"))
 _gl=[_l.strip()[:160] for _l in lines if "[gles]" in _l or "[glesload]" in _l or "[eaglinit]" in _l or "[accel-es]" in _l or "SWContext" in _l]
 _wf=[_l.strip()[:120] for _l in lines if "[wifi]" in _l][:3]
 fields.append(("wifictx"," | ".join(_wf) or "none"))
 _gh={}
 for _l in _gl:
  _m=re.search(r"\[accel-es\] pid=(\d+) .* type=(\d+) sel=(\d+)",_l)
  if _m: _k="t"+_m.group(2)+"s"+_m.group(3)
  elif "[glesload]" in _l: _k="[glesload]"
  elif "[eaglinit]" in _l: _k=_l.split("] ",1)[-1][:36]
  else: _k=_l[:48]
  _gh[_k]=_gh.get(_k,0)+1
 _gn=sum(1 for _l in lines if "[gles]" in _l)
 _glerr=[_l.strip()[:220] for _l in lines if "[gles]" in _l and any(x in _l for x in ("failed","REFUSED","UNHANDLED","raised GL error","src:","TRACK-MISMATCH"))]
 _glonly=[_l.strip()[:140] for _l in lines if "[gles]" in _l]
 _glshow=_glerr[:8] if _glerr else _glonly[:4]
 fields.append(("glesctx","gles=%d n=%d hist=%s "%(_gn,len(_gl),_gh)+" | ".join(_glshow)[:1200]))
 _dy=[_l.strip() for _l in lines if "[dyld]" in _l]
 _dc={}
 for _l in _dy:
  _m=re.search(r"\[dyld\] (\w+) \d+ (\S+) (\S+) -> .* = (-?\d+)",_l)
  _k=(_m.group(1),_m.group(2).split("/")[-1],_m.group(3).split("/")[-1],_m.group(4)) if _m else ("other",_l[:60],"")
  _dc[_k]=_dc.get(_k,0)+1
 _mig=sum(1 for _l in lines if "migrationpluginwrapper" in _l)
 _migw=[_l.strip()[:120] for _l in lines if "migrationpluginwrapper" in _l][:2]
 _migl=[_l.strip()[:160] for _l in lines if "[mig]" in _l][:10]
 _migipc=[_l.strip()[:180] for _l in lines if "[mig-ipc]" in _l][:12]
 _migpl="none"
 try:
  import plistlib as _plm
  _mp="build/diagnose/overlay/private/var/mobile/Library/Preferences/com.apple.migration.plist"
  if os.path.exists(_mp): _migpl=str(_plm.load(open(_mp,"rb")))[:180]
 except Exception as _em:
  _migpl="err:"+str(_em)[:80]
 _budd_c=sum(1 for _l in lines if "Dealloc without invalidate" in _l or ("budd" in _l and "SIG" in _l))
 _sh_c=sum(1 for _l in lines if "sharingd" in _l and ("exit" in _l or "SIG" in _l or "exec" in _l))
 _ct=[_l.strip()[:90] for _l in lines if "cacheType" in _l or "overridableDylib" in _l][:2]
 _gldy=[_l.replace("/Users/runner/work/ClassicTouch/ClassicTouch/build/diagnose/","/").replace("/Users/runner/work/ClassicTouch/ClassicTouch/build/diagnose-pkg/","/") for _l in _dy if any(_x in _l for _x in ("backboardd","SpringBoard","Setup.app")) and "open " in _l]
 fields.append(("dyldctx","mig=%d budd_c=%d sh=%d migpl=%s migipc=%s migopen=%s ct=%s total=%d GL=%s"%(_mig,_budd_c,_sh_c,_migpl," | ".join(_migipc) or "none"," | ".join(_migl) or "none"," | ".join(_ct) or "none",len(_dy)," | ".join(_l[:140] for _l in _gldy[:4])[:500])))
except Exception:
 fields.append(("uimsg","err"))
try:
 _cl=[_l.strip()[:120] for _l in lines if "AppleCLCD sel 22 " in _l or "AppleCLCD sel 33 " in _l]+[_l.strip()[:170] for _l in lines if "AppleCLCD sel" in _l]
 _be=[_l.strip()[:120] for _l in lines if "[stderr" in _l and ("backboardd[" in _l or "Setup[" in _l)]
 fields.append(("clcdwho"," | ".join(_be[-8:]+_cl[:6])[:1400] or "none"))
except Exception:
 fields.append(("clcdwho","err"))
try:
 _pc=[_short(_l) for _l in lines if "[proc]" in _l and re.search(r"CommCenter|tccd|passd|fmfd|AccessibilityUIServer|mediaserverd",_l)]
 fields.append(("procchk"," | ".join(_pc[-10:])[:800] or "none"))
except Exception:
 fields.append(("procchk","err"))
try:
 _nd=[_l.strip()[:200] for _l in lines if "[ndring]" in _l]
 _ndbad=any("notifyd" in _l and "[kqstate]" in _l and re.search(r"\bq=[1-9]",_l) for _l in lines)
 _n0=[_i for _i,_l in enumerate(_nd) if " nch=0" in _l and "op=0x100" in _l]
 if _n0:
  _i=_n0[0]; _win=" | ".join(_nd[max(0,_i-16):_i+16])
  fields.append(("ndring","nch0@%d/%d "%(_i,len(_nd))+_win[:1500]+" .. "+_win[-1400:]))
 else:
  fields.append(("ndring",(" | ".join(_nd[-48:])[-3000:] if _ndbad else " | ".join(_nd[-2:])[:250]) or "none"))
except Exception:
 fields.append(("ndring","err"))
try:
 _wl=[_short(_l) for _l in lines if "[wlsync-spin]" in _l]
 fields.append(("wlspin"," | ".join(_wl)[:1000] or "none"))
except Exception:
 fields.append(("wlspin","err"))
try:
 _pm={}
 for _l in lines:
  _m=re.search(r"\[dump\] pid (\d+) (\S+)",_l) or re.search(r"\[proc\] pid (\d+) \((\S+)\)",_l)
  if _m: _pm[_m.group(1)]=_m.group(2).rstrip("/").split("/")[-1]
 _snd=[]
 for _l in lines:
  if "[kqstate]" in _l:
   _q=re.search(r"\bq=(\d+)",_l); _s=re.search(r"sender=(\d+)",_l)
   if _q and int(_q.group(1))>0 and _s and _s.group(1) not in _snd: _snd.append(_s.group(1))
 fields.append(("pidmap",",".join("%s=%s"%(s,_pm.get(s,"?")) for s in _snd)[:400] or "none"))
except Exception:
 fields.append(("pidmap","err"))
try:
 _rc=[]; _own=""
 for _i,_l in enumerate(lines):
  if _l.startswith("[dump] pid"): _own=_l.strip()[:70]
  elif "[dump]" in _l and " running pc~" in _l:
   _rc.append(_own+" "+_l.strip()[:130])
   if _i+1<len(lines) and "[frames64]" in lines[_i+1]: _rc.append(lines[_i+1].strip()[:130])
 fields.append(("runthr"," | ".join(_rc)[:1200] or "none"))
except Exception:
 fields.append(("runthr","err"))
try:
 import glob as _gl4
 _w=[]; _ec=0; _cnt=[]; _filt="none"
 for _f in _gl4.glob("build/diagnose/overlay/**/mobile_installation.log*",recursive=True):
  _all=open(_f,errors="replace").read().splitlines()
  _w+=[x.strip()[:260] for x in _all if "<warn>" in x]
  _ec=sum(1 for x in _all if "<err>" in x)
  _cnt=[x.strip()[:260] for x in _all if any(k in x for k in ("Enumerate installed","complete for","Returning","Already have entry","Can't figure"))]
  _filt="already=%d cant=%d validate=%d code13=%d"%(sum("Already have entry" in x for x in _all),sum("figure out dict" in x for x in _all),sum("Failed to validate" in x for x in _all),sum("Code=13" in x for x in _all))
 _errp=[]
 for _x in (_all if "_all" in dir() else []):
  if "<err>" in _x:
   _errp.append(_x.split("]: ")[-1][:70])
 fields.append(("miwarn","errs=%d "%_ec+(" | ".join(_w[:2]) or "nowarn")+" || "+" ; ".join(_errp[:8])))
 fields.append(("micnt",_filt+" | "+(" | ".join(_cnt[-3:]) or "none")))
except Exception as _e:
 fields.append(("miwarn","err:"+repr(_e)[:80]))
try:
 _si2=[_i for _i,_l in enumerate(lines) if "SBApplicationInfo" in _l]
 _pre=[_l.strip()[:180] for _l in lines[max(0,_si2[0]-400):_si2[0]] if "[stderr" in _l and "Preferences/Logging" not in _l][-10:] if _si2 else []
 fields.append(("sbpre"," | ".join(_pre) or "none"))
 _lsd=[_l.strip()[:180] for _l in lines if "[stderr" in _l and ("lsd" in _l or "LaunchServices" in _l)][-6:]
 fields.append(("lsderr"," | ".join(_lsd) or "none"))
 _lk=[_l.strip()[:150] for _l in lines if "lsd" in _l and "[krpc]" not in _l and any(k in _l.lower() for k in ("seed","enumerat","register","complete","error","fail","launchservices","csstore","database"))]
 fields.append(("lsdlog","n=%d "%len(_lk)+(" | ".join(_lk[-4:]) or "none")))
 import re as _re3
 _m=_re3.search(r"stderr (\d+).*SBApplicationInfo|SBApplicationInfo.*stderr (\d+)",lines[_si2[0]]) if _si2 else None
 _pm=_re3.search(r"SpringBoard\[(\d+):",lines[_si2[0]]) if _si2 else None
 _pid=_pm.group(1) if _pm else "122"
 _pl=[_l.strip()[:160] for _l in lines[max(0,_si2[0]-3000):_si2[0]] if ("pid"+_pid in _l or " "+_pid+" " in _l or "[stderr "+_pid+"]" in _l) and "Preferences/Logging" not in _l][-12:] if _si2 else []
 fields.append(("sbpid"," | ".join(_pl) or "none"))
except Exception as _e:
 fields.append(("sbpre","err:"+repr(_e)[:80]))
try:
 _dn=["lsd","installd","containermanagerd","backboardd","SpringBoard","mobileactivationd","datamigrator","cfprefsd","mDNSResponder","tccd","amfid","keybagd","lockdownd","fairplayd","aggregated","symptomsd","UserEventAgent","mediaserverd","configd","notifyd","distnoted","filecoordinationd","runningboardd","assertiond","searchd","itunesstored","storekitd","appstored","accountsd","cloudd","apsd","locationd","powerd","thermalmonitord","dmd","nanoregistryd","companiond","biometrickitd"]
 fields.append(("daemons",",".join("%s=%d"%(d,sum(1 for _l in lines if d in _l)) for d in _dn)))
except Exception as _e:
 fields.append(("daemons","err"))
try:
 _ord=("lsd","datamigrator","SpringBoard","installd","notifyd","backboardd","assertiond","containermanagerd","mobileassetd","accountsd","mediaserverd")
 _blocks={}; _cur=None
 for _l in lines:
  if _l.startswith("[dump] pid"):
   _cur=next((k for k in _ord if k in _l),None)
   if _cur and _cur not in _blocks: _blocks[_cur]=[_l.strip()[:90]]
   elif _cur: _cur=None
  elif _cur and (_l.startswith("[dump]") or _l.startswith("[frames64]") or (_cur in ("notifyd","SpringBoard","lsd","datamigrator") and ("[wqstate]" in _l or "[kqstate]" in _l))):
   if _cur in ("SpringBoard","backboardd") and "rcv pset" in _l: continue
   if "workq_kernreturn 368" in _l: continue
   _cap=16 if _cur in ("notifyd","backboardd") else 14 if _cur in ("SpringBoard","lsd","datamigrator") else 10 if _cur in ("assertiond","mobileassetd","containermanagerd") else 8 if _cur in ("accountsd","mediaserverd") else 3
   if len(_blocks[_cur])<_cap: _blocks[_cur].append(_l.strip()[:150])
 for _k in ("lsd","datamigrator","notifyd","SpringBoard"):
  for _l in lines:
   if _k in _l and ("[wqstate]" in _l or "[kqstate]" in _l) and _l.strip()[:150] not in _blocks.get(_k,[]):
    _blocks.setdefault(_k,[]).append(_l.strip()[:150])
    if len(_blocks[_k])>=20: break
 _dk=[_x for k in _ord for _x in _blocks.get(k,[])]
 fields.append(("dumpkey"," | ".join(_dk)[:1900] or "none"))
except Exception as _e:
 fields.append(("dumpkey","err"))
try:
 _ca=[_l.strip()[:150] for _l in lines if any(k in _l for k in ("CoreAnimation:","OpenGLES","EAGL","IOSurface")) and any(k in _l for k in ("error","Error","fail","Fail","invalid","Invalid"))][-6:]
 fields.append(("caerr"," | ".join(_ca)[:600] or "none"))
except Exception as _e:
 fields.append(("caerr","err"))
try:
 _lf=[]
 for _r,_ds,_fs in os.walk("build/diagnose/overlay"):
  for _f in _fs:
   _p=os.path.join(_r,_f)
   if any(k in _p for k in ("LaunchServices","launchservices","csstore","migration","lsd")):
    _lf.append(_p.split("overlay/")[-1]+":"+str(os.path.getsize(_p)))
 fields.append(("lsfiles"," | ".join(_lf[:6])[:300] or "none"))
except Exception as _e:
 fields.append(("lsfiles","err"))
try:
 import re as _re4
 _bm=[_l.strip() for _l in lines if "[bigmsg]" in _l]
 def _sz(_l):
  _m=_re4.search(r"size (\d+)",_l); return int(_m.group(1)) if _m else 0
 _top=sorted(_bm,key=_sz)[-3:]
 _il=[_l for _l in _bm if "installd" in _l.split("dest")[0] and "recv 131" in _l]
 fields.append(("bigmsg","n=%d max=%d inst2lsd=%d top="%(len(_bm),max([_sz(_l) for _l in _bm],default=0),len(_il))+(" | ".join(_l[:190] for _l in _top) or "none")))
except Exception:
 fields.append(("bigmsg","err"))
try:
 _tl=[_l.strip()[:190] for _l in lines if "[rcvtoolarge]" in _l]
 fields.append(("rcvtl","n=%d "%len(_tl)+(_tl[-1] if _tl else "none")))
except Exception:
 fields.append(("rcvtl","err"))
try:
 _ws=[_l.strip()[:280] for _l in lines if "[wqstate]" in _l or ("[kqstate]" in _l and " q=0 " not in _l)]
 _key=[_l for k in ("notifyd","SpringBoard","containermanagerd","installd","/lsd","backboardd","mediaserverd") for _l in _ws if k in _l]
 _xk=sum(1 for _l in lines if "kq-enable-xkq" in _l or "kq-submit-drop" in _l)
 _en=[_l.strip()[:130] for _l in lines if "kq-enable]" in _l]
 _ma=sum(1 for _l in lines if "MobileAsset" in _l)
 fields.append(("wqstate","xkq=%d en=%d:%s ma=%d "%(_xk,len(_en),";".join(_en[-2:]) or "none",_ma)+" | ".join((_key or _ws)[:5])[:700] or "none"))
except Exception:
 fields.append(("wqstate","err"))
try:
 _as=[_l.strip()[:160] for _l in lines if "assertiond" in _l or "AssertionServices" in _l or "BKSProcessAssertion" in _l]
 _u165=sum(1 for _l in lines if "UNIMPLEMENTED" in _l and " 165" in _l)
 _rmv=sum(1 for _l in lines if "RemoveValue" in _l)
 _cm=[_l.strip()[:160] for _l in lines if "[kqstate]" in _l and "containermanagerd" in _l]
 _wl=[_l.strip()[:200] for _l in lines if "[wl-sync]" in _l]
 fields.append(("asctx","assertn=%d unimpl165=%d rmv=%d cmgrkq=%s wlsync=%s "%(len(_as),_u165,_rmv,";".join(_cm[-1:]) or "none",";".join(_wl[-3:]) or "none")+(" | ".join(_as[-2:]) or "none")))
except Exception:
 fields.append(("asctx","err"))
try:
 # Downscaled frame as base64 in the annotation: artifacts need auth, this does not.
 import subprocess as _sp, base64 as _b64
 _pm="none"; _src="build/diagnose/png/last.png"
 for _k,_v in fields:
  if _k=="pngbest" and ":" in str(_v) and str(_v).rsplit(":",1)[1].isdigit() and int(str(_v).rsplit(":",1)[1])>0: _src="build/diagnose/png/"+str(_v).rsplit(":",1)[0]
 for _sz in ("160","120","96","64","48"):
  _r=_sp.run(["sips","-Z",_sz,_src,"--out","/tmp/mini.png"],capture_output=True)
  if _r.returncode==0 and os.path.exists("/tmp/mini.png"):
   _d=open("/tmp/mini.png","rb").read(); _o=_d[:8]; _p=8
   import struct as _st2
   while _p<len(_d):
    _ln,_tp=_st2.unpack(">I4s",_d[_p:_p+8])
    if _tp in (b"IHDR",b"PLTE",b"tRNS",b"IDAT",b"IEND"): _o+=_d[_p:_p+12+_ln]
    _p+=12+_ln
   _e=_b64.b64encode(_o).decode()
   if len(_e)<=3000: _pm=_e; break
   _pm="big"+str(len(_e))
 fields.append(("pngmini",_pm))
except Exception as _e:
 fields.append(("pngmini","err"))
try:
 _swn=sum(1 for _l in lines if "swap block" in _l or "swap mask" in _l)
 _comp=[_l.strip()[:130] for _l in lines if "composed:" in _l or "direct present" in _l or "[gfx] layer" in _l or "pixstat" in _l or "swapcount=" in _l]
 _pix=[_l.strip()[:130] for _l in lines if "pixstat" in _l]
 if _pix: _comp.append(max(_pix,key=lambda _l:int(re.search(r"best=(\d+)",_l).group(1)) if re.search(r"best=(\d+)",_l) else 0))
 _sbe=[_l.strip()[:150] for _l in lines if "[stderr" in _l and "SpringBoard" in _l]
 _cc=sum(1 for _l in lines if "CommCenter" in _l)
 from collections import Counter as _C2
 _bb=_C2()
 for _l in lines:
  if "[bigmsg]" in _l and "backboardd" in _l.split("dest")[-1]:
   _bb[_l.split("] ")[-1].split(" id")[0][:40]]+=1
 import re as _re5
 _fm=None
 for _l in reversed(lines):
  _fm=_re5.search(r"(\d+) frames \(",_l)
  if _fm: break
 _vs=[_l.strip()[:110] for _l in lines if "client armed" in _l or "[vsync] notify port" in _l or "[vsync] sel72" in _l or "chosen/chip-id" in _l]
 _swc=[int(_m.group(1)) for _l in lines for _m in [__import__("re").search(r"swapcount=(\d+)",_l)] if _m]
 _su=[_l.strip()[:150] for _l in lines if "[stderr" in _l and ("Setup[" in _l or "SpringBoard[" in _l)][-4:]
 fields.append(("gfxctx","frames=%s vsync=%s swaplog=%d swapcount>=%d bbmsg=%s "%(_fm.group(1) if _fm else "?",",".join(_vs[-4:]) or "none",_swn,max(_swc) if _swc else 0,",".join("%s:%d"%kv for kv in _bb.most_common(3)) or "none")+(" | ".join(_comp[-3:]) or "nocompose")+" || "+(" | ".join(_su) or "nosetuperr")))
except Exception:
 fields.append(("gfxctx","err"))
try:
 _hid=[_l.strip()[:160] for _l in lines if "[hid]" in _l or "script: jtap" in _l or "script: tap" in _l]
 _arb=[_l.strip()[:200] for _l in lines if re.search(r"digitizer|arbiter|hit test",_l,re.I)]
 fields.append(("hidctx",("n=%d "%len(_hid)+" | ".join(_hid[:3]+_hid[-6:]+_arb[-3:]))[:1800] or "none"))
except Exception:
 fields.append(("hidctx","err"))
try:
 _lk=[_l.strip()[:150] for _l in lines if "[stderr" in _l and re.search(r"backlight|CoverSheet|display power|screen off|isLocked|lock state|wake",_l,re.I)]
 _asrt=[_l.strip()[:260] for _l in lines if "hit testing" in _l or "Assertion failure" in _l]
 fields.append(("lockctx"," | ".join(_lk[-3:]+_asrt[-1:]) or "none"))
except Exception:
 fields.append(("lockctx","err"))
try:
 _c64=[_l.strip()[:160] for _l in lines if "[cpu64] page_table" in _l or "[cpu64] rd_cb" in _l]
 _tch=[_l.strip()[:160] for _l in lines if "[touch]" in _l or "uireg" in _l or "taskname" in _l]
 fields.append(("cpu64",(" | ".join(_c64[-3:]) or "none")+" || "+(" | ".join(_tch[-4:]) or "notouch")))
except Exception:
 fields.append(("cpu64","err"))
_pri=["first_frame","csstore","csapps","sb_term","nonblack","pngbest","pngall","hidipc","stall","gfxctx","glesctx","dyldctx","faultctx","lsderr","lsdlog","miwarn","micnt","sbdump","bbdump","daemons","cpu64","touchctx","hidctx","lockctx","wifictx","clcd_sel","pngmini","surfctx","swap","sudump","mesactx","fudspawn","fudctx","fudwait","fudtraps","fudplist","dycache","sysctx","memctx","boothead","clcdwho","uimsg","topcpu","taskcpu","xpcspin","procchk","xpcint","wlspin","pidmap","ntdump","ndring","msdump","runctx","runthr","asctx","wqstate","host_exit","pngs","gfxn","setup","activation","bootlog_lines","dumpkey","caerr","msctx","figfile","unimplctx","sbctx"]
_head=[kv for k in _pri for kv in fields if kv[0]==k]
_drop=("topdup","fails","iokit123","unimpl","mg","svcopen_u","sigctx","frames","sel74ev","sel74caller","mssev","bkev","bk2","bk3","bk4","bk5","bk6","bk7","bk8","bk9","mg2","mg3","mg4","mg5","mg6","mg7","mg8","mg9","dstr","scale","bbprop","gfxsel","pre123")
_rest=[kv for kv in fields if kv[0] not in _pri and kv[0] not in _drop]
_all=_head+_rest; _chunks=[[]]; _len=0
for _kv in _all:
 _piece="%s=%s" % _kv
 if _len and _len+1+len(_piece)>3400 and len(_chunks)<4:
  _chunks.append([]); _len=0
 if len(_chunks)==4 and _len+1+len(_piece)>3400:
  _piece=_piece[:max(0,3400-_len-1)]
  if _piece: _chunks[-1].append(_piece)
  break
 _chunks[-1].append(_piece); _len+=1+len(_piece)
for _i,_c in enumerate(_chunks):
 print("::notice::DIAG%s " % ("" if _i==0 else _i+1) + " ".join(_c))
PYEOF
    # Rendering proof: PNGs are not in the logs artifact (workflow paths),
    # so embed last.png base64 in boot.log tail for artifact download.
    python3 - <<PYPNG >> build/diagnose/boot.log || true
import base64, os
d="build/diagnose/png"
print("PNG64_LIST", [(f,os.path.getsize(os.path.join(d,f))) for f in sorted(os.listdir(d))] if os.path.isdir(d) else "nodir")
_fs=[os.path.join(d,x) for x in os.listdir(d) if x.endswith(".png")] if os.path.isdir(d) else []
f=max(_fs,key=os.path.getsize) if _fs else os.path.join(d,"last.png")
if os.path.isfile(f):
    b=base64.b64encode(open(f,"rb").read()).decode()
    print("PNG64_BEGIN",os.path.basename(f),len(b))
    for i in range(0,len(b),100): print(b[i:i+100])
    print("PNG64_END")
PYPNG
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
