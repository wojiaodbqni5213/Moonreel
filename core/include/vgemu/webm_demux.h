// VGEmu core — 最小 WebM / Matroska 解复用器（EBML；无第三方、无 GPL）
//   R11-13：为 iOS VideoToolbox VP9/AV1 硬解提供压缩帧（AVPlayer 不解复用 WebM/MKV）。
//   支持：EBML 头（DocType）、Segment、Info（TimestampScale/Duration）、Tracks（TrackEntry：
//         TrackNumber/TrackType/CodecID/CodecPrivate/DefaultDuration/Language/Video(PixelWidth/
//         PixelHeight/Display*/Colour)/Audio(SamplingFrequency/Channels/BitDepth)）、
//         Cluster（Timestamp/SimpleBlock/BlockGroup(Block+BlockDuration+ReferenceBlock)）；
//         lacing：none / Xiph / fixed-size / EBML；未知大小元素（流式 Cluster/Segment）；
//         Cluster 的 Position/PrevSize/SilentTracks/EncryptedBlock/Void/CRC-32 等跳过。
//   不做：Cues 索引、SeekHead 跳转、Tags/Chapters/Attachments 语义、EncryptedBlock 解密、
//         分块（非 lacing）帧重组、A_OPUS DiscardPadding 裁切。
//   行为：open_file 把整个文件读入内存（WebM 样本通常数 MB）；packet.data 指向内部缓冲，
//         在 close()/析构前有效（零拷贝）。时间戳统一换算为纳秒：pts_ns = (cluster_tc + rel) * TimestampScale。
//   供 iOS 桥接：webm_build_vpcC / webm_build_av1C 由 CodecPrivate(+Colour) 生成
//         VPCodecConfigurationRecord / AV1CodecConfigurationRecord，喂 CMVideoFormatDescription。
#pragma once

#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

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
    const uint8_t* data = nullptr;  // 指向 demuxer 内部缓冲（零拷贝）
    size_t size = 0;
};

// 内部包索引条目（实现细节，公开仅为让解析辅助函数使用；调用方用 WebmPacket）
struct WebmEntry {
    uint32_t track = 0;
    int64_t pts_units = 0;   // cluster_tc + relative（TimestampScale 单位）
    int64_t dur_units = 0;
    bool key = false, invisible = false, discardable = false;
    size_t off = 0, size = 0;
};

class WebmDemuxer {
public:
    WebmDemuxer();
    ~WebmDemuxer();
    WebmDemuxer(const WebmDemuxer&) = delete;
    WebmDemuxer& operator=(const WebmDemuxer&) = delete;

    // 打开并建立包索引（一次顺序扫描）。
    bool open(const uint8_t* data, size_t size, std::string* err = nullptr);
    bool open_file(const std::string& path, std::string* err = nullptr);
    void close();
    bool valid() const { return valid_; }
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
    WebmPacket emit(const Entry& e) const;

    std::vector<uint8_t> data_;
    WebmFileInfo info_;
    std::vector<Entry> entries_;
    std::unordered_map<uint32_t, std::vector<size_t>> track_entries_;
    std::unordered_map<uint32_t, size_t> track_cursor_;
    size_t all_cursor_ = 0;
    bool valid_ = false;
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

}  // namespace vgemu
