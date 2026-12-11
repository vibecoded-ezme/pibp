# pibp build wrapper.
#
# Usage:
#   make                 build with the default configuration
#   make V=1             verbose build
#   make O=dir           build in dir instead of ./build
#   make install         install under $(DESTDIR)$(PREFIX)
#   make musl            build a static musl executable with Zig
#   make install-musl    install the musl build
#   make test            run the integration test suite
#   make clean           remove build outputs
#   make distclean       remove the build directories
#   make help            show this help
#
# Variables: V, O, JOBS, BUILD_TYPE, DESTDIR, PREFIX, TOOLCHAIN,
#            CROSS_COMPILE, ZIG, STATIC, NATIVE, LTO, MIMALLOC,
#            MUSL_MIMALLOC, CMAKE_FLAGS_EXTRA.

V ?= 0
ifeq ($(V),1)
Q :=
BUILD_VERBOSE := --verbose
else
Q := @
BUILD_VERBOSE :=
endif

O ?= build
MUSL_O ?= build-musl
BUILD_DIR ?= $(O)
MUSL_BUILD_DIR ?= $(MUSL_O)
BUILD_TYPE ?= Release
JOBS ?= $(shell getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)
DESTDIR ?=
PREFIX ?= $(HOME)/.local
TOOLCHAIN ?=
CROSS_COMPILE ?=
ZIG ?= zig
export ZIG

STATIC ?= 0
NATIVE ?= 0
LTO ?= 0
MIMALLOC ?= 0
MUSL_MIMALLOC ?= 1

ifneq ($(CROSS_COMPILE),)
CC := $(CROSS_COMPILE)gcc
CXX := $(CROSS_COMPILE)g++
endif

CMAKE_FLAGS := -DCMAKE_BUILD_TYPE=$(BUILD_TYPE)
ifeq ($(TOOLCHAIN),)
CMAKE_FLAGS += -DCMAKE_C_COMPILER=$(CC) -DCMAKE_CXX_COMPILER=$(CXX)
else
CMAKE_FLAGS += -DCMAKE_TOOLCHAIN_FILE=$(TOOLCHAIN)
endif
ifeq ($(STATIC),1)
CMAKE_FLAGS += -DPIBP_STATIC=ON
else
CMAKE_FLAGS += -DPIBP_STATIC=OFF
endif
ifeq ($(NATIVE),1)
CMAKE_FLAGS += -DPIBP_NATIVE=ON
else
CMAKE_FLAGS += -DPIBP_NATIVE=OFF
endif
ifeq ($(LTO),1)
CMAKE_FLAGS += -DPIBP_LTO=ON
else
CMAKE_FLAGS += -DPIBP_LTO=OFF
endif
ifeq ($(MIMALLOC),1)
CMAKE_FLAGS += -DPIBP_MIMALLOC=ON
else
CMAKE_FLAGS += -DPIBP_MIMALLOC=OFF
endif

.PHONY: all config configure install musl install-musl test clean distclean help

all: config
	@printf '  BUILD   %s\n' "$(BUILD_DIR)"
	$(Q)cmake --build "$(BUILD_DIR)" -j "$(JOBS)" $(BUILD_VERBOSE)

config:
	@printf '  CONFIG  %s\n' "$(BUILD_DIR)"
	$(Q)cmake -S . -B "$(BUILD_DIR)" $(CMAKE_FLAGS) $(CMAKE_FLAGS_EXTRA)

configure: config

install: all
	@printf '  INSTALL %s\n' "$(DESTDIR)$(PREFIX)"
	$(Q)DESTDIR="$(DESTDIR)" cmake --install "$(BUILD_DIR)" \
		--prefix "$(PREFIX)" --component pibp

musl:
	$(Q)$(MAKE) V=$(V) STATIC=1 MIMALLOC=$(MUSL_MIMALLOC) \
		TOOLCHAIN="$(abspath cmake/musl-zig.cmake)" \
		BUILD_DIR="$(MUSL_BUILD_DIR)" all

install-musl: musl
	@printf '  INSTALL %s\n' "$(DESTDIR)$(PREFIX)"
	$(Q)DESTDIR="$(DESTDIR)" cmake --install "$(MUSL_BUILD_DIR)" \
		--prefix "$(PREFIX)" --component pibp

test: all
	@printf '  TEST    %s\n' "$(BUILD_DIR)/pibp"
	$(Q)python3 tests/integration.py "$(BUILD_DIR)/pibp"

clean:
	@printf '  CLEAN   %s\n' "$(BUILD_DIR)"
	$(Q)if [ -d "$(BUILD_DIR)" ]; then \
		cmake --build "$(BUILD_DIR)" --target clean; \
	fi

distclean:
	@printf '  CLEAN   %s %s\n' "$(BUILD_DIR)" "$(MUSL_BUILD_DIR)"
	$(Q)rm -rf "$(BUILD_DIR)" "$(MUSL_BUILD_DIR)"

help:
	@echo 'pibp - parallel independent blocks for PNG'
	@echo ''
	@echo 'Usage: make [target] [VARIABLE=value ...]'
	@echo ''
	@echo 'Targets:'
	@printf '  %-16s %s\n' 'all' 'Build pibp (default)'
	@printf '  %-16s %s\n' 'config' 'Run CMake for $(BUILD_DIR)'
	@printf '  %-16s %s\n' 'install' 'Install under $(DESTDIR)$(PREFIX)'
	@printf '  %-16s %s\n' 'musl' 'Build a static musl executable with Zig'
	@printf '  %-16s %s\n' 'install-musl' 'Install the musl build'
	@printf '  %-16s %s\n' 'test' 'Run the integration test suite'
	@printf '  %-16s %s\n' 'clean' 'Remove build outputs'
	@printf '  %-16s %s\n' 'distclean' 'Remove $(BUILD_DIR) and $(MUSL_BUILD_DIR)'
	@printf '  %-16s %s\n' 'help' 'Show this help'
	@echo ''
	@echo 'Variables:'
	@printf '  %-16s %s [%s]\n' 'V' 'Verbose build (1/0)' '$(V)'
	@printf '  %-16s %s [%s]\n' 'O' 'Build directory' '$(O)'
	@printf '  %-16s %s [%s]\n' 'MUSL_O' 'musl build directory' '$(MUSL_O)'
	@printf '  %-16s %s [%s]\n' 'JOBS' 'Parallel build jobs' '$(JOBS)'
	@printf '  %-16s %s [%s]\n' 'BUILD_TYPE' 'CMake build type' '$(BUILD_TYPE)'
	@printf '  %-16s %s [%s]\n' 'DESTDIR' 'Install staging directory' '$(DESTDIR)'
	@printf '  %-16s %s [%s]\n' 'PREFIX' 'Install prefix' '$(PREFIX)'
	@printf '  %-16s %s [%s]\n' 'TOOLCHAIN' 'CMake toolchain file' '$(if $(TOOLCHAIN),$(TOOLCHAIN),(none))'
	@printf '  %-16s %s [%s]\n' 'CROSS_COMPILE' 'Compiler prefix' '$(if $(CROSS_COMPILE),$(CROSS_COMPILE),(none))'
	@printf '  %-16s %s [%s]\n' 'ZIG' 'Zig executable for the musl build' '$(ZIG)'
	@printf '  %-16s %s [%s]\n' 'STATIC' 'Fully static executable (1/0)' '$(STATIC)'
	@printf '  %-16s %s [%s]\n' 'NATIVE' 'Build with -march=native (1/0)' '$(NATIVE)'
	@printf '  %-16s %s [%s]\n' 'LTO' 'Link-time optimization (1/0)' '$(LTO)'
	@printf '  %-16s %s [%s]\n' 'MIMALLOC' 'Use mimalloc as the allocator (1/0)' '$(MIMALLOC)'
	@printf '  %-16s %s [%s]\n' 'MUSL_MIMALLOC' 'mimalloc for the musl build (1/0)' '$(MUSL_MIMALLOC)'
	@printf '  %-16s %s [%s]\n' 'CMAKE_FLAGS_EXTRA' 'Extra CMake arguments' '$(CMAKE_FLAGS_EXTRA)'
	@echo ''
	@echo 'Examples:'
	@echo '  make'
	@echo '  make V=1 O=/tmp/pibp-build'
	@echo '  make STATIC=1'
	@echo '  make MIMALLOC=1'
	@echo '  make musl'
	@echo '  make musl MUSL_MIMALLOC=0'
	@echo '  make install DESTDIR=/tmp/stage PREFIX=/usr'
	@echo '  make test'
