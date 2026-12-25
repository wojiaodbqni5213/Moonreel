/* run_pe32.c — IA-32 PE runner: maps PE32, binds Win32 shims, executes on the x86 interpreter. C99. */
#include "vgemu/compat/x86_32.h"
#include "vgemu/compat/pe32.h"
#include "vgemu/compat/win32_env.h"
#include "vgemu/compat/compat_runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int setup_tls(WinEnv *e, X86Cpu *c, X86Mem *m, uint32_t base) {
    if (!e->info.dirs[9].rva) return 0;
    uint32_t t[6] = {0}; x86mem_read(m, base + e->info.dirs[9].rva, t, 24);
    uint32_t start = t[0], end = t[1], pidx = t[2], cb = t[3], zerofill = t[4];
    uint32_t size = (end > start ? end - start : 0) + zerofill;
    uint32_t blk = x86_rd32(c, e->tls_array);
    if (x86mem_is_mapped(m, blk, size ? size : 1) && end > start) x86mem_read(m, start, x86mem_ptr(m, blk), end - start);
    if (pidx) x86_wr32(c, pidx, 0);
    printf("tls: raw=[0x%08x,0x%08x) size=%u zerofill=%u index_addr=0x%08x callbacks=0x%08x\n", start, end, end - start, zerofill, pidx, cb);
    if (cb && cb != 0xFFFFFFFFu) {
        for (int i = 0; i < 16; i++) {
            uint32_t fn = x86_rd32(c, cb + (uint32_t)i * 4); if (!fn) break;
            uint32_t args[3] = { base, 1, 0 }; x86_call_guest(c, fn, 3, args, NULL);
            printf("tls: callback[%d] @0x%08x called\n", i, fn);
        }
    }
    return 0;
}

static void print_fault(X86Cpu *c, X86Mem *m) {
    (void)m;
    static const char *kn[] = { "NONE", "UNMAPPED", "PROT", "UNSUPPORTED", "DIV0", "PRIV", "BREAKPOINT", "INVALID_OP", "STACK" };
    int k = (c->fault_kind >= 0 && c->fault_kind <= 8) ? c->fault_kind : 0;
    printf("FAULT kind=%s(%d) eip=0x%08x addr=0x%08x insn#%llu\n", kn[k], c->fault_kind, c->fault_eip, c->fault_addr, (unsigned long long)c->fault_insn);
    if (c->unsupported_msg[0]) printf("  detail: %s\n", c->unsupported_msg);
    printf("  bytes:"); for (int i = 0; i < c->fault_bytes_len; i++) printf(" %02x", c->fault_bytes[i]); printf("\n");
    printf("  eax=%08x ecx=%08x edx=%08x ebx=%08x esp=%08x ebp=%08x esi=%08x edi=%08x eflags=%08x\n", c->r[0], c->r[1], c->r[2], c->r[3], c->r[4], c->r[5], c->r[6], c->r[7], c->eflags);
    /* last called API thunk */
    int last = -1; uint64_t lastins = 0;
    for (uint32_t i = 0; i < c->thunk_count; i++) if (c->thunks[i].calls && c->thunks[i].last_insn >= lastins) { lastins = c->thunks[i].last_insn; last = (int)i; }
    if (last >= 0) printf("  last api: %s!%s (%llu calls)\n", c->thunks[last].dll, c->thunks[last].name, (unsigned long long)c->thunks[last].calls);
}

static void runtime_log_sink(const char *line, void *user) { (void)user; printf("[compat.log] %s\n", line); fflush(stdout); }
int main(int argc, char **argv) {
    int argi = 1, inspect = 0, trace = 0, runtime = 0, rt_jit = 0, rt_tier = VG_COMPAT_TIER_JIT; uint64_t max_insns = 0;
    while (argi < argc && argv[argi][0] == '-' && argv[argi][1] == '-') {
        if (strcmp(argv[argi], "--inspect") == 0) { inspect = 1; argi++; }
        else if (strcmp(argv[argi], "--trace") == 0) { trace = 1; argi++; }
        else if (strcmp(argv[argi], "--max") == 0 && argi + 1 < argc) { max_insns = strtoull(argv[argi + 1], NULL, 0); argi += 2; }
        else if (strcmp(argv[argi], "--runtime") == 0) { runtime = 1; argi++; }
        else if (strcmp(argv[argi], "--jit") == 0) { rt_jit = 1; argi++; }
        else if (strcmp(argv[argi], "--tier") == 0 && argi + 1 < argc) { const char *t = argv[argi + 1]; rt_tier = strcmp(t, "interp") == 0 ? VG_COMPAT_TIER_INTERP : strcmp(t, "auto") == 0 ? VG_COMPAT_TIER_AUTO : VG_COMPAT_TIER_JIT; argi += 2; }
        else if (strcmp(argv[argi], "--") == 0) { argi++; break; }
        else break;
    }
    if (argi >= argc) { fprintf(stderr, "usage: compat_run_pe32 [--inspect] [--trace] [--max N] [--runtime] [--jit] [--tier interp|auto|jit] <pe32.exe> [guest args...]\n"); return 64; }
    if (runtime) {
        /* R10 runtime entry: vg_compat_run_pe with compat.* logging and optional JIT tier */
        vg_compat_set_log(runtime_log_sink, NULL);
        vg_compat_apply(1, rt_jit, rt_tier);
        VgCompatRunResult rr; memset(&rr, 0, sizeof(rr));
        int prc = vg_compat_run_pe(argv[argi], (const char *const *)(argv + argi + 1), argc - argi - 1, &rr);
        printf("[compat.result] rc=%d %s\n", prc, rr.summary);
        return prc;
    }
    const char *path = argv[argi];
    Pe32Info info; char err[256] = {0};
    if (pe32_parse_file(path, &info, err, sizeof(err)) != 0) { fprintf(stderr, "parse error: %s\n", err); return 65; }
    if (inspect) { pe32_print_info(&info); return 0; }
    printf("=== run_pe32: %s ===\n", path);
    printf("image: %s PE%d (%s) base=0x%08x entry=0x%08x size=0x%x sections=%d imports=%d/%d protected=%s\n", pe32_arch_name(&info), info.bits, info.is_pe32plus ? "PE32+" : "PE32", info.image_base, info.entry_rva, info.size_of_image, info.nsections, info.import_dll_count, info.import_func_count, info.is_protected ? info.packer : "no");
    if (info.is_protected || info.is_pe32plus || info.machine != 0x14c) {
        printf("RESULT: NOT_RUNNABLE_CLASS (protected=%d bits=%d machine=0x%04x) — routed away by C5 classifier\n", info.is_protected, info.bits, info.machine);
        return 3;
    }
    X86Mem *mem = x86mem_create(); if (!mem) { fprintf(stderr, "oom\n"); return 70; }
    X86Cpu cpu; x86_init(&cpu, mem);
    WinEnv env; memset(&env, 0, sizeof(env));
    uint32_t base = 0;
    if (pe32_load(path, mem, &info, &base, err, sizeof(err)) != 0) { fprintf(stderr, "load error: %s\n", err); return 65; }
    if (x86mem_map(mem, 0x70100000u, 0x00100000u, X86_PROT_RW) != 0) { fprintf(stderr, "cannot map data export region\n"); return 70; }
    int g_argc = argc - argi; char **g_argv = argv + argi;
    if (winenv_init(&env, &cpu, mem, &info, base, g_argc, g_argv) != 0) { fprintf(stderr, "winenv_init failed\n"); return 70; }
    cpu.user = &env; cpu.trace = trace;
    Pe32Stats stats;
    if (pe32_resolve_imports(&info, mem, base, winenv_resolve, &env, &stats, err, sizeof(err)) != 0) { fprintf(stderr, "import error: %s\n", err); return 66; }
    winenv_finalize_data(&env);
    pe32_print_stats(&stats);
    setup_tls(&env, &cpu, mem, base);
    printf("run: eip=0x%08x esp=0x%08x fs=0x%08x argc=%d\n", cpu.eip, cpu.r[4], cpu.seg_fs, g_argc);
    fflush(stdout);
    clock_t t0 = clock();
    int st = x86_run(&cpu, max_insns);
    double dt = (double)(clock() - t0) / CLOCKS_PER_SEC;
    const char *stn = st == X86_RUN_EXIT ? "EXIT" : st == X86_RUN_FAULT ? "FAULT" : st == X86_RUN_MAXINSNS ? "MAXINSNS" : "SENTINEL";
    printf("stop: %s exit_code=%d insns=%llu elapsed=%.3fs speed=%.2f Minsn/s\n", stn, env.exit_called ? env.exit_code : (int)cpu.stop_code, (unsigned long long)cpu.insns, dt, dt > 0 ? (double)cpu.insns / dt / 1e6 : 0.0);
    if (st == X86_RUN_FAULT) print_fault(&cpu, mem);
    int called = 0, uncalled_missing = 0; uint64_t host_calls = 0, missing_calls = 0;
    for (uint32_t i = 0; i < cpu.thunk_count; i++) { X86Thunk *t = &cpu.thunks[i];
        if (t->kind == 1 && t->calls) { called++; host_calls += t->calls; }
        if (t->kind == 0) { if (t->calls) { missing_calls += t->calls; fprintf(stderr, "UNRESOLVED CALLED: %s!%s x%llu\n", t->dll, t->name, (unsigned long long)t->calls); } else uncalled_missing++; }
    }
    printf("api: resolved_called=%d host_calls=%llu unresolved_called=%llu (%llu calls) unresolved_uncalled=%d\n", called, (unsigned long long)host_calls, (unsigned long long)(missing_calls ? 1 : 0), (unsigned long long)missing_calls, uncalled_missing);
    if (getenv("X86_API_HOT")) {
        printf("api hot list:\n");
        for (uint32_t i = 0; i < cpu.thunk_count; i++) if (cpu.thunks[i].calls) printf("  %s!%s x%llu last_caller=0x%08x\n", cpu.thunks[i].dll, cpu.thunks[i].name, (unsigned long long)cpu.thunks[i].calls, cpu.thunks[i].last_caller);
    }
    printf("io: files_opened=%llu bytes_read=%llu bytes_written=%llu heap_blocks=%d\n", (unsigned long long)env.files_opened, (unsigned long long)env.bytes_read, (unsigned long long)env.bytes_written, env.heap_blocks);
    winenv_shutdown(&env); x86_destroy(&cpu); x86mem_destroy(mem);
    if (st == X86_RUN_FAULT || st == X86_RUN_MAXINSNS) return 2;
    return env.exit_called ? env.exit_code : 0;
}
