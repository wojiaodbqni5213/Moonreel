// VGEmu core — 通用音频解码补充（WAV / AAC-LC / MIDI；Ogg Vorbis 见 audio.h）
//   - WAV：PCM 8/16/24/32-bit、IEEE float 32/64、WAVE_FORMAT_EXTENSIBLE（纯 C++，跨平台）
//   - AAC-LC(.m4a)/WMA：Windows 经 Media Foundation 动态加载（wmv_mf.h）；
//     R10：Apple(iOS/macOS) 经系统 AudioToolbox ExtAudioFile（.m4a/.aac/.alac → PCM16，无 GPL/无第三方）；
//     其它平台返回 false。WMA 无 Apple 路径（仅 Windows MF）。
//   - MIDI：SMF format 0/1 解析 + 内置最小软件合成器（正弦+泛音 ADSR；不依赖任何 GPL 音源/FFmpeg）
//   - FAudio(zlib) 评估结论：仅 DirectSound/XAudio2/WASAPI 等实时输出抽象，不提供 SMF/解码，
//     且需链接/适配 Windows 音频 API；本 core 采用「解码到 PCM(OggPcm) 交平台播放」路线，暂不引入。
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "vgemu/audio.h"

namespace vgemu {

// WAV 解码为交错 int16（最多 2 声道；>2 声道取前两声道）
bool decode_wav(const uint8_t* data, size_t size, OggPcm& out);
bool decode_wav_file(const std::string& path, OggPcm& out);

// AAC-LC(.m4a)/WMA 等 → PCM16（仅 Windows + Media Foundation；其它平台返回 false）
bool decode_aac_file(const std::string& path, OggPcm& out, std::string* err = nullptr);

// MIDI(SMF format 0/1) → PCM16 立体声 44100Hz。max_seconds<=0：整曲（上限 300s）
bool decode_midi(const uint8_t* data, size_t size, OggPcm& out, double max_seconds = 0.0);
bool decode_midi_file(const std::string& path, OggPcm& out, double max_seconds = 0.0);

// R11：按扩展名 + 魔数自动选解码器（WAV / Ogg Vorbis / MIDI / AAC(.m4a/.aac/.alac) / MP3 / WMA(仅 Win MF)）。
//   R12：.webm/.mkv（及 EBML 魔数 1A 45 DF A3）→ WebmDemuxer 流式打开 → A_OPUS 轨经 libopus 解码（webm_decode_opus）。
//   供 CoreBridge.decodeAudioFileAtPath 与引擎 BGM/语音按路径加载使用；返回交错 int16 PCM。
bool decode_audio_file_auto(const std::string& path, OggPcm& out, std::string* err = nullptr);

// PCM 统计（peak 绝对最大 int16、clipped 触顶样本数）
struct PcmStats {
    double peak = 0.0;
    long clipped = 0;
    size_t frames = 0;
    double seconds = 0.0;
};
PcmStats pcm_stats(const OggPcm& pcm);

}  // namespace vgemu
