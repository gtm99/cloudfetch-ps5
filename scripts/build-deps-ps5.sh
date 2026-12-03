#!/usr/bin/env bash
# Build the static libraries CloudFetch links on the PS5:
#   zlib, xz (liblzma), zstd, mbedTLS, libcurl (mbedTLS backend), libarchive (mbedTLS crypto)
# Everything is installed into ./deps/ps5 inside this repository.
# Nothing is written into the SDK, so your ps5-payload-sdk install stays untouched.
#
# Usage:  PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk ./scripts/build-deps-ps5.sh
set -euo pipefail

: "${PS5_PAYLOAD_SDK:?PS5_PAYLOAD_SDK is not set (e.g. /opt/ps5-payload-sdk)}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
PREFIX_DIR="${ROOT}/deps/ps5"
SRC_DIR="${ROOT}/deps/src"
BUILD_DIR="${ROOT}/deps/build-ps5"
JOBS="${JOBS:-$(nproc 2>/dev/null || echo 4)}"

ZLIB_VER=1.3.1
XZ_VER=5.6.4
ZSTD_VER=1.5.6
MBEDTLS_VER=3.6.4
CURL_VER=8.11.1
LIBARCHIVE_VER=3.8.1

mkdir -p "$PREFIX_DIR" "$SRC_DIR" "$BUILD_DIR"

# shellcheck disable=SC1091
source "${PS5_PAYLOAD_SDK}/toolchain/prospero.sh"
# prospero.sh exports DESTDIR=<sdk>/target; we install into our own prefix instead
unset DESTDIR PREFIX
export CFLAGS="-O2 -fPIC -I${PREFIX_DIR}/include"
export LDFLAGS="-L${PREFIX_DIR}/lib"
export PKG_CONFIG_PATH="${PREFIX_DIR}/lib/pkgconfig"
export PKG_CONFIG_LIBDIR="${PREFIX_DIR}/lib/pkgconfig"

fetch() { # url file
  if [ ! -f "$SRC_DIR/$2" ]; then
    echo ">> downloading $2"
    curl -fL --retry 3 -o "$SRC_DIR/$2.tmp" "$1"
    mv "$SRC_DIR/$2.tmp" "$SRC_DIR/$2"
  fi
}
unpack() { # file dir
  rm -rf "${BUILD_DIR:?}/$2"
  tar -xf "$SRC_DIR/$1" -C "$BUILD_DIR"
}
done_mark() { touch "$PREFIX_DIR/.$1.done"; }
is_done() { [ -f "$PREFIX_DIR/.$1.done" ]; }

# ---------------------------------------------------------------- zlib
if ! is_done zlib; then
  fetch "https://github.com/madler/zlib/releases/download/v${ZLIB_VER}/zlib-${ZLIB_VER}.tar.gz" zlib.tgz
  unpack zlib.tgz "zlib-${ZLIB_VER}"
  (cd "$BUILD_DIR/zlib-${ZLIB_VER}" && CHOST=x86_64-pc-freebsd ./configure --static --prefix="$PREFIX_DIR" \
     && make -j"$JOBS" libz.a && make install)
  done_mark zlib
fi

# ---------------------------------------------------------------- xz / liblzma
if ! is_done xz; then
  fetch "https://github.com/tukaani-project/xz/releases/download/v${XZ_VER}/xz-${XZ_VER}.tar.xz" xz.txz
  unpack xz.txz "xz-${XZ_VER}"
  (cd "$BUILD_DIR/xz-${XZ_VER}" && ./configure --host=x86_64-pc-freebsd --prefix="$PREFIX_DIR" \
     --enable-static --disable-shared --disable-xz --disable-xzdec --disable-lzmadec \
     --disable-lzmainfo --disable-scripts --disable-doc --disable-nls --disable-threads \
     && make -j"$JOBS" -C src/liblzma && make -C src/liblzma install)
  done_mark xz
fi

# ---------------------------------------------------------------- zstd
if ! is_done zstd; then
  fetch "https://github.com/facebook/zstd/releases/download/v${ZSTD_VER}/zstd-${ZSTD_VER}.tar.gz" zstd.tgz
  unpack zstd.tgz "zstd-${ZSTD_VER}"
  (cd "$BUILD_DIR/zstd-${ZSTD_VER}/lib" && make -j"$JOBS" libzstd.a ZSTD_LEGACY_SUPPORT=0 ZSTD_MULTITHREAD_SUPPORT=0 \
     CC="$CC" AR="$AR" && mkdir -p "$PREFIX_DIR/lib" "$PREFIX_DIR/include" \
     && cp libzstd.a "$PREFIX_DIR/lib/" && cp zstd.h zdict.h zstd_errors.h "$PREFIX_DIR/include/")
  done_mark zstd
fi

# ---------------------------------------------------------------- mbedTLS
if ! is_done mbedtls; then
  fetch "https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-${MBEDTLS_VER}/mbedtls-${MBEDTLS_VER}.tar.bz2" mbedtls.tbz
  unpack mbedtls.tbz "mbedtls-${MBEDTLS_VER}"
  (cd "$BUILD_DIR/mbedtls-${MBEDTLS_VER}" \
     && python3 scripts/config.py set MBEDTLS_THREADING_C \
     && python3 scripts/config.py set MBEDTLS_THREADING_PTHREAD \
     && python3 scripts/config.py set MBEDTLS_HAVE_SSE2 \
     && ${CMAKE} -DCMAKE_BUILD_TYPE=Release -DENABLE_TESTING=OFF -DENABLE_PROGRAMS=OFF \
          -DUSE_SHARED_MBEDTLS_LIBRARY=OFF -DUSE_STATIC_MBEDTLS_LIBRARY=ON \
          -DCMAKE_INSTALL_PREFIX="$PREFIX_DIR" -B build -S . \
     && ${MAKE} -j"$JOBS" -C build && ${MAKE} -C build install)
  done_mark mbedtls
fi

# ---------------------------------------------------------------- libcurl
if ! is_done curl; then
  fetch "https://github.com/curl/curl/releases/download/curl-${CURL_VER//./_}/curl-${CURL_VER}.tar.xz" curl.txz
  unpack curl.txz "curl-${CURL_VER}"
  (cd "$BUILD_DIR/curl-${CURL_VER}" && ./configure --host=x86_64-pc-freebsd --prefix="$PREFIX_DIR" \
     --enable-static --disable-shared --with-mbedtls="$PREFIX_DIR" --with-zlib="$PREFIX_DIR" \
     --without-libpsl --without-brotli --without-zstd --without-nghttp2 --without-libidn2 \
     --without-libssh2 --without-librtmp --disable-ldap --disable-ldaps --disable-rtsp \
     --disable-dict --disable-telnet --disable-tftp --disable-pop3 --disable-imap \
     --disable-smtp --disable-gopher --disable-mqtt --disable-smb --disable-manual \
     --disable-docs --disable-ntlm --without-ca-bundle --without-ca-path --disable-threaded-resolver \
     && make -j"$JOBS" -C lib && make -C lib install && make -C include install \
     && make install-pkgconfigDATA install-binSCRIPTS)
  done_mark curl
fi

# ---------------------------------------------------------------- libarchive
if ! is_done libarchive; then
  fetch "https://github.com/libarchive/libarchive/releases/download/v${LIBARCHIVE_VER}/libarchive-${LIBARCHIVE_VER}.tar.xz" libarchive.txz
  unpack libarchive.txz "libarchive-${LIBARCHIVE_VER}"
  (cd "$BUILD_DIR/libarchive-${LIBARCHIVE_VER}" && ./configure --host=x86_64-pc-freebsd --prefix="$PREFIX_DIR" \
     --enable-static --disable-shared --disable-bsdtar --disable-bsdcat --disable-bsdcpio \
     --disable-bsdunzip --disable-acl --disable-xattr --without-xml2 --without-expat \
     --without-openssl --with-mbedtls --without-nettle --without-lz4 --without-bz2lib \
     --without-iconv --without-libb2 --with-lzma --with-zstd --with-zlib \
     && make -j"$JOBS" libarchive.la && make install-libLTLIBRARIES install-includeHEADERS)
  done_mark libarchive
fi

echo ">> dependencies installed into $PREFIX_DIR"
