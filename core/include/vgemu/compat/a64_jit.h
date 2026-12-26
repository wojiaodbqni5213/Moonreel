/* a64_jit.h — x86-32 subset → IR → AArch64 C2 JIT execution path (compile + execute).
 * On AArch64 hosts (iOS arm64) a64_jit_exec_words() runs emitted code natively through an executable
 * mapping (mmap RW → write → mprotect RX, or MAP_JIT + pthread_jit_write_protect_np on Apple ARM64).
 * On every other host (and as a safe fallback) it executes the same emitted words through the
 * instruction-exact AArch64 subset executor (a64_exec.c), so the whole path is testable on x86_64 CI.
 * Original project code (compat-runtime-dev, R10). No third-party code.
 */
#ifndef VG_A64_JIT_H
#define VG_A64_JIT_H
#include <stdint.h>
#include <stddef.h>
#include "vgemu/compat/jit_ir.h"
#include "vgemu/compat/a64_emit.h"
#include "vgemu/compat/a64_exec.h"
#ifdef __cplusplus
extern "C" {
#endif

enum { VG_A64_MODE_EMULATED = 0, VG_A64_MODE_NATIVE = 1 };
enum { VG_A64_MAP_RW_RX = 0, VG_A64_MAP_JIT = 1 };

/* Return codes of a64_jit_run_x86[_mem] / a64_jit_compile_x86[_mem]: 0 = ok; negative = not jittable / failed:
 *  -1..-4 = IR builder reject (bad code, CALL/stack, memory operand, unsupported opcode)
 *  -5 = memory base/index register modified before the access inside the block (unsafe for the page guard)
 *  -10 = IR rejected by flag-exactness / unsupported IR
 *  -11 = code buffer overflow / patch failure
 *  -20 = emitted code execution fault (out->detail has the reason)
 *  -30 = guest-memory page guard rejected the block entry (page unmapped or wrong protection -> interpreter). */
typedef struct A64JitResult {
    int rc;
    int mode;            /* VG_A64_MODE_* actually used for execution */
    int words;           /* emitted A64 words */
    uint32_t eax;        /* guest eax (w0) at return */
    uint64_t steps;      /* AArch64 instructions executed (dynamic) */
    int ir_live;         /* live IR instructions after optimisation */
    int loops;           /* detected hot loops */
    int opt_changes;     /* total optimisation rewrites */
    /* R12: block ended with CALL rel32 instead of RET: the block pushed exit_ret to guest [esp-4], esp-=4,
     * and the caller (JIT hook) must resume at exit_target. exit_call == 0 for normal RET blocks. */
    int exit_call;
    uint32_t exit_target;
    /* R12 trace mode (_mem entries with gm != NULL): the block executed RET/CALL/fall-through itself and returned
     * the next guest eip in w0: exit_kind 0 = ret (popped [esp]), 1 = call, 2 = fall-through at guest_pc_end. */
    uint32_t next_eip;
    int exit_kind;
    char detail[160];
} A64JitResult;

/* Compile-only: decode/optimise/emit. On success returns number of A64 words (>0) and fills outputs.
 * The classic entries compile the R10 register-only subset (no memory operands / CALL); the _mem entries with
 * gm != NULL also accept memory operands and CALL rel32 (caller must pass the same gm to the _mem exec path). */
int a64_jit_compile_x86(const uint8_t *code, size_t len, uint32_t base_va, A64Code *code_out, IrFunc *func_out, int *opt_changes_out);
int a64_jit_compile_x86_mem(const uint8_t *code, size_t len, uint32_t base_va, const A64GuestMem *gm, A64Code *code_out, IrFunc *func_out, int *opt_changes_out);
/* Full path: compile then execute with gpr[8] (eax..edi in IA-32 order); gpr is updated on return.
 * Returns 0 on success; out->mode tells native vs emulated; negative = fallback needed. */
int a64_jit_run_x86(const uint8_t *code, size_t len, uint32_t base_va, uint32_t gpr[8], uint64_t max_steps, A64JitResult *out);
int a64_jit_run_x86_mem(const uint8_t *code, size_t len, uint32_t base_va, uint32_t gpr[8], const A64GuestMem *gm, uint64_t max_steps, A64JitResult *out);
/* Execute already-emitted words with gpr[8]. */
int a64_jit_exec_words(const uint32_t *words, int nwords, uint32_t gpr[8], uint64_t max_steps, A64JitResult *out);
int a64_jit_exec_words_mem(const uint32_t *words, int nwords, uint32_t gpr[8], const A64GuestMem *gm, uint64_t max_steps, A64JitResult *out);
/* Runtime probe of executable-memory capability (does not execute generated code).
 * mode: VG_A64_MAP_RW_RX (mmap RW → mprotect RX) or VG_A64_MAP_JIT (Apple MAP_JIT RWX).
 * Returns 1 ok / 0 fail; *errno_out gets errno on failure (0 on non-Apple MAP_JIT unsupported). */
int vg_a64_probe_exec_map(int mode, int *errno_out);
/* R11: real executable-memory self-test — emits `movz w0,#0x1234; ret` (2 A64 words) and executes them through the
 * same a64_jit_exec_words path the JIT uses (native AArch64 call when available, A64 subset executor otherwise).
 * Returns 1 when the snippet returned 0x1234; *mode_out = VG_A64_MODE_NATIVE / VG_A64_MODE_EMULATED (or -1 on failure). */
int vg_a64_native_selftest(uint32_t *eax_out, int *mode_out, uint64_t *steps_out);

#ifdef __cplusplus
}
#endif
#endif
