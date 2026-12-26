#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Moonreel iOS 编译前预检（R11-24；纯标准库，Windows / Linux / macOS 均可运行，无需 Xcode/swiftc）。

定位：本地没有 swiftc/clang 时，`static_check` 只能查词法/符号；R10 的真实 iOS 编译错全部是
「Windows 桌面构建发现不了、iOS SDK 才报错」的类型。本脚本把这些坑固化为可重复的预检，
在 CI 的 xcodegen/xcodebuild 之前跑（< 2 秒），也可作为提交前 lint：

  C01  swift_optional_binding   Swift `if let/guard let x = f(...)` 绑定到已声明返回非 Optional 的函数
                                → R10 实例：MetadataSources.swift `if let s = localizedString(...)`（accff24）。
  C02  osx_only_pthread_jit     `pthread_jit_write_protect[_supported]_np` 只能在 iOS 不编译的分支里出现
                                （`TARGET_OS_OSX && !TARGET_OS_SIMULATOR`，或仅在其内定义的宏如 VG_HAVE_APPLE_JIT）
                                → R10 实例：`(TARGET_OS_IPHONE || TARGET_OS_OSX)` 在 iOS 也成立（646fd1f）。
  C03  condition_scope          在 `#if/#ifdef` 块内声明的函数局部变量，在块外（`#endif` 之后）被使用且未在外层声明
                                → R10 实例：a64_jit.c `int jit_ok` 定义在 `#ifdef VG_HAVE_APPLE_JIT` 内（ebdeab6）。
  C04  apple_icache             Apple/iOS 上不得调用 `__builtin___clear_cache`/`__clear_cache`
                                （必须 `#include <libkern/OSCacheControl.h>` + `sys_icache_invalidate`，且仅在 __APPLE__ 守卫内）
                                → R10 实例：a64_jit.c（b27964d）。
  C05  link_frameworks          core/ios 的 C/C++/ObjC 源使用 Apple 系统框架 API，但 ios/project.yml 的
                                OTHER_LDFLAGS 缺对应 `-framework` / `-l`：
                                AudioToolbox(ExtAudioFile/AudioConverter)、CoreFoundation(CF*)、iconv(iconv_open)
                                → R10 实例：audio_codecs.cpp Apple AAC；R8 起 ps2a_vm.cpp/zip.cpp CoreFoundation。
  C06  project_ios_excludes     ios/project.yml 必须排除桌面专用源（advhd_lua.cpp、lua53/**、unrar/*.cpp、各 *.inc/*.md/*.txt）。
  C07  ci_wiring                GHA workflow 与 codemagic.yaml 都必须在 xcodegen 前调用 tools/ios_preflight.py，
                                打包后调用 tools/release_ipa.py（发布审计门禁）。
  C08  swift_silgen_pthread_jit (WARN) Swift `@_silgen_name("pthread_jit_write_protect_...")` 绕过可用性检查
                                （会把 `_pthread_jit_write_protect_supported_np` 写进 N_UNDF 导入表，设备不导出即 dyld 闪退）；
                                R11-05 起 CompatRuntimeView.swift 已改为 dlsym(RTLD_DEFAULT, ...)，命中即 WARN、不阻塞。

R12-04（R11 实编在 Codemagic 暴露的 3 类 Swift/ObjC 桥接坑，提交 c58a87d）：
  C09  swift_objc_with_error_selector  ObjC 头里声明 `- (ret)xxxWithError:(OutType *)errorOut`（Out 类型不是 NSError）时，
                                Swift 导入名是 `xxxWithError(_:)`（整段驼峰保留、参数无标签）；Swift 写成 `xxx(withError: &err)`
                                或 `xxx(error:)` 等拆分标签形式 → FAIL（R11 实例：GameScreen.swift `sv.decodeNextFrame(withError:)`
                                → `value of type 'VGSoftwareVideo' has no member 'decodeNextFrame'`）。
  C10  swift_urlrequest_setvalue  URLRequest 没有 `setValue(_:forKey:)`（那是 KVC/UserDefaults 的 `set(_:forKey:)`）；
                                `request.setValue(value, forKey: key)` → FAIL，应为 `request.setValue(value, forHTTPHeaderField: key)`
                                （R11 实例：SaveSyncBackends.swift `incorrect argument label in call (have '_:forKey:', expected '_:forHTTPHeaderField:')`）。
  C11  vt_ios17_availability    `kVTVideoDecoderSpecification_*`（如 EnableHardwareAcceleratedVideoDecoder）仅 iOS 17.0+ 可用；
                                出现在 `if #available(iOS 17.x, *) { ... }` / `@available(iOS 17.x, *)` / `guard #available(iOS 17.x, *) else {...}`
                                之外（含 `#available(iOS 16...)` 等过低守卫）→ FAIL（R11 实例：WebMVideoPlayer.swift
                                `'kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder' is only available in iOS 17.0 or newer`）。

用法：
  py -3 tools/ios_preflight.py                 # 扫描仓库（默认脚本上级目录）
  py -3 tools/ios_preflight.py --root G:/VGEmu --json out.json --text out.txt
  py -3 tools/ios_preflight.py --selftest      # 离线自测：正/负样例 fixture（R10 的 5 个错 + 当前正确写法）
退出码：0 = PASS（允许 WARN，除非 --strict）；1 = FAIL；2 = 参数/IO 错误。
"""
from __future__ import annotations

import argparse
import json
import os
import re
import sys
import tempfile

TOOL_VERSION = "1.1.0"

C_EXTS = (".c", ".cc", ".cpp", ".cxx", ".m", ".mm", ".h", ".hpp", ".hh")
SWIFT_EXTS = (".swift",)

# ---------------------------------------------------------------------------
# 通用：注释剥离 + 预处理器上下文
# ---------------------------------------------------------------------------
_DIR_RE = re.compile(r"^\s*#\s*(if|ifdef|ifndef|elif|else|endif)\b(.*)$")
_DEFINE_RE = re.compile(r"^\s*#\s*define\s+([A-Za-z_]\w*)")
_DEFINED_RE = re.compile(r"defined\s*\(\s*([A-Za-z_]\w*)\s*\)|defined\s+([A-Za-z_]\w*)")
_NEG_RE = re.compile(r"!\s*(?:defined\s*\(\s*[A-Za-z_]\w*\s*\)|defined\s+[A-Za-z_]\w*|\(\s*[A-Za-z_]\w*\s*\)|[A-Za-z_]\w*)")
_IDENT_RE = re.compile(r"[A-Za-z_]\w*")


def strip_comments(lines):
    """去掉 // 与 /* */ 注释（保留字符串/字符字面量），行数不变。"""
    out = []
    in_block = False
    for ln in lines:
        res = []
        i, n = 0, len(ln)
        in_str = in_ch = False
        while i < n:
            c = ln[i]
            if in_block:
                if c == "*" and i + 1 < n and ln[i + 1] == "/":
                    in_block = False
                    res.append("  ")
                    i += 2
                    continue
                res.append(" ")
                i += 1
                continue
            if in_str or in_ch:
                res.append(c)
                if c == "\\" and i + 1 < n:
                    res.append(ln[i + 1])
                    i += 2
                    continue
                if in_str and c == '"':
                    in_str = False
                elif in_ch and c == "'":
                    in_ch = False
                i += 1
                continue
            if c == "/" and i + 1 < n and ln[i + 1] == "/":
                break
            if c == "/" and i + 1 < n and ln[i + 1] == "*":
                in_block = True
                res.append("  ")
                i += 2
                continue
            if c == '"':
                in_str = True
            elif c == "'":
                in_ch = True
            res.append(c)
            i += 1
        out.append("".join(res))
    return out


APPLE_ALL_TOKENS = {"__APPLE__", "__MACH__", "TARGET_OS_OSX", "TARGET_OS_IPHONE", "TARGET_OS_IOS", "TARGET_OS_MAC", "TARGET_OS_SIMULATOR", "TARGET_OS_WIN32"}
OSX_ONLY_TOKENS = {"TARGET_OS_OSX"}
IOS_INCLUDED_TOKENS = {"TARGET_OS_IPHONE", "TARGET_OS_IOS", "TARGET_OS_MAC"}
# 宿主非 Apple 的宏（__unix__ 在 macOS/iOS 也定义，不算）
NONAPPLE_TOKENS = {"_WIN32", "_WIN64", "WIN32", "_MSC_VER", "__MINGW32__", "__MINGW64__", "__linux__", "__ANDROID__", "__FreeBSD__"}
ALWAYS_APPLE_MACROS = {"__APPLE__", "__MACH__"}


def _positives(cond: str) -> set:
    """条件表达式中「正向」出现的标识符（去掉 !x / !defined(x) 这类否定项）。"""
    c = _NEG_RE.sub(" ", cond)
    c = _DEFINED_RE.sub(lambda m: m.group(1) or m.group(2), c)
    return set(_IDENT_RE.findall(c))


def cond_ios_excluded(cond: str, excluded_macros: set) -> bool:
    """该 #if 条件为真时，代码是否「一定不在 iOS 上编译」。"""
    if not cond:
        return False
    pos = _positives(cond)
    if pos & set(excluded_macros):
        pos |= OSX_ONLY_TOKENS
    apple = bool(pos & APPLE_ALL_TOKENS)
    nonapple = bool(pos & NONAPPLE_TOKENS)
    if apple and not nonapple:
        if (pos & OSX_ONLY_TOKENS) and not (pos & IOS_INCLUDED_TOKENS):
            return True
    if not apple and nonapple:
        return True
    return False


def _if_entry(cond: str, excluded_macros: set) -> dict:
    pos = _positives(cond)
    else_excluded = bool(pos & ALWAYS_APPLE_MACROS)  # #else 分支：若条件是 Apple 专属宏（__APPLE__/__MACH__），else 一定不在 iOS
    return {"cond": cond, "excluded": cond_ios_excluded(cond, excluded_macros), "else_excluded": else_excluded}


def walk_preproc(code_lines, excluded_macros: set):
    """产出 (idx, line, excluded_bool, stack)；stack 为上下文条目列表。"""
    stack = []
    for idx, ln in enumerate(code_lines):
        m = _DIR_RE.match(ln)
        if m:
            kind, rest = m.group(1), m.group(2).strip()
            if kind in ("if", "ifdef", "ifndef"):
                if kind == "if":
                    ent = _if_entry(rest, excluded_macros)
                elif kind == "ifdef":
                    ent = _if_entry("defined(%s)" % rest.split()[0] if rest else "", excluded_macros)
                else:
                    name = rest.split()[0] if rest else ""
                    ent = {"cond": "!defined(%s)" % name, "excluded": name in ALWAYS_APPLE_MACROS, "else_excluded": False}
                stack.append(ent)
            elif kind == "elif":
                ent = _if_entry(rest, excluded_macros)
                if stack:
                    stack[-1] = ent
                else:
                    stack.append(ent)
            elif kind == "else":
                if stack:
                    prev = stack[-1]
                    stack[-1] = {"cond": "ELSE(%s)" % prev.get("cond"), "excluded": bool(prev.get("else_excluded")), "else_excluded": False}
            elif kind == "endif":
                if stack:
                    stack.pop()
            yield idx, ln, any(e["excluded"] for e in stack), list(stack)
            continue
        yield idx, ln, any(e["excluded"] for e in stack), list(stack)


def collect_excluded_macros(files: dict) -> set:
    """只在其上下文一定不在 iOS 编译时定义的宏（如 VG_HAVE_APPLE_JIT）→ 视为 iOS 排除宏。"""
    excluded = set()
    for _ in range(3):  # 固定点迭代（宏依赖宏）
        changed = False
        for rel, text in files.items():
            code = strip_comments(text.splitlines())
            for idx, ln, ex, _st in walk_preproc(code, excluded):
                m = _DEFINE_RE.match(ln)
                if m and ex and m.group(1) not in excluded:
                    excluded.add(m.group(1))
                    changed = True
        if not changed:
            break
    return excluded


def list_sources(root: str, subdirs, exts, skip_dirs=()):
    out = {}
    for sub in subdirs:
        base = os.path.join(root, sub)
        if not os.path.isdir(base):
            continue
        for dirpath, dirnames, filenames in os.walk(base):
            dirnames[:] = [d for d in dirnames if d not in skip_dirs and d != "__pycache__"]
            for fn in sorted(filenames):
                if fn.lower().endswith(exts):
                    full = os.path.join(dirpath, fn)
                    rel = os.path.relpath(full, root).replace("\\", "/")
                    try:
                        with open(full, "r", encoding="utf-8", errors="replace") as fh:
                            out[rel] = fh.read()
                    except OSError:
                        pass
    return out


# ---------------------------------------------------------------------------
# 检查实现
# ---------------------------------------------------------------------------
class Result:
    def __init__(self):
        self.checks = []

    def add(self, cid, status, detail, findings=None):
        self.checks.append({"id": cid, "status": status, "detail": detail, "findings": findings or []})


_FUNC_RE = re.compile(r"\bfunc\s+([A-Za-z_]\w*)\s*(?:<[^>{}]*>)?\s*\(([^)]*)\)\s*(?:async\s*)?(?:throws\s*)?(?:->\s*([^\{\n]+))?")
_BIND_RE = re.compile(r"\b(?:if|guard|while)\b[^\n{;]*?\blet\s+([A-Za-z_]\w*)\s*(?::[^=]+?)?=\s*(?:try\s+)?(?:await\s+)?(?:self\.)?([A-Za-z_]\w*)\s*\(")


def _swift_strip_comments_and_strings(text: str) -> str:
    """Swift 源去掉注释与字符串字面量（保留行数），用于正则扫描。"""
    out = []
    i, n = 0, len(text)
    in_block = 0
    while i < n:
        c = text[i]
        if in_block:
            if text.startswith("/*", i):
                in_block += 1
                out.append("  ")
                i += 2
                continue
            if text.startswith("*/", i):
                in_block -= 1
                out.append("  ")
                i += 2
                continue
            out.append("\n" if c == "\n" else " ")
            i += 1
            continue
        if text.startswith("//", i):
            j = text.find("\n", i)
            if j < 0:
                break
            out.append("\n")
            i = j + 1
            continue
        if text.startswith("/*", i):
            in_block = 1
            out.append("  ")
            i += 2
            continue
        if c == '"':
            # 简单字符串（含三引号）
            triple = text.startswith('"""', i)
            q = '"""' if triple else '"'
            out.append(q)
            i += len(q)
            while i < n:
                if text[i] == "\\" and i + 1 < n:
                    out.append("  " if text[i + 1] != "\n" else " \n")
                    i += 2
                    continue
                if text.startswith(q, i):
                    out.append(q)
                    i += len(q)
                    break
                out.append("\n" if text[i] == "\n" else " ")
                i += 1
            continue
        out.append(c)
        i += 1
    return "".join(out)


def check_swift_optional_binding(root, res: Result):
    files = list_sources(root, ["ios"], SWIFT_EXTS)
    # name -> {"nonopt": [(file,line)], "opt": count}
    funcs = {}
    cleaned = {}
    for rel, text in files.items():
        cl = _swift_strip_comments_and_strings(text)
        cleaned[rel] = cl
        for m in _FUNC_RE.finditer(cl):
            name = m.group(1)
            ret = (m.group(3) or "").strip()
            line = cl.count("\n", 0, m.start()) + 1
            # 非 Optional 判定：有返回类型且不含 ? / Optional< / ! 后缀；无返回类型（Void）也算非 Optional
            is_opt = ("?" in ret) or ret.startswith("Optional<") or ret.endswith("!") or (ret.startswith("(") and "->" in ret and "?" in ret.split("->")[-1])
            info = funcs.setdefault(name, {"nonopt": [], "opt": 0})
            if is_opt:
                info["opt"] += 1
            else:
                info["nonopt"].append((rel, line, ret or "Void"))
    findings = []
    scan = []
    for rel, cl in cleaned.items():
        for name, info in funcs.items():
            scan.append(name)
    for rel, cl in cleaned.items():
        for i, ln in enumerate(cl.splitlines(), 1):
            for m in _BIND_RE.finditer(ln):
                var, callee = m.group(1), m.group(2)
                # 只统计被 if/guard/while 关键字后面直接跟的绑定：排除 `if cond { let x = f() }`（上面正则已用 [^\n{;] 限制）
                info = funcs.get(callee)
                if not info or info["opt"] > 0 or not info["nonopt"]:
                    continue
                src_rel, src_line, ret = info["nonopt"][0]
                findings.append({"file": rel, "line": i,
                                 "message": "`let %s = %s(...)` 条件绑定到非 Optional 返回值 %s（定义于 %s:%d）；改用 `let %s = %s(...)` 后再判断（R10 accff24 同型）" % (
                                     var, callee, ret, src_rel, src_line, var, callee)})
    if findings:
        res.add("swift_optional_binding", "FAIL", "发现 %d 处把非 Optional 函数返回值用于 if let/guard let 绑定：%s" % (
            len(findings), ", ".join("%s:%d" % (f["file"], f["line"]) for f in findings)), findings)
    else:
        res.add("swift_optional_binding", "PASS", "扫描 %d 个 Swift 文件、%d 个函数声明：无条件绑定非 Optional 返回值" % (len(files), len(funcs)))


_PTJ_RE = re.compile(r"\bpthread_jit_write_protect(?:_supported)?_np\b")
_TC_INCLUDE_RE = re.compile(r"#\s*include\s*[<\"](?:TargetConditionals\.h|libkern/OSCacheControl\.h|pthread\.h)[>\"]")


def check_osx_only_pthread_jit(root, res: Result):
    cfiles = list_sources(root, ["core/src", "core/include", "ios"], C_EXTS)
    excluded_macros = collect_excluded_macros(cfiles)
    findings = []
    refs = 0
    files_with_ref = []
    for rel, text in sorted(cfiles.items()):
        raw = text.splitlines()
        code = strip_comments(raw)
        hit = False
        for idx, ln, ex, _st in walk_preproc(code, excluded_macros):
            if _DIR_RE.match(ln):
                continue
            if _PTJ_RE.search(ln):
                refs += 1
                hit = True
                if not ex:
                    findings.append({"file": rel, "line": idx + 1,
                                     "message": "pthread_jit_write_protect_* 出现在 iOS 仍会编译的分支（缺少 TARGET_OS_OSX 限定）；须放在 `#if TARGET_OS_OSX && !TARGET_OS_SIMULATOR` 或仅其内定义的宏（如 VG_HAVE_APPLE_JIT）内"})
        if hit:
            files_with_ref.append(rel)
            if "TargetConditionals.h" not in text and "TARGET_OS_OSX" in text:
                findings.append({"file": rel, "line": 1, "message": "使用 TARGET_OS_OSX 但缺少 #include <TargetConditionals.h>"})
    if findings:
        res.add("osx_only_pthread_jit", "FAIL", "pthread_jit_* 守卫不合规：%s" % ", ".join("%s:%d" % (f["file"], f["line"]) for f in findings), findings)
    else:
        notable = sorted(m for m in excluded_macros if re.search(r"APPLE|JIT|OSX|MAC|WIN|UNIX|LINUX", m))
        res.add("osx_only_pthread_jit", "PASS", "扫描 %d 个 C/C++/ObjC 文件：%d 处 pthread_jit_write_protect_* 引用（%s）全部限定 TARGET_OS_OSX；iOS 排除宏 %d 个（%s）" % (
            len(cfiles), refs, ", ".join(files_with_ref) or "-", len(excluded_macros), ", ".join(notable) or "-"))
    return excluded_macros


_TYPE_TOKENS = (r"(?:int|unsigned|long|short|char|size_t|ssize_t|off_t|off64_t|uoff_t|time_t|wchar_t|intptr_t|uintptr_t|"
                r"ptrdiff_t|bool|float|double|void|FILE|mode_t|__int(?:8|16|32|64)|u?int(?:8|16|32|64)_t|auto|[A-Z][A-Za-z0-9_]*)")
_QUAL_TOKENS = r"(?:const|static|volatile|register|unsigned|signed|struct|enum|typename|inline|extern)"
_DECL_ANY_RE = re.compile(r"^\s*(?:[{(]\s*)?(?:%s\s+)*(?:%s)(?:\s+(?:const|int|long|short|char|unsigned|signed|long))*\s*\**\s*([A-Za-z_]\w*)\s*(?:=|;|,|\[)" % (_QUAL_TOKENS, _TYPE_TOKENS))
_COMMA_NAME_RE = re.compile(r",\s*([A-Za-z_]\w*)\s*(?:=|,|;|\[)")
_DECL_KEYWORDS = {"return", "delete", "case", "goto", "else", "throw", "using", "typedef", "namespace", "template", "class", "struct", "operator", "new", "sizeof", "defined", "if", "while", "for", "switch", "do"}


def blank_c_literals(lines):
    """把 C/C++ 字符串/字符字面量内容替换为空格（保持列位置），用于声明/花括号分析，防止日志字符串误判。"""
    out = []
    for ln in lines:
        res = []
        i, n = 0, len(ln)
        quote = None
        while i < n:
            c = ln[i]
            if quote:
                if c == "\\" and i + 1 < n:
                    res.append("  ")
                    i += 2
                    continue
                if c == quote:
                    quote = None
                    res.append(c)
                else:
                    res.append(" ")
                i += 1
                continue
            if c in ('"', "'"):
                quote = c
            res.append(c)
            i += 1
        out.append("".join(res))
    return out


def _decl_names(line: str):
    """返回一行代码中声明的局部变量名列表（支持 for (type x = ...)、分号分隔多声明、逗号链 int a = 0, b = 1）。"""
    s = line.strip()
    if s.startswith("for") and "(" in s:
        s = s[s.find("(") + 1:]
    parts, cur, depth = [], [], 0
    for ch in s:
        if ch in "([":
            depth += 1
        elif ch in ")]":
            depth = max(0, depth - 1)
        if ch == ";" and depth == 0:
            parts.append("".join(cur))
            cur = []
        else:
            cur.append(ch)
    parts.append("".join(cur))
    names = []
    for part in parts:
        m = _DECL_ANY_RE.match(part)
        if not m:
            continue
        name = m.group(1)
        if name in _DECL_KEYWORDS:
            continue
        names.append(name)
        rest = part[m.end():]
        for cm in _COMMA_NAME_RE.finditer(rest):
            if cm.group(1) not in _DECL_KEYWORDS:
                names.append(cm.group(1))
    return names


def check_condition_scope(root, res: Result, excluded_macros=None):
    cfiles = list_sources(root, ["core/src", "core/include", "ios"], C_EXTS)
    excluded_macros = excluded_macros if excluded_macros is not None else collect_excluded_macros(cfiles)
    findings = []
    checked = 0
    for rel, text in sorted(cfiles.items()):
        code = strip_comments(text.splitlines())
        cb = blank_c_literals(code)  # 去注释 + 字符串字面量置空（保持列位置）
        n = len(code)
        pp_depth = [0] * n
        brace_depth = [0] * n
        scope_id = [0] * n
        depth = 0
        bd = 0
        next_scope = 0
        scope_stack = [0]  # 当前各层 { 的作用域实例 id
        for i, ln in enumerate(cb):
            m = _DIR_RE.match(ln)
            if m:
                k = m.group(1)
                if k in ("if", "ifdef", "ifndef"):
                    depth += 1
                elif k == "endif":
                    depth = max(0, depth - 1)
                pp_depth[i] = depth
                brace_depth[i] = bd
                scope_id[i] = scope_stack[-1]
                continue
            pp_depth[i] = depth
            brace_depth[i] = bd
            scope_id[i] = scope_stack[-1]
            opens, closes = ln.count("{"), ln.count("}")
            for _ in range(opens):
                next_scope += 1
                scope_stack.append(next_scope)
            for _ in range(closes):
                if len(scope_stack) > 1:
                    scope_stack.pop()
            bd += opens - closes
            if bd < 0:
                bd = 0
                scope_stack = [0]

        # 预处理 frame 栈：{"branches": [set(names)], "decls": [(name, idx, depth, brace, scope)]}
        frames = []
        uncond_in_scope = {}  # scope id -> set(names) 无条件声明的名字

        def close_frame(fr, end_idx):
            fr["branches"][-1]["end"] = end_idx
            if len(fr["branches"]) >= 2:
                common = set.intersection(*[b["decls"] for b in fr["branches"]])
            else:
                common = set()
            out = []
            for (name, i, d, b, sid) in fr["decls"]:
                if name in common or name in uncond_in_scope.get(sid, ()):
                    continue
                out.append((name, i, d, b, sid))
            return out

        for i, ln in enumerate(cb):
            m = _DIR_RE.match(ln)
            if m:
                k = m.group(1)
                if k in ("if", "ifdef", "ifndef"):
                    frames.append({"branches": [{"decls": set(), "start": i + 1, "end": None}], "decls": []})
                elif k in ("elif", "else"):
                    if frames:
                        frames[-1]["branches"][-1]["end"] = i
                        frames[-1]["branches"].append({"decls": set(), "start": i + 1, "end": None})
                elif k == "endif":
                    if frames:
                        fr = frames.pop()
                        for (name, di, d, b, sid) in close_frame(fr, i):
                            word = re.compile(r"\b%s\b" % re.escape(name))
                            # 1) 兄弟分支（#else/#elif）里以语句形式赋值/递增/返回该变量，但该分支未声明它
                            #    （R10 ebdeab6：`#else ... jit_ok = 1;`）。只认语句行首的赋值/++/--/return，避免误报。
                            sib_re = re.compile(r"^\s*(?:(?:return\s+)?%s\s*(?:=(?!=)|\+=|-=|\*=|/=|&=|\|=|\+\+|--)|return\s+%s\s*(?:;|$))" % (
                                re.escape(name), re.escape(name)))
                            sib_at = None
                            for br in fr["branches"]:
                                if name in br["decls"] or br["end"] is None:
                                    continue
                                for kk in range(br["start"], min(br["end"], n)):
                                    if scope_id[kk] == sid and not _DIR_RE.match(cb[kk]) and sib_re.match(cb[kk]):
                                        sib_at = kk
                                        break
                                if sib_at is not None:
                                    break
                            if sib_at is not None:
                                findings.append({"file": rel, "line": di + 1,
                                                 "message": "变量 %s 只在 #if 条件编译的某个分支声明（第 %d 行），在兄弟分支 %s:%d 被使用/赋值但未声明（R10 ebdeab6 同型：把声明移到 #if 之前或两侧都声明）" % (
                                                     name, di + 1, rel, sib_at + 1)})
                                continue
                            # 2) 离开声明所在 #if 块后，在块外被使用
                            j = di + 1
                            while j < n and pp_depth[j] >= d:
                                j += 1
                            if j >= n:
                                continue
                            used_at = None
                            redeclared = False
                            kk = j
                            while kk < n and brace_depth[kk] >= b:
                                ln2 = cb[kk]
                                if pp_depth[kk] < d and not _DIR_RE.match(ln2) and word.search(ln2):
                                    if name in _decl_names(ln2):
                                        redeclared = True
                                        break
                                    used_at = kk
                                    break
                                kk += 1
                            if used_at is not None and not redeclared:
                                findings.append({"file": rel, "line": di + 1,
                                                 "message": "变量 %s 在 #if 块（预处理深度 %d）内声明，块外在 %s:%d 被使用（R10 ebdeab6 同型：把声明移到 #if 之前或两侧都声明）" % (
                                                     name, d, rel, used_at + 1)})
                continue
            # 普通代码行
            for name in _decl_names(ln):
                d = pp_depth[i]
                b = brace_depth[i]
                if d == 0 and b >= 1:
                    uncond_in_scope.setdefault(scope_id[i], set()).add(name)
                elif d > 0 and b >= 1 and frames:
                    checked += 1
                    frames[-1]["branches"][-1]["decls"].add(name)
                    frames[-1]["decls"].append((name, i, d, b, scope_id[i]))
    if findings:
        res.add("condition_scope", "FAIL", "发现 %d 处条件编译块内声明、块外使用：%s" % (
            len(findings), ", ".join("%s:%d" % (f["file"], f["line"]) for f in findings)), findings)
    else:
        res.add("condition_scope", "PASS", "扫描 %d 个 C/C++/ObjC 文件、%d 个条件块内局部变量声明：无块外泄漏使用" % (len(cfiles), checked))


_ICACHE_BAD_RE = re.compile(r"\b(?:__builtin___clear_cache|__clear_cache)\s*\(")
_ICACHE_GOOD_RE = re.compile(r"\bsys_icache_invalidate\s*\(")


def check_apple_icache(root, res: Result, excluded_macros=None):
    cfiles = list_sources(root, ["core/src", "core/include", "ios"], C_EXTS)
    excluded_macros = excluded_macros if excluded_macros is not None else collect_excluded_macros(cfiles)
    findings = []
    good = 0
    for rel, text in sorted(cfiles.items()):
        code = strip_comments(text.splitlines())
        has_good = bool(_ICACHE_GOOD_RE.search("\n".join(code)))
        has_osc = bool(re.search(r"#\s*include\s*[<\"](?:libkern/)?OSCacheControl\.h[>\"]", text))
        if has_good and not has_osc:
            findings.append({"file": rel, "line": 1, "message": "使用 sys_icache_invalidate 但缺少 #include <libkern/OSCacheControl.h>"})
        for idx, ln, ex, st in walk_preproc(code, excluded_macros):
            if _DIR_RE.match(ln):
                continue
            if _ICACHE_GOOD_RE.search(ln):
                good += 1
                pos = set()
                for e in st:
                    pos |= _positives((e.get("cond") or "").split("ELSE(")[-1].rstrip(")"))
                in_apple = any(((_positives((e.get("cond") or "")) & {"__APPLE__", "__MACH__", "TARGET_OS_OSX"}) and not (e.get("cond") or "").startswith("ELSE(")) for e in st)
                if ex or not in_apple:
                    findings.append({"file": rel, "line": idx + 1, "message": "sys_icache_invalidate 必须在 `#if defined(__APPLE__)` 守卫内（否则非 Apple 平台编译失败）"})
            m = _ICACHE_BAD_RE.search(ln)
            if m and not ex:
                findings.append({"file": rel, "line": idx + 1, "message": "iOS/Apple 分支调用 %s；应使用 sys_icache_invalidate（#include <libkern/OSCacheControl.h>），仅非 Apple 分支保留 clear_cache（R10 b27964d）" % m.group(0).split("(")[0]})
    if findings:
        res.add("apple_icache", "FAIL", "%d 处指令缓存刷新不合规：%s" % (len(findings), ", ".join("%s:%d" % (f["file"], f["line"]) for f in findings)), findings)
    else:
        res.add("apple_icache", "PASS", "扫描 %d 个 C/C++/ObjC 文件：sys_icache_invalidate x%d + OSCacheControl.h；Apple 分支无 __clear_cache/__builtin___clear_cache" % (len(cfiles), good))


_FRAMEWORK_RULES = [
    # (kind, 名字, 需要的 link 项, 正则)
    ("framework", "AudioToolbox", "-framework AudioToolbox", re.compile(r"\b(?:ExtAudioFile\w*|AudioConverter\w*|AudioFile\w*|AudioFormat\w*|kExtAudioFile\w*|kAudioFormat\w*|AudioToolbox)\b")),
    ("framework", "CoreFoundation", "-framework CoreFoundation", re.compile(r"\b(?:CFString\w*|CFURL\w*|CFData\w*|CFArray\w*|CFDictionary\w*|CFRelease|CFRetain|kCFAllocator\w*|CFRange\w*|CoreFoundation)\b")),
    ("lib", "iconv", "-liconv", re.compile(r"\b(?:iconv_open|iconv_close|iconv)\s*\(|#\s*include\s*<iconv\.h>")),
    ("lib", "zlib", "-lz", re.compile(r"#\s*include\s*<zlib\.h>|\b(?:deflateInit|inflateInit|compress2)\w*\s*\(")),
]


def check_link_frameworks(root, res: Result, excluded_macros=None):
    proj = os.path.join(root, "ios", "project.yml")
    if not os.path.isfile(proj):
        res.add("link_frameworks", "FAIL", "缺少 ios/project.yml", [{"file": "ios/project.yml", "line": 0, "message": "file missing"}])
        return
    text = open(proj, "r", encoding="utf-8", errors="replace").read()
    # 解析 OTHER_LDFLAGS（行内 + 续行到下一 key）
    lines = text.splitlines()
    ldf = []
    for i, ln in enumerate(lines):
        if re.match(r"^\s*OTHER_LDFLAGS\s*:", ln):
            ldf.append(ln.split(":", 1)[1])
            j = i + 1
            base_indent = len(ln) - len(ln.lstrip())
            while j < len(lines) and (not lines[j].strip() or (len(lines[j]) - len(lines[j].lstrip())) > base_indent):
                ldf.append(lines[j])
                j += 1
            break
    ldf_text = "\n".join(ldf)
    frameworks = set(re.findall(r"-framework\s+([A-Za-z0-9_+.\-]+)", ldf_text))
    libs = set("-l" + x for x in re.findall(r"-l([A-Za-z0-9_+.\-]+)", ldf_text))
    cfiles = list_sources(root, ["core/src", "core/include", "ios"], C_EXTS)
    # ios/*.swift 会由 Swift 模块自动链接，不参与（只扫 C/C++/ObjC）
    excluded_macros = excluded_macros if excluded_macros is not None else collect_excluded_macros(cfiles)
    usage = {}  # key -> set("file:line")
    for rel, src in sorted(cfiles.items()):
        code = strip_comments(src.splitlines())
        for idx, ln, ex, _st in walk_preproc(code, excluded_macros):
            if _DIR_RE.match(ln) or ex:
                continue
            for kind, key, _link, rx in _FRAMEWORK_RULES:
                if rx.search(ln):
                    usage.setdefault(key, set()).add("%s:%d" % (rel, idx + 1))
    findings = []
    for kind, key, link, _rx in _FRAMEWORK_RULES:
        if key not in usage:
            continue
        present = (key in frameworks) if kind == "framework" else (link in libs)
        if not present:
            where = sorted(usage[key])[:6]
            findings.append({"file": "ios/project.yml", "line": 0,
                             "message": "core 源使用 %s API（%s 等 %d 处）但 OTHER_LDFLAGS 缺 %s；在 ios/project.yml target Moonreel settings.base.OTHER_LDFLAGS 补上" % (
                                 key, ", ".join(where), len(usage[key]), link)})
    if not re.search(r"OTHER_LDFLAGS\s*:", text):
        findings.append({"file": "ios/project.yml", "line": 0, "message": "ios/project.yml 未定义 OTHER_LDFLAGS"})
    if findings:
        res.add("link_frameworks", "FAIL", "框架链接缺失：%s" % "; ".join(f["message"] for f in findings), findings)
    else:
        res.add("link_frameworks", "PASS", "检测到 Apple 系统 API 使用 %s；OTHER_LDFLAGS 覆盖 frameworks=%s libs=%s" % (
            ", ".join("%s(%d处)" % (k, len(usage[k])) for _kind, k, _l, _r in _FRAMEWORK_RULES if k in usage) or "-", sorted(frameworks), sorted(libs)))


def check_project_excludes(root, res: Result):
    proj = os.path.join(root, "ios", "project.yml")
    if not os.path.isfile(proj):
        res.add("project_ios_excludes", "FAIL", "缺少 ios/project.yml")
        return
    text = open(proj, "r", encoding="utf-8", errors="replace").read()
    required = ["advhd_lua.cpp", "lua53/**", "**/*.inc", "**/*.md", "**/*.txt", "unrar/*.cpp", "**/Makefile.am", "edge264/src/*.c"]
    missing = [r for r in required if ('"%s"' % r) not in text]
    if missing:
        res.add("project_ios_excludes", "FAIL", "ios/project.yml 缺少必需 excludes: %s" % missing)
    else:
        res.add("project_ios_excludes", "PASS", "桌面专用源/资源排除项齐全（%d 项）" % len(required))


def check_ci_wiring(root, res: Result):
    problems = []
    files = {
        ".github/workflows/ios-ipa.yml": os.path.join(root, ".github", "workflows", "ios-ipa.yml"),
        "codemagic.yaml": os.path.join(root, "codemagic.yaml"),
    }
    for rel, path in files.items():
        if not os.path.isfile(path):
            problems.append("%s 缺失" % rel)
            continue
        t = open(path, "r", encoding="utf-8", errors="replace").read()
        for needle, why in (("tools/ios_preflight.py", "未在构建前调用 tools/ios_preflight.py"),
                            ("xcodegen generate", "未调用 xcodegen generate"),
                            ("tools/release_ipa.py", "打包后未调用 tools/release_ipa.py 做发布审计")):
            if needle not in t:
                problems.append("%s：%s" % (rel, why))
        # preflight 必须在 xcodegen 之前
        if "tools/ios_preflight.py" in t and "xcodegen generate" in t and t.find("tools/ios_preflight.py") > t.find("xcodegen generate"):
            problems.append("%s：ios_preflight.py 应在 xcodegen generate 之前执行" % rel)
    if problems:
        res.add("ci_wiring", "FAIL", "; ".join(problems))
    else:
        res.add("ci_wiring", "PASS", "ios-ipa.yml 与 codemagic.yaml 均在 xcodegen 前跑 ios_preflight、打包后跑 release_ipa 审计")


def check_swift_silgen(root, res: Result):
    files = list_sources(root, ["ios"], SWIFT_EXTS)
    findings = []
    for rel, text in sorted(files.items()):
        cl = "\n".join(strip_comments(text.splitlines()))  # 保留字符串字面量（@_silgen_name 的参数）
        for i, ln in enumerate(cl.splitlines(), 1):
            if re.search(r"@_silgen_name\s*\(\s*\"pthread_jit_write_protect", ln):
                findings.append({"file": rel, "line": i,
                                 "message": "Swift @_silgen_name 引用 pthread_jit_write_protect_*（无 TARGET_OS_OSX 守卫；会写入 N_UNDF 导入表，设备不导出即 dyld Symbol not found 闪退；改用 dlsym(RTLD_DEFAULT, ...) 动态解析，参考 R11-05 CompatRuntimeView.swift）"})
    if findings:
        res.add("swift_silgen_pthread_jit", "WARN", "%d 处 Swift @_silgen_name 绕过 pthread_jit 可用性检查：%s" % (
            len(findings), ", ".join("%s:%d" % (f["file"], f["line"]) for f in findings)), findings)
    else:
        res.add("swift_silgen_pthread_jit", "PASS", "无 Swift @_silgen_name 引用 pthread_jit_*")


# ---------------------------------------------------------------------------
# R12-04：C09–C11（R11 实编 c58a87d 的 3 类题库）
# ---------------------------------------------------------------------------
# ObjC 方法声明 `- (ret)xxxWithError:(OutType *)out`（OutType 非 NSError/CFErrorRef）
_OBJC_WITH_ERROR_RE = re.compile(r"^[ \t]*[-+][ \t]*\([^)\n]*\)[ \t]*([A-Za-z_]\w*)WithError[ \t]*:[ \t]*\(([^)\n]*)\)", re.M)


def _objc_with_error_selectors(root):
    """扫描 ios/ 下 ObjC 头/源，返回 [(base, selector, rel)]：`-xxxWithError:` 形式的声明（非 NSError 出参）。"""
    cfiles = list_sources(root, ["ios"], C_EXTS)
    out = []
    seen = set()
    for rel, text in sorted(cfiles.items()):
        code = "\n".join(strip_comments(text.splitlines()))
        for m in _OBJC_WITH_ERROR_RE.finditer(code):
            base, ptype = m.group(1), m.group(2)
            if base in ("init", "new") or base.endswith("With"):
                continue  # init...WithError: 导入为 throws；其它非常规命名不在此规则内
            if re.search(r"NSError|CFError", ptype):
                continue  # NSError** 出参由 Clang 导入为 `throws`，Swift 侧为 `xxx(...) throws`
            if base in seen:
                continue
            seen.add(base)
            line = code.count("\n", 0, m.start()) + 1
            out.append((base, base + "WithError", rel, line))
    return out


def check_swift_objc_with_error_selector(root, res: Result):
    """C09：ObjC `-xxxWithError:` ↔ Swift 调用名（应 `xxxWithError(&err)`，不是 `xxx(withError: &err)`）。"""
    selectors = _objc_with_error_selectors(root)
    files = list_sources(root, ["ios"], SWIFT_EXTS)
    cleaned = {rel: _swift_strip_comments_and_strings(text) for rel, text in files.items()}
    findings = []
    good = 0
    for base, swift_name, objc_rel, objc_line in selectors:
        wrong_call = re.compile(r"(?<![A-Za-z0-9_])%s\s*\(\s*(?:withError|WithError|with|forError|error)\s*:" % re.escape(base))
        wrong_label = re.compile(r"(?<![A-Za-z0-9_])%s\s*\(\s*[A-Za-z_]\w*\s*:(?!\s*\))" % re.escape(swift_name))
        right_call = re.compile(r"(?<![A-Za-z0-9_])%s\s*\(" % re.escape(swift_name))
        for rel, cl in sorted(cleaned.items()):
            for i, ln in enumerate(cl.splitlines(), 1):
                for m in wrong_call.finditer(ln):
                    findings.append({"file": rel, "line": i,
                                     "message": "`%s` 是 ObjC `-%s`（%s:%d）的 Swift 名不匹配：该 selector 导入为 `%s(_:)`（WithError 不拆成参数标签）；R11 c58a87d 实例 `sv.decodeNextFrame(withError: &errOut)` → 改为 `sv.decodeNextFrameWithError(&errOut)`" % (
                                         m.group(0).rstrip(": ") + ": ...", base + "WithError:", objc_rel, objc_line, swift_name)})
                    break
                else:
                    for m in wrong_label.finditer(ln):
                        findings.append({"file": rel, "line": i,
                                         "message": "`%s(...)` 的参数不应带标签（ObjC `-%s` 导入为 `%s(_:)`，R11 c58a87d 同型）；写成 `%s(&errOut)`" % (
                                             swift_name, base + "WithError:", swift_name, swift_name)})
                        break
                    else:
                        good += len(right_call.findall(ln))
    if findings:
        res.add("swift_objc_with_error_selector", "FAIL", "发现 %d 处 ObjC -xxxWithError: ↔ Swift 调用名不匹配：%s" % (
            len(findings), ", ".join("%s:%d" % (f["file"], f["line"]) for f in findings[:8])), findings)
    elif selectors:
        res.add("swift_objc_with_error_selector", "PASS", "ObjC `-xxxWithError:` 声明 %d 个（%s）；Swift 正确调用 `xxxWithError(...)` %d 处，无 `xxx(withError:)` 误写" % (
            len(selectors), ", ".join("%s (%s:%d)" % (s[1] + ":", s[2], s[3]) for s in selectors[:6]), good))
    else:
        res.add("swift_objc_with_error_selector", "PASS", "未发现 `-xxxWithError:`（非 NSError 出参）形式的 ObjC 声明；无同型风险")


def _swift_call_args(text: str, open_paren: int):
    """text[open_paren] == '('；返回 (args_top_level, close_index)：顶层逗号分隔的各参数文本与匹配右括号位置。"""
    depth = 0
    args = []
    cur = []
    i = open_paren
    n = len(text)
    while i < n:
        c = text[i]
        if c in "([{":
            depth += 1
            if depth > 1:
                cur.append(c)
        elif c in ")]}":
            depth -= 1
            if depth == 0:
                args.append("".join(cur))
                return args, i
            cur.append(c)
        elif c == "," and depth == 1:
            args.append("".join(cur))
            cur = []
        else:
            cur.append(c)
        i += 1
    args.append("".join(cur))
    return args, n


_URLREQ_CALL_RE = re.compile(r"(?<![A-Za-z0-9_])([A-Za-z_]\w*)\s*(?:\?|!)?\s*\.\s*(setValue|addValue)\s*\(")


def check_swift_urlrequest_setvalue(root, res: Result):
    """C10：URLRequest.setValue(_:forKey:)/addValue(_:forKey:) 误用（应为 forHTTPHeaderField:）。"""
    files = list_sources(root, ["ios"], SWIFT_EXTS)
    findings = []
    checked = 0
    ok_calls = 0
    for rel, text in sorted(files.items()):
        cl = _swift_strip_comments_and_strings(text)
        if "URLRequest" not in cl:
            continue
        names = set()
        if "URLRequest" in cl:
            names.update({"request", "req", "urlRequest", "mutableRequest", "httpRequest"})
        for rx in (
            re.compile(r"\b(?:var|let)\s+([A-Za-z_]\w*)\s*(?::\s*(?:Foundation\.)?URLRequest\b|=\s*(?:Foundation\.)?URLRequest\s*\()"),
            re.compile(r"\b([A-Za-z_]\w*)\s*:\s*(?:inout\s+)?(?:Foundation\.)?URLRequest\b"),
            re.compile(r"\b([A-Za-z_]\w*)\s*=\s*(?:Foundation\.)?URLRequest\s*\("),
        ):
            names.update(rx.findall(cl))
        for m in _URLREQ_CALL_RE.finditer(cl):
            receiver, method = m.group(1), m.group(2)
            if receiver not in names:
                continue
            checked += 1
            args, _close = _swift_call_args(cl, m.end() - 1)
            labels = []
            for a in args[1:]:
                lm = re.match(r"\s*([A-Za-z_]\w*)\s*:", a)
                labels.append(lm.group(1) if lm else "")
            if "forHTTPHeaderField" in labels:
                ok_calls += 1
                continue
            if "forKey" in labels:
                line = cl.count("\n", 0, m.start()) + 1
                findings.append({"file": rel, "line": line,
                                 "message": "`%s.%s(..., forKey: ...)`：URLRequest 没有 forKey: 标签，应为 `%s.%s(..., forHTTPHeaderField: ...)`（R11 c58a87d SaveSyncBackends.swift 实例：incorrect argument label in call (have '_:forKey:', expected '_:forHTTPHeaderField:')）" % (
                                     receiver, method, receiver, method)})
    if findings:
        res.add("swift_urlrequest_setvalue", "FAIL", "发现 %d 处 URLRequest 头字段调用标签误用：%s" % (
            len(findings), ", ".join("%s:%d" % (f["file"], f["line"]) for f in findings[:8])), findings)
    else:
        res.add("swift_urlrequest_setvalue", "PASS", "扫描 %d 个 Swift 文件：URLRequest setValue/addValue 调用 %d 处（forHTTPHeaderField %d 处），无 forKey: 误用" % (
            len(files), checked, ok_calls))


_IOS17_SYMBOL_RE = re.compile(r"\bkVTVideoDecoderSpecification_\w+")
_SWIFT_AVAIL_RE = re.compile(r"#available\s*\(([^)\n]*)\)")
_SWIFT_UNAVAIL_RE = re.compile(r"#unavailable\s*\(([^)\n]*)\)")
_SWIFT_AT_AVAIL_RE = re.compile(r"@available\s*\(([^)\n]*)\)")
_IOS_VER_RE = re.compile(r"\b(iOS|iOSApplicationExtension)\s*(\d+)(?:\.(\d+))?")


def _avail_list_covers_ios17(cond: str) -> bool:
    """`#available(...)`/`@available(...)` 的平台列表是否覆盖 iOS 17.0+（必须显式列 iOS ≥ 17；`*` 不算）。"""
    for plat, major, _minor in _IOS_VER_RE.findall(cond or ""):
        if int(major) >= 17:
            return True
    return False


def _swift_avail_intervals(code: str):
    """返回 Swift 清理后源码中被「iOS ≥ 17 可用性守卫」覆盖的区间列表 [(start, end)]。

    支持：`if #available(iOS 17.0, *) { ... }`、`guard #available(iOS 17.0, *) else { ... }`（其后同层语句）、
    `@available(iOS 17.0, *)` 修饰的声明块。`#available(iOS 16...)` / `#unavailable(...)` 不算覆盖。
    """
    intervals = []
    stack = []  # {"kind": "block"|"if"|"at"|"guard_else"|"guard_tail", "depth", "covers", "start", "guard_covers"}
    depth = 0
    pending = None
    n = len(code)
    i = 0

    def close(ent, pos):
        if ent.get("covers") and ent.get("start") is not None:
            intervals.append((ent["start"], pos))

    while i < n:
        c = code[i]
        if c == "#":
            m = _SWIFT_AVAIL_RE.match(code, i)
            if m:
                kw = re.search(r"\b(if|guard)\b[\s,()]*$", code[max(0, i - 48):i])
                kind = kw.group(1) if kw else "if"
                pending = {"kind": kind, "covers": _avail_list_covers_ios17(m.group(1))}
                i = m.end()
                continue
            m = _SWIFT_UNAVAIL_RE.match(code, i)
            if m:
                pending = {"kind": "if", "covers": False}
                i = m.end()
                continue
        elif c == "@":
            m = _SWIFT_AT_AVAIL_RE.match(code, i)
            if m:
                pending = {"kind": "at", "covers": _avail_list_covers_ios17(m.group(1))}
                i = m.end()
                continue
        elif c == "{":
            depth += 1
            ent = {"kind": "block", "depth": depth, "covers": False, "start": None}
            if pending is not None:
                if pending["kind"] == "guard":
                    ent = {"kind": "guard_else", "depth": depth, "covers": False, "start": None,
                           "guard_covers": pending["covers"]}
                else:
                    ent = {"kind": pending["kind"], "depth": depth, "covers": pending["covers"], "start": i + 1}
                pending = None
            stack.append(ent)
            i += 1
            continue
        elif c == "}":
            if stack:
                ent = stack.pop()
                close(ent, i)
                depth = max(0, depth - 1)
                if ent["kind"] == "guard_else":
                    stack.append({"kind": "guard_tail", "depth": depth, "covers": ent.get("guard_covers", False), "start": i + 1})
            i += 1
            while stack and stack[-1]["depth"] > depth:
                close(stack.pop(), i)
            continue
        elif c == ";":
            pending = None
        i += 1
    while stack:
        close(stack.pop(), n)
    return intervals


def check_vt_ios17_availability(root, res: Result):
    """C11：kVTVideoDecoderSpecification_* 仅 iOS 17.0+，必须在 #available(iOS 17.x)/@available 守卫内。"""
    files = list_sources(root, ["ios"], SWIFT_EXTS)
    findings = []
    refs = 0
    guarded = 0
    for rel, text in sorted(files.items()):
        cl = _swift_strip_comments_and_strings(text)
        matches = list(_IOS17_SYMBOL_RE.finditer(cl))
        if not matches:
            continue
        cov = _swift_avail_intervals(cl)
        for m in matches:
            refs += 1
            pos = m.start()
            if any(s <= pos < e for s, e in cov):
                guarded += 1
                continue
            line = cl.count("\n", 0, pos) + 1
            findings.append({"file": rel, "line": line,
                             "message": "`%s` 仅 iOS 17.0+ 可用：放进 `if #available(iOS 17.0, *) { ... }`（或 `@available(iOS 17.0, *)`）内，低版本用默认解码器选择（R11 c58a87d WebMVideoPlayer.swift 实例：only available in iOS 17.0 or newer）" % m.group(0)})
    if findings:
        res.add("vt_ios17_availability", "FAIL", "发现 %d 处 kVTVideoDecoderSpecification_* 缺 iOS 17 可用性守卫：%s" % (
            len(findings), ", ".join("%s:%d" % (f["file"], f["line"]) for f in findings[:8])), findings)
    else:
        res.add("vt_ios17_availability", "PASS", "扫描 %d 个 Swift 文件：kVTVideoDecoderSpecification_* 引用 %d 处，其中 %d 处在 iOS 17+ #available/@available 守卫内，无未守卫引用" % (
            len(files), refs, guarded) if refs else "扫描 %d 个 Swift 文件：无 kVTVideoDecoderSpecification_* 引用" % len(files))


def run_preflight(root: str) -> dict:
    res = Result()
    check_swift_optional_binding(root, res)
    excluded = check_osx_only_pthread_jit(root, res)
    check_condition_scope(root, res, excluded)
    check_apple_icache(root, res, excluded)
    check_link_frameworks(root, res, excluded)
    check_project_excludes(root, res)
    check_ci_wiring(root, res)
    check_swift_silgen(root, res)
    check_swift_objc_with_error_selector(root, res)
    check_swift_urlrequest_setvalue(root, res)
    check_vt_ios17_availability(root, res)
    counts = {"PASS": 0, "FAIL": 0, "WARN": 0}
    for c in res.checks:
        counts[c["status"]] += 1
    verdict = "FAIL" if counts["FAIL"] else "PASS"
    return {"schema": "vgemu.ios_preflight/1", "tool": "tools/ios_preflight.py", "tool_version": TOOL_VERSION,
            "root": os.path.abspath(root), "checks": res.checks, "summary": {"pass": counts["PASS"], "fail": counts["FAIL"], "warn": counts["WARN"], "verdict": verdict}}


def render_text(r: dict) -> str:
    L = ["=== Moonreel iOS preflight (v%s) ===" % r["tool_version"], "root: %s" % r["root"], "--- checks ---"]
    for c in r["checks"]:
        L.append("[%-4s] %-26s %s" % (c["status"], c["id"], c["detail"]))
        for f in c.get("findings") or []:
            L.append("        - %s:%s %s" % (f["file"], f["line"], f["message"]))
    s = r["summary"]
    L.append("--- summary: PASS=%d FAIL=%d WARN=%d -> VERDICT=%s ---" % (s["pass"], s["fail"], s["warn"], s["verdict"]))
    return "\n".join(L) + "\n"


# ---------------------------------------------------------------------------
# 离线自测：正/负样例 fixture
# ---------------------------------------------------------------------------
def _base_project_yml(other_ldflags="-liconv -framework AudioToolbox -framework CoreFoundation", includes_excludes=True):
    exc = '\n          - "advhd_lua.cpp"\n          - "lua53/**"\n          - "**/*.inc"\n          - "**/*.md"\n          - "**/*.txt"\n          - "unrar/*.cpp"\n          - "**/Makefile.am"\n          - "edge264/src/*.c"\n' if includes_excludes else ""
    return ("name: Moonreel\ntargets:\n  Moonreel:\n    sources:\n      - path: ../core/src\n        excludes:%s"
            "    settings:\n      base:\n        OTHER_LDFLAGS: \"$(inherited) %s\"\n" % (exc, other_ldflags))


_WORKFLOW_OK = ("jobs:\n  build:\n    steps:\n      - run: python3 tools/ios_preflight.py --root .\n"
                "      - run: xcodegen generate\n      - run: python3 tools/release_ipa.py --ipa ios/build/Moonreel-unsigned.ipa --label gha-x\n")
_CODEMAGIC_OK = ("workflows:\n  ios-unsigned:\n    scripts:\n      - script: python3 tools/ios_preflight.py --root .\n"
                 "      - script: cd ios && xcodegen generate\n      - script: python3 tools/release_ipa.py --ipa ios/build/Moonreel-unsigned.ipa --label cm-x\n")

_GOOD_A64 = r'''
#if defined(__APPLE__)
#include <TargetConditionals.h>
#include <libkern/OSCacheControl.h>
#if TARGET_OS_OSX && !TARGET_OS_SIMULATOR
#include <pthread.h>
#define VG_HAVE_APPLE_JIT 1
extern int pthread_jit_write_protect_supported_np(void);
extern void pthread_jit_write_protect_np(int enabled);
#endif
#endif
static void vg_clear_cache(void *p, size_t n) {
#if defined(__APPLE__)
    sys_icache_invalidate(p, n);
#else
    __builtin___clear_cache((char *)p, (char *)p + n);
#endif
}
int native_call(void) {
    int jit_ok = 0;
    (void)jit_ok;
#ifdef VG_HAVE_MMAP
#ifdef VG_HAVE_APPLE_JIT
    if (pthread_jit_write_protect_supported_np()) { jit_ok = 1; pthread_jit_write_protect_np(0); }
#else
    jit_ok = 1;
#endif
#endif
    return jit_ok;
}
'''


def _write_fixture(root, files):
    for rel, content in files.items():
        p = os.path.join(root, rel)
        d = os.path.dirname(p)
        if d and not os.path.isdir(d):
            os.makedirs(d, exist_ok=True)
        with open(p, "w", encoding="utf-8", newline="\n") as fh:
            fh.write(content)


def _status(report, cid):
    for c in report["checks"]:
        if c["id"] == cid:
            return c["status"]
    return "MISSING"


def _selftest() -> int:
    tests = []

    def case(name, files, expect):
        with tempfile.TemporaryDirectory(prefix="ios_preflight_") as td:
            _write_fixture(td, files)
            r = run_preflight(td)
            bad = []
            for cid, want in expect.items():
                got = _status(r, cid)
                if got != want:
                    bad.append("%s want=%s got=%s" % (cid, want, got))
            tests.append((name, not bad, "; ".join(bad) or "all expected statuses matched (%s)" % ", ".join("%s=%s" % kv for kv in expect.items())))

    base = {"ios/project.yml": _base_project_yml(), ".github/workflows/ios-ipa.yml": _WORKFLOW_OK, "codemagic.yaml": _CODEMAGIC_OK}

    # 基线正常（等价当前仓库写法）
    case("F0 baseline good (Swift/C/project/CI)", dict(base, **{
        "ios/Moonreel/MetadataSources.swift": "struct M {\n  private static func localizedString(_ value: Any?) -> String { return \"\" }\n  static func parse(_ item: [String: Any]) {\n    let s = localizedString(item[\"k\"])\n    if !s.isEmpty { print(s) }\n  }\n}\n",
        "core/src/compat/a64_jit.c": _GOOD_A64,
        "core/src/compat/compat_runtime.c": "#if defined(__APPLE__)\n#include <TargetConditionals.h>\n#if TARGET_OS_OSX && !TARGET_OS_SIMULATOR\n#include <pthread.h>\nextern int pthread_jit_write_protect_supported_np(void);\n#endif\n#endif\nint f(void){\n#if defined(__APPLE__) && TARGET_OS_OSX && !TARGET_OS_SIMULATOR\n  return pthread_jit_write_protect_supported_np();\n#else\n  return 0;\n#endif\n}\n",
        "core/src/audio_codecs.cpp": "#if defined(__APPLE__)\n#include <AudioToolbox/AudioToolbox.h>\n#include <CoreFoundation/CoreFoundation.h>\nvoid dec(const char* p) {\n  CFURLRef u = 0; ExtAudioFileRef e = 0; CFRelease(u); ExtAudioFileDispose(e);\n}\n#endif\n",
        "ios/Moonreel/CompatRuntimeView.swift": "import Foundation\n@_silgen_name(\"pthread_jit_write_protect_supported_np\")\nprivate func vgCompatJITWriteProtectSupported() -> Int32\n",
    }), {"swift_optional_binding": "PASS", "osx_only_pthread_jit": "PASS", "condition_scope": "PASS", "apple_icache": "PASS",
          "link_frameworks": "PASS", "project_ios_excludes": "PASS", "ci_wiring": "PASS", "swift_silgen_pthread_jit": "WARN",
          "swift_objc_with_error_selector": "PASS", "swift_urlrequest_setvalue": "PASS", "vt_ios17_availability": "PASS"})

    # R10 accff24：if let s = localizedString(...) 非 Optional 绑定
    case("F1 R10 accff24 Swift non-Optional binding", dict(base, **{
        "core/src/compat/a64_jit.c": _GOOD_A64,
        "ios/Moonreel/MetadataSources.swift": "struct M {\n  private static func localizedString(_ value: Any?) -> String { return \"\" }\n  static func parse(_ item: [String: Any], _ alts: inout [String]) {\n    if let s = localizedString(item[\"k\"]), !s.isEmpty, !alts.contains(s) {\n      alts.append(s)\n    }\n  }\n}\n",
        "ios/Moonreel/OptionalOK.swift": "struct K {\n  static func find(_ d: [String: Any]) -> String? { return d[\"x\"] as? String }\n  static func use(_ d: [String: Any]) { if let v = find(d) { print(v) } }\n}\n",
    }), {"swift_optional_binding": "FAIL", "osx_only_pthread_jit": "PASS"})

    # R10 646fd1f：TARGET_OS_IPHONE || TARGET_OS_OSX 下用 pthread_jit
    case("F2 R10 646fd1f pthread_jit under TARGET_OS_IPHONE||TARGET_OS_OSX", dict(base, **{
        "core/src/compat/a64_jit.c": _GOOD_A64.replace("#if TARGET_OS_OSX && !TARGET_OS_SIMULATOR", "#if (TARGET_OS_IPHONE || TARGET_OS_OSX) && !TARGET_OS_SIMULATOR"),
    }), {"osx_only_pthread_jit": "FAIL", "condition_scope": "PASS"})

    # 变体：__APPLE__ 下直接 extern（无 TARGET_OS_OSX）
    case("F2b pthread_jit guarded only by __APPLE__", dict(base, **{
        "core/src/compat/x.c": "#if defined(__APPLE__)\n#include <TargetConditionals.h>\n#include <pthread.h>\nextern void pthread_jit_write_protect_np(int e);\nvoid f(void){ pthread_jit_write_protect_np(1); }\n#endif\n",
    }), {"osx_only_pthread_jit": "FAIL"})

    # R10 ebdeab6：jit_ok 声明在 #ifdef VG_HAVE_APPLE_JIT 内、块外使用
    case("F3 R10 ebdeab6 jit_ok declared inside #ifdef, used outside", dict(base, **{
        "core/src/compat/a64_jit.c": _GOOD_A64.replace("    int jit_ok = 0;\n    (void)jit_ok;\n#ifdef VG_HAVE_MMAP\n#ifdef VG_HAVE_APPLE_JIT\n", "#ifdef VG_HAVE_MMAP\n#ifdef VG_HAVE_APPLE_JIT\n    int jit_ok = 0;\n"),
    }), {"condition_scope": "FAIL", "osx_only_pthread_jit": "PASS"})

    # R10 b27964d：Apple 分支直接用 __builtin___clear_cache
    case("F4 R10 b27964d __builtin___clear_cache in Apple branch", dict(base, **{
        "core/src/compat/a64_jit.c": _GOOD_A64.replace("    sys_icache_invalidate(p, n);", "    __builtin___clear_cache((char *)p, (char *)p + n);"),
    }), {"apple_icache": "FAIL"})

    # sys_icache_invalidate 缺 OSCacheControl.h
    case("F4b sys_icache_invalidate without libkern/OSCacheControl.h", dict(base, **{
        "core/src/compat/a64_jit.c": _GOOD_A64.replace("#include <libkern/OSCacheControl.h>\n", ""),
    }), {"apple_icache": "FAIL"})

    # 未守卫的 __clear_cache（Windows 以外全部编到，iOS 会编）
    case("F4c unguarded __builtin___clear_cache", dict(base, **{
        "core/src/util.c": "void flush(void *p, unsigned long n) { __builtin___clear_cache((char *)p, (char *)p + n); }\n",
    }), {"apple_icache": "FAIL"})

    # R10 链接框架缺失：AudioToolbox / CoreFoundation
    case("F5 R10 link flags missing AudioToolbox+CoreFoundation", dict(base, **{
        "ios/project.yml": _base_project_yml(other_ldflags="-liconv"),
        "core/src/audio_codecs.cpp": "#if defined(__APPLE__)\n#include <AudioToolbox/AudioToolbox.h>\n#include <CoreFoundation/CoreFoundation.h>\nvoid dec(void) { CFURLRef u = 0; ExtAudioFileRef e = 0; CFRelease(u); ExtAudioFileDispose(e); }\n#endif\n",
    }), {"link_frameworks": "FAIL"})

    # 仅 Windows 分支用的系统 API 不应要求 Apple framework
    case("F5b Windows-only API usage does not require framework", dict(base, **{
        "ios/project.yml": _base_project_yml(other_ldflags=""),
        "core/src/win_only.cpp": "#ifdef _WIN32\nvoid w(void) { CFRelease(0); }\n#endif\n",
    }), {"link_frameworks": "PASS"})

    # project.yml 缺 excludes
    case("F6 project.yml missing excludes", dict(base, **{
        "ios/project.yml": _base_project_yml(includes_excludes=False),
    }), {"project_ios_excludes": "FAIL"})

    # CI 未接 preflight / release_ipa
    case("F7 CI wiring missing preflight/release_ipa", dict(base, **{
        ".github/workflows/ios-ipa.yml": "jobs:\n  build:\n    steps:\n      - run: xcodegen generate\n",
        "codemagic.yaml": "workflows:\n  ios-unsigned:\n    scripts:\n      - script: cd ios && xcodegen generate\n",
    }), {"ci_wiring": "FAIL"})

    # preflight 放在 xcodegen 之后 → FAIL
    case("F7b preflight after xcodegen", dict(base, **{
        ".github/workflows/ios-ipa.yml": "jobs:\n  build:\n    steps:\n      - run: xcodegen generate\n      - run: python3 tools/ios_preflight.py --root .\n      - run: python3 tools/release_ipa.py --ipa x.ipa\n",
    }), {"ci_wiring": "FAIL"})

    # Swift @_silgen_name pthread_jit → WARN（不阻塞）
    case("F8 Swift @_silgen_name pthread_jit WARN only", dict(base, **{
        "core/src/compat/a64_jit.c": _GOOD_A64,
        "ios/Moonreel/CompatRuntimeView.swift": "import Foundation\n@_silgen_name(\"pthread_jit_write_protect_supported_np\")\nprivate func vgCompatJITWriteProtectSupported() -> Int32\n",
    }), {"swift_silgen_pthread_jit": "WARN", "osx_only_pthread_jit": "PASS"})

    # ---- R12-04：C09–C11（R11 实编 c58a87d 三类坑）正/负样例 ----
    _objc_hdr = (
        "#import <Foundation/Foundation.h>\n"
        "@interface VGSoftwareVideo : NSObject\n"
        "- (nullable instancetype)initWithPath:(NSString *)path error:(NSError **)errorOut;\n"
        "- (const void *_Nullable)decodeNextFrameWithError:(NSString *_Nullable *_Nullable)errorOut;\n"
        "- (void)rewind;\n"
        "@end\n"
    )
    _good_with_error = "import Foundation\nfunc pump(_ sv: VGSoftwareVideo) {\n    var errOut: NSString?\n    guard let p = sv.decodeNextFrameWithError(&errOut) else { return }\n    _ = p\n}\n"
    _bad_with_error = "import Foundation\nfunc pump(_ sv: VGSoftwareVideo) {\n    var errOut: NSString?\n    guard let p = sv.decodeNextFrame(withError: &errOut) else { return }\n    _ = p\n}\n"

    # F9a 正例：ObjC -decodeNextFrameWithError: ↔ Swift decodeNextFrameWithError(&errOut) → PASS
    case("F9a R11 c58a87d good ObjC -xxxWithError: -> Swift xxxWithError(&err)", dict(base, **{
        "ios/Moonreel/CoreBridge.h": _objc_hdr,
        "ios/Moonreel/GameScreen.swift": _good_with_error,
    }), {"swift_objc_with_error_selector": "PASS", "swift_optional_binding": "PASS"})
    # F9b 反例：R11 c58a87d 原错写法 sv.decodeNextFrame(withError: &errOut)
    case("F9b R11 c58a87d bad sv.decodeNextFrame(withError: &errOut)", dict(base, **{
        "ios/Moonreel/CoreBridge.h": _objc_hdr,
        "ios/Moonreel/GameScreen.swift": _bad_with_error,
    }), {"swift_objc_with_error_selector": "FAIL"})
    # F9c 反例：参数带标签 sv.decodeNextFrameWithError(error: &errOut)（应为无标签）
    case("F9c bad labeled decodeNextFrameWithError(error: &errOut)", dict(base, **{
        "ios/Moonreel/CoreBridge.h": _objc_hdr,
        "ios/Moonreel/GameScreen.swift": _good_with_error.replace("decodeNextFrameWithError(&errOut)", "decodeNextFrameWithError(error: &errOut)"),
    }), {"swift_objc_with_error_selector": "FAIL"})
    # F9d 不误报：NSError** 出参的 initWithPath:error: 由 Swift 导入为 throws，不属本规则
    case("F9d NSError** init...error: not flagged", dict(base, **{
        "ios/Moonreel/CoreBridge.h": _objc_hdr,
        "ios/Moonreel/GameScreen.swift": "import Foundation\nfunc open(_ sv: VGSoftwareVideo) {\n    _ = sv.decodeNextFrameWithError(&nil)\n}\n",
    }), {"swift_objc_with_error_selector": "PASS"})

    _urlreq_bad = "import Foundation\nfunc send(url: URL, headers: [String: String]) {\n    var request = URLRequest(url: url)\n    request.httpMethod = \"PUT\"\n    for (key, value) in headers {\n        request.setValue(value, forKey: key)\n    }\n}\n"
    _urlreq_good = _urlreq_bad.replace("forKey: key", "forHTTPHeaderField: key")
    # F10a 正例：request.setValue(value, forHTTPHeaderField: key) → PASS
    case("F10a R11 c58a87d good URLRequest setValue(forHTTPHeaderField:)", dict(base, **{
        "ios/Moonreel/SaveSyncBackends.swift": _urlreq_good,
    }), {"swift_urlrequest_setvalue": "PASS"})
    # F10b 反例：R11 c58a87d 原错写法 request.setValue(value, forKey: key)
    case("F10b R11 c58a87d bad request.setValue(value, forKey: key)", dict(base, **{
        "ios/Moonreel/SaveSyncBackends.swift": _urlreq_bad,
    }), {"swift_urlrequest_setvalue": "FAIL"})
    # F10c 反例变体：多行调用 addValue(_:forKey:) 且首参含嵌套括号
    case("F10c bad multiline addValue(f(x), forKey: k)", dict(base, **{
        "ios/Moonreel/SaveSyncBackends.swift": "import Foundation\nfunc send(_ request: inout URLRequest, _ k: String) {\n    request.addValue(encode(k, k.lowercased()),\n                     forKey: k)\n}\n",
    }), {"swift_urlrequest_setvalue": "FAIL"})
    # F10d 不误报：UserDefaults.set(_:forKey:) / NSObject KVC 非 URLRequest 接收者
    case("F10d UserDefaults.set(forKey:) not flagged", dict(base, **{
        "ios/Moonreel/Settings.swift": "import Foundation\nfunc save(_ d: UserDefaults, _ v: Int, _ k: String) {\n    d.set(v, forKey: k)\n}\n",
    }), {"swift_urlrequest_setvalue": "PASS"})

    _vt_unguarded = "import VideoToolbox\nfunc mk() -> [CFString: Any] {\n    let spec: [CFString: Any] = [\n        kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder: true,\n    ]\n    return spec\n}\n"
    _vt_guarded17 = "import VideoToolbox\nfunc mk() -> [CFString: Any] {\n    var spec: [CFString: Any] = [:]\n    if #available(iOS 17.0, *) {\n        spec[kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder] = true\n    }\n    return spec\n}\n"
    # F11a 正例：if #available(iOS 17.0, *) 内引用 → PASS
    case("F11a R11 c58a87d good kVTVideoDecoderSpecification_ in #available(iOS 17.0, *)", dict(base, **{
        "ios/Moonreel/WebMVideoPlayer.swift": _vt_guarded17,
    }), {"vt_ios17_availability": "PASS"})
    # F11b 反例：R11 c58a87d 原错写法（无守卫）
    case("F11b R11 c58a87d bad kVTVideoDecoderSpecification_ unguarded", dict(base, **{
        "ios/Moonreel/WebMVideoPlayer.swift": _vt_unguarded,
    }), {"vt_ios17_availability": "FAIL"})
    # F11c 反例：守卫过低 #available(iOS 16.0, *) 不覆盖 iOS 17 API
    case("F11c bad kVTVideoDecoderSpecification_ under #available(iOS 16.0, *)", dict(base, **{
        "ios/Moonreel/WebMVideoPlayer.swift": _vt_guarded17.replace("iOS 17.0", "iOS 16.0"),
    }), {"vt_ios17_availability": "FAIL"})
    # F11d 正例变体：@available(iOS 17.0, *) 修饰声明 与 guard #available(iOS 17.0, *) else {...} 之后
    case("F11d good @available(iOS 17.0, *) + guard #available tail", dict(base, **{
        "ios/Moonreel/WebMVideoPlayer.swift": _vt_unguarded.replace("func mk()", "@available(iOS 17.0, *)\nfunc mk()"),
        "ios/Moonreel/WebMVideoPlayer2.swift": "import VideoToolbox\nfunc mk2() -> Bool {\n    guard #available(iOS 17.0, *) else { return false }\n    let spec: [CFString: Any] = [kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder: true]\n    _ = spec\n    return true\n}\n",
    }), {"vt_ios17_availability": "PASS"})
    # F11e 反例：注释里的符号不算（注释已剥）；#unavailable 块内不算通过
    case("F11e bad kVTVideoDecoderSpecification_ inside #unavailable block", dict(base, **{
        "ios/Moonreel/WebMVideoPlayer.swift": "import VideoToolbox\nfunc mk() -> [CFString: Any] {\n    if #unavailable(iOS 17.0) {\n        let spec: [CFString: Any] = [kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder: true]\n        return spec\n    }\n    return [:]\n}\n",
    }), {"vt_ios17_availability": "FAIL"})

    fails = 0
    print("ios_preflight selftest (v%s)" % TOOL_VERSION)
    for name, ok, detail in tests:
        print("  [%s] %-62s %s" % ("PASS" if ok else "FAIL", name, detail))
        fails += 0 if ok else 1
    print("SELFTEST %s (%d/%d)" % ("PASS" if fails == 0 else "FAIL", len(tests) - fails, len(tests)))
    return 0 if fails == 0 else 1


def main(argv=None):
    ap = argparse.ArgumentParser(description="Moonreel iOS preflight (R10 compile-pitfall lint)")
    ap.add_argument("--root", default=None, help="repo root (default: script parent dir)")
    ap.add_argument("--json", dest="json_out", default=None)
    ap.add_argument("--text", dest="text_out", default=None)
    ap.add_argument("--quiet", action="store_true")
    ap.add_argument("--strict", action="store_true", help="WARN also fails")
    ap.add_argument("--selftest", action="store_true")
    args = ap.parse_args(argv)
    if args.selftest:
        return _selftest()
    root = args.root or os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    if not os.path.isdir(root):
        sys.stderr.write("ios_preflight: root not found: %s\n" % root)
        return 2
    r = run_preflight(root)
    text = render_text(r)
    if args.json_out:
        d = os.path.dirname(os.path.abspath(args.json_out))
        if d and not os.path.isdir(d):
            os.makedirs(d, exist_ok=True)
        with open(args.json_out, "w", encoding="utf-8", newline="\n") as fh:
            json.dump(r, fh, ensure_ascii=False, indent=2)
            fh.write("\n")
    if args.text_out:
        d = os.path.dirname(os.path.abspath(args.text_out))
        if d and not os.path.isdir(d):
            os.makedirs(d, exist_ok=True)
        with open(args.text_out, "w", encoding="utf-8", newline="\n") as fh:
            fh.write(text)
    if not args.quiet or not args.text_out:
        try:
            sys.stdout.write(text)
            sys.stdout.flush()
        except UnicodeEncodeError:
            sys.stdout.buffer.write(text.encode("utf-8", "replace"))
    s = r["summary"]
    ok = s["fail"] == 0 and (not args.strict or s["warn"] == 0)
    return 0 if ok else 1


if __name__ == "__main__":
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
        sys.stderr.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass
    sys.exit(main())
