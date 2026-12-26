# VGEmu C++17 core — 桌面构建（w64devkit / MinGW-w64 GCC）
# 用法（Git Bash）:
#   export PATH="/g/dev/w64devkit/bin:$PATH"
#   cd /g/VGEmu/core && make            # 产物 build/vgtest.exe
#   make clean

CC       ?= gcc
CXX      ?= g++
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra -Iinclude -Ithird_party/libwebp/src -Ithird_party/edge264 -Ithird_party/ogg/include -Ithird_party/theora/include -Ithird_party/opus/include
LDFLAGS  ?= -lgdi32 -lpowrprof -municode

BUILD    := build
SRC      := src/cpz.cpp src/pb3.cpp src/pb2.cpp src/cvns_scene.cpp src/engine.cpp src/cmvs_engine.cpp src/ps2a_vm.cpp src/vm_save.cpp src/cmv.cpp src/cmvs_render.cpp src/audio.cpp src/zip.cpp src/library.cpp src/fsutil.cpp src/png.cpp src/image_filter.cpp src/archive.cpp src/xp3.cpp src/hxv4.cpp src/krkr_engine.cpp src/tjs2.cpp src/tjs2_vm.cpp src/jpeg.cpp src/webp.cpp src/krkr_host.cpp src/krkr_gdi_glyph.cpp src/kag_parser.cpp src/image_io.cpp src/soft_surface.cpp src/nsa.cpp src/ons_engine.cpp src/tyrano_engine.cpp src/pfs.cpp src/artemis_engine.cpp src/mp4_video.cpp src/ogv_video.cpp src/generic_engine.cpp src/cs2_format.cpp src/cs2_engine.cpp src/siglus_format.cpp src/siglus_engine.cpp src/sys35_ain.cpp src/sys35_ald.cpp src/sys35_cg.cpp src/sys35_engine.cpp src/sys35_vm.cpp src/sys35_vm2.cpp src/sys35_vm3.cpp src/sys4_ain.cpp src/sys4_archive.cpp src/sys4_vm.cpp src/sys4_hll.cpp src/sys4_engine.cpp src/krkrz_names.cpp src/krkrz_psb.cpp src/krkrz_engine.cpp src/overlay.cpp src/bgi_engine.cpp src/pac_engine.cpp src/evb.cpp src/game_config.cpp src/chihanapack.cpp src/advhd_engine.cpp src/sys35_fm.cpp src/yuris_engine.cpp src/renpy_engine.cpp src/haison_engine.cpp src/qlie_engine.cpp src/blackcyc_engine.cpp src/wmv_mf.cpp src/mpeg_video.cpp src/bmv_video.cpp src/audio_codecs.cpp src/webm_demux.cpp src/tanuki_engine.cpp src/leaf_engine.cpp src/silkyplus_engine.cpp src/game_store.cpp src/system3_engine.cpp src/moonstone_engine.cpp src/patch_plan.cpp
CSRC     := third_party/stb_vorbis.c third_party/miniz.c
HDR      := $(wildcard include/vgemu/*.h) $(wildcard third_party/ymfm/*.h)
# 第三方解压库：7-Zip LZMA SDK（7z/xz）与 unrar 7.0.9（rar，RARDLL 接口）
LZMA_C   := $(notdir $(wildcard third_party/lzma/*.c))
UNRAR_CPP := rar.cpp strlist.cpp strfn.cpp pathfn.cpp smallfn.cpp global.cpp file.cpp filefn.cpp filcreat.cpp archive.cpp arcread.cpp unicode.cpp system.cpp crypt.cpp crc.cpp rawread.cpp encname.cpp resource.cpp match.cpp timefn.cpp rdwrfn.cpp consio.cpp options.cpp errhnd.cpp rarvm.cpp secpassword.cpp rijndael.cpp getbits.cpp sha1.cpp sha256.cpp blake2s.cpp hash.cpp extinfo.cpp extract.cpp volume.cpp list.cpp find.cpp unpack.cpp headers.cpp threadpool.cpp rs16.cpp cmddata.cpp ui.cpp filestr.cpp scantree.cpp dll.cpp qopen.cpp
LZMA_OBJ := $(patsubst %.c,$(BUILD)/lzma/%.o,$(LZMA_C))
UNRAR_OBJ := $(patsubst %.cpp,$(BUILD)/unrar/%.o,$(UNRAR_CPP))
# libwebp 解码子集（dec/dsp/utils）
LIBWEBP_C := $(wildcard third_party/libwebp/src/dec/*.c third_party/libwebp/src/dsp/*.c third_party/libwebp/src/utils/*.c)
LIBWEBP_OBJ := $(patsubst third_party/libwebp/src/%.c,$(BUILD)/webp/%.o,$(LIBWEBP_C))
# edge264：H.264 High profile 软解（unity build，只编 src/edge264.c）
H264_OBJ := $(BUILD)/edge264/edge264.o
# libogg + libtheora 解码子集（.ogv 动画过场，纯 C 无 asm）
OGG_C := bitwise.c framing.c
THEORA_C := apiwrapper.c bitpack.c decapiwrapper.c decinfo.c decode.c dequant.c fragment.c huffdec.c idct.c info.c internal.c quant.c state.c
OGG_OBJ := $(addprefix $(BUILD)/ogg/,$(OGG_C:.c=.o))
THEORA_OBJ := $(addprefix $(BUILD)/theora/,$(THEORA_C:.c=.o))
# ymfm（上游 BSD-3-Clause，未修改原样）：System35 FM 合成仅需 OPN/SSG/ADPCM
YMFM_CPP := ymfm_opn.cpp ymfm_ssg.cpp ymfm_adpcm.cpp
YMFM_OBJ := $(addprefix $(BUILD)/ymfm/,$(YMFM_CPP:.cpp=.o))
# libopus 1.3.1 解码子集（BSD-3-Clause，third_party/opus，定点构建；krkr Ogg Opus 语音/BGM）
OPUS_C   := $(wildcard third_party/opus/src/*.c third_party/opus/silk/*.c third_party/opus/silk/fixed/*.c third_party/opus/celt/*.c)
OPUS_OBJ := $(patsubst third_party/opus/%.c,$(BUILD)/opus/%.o,$(OPUS_C))
PLMPEG_OBJ := $(BUILD)/pl_mpeg/pl_mpeg.o
LUA53_C  := $(notdir $(wildcard third_party/lua53/*.c))
LUA53_OBJ := $(patsubst %.c,$(BUILD)/lua53/%.o,$(LUA53_C))
OBJ      := $(patsubst src/%.cpp,$(BUILD)/%.o,$(SRC)) $(patsubst third_party/%.c,$(BUILD)/%.o,$(CSRC)) $(LZMA_OBJ) $(UNRAR_OBJ) $(LIBWEBP_OBJ) $(H264_OBJ) $(OGG_OBJ) $(THEORA_OBJ) $(YMFM_OBJ) $(OPUS_OBJ) $(PLMPEG_OBJ)
# R10 兼容运行时：IA-32 解释器 + PE32/Win32 桩 + C2 x86→ARM64 JIT（a64_exec/a64_jit）+ C3/C4/C5 桥与路由 + 运行时开关/日志
COMPAT_C   := x86_mem.c x86_cpu.c pe32.c win32_env.c win32_kernel.c win32_crt.c win32_api_table.c jit_ir.c jit_opt.c a64_emit.c a64_exec.c a64_jit.c gfx_bridge.c media_bridge.c route.c compat_runtime.c
COMPAT_OBJ := $(patsubst %.c,$(BUILD)/compat/%.o,$(COMPAT_C))
COMPAT_HDR := $(wildcard include/vgemu/compat/*.h) $(wildcard src/compat/*.inc) src/compat/compat_host.h
TEST_SRC := tests/test_core.cpp
TEST_OBJ := $(BUILD)/test_core.o
SYNTH_TEST_SRC := tests/harness_tjs2_synth.cpp
SYNTH_TEST_OBJ := $(BUILD)/harness_tjs2_synth.o
YURIS_TEST_SRC := tests/harness_yuris.cpp
YURIS_TEST_OBJ := $(BUILD)/harness_yuris.o
RENPY_TEST_SRC := tests/harness_renpy.cpp
RENPY_TEST_OBJ := $(BUILD)/harness_renpy.o
HAISON_TEST_SRC := tests/harness_haison.cpp
HAISON_TEST_OBJ := $(BUILD)/harness_haison.o
OFFS64_TEST_SRC := tests/harness_offs64.cpp
OFFS64_TEST_OBJ := $(BUILD)/harness_offs64.o
QLIE_TEST_SRC := tests/harness_qlie.cpp
QLIE_TEST_OBJ := $(BUILD)/harness_qlie.o
BLACKCYC_TEST_SRC := tests/harness_blackcyc.cpp
BLACKCYC_TEST_OBJ := $(BUILD)/harness_blackcyc.o
MEDIA_TEST_SRC := tests/harness_media.cpp
MEDIA_TEST_OBJ := $(BUILD)/harness_media.o
TANUKI_TEST_SRC := tests/harness_tanuki.cpp
TANUKI_TEST_OBJ := $(BUILD)/harness_tanuki.o
LEAF_TEST_SRC := tests/harness_leaf.cpp
LEAF_TEST_OBJ := $(BUILD)/harness_leaf.o
SILKYPLUS_TEST_SRC := tests/harness_silkyplus.cpp
SILKYPLUS_TEST_OBJ := $(BUILD)/harness_silkyplus.o
MOONSTONE_TEST_SRC := tests/harness_moonstone.cpp
MOONSTONE_TEST_OBJ := $(BUILD)/harness_moonstone.o
ADVHD_LUA_TEST_SRC := tests/harness_advhd_lua.cpp
ADVHD_LUA_TEST_OBJ := $(BUILD)/harness_advhd_lua.o
KRKRPLAY_TEST_SRC := tests/harness_krkrplay.cpp
KRKRPLAY_TEST_OBJ := $(BUILD)/harness_krkrplay.o
KRKRZ_TEST_SRC := tests/harness_krkrz.cpp
KRKRZ_TEST_OBJ := $(BUILD)/harness_krkrz.o
# R11-21: 其余未入 all 的 harness（pac/bgi/existing/sys4/advhd/cs2/patch/siglus/sys35）
PAC_TEST_SRC := tests/harness_pac.cpp
PAC_TEST_OBJ := $(BUILD)/harness_pac.o
BGI_TEST_SRC := tests/harness_bgi.cpp
BGI_TEST_OBJ := $(BUILD)/harness_bgi.o
EXISTING_TEST_SRC := tests/harness_existing.cpp
EXISTING_TEST_OBJ := $(BUILD)/harness_existing.o
SYS4_TEST_SRC := tests/harness_sys4.cpp
SYS4_TEST_OBJ := $(BUILD)/harness_sys4.o
ADVHD_TEST_SRC := tests/harness_advhd.cpp
ADVHD_TEST_OBJ := $(BUILD)/harness_advhd.o
CS2_TEST_SRC := tests/harness_cs2.cpp
CS2_TEST_OBJ := $(BUILD)/harness_cs2.o
PATCH_TEST_SRC := tests/harness_patch.cpp
PATCH_TEST_OBJ := $(BUILD)/harness_patch.o
SIGLUS_TEST_SRC := tests/harness_siglus.cpp
SIGLUS_TEST_OBJ := $(BUILD)/harness_siglus.o
SYS35_TEST_SRC := tests/harness_sys35.cpp
SYS35_TEST_OBJ := $(BUILD)/harness_sys35.o
# R12-02: R11-19 patch_plan 单元/集成测试（不在 all，35 exe 不变；make ... unit_tests 或门禁自动构建）
PATCH_PLAN_TEST_SRC := tests/test_patch_plan.cpp
PATCH_PLAN_TEST_OBJ := $(BUILD)/test_patch_plan.o
PATCH_PLAN_KRKR_TEST_SRC := tests/test_patch_plan_krkr.cpp
PATCH_PLAN_KRKR_TEST_OBJ := $(BUILD)/test_patch_plan_krkr.o
X86SEL_TEST_OBJ := $(BUILD)/x86_selftest.o
WIN32SEL_TEST_OBJ := $(BUILD)/win32_selftest.o
COMPAT_JIT_TEST_OBJ := $(BUILD)/harness_compat_jit.o
COMPAT_BRIDGE_TEST_OBJ := $(BUILD)/harness_compat_bridge.o
COMPAT_RUNTIME_TEST_OBJ := $(BUILD)/harness_compat_runtime.o
COMPAT_RUNPE_OBJ := $(BUILD)/compat_run_pe32.o
# R11-14: C3/C4 executor harness, Win32 API extension harness, arm64 JIT benchmark (own code, C99)
COMPAT_BRIDGE2_TEST_OBJ := $(BUILD)/harness_compat_bridge2.o
COMPAT_WIN32_EXT_TEST_OBJ := $(BUILD)/harness_compat_win32_ext.o
COMPAT_JIT_BENCH_OBJ := $(BUILD)/compat_jit_bench.o
PLAYER_SRC := tools/player_win32.cpp
PLAYER_OBJ := $(BUILD)/player_win32.o
PLAYER_LDFLAGS ?= -lgdi32 -lwinmm -lshell32 -lcomdlg32 -lpowrprof -municode -mwindows

all: $(BUILD)/vgtest.exe $(BUILD)/vgplayer.exe $(BUILD)/harness_tjs2_synth.exe $(BUILD)/harness_yuris.exe $(BUILD)/harness_renpy.exe $(BUILD)/harness_haison.exe $(BUILD)/harness_offs64.exe $(BUILD)/harness_qlie.exe $(BUILD)/harness_blackcyc.exe $(BUILD)/harness_media.exe $(BUILD)/harness_tanuki.exe $(BUILD)/harness_leaf.exe $(BUILD)/harness_silkyplus.exe $(BUILD)/harness_moonstone.exe $(BUILD)/harness_advhd_lua.exe $(BUILD)/harness_krkrplay.exe $(BUILD)/harness_krkrz.exe $(BUILD)/harness_pac.exe $(BUILD)/harness_bgi.exe $(BUILD)/harness_existing.exe $(BUILD)/harness_sys4.exe $(BUILD)/harness_advhd.exe $(BUILD)/harness_cs2.exe $(BUILD)/harness_patch.exe $(BUILD)/harness_siglus.exe $(BUILD)/harness_sys35.exe $(BUILD)/win32_selftest.exe $(BUILD)/x86_selftest.exe $(BUILD)/harness_compat_jit.exe $(BUILD)/harness_compat_bridge.exe $(BUILD)/harness_compat_runtime.exe $(BUILD)/compat_run_pe32.exe $(BUILD)/harness_compat_bridge2.exe $(BUILD)/harness_compat_win32_ext.exe $(BUILD)/compat_jit_bench.exe

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/%.o: src/%.cpp $(HDR) | $(BUILD)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(BUILD)/krkr_host.o: src/krkr_natives.inc
$(BUILD)/tjs2_vm.o: src/tjs2_builtins.inc

$(BUILD)/%.o: third_party/%.c | $(BUILD)
	$(CC) -O2 -w -DMINIZ_NO_ZLIB_COMPATIBLE_NAMES -c $< -o $@

$(BUILD)/ymfm/%.o: third_party/ymfm/%.cpp $(wildcard third_party/ymfm/*.h) | $(BUILD)
	@mkdir -p $(BUILD)/ymfm
	$(CXX) $(CXXFLAGS) -w -c $< -o $@

$(BUILD)/webp/%.o: third_party/libwebp/src/%.c | $(BUILD)
	@mkdir -p $(dir $@)
	$(CC) -O2 -w -Ithird_party/libwebp -Ithird_party/libwebp/src -c $< -o $@

$(BUILD)/edge264/edge264.o: third_party/edge264/src/edge264.c | $(BUILD)
	@mkdir -p $(BUILD)/edge264
	$(CC) -O2 -w -flax-vector-conversions -march=x86-64-v2 -Ithird_party/edge264 -Ithird_party/edge264/src -c $< -o $@

$(BUILD)/ogg/%.o: third_party/ogg/src/%.c | $(BUILD)
	@mkdir -p $(BUILD)/ogg
	$(CC) -O2 -w -Ithird_party/ogg/include -c $< -o $@

$(BUILD)/theora/%.o: third_party/theora/lib/%.c | $(BUILD)
	@mkdir -p $(BUILD)/theora
	$(CC) -O2 -w -Ithird_party/theora/include -Ithird_party/theora/lib -Ithird_party/ogg/include -c $< -o $@

$(BUILD)/opus/%.o: third_party/opus/%.c | $(BUILD)
	@mkdir -p $(dir $@)
	$(CC) -O2 -w -std=c99 -DHAVE_CONFIG_H -Ithird_party/opus -Ithird_party/opus/include -Ithird_party/opus/celt -Ithird_party/opus/silk -Ithird_party/opus/silk/fixed -Ithird_party/opus/src -c $< -o $@

$(BUILD)/pl_mpeg/pl_mpeg.o: third_party/pl_mpeg/pl_mpeg.c third_party/pl_mpeg/pl_mpeg.h | $(BUILD)
	@mkdir -p $(BUILD)/pl_mpeg
	$(CC) -O2 -w -c $< -o $@

$(BUILD)/lua53/%.o: third_party/lua53/%.c | $(BUILD)
	@mkdir -p $(BUILD)/lua53
	$(CC) -O2 -w -Ithird_party/lua53 -c $< -o $@

$(BUILD)/advhd_lua.o: src/advhd_lua.cpp include/vgemu/advhd_lua.h | $(BUILD)
	$(CXX) $(CXXFLAGS) -Ithird_party/lua53 -c $< -o $@

$(BUILD)/lzma/%.o: third_party/lzma/%.c | $(BUILD)
	@mkdir -p $(BUILD)/lzma
	$(CC) -O2 -w -DZ7_ST -c $< -o $@

$(BUILD)/unrar/%.o: third_party/unrar/%.cpp | $(BUILD)
	@mkdir -p $(BUILD)/unrar
	$(CXX) -std=c++17 -O2 -w -DRARDLL -D_FILE_OFFSET_BITS=64 -c $< -o $@

$(BUILD)/test_core.o: $(TEST_SRC) $(HDR) | $(BUILD)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(SYNTH_TEST_OBJ): $(SYNTH_TEST_SRC) $(HDR) | $(BUILD)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(YURIS_TEST_OBJ): $(YURIS_TEST_SRC) $(HDR) | $(BUILD)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(RENPY_TEST_OBJ): $(RENPY_TEST_SRC) $(HDR) | $(BUILD)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(HAISON_TEST_OBJ): $(HAISON_TEST_SRC) $(HDR) | $(BUILD)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(OFFS64_TEST_OBJ): $(OFFS64_TEST_SRC) $(HDR) | $(BUILD)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(QLIE_TEST_OBJ): $(QLIE_TEST_SRC) $(HDR) | $(BUILD)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(BLACKCYC_TEST_OBJ): $(BLACKCYC_TEST_SRC) $(HDR) | $(BUILD)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(MEDIA_TEST_OBJ): $(MEDIA_TEST_SRC) $(HDR) | $(BUILD)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(TANUKI_TEST_OBJ): $(TANUKI_TEST_SRC) $(HDR) | $(BUILD)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(LEAF_TEST_OBJ): $(LEAF_TEST_SRC) $(HDR) | $(BUILD)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(SILKYPLUS_TEST_OBJ): $(SILKYPLUS_TEST_SRC) $(HDR) | $(BUILD)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(MOONSTONE_TEST_OBJ): $(MOONSTONE_TEST_SRC) $(HDR) | $(BUILD)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(ADVHD_LUA_TEST_OBJ): $(ADVHD_LUA_TEST_SRC) $(HDR) | $(BUILD)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(KRKRPLAY_TEST_OBJ): $(KRKRPLAY_TEST_SRC) $(HDR) | $(BUILD)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(KRKRZ_TEST_OBJ): $(KRKRZ_TEST_SRC) $(HDR) | $(BUILD)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(PAC_TEST_OBJ): $(PAC_TEST_SRC) $(HDR) | $(BUILD)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(BGI_TEST_OBJ): $(BGI_TEST_SRC) $(HDR) | $(BUILD)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(EXISTING_TEST_OBJ): $(EXISTING_TEST_SRC) $(HDR) | $(BUILD)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(SYS4_TEST_OBJ): $(SYS4_TEST_SRC) $(HDR) | $(BUILD)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(ADVHD_TEST_OBJ): $(ADVHD_TEST_SRC) $(HDR) | $(BUILD)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(CS2_TEST_OBJ): $(CS2_TEST_SRC) $(HDR) | $(BUILD)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(PATCH_TEST_OBJ): $(PATCH_TEST_SRC) $(HDR) | $(BUILD)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(SIGLUS_TEST_OBJ): $(SIGLUS_TEST_SRC) $(HDR) | $(BUILD)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(SYS35_TEST_OBJ): $(SYS35_TEST_SRC) $(HDR) | $(BUILD)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(PATCH_PLAN_TEST_OBJ): $(PATCH_PLAN_TEST_SRC) $(HDR) | $(BUILD)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(PATCH_PLAN_KRKR_TEST_OBJ): $(PATCH_PLAN_KRKR_TEST_SRC) $(HDR) | $(BUILD)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(BUILD)/player_win32.o: $(PLAYER_SRC) $(HDR) | $(BUILD)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(BUILD)/vgtest.exe: $(OBJ) $(TEST_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS)

$(BUILD)/vgplayer.exe: $(OBJ) $(PLAYER_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(PLAYER_LDFLAGS)

$(BUILD)/harness_tjs2_synth.exe: $(OBJ) $(SYNTH_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS)

$(BUILD)/harness_yuris.exe: $(OBJ) $(YURIS_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS) -lshell32

$(BUILD)/harness_renpy.exe: $(OBJ) $(RENPY_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(filter-out -municode,$(LDFLAGS))

$(BUILD)/harness_haison.exe: $(OBJ) $(HAISON_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS)

$(BUILD)/harness_offs64.exe: $(OBJ) $(OFFS64_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(filter-out -municode,$(LDFLAGS))

$(BUILD)/harness_qlie.exe: $(OBJ) $(QLIE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS)

$(BUILD)/harness_blackcyc.exe: $(OBJ) $(BLACKCYC_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(filter-out -municode,$(LDFLAGS))

$(BUILD)/harness_media.exe: $(OBJ) $(MEDIA_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS)

$(BUILD)/harness_tanuki.exe: $(OBJ) $(TANUKI_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(filter-out -municode,$(LDFLAGS))

$(BUILD)/harness_leaf.exe: $(OBJ) $(LEAF_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(filter-out -municode,$(LDFLAGS))

$(BUILD)/harness_silkyplus.exe: $(OBJ) $(SILKYPLUS_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(filter-out -municode,$(LDFLAGS))

$(BUILD)/harness_moonstone.exe: $(OBJ) $(MOONSTONE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(filter-out -municode,$(LDFLAGS))

# R11-07: krkr 可玩性 harness（harness_krkrplay 跑游戏目录；harness_krkrz 为 krkrz 引擎 probe/run），均 wmain
$(BUILD)/harness_krkrplay.exe: $(OBJ) $(KRKRPLAY_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS)

$(BUILD)/harness_krkrz.exe: $(OBJ) $(KRKRZ_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS)

# ---- R11-21: 其余 harness 入 all（全量 OBJ 链接；wmain 目标保留 -municode，ANSI main 目标 filter-out）----
# wmain：pac / bgi / existing / advhd / cs2 / patch
$(BUILD)/harness_pac.exe: $(OBJ) $(PAC_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS)

$(BUILD)/harness_bgi.exe: $(OBJ) $(BGI_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS)

$(BUILD)/harness_existing.exe: $(OBJ) $(EXISTING_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS)

$(BUILD)/harness_advhd.exe: $(OBJ) $(ADVHD_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS)

$(BUILD)/harness_cs2.exe: $(OBJ) $(CS2_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS)

$(BUILD)/harness_patch.exe: $(OBJ) $(PATCH_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS)

# ANSI main：sys4 / siglus / sys35（sys35 用 CommandLineToArgvW → 需 shell32）
$(BUILD)/harness_sys4.exe: $(OBJ) $(SYS4_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(filter-out -municode,$(LDFLAGS))

$(BUILD)/harness_siglus.exe: $(OBJ) $(SIGLUS_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(filter-out -municode,$(LDFLAGS)) -lshell32

$(BUILD)/harness_sys35.exe: $(OBJ) $(SYS35_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(filter-out -municode,$(LDFLAGS)) -lshell32

# ---- R12-02: R11-19 补丁计划测试（ANSI main；不入 all；unit_tests 目标 + regression_gate 自动构建）----
$(BUILD)/test_patch_plan.exe: $(BUILD)/patch_plan.o $(PATCH_PLAN_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(filter-out -municode,$(LDFLAGS))

$(BUILD)/test_patch_plan_krkr.exe: $(OBJ) $(PATCH_PLAN_KRKR_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(filter-out -municode,$(LDFLAGS))

unit_tests: $(BUILD)/test_patch_plan.exe $(BUILD)/test_patch_plan_krkr.exe

# ADVHD Lua 宿主探测：只需 advhd 相关子集 + Lua 5.3（不把 Lua 链进公共目标）
ADVHD_LUA_DEPS := $(BUILD)/advhd_lua.o $(ADVHD_LUA_TEST_OBJ) $(BUILD)/advhd_engine.o $(BUILD)/engine.o $(BUILD)/overlay.o $(BUILD)/fsutil.o $(BUILD)/soft_surface.o $(BUILD)/png.o $(BUILD)/miniz.o $(BUILD)/audio.o $(BUILD)/stb_vorbis.o $(BUILD)/pb3.o $(BUILD)/game_config.o $(LUA53_OBJ)
$(BUILD)/harness_advhd_lua.exe: $(ADVHD_LUA_DEPS)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(LDFLAGS)

# ---- R10 compat runtime: C99 sources (own code, no third-party) ----
$(BUILD)/compat/%.o: src/compat/%.c $(COMPAT_HDR) | $(BUILD)
	@mkdir -p $(BUILD)/compat
	$(CC) -std=gnu99 -O2 -w -Iinclude -c $< -o $@

$(BUILD)/x86_selftest.o: tests/x86_selftest.c $(HDR) $(COMPAT_HDR) | $(BUILD)
	$(CC) -std=gnu99 -O2 -w -Iinclude -c $< -o $@

$(BUILD)/win32_selftest.o: tests/win32_selftest.c $(HDR) $(COMPAT_HDR) | $(BUILD)
	$(CC) -std=gnu99 -O2 -w -Iinclude -c $< -o $@

$(BUILD)/harness_compat_jit.o: tests/harness_compat_jit.c $(HDR) $(COMPAT_HDR) | $(BUILD)
	$(CC) -std=gnu99 -O2 -w -Iinclude -c $< -o $@

$(BUILD)/harness_compat_bridge.o: tests/harness_compat_bridge.c $(HDR) $(COMPAT_HDR) | $(BUILD)
	$(CC) -std=gnu99 -O2 -w -Iinclude -c $< -o $@

$(BUILD)/harness_compat_runtime.o: tests/harness_compat_runtime.c $(HDR) $(COMPAT_HDR) | $(BUILD)
	$(CC) -std=gnu99 -O2 -w -Iinclude -c $< -o $@

$(BUILD)/compat_run_pe32.o: tools/compat_run_pe32.c $(HDR) $(COMPAT_HDR) | $(BUILD)
	$(CC) -std=gnu99 -O2 -w -Iinclude -c $< -o $@

$(BUILD)/harness_compat_bridge2.o: tests/harness_compat_bridge2.c $(HDR) $(COMPAT_HDR) | $(BUILD)
	$(CC) -std=gnu99 -O2 -w -Iinclude -c $< -o $@

$(BUILD)/harness_compat_win32_ext.o: tests/harness_compat_win32_ext.c $(HDR) $(COMPAT_HDR) | $(BUILD)
	$(CC) -std=gnu99 -O2 -w -Iinclude -c $< -o $@

$(BUILD)/compat_jit_bench.o: tools/compat_jit_bench.c $(HDR) $(COMPAT_HDR) | $(BUILD)
	$(CC) -std=gnu99 -O2 -w -Iinclude -c $< -o $@

# 这些 harness 用 ANSI main(argc, argv)（非 wmain），链接时去掉 -municode
$(BUILD)/win32_selftest.exe: $(COMPAT_OBJ) $(WIN32SEL_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(filter-out -municode,$(LDFLAGS))

$(BUILD)/x86_selftest.exe: $(COMPAT_OBJ) $(X86SEL_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(filter-out -municode,$(LDFLAGS))

$(BUILD)/harness_compat_jit.exe: $(COMPAT_OBJ) $(COMPAT_JIT_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(filter-out -municode,$(LDFLAGS))

$(BUILD)/harness_compat_bridge.exe: $(COMPAT_OBJ) $(COMPAT_BRIDGE_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(filter-out -municode,$(LDFLAGS))

$(BUILD)/harness_compat_runtime.exe: $(COMPAT_OBJ) $(COMPAT_RUNTIME_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(filter-out -municode,$(LDFLAGS))

$(BUILD)/compat_run_pe32.exe: $(COMPAT_OBJ) $(COMPAT_RUNPE_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(filter-out -municode,$(LDFLAGS))

$(BUILD)/harness_compat_bridge2.exe: $(COMPAT_OBJ) $(COMPAT_BRIDGE2_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(filter-out -municode,$(LDFLAGS))

$(BUILD)/harness_compat_win32_ext.exe: $(COMPAT_OBJ) $(COMPAT_WIN32_EXT_TEST_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(filter-out -municode,$(LDFLAGS))

$(BUILD)/compat_jit_bench.exe: $(COMPAT_OBJ) $(COMPAT_JIT_BENCH_OBJ)
	$(CXX) $(CXXFLAGS) $^ -o $@ $(filter-out -municode,$(LDFLAGS))

clean:
	rm -rf $(BUILD)

.PHONY: all clean unit_tests
