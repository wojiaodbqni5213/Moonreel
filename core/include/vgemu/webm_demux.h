// VGEmu core — 最小 WebM / Matroska 解复用器（EBML；无第三方、无 GPL）
//   R11-13：为 iOS VideoToolbox VP9/AV1 硬解提供压缩帧（AVPlayer 不解复用 WebM/MKV）。
//   R12-14：(1) open_file 改流式/按需读取（文件模式只把包索引与 256KB 读缓存放内存，包数据在
//               read_next/read_next_track 时按偏移读入复用的 packet_buf_；旧整读行为保留为
//               open_file(path, err, /*load_all=*/true) 与 open(data,size) 内存模式）；
//           (2) BlockGroup.DiscardPadding 解析（正=尾部裁切/负=头部裁切，纳秒）；
//           (3) webm_decode_opus：A_OPUS 轨 → libopus（third_party/opus，BSD-3-Clause，与 krkr Ogg Opus
//               共用同一解码库）→ 交错 int16 PCM 48000Hz（OpusHead pre-skip/output gain/mapping family）。
//   支持：EBML 头（DocType）、Segment、Info（TimestampScale/Duration）、Tracks（TrackEntry：
//         TrackNumber/TrackType/CodecID/CodecPrivate/DefaultDuration/Language/Video(PixelWidth/
//         PixelHeight/Display*/Colour)/Audio(SamplingFrequency/Channels/BitDepth)）、
//         Cluster（Timestamp/SimpleBlock/BlockGroup(Block+BlockDuration+ReferenceBlock+DiscardPadding)）；
//         lacing：none / Xiph / fixed-size / EBML；未知大小元素（流式 Cluster/Segment）；
//         Cluster 的 Position/PrevSize/SilentTracks/EncryptedBlock/Void/CRC-32 等跳过。
//   不做：Cues 索引、SeekHead 跳转、Tags/Chapters/Attachments 语义、EncryptedBlock 解密、
//         分块（非 lacing）帧重组、A_OPUS 以外的音轨解码（A_VORBIS 等）。
//   行为：open(data,size) / open_file(..., load_all=true)：整段在内存，packet.data 指向内部缓冲，
//         在 close()/析构前有效（零拷贝）。
//         open_file(path) 默认流式：packet.data 指向内部复用读缓冲，仅在下一次 read_next*/
//         read_next_track/close()/析构前有效——需要跨包保留请立即拷贝。
//         时间戳统一换算为纳秒：pts_ns = (cluster_tc + rel) * TimestampScale。
//   供 iOS 桥接：webm_build_vpcC / webm_build_av1C 由 CodecPrivate(+Colour) 生成
//         VPCodecConfigurationRecord / AV1CodecConfigurationRecord，喂 CMVideoFormatDescription。
#pragma once

#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "vgemu/audio.h"

namespace vgemu {

struct WebmTrackInfo {
    uint32_t number = 0;
    uint32_t type = 0;              // 1 = video, 2 = audio, 3 = complex, 17 = subtitle
    std::string codec_id;           // "V_VP9" / "V_AV1" / "A_OPUS" / "V_VP8" / "A_VORBIS" ...
    std::vector<uint8_t> codec_private;
    uint64_t default_duration_ns = 0;
    std::string language;           // "eng"/"jpn"/...
    std::string name;
    // Video
    int width = 0, height = 0;
    int display_width = 0, display_height = 0;
    bool has_colour = false;
    uint32_t matrix_coefficients = 0, range = 0, transfer_characteristics = 0, primaries = 0;
    uint32_t chroma_subsampling_horz = 0, chroma_subsampling_vert = 0, bits_per_channel = 0;
    // Audio
    double sample_rate = 0.0;
    int channels = 0;
    int bit_depth = 0;
};

struct WebmFileInfo {
    std::string doc_type;           // "webm" / "matroska"
    uint32_t timestamp_scale_ns = 1000000;  // Info.TimestampScale（默认 1ms）
    double duration_ms = 0.0;       // 0 = Info 未给 Duration
    std::string muxing_app, writing_app;
    std::vector<WebmTrackInfo> tracks;
};

struct WebmPacket {
    uint32_t track = 0;
    int64_t pts_ns = 0;
    int64_t duration_ns = 0;        // 0 = 未知（SimpleBlock 且 DefaultDuration=0）
    bool keyframe = false;
    bool invisible = false;
    bool discardable = false;
    int64_t discard_padding_ns = 0; // R12：BlockGroup.DiscardPadding（正=尾部裁切，负=头部裁切；0=无）
    const uint8_t* data = nullptr;  // 指向 demuxer 内部缓冲（内存模式：close 前有效；流式：下次读取前有效）
    size_t size = 0;
};

// 内部包索引条目（实现细节，公开仅为让解析辅助函数使用；调用方用 WebmPacket）
struct WebmEntry {
    uint32_t track = 0;
    int64_t pts_units = 0;   // cluster_tc + relative（TimestampScale 单位）
    int64_t dur_units = 0;
    int64_t discard_padding_ns = 0;
    bool key = false, invisible = false, discardable = false;
    size_t off = 0, size = 0;
};

class WebmDemuxer {
public:
    WebmDemuxer();
    ~WebmDemuxer();
    WebmDemuxer(const WebmDemuxer&) = delete;
    WebmDemuxer& operator=(const WebmDemuxer&) = delete;

    // 打开并建立包索引（一次顺序扫描）。内存模式：data 被整段拷贝，packet.data 零拷贝。
    bool open(const uint8_t* data, size_t size, std::string* err = nullptr);
    // 打开文件。默认流式（R12）：只保留包索引 + 256KB 读缓存，载荷按需从文件读入复用缓冲。
    //   load_all=true 恢复 R11 行为（整文件读入内存，packet.data 在 close 前一直有效）。
    bool open_file(const std::string& path, std::string* err = nullptr, bool load_all = false);
    void close();
    bool valid() const { return valid_; }
    bool is_streaming() const { return valid_ && file_backed_; }
    // 文件被整段读入内存时为文件字节数；流式模式为 0（仅数据缓冲占用）
    size_t buffered_bytes() const;
    // 包索引占用（entries_ 容量 × sizeof(WebmEntry) + 轨道索引向量）
    size_t index_bytes() const;
    // 源文件/内存字节数
    uint64_t source_size() const;
    const std::string& format() const { return format_; }
    const WebmFileInfo& info() const { return info_; }
    const WebmTrackInfo* find_track(uint32_t number) const;
    const WebmTrackInfo* first_track_of_type(uint32_t type) const;
    int video_track_number() const;
    int audio_track_number() const;

    // 统计
    size_t packet_count() const { return entries_.size(); }
    size_t packet_count(uint32_t track) const;
    size_t keyframe_count(uint32_t track) const;
    uint64_t frame_bytes(uint32_t track) const;

    // 全部包顺序遍历（文件顺序）；游标到末尾返回 false（*err 为空）。
    bool read_next(WebmPacket& out, std::string* err = nullptr);
    // 按轨道游标顺序遍历；游标到末尾/未知轨道返回 false。
    bool read_next_track(uint32_t track, WebmPacket& out);
    void rewind();
    void rewind_track(uint32_t track);
    // 把轨道游标定位到第 key_index 个关键帧（0 起）；成功返回 true，之后 read_next_track 从该关键帧开始。
    bool seek_track_to_keyframe(uint32_t track, size_t key_index);
    // 轨道游标当前位于第几个包（0 起）/ 总包数
    size_t track_cursor(uint32_t track) const;

private:
    using Entry = WebmEntry;
    bool parse(std::string* err);
    WebmPacket emit(const Entry& e);

    std::unique_ptr<struct WebmByteSource> src_;   // 内存或文件随机访问源（解析 + 按需读取）
    std::vector<uint8_t> data_;                    // 仅内存模式（load_all / open(data)）持有整段载荷
    std::vector<uint8_t> packet_buf_;              // 仅流式模式：当前包的复用读缓冲
    WebmFileInfo info_;
    std::vector<Entry> entries_;
    std::unordered_map<uint32_t, std::vector<size_t>> track_entries_;
    std::unordered_map<uint32_t, size_t> track_cursor_;
    size_t all_cursor_ = 0;
    bool valid_ = false;
    bool file_backed_ = false;
    std::string format_ = "webm";
};

// ---- 供平台解码器使用的编解码配置 ----
// VP9：由 CodecPrivate（4 字节 profile/level/flags/colour，或已带 FullBox 版本头的 >=8 字节）+
//      Video.Colour 生成 VPCodecConfigurationRecord（vpcC 负载：version(1)+flags(3)+profile(1)+
//      level(1)+bitDepth/chroma/fullRange(1)+colourPrimaries(1)+transfer(1)+matrix(1)+initSize(2)）。
bool webm_build_vpcC(const WebmTrackInfo& track, std::vector<uint8_t>& out);
// AV1：Matroska CodecPrivate 即 AV1CodecConfigurationRecord（av1C 负载）；无 CodecPrivate 时合成默认 4 字节。
bool webm_build_av1C(const WebmTrackInfo& track, std::vector<uint8_t>& out);
// "V_VP9" -> "vp09", "V_AV1" -> "av01" 等（CMVideoCodecType FourCC 字符串）；未知返回 ""。
std::string webm_codec_fourcc(const std::string& codec_id);

// ---- R12：A_OPUS 解码（libopus，third_party/opus，BSD-3-Clause，与 krkr Ogg Opus 共用）----
// 把 A_OPUS 轨的全部 Opus 包解码为交错 int16 PCM（48000Hz；声道数按 OpusHead）。
//   - OpusHead 取 CodecPrivate（"OpusHead" 19B+；mapping family 0=单流 1/2 声道，其他=multistream）；
//     pre-skip 从输出开头裁掉；output gain 经 OPUS_SET_GAIN 应用。
//   - BlockGroup.DiscardPadding：>0 裁本包尾部，<0 裁本包头部（纳秒→48k 采样，四舍五入）。
//   - track=0：自动选第一条 A_OPUS 轨。max_seconds>0：只解到该时长。
//   - 解码后轨道游标停在末尾（不改其它轨游标）。失败返回 false 并给 err。
// 注：调用方需链接 libopus 目标（桌面 $(OBJ) 与 iOS project.yml 均已含 third_party/opus）。
bool webm_decode_opus(WebmDemuxer& dm, uint32_t track, OggPcm& out, double max_seconds = 0.0,
                      std::string* err = nullptr);

}  // namespace vgemu
