// VGEmu core — sys35 ALD/DRI archive reader (System 3.x)
#include "vgemu/sys35.h"

#include <cstring>

#include "vgemu/fsutil.h"

namespace vgemu {

namespace {
inline uint32_t get_le16(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8); }
inline uint32_t get_le32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
inline uint32_t get_le3(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16); }
}  // namespace

bool Sys35Ald::open(const std::vector<std::string>& files) {
    paths = files;
    vols.clear();
    entries.clear();
    nr_files = 0;
    maxno = -1;
    err.clear();
    std::vector<uint8_t> link;
    vols.resize(files.size());
    for (size_t vi = 0; vi < files.size(); ++vi) {
        std::vector<uint8_t> raw;
        if (!read_file_utf8(files[vi], raw)) {
            err = "cannot read " + files[vi];
            continue;
        }
        vols[vi] = std::move(raw);
        const std::vector<uint8_t>& d = vols[vi];
        if (d.size() < 6) {
            err = files[vi] + ": too small";
            continue;
        }
        int ofssize = (int)(get_le3(d.data()) << 8);
        int linksize = (int)(get_le3(d.data() + 3) << 8) - ofssize;
        if (ofssize <= 0 || linksize <= 0 || (size_t)(ofssize + linksize) > d.size()) {
            if (vi == 0) err = files[vi] + ": not an ALD file";
            vols[vi].clear();
            continue;
        }
        if (link.empty()) {
            nr_files = linksize / 3;
            link.assign(d.begin() + ofssize, d.begin() + ofssize + linksize);
            entries.assign(nr_files, Entry{});
        }
        for (int i = 0; i < nr_files; ++i) {
            if (link[i * 3] != (uint8_t)(vi + 1)) continue;
            if (i > maxno) maxno = i;
            int oi = (int)get_le16(&link[i * 3 + 1]);
            uint32_t off = get_le3(d.data() + oi * 3) << 8;
            Entry& e = entries[i];
            e.vol = (int)vi + 1;
            e.offset = off;
            if ((size_t)off + 8 <= d.size()) {
                e.data_off = get_le32(d.data() + off);
                e.data_size = get_le32(d.data() + off + 4);
                if (e.data_off + 16 <= (uint64_t)off + e.data_size + e.data_off) {
                    // name at off + 16 (within DRI header)
                    size_t np = (size_t)off + 16;
                    size_t end = np;
                    while (end < d.size() && end < np + 64 && d[end] != 0) end++;
                    e.name.assign((const char*)d.data() + np, end - np);
                }
            }
        }
    }
    return nr_files > 0;
}

const uint8_t* Sys35Ald::data(int no, uint32_t* size) const {
    if (!exists(no)) return nullptr;
    const Entry& e = entries[no];
    const std::vector<uint8_t>& d = vols[e.vol - 1];
    if (e.offset > d.size() || e.data_off > d.size() - e.offset) return nullptr;
    if (e.data_size > d.size() - e.offset - e.data_off) {
        // tolerate truncated tail
        if (size) *size = (uint32_t)(d.size() - e.offset - e.data_off);
        return d.data() + e.offset + e.data_off;
    }
    if (size) *size = e.data_size;
    return d.data() + e.offset + e.data_off;
}

std::vector<uint8_t> Sys35Ald::read(int no, uint32_t* size) const {
    uint32_t sz = 0;
    const uint8_t* p = data(no, &sz);
    if (!p) return {};
    if (size) *size = sz;
    return std::vector<uint8_t>(p, p + sz);
}

}  // namespace vgemu
