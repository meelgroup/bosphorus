#!/usr/bin/env bash
# Builds html/bosphorus.{js,wasm}. Needs emcc in PATH; dependencies go to $WASM_DEPS (build-wasm-deps/).
set -euo pipefail
REPO="$(cd "$(dirname "$(readlink -f "$0")")/.." && pwd)"
DEPS="${WASM_DEPS:-$REPO/build-wasm-deps}"
JOBS="$(nproc)"
mkdir -p "$DEPS/src"

# pkg-config must not find the host's libraries
export PKG_CONFIG_LIBDIR="$DEPS/lib/pkgconfig" PKG_CONFIG_PATH=
export EM_PKG_CONFIG_PATH="$DEPS/lib/pkgconfig"

fetch() { # url sha256
    local f="$DEPS/src/${1##*/}"
    [ -f "$f" ] || curl -sSfL --retry 5 -o "$f" "$1"
    echo "$2  $f" | sha256sum -c -
    tar xf "$f" -C "$DEPS/src"
}

embuilder build zlib boost_headers

build_gmp() {
    if [ ! -f "$DEPS/lib/libgmp.a" ]; then
        fetch https://ftp.gnu.org/gnu/gmp/gmp-6.3.0.tar.xz \
            a3c2b80201b89e68616f4ad30bc66aee4927c3ce50e33929ca819d5c43538898
        (cd "$DEPS/src/gmp-6.3.0"
         CC_FOR_BUILD=cc emconfigure ./configure --host=none --disable-assembly \
             --disable-shared --enable-cxx --prefix="$DEPS"
         emmake make -j"$JOBS"
         emmake make install)
    fi
}

build_m4ri_brial() {
    if [ ! -f "$DEPS/lib/libm4ri.a" ]; then
        fetch https://github.com/malb/m4ri/releases/download/20250128/m4ri-20250128.tar.gz \
            b4098db651483c0e1506c16f79091eba02f41dadbacf1bb25be8eb97e5515f96
        # cache sizes cannot be probed in a cross build
        (cd "$DEPS/src/m4ri-20250128"
         emconfigure ./configure --host=wasm32-unknown-emscripten --disable-shared \
             --disable-png --disable-openmp --disable-sse2 \
             --with-cachesize=32768:262144:4194304 --prefix="$DEPS" CFLAGS=-O2
         emmake make -j"$JOBS" libm4ri.la
         emmake make install)
    fi

    if [ ! -f "$DEPS/lib/libbrial_groebner.a" ]; then
        fetch https://github.com/BRiAl/BRiAl/releases/download/1.2.12/brial-1.2.12.tar.bz2 \
            ca009e3722dd3f0a60d15501caed1413146c80abced57423e32ae0116f407494
        (cd "$DEPS/src/brial-1.2.12"
         emconfigure ./configure --host=wasm32-unknown-emscripten --disable-shared \
             --prefix="$DEPS" --with-boost-unit-test-framework=no ac_cv_lib_gd_gdImagePng=no \
             CFLAGS=-O2 CXXFLAGS="-O2 -std=gnu++17 -fwasm-exceptions"
         emmake make -j"$JOBS"
         emmake make install)
    fi
}

build_gmp > "$DEPS/gmp.log" 2>&1 &
GMP_PID=$!
build_m4ri_brial
wait "$GMP_PID" || { cat "$DEPS/gmp.log"; exit 1; }

emcmake cmake -S "$REPO" -B "$REPO/build-wasm" -DCMAKE_BUILD_TYPE=Release \
    -DBUILD_SHARED_LIBS=OFF -DCMAKE_FIND_ROOT_PATH="$DEPS" -DCMAKE_PREFIX_PATH="$DEPS" \
    -DCMAKE_C_FLAGS=-fwasm-exceptions -DCMAKE_CXX_FLAGS=-fwasm-exceptions
cmake --build "$REPO/build-wasm" -j"$JOBS" --target bosphorus-bin
cp "$REPO"/build-wasm/bosphorus.{js,wasm} "$REPO/html/"
