# pibp build wrapper around CMake.
#
#   make help             list targets and variables
#   make                  Release build in ./build
#   make STATIC=1         fully static executable
#   make install          install to $(PREFIX), default ~/.local
#   make test             run the integration test
#   make clean            remove object files and binaries
#   make distclean        remove the whole build directory

BUILD_DIR ?= build
BUILD_TYPE ?= Release
JOBS ?= $(shell getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)
PREFIX ?= $(HOME)/.local
TOOLCHAIN ?=

STATIC ?= 0
NATIVE ?= 0
LTO ?= 0

CMAKE_FLAGS := -DCMAKE_BUILD_TYPE=$(BUILD_TYPE)
ifneq ($(TOOLCHAIN),)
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

.PHONY: all configure install test clean distclean help

all: configure
	cmake --build "$(BUILD_DIR)" -j "$(JOBS)"

configure:
	cmake -S . -B "$(BUILD_DIR)" $(CMAKE_FLAGS) $(CMAKE_FLAGS_EXTRA)

install: all
	cmake --install "$(BUILD_DIR)" --prefix "$(PREFIX)" --component pibp

test: all
	python3 tests/integration.py "$(BUILD_DIR)/pibp"

clean:
	@if [ -d "$(BUILD_DIR)" ]; then \
		cmake --build "$(BUILD_DIR)" --target clean; \
	fi

distclean:
	rm -rf "$(BUILD_DIR)"

help:
	@printf '%s\n' \
		'pibp - parallel independent blocks for PNG' \
		'' \
		'Usage: make [target] [VARIABLE=value ...]'
	@printf '%s\n' '' 'Targets:'
	@printf '  %-18s %s\n' 'all' 'Build pibp (default)'
	@printf '  %-18s %s\n' 'configure' 'Run CMake for $(BUILD_DIR)'
	@printf '  %-18s %s\n' 'install' 'Install to $(PREFIX)'
	@printf '  %-18s %s\n' 'test' 'Run the integration test suite'
	@printf '  %-18s %s\n' 'clean' 'Remove build outputs'
	@printf '  %-18s %s\n' 'distclean' 'Remove $(BUILD_DIR) entirely'
	@printf '  %-18s %s\n' 'help' 'Show this help'
	@printf '%s\n' '' 'Variables (override with NAME=value):'
	@printf '  %-18s %-32s [%s]\n' 'BUILD_DIR' 'Build directory' '$(BUILD_DIR)'
	@printf '  %-18s %-32s [%s]\n' 'BUILD_TYPE' 'CMake build type' '$(BUILD_TYPE)'
	@printf '  %-18s %-32s [%s]\n' 'JOBS' 'Parallel build jobs' '$(JOBS)'
	@printf '  %-18s %-32s [%s]\n' 'PREFIX' 'Install prefix' '$(PREFIX)'
	@printf '  %-18s %-32s [%s]\n' 'TOOLCHAIN' 'CMake toolchain file' '$(if $(TOOLCHAIN),$(TOOLCHAIN),(none))'
	@printf '  %-18s %-32s [%s]\n' 'STATIC' 'Fully static executable (1/0)' '$(STATIC)'
	@printf '  %-18s %-32s [%s]\n' 'NATIVE' 'Build with -march=native (1/0)' '$(NATIVE)'
	@printf '  %-18s %-32s [%s]\n' 'LTO' 'Link-time optimization (1/0)' '$(LTO)'
	@printf '  %-18s %-32s [%s]\n' 'CMAKE_FLAGS_EXTRA' 'Extra CMake arguments' '$(CMAKE_FLAGS_EXTRA)'
	@printf '%s\n' '' 'Examples:'
	@printf '  %s\n' 'make'
	@printf '  %s\n' 'make STATIC=1'
	@printf '  %s\n' 'make install PREFIX=$$HOME/.local'
	@printf '  %s\n' 'make test'
