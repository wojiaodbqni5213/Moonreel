// VGEmu core — 每游戏补丁清单（R11-19：PatchManager → core 消费的最小契约）
//
// 数据流：iOS 的 VGPatchManager 把玩家在「汉化补丁管理」里的启用标记与顺序写成 JSON 文件
//   Documents/PatchPlans/<gameKey>.json（不写游戏目录），启动游戏前设置环境变量
//   VGEMU_PATCH_PLAN=<该文件绝对路径>；未修改过清单时 unset。
// 本模块只读该文件，提供两个查询：
//   patch_plan_allows(rel)   —— 清单里明确 enabled=false 的路径 → 不挂载（未设置/未列出 → true，保持默认）
//   patch_plan_order(rel)    —— 清单里的顺序（越小越优先）；未列出/未启用清单 → -1
// 以及 patch_plan_reorder_enabled()：清单标记 reorder=true 时，消费方才按 order 调整补丁层优先级。
// 安全：只读环境变量指向的一个普通文件（上限 512 KB、≤1024 条），严格 JSON（无外部实体/无执行），坏文件按「未启用」处理。
#pragma once

#include <string>
#include <vector>

namespace vgemu {

struct PatchPlanEntry {
    std::string path;   // 规范化后的相对路径（'/' 分隔、ASCII 小写）
    bool enabled = true;
    int order = 0;      // 越小越优先（与 App 的 PatchManager 顺序一致：第 1 位最优先）
};

struct PatchPlan {
    bool active = false;       // 是否成功载入了一份有效清单（未设置 env 或解析失败 → false）
    bool reorder = false;      // 玩家是否调整过顺序（true 时消费方才按 order 重排补丁层）
    std::string root;          // 清单记录的游戏根路径（仅诊断用）
    std::string source;        // 来源文件路径（VGEMU_PATCH_PLAN）
    std::string error;         // 未启用原因（未设置 env 时为空）
    std::vector<PatchPlanEntry> entries;
    int ignored = 0;           // 被忽略的无效/重复条目数
};

// 规范化相对路径：反斜杠→'/'、去掉空段与 "." 段、ASCII 大写→小写；含 ".." 段或为空 → 返回空串（视为无效）
std::string patch_plan_normalize_path(const std::string& raw);

// 解析清单 JSON 文本（不读文件）。失败返回 false，out.active=false、out.error 给出原因。成功时 out.active=true。
bool parse_patch_plan_json(const std::string& json, PatchPlan& out);

// 读取指定文件。path 为空 → 未启用无错误；打不开/过大/非法 → 未启用并写 error。
PatchPlan load_patch_plan_file(const std::string& path);

// 读取环境变量 VGEMU_PATCH_PLAN 指向的文件；未设置 → 未启用无错误。
PatchPlan load_patch_plan_from_env();

// 进程级惰性缓存：env 值变化时自动重新载入。返回的引用在下一次调用前有效。
const PatchPlan& active_patch_plan();
void reset_patch_plan_cache();

// 查询（未启用清单 → allows=true、order=-1）
bool patch_plan_allows(const std::string& relative_path);
int patch_plan_order(const std::string& relative_path);
bool patch_plan_reorder_enabled();

// 供日志/诊断的单行摘要，如 "active=1 entries=3 disabled=1 reorder=0 ignored=0"。
std::string patch_plan_status_line();

}  // namespace vgemu
