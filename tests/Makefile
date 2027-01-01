# Prefer clang++-18 when installed because Ubuntu llvm-20 PS5 toolchain lacks Linux ASan runtime.
ifeq ($(origin CXX),default)
CXX := $(shell command -v clang++-18 >/dev/null 2>&1 && echo clang++-18 || echo clang++)
endif
ROOT := ..
BUILD ?= $(or $(TMPDIR),/tmp)/vimodloader_tests
TEST_OUT_DIR ?= /home/emma/ps5dev/tmp/vironman_renders

# Note: -fno-sanitize=function suppresses Clang-18 RTTI type-identity noise when calling
# PE IAT void* wrappers whose internal structs live in per-TU anonymous namespaces;
# full ASan + all other UBSan checks remain strictly enabled.
CXXFLAGS := -std=c++17 -O2 -msse4.1 -fshort-wchar -fdeclspec \
            -fsanitize=address,undefined -fno-sanitize=function -fno-omit-frame-pointer \
            -Wall -Wextra \
            -I$(ROOT)/port/pe -I$(ROOT)/port/rt -I$(ROOT)/port/win32 -I$(ROOT)/port/web \
            -I$(ROOT)/host/core -I$(ROOT)/host/ui \
            -I$(ROOT)/ref/vise/sdk/include -I$(ROOT)/ref/vise/core/include

LDFLAGS := -fsanitize=address,undefined -fno-sanitize=function -lpthread -lz -lm

# Pick up modular port/pe/d3d12/*.cpp automatically alongside win_d3d12.cpp
D3D12_SRCS := $(ROOT)/port/pe/win_d3d12.cpp $(wildcard $(ROOT)/port/pe/d3d12/*.cpp)

PC_IRONMAN_SRCS := \
	test_pc_ironman.cpp \
	$(ROOT)/port/pe/pc_ironman.cpp \
	$(ROOT)/port/pe/pc_world.cpp

WIN32_COMPAT_SRCS := \
	test_win32_compat.cpp \
	$(ROOT)/port/pe/win_gdi.cpp \
	$(ROOT)/port/pe/win_usp10.cpp \
	$(ROOT)/port/pe/win_input.cpp \
	$(ROOT)/port/pe/win_xaudio.cpp \
	$(ROOT)/port/pe/win_path.cpp \
	$(ROOT)/port/pe/win_resource.cpp \
	$(ROOT)/port/pe/win_text.cpp \
	$(ROOT)/port/pe/win_absent.cpp \
	$(ROOT)/port/web/base.cpp \
	$(ROOT)/port/web/raster.cpp \
	$(ROOT)/port/web/font.cpp

D3D12_RENDER_SRCS := \
	test_d3d12_render.cpp \
	$(D3D12_SRCS) \
	$(ROOT)/host/ui/d3d_overlay.cpp \
	$(ROOT)/host/ui/bc7.cpp \
	$(ROOT)/port/web/base.cpp \
	$(ROOT)/port/web/raster.cpp \
	$(ROOT)/port/web/font.cpp

SCENE_DEPTH_SRCS := \
	test_scene_depth.cpp \
	$(ROOT)/host/ui/scene_depth.cpp

BINS := $(BUILD)/test_pc_ironman $(BUILD)/test_win32_compat $(BUILD)/test_d3d12_render $(BUILD)/test_scene_depth

.PHONY: all build run clean

all: build

build: $(BINS)

$(BUILD):
	@mkdir -p $(BUILD)

$(BUILD)/test_pc_ironman: $(PC_IRONMAN_SRCS) test_harness.h | $(BUILD)
	$(CXX) $(CXXFLAGS) $(PC_IRONMAN_SRCS) -o $@ $(LDFLAGS)

$(BUILD)/test_win32_compat: $(WIN32_COMPAT_SRCS) test_harness.h | $(BUILD)
	$(CXX) $(CXXFLAGS) $(WIN32_COMPAT_SRCS) -o $@ $(LDFLAGS)

$(BUILD)/test_d3d12_render: $(D3D12_RENDER_SRCS) test_harness.h | $(BUILD)
	$(CXX) $(CXXFLAGS) $(D3D12_RENDER_SRCS) -o $@ $(LDFLAGS)

$(BUILD)/test_scene_depth: $(SCENE_DEPTH_SRCS) $(ROOT)/host/ui/scene_depth.h $(ROOT)/host/ui/texobj.h | $(BUILD)
	$(CXX) $(CXXFLAGS) $(SCENE_DEPTH_SRCS) -o $@ $(LDFLAGS)

run: build
	@mkdir -p "$(TEST_OUT_DIR)"
	@echo "================================================================"
	@echo "Running test_pc_ironman (ASan + UBSan)..."
	@echo "================================================================"
	UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 VI_REPO_DIR="$(abspath $(ROOT))" "$(BUILD)/test_pc_ironman"
	@echo "================================================================"
	@echo "Running test_win32_compat (ASan + UBSan)..."
	@echo "================================================================"
	UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 VI_REPO_DIR="$(abspath $(ROOT))" "$(BUILD)/test_win32_compat"
	@echo "================================================================"
	@echo "Running test_d3d12_render (ASan + UBSan) -> $(TEST_OUT_DIR)..."
	@echo "================================================================"
	UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 VI_REPO_DIR="$(abspath $(ROOT))" TEST_OUT_DIR="$(TEST_OUT_DIR)" "$(BUILD)/test_d3d12_render" "$(TEST_OUT_DIR)"
	@echo "================================================================"
	@echo "Running test_scene_depth (ASan + UBSan)..."
	@echo "================================================================"
	UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 VI_REPO_DIR="$(abspath $(ROOT))" "$(BUILD)/test_scene_depth"

clean:
	rm -rf $(BUILD)
