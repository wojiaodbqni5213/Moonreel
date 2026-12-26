// VGEmu core — R11-19 集成测试：KrkrEngine 挂载阶段消费 VGEMU_PATCH_PLAN（禁用补丁包不挂载；reorder 时按 App 顺序定覆盖优先级）
// 用法：test_patch_plan_krkr [fixture_root] [scratch_dir]
//   fixture_root 由 G:/VGEmuTmp/r11/R11-19/make_fixtures.py 生成（data.xp3 / patch.xp3 / patch2.xp3 / chs.xp3 / 升级补丁/{chs,patch}.xp3）。
// 断言基于 KrkrEngine::mounts()（实际挂载顺序 = 覆盖优先级，最后挂载者优先）与未设置清单时基线完全一致。
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "vgemu/engine.h"
#include "vgemu/krkr_engine.h"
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

static std::string join(const std::vector<std::string>& v) {
    std::string s = "[";
    for (size_t i = 0; i < v.size(); ++i) {
        if (i) s += ", ";
        s += v[i];
    }
    return s + "]";
}

static std::vector<std::string> run_engine(const std::string& root, const std::string& plan_json, const fs::path& plan_file) {
    if (plan_json.empty()) {
        set_env(nullptr);
    } else {
        std::ofstream f(plan_file, std::ios::binary | std::ios::trunc);
        f.write(plan_json.data(), (std::streamsize)plan_json.size());
        f.close();
        set_env(plan_file.string().c_str());
    }
    vgemu::reset_patch_plan_cache();
    std::vector<std::string> mounts;
    {
        vgemu::KrkrEngine eng;
        vgemu::GameSource src = vgemu::make_dir_source(root);
        std::string err;
        eng.start(src, &err);
        mounts = eng.mounts();
    }
    set_env(nullptr);
    vgemu::reset_patch_plan_cache();
    return mounts;
}

int main(int argc, char** argv) {
    const std::string root = argc > 1 ? argv[1] : std::string("G:/VGEmuTmp/r11/R11-19/krkr_fixture");
    const fs::path scratch = argc > 2 ? fs::path(argv[2]) : fs::path("G:/VGEmuTmp/r11/R11-19/krkr_plan_scratch");
    std::error_code ec;
    fs::create_directories(scratch, ec);
    const fs::path plan_file = scratch / "plan.json";
    // UTF-8："升级补丁/"（避免源码/终端编码差异）
    const std::string sub = "\xE5\x8D\x87\xE7\xBA\xA7\xE8\xA1\xA5\xE4\xB8\x81/";
    // JSON 里的同一目录用 \uXXXX（纯 ASCII 字面量）
    const std::string sub_json = "\\u5347\\u7ea7\\u8865\\u4e01/";

    const std::vector<std::string> baseline = {"data.xp3", "patch.xp3", "patch2.xp3", "chs.xp3", sub + "chs.xp3", sub + "patch.xp3"};

    std::cout << "== baseline (no VGEMU_PATCH_PLAN) ==\n";
    std::vector<std::string> m = run_engine(root, "", plan_file);
    check("default mount order unchanged", m == baseline, join(m));

    std::cout << "== disable ==\n";
    m = run_engine(root, "{\"entries\":[{\"enabled\":false,\"order\":0,\"path\":\"patch.xp3\"}],\"reorder\":false,\"version\":1}", plan_file);
    check("disabled patch.xp3 not mounted", m == (std::vector<std::string>{"data.xp3", "patch2.xp3", "chs.xp3", sub + "chs.xp3", sub + "patch.xp3"}), join(m));

    m = run_engine(root, "{\"entries\":[{\"enabled\":false,\"order\":0,\"path\":\"chs.xp3\"},{\"enabled\":false,\"order\":1,\"path\":\"" + sub_json + "patch.xp3\"},{\"enabled\":false,\"order\":2,\"path\":\"PATCH2.XP3\"}],\"reorder\":false,\"version\":1}", plan_file);
    check("root/subdir disables + case-insensitive match", m == (std::vector<std::string>{"data.xp3", "patch.xp3", sub + "chs.xp3"}), join(m));

    m = run_engine(root, "{\"entries\":[{\"enabled\":true,\"order\":0,\"path\":\"patch.xp3\"}],\"reorder\":false,\"version\":1}", plan_file);
    check("enabled=true keeps default order", m == baseline, join(m));

    std::cout << "== reorder ==\n";
    // App 顺序：第 1 位最优先 → 最后挂载。chs 第 1、patch 第 2、patch2 第 3；子目录 chs 第 4、patch 第 5
    const std::string reorderA = "{\"entries\":[{\"enabled\":true,\"order\":0,\"path\":\"chs.xp3\"},{\"enabled\":true,\"order\":1,\"path\":\"patch.xp3\"},{\"enabled\":true,\"order\":2,\"path\":\"patch2.xp3\"},{\"enabled\":true,\"order\":3,\"path\":\"" + sub_json + "chs.xp3\"},{\"enabled\":true,\"order\":4,\"path\":\"" + sub_json + "patch.xp3\"}],\"reorder\":true,\"version\":1}";
    m = run_engine(root, reorderA, plan_file);
    check("reorder A: chs.xp3 first -> mounted last among root packs", m == (std::vector<std::string>{"data.xp3", "patch2.xp3", "patch.xp3", "chs.xp3", sub + "patch.xp3", sub + "chs.xp3"}), join(m));

    // patch 第 1、chs 第 2（patch2 与子目录未列出 → 默认优先级/默认名字序，且都先于列出的包挂载）
    const std::string reorderB = "{\"entries\":[{\"enabled\":true,\"order\":0,\"path\":\"patch.xp3\"},{\"enabled\":true,\"order\":1,\"path\":\"chs.xp3\"}],\"reorder\":true,\"version\":1}";
    m = run_engine(root, reorderB, plan_file);
    check("reorder B: patch.xp3 first -> mounted after chs.xp3", m == (std::vector<std::string>{"data.xp3", "patch2.xp3", "chs.xp3", "patch.xp3", sub + "chs.xp3", sub + "patch.xp3"}), join(m));

    // 同一份顺序，但 reorder=false → 完全按默认
    const std::string reorderOff = "{\"entries\":[{\"enabled\":true,\"order\":0,\"path\":\"patch.xp3\"},{\"enabled\":true,\"order\":1,\"path\":\"chs.xp3\"}],\"reorder\":false,\"version\":1}";
    m = run_engine(root, reorderOff, plan_file);
    check("reorder=false ignores order fields", m == baseline, join(m));

    // 禁用 + 重排同时生效
    const std::string both = "{\"entries\":[{\"enabled\":false,\"order\":0,\"path\":\"patch2.xp3\"},{\"enabled\":true,\"order\":1,\"path\":\"patch.xp3\"},{\"enabled\":true,\"order\":2,\"path\":\"chs.xp3\"}],\"reorder\":true,\"version\":1}";
    m = run_engine(root, both, plan_file);
    check("disable + reorder combined", m == (std::vector<std::string>{"data.xp3", "chs.xp3", "patch.xp3", sub + "chs.xp3", sub + "patch.xp3"}), join(m));

    std::cout << "== degraded / safe ==\n";
    m = run_engine(root, "{not json", plan_file);
    check("malformed plan falls back to baseline", m == baseline, join(m));

    m = run_engine(root, "{\"entries\":[{\"enabled\":false,\"order\":0,\"path\":\"../patch.xp3\"}],\"reorder\":false,\"version\":1}", plan_file);
    check("dotdot entry ignored -> baseline", m == baseline, join(m));

    m = run_engine(root, "{\"entries\":[],\"reorder\":true,\"version\":1}", plan_file);
    check("empty entries -> baseline", m == baseline, join(m));

    std::cout << "SUMMARY: " << g_total << " checks, " << g_fail << " failed\n";
    return g_fail ? 1 : 0;
}
