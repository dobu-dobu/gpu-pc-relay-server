#!/bin/sh
# Build OpenWrt-targeted binaries with the official OpenWrt SDK.
#
# Enable by setting OPENWRT_ARCHES (comma/space separated: arm64, amd64,
# armv7, mips, mipsle) and OPENWRT_VERSION (e.g. 24.10.0) in .env, then:
#   podman-compose run --rm openwrt
#
# Output: bin/openwrt-<arch>/gpu_pc_relay_server — dynamically linked
# against the target's musl libc with a static libc++ (the standard OpenWrt
# linking model; only libc is a runtime dependency).
set -eu
cd /src

if [ -z "${OPENWRT_ARCHES:-}" ]; then
  echo "OPENWRT_ARCHES is not set — nothing to do (see .env)."
  exit 0
fi
if [ -z "${OPENWRT_VERSION:-}" ]; then
  echo "OPENWRT_VERSION must be set when OPENWRT_ARCHES is set (e.g. 24.10.0)." >&2
  exit 1
fi

BASE="https://downloads.openwrt.org/releases/${OPENWRT_VERSION}/targets"
SRCS="src/main.cpp src/net.cpp src/config.cpp src/controller.cpp src/http.cpp src/server.cpp"
# -fno-exceptions: OpenWrt's 32-bit toolchains ship unwind support only in
# the shared libgcc_s (no libgcc_eh.a), so static C++ EH cannot link. The
# code parses all input exception-free (strtod/strtol), so behavior is
# identical; remote input never reaches a throwing path.
CXXFLAGS="-std=c++17 -Os -pipe -flto -fno-exceptions -fno-rtti -fno-asynchronous-unwind-tables
          -fno-unwind-tables -ffunction-sections -fdata-sections
          -fvisibility=hidden -Wall -Wextra -Wno-unused-parameter"

for ARCH in $(printf '%s' "$OPENWRT_ARCHES" | tr ',' ' '); do
  case "$ARCH" in
    # aarch64/generic exists up to 23.05; armsr/armv8 from 24.10 on.
    arm64)  CANDIDATES="armsr/armv8 aarch64/generic" ;;
    # arm/cortex-a7_neon-vfpv4 (23.05) vs armsr/armv7 (24.10).
    armv7)  CANDIDATES="armsr/armv7 arm/cortex-a7_neon-vfpv4" ;;
    amd64)  CANDIDATES="x86/64" ;;
    # OpenWrt has no generic mips target; use the flagship router SDKs
    # (both 24kc ABI). Only available up to 23.05.x (dropped in 24.10).
    mips)   CANDIDATES="ath79/generic" ;;
    mipsle) CANDIDATES="ramips/mt7621" ;;
    *) echo "openwrt: unknown arch '$ARCH' (arm64|amd64|armv7|mips|mipsle)" >&2; exit 1 ;;
  esac

  # Discover the SDK tarball via the target's sha256sums index (directory
  # listings are disabled; the gcc version is baked into the filename, and
  # the archive is .tar.xz on 23.05, .tar.zst on 24.10).
  NAME=""
  for T in $CANDIDATES; do
    DIR="$BASE/$T"
    NAME=$(curl -fsSL "$DIR/sha256sums" | grep -o 'openwrt-sdk-[^ ]*Linux-x86_64\.tar\.\(xz\|zst\)' | head -1)
    [ -n "$NAME" ] && break
  done
  [ -n "$NAME" ] || { echo "openwrt: no SDK for '$ARCH' at $BASE (check OPENWRT_VERSION)" >&2; exit 1; }

  mkdir -p /cache
  if [ ! -f "/cache/$NAME" ]; then
    echo "downloading $DIR/$NAME ..."
    curl -fL --retry 3 -o "/cache/$NAME.part" "$DIR/$NAME"
    mv "/cache/$NAME.part" "/cache/$NAME"
  fi

  # Toolchain wrappers hard-code /openwrt, so the SDK is extracted there.
  find /openwrt -mindepth 1 -maxdepth 1 -exec rm -rf {} +
  echo "extracting SDK ($ARCH) ..."
  case "$NAME" in
    *.tar.zst) tar -x --zstd -f "/cache/$NAME" -C /openwrt --strip-components=1 ;;
    *)         tar -xJf "/cache/$NAME" -C /openwrt --strip-components=1 ;;
  esac

  # Directory is named by the *target* triple, e.g.
  # staging_dir/toolchain-aarch64_generic_gcc-13.3.0_musl/bin/aarch64-openwrt-linux-g++
  CXX=""
  for f in /openwrt/staging_dir/toolchain-*_gcc-*/bin/*-g++; do
    [ -x "$f" ] || continue
    case "$f" in *musl-g++) continue ;; esac
    CXX="$f"
    break
  done
  [ -n "$CXX" ] || { echo "openwrt: no g++ in SDK toolchain" >&2; exit 1; }
  # 32-bit targets need libatomic for 8-byte atomics.
  ATOMIC=""
  case "$ARCH" in armv7|mips|mipsle) ATOMIC=-latomic ;; esac

  echo "building openwrt-$ARCH with $CXX"
  mkdir -p "bin/openwrt-$ARCH"
  # 共有リンク（OpenWrt 公式の C++ パッケージと同じ）。OpenWrt の
  # ツールチェーンは C++ の unwind support を共有 libgcc_s にしか含まず
  # （libgcc_eh.a を同梱しない）-static では __cxa_*/_Unwind_* が解決できない。
  # 端末側の実行時依存: libstdcpp + libgcc1（opkg install）。
  # musl libc と dyn 連携の ld-musl は OpenWrt 標準搭載。
  # shellcheck disable=SC2086
  "$CXX" $CXXFLAGS \
      -Wl,--gc-sections -s \
      -o "bin/openwrt-$ARCH/gpu_pc_relay_server" $SRCS -pthread $ATOMIC
  ls -l "bin/openwrt-$ARCH/"
done
