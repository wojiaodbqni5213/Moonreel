// VGEmu core — CMVS 引擎（首个引擎，ハピメア）
#pragma once

#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "vgemu/audio.h"
#include "vgemu/cmvs_render.h"
#include "vgemu/cpz.h"
#include "vgemu/engine.h"
#include "vgemu/pb3.h"
#include "vgemu/ps2a_vm.h"
#include "vgemu/game_config.h"

namespace vgemu {

class CmvsEngine : public IEngine {
public:
    ~CmvsEngine() override;
    const char* id() const override { return "cmvs"; }
    const char* display_name() const override { return "CMVS (Purple Software)"; }
    int probe(const GameSource& src) const override;
    bool start(const GameSource& src, std::string* err) override;
    bool step(Frame& frame, AudioChunk& audio) override;
    void input(int key, bool down) override;
    // 指针（玩家/触屏坐标，输出帧 1280x720 坐标系）：CMVS 原样传入；CVNS 脚本（PSS0）命中测试用 800x600
    // 原生坐标，这里按比例换算后再交给 VM。
    void set_pointer(int x, int y) override;
    std::string last_error() const override { return err_; }

    CpzArchive* pack(const std::string& name);
    // 从指定包加载并解码一张 PB3（Type 6/8 的底图在同包同目录内查找）
    bool load_image(const std::string& pack_name, const std::string& entry_name, Image& out,
                    std::string* err = nullptr);
    const std::map<std::string, std::unique_ptr<CpzArchive>>& packs() const { return packs_; }

    // 供测试/调试：按名字取图（跨包查找 + 缓存）
    const Image* fetch_image(const std::string& name);
    bool apply_longinus_image(const std::string& name, Image& img);
    bool image_exists(const std::string& name);
    Ps2aVm* vm() { return vm_.get(); }
    // 脚本 SYSTEM 0001 请求退出（ゲーム終了）
    bool exited() const { return exited_; }
    // 测试用：把 main.ps3 重定向到指定剧情脚本，并在进入该脚本时预置 8 个槽位为空闲
    // 平台层注入字形光栅器（Windows GDI / iOS CoreText）；未设置时不绘制文本
    void set_glyph_raster(GlyphRaster gr) { glyph_ = std::move(gr); }
    // 是否启用汉化补丁（mai/sc 脚本 + mai/pic PNG 替换图）；false = 原版日文
    void set_cn_patch(bool on) { cn_patch_ = on; }
    bool cn_patch() const { return cn_patch_; }
    // 最近一次 start() 的借字映射表覆盖状态（空 = 使用默认 kCnSjisMap）
    const std::string& cn_map_note() const { return cn_map_note_; }
    // 补丁命中计数（审计用）：脚本/图像分别来自 汉化补丁(mai/sc、Pk/Scripts.pk、Longinus.dat) 还是原版 CPZ
    struct PatchStats {
        int script_mai = 0, script_pkp = 0, script_longinus = 0, script_base = 0;
        int img_mai = 0, img_pkp = 0, img_longinus = 0, img_base = 0;
    };
    const PatchStats& patch_stats() const { return patch_stats_; }
    void set_story_override(const std::string& story, bool seed_slots) {
        story_override_ = story;
        seed_slots_ = seed_slots;
    }
    // 性能统计（秒，累计）：VM 执行 / 音频事件 / 渲染 / 混音
    double prof_vm = 0, prof_events = 0, prof_render = 0, prof_mix = 0;

private:
    bool find_entry(const std::string& name, std::string* pack_out, const CpzEntry** entry_out,
                    const std::string& only_pack = "") const;
    bool read_entry(const std::string& name, std::vector<uint8_t>& out,
                    const std::string& only_pack = "") const;

    // ---- 音频 ----
    struct AudioTrack {
        OggPcm pcm;
        size_t pos = 0;
        size_t loop_from = 0;
        bool loop = false;
        bool active = false;
        float gain = 1.0f;
    };
    bool load_audio(const std::string& name, OggPcm& out);
    void process_audio_events();
    void mix_audio(AudioChunk& audio, int frames);

    // BGM 异步解码：stb_vorbis 解码整首 BGM 需 0.4~1s，同步会卡住渲染导致音频断流/爆音
    struct BgmRequest {
        uint64_t gen = 0;
        std::string primary;
        std::string secondary;
        bool loop = false;
    };
    void request_bgm(const std::string& primary, const std::string& secondary, bool loop);
    void cancel_bgm();
    void bgm_worker();

    std::map<std::string, std::unique_ptr<CpzArchive>> packs_;
    std::map<std::string, Cpz7Params> cpz7_params_;  // 各包已生效的 CPZ7 参数（start.ps3 注册命令提供）
    void reopen_pack_with_params(const std::string& name, const Cpz7Params& p7);
    // 汉化补丁（天津罪 Pk/ 下的 PKP 容器）：Scripts.pk = 汉化脚本（GBK 文本）、Graphic.pk = 汉化 UI 图（PNG）、Mosic.pk = CG（PB3B）
    PkpArchive pkp_scripts_, pkp_graphic_, pkp_mosic_;
    LonginusDat longinus_;   // 青鸟汉化：Longinus.dat（替换脚本 GBK 版 + CN UI 图原始像素）
    std::string root_;
    std::string err_;
    std::string cn_map_note_;  // 借字映射表覆盖状态（harness/日志用）
    PatchStats patch_stats_;
    std::unique_ptr<Ps2aVm> vm_;
    std::map<std::string, std::unique_ptr<Image>> img_cache_;
    std::map<std::string, bool> img_missing_;
    std::string story_override_;
    bool seed_slots_ = false;
    bool seeded_ = false;
    bool exited_ = false;
    bool cn_patch_ = true;
    GlyphRaster glyph_;
    AudioTrack bgm_;
    AudioTrack movie_audio_;      // 全屏视频内嵌 Ogg 音轨
    std::string movie_audio_name_;
    // 全屏视频音轨异步解码（避免打开视频时同步解码 200ms+ 造成掉帧）
    std::thread movie_thread_;
    std::mutex movie_mu_;
    std::condition_variable movie_cv_;
    bool movie_quit_ = false;
    bool movie_job_pending_ = false;
    std::string movie_job_name_;
    std::vector<uint8_t> movie_job_bytes_;
    bool movie_ready_ = false;
    std::string movie_ready_name_;
    OggPcm movie_ready_pcm_;
    void movie_worker();
    AudioTrack se_[6];
    AudioTrack voice_;
    std::mutex bgm_mu_;
    std::condition_variable bgm_cv_;
    std::thread bgm_thread_;
    bool bgm_quit_ = false;
    bool bgm_req_pending_ = false;
    uint64_t bgm_gen_ = 0;
    BgmRequest bgm_req_;
    AudioTrack bgm_ready_;
    bool bgm_ready_flag_ = false;
    VgemuConfig game_cfg_;        // R7-09: vgemu_config.json + 外置 env（编码/字体辅助）
    std::string cfg_note_;        // 配置诊断（编码/字体来源；"" = 默认）
};

}  // namespace vgemu
