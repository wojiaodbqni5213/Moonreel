/* x86_exec_0f.inc — 0F-prefixed opcodes (included by x86_exec.inc after prototype) */
static int exec_opcode0f(Dec *d, uint8_t op2) {
    X86Cpu *c = d->c;
    ModRM m;
    switch (op2) {
#include "x86_exec_0f_cases.inc"
    default:
        exec_fault_unsup(c, d, "unsupported 0F opcode");
        return -1;
    }
    return 0;
}
