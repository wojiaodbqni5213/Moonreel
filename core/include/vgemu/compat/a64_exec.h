/* a64_exec.h — AArch64 subset executor for the x86→ARM64 JIT backend (C2 execution path).
 * Executes exactly the instruction forms emitted by a64_compile_ir() so the compiled code can be
 * verified end-to-end on any host (and as a fallback where native AArch64 execution is unavailable).
 * Original project code (compat-runtime-dev, R10). No third-party code.
 */
#ifndef VG_A64_EXEC_H
#define VG_A64_EXEC_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef struct A64ExecResult {
    int rc;              /* 0 = returned via RET sentinel, -1 bad instruction, -2 memory fault,
                            -3 step budget exhausted, -4 bad return target, -5 bad arguments */
    uint64_t steps;      /* A64 instructions executed */
    uint32_t x0;         /* W0 at return (guest eax) */
    uint32_t nzcv;
    uint32_t bad_pc;     /* word index of offending instruction (when rc < 0) */
    uint32_t bad_insn;
} A64ExecResult;

/* R12: guest memory descriptor for JIT blocks with memory operands. `base` is the host pointer of the flat
 * 4 GiB guest address space (guest VA v -> base[v]); `committed` is the 1-bit-per-4KiB-page committed bitmap
 * and `prot` the per-page protection byte (bit0 read, bit1 write, bit2 exec — same as X86_PROT_*). */
typedef struct A64GuestMem {
    uint8_t *base;
    const uint8_t *committed;
    const uint8_t *prot;
    uint32_t pages;
} A64GuestMem;

/* Execute words[0..nwords) with x0 pointing at a simulated 8-entry guest register file (uint32_t gpr[8]).
 * Entry x0 = ctx base, context loads/stores map to gpr[]; x30 = RET sentinel; SP = private host stack.
 * R12: entry x1 = guest base register (0 when `gm` is NULL; otherwise the mapped guest region starts at
 * A64_GUEST_BASE and every guest load/store is range- and permission-checked against gm).
 * Returns 0 on success (out->rc also 0); negative on failure (out->rc carries the detail when out != NULL). */
#define A64_GUEST_BASE 0x40000000ull
int a64_exec_run(const uint32_t *words, int nwords, uint32_t gpr[8], uint64_t max_steps, A64ExecResult *out);
int a64_exec_run_mem(const uint32_t *words, int nwords, uint32_t gpr[8], const A64GuestMem *gm, uint64_t max_steps, A64ExecResult *out);

/* 1 when the process is compiled for AArch64 (native execution path compiled in), else 0. */
int a64_exec_native_available(void);
/* Human-readable host tag for probe logs: "arm64" or "x86_64"/"other". */
const char *a64_host_arch_name(void);
const char *a64_exec_rc_name(int rc);
const char *a64_exec_last_fault_op(void); /* diagnostic text for the last rc<0, may be NULL */

#ifdef __cplusplus
}
#endif
#endif
