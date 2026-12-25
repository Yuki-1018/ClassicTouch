#!/usr/bin/env bash
# Builds the completely isolated iPhone 5s / iOS 10-12 (A7 arm64) engine ->
# build/Frameworks/libios5s.dylib (Purplish-derived usermode Darwin/XNU + Dynarmic A64 + APFS IPSW).
# Exports ONLY _ios5s_* symbols so it never collides with libqemu-arm / libqemu-android / libqemu-winrt.
set -euo pipefail

source "$(cd "$(dirname "$0")" && pwd)/env.sh"

IOS5S_ROOT="$ROOT/engines/ios5s"
IOS5S_NATIVE="$IOS5S_ROOT/native"
IOS5S_BUILD="$BUILD/ios5s"
OUT_FRAMEWORKS="$BUILD/Frameworks"
DYNARMIC_SRC="${DYNARMIC_SRC:-$ROOT/../Purplish/external-sources/dynarmic}"
BOOST_ISOLATED="$BUILD/ios5s-boost"
CCACHE="$(command -v ccache || true)"
if [ -n "$CCACHE" ]; then
    export CCACHE_DIR="${CCACHE_DIR:-$BUILD/ccache}"
    export CCACHE_MAXSIZE="${CCACHE_MAXSIZE:-2G}"
    export CCACHE_SLOPPINESS="${CCACHE_SLOPPINESS:-include_file_mtime,include_file_ctime,time_macros}"
    mkdir -p "$CCACHE_DIR"
fi

mkdir -p "$IOS5S_BUILD" "$OUT_FRAMEWORKS" "$BOOST_ISOLATED"

# Expose ONLY Boost headers without polluting the iOS SDK include path with host /usr/include.
if [ ! -e "$BOOST_ISOLATED/boost" ]; then
    BOOST_SRC=""
    for d in /usr/include/boost /opt/homebrew/include/boost /usr/local/include/boost; do
        [ -d "$d" ] && BOOST_SRC="$d" && break
    done
    if [ -n "$BOOST_SRC" ]; then
        ln -s "$BOOST_SRC" "$BOOST_ISOLATED/boost"
    else
        echo "ERROR: Boost headers not found (install libboost-dev / brew install boost)" >&2
        exit 1
    fi
fi

# Generate CMake toolchain file (only overwrite if changed to preserve ninja cache).
TC_FILE="$IOS5S_BUILD/theos-ios-arm64.cmake"
TC_TMP="$IOS5S_BUILD/theos-ios-arm64.cmake.tmp"
cat > "$TC_TMP" <<EOF
set(CMAKE_SYSTEM_NAME iOS)
set(CMAKE_SYSTEM_PROCESSOR arm64)
set(APPLE TRUE)
set(IOS TRUE)
set(CMAKE_OSX_SYSROOT "$SDK")
set(CMAKE_OSX_ARCHITECTURES "arm64")
set(CMAKE_OSX_DEPLOYMENT_TARGET "$MIN_IOS")
set(CMAKE_C_COMPILER "$TC/clang")
set(CMAKE_CXX_COMPILER "$TC/clang++")
set(CMAKE_OBJC_COMPILER "$TC/clang")
set(CMAKE_OBJCXX_COMPILER "$TC/clang++")
set(CMAKE_ASM_COMPILER "$TC/clang")
set(CMAKE_AR "$TC/ar")
set(CMAKE_RANLIB "$TC/ranlib")
set(CMAKE_STRIP "$TC/strip")
set(CMAKE_C_FLAGS_INIT "-target $TRIPLE -isysroot $SDK -mcpu=apple-a9 -fPIC")
set(CMAKE_CXX_FLAGS_INIT "-target $TRIPLE -isysroot $SDK -mcpu=apple-a9 -fPIC")
set(CMAKE_OBJC_FLAGS_INIT "-target $TRIPLE -isysroot $SDK -mcpu=apple-a9 -fPIC")
set(CMAKE_OBJCXX_FLAGS_INIT "-target $TRIPLE -isysroot $SDK -mcpu=apple-a9 -fPIC")
set(CMAKE_ASM_FLAGS_INIT "-target $TRIPLE -isysroot $SDK -mcpu=apple-a9")
set(CMAKE_EXE_LINKER_FLAGS_INIT "-target $TRIPLE -isysroot $SDK")
set(CMAKE_SHARED_LINKER_FLAGS_INIT "-target $TRIPLE -isysroot $SDK")
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
set(CMAKE_FIND_ROOT_PATH "$SDK" "$PREFIX")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
EOF
if [ -n "$CCACHE" ]; then
    cat >> "$TC_TMP" <<EOF
set(CMAKE_C_COMPILER_LAUNCHER "$CCACHE")
set(CMAKE_CXX_COMPILER_LAUNCHER "$CCACHE")
set(CMAKE_OBJC_COMPILER_LAUNCHER "$CCACHE")
set(CMAKE_OBJCXX_COMPILER_LAUNCHER "$CCACHE")
EOF
fi
TC_CHANGED=0
if ! cmp -s "$TC_TMP" "$TC_FILE" 2>/dev/null; then
    mv "$TC_TMP" "$TC_FILE"
    TC_CHANGED=1
else
    rm -f "$TC_TMP"
fi

if [ ! -f "$IOS5S_BUILD/core/build.ninja" ] || [ "$TC_CHANGED" = 1 ] \
    || [ "$IOS5S_NATIVE/CMakeLists.txt" -nt "$IOS5S_BUILD/core/build.ninja" ]; then
    echo "=== Configuring isolated ios5s engine for $TRIPLE ==="
    cmake -G Ninja \
        -S "$IOS5S_NATIVE" \
        -B "$IOS5S_BUILD/core" \
        -DCMAKE_TOOLCHAIN_FILE="$TC_FILE" \
        -DCMAKE_BUILD_TYPE=Release \
        -DDYNARMIC_SRC="$DYNARMIC_SRC" \
        -DBoost_INCLUDE_DIR="$BOOST_ISOLATED" \
        -DIOS_USER_SOFTMEM=ON \
        -DIOS_USER_DUAL_MAP=ON \
        -DIOS_USER_MAPJIT_AUTO=ON \
        -DIOS_USER_GLES=ON \
        -DIOS_USER_GLES_MINIGLIB=ON \
        -DIOS_USER_GUEST_VD=OFF \
        -DIOS_USER_ROOTCA=ON \
        -DIOS_USER_EMBEDDED_DYLIB=ON
fi

echo "=== Building libios-user.a + dynarmic + gles (jobs=$JOBS) ==="
ninja -C "$IOS5S_BUILD/core" -j"$JOBS" ios-user

echo "=== Building IPSW + APFS extractor & ios5s dylib wrapper (parallel) ==="
mkdir -p "$IOS5S_BUILD/objs"
IPSW_FLAGS="-std=c++20 -O3 -mcpu=apple-a9 -fPIC -I$IOS5S_NATIVE -I$IOS5S_NATIVE/ipsw -I$IOS5S_ROOT/ios_dylib -DIOS_USER_GLES=1"

compile_one() {
    local src="$1" extra="$2"
    local obj="$IOS5S_BUILD/objs/$(basename "${src%.*}").o"
    if [ -n "$CCACHE" ]; then
        $CCACHE $CXX $IPSW_FLAGS $extra -c "$src" -o "$obj"
    elif [ ! -f "$obj" ] || [ "$src" -nt "$obj" ]; then
        $CXX $IPSW_FLAGS $extra -c "$src" -o "$obj"
    fi
}

pids=()
for src in \
    "$IOS5S_NATIVE/ipsw/zip.cpp" \
    "$IOS5S_NATIVE/ipsw/udif.cpp" \
    "$IOS5S_NATIVE/ipsw/crypt.cpp" \
    "$IOS5S_NATIVE/ipsw/hfsplus.cpp" \
    "$IOS5S_NATIVE/ipsw/apfs.cpp" \
    "$IOS5S_NATIVE/ipsw/build.cpp" \
    "$IOS5S_NATIVE/ipsw/jailbreak.cpp"
do
    compile_one "$src" "" &
    pids+=($!)
done
for src in \
    "$IOS5S_NATIVE/ipsw/http_dev.mm" \
    "$IOS5S_ROOT/ios_dylib/display_ios5s.mm" \
    "$IOS5S_ROOT/ios_dylib/ios5s_entry.mm"
do
    compile_one "$src" "-fobjc-arc" &
    pids+=($!)
done
for pid in "${pids[@]}"; do wait "$pid"; done

# Build arm64 guest OpenGLES.framework override (skip if up to date).
GLES_GUEST="$IOS5S_NATIVE/gles/guest"
GLES_GEN="$IOS5S_BUILD/gles-guest-gen"
OUT_GLES_ARM64="$BUILD/ios5s/OpenGLES-arm64"
NEED_GLES=0
if [ ! -f "$OUT_GLES_ARM64" ]; then
    NEED_GLES=1
else
    for dep in \
        "$GLES_GUEST/gles-public/opengles.c" \
        "$GLES_GUEST/gles-public/opengles.exports" \
        "$GLES_GUEST/gen-sig64.py" \
        "$GLES_GUEST/it-gles/genstubs.sh" \
        "$GLES_GUEST/it-gles/gles-exports.sh" \
        "$IOS5S_NATIVE/gles/vendor/hw/arm/guest-services/gles-names.h"
    do
        [ "$dep" -nt "$OUT_GLES_ARM64" ] && NEED_GLES=1 && break
    done
fi
if [ "$NEED_GLES" = 1 ]; then
    echo "=== Building arm64 guest OpenGLES override (GPU acceleration) ==="
    rm -rf "$GLES_GEN" && mkdir -p "$GLES_GEN"
    sh "$GLES_GUEST/it-gles/genstubs.sh" "$GLES_GEN/gles_stubs.h"
    sh "$GLES_GUEST/it-gles/gles-exports.sh" "$GLES_GUEST/gles-public/opengles.exports" "$IOS5S_NATIVE/gles/vendor/hw/arm/guest-services/gles-names.h" "$GLES_GEN"
    IPHONEOS_SDK="$SDK" python3 "$GLES_GUEST/gen-sig64.py" "$IOS5S_NATIVE/gles/vendor/hw/arm/guest-services/gles-names.h" "$GLES_GEN/gles_sig64.h"
    write_tbd() {
        printf -- "--- !tapi-tbd\ntbd-version: 4\ntargets: [ arm64-ios ]\ninstall-name: '%s'\ncurrent-version: %s\ncompatibility-version: %s\nexports:\n  - targets: [ arm64-ios ]\n    symbols: [ %s ]\n    objc-classes: [ %s ]\n...\n" \
            "$2" "$3" "$4" "$5" "$6" > "$1"
    }
    write_tbd "$GLES_GEN/CoreFoundation.tbd" /System/Library/Frameworks/CoreFoundation.framework/CoreFoundation 847.27 150 \
        ___CFConstantStringClassReference NSObject
    write_tbd "$GLES_GEN/libobjc.tbd" /usr/lib/libobjc.A.dylib 551.1 1 "_objc_msgSend, _objc_msgSendSuper2, __objc_empty_cache" ""
    write_tbd "$GLES_GEN/Foundation.tbd" /System/Library/Frameworks/Foundation.framework/Foundation 1047.25 300 "" ""
    write_tbd "$GLES_GEN/libSystem.tbd" /usr/lib/libSystem.B.dylib 1197.1.1 1 "dyld_stub_binder, _OSSpinLockLock, _OSSpinLockUnlock, \
___stack_chk_fail, ___stack_chk_guard, __dyld_get_image_header, __dyld_get_image_name, __dyld_get_image_vmaddr_slide, \
__dyld_image_count, _access, _bzero, _calloc, _close, _dlclose, _dlopen, _dlsym, _free, _lseek, _memcpy, _memset, _mmap, \
_open, _pthread_cond_signal, _pthread_cond_wait, _pthread_create, _pthread_getspecific, _pthread_key_create, \
_pthread_mutex_lock, _pthread_mutex_unlock, _pthread_once, _pthread_setspecific, _strcmp, _syscall, _write" ""
    ${CCACHE:+"$CCACHE"} "$TC/clang" -target arm64-apple-ios7.0 -isysroot "$SDK" \
        -c -x objective-c -fno-objc-arc -fno-objc-msgsend-selector-stubs -Os \
        -I"$GLES_GEN" -I"$IOS5S_NATIVE/gles/vendor" \
        -Wno-objc-root-class -D_FORTIFY_SOURCE=0 -Werror=implicit-function-declaration -Werror=void-pointer-to-int-cast \
        -o "$GLES_GEN/opengles-arm64.o" "$GLES_GUEST/gles-public/opengles.c"
    "$TC/ld" -arch arm64 -dylib -ios_version_min 7.0.0 -no_data_const \
        -install_name /System/Library/Frameworks/OpenGLES.framework/OpenGLES \
        -compatibility_version 1.0 -current_version 1.0 \
        -exported_symbols_list "$GLES_GEN/gles2x.exp" \
        -o "$OUT_GLES_ARM64" "$GLES_GEN/opengles-arm64.o" \
        "$GLES_GEN/CoreFoundation.tbd" "$GLES_GEN/libobjc.tbd" "$GLES_GEN/Foundation.tbd" "$GLES_GEN/libSystem.tbd"
    "$LDID" -Cadhoc -S "$OUT_GLES_ARM64"
else
    echo "=== Reusing cached $OUT_GLES_ARM64 ==="
fi
ls -lh "$OUT_GLES_ARM64"

# Export ONLY _ios5s_* symbols
"$TC/nm" -g "$IOS5S_BUILD/objs/ios5s_entry.o" "$IOS5S_BUILD/objs/display_ios5s.o" \
    | awk '$2 == "T" && $3 ~ /^_ios5s_/ { print $3 }' | sort -u > "$IOS5S_BUILD/libios5s.exports"

echo "=== Linking Frameworks/libios5s.dylib ==="
rm -f "$OUT_FRAMEWORKS/libios5s.dylib"
"$TC/clang++" -target "$TRIPLE" -isysroot "$SDK" \
    -dynamiclib \
    -install_name @rpath/libios5s.dylib \
    -Wl,-exported_symbols_list,"$IOS5S_BUILD/libios5s.exports" \
    "$IOS5S_BUILD/objs"/*.o \
    "$IOS5S_BUILD/core/libios-user.a" \
    "$IOS5S_BUILD/core/gles/libios_user_gles.a" \
    "$IOS5S_BUILD/core/dynarmic/src/dynarmic/libdynarmic.a" \
    "$IOS5S_BUILD/core/dynarmic/externals/fmt/libfmt.a" \
    "$IOS5S_BUILD/core/dynarmic/externals/mcl/src/libmcl.a" \
    -lz -lbz2 -lsqlite3 -lcompression -lc++ \
    -framework Foundation \
    -framework UIKit \
    -framework QuartzCore \
    -framework CoreGraphics \
    -framework ImageIO \
    -framework CoreText \
    -framework UniformTypeIdentifiers \
    -framework AudioToolbox \
    -framework CoreAudio \
    -framework VideoToolbox \
    -framework CoreMedia \
    -framework CoreVideo \
    -framework AVFoundation \
    -framework Speech \
    -framework Metal \
    -framework CoreLocation \
    -framework CoreMotion \
    -framework OpenGLES \
    -framework IOSurface \
    -o "$OUT_FRAMEWORKS/libios5s.dylib"

"$LDID" -Cadhoc -S "$OUT_FRAMEWORKS/libios5s.dylib"
echo "=== Built $OUT_FRAMEWORKS/libios5s.dylib ==="
ls -lh "$OUT_FRAMEWORKS/libios5s.dylib"
