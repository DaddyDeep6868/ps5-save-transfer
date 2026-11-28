FROM ubuntu:24.04

RUN apt-get update -qq && apt-get install -y --no-install-recommends \
    make xxd unzip ca-certificates curl python3 \
    clang-18 llvm-18 lld-18 \
 && ln -sf /usr/bin/clang-18 /usr/bin/clang \
 && ln -sf /usr/bin/llvm-config-18 /usr/bin/llvm-config \
 && ln -sf /usr/bin/ld.lld-18 /usr/bin/ld.lld \
 && ln -sf /usr/bin/llvm-objcopy-18 /usr/bin/llvm-objcopy \
 && rm -rf /var/lib/apt/lists/*

RUN curl -fLsS -o /tmp/ps5-payload-sdk.zip \
    https://github.com/ps5-payload-dev/sdk/releases/latest/download/ps5-payload-sdk.zip \
 && unzip -q /tmp/ps5-payload-sdk.zip -d /opt \
 && rm -f /tmp/ps5-payload-sdk.zip

WORKDIR /src
