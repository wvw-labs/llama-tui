#!/bin/sh
# Populate .deps/lib with the static libraries the HTTP layer links against
# (libcurl + TLS + compression). System-installed libs (apk add ...) are
# preferred; anything missing is fetched from the Alpine edge repo as APKs.
#
# T27: every download is pinned in scripts/deps.lock (exact version + sha256)
# and verified before use - no floating "edge" package, no unchecked tarball.
#
# Two source builds happen regardless, because Alpine ships no static
# package for them:
#   - OpenSSL  (no openssl-static package; needs perl)
#   - libpsl   (the APK is an LTO build newer gcc toolchains refuse)
set -e
cd "$(dirname "$0")/.."
DEPS=.deps
ROOT=$(pwd)
LOCK=scripts/deps.lock
mkdir -p "$DEPS/lib" "$DEPS/pkgs" "$DEPS/x"

# sha256 of a file: "hash  name" on one line (busybox/gnu/coreutils variants)
sha256_of() {
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$1" | awk '{print $1}'
    else
        openssl dgst -sha256 "$1" | awk '{print $NF}'
    fi
}

# fetch_verified <url> <dest> <expected-sha256>
fetch_verified() {
    [ -s "$2" ] || curl -sL -o "$2" "$1"
    got=$(sha256_of "$2")
    if [ "$got" != "$3" ]; then
        echo "fetch-deps: sha256 mismatch for $(basename "$2")" >&2
        echo "  expected $3" >&2
        echo "  got      $got" >&2
        rm -f "$2"   # a retry re-downloads instead of re-checking the bad file
        exit 1
    fi
}

LIBS="libcurl.a libz.a libzstd.a libcares.a libidn2.a libunistring.a \
      libpsl.a libnghttp2.a libbrotlicommon.a libbrotlidec.a libbrotlienc.a"

# 1. System-installed static libs first.
for l in $LIBS; do
    [ -f "/usr/lib/$l" ] && cp -f "/usr/lib/$l" "$DEPS/lib/"
done

# 2. Anything still missing: the pinned APKs from the lock file.
need=0
for l in $LIBS; do
    [ -f "$DEPS/lib/$l" ] || need=1
done
if [ "$need" = 1 ]; then
    cd "$DEPS/pkgs"
    REPO=${LLAMA_TUI_APK_REPO:-https://cdn.alpinelinux.org/edge/main/x86_64}
    while read -r name hash; do
        case "$name" in
            #*|\#*) continue ;;
        esac
        case "$name" in
            *.apk) fetch_verified "$REPO/$name" "$name" "$hash" ;;
        esac
    done < "$ROOT/$LOCK"
    cd ../x
    for f in ../pkgs/*.apk; do tar xzf "$f"; done
    find . -name '*.a' -exec cp -f {} ../lib/ \;
fi

# 3. libpsl from source (always): deterministic, LTO-free, ~10 s.
cd "$ROOT"
if [ ! -d .deps/pslsrc ]; then
    read -r lname lhash <<EOF
$(grep '^libpsl-0.21.5.tar.gz ' "$LOCK")
EOF
    fetch_verified \
        "https://github.com/rockdaboot/libpsl/releases/download/0.21.5/$lname" \
        "$DEPS/$lname" "$lhash"
    tar xzf "$DEPS/$lname"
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

# 3b. libzstd from source (always): the edge APK is an LTO build from an
# older gcc that newer toolchains refuse at link time.
cd "$ROOT"
if [ ! -d .deps/zstdsrc ]; then
    read -r zname zhash <<EOF
$(grep '^zstd-1.5.7.tar.gz ' "$LOCK")
EOF
    fetch_verified \
        "https://github.com/facebook/zstd/releases/download/v1.5.7/$zname" \
        "$DEPS/$zname" "$zhash"
    tar xzf "$DEPS/$zname"
    mv zstd-1.5.7 .deps/zstdsrc
fi
make -C .deps/zstdsrc/lib -j"$(nproc 2>/dev/null || echo 2)" libzstd.a >/dev/null
cp -f .deps/zstdsrc/lib/libzstd.a "$DEPS/lib/"

# 4. OpenSSL static: system lib if present, else the pinned source build.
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
        read -r oname ohash <<EOF
$(grep '^openssl-3.5.10.tar.gz ' "$LOCK")
EOF
        cd "$ROOT/.deps"
        [ -d ossrc ] || {
            fetch_verified \
                "https://distfiles.alpinelinux.org/distfiles/edge/$oname" \
                "$ROOT/$DEPS/$oname" "$ohash"
            tar xzf "$ROOT/$DEPS/$oname"
            mv "openssl-3.5.10" ossrc
        }
        cd ossrc
        ./Configure linux-x86_64 no-tests no-docs --openssldir=/etc/ssl
        make -j"$(nproc 2>/dev/null || echo 2)" build_libs
        cp -f libcrypto.a libssl.a ../lib/
    fi
fi

echo "deps ready: $(ls "$DEPS"/lib/*.a | wc -l) static libs in $DEPS/lib"