// VGEmu core — R11-19 补丁清单模块（vgemu/patch_plan.h）确定性单元测试
// 用法：test_patch_plan [scratch_dir]
// 覆盖：路径规范化、严格 JSON 解析（有效/无效/转义/代理对/重复/忽略）、env 载入与缓存刷新、allows/order/reorder 查询、坏文件/缺文件/超大文件降级。
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "vgemu/patch_plan.h"

namespace fs = std::filesystem;

static int g_fail = 0;
static int g_total = 0;

static void check(const std::string& name, bool ok, const std::string& detail = std::string()) {
    ++g_total;
    std::cout << (ok ? "PASS " : "FAIL ") << name;
    if (!ok && !detail.empty()) std::cout << "  -> " << detail;
    std::cout << "\n";
    if (!ok) ++g_fail;
}

static void set_env(const char* value) {
#ifdef _WIN32
    _putenv_s("VGEMU_PATCH_PLAN", value ? value : "");
#else
    if (value) setenv("VGEMU_PATCH_PLAN", value, 1);
    else unsetenv("VGEMU_PATCH_PLAN");
#endif
}

static bool write_file(const fs::path& p, const std::string& data) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f.write(data.data(), (std::streamsize)data.size());
    return (bool)f;
}

int main(int argc, char** argv) {
    fs::path scratch = argc > 1 ? fs::path(argv[1]) : fs::path("G:/VGEmuTmp/r11/R11-19/patch_plan_test");
    std::error_code ec;
    fs::remove_all(scratch, ec);
    fs::create_directories(scratch, ec);
    if (!fs::is_directory(scratch)) {
        std::cout << "FAIL cannot create scratch dir " << scratch.string() << "\n";
        return 2;
    }
    set_env(nullptr);
    vgemu::reset_patch_plan_cache();

    std::cout << "== normalize ==\n";
    check("lowercases ASCII only", vgemu::patch_plan_normalize_path("Patch.XP3") == "patch.xp3");
    check("backslash -> slash", vgemu::patch_plan_normalize_path("saves\\patch.xp3") == "saves/patch.xp3");
    check("strips ./ and duplicate slashes", vgemu::patch_plan_normalize_path("./a//b/./c") == "a/b/c");
    check("CJK kept, ASCII folded", vgemu::patch_plan_normalize_path("升级补丁/Patch.XP3") == "升级补丁/patch.xp3");
    check("leading/trailing slash trimmed", vgemu::patch_plan_normalize_path("/patch.xp3/") == "patch.xp3");
    check("dotdot rejected", vgemu::patch_plan_normalize_path("../x").empty() && vgemu::patch_plan_normalize_path("a/../b").empty());
    check("empty rejected", vgemu::patch_plan_normalize_path("").empty() && vgemu::patch_plan_normalize_path("./").empty() && vgemu::patch_plan_normalize_path("/").empty());

    std::cout << "== parse_patch_plan_json ==\n";
    {
        // 与 Swift JSONEncoder(.sortedKeys) 输出同形：键按字母序、无空格
        const std::string js = "{\"entries\":[{\"enabled\":false,\"order\":0,\"path\":\"patch.xp3\"},{\"enabled\":true,\"order\":1,\"path\":\"chs.xp3\"},{\"enabled\":true,\"order\":2,\"path\":\"升级补丁/patch.xp3\"},{\"enabled\":true,\"order\":3,\"path\":\"Foo\\\\bar.xp3\"},{\"enabled\":true,\"order\":4,\"path\":\"\\u56fa\\u5b9a\\u5907\\u4efd.mrsync\"}],\"reorder\":true,\"root\":\"C:\\\\\\\\Games\\\\\\\\x\",\"version\":1}";
        vgemu::PatchPlan p;
        bool ok = vgemu::parse_patch_plan_json(js, p);
        check("valid sorted-keys JSON parses", ok && p.active && p.error.empty(), p.error);
        check("entries count + ignored=0", p.entries.size() == 5 && p.ignored == 0, std::to_string(p.entries.size()));
        check("reorder + version + root", p.reorder && p.root == "C:\\\\Games\\\\x");
        check("entry0 disabled", p.entries.size() > 0 && p.entries[0].path == "patch.xp3" && !p.entries[0].enabled && p.entries[0].order == 0);
        check("entry1 enabled order 1", p.entries.size() > 1 && p.entries[1].path == "chs.xp3" && p.entries[1].enabled && p.entries[1].order == 1);
        check("CJK path kept", p.entries.size() > 2 && p.entries[2].path == "升级补丁/patch.xp3");
        check("escaped backslash becomes separator", p.entries.size() > 3 && p.entries[3].path == "foo/bar.xp3", p.entries.size() > 3 ? p.entries[3].path : "");
        check("\\uXXXX decodes UTF-8", p.entries.size() > 4 && p.entries[4].path == "固定备份.mrsync", p.entries.size() > 4 ? p.entries[4].path : "");
    }
    {
        // 代理对（😀 U+1F600）+ 忽略无效条目 + 重复路径以第一次为准 + 缺省 enabled=true / order 递增
        const std::string js = "{\"entries\":[{\"path\":\"a\\ud83d\\ude00b.xp3\"},{\"path\":\"../evil.xp3\"},{\"enabled\":false},{\"path\":42},{\"path\":\"PATCH.xp3\",\"enabled\":false},{\"path\":\"patch.xp3\",\"enabled\":true,\"order\":9},{\"path\":\"c.xp3\",\"order\":-5},{\"path\":\"d.xp3\",\"order\":99999999}],\"version\":1}";
        vgemu::PatchPlan p;
        bool ok = vgemu::parse_patch_plan_json(js, p);
        check("lenient entries parse", ok && p.active);
        check("surrogate pair -> UTF-8", p.entries.size() >= 1 && p.entries[0].path == "a\xF0\x9F\x98\x80" "b.xp3", p.entries.size() >= 1 ? p.entries[0].path : "");
        check("invalid entries ignored (dotdot/missing/非字符串/重复)", p.ignored == 4, std::to_string(p.ignored));
        check("first occurrence wins (disabled kept)", p.entries.size() == 4 && p.entries[1].path == "patch.xp3" && p.entries[1].enabled == false && p.entries[1].order == 0, std::to_string(p.entries.size()));
        check("negative/large order clamped to default 0", p.entries.size() == 4 && p.entries[2].order == 0 && p.entries[3].order == 0);
        check("reorder defaults false", !p.reorder);
    }
    {
        vgemu::PatchPlan p;
        check("reject non-object", !vgemu::parse_patch_plan_json("[1,2]", p) && !p.active && !p.error.empty());
        check("reject missing entries", !vgemu::parse_patch_plan_json("{\"version\":1}", p) && !p.error.empty());
        check("reject bad version", !vgemu::parse_patch_plan_json("{\"version\":2,\"entries\":[]}", p) && !p.error.empty());
        check("empty entries array is valid active plan", vgemu::parse_patch_plan_json("{\"version\":1,\"entries\":[]}", p) && p.active && p.entries.empty());
        check("reject trailing content", !vgemu::parse_patch_plan_json("{\"entries\":[]} x", p));
        check("reject unterminated string", !vgemu::parse_patch_plan_json("{\"entries\":[{\"path\":\"a", p));
        check("reject bad escape", !vgemu::parse_patch_plan_json("{\"entries\":[{\"path\":\"a\\q\"}]}", p));
        check("reject lone surrogate", !vgemu::parse_patch_plan_json("{\"entries\":[{\"path\":\"a\\ud800b\"}]}", p));
        check("reject deep nesting", !vgemu::parse_patch_plan_json(std::string(40, '[') + std::string(40, ']'), p));
        check("empty input rejected", !vgemu::parse_patch_plan_json("", p) && !p.error.empty());
    }

    std::cout << "== env / cache / queries ==\n";
    const fs::path f1 = scratch / "plan1.json";
    const fs::path f2 = scratch / "plan2.json";
    const fs::path f3 = scratch / "plan3.json";
    write_file(f1, "{\"entries\":[{\"path\":\"patch.xp3\",\"enabled\":false,\"order\":0},{\"path\":\"chs.xp3\",\"enabled\":true,\"order\":1},{\"path\":\"升级补丁/patch.xp3\",\"enabled\":false,\"order\":2}],\"reorder\":false,\"version\":1}");
    write_file(f2, "{\"entries\":[{\"path\":\"patch.xp3\",\"enabled\":true,\"order\":0},{\"path\":\"chs.xp3\",\"enabled\":false,\"order\":1}],\"reorder\":true,\"version\":1}");
    write_file(f3, "{\"entries\":[{\"path\":\"chs.xp3\",\"enabled\":true,\"order\":1},{\"path\":\"patch.xp3\",\"enabled\":true,\"order\":0}],\"reorder\":true,\"version\":1}");

    // 未设置 env：全部默认
    check("no env -> plan inactive", !vgemu::active_patch_plan().active && vgemu::active_patch_plan().error.empty());
    check("no env -> allows everything", vgemu::patch_plan_allows("patch.xp3") && vgemu::patch_plan_allows("chs.xp3") && vgemu::patch_plan_allows(""));
    check("no env -> order -1, reorder false", vgemu::patch_plan_order("chs.xp3") == -1 && !vgemu::patch_plan_reorder_enabled());

    set_env(f1.string().c_str());
    check("env plan1 active", vgemu::active_patch_plan().active);
    check("disabled patch.xp3 rejected (case-insensitive)", !vgemu::patch_plan_allows("patch.xp3") && !vgemu::patch_plan_allows("Patch.XP3") && !vgemu::patch_plan_allows("./patch.xp3"));
    check("unlisted data.xp3 still allowed", vgemu::patch_plan_allows("data.xp3"));
    check("enabled chs.xp3 allowed + order 1", vgemu::patch_plan_allows("chs.xp3") && vgemu::patch_plan_order("chs.xp3") == 1);
    check("CJK subdir pack disabled", !vgemu::patch_plan_allows("升级补丁/patch.xp3") && !vgemu::patch_plan_allows("升级补丁\\PATCH.XP3"));
    check("unlisted subdir pack allowed, order -1", vgemu::patch_plan_allows("升级补丁/chs.xp3") && vgemu::patch_plan_order("升级补丁/chs.xp3") == -1);
    check("reorder false for plan1", !vgemu::patch_plan_reorder_enabled());
    check("status line mentions entries=3", vgemu::patch_plan_status_line().find("active=1 entries=3 disabled=2 reorder=0") != std::string::npos, vgemu::patch_plan_status_line());

    // env 变化 → 缓存自动刷新（同一进程内切换清单）
    set_env(f2.string().c_str());
    check("cache refreshes on env change", vgemu::active_patch_plan().active && vgemu::patch_plan_allows("patch.xp3") && !vgemu::patch_plan_allows("chs.xp3"));
    check("reorder true for plan2 + orders", vgemu::patch_plan_reorder_enabled() && vgemu::patch_plan_order("patch.xp3") == 0 && vgemu::patch_plan_order("chs.xp3") == 1);

    // 文件内容变化但 env 相同：缓存命中（不重读）→ reset 后重读
    write_file(f2, "{\"entries\":[{\"path\":\"patch.xp3\",\"enabled\":false,\"order\":0}],\"reorder\":false,\"version\":1}");
    check("same env uses cache", vgemu::patch_plan_allows("patch.xp3"));
    vgemu::reset_patch_plan_cache();
    check("after reset re-reads file", !vgemu::patch_plan_allows("patch.xp3") && !vgemu::patch_plan_reorder_enabled());

    // 坏文件 / 缺失文件 / 超大文件 → 未启用且 allows 全部为 true（安全降级）
    const fs::path bad = scratch / "bad.json";
    write_file(bad, "{not json");
    set_env(bad.string().c_str());
    check("malformed file -> inactive with error, allows all", !vgemu::active_patch_plan().active && !vgemu::active_patch_plan().error.empty() && vgemu::patch_plan_allows("patch.xp3"));
    check("malformed status line has error", vgemu::patch_plan_status_line().find("active=0") != std::string::npos && vgemu::patch_plan_status_line().find("error=") != std::string::npos, vgemu::patch_plan_status_line());
    set_env((scratch / "missing.json").string().c_str());
    check("missing file -> inactive with error", !vgemu::active_patch_plan().active && !vgemu::active_patch_plan().error.empty() && vgemu::patch_plan_allows("patch.xp3"));
    const fs::path big = scratch / "big.json";
    {
        std::string blob = "{\"entries\":[{\"path\":\"" + std::string(600 * 1024, 'a') + "\"}]}";
        write_file(big, blob);
    }
    set_env(big.string().c_str());
    check("oversize file -> inactive with error", !vgemu::active_patch_plan().active && vgemu::active_patch_plan().error == "plan file too large", vgemu::active_patch_plan().error);
    {
        vgemu::PatchPlan p = vgemu::load_patch_plan_file(std::string());
        check("empty path -> inactive without error", !p.active && p.error.empty());
    }
    {
        // 超过 1024 条：截断并记 ignored
        std::string js = "{\"version\":1,\"entries\":[";
        for (int i = 0; i < 1100; ++i) {
            if (i) js += ",";
            js += "{\"path\":\"p" + std::to_string(i) + ".xp3\",\"enabled\":" + (i % 2 == 0 ? "true" : "false") + ",\"order\":" + std::to_string(i) + "}";
        }
        js += "]}";
        vgemu::PatchPlan p;
        bool ok = vgemu::parse_patch_plan_json(js, p);
        check("entries capped at 1024 with ignored counted", ok && p.entries.size() == 1024 && p.ignored == 76, std::to_string(p.entries.size()) + "/" + std::to_string(p.ignored));
    }

    set_env(nullptr);
    vgemu::reset_patch_plan_cache();
    check("unset env restores defaults", !vgemu::active_patch_plan().active && vgemu::patch_plan_allows("patch.xp3"));
    fs::remove_all(scratch, ec);

    std::cout << "SUMMARY: " << g_total << " checks, " << g_fail << " failed\n";
    return g_fail ? 1 : 0;
}
