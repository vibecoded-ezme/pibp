# pibp build wrapper.
#
# Usage:
#   make                 build with the default configuration
#   make V=1             verbose build
#   make O=dir           build in dir instead of ./build
#   make install         install under $(DESTDIR)$(PREFIX)
#   make musl            build a static musl executable with Zig
#   make musl-clang      build a static musl executable with clang (MUSL_CROSS)
#   make install-musl    install the musl build
#   make install-musl-clang  install the clang musl build
#   make test            run the integration test suite
#   make test-api        run the public API tests
#   make clean           remove build outputs
#   make distclean       remove the build directories
#   make help            show this help
#
# Variables: V, O, JOBS, BUILD_TYPE, DESTDIR, PREFIX, TOOLCHAIN,
#            CROSS_COMPILE, ZIG, CLANG, CLANGXX, MUSL_CROSS, MUSL_TRIPLE,
#            STATIC, SHARED, NATIVE, LTO, MIMALLOC, MUSL_MIMALLOC,
#            FORCE_SCALAR, CMAKE_FLAGS_EXTRA.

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
MUSL_CLANG_O ?= build-musl-clang
BUILD_DIR ?= $(O)
MUSL_BUILD_DIR ?= $(MUSL_O)
MUSL_CLANG_BUILD_DIR ?= $(MUSL_CLANG_O)
BUILD_TYPE ?= Release
JOBS ?= $(shell getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)
DESTDIR ?=
PREFIX ?= $(HOME)/.local
TOOLCHAIN ?=
CROSS_COMPILE ?=
ZIG ?= zig
CLANG ?= clang
CLANGXX ?= clang++
MUSL_CROSS ?=
HOST_ARCH := $(shell uname -m 2>/dev/null || echo x86_64)
ifeq ($(filter aarch64 arm64,$(HOST_ARCH)),)
MUSL_DEFAULT_TRIPLE := $(if $(filter x86_64 amd64,$(HOST_ARCH)),x86_64-linux-musl,$(HOST_ARCH)-linux-musl)
else
MUSL_DEFAULT_TRIPLE := aarch64-linux-musl
endif
MUSL_TRIPLE ?= $(MUSL_DEFAULT_TRIPLE)
ifeq ($(OS),Windows_NT)
EXE := .exe
else
EXE :=
endif
export ZIG

STATIC ?= 0
SHARED ?= 1
NATIVE ?= 0
LTO ?= 0
MIMALLOC ?= 0
MUSL_MIMALLOC ?= 1
FORCE_SCALAR ?= 0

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
ifeq ($(SHARED),1)
CMAKE_FLAGS += -DPIBP_BUILD_SHARED=ON
else
CMAKE_FLAGS += -DPIBP_BUILD_SHARED=OFF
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
ifeq ($(FORCE_SCALAR),1)
CMAKE_FLAGS += -DPIBP_FORCE_SCALAR=ON
else
CMAKE_FLAGS += -DPIBP_FORCE_SCALAR=OFF
endif

.PHONY: all config configure install musl musl-clang install-musl install-musl-clang test test-api clean distclean help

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
	$(Q)MUSL_TRIPLE="$(MUSL_TRIPLE)" \
		$(MAKE) V=$(V) STATIC=1 MIMALLOC=$(MUSL_MIMALLOC) \
		TOOLCHAIN="$(abspath cmake/musl-zig.cmake)" \
		BUILD_DIR="$(MUSL_BUILD_DIR)" all

musl-clang:
	@if [ -z "$(MUSL_CROSS)" ]; then \
		echo "pibp: set MUSL_CROSS to a musl C++ toolchain root" >&2; \
		echo "      e.g. MUSL_CROSS=/path/to/x86_64-linux-musl-cross" >&2; \
		exit 2; \
	fi
	@if [ ! -d "$(MUSL_CROSS)/$(MUSL_TRIPLE)" ]; then \
		echo "pibp: $(MUSL_CROSS)/$(MUSL_TRIPLE) does not exist" >&2; \
		exit 2; \
	fi
	$(Q)CLANG="$(CLANG)" CLANGXX="$(CLANGXX)" \
		MUSL_CROSS="$(MUSL_CROSS)" MUSL_TRIPLE="$(MUSL_TRIPLE)" \
		$(MAKE) V=$(V) STATIC=1 MIMALLOC=$(MUSL_MIMALLOC) \
		TOOLCHAIN="$(abspath cmake/clang-musl.cmake)" \
		BUILD_DIR="$(MUSL_CLANG_BUILD_DIR)" all

install-musl: musl
	@printf '  INSTALL %s\n' "$(DESTDIR)$(PREFIX)"
	$(Q)DESTDIR="$(DESTDIR)" cmake --install "$(MUSL_BUILD_DIR)" \
		--prefix "$(PREFIX)" --component pibp

install-musl-clang: musl-clang
	@printf '  INSTALL %s\n' "$(DESTDIR)$(PREFIX)"
	$(Q)DESTDIR="$(DESTDIR)" cmake --install "$(MUSL_CLANG_BUILD_DIR)" \
		--prefix "$(PREFIX)" --component pibp

test: all
	@printf '  TEST    %s\n' "$(BUILD_DIR)/pibp$(EXE)"
	$(Q)python3 tests/integration.py "$(BUILD_DIR)/pibp$(EXE)"

test-api: all
	@printf '  TEST-API %s\n' "$(BUILD_DIR)"
	$(Q)cmake --build "$(BUILD_DIR)" --target pibp_test_api -j "$(JOBS)"

clean:
	@printf '  CLEAN   %s\n' "$(BUILD_DIR)"
	$(Q)if [ -d "$(BUILD_DIR)" ]; then \
		cmake --build "$(BUILD_DIR)" --target clean; \
	fi

distclean:
	@printf '  CLEAN   %s %s %s\n' "$(BUILD_DIR)" "$(MUSL_BUILD_DIR)" "$(MUSL_CLANG_BUILD_DIR)"
	$(Q)rm -rf "$(BUILD_DIR)" "$(MUSL_BUILD_DIR)" "$(MUSL_CLANG_BUILD_DIR)"

help:
	@echo 'pibp - parallel independent blocks for PNG'
	@echo ''
	@echo 'Usage: make [target] [VARIABLE=value ...]'
	@echo ''
	@echo 'Targets:'
	@printf '  %-20s %s\n' 'all' 'Build pibp (default)'
	@printf '  %-20s %s\n' 'config' 'Run CMake for $(BUILD_DIR)'
	@printf '  %-20s %s\n' 'install' 'Install under $(DESTDIR)$(PREFIX)'
	@printf '  %-20s %s\n' 'musl' 'Build a static musl executable with Zig'
	@printf '  %-20s %s\n' 'musl-clang' 'Build a static musl executable with clang'
	@printf '  %-20s %s\n' 'install-musl' 'Install the musl build'
	@printf '  %-20s %s\n' 'install-musl-clang' 'Install the clang musl build'
	@printf '  %-20s %s\n' 'test' 'Run the integration test suite'
	@printf '  %-20s %s\n' 'test-api' 'Run the public API tests'
	@printf '  %-20s %s\n' 'clean' 'Remove build outputs'
	@printf '  %-20s %s\n' 'distclean' 'Remove the build directories'
	@printf '  %-20s %s\n' 'help' 'Show this help'
	@echo ''
	@echo 'Variables:'
	@printf '  %-20s %s [%s]\n' 'V' 'Verbose build (1/0)' '$(V)'
	@printf '  %-20s %s [%s]\n' 'O' 'Build directory' '$(O)'
	@printf '  %-20s %s [%s]\n' 'MUSL_O' 'musl build directory' '$(MUSL_O)'
	@printf '  %-20s %s [%s]\n' 'MUSL_CLANG_O' 'clang musl build directory' '$(MUSL_CLANG_O)'
	@printf '  %-20s %s [%s]\n' 'JOBS' 'Parallel build jobs' '$(JOBS)'
	@printf '  %-20s %s [%s]\n' 'BUILD_TYPE' 'CMake build type' '$(BUILD_TYPE)'
	@printf '  %-20s %s [%s]\n' 'DESTDIR' 'Install staging directory' '$(DESTDIR)'
	@printf '  %-20s %s [%s]\n' 'PREFIX' 'Install prefix' '$(PREFIX)'
	@printf '  %-20s %s [%s]\n' 'TOOLCHAIN' 'CMake toolchain file' '$(if $(TOOLCHAIN),$(TOOLCHAIN),(none))'
	@printf '  %-20s %s [%s]\n' 'CROSS_COMPILE' 'Compiler prefix' '$(if $(CROSS_COMPILE),$(CROSS_COMPILE),(none))'
	@printf '  %-20s %s [%s]\n' 'ZIG' 'Zig executable for the musl build' '$(ZIG)'
	@printf '  %-20s %s [%s]\n' 'CLANG' 'clang executable for the clang musl build' '$(CLANG)'
	@printf '  %-20s %s [%s]\n' 'CLANGXX' 'clang++ executable for the clang musl build' '$(CLANGXX)'
	@printf '  %-20s %s [%s]\n' 'MUSL_CROSS' 'musl C++ cross toolchain root (clang)' '$(if $(MUSL_CROSS),$(MUSL_CROSS),(none))'
	@printf '  %-20s %s [%s]\n' 'MUSL_TRIPLE' 'musl target triple (Zig/clang)' '$(MUSL_TRIPLE)'
	@printf '  %-20s %s [%s]\n' 'STATIC' 'Fully static executable (1/0)' '$(STATIC)'
	@printf '  %-20s %s [%s]\n' 'SHARED' 'Build shared libpibp (1/0)' '$(SHARED)'
	@printf '  %-20s %s [%s]\n' 'NATIVE' 'Build with -march=native (1/0)' '$(NATIVE)'
	@printf '  %-20s %s [%s]\n' 'LTO' 'Link-time optimization (1/0)' '$(LTO)'
	@printf '  %-20s %s [%s]\n' 'MIMALLOC' 'Use mimalloc as the allocator (1/0)' '$(MIMALLOC)'
	@printf '  %-20s %s [%s]\n' 'MUSL_MIMALLOC' 'mimalloc for the musl build (1/0)' '$(MUSL_MIMALLOC)'
	@printf '  %-20s %s [%s]\n' 'FORCE_SCALAR' 'Disable SIMD row filtering/unfiltering (1/0)' '$(FORCE_SCALAR)'
	@printf '  %-20s %s [%s]\n' 'CMAKE_FLAGS_EXTRA' 'Extra CMake arguments' '$(CMAKE_FLAGS_EXTRA)'
	@echo ''
	@echo 'Examples:'
	@echo '  make'
	@echo '  make V=1 O=/tmp/pibp-build'
	@echo '  make STATIC=1'
	@echo '  make MIMALLOC=1'
	@echo '  make FORCE_SCALAR=1'
	@echo '  make musl'
	@echo '  make musl MUSL_MIMALLOC=0'
	@echo '  make musl-clang MUSL_CROSS=/path/to/x86_64-linux-musl-cross'
	@echo '  make install DESTDIR=/tmp/stage PREFIX=/usr'
	@echo '  make test'
	@echo '  make test-api'
