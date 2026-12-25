/* x86_exec.inc — main opcode switch (included by x86_cpu.c) */
static int exec_opcode0f(Dec *d, uint8_t op2);
static int sse_exec(Dec *d, uint8_t op2);

static int exec_opcode(Dec *d, uint8_t op) {
    X86Cpu *c = d->c;
    ModRM m;
    switch (op) {
#include "x86_exec_a.inc"
#include "x86_exec_b.inc"
#include "x86_exec_c.inc"
    default:
        exec_fault_unsup(c, d, "unsupported opcode");
        return -1;
    }
    return 0;
}
#include "x86_exec_0f.inc"
