// VGEmu core — CatSystem2 (cs2) 资源格式实现：KIF 归档/Blowfish/MT / HG-3 图像 / CatScene / 文本解码
#include "vgemu/cs2_format.h"

#include <algorithm>
#include <cstring>

#include "../third_party/miniz.h"
#include "vgemu/fsutil.h"
#include "vgemu/image_io.h"
#include "vgemu/pb3.h"
#include "vgemu/zip.h"

namespace vgemu {
namespace cs2 {

// R7-09: 外置编码配置（由 Cs2Engine::start 设置；nullptr = 自动检测原行为）
static const VgemuConfig* g_cs2_cfg = nullptr;
void set_text_config(const VgemuConfig* cfg) { g_cs2_cfg = cfg; }

#ifdef _WIN32
#define CS2_FSEEK _fseeki64
#define CS2_FTELL _ftelli64
#else
#define CS2_FSEEK fseeko
#define CS2_FTELL ftello
#endif

namespace {

uint32_t le32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
int32_t le32s(const uint8_t* p) { return (int32_t)le32(p); }
uint16_t le16(const uint8_t* p) { return (uint16_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8)); }

void append_cp(std::string& out, uint32_t cp) {
    if (cp < 0x80) {
        out.push_back((char)cp);
    } else if (cp < 0x800) {
        out.push_back((char)(0xC0 | (cp >> 6)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back((char)(0xE0 | (cp >> 12)));
        out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    } else {
        out.push_back((char)(0xF0 | (cp >> 18)));
        out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back((char)(0x80 | (cp & 0x3F)));
    }
}

std::vector<uint32_t> utf8_cps(const std::string& s) {
    std::vector<uint32_t> out;
    size_t i = 0, n = s.size();
    while (i < n) {
        uint8_t c = (uint8_t)s[i];
        uint32_t cp = 0xFFFD;
        size_t len = 1;
        if (c < 0x80) {
            cp = c;
        } else if ((c & 0xE0) == 0xC0 && i + 1 < n) {
            cp = ((uint32_t)(c & 0x1F) << 6) | (uint32_t)(s[i + 1] & 0x3F);
            len = 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < n) {
            cp = ((uint32_t)(c & 0x0F) << 12) | ((uint32_t)(s[i + 1] & 0x3F) << 6) | (uint32_t)(s[i + 2] & 0x3F);
            len = 3;
        } else if ((c & 0xF8) == 0xF0 && i + 3 < n) {
            cp = ((uint32_t)(c & 0x07) << 18) | ((uint32_t)(s[i + 1] & 0x3F) << 12) |
                 ((uint32_t)(s[i + 2] & 0x3F) << 6) | (uint32_t)(s[i + 3] & 0x3F);
            len = 4;
        }
        out.push_back(cp);
        i += len;
    }
    return out;
}

}  // namespace

// ============================ 文本解码 ============================
std::string decode_text_bytes(const uint8_t* p, size_t n, const char** enc_out) {
    auto set_enc = [&](const char* e) {
        if (enc_out) *enc_out = e;
    };
    if (g_cs2_cfg && g_cs2_cfg->text.has_encoding) {
        std::string out, derr; TextEncoding used = TextEncoding::Unknown;
        if (game_config_decode_text(*g_cs2_cfg, p, n, out, &used, &derr)) {
            std::fprintf(stderr, "[vgemu_config] text decoded as %s (%zu bytes)\n", text_encoding_name(used), n);
            set_enc(text_encoding_name(used)); return out;
        }
        // 显式编码严格失败：不回退到 GBK/CP932 猜测；返回空串并输出诊断（与既有失败语义一致）
        return {};
    }
    if (n >= 3 && p[0] == 0xEF && p[1] == 0xBB && p[2] == 0xBF) {
        p += 3;
        n -= 3;
    }
    if (n == 0) {
        set_enc("utf8");
        return {};
    }
    std::string raw((const char*)p, n);
    if (is_valid_utf8(raw)) {
        set_enc("utf8");
        return raw;
    }
    bool ok_g = false, ok_s = false;
    std::string g = gbk_to_utf8(raw, &ok_g);
    std::string s = cp932_to_utf8(raw, &ok_s);
    if (ok_g && !ok_s) {
        set_enc("gbk");
        return g;
    }
    if (ok_s && !ok_g) {
        set_enc("sjis");
        return s;
    }
    if (!ok_g && !ok_s) {
        // 回退：清洗非法字节，尽量保留 ASCII 可读内容
        std::string out;
        for (char ch : raw) {
            uint8_t c = (uint8_t)ch;
            if (c >= 0x20 || c == '\n' || c == '\r' || c == '\t') out.push_back((char)c);
            else if (c >= 0x80) append_cp(out, 0xFFFD);
        }
        // 只保留合法 UTF-8 部分
        std::string clean;
        size_t i = 0;
        while (i < out.size()) {
            uint8_t c = (uint8_t)out[i];
            size_t len = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 0;
            bool good = len > 0 && i + len <= out.size();
            if (good)
                for (size_t k = 1; k < len; ++k)
                    if (((uint8_t)out[i + k] & 0xC0) != 0x80) { good = false; break; }
            if (good) {
                clean.append(out, i, len);
                i += len;
            } else {
                clean += "?";
                ++i;
            }
        }
        set_enc("fallback");
        return clean;
    }
    // 两者都能解：用字符统计评分（GBK 汉字密集成词；伪 SJIS 会出现大量半角片假名）
    auto score = [](const std::string& t, bool sjis) {
        int cjk = 0, hira = 0, kata = 0, half = 0, punct = 0;
        for (uint32_t cp : utf8_cps(t)) {
            if (cp >= 0x4E00 && cp <= 0x9FFF) ++cjk;
            else if (cp >= 0x3040 && cp <= 0x309F) ++hira;
            else if (cp >= 0x30A0 && cp <= 0x30FF) ++kata;
            else if (cp >= 0xFF61 && cp <= 0xFF9F) ++half;
            else if ((cp >= 0x3000 && cp <= 0x303F) || (cp >= 0xFF01 && cp <= 0xFF60) || cp == 0x2026 || cp == 0x2015)
                ++punct;
        }
        int sc = sjis ? (hira * 5 + kata * 4 + cjk * 2 + punct * 2 - half * 6) : (cjk * 3 + punct * 2 - half * 6 - (hira + kata));
        return sc;
    };
    int sg = score(g, false), ss = score(s, true);
    if (sg >= ss) {
        set_enc("gbk");
        return g;
    }
    set_enc("sjis");
    return s;
}

// ============================ KIF 归档 ============================
// Blowfish 的 pi 初始常量（由 π 的十六进制数字生成；标准 Blowfish 规范）
static const uint32_t kPiP[18] = {
    0x243f6a88u, 0x85a308d3u, 0x13198a2eu, 0x03707344u, 0xa4093822u, 0x299f31d0u, 0x082efa98u, 0xec4e6c89u,
    0x452821e6u, 0x38d01377u, 0xbe5466cfu, 0x34e90c6cu, 0xc0ac29b7u, 0xc97c50ddu, 0x3f84d5b5u, 0xb5470917u,
    0x9216d5d9u, 0x8979fb1bu,
};
static const uint32_t kPiS0[256] = {
    0xd1310ba6u, 0x98dfb5acu, 0x2ffd72dbu, 0xd01adfb7u, 0xb8e1afedu, 0x6a267e96u, 0xba7c9045u, 0xf12c7f99u,
    0x24a19947u, 0xb3916cf7u, 0x0801f2e2u, 0x858efc16u, 0x636920d8u, 0x71574e69u, 0xa458fea3u, 0xf4933d7eu,
    0x0d95748fu, 0x728eb658u, 0x718bcd58u, 0x82154aeeu, 0x7b54a41du, 0xc25a59b5u, 0x9c30d539u, 0x2af26013u,
    0xc5d1b023u, 0x286085f0u, 0xca417918u, 0xb8db38efu, 0x8e79dcb0u, 0x603a180eu, 0x6c9e0e8bu, 0xb01e8a3eu,
    0xd71577c1u, 0xbd314b27u, 0x78af2fdau, 0x55605c60u, 0xe65525f3u, 0xaa55ab94u, 0x57489862u, 0x63e81440u,
    0x55ca396au, 0x2aab10b6u, 0xb4cc5c34u, 0x1141e8ceu, 0xa15486afu, 0x7c72e993u, 0xb3ee1411u, 0x636fbc2au,
    0x2ba9c55du, 0x741831f6u, 0xce5c3e16u, 0x9b87931eu, 0xafd6ba33u, 0x6c24cf5cu, 0x7a325381u, 0x28958677u,
    0x3b8f4898u, 0x6b4bb9afu, 0xc4bfe81bu, 0x66282193u, 0x61d809ccu, 0xfb21a991u, 0x487cac60u, 0x5dec8032u,
    0xef845d5du, 0xe98575b1u, 0xdc262302u, 0xeb651b88u, 0x23893e81u, 0xd396acc5u, 0x0f6d6ff3u, 0x83f44239u,
    0x2e0b4482u, 0xa4842004u, 0x69c8f04au, 0x9e1f9b5eu, 0x21c66842u, 0xf6e96c9au, 0x670c9c61u, 0xabd388f0u,
    0x6a51a0d2u, 0xd8542f68u, 0x960fa728u, 0xab5133a3u, 0x6eef0b6cu, 0x137a3be4u, 0xba3bf050u, 0x7efb2a98u,
    0xa1f1651du, 0x39af0176u, 0x66ca593eu, 0x82430e88u, 0x8cee8619u, 0x456f9fb4u, 0x7d84a5c3u, 0x3b8b5ebeu,
    0xe06f75d8u, 0x85c12073u, 0x401a449fu, 0x56c16aa6u, 0x4ed3aa62u, 0x363f7706u, 0x1bfedf72u, 0x429b023du,
    0x37d0d724u, 0xd00a1248u, 0xdb0fead3u, 0x49f1c09bu, 0x075372c9u, 0x80991b7bu, 0x25d479d8u, 0xf6e8def7u,
    0xe3fe501au, 0xb6794c3bu, 0x976ce0bdu, 0x04c006bau, 0xc1a94fb6u, 0x409f60c4u, 0x5e5c9ec2u, 0x196a2463u,
    0x68fb6fafu, 0x3e6c53b5u, 0x1339b2ebu, 0x3b52ec6fu, 0x6dfc511fu, 0x9b30952cu, 0xcc814544u, 0xaf5ebd09u,
    0xbee3d004u, 0xde334afdu, 0x660f2807u, 0x192e4bb3u, 0xc0cba857u, 0x45c8740fu, 0xd20b5f39u, 0xb9d3fbdbu,
    0x5579c0bdu, 0x1a60320au, 0xd6a100c6u, 0x402c7279u, 0x679f25feu, 0xfb1fa3ccu, 0x8ea5e9f8u, 0xdb3222f8u,
    0x3c7516dfu, 0xfd616b15u, 0x2f501ec8u, 0xad0552abu, 0x323db5fau, 0xfd238760u, 0x53317b48u, 0x3e00df82u,
    0x9e5c57bbu, 0xca6f8ca0u, 0x1a87562eu, 0xdf1769dbu, 0xd542a8f6u, 0x287effc3u, 0xac6732c6u, 0x8c4f5573u,
    0x695b27b0u, 0xbbca58c8u, 0xe1ffa35du, 0xb8f011a0u, 0x10fa3d98u, 0xfd2183b8u, 0x4afcb56cu, 0x2dd1d35bu,
    0x9a53e479u, 0xb6f84565u, 0xd28e49bcu, 0x4bfb9790u, 0xe1ddf2dau, 0xa4cb7e33u, 0x62fb1341u, 0xcee4c6e8u,
    0xef20cadau, 0x36774c01u, 0xd07e9efeu, 0x2bf11fb4u, 0x95dbda4du, 0xae909198u, 0xeaad8e71u, 0x6b93d5a0u,
    0xd08ed1d0u, 0xafc725e0u, 0x8e3c5b2fu, 0x8e7594b7u, 0x8ff6e2fbu, 0xf2122b64u, 0x8888b812u, 0x900df01cu,
    0x4fad5ea0u, 0x688fc31cu, 0xd1cff191u, 0xb3a8c1adu, 0x2f2f2218u, 0xbe0e1777u, 0xea752dfeu, 0x8b021fa1u,
    0xe5a0cc0fu, 0xb56f74e8u, 0x18acf3d6u, 0xce89e299u, 0xb4a84fe0u, 0xfd13e0b7u, 0x7cc43b81u, 0xd2ada8d9u,
    0x165fa266u, 0x80957705u, 0x93cc7314u, 0x211a1477u, 0xe6ad2065u, 0x77b5fa86u, 0xc75442f5u, 0xfb9d35cfu,
    0xebcdaf0cu, 0x7b3e89a0u, 0xd6411bd3u, 0xae1e7e49u, 0x00250e2du, 0x2071b35eu, 0x226800bbu, 0x57b8e0afu,
    0x2464369bu, 0xf009b91eu, 0x5563911du, 0x59dfa6aau, 0x78c14389u, 0xd95a537fu, 0x207d5ba2u, 0x02e5b9c5u,
    0x83260376u, 0x6295cfa9u, 0x11c81968u, 0x4e734a41u, 0xb3472dcau, 0x7b14a94au, 0x1b510052u, 0x9a532915u,
    0xd60f573fu, 0xbc9bc6e4u, 0x2b60a476u, 0x81e67400u, 0x08ba6fb5u, 0x571be91fu, 0xf296ec6bu, 0x2a0dd915u,
    0xb6636521u, 0xe7b9f9b6u, 0xff34052eu, 0xc5855664u, 0x53b02d5du, 0xa99f8fa1u, 0x08ba4799u, 0x6e85076au,
};
static const uint32_t kPiS1[256] = {
    0x4b7a70e9u, 0xb5b32944u, 0xdb75092eu, 0xc4192623u, 0xad6ea6b0u, 0x49a7df7du, 0x9cee60b8u, 0x8fedb266u,
    0xecaa8c71u, 0x699a17ffu, 0x5664526cu, 0xc2b19ee1u, 0x193602a5u, 0x75094c29u, 0xa0591340u, 0xe4183a3eu,
    0x3f54989au, 0x5b429d65u, 0x6b8fe4d6u, 0x99f73fd6u, 0xa1d29c07u, 0xefe830f5u, 0x4d2d38e6u, 0xf0255dc1u,
    0x4cdd2086u, 0x8470eb26u, 0x6382e9c6u, 0x021ecc5eu, 0x09686b3fu, 0x3ebaefc9u, 0x3c971814u, 0x6b6a70a1u,
    0x687f3584u, 0x52a0e286u, 0xb79c5305u, 0xaa500737u, 0x3e07841cu, 0x7fdeae5cu, 0x8e7d44ecu, 0x5716f2b8u,
    0xb03ada37u, 0xf0500c0du, 0xf01c1f04u, 0x0200b3ffu, 0xae0cf51au, 0x3cb574b2u, 0x25837a58u, 0xdc0921bdu,
    0xd19113f9u, 0x7ca92ff6u, 0x94324773u, 0x22f54701u, 0x3ae5e581u, 0x37c2dadcu, 0xc8b57634u, 0x9af3dda7u,
    0xa9446146u, 0x0fd0030eu, 0xecc8c73eu, 0xa4751e41u, 0xe238cd99u, 0x3bea0e2fu, 0x3280bba1u, 0x183eb331u,
    0x4e548b38u, 0x4f6db908u, 0x6f420d03u, 0xf60a04bfu, 0x2cb81290u, 0x24977c79u, 0x5679b072u, 0xbcaf89afu,
    0xde9a771fu, 0xd9930810u, 0xb38bae12u, 0xdccf3f2eu, 0x5512721fu, 0x2e6b7124u, 0x501adde6u, 0x9f84cd87u,
    0x7a584718u, 0x7408da17u, 0xbc9f9abcu, 0xe94b7d8cu, 0xec7aec3au, 0xdb851dfau, 0x63094366u, 0xc464c3d2u,
    0xef1c1847u, 0x3215d908u, 0xdd433b37u, 0x24c2ba16u, 0x12a14d43u, 0x2a65c451u, 0x50940002u, 0x133ae4ddu,
    0x71dff89eu, 0x10314e55u, 0x81ac77d6u, 0x5f11199bu, 0x043556f1u, 0xd7a3c76bu, 0x3c11183bu, 0x5924a509u,
    0xf28fe6edu, 0x97f1fbfau, 0x9ebabf2cu, 0x1e153c6eu, 0x86e34570u, 0xeae96fb1u, 0x860e5e0au, 0x5a3e2ab3u,
    0x771fe71cu, 0x4e3d06fau, 0x2965dcb9u, 0x99e71d0fu, 0x803e89d6u, 0x5266c825u, 0x2e4cc978u, 0x9c10b36au,
    0xc6150ebau, 0x94e2ea78u, 0xa5fc3c53u, 0x1e0a2df4u, 0xf2f74ea7u, 0x361d2b3du, 0x1939260fu, 0x19c27960u,
    0x5223a708u, 0xf71312b6u, 0xebadfe6eu, 0xeac31f66u, 0xe3bc4595u, 0xa67bc883u, 0xb17f37d1u, 0x018cff28u,
    0xc332ddefu, 0xbe6c5aa5u, 0x65582185u, 0x68ab9802u, 0xeecea50fu, 0xdb2f953bu, 0x2aef7dadu, 0x5b6e2f84u,
    0x1521b628u, 0x29076170u, 0xecdd4775u, 0x619f1510u, 0x13cca830u, 0xeb61bd96u, 0x0334fe1eu, 0xaa0363cfu,
    0xb5735c90u, 0x4c70a239u, 0xd59e9e0bu, 0xcbaade14u, 0xeecc86bcu, 0x60622ca7u, 0x9cab5cabu, 0xb2f3846eu,
    0x648b1eafu, 0x19bdf0cau, 0xa02369b9u, 0x655abb50u, 0x40685a32u, 0x3c2ab4b3u, 0x319ee9d5u, 0xc021b8f7u,
    0x9b540b19u, 0x875fa099u, 0x95f7997eu, 0x623d7da8u, 0xf837889au, 0x97e32d77u, 0x11ed935fu, 0x16681281u,
    0x0e358829u, 0xc7e61fd6u, 0x96dedfa1u, 0x7858ba99u, 0x57f584a5u, 0x1b227263u, 0x9b83c3ffu, 0x1ac24696u,
    0xcdb30aebu, 0x532e3054u, 0x8fd948e4u, 0x6dbc3128u, 0x58ebf2efu, 0x34c6ffeau, 0xfe28ed61u, 0xee7c3c73u,
    0x5d4a14d9u, 0xe864b7e3u, 0x42105d14u, 0x203e13e0u, 0x45eee2b6u, 0xa3aaabeau, 0xdb6c4f15u, 0xfacb4fd0u,
    0xc742f442u, 0xef6abbb5u, 0x654f3b1du, 0x41cd2105u, 0xd81e799eu, 0x86854dc7u, 0xe44b476au, 0x3d816250u,
    0xcf62a1f2u, 0x5b8d2646u, 0xfc8883a0u, 0xc1c7b6a3u, 0x7f1524c3u, 0x69cb7492u, 0x47848a0bu, 0x5692b285u,
    0x095bbf00u, 0xad19489du, 0x1462b174u, 0x23820e00u, 0x58428d2au, 0x0c55f5eau, 0x1dadf43eu, 0x233f7061u,
    0x3372f092u, 0x8d937e41u, 0xd65fecf1u, 0x6c223bdbu, 0x7cde3759u, 0xcbee7460u, 0x4085f2a7u, 0xce77326eu,
    0xa6078084u, 0x19f8509eu, 0xe8efd855u, 0x61d99735u, 0xa969a7aau, 0xc50c06c2u, 0x5a04abfcu, 0x800bcadcu,
    0x9e447a2eu, 0xc3453484u, 0xfdd56705u, 0x0e1e9ec9u, 0xdb73dbd3u, 0x105588cdu, 0x675fda79u, 0xe3674340u,
    0xc5c43465u, 0x713e38d8u, 0x3d28f89eu, 0xf16dff20u, 0x153e21e7u, 0x8fb03d4au, 0xe6e39f2bu, 0xdb83adf7u,
};
static const uint32_t kPiS2[256] = {
    0xe93d5a68u, 0x948140f7u, 0xf64c261cu, 0x94692934u, 0x411520f7u, 0x7602d4f7u, 0xbcf46b2eu, 0xd4a20068u,
    0xd4082471u, 0x3320f46au, 0x43b7d4b7u, 0x500061afu, 0x1e39f62eu, 0x97244546u, 0x14214f74u, 0xbf8b8840u,
    0x4d95fc1du, 0x96b591afu, 0x70f4ddd3u, 0x66a02f45u, 0xbfbc09ecu, 0x03bd9785u, 0x7fac6dd0u, 0x31cb8504u,
    0x96eb27b3u, 0x55fd3941u, 0xda2547e6u, 0xabca0a9au, 0x28507825u, 0x530429f4u, 0x0a2c86dau, 0xe9b66dfbu,
    0x68dc1462u, 0xd7486900u, 0x680ec0a4u, 0x27a18deeu, 0x4f3ffea2u, 0xe887ad8cu, 0xb58ce006u, 0x7af4d6b6u,
    0xaace1e7cu, 0xd3375fecu, 0xce78a399u, 0x406b2a42u, 0x20fe9e35u, 0xd9f385b9u, 0xee39d7abu, 0x3b124e8bu,
    0x1dc9faf7u, 0x4b6d1856u, 0x26a36631u, 0xeae397b2u, 0x3a6efa74u, 0xdd5b4332u, 0x6841e7f7u, 0xca7820fbu,
    0xfb0af54eu, 0xd8feb397u, 0x454056acu, 0xba489527u, 0x55533a3au, 0x20838d87u, 0xfe6ba9b7u, 0xd096954bu,
    0x55a867bcu, 0xa1159a58u, 0xcca92963u, 0x99e1db33u, 0xa62a4a56u, 0x3f3125f9u, 0x5ef47e1cu, 0x9029317cu,
    0xfdf8e802u, 0x04272f70u, 0x80bb155cu, 0x05282ce3u, 0x95c11548u, 0xe4c66d22u, 0x48c1133fu, 0xc70f86dcu,
    0x07f9c9eeu, 0x41041f0fu, 0x404779a4u, 0x5d886e17u, 0x325f51ebu, 0xd59bc0d1u, 0xf2bcc18fu, 0x41113564u,
    0x257b7834u, 0x602a9c60u, 0xdff8e8a3u, 0x1f636c1bu, 0x0e12b4c2u, 0x02e1329eu, 0xaf664fd1u, 0xcad18115u,
    0x6b2395e0u, 0x333e92e1u, 0x3b240b62u, 0xeebeb922u, 0x85b2a20eu, 0xe6ba0d99u, 0xde720c8cu, 0x2da2f728u,
    0xd0127845u, 0x95b794fdu, 0x647d0862u, 0xe7ccf5f0u, 0x5449a36fu, 0x877d48fau, 0xc39dfd27u, 0xf33e8d1eu,
    0x0a476341u, 0x992eff74u, 0x3a6f6eabu, 0xf4f8fd37u, 0xa812dc60u, 0xa1ebddf8u, 0x991be14cu, 0xdb6e6b0du,
    0xc67b5510u, 0x6d672c37u, 0x2765d43bu, 0xdcd0e804u, 0xf1290dc7u, 0xcc00ffa3u, 0xb5390f92u, 0x690fed0bu,
    0x667b9ffbu, 0xcedb7d9cu, 0xa091cf0bu, 0xd9155ea3u, 0xbb132f88u, 0x515bad24u, 0x7b9479bfu, 0x763bd6ebu,
    0x37392eb3u, 0xcc115979u, 0x8026e297u, 0xf42e312du, 0x6842ada7u, 0xc66a2b3bu, 0x12754cccu, 0x782ef11cu,
    0x6a124237u, 0xb79251e7u, 0x06a1bbe6u, 0x4bfb6350u, 0x1a6b1018u, 0x11caedfau, 0x3d25bdd8u, 0xe2e1c3c9u,
    0x44421659u, 0x0a121386u, 0xd90cec6eu, 0xd5abea2au, 0x64af674eu, 0xda86a85fu, 0xbebfe988u, 0x64e4c3feu,
    0x9dbc8057u, 0xf0f7c086u, 0x60787bf8u, 0x6003604du, 0xd1fd8346u, 0xf6381fb0u, 0x7745ae04u, 0xd736fcccu,
    0x83426b33u, 0xf01eab71u, 0xb0804187u, 0x3c005e5fu, 0x77a057beu, 0xbde8ae24u, 0x55464299u, 0xbf582e61u,
    0x4e58f48fu, 0xf2ddfda2u, 0xf474ef38u, 0x8789bdc2u, 0x5366f9c3u, 0xc8b38e74u, 0xb475f255u, 0x46fcd9b9u,
    0x7aeb2661u, 0x8b1ddf84u, 0x846a0e79u, 0x915f95e2u, 0x466e598eu, 0x20b45770u, 0x8cd55591u, 0xc902de4cu,
    0xb90bace1u, 0xbb8205d0u, 0x11a86248u, 0x7574a99eu, 0xb77f19b6u, 0xe0a9dc09u, 0x662d09a1u, 0xc4324633u,
    0xe85a1f02u, 0x09f0be8cu, 0x4a99a025u, 0x1d6efe10u, 0x1ab93d1du, 0x0ba5a4dfu, 0xa186f20fu, 0x2868f169u,
    0xdcb7da83u, 0x573906feu, 0xa1e2ce9bu, 0x4fcd7f52u, 0x50115e01u, 0xa70683fau, 0xa002b5c4u, 0x0de6d027u,
    0x9af88c27u, 0x773f8641u, 0xc3604c06u, 0x61a806b5u, 0xf0177a28u, 0xc0f586e0u, 0x006058aau, 0x30dc7d62u,
    0x11e69ed7u, 0x2338ea63u, 0x53c2dd94u, 0xc2c21634u, 0xbbcbee56u, 0x90bcb6deu, 0xebfc7da1u, 0xce591d76u,
    0x6f05e409u, 0x4b7c0188u, 0x39720a3du, 0x7c927c24u, 0x86e3725fu, 0x724d9db9u, 0x1ac15bb4u, 0xd39eb8fcu,
    0xed545578u, 0x08fca5b5u, 0xd83d7cd3u, 0x4dad0fc4u, 0x1e50ef5eu, 0xb161e6f8u, 0xa28514d9u, 0x6c51133cu,
    0x6fd5c7e7u, 0x56e14ec4u, 0x362abfceu, 0xddc6c837u, 0xd79a3234u, 0x92638212u, 0x670efa8eu, 0x406000e0u,
};
static const uint32_t kPiS3[256] = {
    0x3a39ce37u, 0xd3faf5cfu, 0xabc27737u, 0x5ac52d1bu, 0x5cb0679eu, 0x4fa33742u, 0xd3822740u, 0x99bc9bbeu,
    0xd5118e9du, 0xbf0f7315u, 0xd62d1c7eu, 0xc700c47bu, 0xb78c1b6bu, 0x21a19045u, 0xb26eb1beu, 0x6a366eb4u,
    0x5748ab2fu, 0xbc946e79u, 0xc6a376d2u, 0x6549c2c8u, 0x530ff8eeu, 0x468dde7du, 0xd5730a1du, 0x4cd04dc6u,
    0x2939bbdbu, 0xa9ba4650u, 0xac9526e8u, 0xbe5ee304u, 0xa1fad5f0u, 0x6a2d519au, 0x63ef8ce2u, 0x9a86ee22u,
    0xc089c2b8u, 0x43242ef6u, 0xa51e03aau, 0x9cf2d0a4u, 0x83c061bau, 0x9be96a4du, 0x8fe51550u, 0xba645bd6u,
    0x2826a2f9u, 0xa73a3ae1u, 0x4ba99586u, 0xef5562e9u, 0xc72fefd3u, 0xf752f7dau, 0x3f046f69u, 0x77fa0a59u,
    0x80e4a915u, 0x87b08601u, 0x9b09e6adu, 0x3b3ee593u, 0xe990fd5au, 0x9e34d797u, 0x2cf0b7d9u, 0x022b8b51u,
    0x96d5ac3au, 0x017da67du, 0xd1cf3ed6u, 0x7c7d2d28u, 0x1f9f25cfu, 0xadf2b89bu, 0x5ad6b472u, 0x5a88f54cu,
    0xe029ac71u, 0xe019a5e6u, 0x47b0acfdu, 0xed93fa9bu, 0xe8d3c48du, 0x283b57ccu, 0xf8d56629u, 0x79132e28u,
    0x785f0191u, 0xed756055u, 0xf7960e44u, 0xe3d35e8cu, 0x15056dd4u, 0x88f46dbau, 0x03a16125u, 0x0564f0bdu,
    0xc3eb9e15u, 0x3c9057a2u, 0x97271aecu, 0xa93a072au, 0x1b3f6d9bu, 0x1e6321f5u, 0xf59c66fbu, 0x26dcf319u,
    0x7533d928u, 0xb155fdf5u, 0x03563482u, 0x8aba3cbbu, 0x28517711u, 0xc20ad9f8u, 0xabcc5167u, 0xccad925fu,
    0x4de81751u, 0x3830dc8eu, 0x379d5862u, 0x9320f991u, 0xea7a90c2u, 0xfb3e7bceu, 0x5121ce64u, 0x774fbe32u,
    0xa8b6e37eu, 0xc3293d46u, 0x48de5369u, 0x6413e680u, 0xa2ae0810u, 0xdd6db224u, 0x69852dfdu, 0x09072166u,
    0xb39a460au, 0x6445c0ddu, 0x586cdecfu, 0x1c20c8aeu, 0x5bbef7ddu, 0x1b588d40u, 0xccd2017fu, 0x6bb4e3bbu,
    0xdda26a7eu, 0x3a59ff45u, 0x3e350a44u, 0xbcb4cdd5u, 0x72eacea8u, 0xfa6484bbu, 0x8d6612aeu, 0xbf3c6f47u,
    0xd29be463u, 0x542f5d9eu, 0xaec2771bu, 0xf64e6370u, 0x740e0d8du, 0xe75b1357u, 0xf8721671u, 0xaf537d5du,
    0x4040cb08u, 0x4eb4e2ccu, 0x34d2466au, 0x0115af84u, 0xe1b00428u, 0x95983a1du, 0x06b89fb4u, 0xce6ea048u,
    0x6f3f3b82u, 0x3520ab82u, 0x011a1d4bu, 0x277227f8u, 0x611560b1u, 0xe7933fdcu, 0xbb3a792bu, 0x344525bdu,
    0xa08839e1u, 0x51ce794bu, 0x2f32c9b7u, 0xa01fbac9u, 0xe01cc87eu, 0xbcc7d1f6u, 0xcf0111c3u, 0xa1e8aac7u,
    0x1a908749u, 0xd44fbd9au, 0xd0dadecbu, 0xd50ada38u, 0x0339c32au, 0xc6913667u, 0x8df9317cu, 0xe0b12b4fu,
    0xf79e59b7u, 0x43f5bb3au, 0xf2d519ffu, 0x27d9459cu, 0xbf97222cu, 0x15e6fc2au, 0x0f91fc71u, 0x9b941525u,
    0xfae59361u, 0xceb69cebu, 0xc2a86459u, 0x12baa8d1u, 0xb6c1075eu, 0xe3056a0cu, 0x10d25065u, 0xcb03a442u,
    0xe0ec6e0eu, 0x1698db3bu, 0x4c98a0beu, 0x3278e964u, 0x9f1f9532u, 0xe0d392dfu, 0xd3a0342bu, 0x8971f21eu,
    0x1b0a7441u, 0x4ba3348cu, 0xc5be7120u, 0xc37632d8u, 0xdf359f8du, 0x9b992f2eu, 0xe60b6f47u, 0x0fe3f11du,
    0xe54cda54u, 0x1edad891u, 0xce6279cfu, 0xcd3e7e6fu, 0x1618b166u, 0xfd2c1d05u, 0x848fd2c5u, 0xf6fb2299u,
    0xf523f357u, 0xa6327623u, 0x93a83531u, 0x56cccd02u, 0xacf08162u, 0x5a75ebb5u, 0x6e163697u, 0x88d273ccu,
    0xde966292u, 0x81b949d0u, 0x4c50901bu, 0x71c65614u, 0xe6c6c7bdu, 0x327a140au, 0x45e1d006u, 0xc3f27b9au,
    0xc9aa53fdu, 0x62a80f00u, 0xbb25bfe2u, 0x35bdd2f6u, 0x71126905u, 0xb2040222u, 0xb6cbcf7cu, 0xcd769c2bu,
    0x53113ec0u, 0x1640e3d3u, 0x38abbd60u, 0x2547adf0u, 0xba38209cu, 0xf746ce76u, 0x77afa1c5u, 0x20756060u,
    0x85cbfe4eu, 0x8ae88dd8u, 0x7aaaf9b0u, 0x4cf9aa7eu, 0x1948c25cu, 0x02fb8a8cu, 0x01c36ae4u, 0xd6ebe1f9u,
    0x90d4f869u, 0xa65cdea0u, 0x3f09252du, 0xc208e69fu, 0xb74e6132u, 0xce77e25bu, 0x578fdfe3u, 0x3ac372e6u,
};


struct KifArchive::Blowfish {
    uint32_t P[18];
    uint32_t S[4][256];

    void init(const uint8_t* key, size_t keylen) {
        std::memcpy(P, kPiP, sizeof(P));
        std::memcpy(S[0], kPiS0, sizeof(S[0]));
        std::memcpy(S[1], kPiS1, sizeof(S[1]));
        std::memcpy(S[2], kPiS2, sizeof(S[2]));
        std::memcpy(S[3], kPiS3, sizeof(S[3]));
        size_t j = 0;
        for (int i = 0; i < 18; ++i) {
            uint32_t d = 0;
            for (int k = 0; k < 4; ++k) {
                d = (d << 8) | key[j];
                j = (j + 1) % keylen;
            }
            P[i] ^= d;
        }
        uint32_t l = 0, r = 0;
        for (int i = 0; i < 18; i += 2) {
            encipher(l, r);
            P[i] = l;
            P[i + 1] = r;
        }
        for (int b = 0; b < 4; ++b) {
            for (int i = 0; i < 256; i += 2) {
                encipher(l, r);
                S[b][i] = l;
                S[b][i + 1] = r;
            }
        }
    }
    static uint32_t F(const uint32_t* P, const uint32_t (*S)[256], uint32_t x) {
        (void)P;
        return ((S[0][(x >> 24) & 0xFF] + S[1][(x >> 16) & 0xFF]) ^ S[2][(x >> 8) & 0xFF]) + S[3][x & 0xFF];
    }
    void encipher(uint32_t& l, uint32_t& r) const {
        for (int i = 0; i < 16; ++i) {
            l ^= P[i];
            r ^= F(P, S, l);
            std::swap(l, r);
        }
        std::swap(l, r);
        r ^= P[16];
        l ^= P[17];
    }
    void decipher_block(uint32_t& l, uint32_t& r) const {
        for (int i = 17; i > 1; --i) {
            l ^= P[i];
            r ^= F(P, S, l);
            std::swap(l, r);
        }
        std::swap(l, r);
        r ^= P[1];
        l ^= P[0];
    }
};

namespace {
struct Twister {
    uint32_t mt[624];
    int idx = 624;
    void reseed(uint32_t seed) {
        for (int i = 0; i < 624; ++i) {
            uint32_t upper = seed & 0xFFFF0000u;
            seed = seed * 69069u + 1u;
            mt[i] = upper | ((seed & 0xFFFF0000u) >> 16);
            seed = seed * 69069u + 1u;
        }
        idx = 624;
    }
    uint32_t next() {
        if (idx >= 624) {
            for (int k = 0; k < 227; ++k) {
                uint32_t y = (mt[k] & 0x80000000u) | (mt[k + 1] & 0x7FFFFFFFu);
                mt[k] = mt[k + 397] ^ (y >> 1) ^ ((y & 1) ? 0x9908B0DFu : 0u);
            }
            for (int k = 227; k < 623; ++k) {
                uint32_t y = (mt[k] & 0x80000000u) | (mt[k + 1] & 0x7FFFFFFFu);
                mt[k] = mt[k - 227] ^ (y >> 1) ^ ((y & 1) ? 0x9908B0DFu : 0u);
            }
            uint32_t y = (mt[623] & 0x80000000u) | (mt[0] & 0x7FFFFFFFu);
            mt[623] = mt[396] ^ (y >> 1) ^ ((y & 1) ? 0x9908B0DFu : 0u);
            idx = 0;
        }
        uint32_t y = mt[idx++];
        y ^= y >> 11;
        y ^= (y << 7) & 0x9D2C5680u;
        y ^= (y << 15) & 0xEFC60000u;
        y ^= y >> 18;
        return y;
    }
};

const char kAlphabet[] = "zyxwvutsrqponmlkjihgfedcbaZYXWVUTSRQPONMLKJIHGFEDCBA";
int alpha_index(uint8_t c) {
    for (int i = 0; i < 52; ++i)
        if ((uint8_t)kAlphabet[i] == c) return i;
    return -1;
}

std::string lower_ascii(std::string s) {
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return s;
}

std::string unpack_name(const uint8_t* raw, size_t n, int shift) {
    std::string out;
    int k = shift;
    for (size_t i = 0; i < n && raw[i]; ++i) {
        uint8_t c = raw[i];
        int j = alpha_index(c);
        if (j >= 0) {
            j -= k % 52;
            if (j < 0) j += 52;
            c = (uint8_t)kAlphabet[51 - j];
        }
        out.push_back((char)c);
        ++k;
    }
    return out;
}

const char* ext_for_head(const uint8_t* h, size_t n) {
    auto starts = [&](const char* s, size_t l) { return n >= l && std::memcmp(h, s, l) == 0; };
    if (starts("HG-3", 4)) return "hg3";
    if (starts("HG-2", 4)) return "hg2";
    if (starts("CatScene", 8)) return "cst";
    if (starts("OggS", 4)) return "ogg";
    if (starts("PSB", 4) || starts("mdf", 4)) return "psb";
    if (starts("RIFF", 4)) return "wav";
    if (n >= 4 && h[0] == 0x89 && h[1] == 'P' && h[2] == 'N' && h[3] == 'G') return "png";
    if (starts("FES", 3)) return "fes";
    if (starts("KCS\0", 4)) return "kcs";
    if (starts("BM", 2)) return "bmp";
    return nullptr;
}

}  // namespace

uint32_t name_key_from_vcode(const std::string& vcode) {
    static uint32_t table[256];
    static bool init = false;
    if (!init) {
        for (int i = 0; i < 256; ++i) {
            uint32_t c = (uint32_t)i << 24;
            for (int k = 0; k < 8; ++k) c = (c & 0x80000000u) ? ((c << 1) ^ 0x04C11DB7u) : (c << 1);
            table[i] = c;
        }
        init = true;
    }
    bool ok = false;
    std::string sj = cp932_to_utf8(vcode, &ok);
    (void)sj;
    // 直接按字节喂入（vcode 为 ASCII）
    uint32_t key = 0xFFFFFFFFu;
    for (unsigned char c : vcode) key = ~table[(key >> 24) ^ c] ^ (key << 8);
    return key;
}

std::string unscramble_name(const uint8_t* raw, size_t n, int shift) { return unpack_name(raw, n, shift); }

KifArchive::KifArchive() = default;
KifArchive::~KifArchive() { close(); }

void KifArchive::close() {
    if (fp_) {
        std::fclose(fp_);
        fp_ = nullptr;
    }
    delete bf_;
    bf_ = nullptr;
    entries_.clear();
    by_name_.clear();
    encrypted_ = false;
}

bool KifArchive::open(const std::string& path, uint32_t vcode_key, std::string* err) {
    close();
    path_ = path;
    fp_ = open_file_utf8(path, "rb");
    if (!fp_) {
        if (err) *err = "open failed: " + path;
        return false;
    }
    CS2_FSEEK(fp_, 0, SEEK_END);
    long long fsz_l = (long long)CS2_FTELL(fp_);
    uint64_t fsize = fsz_l > 0 ? (uint64_t)fsz_l : 0;
    std::fseek(fp_, 0, SEEK_SET);
    auto fail = [&](const std::string& m) {
        if (err) *err = m;
        close();
        return false;
    };
    if (fsize < 8) return fail("too small");
    uint8_t head[8];
    if (std::fread(head, 1, 8, fp_) != 8) return fail("read head");
    if (std::memcmp(head, "KIF\0", 4) != 0) return fail("not KIF");
    uint32_t count = le32(head + 4);
    if (count == 0 || count > (1u << 20)) return fail("bad count");
    bool enc = false;
    if (count * 0x48ull + 8 <= fsize) {
        uint8_t first[11];
        std::fseek(fp_, 8, SEEK_SET);
        if (std::fread(first, 1, 11, fp_) == 11 && std::memcmp(first, "__key__.dat", 11) == 0) enc = true;
    }
    if (enc) {
        if (8ull + (uint64_t)count * 0x48ull > fsize) return fail("truncated table");
        std::vector<uint8_t> table((size_t)count * 0x48);
        std::fseek(fp_, 8, SEEK_SET);
        if (std::fread(table.data(), 1, table.size(), fp_) != table.size()) return fail("read table");
        uint32_t seed = le32(table.data() + 0x44);
        Twister tw;
        tw.reseed(seed);
        uint32_t kword = tw.next();
        uint8_t bkey[4] = {(uint8_t)(kword & 0xFF), (uint8_t)((kword >> 8) & 0xFF), (uint8_t)((kword >> 16) & 0xFF),
                           (uint8_t)((kword >> 24) & 0xFF)};
        bf_ = new Blowfish();
        bf_->init(bkey, 4);
        encrypted_ = true;
        entries_.reserve(count - 1);
        for (uint32_t i = 1; i < count; ++i) {
            const uint8_t* base = table.data() + (size_t)i * 0x48;
            uint32_t o = le32(base + 0x40) + i;
            uint32_t s = le32(base + 0x44);
            uint32_t l = o, r = s;
            bf_->decipher_block(l, r);
            KifEntry e;
            e.offset = l;
            e.size = r;
            if ((uint64_t)l + (uint64_t)r > fsize) return fail("entry out of range");
            if (vcode_key != 0) {
                Twister nt;
                nt.reseed(vcode_key + i);
                uint32_t nk = nt.next();
                int shift = (int)(uint8_t)((nk >> 24) + (nk >> 16) + (nk >> 8) + nk);
                e.name = unpack_name(base, 0x40, shift);
                e.named = !e.name.empty();
            } else {
                // 暂存原始名在 name 中，稍后从内容恢复
                size_t len = 0;
                while (len < 0x40 && base[len]) ++len;
                e.name.assign((const char*)base, len);
                e.named = false;
            }
            entries_.push_back(e);
        }
        if (vcode_key == 0) {
            // 从内容魔数恢复每个条目的移位
            for (size_t i = 0; i < entries_.size(); ++i) {
                uint8_t h[16] = {0};
                read_head((int)i, h, 16);
                const char* ext = ext_for_head(h, 16);
                if (!ext) continue;
                std::string suffix = std::string(".") + ext;
                int found = -1, matches = 0;
                for (int s = 0; s < 26; ++s) {
                    std::string cand = lower_ascii(unpack_name((const uint8_t*)entries_[i].name.data(), entries_[i].name.size(), s));
                    if (cand.size() >= suffix.size() && cand.compare(cand.size() - suffix.size(), suffix.size(), suffix) == 0) {
                        found = s;
                        ++matches;
                    }
                }
                if (matches == 1) {
                    entries_[i].name = unpack_name((const uint8_t*)entries_[i].name.data(), entries_[i].name.size(), found);
                    entries_[i].shift = (uint8_t)found;
                    entries_[i].named = true;
                }
            }
        }
    } else {
        bool ok = false;
        for (int nl : {0x40, 0x20}) {
            if (8ull + (uint64_t)count * (uint64_t)(nl + 8) > fsize) continue;
            std::vector<uint8_t> table((size_t)count * (nl + 8));
            std::fseek(fp_, 8, SEEK_SET);
            if (std::fread(table.data(), 1, table.size(), fp_) != table.size()) continue;
            entries_.clear();
            ok = true;
            for (uint32_t i = 0; i < count; ++i) {
                const uint8_t* base = table.data() + (size_t)i * (nl + 8);
                size_t len = 0;
                while (len < (size_t)nl && base[len]) ++len;
                KifEntry e;
                e.name.assign((const char*)base, len);
                e.offset = le32(base + nl);
                e.size = le32(base + nl + 4);
                if (e.name.empty() || e.offset < 8ull + table.size() || e.offset + e.size > fsize) {
                    ok = false;
                    break;
                }
                e.named = true;
                entries_.push_back(e);
            }
            if (ok) break;
        }
        if (!ok || entries_.empty()) return fail("plain table not understood");
    }
    by_name_.clear();
    for (int i = 0; i < (int)entries_.size(); ++i) {
        if (!entries_[i].named) continue;
        std::string k = lower_ascii(entries_[i].name);
        by_name_[k] = i;
    }
    return true;
}

int KifArchive::find(const std::string& name) const {
    auto it = by_name_.find(lower_ascii(name));
    return it == by_name_.end() ? -1 : it->second;
}

bool KifArchive::read_range(int index, uint64_t off, uint64_t len, uint8_t* out) const {
    if (!fp_ || index < 0 || index >= (int)entries_.size()) return false;
    const KifEntry& e = entries_[index];
    if (off >= e.size) return false;
    uint64_t end = std::min<uint64_t>(e.size, off + len);
    if (end <= off) return false;
    uint64_t start = off;
    uint64_t block_start = start / 8 * 8;
    uint64_t whole = (uint64_t)e.size / 8 * 8;
    uint64_t req_end = (end + 7) / 8 * 8;
    if (req_end > e.size) req_end = e.size;
    uint64_t block_end = req_end;
    std::vector<uint8_t> buf((size_t)(block_end - block_start));
    if (CS2_FSEEK(fp_, (long long)(e.offset + block_start), SEEK_SET) != 0) return false;
    if (std::fread(buf.data(), 1, buf.size(), fp_) != buf.size()) return false;
    if (encrypted_ && bf_) {
        uint64_t cend = std::min<uint64_t>(block_end, whole);
        for (uint64_t p = 0; p + 8 <= cend - block_start; p += 8) {
            uint32_t l = le32(buf.data() + p), r = le32(buf.data() + p + 4);
            bf_->decipher_block(l, r);
            buf[p] = (uint8_t)(l & 0xFF);
            buf[p + 1] = (uint8_t)((l >> 8) & 0xFF);
            buf[p + 2] = (uint8_t)((l >> 16) & 0xFF);
            buf[p + 3] = (uint8_t)((l >> 24) & 0xFF);
            buf[p + 4] = (uint8_t)(r & 0xFF);
            buf[p + 5] = (uint8_t)((r >> 8) & 0xFF);
            buf[p + 6] = (uint8_t)((r >> 16) & 0xFF);
            buf[p + 7] = (uint8_t)((r >> 24) & 0xFF);
        }
    }
    std::memcpy(out, buf.data() + (start - block_start), (size_t)(end - start));
    return true;
}

bool KifArchive::read(int index, std::vector<uint8_t>& out) const {
    if (index < 0 || index >= (int)entries_.size()) return false;
    out.resize(entries_[index].size);
    if (entries_[index].size == 0) return true;
    return read_range(index, 0, entries_[index].size, out.data());
}

bool KifArchive::read_head(int index, uint8_t* out, size_t n) const {
    if (index < 0 || index >= (int)entries_.size()) return false;
    uint64_t len = std::min<uint64_t>(n, entries_[index].size);
    if (len == 0) return false;
    return read_range(index, 0, len, out);
}

// ============================ HG-3 图像 ============================
namespace {

inline uint32_t spread2(uint32_t i) { return ((i & 0xC0u) << 18) | ((i & 0x30u) << 12) | ((i & 0x0Cu) << 6) | (i & 0x03u); }

inline uint8_t unfold8(uint8_t v) { return (v & 1) ? (uint8_t)((v >> 1) ^ 0xFF) : (uint8_t)(v >> 1); }

struct BitReader {
    const uint8_t* p;
    size_t n;
    size_t pos = 0;
    int bi = 0;
    int bit() {
        if (pos >= n) return 0;
        int v = (p[pos] >> bi) & 1;
        if (++bi == 8) {
            bi = 0;
            ++pos;
        }
        return v;
    }
    bool gamma(int& out) {
        int zeros = 0;
        while (bit() == 0) {
            if (++zeros >= 32 || pos >= n) return false;
        }
        uint32_t v = 1;
        for (int i = 0; i < zeros; ++i) v = (v << 1) | (uint32_t)bit();
        out = (int)v;
        return true;
    }
};

bool inflate_zlib(const uint8_t* src, size_t src_len, size_t expected, std::vector<uint8_t>& out) {
    out.assign(expected, 0);
    mz_ulong dst_len = (mz_ulong)expected;
    int rc = mz_uncompress(out.data(), &dst_len, src, (mz_ulong)src_len);
    if (rc != MZ_OK) {
        // 某些流带额外尾部字节；尝试 tinfl 兼容路径
        size_t heap_len = 0;
        void* heap = tinfl_decompress_mem_to_heap(src, src_len, &heap_len, TINFL_FLAG_PARSE_ZLIB_HEADER);
        if (!heap) return false;
        size_t n = std::min(heap_len, expected);
        std::memcpy(out.data(), heap, n);
        mz_free(heap);
        if (heap_len < expected) out.resize((size_t)heap_len);
        return true;
    }
    if (dst_len < expected) out.resize((size_t)dst_len);
    return true;
}

bool decode_part(const uint8_t* data, size_t n, size_t p, size_t end, int width, int height, int bpp,
                 std::vector<uint8_t>& rgba) {
    (void)n;
    if (end < p + 24) return false;
    int top = (int)le32(data + p);
    int rows = (int)le32(data + p + 4);
    int dp = (int)le32(data + p + 8);
    int ds = (int)le32(data + p + 12);
    int cp = (int)le32(data + p + 16);
    int cs = (int)le32(data + p + 20);
    size_t ds0 = p + 24;
    if (top < 0 || rows <= 0 || top + rows > height || ds < 0 || cs < 0 || ds0 + (size_t)dp + (size_t)cp > end) return false;
    std::vector<uint8_t> data_u, ctl;
    if (!inflate_zlib(data + ds0, (size_t)dp, (size_t)ds, data_u)) return false;
    if (!inflate_zlib(data + ds0 + dp, (size_t)cp, (size_t)cs, ctl)) return false;
    BitReader br{ctl.data(), ctl.size()};
    bool copy = br.bit() != 0;
    int total = 0;
    if (!br.gamma(total)) return false;
    int pixel_size = bpp / 8;
    int stride = width * pixel_size;
    if (total != stride * rows) return false;
    std::vector<uint8_t> planar((size_t)total, 0);
    size_t src = 0, dst = 0;
    while (dst < (size_t)total) {
        int cnt = 0;
        if (!br.gamma(cnt) || cnt <= 0 || dst + (size_t)cnt > (size_t)total) return false;
        if (copy) {
            if (src + (size_t)cnt > data_u.size()) return false;
            std::memcpy(planar.data() + dst, data_u.data() + src, (size_t)cnt);
            src += (size_t)cnt;
        }
        dst += (size_t)cnt;
        copy = !copy;
    }
    int plane = total / 4;
    std::vector<uint8_t> pixels((size_t)total, 0);
    for (int i = 0; i < plane; ++i) {
        uint32_t v = (spread2(planar[i]) << 6) | (spread2(planar[plane + i]) << 4) | (spread2(planar[2 * plane + i]) << 2) |
                     spread2(planar[3 * plane + i]);
        pixels[(size_t)i * 4] = unfold8((uint8_t)(v & 0xFF));
        pixels[(size_t)i * 4 + 1] = unfold8((uint8_t)((v >> 8) & 0xFF));
        pixels[(size_t)i * 4 + 2] = unfold8((uint8_t)((v >> 16) & 0xFF));
        pixels[(size_t)i * 4 + 3] = unfold8((uint8_t)((v >> 24) & 0xFF));
    }
    for (int x = pixel_size; x < stride; ++x) pixels[(size_t)x] = (uint8_t)(pixels[(size_t)x] + pixels[(size_t)(x - pixel_size)]);
    for (int y = 1; y < rows; ++y) {
        size_t line = (size_t)y * stride, prev = line - stride;
        for (int x = 0; x < stride; ++x) pixels[line + x] = (uint8_t)(pixels[line + x] + pixels[prev + x]);
    }
    for (int y = 0; y < rows; ++y) {
        size_t srow = (size_t)(rows - 1 - y) * stride;
        size_t o = ((size_t)(top + y) * width) * 4;
        for (int x = 0; x < width; ++x) {
            size_t s = srow + (size_t)x * pixel_size;
            rgba[o] = pixels[s + 2];
            rgba[o + 1] = pixels[s + 1];
            rgba[o + 2] = pixels[s];
            rgba[o + 3] = pixel_size == 4 ? pixels[s + 3] : 255;
            o += 4;
        }
    }
    return true;
}

bool decode_hg3_impl(const uint8_t* bytes, size_t size, const std::vector<int>* wanted, bool pixels,
                     std::vector<Hg3Frame>& frames, std::string* err) {
    frames.clear();
    if (size < 0x14 || std::memcmp(bytes, "HG-3", 4) != 0) {
        if (err) *err = "not HG-3";
        return false;
    }
    size_t fs = le32(bytes + 4);
    int guard = 0;
    while (fs + 8 <= size && guard++ < 4096) {
        uint32_t nxt = le32(bytes + fs);
        int id = (int)le32(bytes + fs + 4);
        struct Sec {
            std::string name;
            size_t p, e;
        };
        std::vector<Sec> secs;
        size_t tag = fs + 8;
        while (tag + 16 <= size) {
            std::string name;
            for (int i = 0; i < 8 && bytes[tag + i]; ++i) name.push_back((char)bytes[tag + i]);
            uint32_t nx = le32(bytes + tag + 8);
            uint32_t len = le32(bytes + tag + 12);
            size_t p = tag + 16, e = std::min(size, p + (size_t)len);
            secs.push_back({name, p, e});
            if (nx == 0) break;
            if (tag + nx >= size) break;
            tag += nx;
        }
        const Sec* info = nullptr;
        for (const auto& s : secs)
            if (s.name == "stdinfo") info = &s;
        if (!info || info->e - info->p < 40) {
            if (err) *err = "frame has no stdinfo";
            return false;
        }
        size_t p = info->p;
        Hg3Frame f;
        f.id = id;
        f.width = (int)le32(bytes + p);
        f.height = (int)le32(bytes + p + 4);
        f.bpp = (int)le32(bytes + p + 8);
        f.offset_x = le32s(bytes + p + 12);
        f.offset_y = le32s(bytes + p + 16);
        f.canvas_w = (int)le32(bytes + p + 20);
        f.canvas_h = (int)le32(bytes + p + 24);
        f.base_x = le32s(bytes + p + 32);
        f.base_y = le32s(bytes + p + 36);
        if (f.width <= 0 || f.height <= 0 || f.width > 16384 || f.height > 16384) {
            if (err) *err = "bad frame size";
            return false;
        }
        bool want = false;
        if (wanted) {
            for (int w : *wanted)
                if (w == id) want = true;
        } else {
            want = true;
        }
        if (pixels && want) {
            f.rgba.assign((size_t)f.width * (size_t)f.height * 4, 0);
            const Sec* jpg = nullptr;
            const Sec* alpha = nullptr;
            for (const auto& s : secs) {
                if (s.name == "img_jpg") jpg = &s;
                if (s.name == "img_al") alpha = &s;
            }
            if (jpg) {
                Image img;
                if (!decode_image_auto(bytes + jpg->p, jpg->e - jpg->p, img, err)) {
                    f.rgba.assign((size_t)f.width * (size_t)f.height * 4, 0);
                } else {
                    for (int y = 0; y < std::min(f.height, img.height); ++y) {
                        for (int x = 0; x < std::min(f.width, img.width); ++x) {
                            const uint8_t* s = img.bgra.data() + ((size_t)y * img.width + x) * 4;
                            uint8_t* d = f.rgba.data() + ((size_t)y * f.width + x) * 4;
                            d[0] = s[2];
                            d[1] = s[1];
                            d[2] = s[0];
                            d[3] = 255;
                        }
                    }
                    std::vector<uint8_t> aplane((size_t)f.width * f.height, 255);
                    if (alpha && alpha->e - alpha->p >= 8) {
                        int packed = (int)le32(bytes + alpha->p);
                        int asize = (int)le32(bytes + alpha->p + 4);
                        size_t st = alpha->p + 8;
                        if (asize == f.width * f.height && st + (size_t)packed <= alpha->e) {
                            std::vector<uint8_t> tmp;
                            if (inflate_zlib(bytes + st, (size_t)packed, (size_t)asize, tmp) && tmp.size() >= (size_t)asize)
                                aplane = tmp;
                        }
                    }
                    for (size_t i = 0; i < aplane.size(); ++i) f.rgba[i * 4 + 3] = aplane[i];
                }
            } else {
                bool ok = true;
                bool any = false;
                for (const auto& s : secs) {
                    if (s.name.size() > 3 && s.name.compare(0, 3, "img") == 0) {
                        bool alldig = s.name != "imgmode";
                        for (size_t i = 3; i < s.name.size(); ++i)
                            if (s.name[i] < '0' || s.name[i] > '9') alldig = false;
                        if (!alldig) continue;
                        any = true;
                        if (f.bpp != 32 && f.bpp != 24) {
                            ok = false;
                            break;
                        }
                        if (!decode_part(bytes, size, s.p, s.e, f.width, f.height, f.bpp, f.rgba)) ok = false;
                    }
                }
                if (!any || !ok) {
                    f.rgba.assign((size_t)f.width * (size_t)f.height * 4, 0);
                }
            }
        }
        frames.push_back(std::move(f));
        if (nxt == 0) break;
        if (fs + nxt > size) break;
        fs += nxt;
    }
    return !frames.empty();
}

}  // namespace

bool hg3_decode(const uint8_t* data, size_t size, std::vector<Hg3Frame>& frames, bool pixels, std::string* err) {
    return decode_hg3_impl(data, size, nullptr, pixels, frames, err);
}

bool hg3_decode_ids(const uint8_t* data, size_t size, const std::vector<int>& ids, std::vector<Hg3Frame>& frames,
                    std::string* err) {
    return decode_hg3_impl(data, size, &ids, true, frames, err);
}

// ============================ CatScene ============================
bool CstScene::parse(const uint8_t* data, size_t size, std::string* err) {
    lines.clear();
    block_count = 0;
    if (size < 16 || std::memcmp(data, "CatScene", 8) != 0) {
        if (err) *err = "not CatScene";
        return false;
    }
    uint32_t packed = le32(data + 8), out_size = le32(data + 12);
    std::vector<uint8_t> body;
    if (packed == 0) {
        size_t n = std::min<size_t>(out_size, size - 16);
        body.assign(data + 16, data + 16 + n);
    } else {
        if (16ull + packed > size || out_size > (256ull << 20)) {
            if (err) *err = "bad cst sizes";
            return false;
        }
        if (!inflate_zlib(data + 16, packed, out_size, body)) {
            if (err) *err = "cst inflate failed";
            return false;
        }
    }
    if (body.size() < 16) {
        if (err) *err = "cst body too short";
        return false;
    }
    block_count = (int)le32(body.data() + 4);
    uint32_t off_table = le32(body.data() + 8), str_table = le32(body.data() + 12);
    size_t ot = 16 + (size_t)off_table, st = 16 + (size_t)str_table;
    if (ot > st || st > body.size() || (size_t)block_count * 8 + 16 > ot) {
        if (err) *err = "cst tables out of order";
        return false;
    }
    size_t line_count = (st - ot) / 4;
    lines.reserve(line_count);
    for (size_t i = 0; i < line_count; ++i) {
        size_t at = st + (size_t)le32(body.data() + ot + i * 4);
        if (at + 2 > body.size()) continue;
        CstLine ln;
        ln.kind = body[at + 1];
        size_t s = at + 2, e = s;
        while (e < body.size() && body[e] != 0) ++e;
        ln.text = decode_text_bytes(body.data() + s, e - s, nullptr);
        lines.push_back(std::move(ln));
    }
    return true;
}

}  // namespace cs2
}  // namespace vgemu
