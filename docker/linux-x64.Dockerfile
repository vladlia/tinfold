# Reference environment for the linux-x64 target (docs/LINUX-X64.md §7.1).

# The same clang for the machine that builds the image. On an ARM host it compiles
# for x86-64 without emulation, which is about 20 times faster. /native holds the
# program, its libraries and their loader, at the paths where the loader looks.
FROM --platform=$BUILDPLATFORM ubuntu:24.04@sha256:541f4bc68ba6724c7bbf055e3f8e9fd1be134f690a5521a22e7904249ed82f09 AS native
RUN apt-get update && apt-get install -y --no-install-recommends clang-18 \
    && rm -rf /var/lib/apt/lists/* \
    && mkdir -p /native/opt/native-clang \
    && cp -L /usr/bin/clang-18 /native/opt/native-clang/clang \
    && if [ "$(uname -m)" != x86_64 ]; then \
        ldd /usr/bin/clang-18 | grep -o '/[^ ]*' | sed 's|^/lib/|/usr/lib/|' | xargs -I{} cp -L --parents {} /native; \
    fi

FROM ubuntu:24.04@sha256:541f4bc68ba6724c7bbf055e3f8e9fd1be134f690a5521a22e7904249ed82f09
RUN apt-get update && apt-get install -y --no-install-recommends \
        binutils build-essential ca-certificates clang-18 curl file git \
        libc6-dev lld-18 llvm-18 python3 rsync time \
    && rm -rf /var/lib/apt/lists/* \
    && ln -s /usr/bin/ld.lld-18 /usr/local/bin/ld.lld
COPY --from=native /native/ /
COPY linux-x64-clang.sh /usr/local/bin/clang
RUN ln -s /usr/local/bin/clang /usr/local/bin/cc
# The layers can be of different days. Both have to be the same clang.
RUN test "$(clang --version | head -1)" = "$(clang-18 --version | head -1)"
# evals/mainline/tooling/diag_fmt_write.expect needs a user that file modes bind.
RUN userdel --remove ubuntu && useradd --create-home --uid 1000 tinfold \
    && mkdir /work /shared-cache && chown tinfold:tinfold /work /shared-cache
USER tinfold
WORKDIR /work
