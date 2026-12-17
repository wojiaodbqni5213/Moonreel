# VGEmu C++17 core — 桌面构建（w64devkit / MinGW-w64 GCC）
# 用法（Git Bash）:
#   export PATH="/g/dev/w64devkit/bin:$PATH"
#   cd /g/VGEmu/core && make            # 产物 build/vgtest.exe
#   make clean

CC       ?= gcc
CXX      ?= g++
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra -Iinclude -Ithird_party/libwebp/src
LDFLAGS  ?= -lgdi32 -lpowrprof -municode

BUILD    := build
SRC      := src/cpz.cpp src/pb3.cpp src/pb2.cpp src/cvns_scene.cpp src/engine.cpp src/cmvs_engine.cpp src/ps2a_vm.cpp src/vm_save.cpp src/cmv.cpp src/cmvs_render.cpp src/audio.cpp src/zip.cpp src/library.cpp src/fsutil.cpp src/png.cpp src/image_filter.cpp src/archive.cpp src/xp3.cpp src/krkr_engine.cpp src/tjs2.cpp src/tjs2_vm.cpp src/jpeg.cpp src/webp.cpp src/krkr_host.cpp src/krkr_gdi_glyph.cpp src/kag_parser.cpp
CSRC     := third_party/stb_vorbis.c third_party/miniz.c
HDR      := $(wildcard include/vgemu/*.h)
# 第三方解压库：7-Zip LZMA SDK（7z/xz）与 unrar 7.0.9（rar，RARDLL 接口）
LZMA_C   := $(notdir $(wildcard third_party/lzma/*.c))
UNRAR_CPP := rar.cpp strlist.cpp strfn.cpp pathfn.cpp smallfn.cpp global.cpp file.cpp filefn.cpp filcreat.cpp archive.cpp arcread.cpp unicode.cpp system.cpp crypt.cpp crc.cpp rawread.cpp encname.cpp resource.cpp match.cpp timefn.cpp rdwrfn.cpp consio.cpp options.cpp errhnd.cpp rarvm.cpp secpassword.cpp rijndael.cpp getbits.cpp sha1.cpp sha256.cpp blake2s.cpp hash.cpp extinfo.cpp extract.cpp volume.cpp list.cpp find.cpp unpack.cpp headers.cpp threadpool.cpp rs16.cpp cmddata.cpp ui.cpp filestr.cpp scantree.cpp dll.cpp qopen.cpp
LZMA_OBJ := $(patsubst %.c,$(BUILD)/lzma/%.o,$(LZMA_C))
UNRAR_OBJ := $(patsubst %.cpp,$(BUILD)/unrar/%.o,$(UNRAR_CPP))
# libwebp 解码子集（dec/dsp/utils）
LIBWEBP_C := $(wildcard third_party/libwebp/src/dec/*.c third_party/libwebp/src/dsp/*.c third_party/libwebp/src/utils/*.c)
LIBWEBP_OBJ := $(patsubst third_party/libwebp/src/%.c,$(BUILD)/webp/%.o,$(LIBWEBP_C))
OBJ      := $(patsubst src/%.cpp,$(BUILD)/%.o,$(SRC)) $(patsubst third_party/%.c,$(BUILD)/%.o,$(CSRC)) $(LZMA_OBJ) $(UNRAR_OBJ) $(LIBWEBP_OBJ)
TEST_SRC := tests/test_core.cpp
TEST_OBJ := $(BUILD)/test_core.o
PLAYER_SRC := tools/player_win32.cpp
PLAYER_OBJ := $(BUILD)/player_win32.o
PLAYER_LDFLAGS ?= -lgdi32 -lwinmm -lshell32 -lcomdlg32 -lpowrprof -municode -mwindows

all: $(BUILD)/vgtest.exe $(BUILD)/vgplayer.exe

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/%.o: src/%.cpp $(HDR) | $(BUILD)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(BUILD)/krkr_host.o: src/krkr_natives.inc
$(BUILD)/tjs2_vm.o: src/tjs2_builtins.inc

$(BUILD)/%.o: third_party/%.c | $(BUILD)
	$(CC) -O2 -w -DMINIZ_NO_ZLIB_COMPATIBLE_NAMES -c $< -o $@

$(BUILD)/webp/%.o: third_party/libwebp/src/%.c | $(BUILD)
	@mkdir -p $(dir $@)
	$(CC) -O2 -w -Ithird_party/libwebp -Ithird_party/libwebp/src -c $< -o $@

$(BUILD)/lzma/%.o: third_party/lzma/%.c | $(BUILD)
	@mkdir -p $(BUILD)/lzma
	$(CC) -O2 -w -DZ7_ST -c $< -o $@

$(BUILD)/unrar/%.o: third_party/unrar/%.cpp | $(BUILD)
	@mkdir -p $(BUILD)/unrar
	$(CXX) -std=c++17 -O2 -w -DRARDLL -D_FILE_OFFSET_BITS=64 -c $< -o $@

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
