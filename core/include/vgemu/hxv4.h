// VGEmu core — Hxv4 / CxdecV2（KrkrZ 加密归档）解密
// 算法参考 Echo-cute/Hxv4-FromScratch 的 plugin/ArcHxv4.cs（C# 参考实现）：
//   Hxv4 负载 = 16 字节 tag + XChaCha20-Poly1305 密文 → 明文 u32 长度 + zlib → 大端 TJS binary Variant 映射表
//   映射表记录：file_hash[32] + [packed u32(高16=slot，低16=条目序号), key u64]
//   条目内容：各 segm zlib 解压后拼接 → FilterState（DRIP VM 由 key 派生 48 字节种子）纯 XOR 过滤
// 密钥参数由 hktkqj/cxdec-hxv4-static-analysis 的 FilterManagerDerive 生成的 drip_program.json 提供
// （hxv4_key / hxv4_nonce0 / hxv4_nonce1 / holder_words[6] / context_u32[] / lanes[][records]）。
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace vgemu {

struct Hxv4Record {
    uint32_t flag = 0;  // 条目序号（未加 entry_base）
    uint16_t slot = 0;  // 归档槽位（只支持 0）
    uint64_t key = 0;   // 该条目过滤器 key
    uint8_t file_hash[32] = {0};
};

class Hxv4Program {
public:
    Hxv4Program();
    ~Hxv4Program();
    Hxv4Program(const Hxv4Program&) = delete;
    Hxv4Program& operator=(const Hxv4Program&) = delete;

    // 读取 drip_program.json
    bool load_json(const std::string& path, std::string* err = nullptr);
    bool loaded() const;

    // 解密 Hxv4 负载（payload: tag[16] + ct）并解析映射表
    bool decrypt_table(const uint8_t* payload, size_t n, uint16_t hxv4_flags, std::vector<Hxv4Record>& out,
                       std::string* err = nullptr) const;

    // 派生 48 字节过滤种子（BuildFilterState）
    bool build_filter_state(uint64_t key, uint32_t open_flag, uint8_t out48[48]) const;

    // 用种子就地 XOR 过滤
    static void apply_seed(const uint8_t seed[48], uint8_t* data, size_t n);

    // 便捷：派生种子并过滤
    bool apply_filter(uint64_t key, uint32_t open_flag, uint8_t* data, size_t n) const;

private:
    struct Impl;
    Impl* impl_;
};

// 小写十六进制
std::string hxv4_hex(const uint8_t* data, size_t n);

// XChaCha20-Poly1305 解密（payload = tag[16] + ciphertext），与 ArcHxv4.cs 一致
bool xchacha20_poly1305_decrypt(const uint8_t key[32], const uint8_t nonce[24], const uint8_t* payload, size_t n,
                                std::vector<uint8_t>& plain, std::string* err = nullptr);

}  // namespace vgemu
