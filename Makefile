# GPU PC Relay Server (C++) — size-optimized multi-arch build
#
# Native:            make macos-arm64
# Full matrix:       make all            (run inside the build container)
# Each arch builds into  bin/<arch>/gpu_pc_relay_server[.exe]
#
# The container build (Dockerfile + compose.yaml) runs:  ./build.sh <arch|all>
#
# Toolchains:
#   macos-arm64   native clang++ (host only)
#   linux-*       zig c++ -> static musl: one self-contained binary per arch
#   windows-*     zig c++ -> mingw-w64 (zig ships the aarch64 Windows target;
#                 Debian has no g++-mingw-w64-aarch64)
#
# Flags prefer SIZE over speed: -Os, LTO, dead-code stripping, no unwinder
# tables, static CRT, link-time section GC (-Wl,--gc-sections), stripped.

SRCS := src/main.cpp src/net.cpp src/config.cpp src/controller.cpp \
        src/http.cpp src/server.cpp
BIN  := bin
NAME := gpu_pc_relay_server

CXXFLAGS_BASE := -std=c++17 -Os -pipe -flto -fno-rtti \
                 -fno-asynchronous-unwind-tables -fno-unwind-tables \
                 -ffunction-sections -fdata-sections -fvisibility=hidden \
                 -Wall -Wextra -Wno-unused-parameter

ZIG_LD := -static -s -Wl,--gc-sections
WIN_LD := -static -s -Wl,--gc-sections
MAC_LD := -Wl,-dead_strip

TARGETS := macos-arm64 linux-arm64 linux-amd64 linux-armv7 linux-mips \
            linux-mipsle windows-arm64 windows-amd64

.PHONY: all clean $(TARGETS)
all: $(TARGETS)

# ---- macOS (native, host only) -----------------------------------------
macos-arm64: COMP := clang++
macos-arm64: LD_FLAGS := $(MAC_LD)
macos-arm64: POSTPROC := strip -x $@
macos-arm64: LIBS := -pthread
macos-arm64: $(BIN)/macos-arm64/$(NAME)

# ---- Linux (zig: static musl; runs on any distro incl. Alpine) ----------
linux-arm64: COMP := zig c++
linux-arm64: TGT_FLAGS := -target aarch64-linux-musl
linux-arm64: LD_FLAGS := $(ZIG_LD)
linux-arm64: $(BIN)/linux-arm64/$(NAME)

linux-amd64: COMP := zig c++
linux-amd64: TGT_FLAGS := -target x86_64-linux-musl
linux-amd64: LD_FLAGS := $(ZIG_LD)
linux-amd64: $(BIN)/linux-amd64/$(NAME)

linux-armv7: COMP := zig c++
linux-armv7: TGT_FLAGS := -target arm-linux-musleabihf
linux-armv7: LD_FLAGS := $(ZIG_LD)
linux-armv7: $(BIN)/linux-armv7/$(NAME)

linux-mips: COMP := zig c++
linux-mips: TGT_FLAGS := -target mips-linux-musl -mcpu=mips32r2 -msoft-float
linux-mips: LD_FLAGS := $(ZIG_LD)
linux-mips: $(BIN)/linux-mips/$(NAME)

linux-mipsle: COMP := zig c++
linux-mipsle: TGT_FLAGS := -target mipsel-linux-musl -mcpu=mips32r2 -msoft-float
linux-mipsle: LD_FLAGS := $(ZIG_LD)
linux-mipsle: $(BIN)/linux-mipsle/$(NAME)

# ---- Windows (zig mingw-w64) ---------------------------------------------
windows-amd64: COMP := zig c++
windows-amd64: TGT_FLAGS := -target x86_64-windows-gnu -DWIN32_LEAN_AND_MEAN
windows-amd64: LD_FLAGS := $(WIN_LD)
windows-amd64: LIBS := -lws2_32
windows-amd64: $(BIN)/windows-amd64/$(NAME).exe

windows-arm64: COMP := zig c++
windows-arm64: TGT_FLAGS := -target aarch64-windows-gnu -DWIN32_LEAN_AND_MEAN
windows-arm64: LD_FLAGS := $(WIN_LD)
windows-arm64: LIBS := -lws2_32
windows-arm64: $(BIN)/windows-arm64/$(NAME).exe

# Generic link rule.
$(BIN)/%/$(NAME): $(SRCS)
	@mkdir -p $(dir $@)
	$(COMP) $(CXXFLAGS_BASE) $(TGT_FLAGS) $(LD_FLAGS) -o $@ $(SRCS) $(LIBS)

$(BIN)/%/$(NAME).exe: $(SRCS)
	@mkdir -p $(dir $@)
	$(COMP) $(CXXFLAGS_BASE) $(TGT_FLAGS) $(LD_FLAGS) -o $@ $(SRCS) $(LIBS)

clean:
	rm -rf $(BIN)
