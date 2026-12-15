// VGEmu core — 音频：Ogg Vorbis 解码（stb_vorbis）
#include "vgemu/audio.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "vgemu/fsutil.h"

extern "C" {
int stb_vorbis_decode_memory(const unsigned char* mem, int len, int* channels, int* sample_rate,
                             short** output);
}

namespace vgemu {

bool decode_ogg(const uint8_t* data, size_t size, OggPcm& out) {
    out = OggPcm{};
    if (!data || size < 4) return false;
    int ch = 0, rate = 0;
    short* pcm = nullptr;
    int frames = stb_vorbis_decode_memory(data, (int)size, &ch, &rate, &pcm);
    if (frames < 0 || !pcm || ch <= 0 || ch > 2) {
        if (pcm) free(pcm);
        return false;
    }
    out.sample_rate = rate;
    out.channels = ch;
    out.pcm.assign(pcm, pcm + (size_t)frames * (size_t)ch);
    free(pcm);
    return true;
}

bool decode_ogg_file(const std::string& path, OggPcm& out) {
    out = OggPcm{};
    std::vector<uint8_t> buf;
    if (!read_file_utf8(path, buf) || buf.empty()) return false;
    return decode_ogg(buf.data(), buf.size(), out);
}

}  // namespace vgemu
