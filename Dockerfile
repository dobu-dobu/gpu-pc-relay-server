# GPU PC Relay Server (C++) — multi-arch cross build container
# Runs natively on the host arch (arm64 on Apple Silicon). Foreign-arch
# *target* binaries run through qemu binfmt registered in the podman machine.
FROM debian:trixie

RUN apt-get update && apt-get install -y --no-install-recommends \
      ca-certificates make python3 file xz-utils curl \
    && rm -rf /var/lib/apt/lists/*

# zig: one toolchain for every cross target (static musl for Linux,
# mingw-w64 for Windows incl. aarch64, which Debian does not package).
# x86_64 zig aborts under qemu TCG (Rosetta off on podman machine), so the
# build container stays on the host arch.
ARG ZIG_VERSION=0.13.0
ARG TARGETARCH
RUN case "${TARGETARCH:-amd64}" in \
      arm64) ZIGDIR=zig-linux-aarch64 ;; \
      amd64) ZIGDIR=zig-linux-x86_64 ;; \
      *) echo "unsupported build arch: ${TARGETARCH}" >&2; exit 1 ;; \
    esac && \
    curl -fsSLo /tmp/zig.tar.xz \
      "https://ziglang.org/download/${ZIG_VERSION}/${ZIGDIR}-${ZIG_VERSION}.tar.xz" \
    && mkdir -p /opt/zig \
    && tar -xJf /tmp/zig.tar.xz -C /opt/zig --strip-components=1 \
    && rm -f /tmp/zig.tar.xz \
    && ln -s /opt/zig/zig /usr/local/bin/zig \
    && zig version

WORKDIR /src
ENTRYPOINT ["/src/build.sh"]
