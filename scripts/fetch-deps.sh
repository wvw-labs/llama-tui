#!/bin/sh
# Populate .deps/lib with the static libraries the HTTP layer links against
# (libcurl + TLS + compression). System-installed libs (apk add ...) are
# preferred; anything missing is fetched from the Alpine edge repo as APKs.
#
# Two source builds happen regardless, because Alpine ships no static
# package for them:
#   - OpenSSL  (no openssl-static package; needs perl)
#   - libpsl   (the APK is an LTO build newer gcc toolchains refuse)
set -e
cd "$(dirname "$0")/.."
DEPS=.deps
ROOT=$(pwd)
mkdir -p "$DEPS/lib" "$DEPS/pkgs" "$DEPS/x"

LIBS="libcurl.a libz.a libzstd.a libcares.a libidn2.a libunistring.a \
      libpsl.a libnghttp2.a libbrotlicommon.a libbrotlidec.a libbrotlienc.a"

# 1. System-installed static libs first.
for l in $LIBS; do
    [ -f "/usr/lib/$l" ] && cp -f "/usr/lib/$l" "$DEPS/lib/"
done

# 2. Anything still missing: Alpine APKs (no root needed).
need=0
for l in $LIBS; do
    [ -f "$DEPS/lib/$l" ] || need=1
done
if [ "$need" = 1 ]; then
    cd "$DEPS/pkgs"
    REPO=${LLAMA_TUI_APK_REPO:-https://cdn.alpinelinux.org/edge/main/x86_64}
    [ -f APKINDEX.tar.gz ] || curl -sO "$REPO/APKINDEX.tar.gz"
    tar xzf APKINDEX.tar.gz
    pkgver() {
        awk -v p="$1" '/^P:/{cur=($0=="P:" p)} cur && /^V:/{print substr($0,3); exit}' APKINDEX
    }
    for p in curl-static curl-dev zlib-static zstd-static c-ares-dev \
             libidn2-static libunistring-static libpsl-static nghttp2-static \
             brotli-static perl; do
        v=$(pkgver "$p")
        [ -f "$p-$v.apk" ] || curl -sO "$REPO/$p-$v.apk"
    done
    cd ../x
    for f in ../pkgs/*.apk; do tar xzf "$f"; done
    find . -name '*.a' -exec cp -f {} ../lib/ \;
fi

# 3. libpsl from source (always): deterministic, LTO-free, ~10 s.
cd "$ROOT"
if [ ! -d .deps/pslsrc ]; then
    curl -sL -o /tmp/libpsl.tar.gz \
        https://github.com/rockdaboot/libpsl/releases/download/0.21.5/libpsl-0.21.5.tar.gz
    tar xzf /tmp/libpsl.tar.gz
    mv libpsl-0.21.5 .deps/pslsrc
fi
cd .deps/pslsrc/src
INC=""
[ -d "$ROOT/.deps/x/usr/include" ] && INC="-I$ROOT/.deps/x/usr/include"
gcc -O2 -DPACKAGE_VERSION='"0.21.5"' $INC -I/usr/include -I. -I../include \
    -c psl.c lookup_string_in_fixed_set.c
rm -f "$ROOT/.deps/lib/libpsl.a"
ar rcs "$ROOT/.deps/lib/libpsl.a" psl.o lookup_string_in_fixed_set.o
cd "$ROOT"

# 4. OpenSSL static: system lib if present, else source build (needs perl).
if [ ! -f "$DEPS/lib/libssl.a" ]; then
    if [ -f /usr/lib/libssl.a ]; then
        cp -f /usr/lib/libssl.a /usr/lib/libcrypto.a "$DEPS/lib/"
    else
        # perl: system one, or the one extracted from the APK in step 2
        if command -v perl >/dev/null; then
            : # fine
        elif [ -x "$ROOT/.deps/x/usr/bin/perl" ]; then
            export PATH="$ROOT/.deps/x/usr/bin:$PATH"
            export LD_LIBRARY_PATH="$ROOT/.deps/x/usr/lib/perl5/core_perl/CORE"
            export PERL5LIB="$ROOT/.deps/x/usr/share/perl5/core_perl:$ROOT/.deps/x/usr/lib/perl5/core_perl"
        else
            echo "fetch-deps: perl missing (apk add perl) and no /usr/lib/libssl.a" >&2
            exit 1
        fi
        cd "$DEPS/pkgs"
        REPO=${LLAMA_TUI_APK_REPO:-https://cdn.alpinelinux.org/edge/main/x86_64}
        VER=$(awk '/^P:openssl-dev$/{f=1} f && /^V:/{print substr($0,3); exit}' APKINDEX | cut -d- -f1)
        cd "$ROOT/.deps"
        [ -d ossrc ] || {
            curl -s -o /tmp/openssl-$VER.tar.gz \
                "https://distfiles.alpinelinux.org/distfiles/edge/openssl-$VER.tar.gz"
            tar xzf /tmp/openssl-$VER.tar.gz
            mv "openssl-$VER" ossrc
        }
        cd ossrc
        ./Configure linux-x86_64 no-tests no-docs --openssldir=/etc/ssl
        make -j"$(nproc 2>/dev/null || echo 2)" build_libs
        cp -f libcrypto.a libssl.a ../lib/
    fi
fi

echo "deps ready: $(ls "$DEPS"/lib/*.a | wc -l) static libs in $DEPS/lib"