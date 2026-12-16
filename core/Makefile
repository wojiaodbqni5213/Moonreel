# VGEmu C++17 core — 桌面构建（w64devkit / MinGW-w64 GCC）
# 用法（Git Bash）:
#   export PATH="/g/dev/w64devkit/bin:$PATH"
#   cd /g/VGEmu/core && make            # 产物 build/vgtest.exe
#   make clean

CC       ?= gcc
CXX      ?= g++
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra -Iinclude
LDFLAGS  ?= -lgdi32 -municode

BUILD    := build
SRC      := src/cpz.cpp src/pb3.cpp src/engine.cpp src/cmvs_engine.cpp src/ps2a_vm.cpp src/vm_save.cpp src/cmv.cpp src/cmvs_render.cpp src/audio.cpp src/zip.cpp src/library.cpp src/fsutil.cpp src/png.cpp src/image_filter.cpp
CSRC     := third_party/stb_vorbis.c third_party/miniz.c
HDR      := $(wildcard include/vgemu/*.h)
OBJ      := $(patsubst src/%.cpp,$(BUILD)/%.o,$(SRC)) $(patsubst third_party/%.c,$(BUILD)/%.o,$(CSRC))
TEST_SRC := tests/test_core.cpp
TEST_OBJ := $(BUILD)/test_core.o
PLAYER_SRC := tools/player_win32.cpp
PLAYER_OBJ := $(BUILD)/player_win32.o
PLAYER_LDFLAGS ?= -lgdi32 -lwinmm -lshell32 -lcomdlg32 -municode -mwindows

all: $(BUILD)/vgtest.exe $(BUILD)/vgplayer.exe

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/%.o: src/%.cpp $(HDR) | $(BUILD)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(BUILD)/%.o: third_party/%.c | $(BUILD)
	$(CC) -O2 -w -DMINIZ_NO_ZLIB_COMPATIBLE_NAMES -c $< -o $@

$(BUILD)/test_core.o: $(TEST_SRC) $(HDR) | $(BUILD)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(BUILD)/player_win32.o: $(PLAYER_SRC) $(HDR) | $(BUILD)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(BUILD)/vgtest.exe: $(OBJ) $(TEST_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS)

$(BUILD)/vgplayer.exe: $(OBJ) $(PLAYER_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(PLAYER_LDFLAGS)

clean:
	rm -rf $(BUILD)

.PHONY: all clean
