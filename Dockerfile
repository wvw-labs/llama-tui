# syntax=docker/dockerfile:1
#
# Build llama-tui and llama-stats as fully static (musl, static-PIE) binaries.
# The build stage mirrors what scripts/fetch-deps.sh expects: Alpine with the
# static libraries installed system-wide (openssl-libs-static provides
# /usr/lib/libssl.a + libcrypto.a, so OpenSSL is not compiled from source);
# `make deps` picks them up from /usr/lib and only has to build libpsl.
#
#   docker build -t llama-tui .
#   docker run --rm -it --network=host llama-tui http://127.0.0.1:8080
#   docker run --rm -it --entrypoint llama-stats llama-tui   # dashboard
# (the default URL 127.0.0.1:8080 is the container itself - pass the server
#  URL as argument or LLAMA_TUI_URL, or use --network=host)

FROM alpine:3.25 AS build

# build-base: gcc/g++/make/ar; perl: fallback for the OpenSSL source build;
# curl: used by scripts/fetch-deps.sh. The *-static/-dev packages provide the
# .a files and headers that go into .deps/lib and .deps/x/usr/include.
RUN apk add --no-cache \
        build-base make perl curl \
        curl-static curl-dev \
        openssl-libs-static \
        zlib-static zstd-static c-ares-dev \
        libidn2-static libunistring-static libpsl-static \
        nghttp2-static brotli-static

WORKDIR /src

# .deps (if present in the build context) is reused by `make deps`, which is
# idempotent: it only fills in what is missing.
COPY . .

RUN make deps && make -j"$(nproc)" release

# Test stage: runs the whole suite (make test) in the build environment.
# CI builds --target test so a red suite fails the pipeline.
# imagemagick + imagemagick-webp: the TUI image tests generate test fixtures
# with `magick` and the app's webp->png conversion path needs a real converter
# present. Alpine ships the WebP coder as a separate subpackage (the base
# imagemagick package has no libwebp), so it must be listed explicitly.
FROM build AS test
# py3-cryptography: the TLS suites (tui_tls_test, tui_cabundle_runtime_test)
# generate certs at runtime and SKIP without it.
RUN apk add --no-cache python3 py3-cryptography imagemagick imagemagick-webp
RUN make test

# Runtime image: the binaries are static (no runtime libs needed); only the
# CA bundle is required for https:// (statically linked OpenSSL).
FROM alpine:3.25

RUN apk add --no-cache ca-certificates

COPY --from=build /src/llama-tui   /usr/local/bin/llama-tui
COPY --from=build /src/llama-stats /usr/local/bin/llama-stats

ENTRYPOINT ["llama-tui"]
CMD []