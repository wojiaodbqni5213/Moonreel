/* 0xA0-0xFF */
case 0xA0: { uint32_t a = fetch32(d) + (d->seg == 1 ? c->seg_fs : d->seg == 2 ? c->seg_gs : 0); set_r(c, 0, 8, rd8(c, a)); break; }
case 0xA1: { uint32_t a = fetch32(d) + (d->seg == 1 ? c->seg_fs : d->seg == 2 ? c->seg_gs : 0); int bits = osz(d, 32); set_r(c, 0, bits, (bits == 16) ? rd16(c, a) : rd32(c, a)); break; }
case 0xA2: { uint32_t a = fetch32(d) + (d->seg == 1 ? c->seg_fs : d->seg == 2 ? c->seg_gs : 0); wr8(c, a, (uint8_t)get_r(c, 0, 8)); break; }
case 0xA3: { uint32_t a = fetch32(d) + (d->seg == 1 ? c->seg_fs : d->seg == 2 ? c->seg_gs : 0); int bits = osz(d, 32); if (bits == 16) wr16(c, a, (uint16_t)c->r[0]); else wr32(c, a, c->r[0]); break; }
case 0xA4: case 0xA5: { /* MOVS */
    int bits = (op == 0xA4) ? 8 : osz(d, 32); int32_t step = (bits / 8) * ((c->eflags & DF_BIT) ? -1 : 1);
    uint32_t cnt = d->rep ? c->r[REG_ECX] : 1;
    while (cnt > 0) {
        if (bits == 8) wr8(c, c->r[REG_EDI], rd8(c, c->r[REG_ESI]));
        else if (bits == 16) wr16(c, c->r[REG_EDI], rd16(c, c->r[REG_ESI]));
        else wr32(c, c->r[REG_EDI], rd32(c, c->r[REG_ESI]));
        c->r[REG_ESI] += step; c->r[REG_EDI] += step; if (d->fault || c->fault_kind) break;
        if (!d->rep) break; cnt--; if (d->rep == 0xF3) c->r[REG_ECX] = cnt; }
    break; }
case 0xA6: case 0xA7: { /* CMPS */
    int bits = (op == 0xA6) ? 8 : osz(d, 32); int32_t step = (bits / 8) * ((c->eflags & DF_BIT) ? -1 : 1);
    for (;;) {
        uint32_t a = (bits == 8) ? rd8(c, c->r[REG_ESI]) : (bits == 16) ? rd16(c, c->r[REG_ESI]) : rd32(c, c->r[REG_ESI]);
        uint32_t b = (bits == 8) ? rd8(c, c->r[REG_EDI]) : (bits == 16) ? rd16(c, c->r[REG_EDI]) : rd32(c, c->r[REG_EDI]);
        alu_sub(c, a, b, 0, bits);
        c->r[REG_ESI] += step; c->r[REG_EDI] += step;
        if (d->fault || c->fault_kind) break;
        if (!d->rep) break;
        c->r[REG_ECX]--; if (c->r[REG_ECX] == 0) break;
        if (d->rep == 0xF3 && !(c->eflags & ZF_BIT)) break;
        if (d->rep == 0xF2 && (c->eflags & ZF_BIT)) break;
    }
    break; }
case 0xA8: { uint32_t r = get_r(c, 0, 8) & fetch8(d); alu_logic(c, r, 8); break; }
case 0xA9: { int bits = osz(d, 32); uint32_t r = get_r(c, 0, bits) & (uint32_t)fetch_imm(d, bits); alu_logic(c, r, bits); break; }
case 0xAA: case 0xAB: { /* STOS */
    int bits = (op == 0xAA) ? 8 : osz(d, 32); int32_t step = (bits / 8) * ((c->eflags & DF_BIT) ? -1 : 1);
    uint32_t cnt = d->rep ? c->r[REG_ECX] : 1; uint32_t v = get_r(c, 0, bits);
    while (cnt > 0) {
        if (bits == 8) wr8(c, c->r[REG_EDI], (uint8_t)v); else if (bits == 16) wr16(c, c->r[REG_EDI], (uint16_t)v); else wr32(c, c->r[REG_EDI], v);
        c->r[REG_EDI] += step; if (d->fault || c->fault_kind) break;
        if (!d->rep) break; cnt--; c->r[REG_ECX] = cnt; }
    break; }
case 0xAC: case 0xAD: { /* LODS */
    int bits = (op == 0xAC) ? 8 : osz(d, 32); int32_t step = (bits / 8) * ((c->eflags & DF_BIT) ? -1 : 1);
    uint32_t cnt = d->rep ? c->r[REG_ECX] : 1;
    while (cnt > 0) {
        uint32_t v = (bits == 8) ? rd8(c, c->r[REG_ESI]) : (bits == 16) ? rd16(c, c->r[REG_ESI]) : rd32(c, c->r[REG_ESI]);
        set_r(c, 0, bits, v); c->r[REG_ESI] += step; if (d->fault || c->fault_kind) break;
        if (!d->rep) break; cnt--; c->r[REG_ECX] = cnt; }
    break; }
case 0xAE: case 0xAF: { /* SCAS */
    int bits = (op == 0xAE) ? 8 : osz(d, 32); int32_t step = (bits / 8) * ((c->eflags & DF_BIT) ? -1 : 1);
    uint32_t acc = get_r(c, 0, bits);
    for (;;) {
        uint32_t v = (bits == 8) ? rd8(c, c->r[REG_EDI]) : (bits == 16) ? rd16(c, c->r[REG_EDI]) : rd32(c, c->r[REG_EDI]);
        alu_sub(c, acc, v, 0, bits); c->r[REG_EDI] += step;
        if (d->fault || c->fault_kind) break;
        if (!d->rep) break;
        c->r[REG_ECX]--; if (c->r[REG_ECX] == 0) break;
        if (d->rep == 0xF3 && !(c->eflags & ZF_BIT)) break;
        if (d->rep == 0xF2 && (c->eflags & ZF_BIT)) break; }
    break; }
case 0xB0: case 0xB1: case 0xB2: case 0xB3: case 0xB4: case 0xB5: case 0xB6: case 0xB7:
    set_r8(c, op & 7, fetch8(d)); break;
case 0xB8: case 0xB9: case 0xBA: case 0xBB: case 0xBC: case 0xBD: case 0xBE: case 0xBF: {
    int bits = osz(d, 32); set_r(c, op & 7, bits, (uint32_t)fetch_imm(d, bits)); break; }
case 0xC0: case 0xC1: { int bits = op == 0xC0 ? 8 : osz(d, 32); decode_modrm(d, &m); uint32_t a = get_rm(d, &m, bits); uint32_t cnt = fetch8(d); int cf, of; uint32_t r = shift_op(c, m.reg, a, cnt, bits, &cf, &of); set_cf(c, cf); if (of) c->eflags |= OF_BIT; else c->eflags &= ~OF_BIT; if (cnt) flags_zsp(c, r, bits); if (m.reg != 6) set_rm(d, &m, bits, r); break; }
case 0xC2: { int bits = osz(d, 32); uint32_t imm = fetch16(d); d->eip = (bits == 16) ? pop16(c) : pop32(c); c->r[REG_ESP] += imm; break; }
case 0xC3: { d->eip = (d->opsize == 16) ? pop16(c) : pop32(c); break; }
case 0xC4: { decode_modrm(d, &m); if (!m.is_mem) { exec_fault_unsup(c, d, "LES reg"); return -1; } uint32_t v = rd32(c, m.addr); set_r(c, m.reg, osz(d, 32), v); break; }
case 0xC5: { decode_modrm(d, &m); if (!m.is_mem) { exec_fault_unsup(c, d, "LDS reg"); return -1; } uint32_t v = rd32(c, m.addr); set_r(c, m.reg, osz(d, 32), v); break; }
case 0xC6: { decode_modrm(d, &m); uint32_t imm = fetch8(d); set_rm(d, &m, 8, imm); break; }
case 0xC7: { int bits = osz(d, 32); decode_modrm(d, &m); uint32_t imm = (uint32_t)fetch_imm(d, bits); set_rm(d, &m, bits, imm); break; }
case 0xC8: { uint32_t sz = fetch16(d); uint8_t lvl = fetch8(d); (void)lvl; push32(c, c->r[REG_EBP]); uint32_t ebp_new = c->r[REG_ESP]; c->r[REG_ESP] -= sz; c->r[REG_EBP] = ebp_new; break; }
case 0xC9: { int bits = osz(d, 32); if (bits == 16) { c->r[REG_ESP] = c->r[REG_EBP] & 0xffff; set_r(c, REG_EBP, 16, pop16(c)); } else { c->r[REG_ESP] = c->r[REG_EBP]; c->r[REG_EBP] = pop32(c); } break; }
case 0xCA: case 0xCB: exec_fault_unsup(c, d, "far RET unsupported"); return -1;
case 0xCC: c->fault_kind = X86_FAULT_BREAKPOINT; c->fault_addr = c->eip; c->fault_eip = c->eip; return -1;
case 0xCD: { uint8_t vec = fetch8(d); if (vec == 0x2E || vec == 0x2F) { /* Windows syscall stubs: not supported */ exec_fault_unsup(c, d, "int 2e/2f syscall unsupported"); return -1; } if (vec == 0x29) { /* fast fail */ c->fault_kind = X86_FAULT_PRIV; return -1; } c->fault_kind = X86_FAULT_BREAKPOINT; d->eip = d->start; c->fault_addr = d->start; return -1; }
case 0xCE: if (c->eflags & OF_BIT) { c->fault_kind = X86_FAULT_BREAKPOINT; c->fault_addr = c->eip; return -1; } break;
case 0xCF: exec_fault_unsup(c, d, "IRET unsupported"); return -1;
case 0xD0: case 0xD1: case 0xD2: case 0xD3: { int bits = (op == 0xD0 || op == 0xD2) ? 8 : osz(d, 32); decode_modrm(d, &m); uint32_t a = get_rm(d, &m, bits); uint32_t cnt = (op == 0xD0 || op == 0xD1) ? 1u : (c->r[REG_ECX] & 0xff); int cf, of; uint32_t r = shift_op(c, m.reg, a, cnt, bits, &cf, &of); set_cf(c, cf); if (((cnt & 0x1f) == 1) && of) c->eflags |= OF_BIT; else if ((cnt & 0x1f) == 1) c->eflags &= ~OF_BIT; if (cnt & 0x1f) flags_zsp(c, r, bits); if (m.reg != 6) set_rm(d, &m, bits, r); break; }
case 0xD4: { uint8_t base = fetch8(d); if (base == 0) { c->fault_kind = X86_FAULT_DIV0; return -1; } uint32_t al = get_r(c, 0, 8); uint32_t ah = al / base; al %= base; set_r(c, 4, 8, ah); set_r(c, 0, 8, al); flags_zsp(c, al, 8); break; }
case 0xD5: { uint8_t base = fetch8(d); uint32_t al = get_r(c, 0, 8), ah = get_r(c, 4, 8); al = (al + ah * base) & 0xff; set_r(c, 0, 8, al); set_r(c, 4, 8, 0); flags_zsp(c, al, 8); break; }
case 0xD6: { uint32_t al = (c->eflags & CF_BIT) ? 0xff : 0; set_r(c, 0, 8, al); break; }
case 0xD7: { uint32_t al = get_r(c, 0, 8); set_r(c, 0, 8, rd8(c, c->r[REG_EBX] + al)); break; }
case 0xD8: case 0xD9: case 0xDA: case 0xDB: case 0xDC: case 0xDD: case 0xDE: case 0xDF:
    return x87_exec(d, op);
case 0xE0: { int32_t rel = (int32_t)(int8_t)fetch8(d); c->r[REG_ECX]--; if (c->r[REG_ECX] != 0 && !(c->eflags & ZF_BIT)) d->eip = (uint32_t)(d->eip + rel); break; }
case 0xE1: { int32_t rel = (int32_t)(int8_t)fetch8(d); c->r[REG_ECX]--; if (c->r[REG_ECX] != 0 && (c->eflags & ZF_BIT)) d->eip = (uint32_t)(d->eip + rel); break; }
case 0xE2: { int32_t rel = (int32_t)(int8_t)fetch8(d); c->r[REG_ECX]--; if (c->r[REG_ECX] != 0) d->eip = (uint32_t)(d->eip + rel); break; }
case 0xE3: { int32_t rel = (int32_t)(int8_t)fetch8(d); if (c->r[REG_ECX] == 0) d->eip = (uint32_t)(d->eip + rel); break; }
case 0xE4: case 0xE5: case 0xEC: case 0xED: { if (op == 0xE4 || op == 0xEC) fetch8(d); else if (op == 0xE5) fetch8(d); set_r(c, 0, (op == 0xE4 || op == 0xEC) ? 8 : osz(d, 32), 0xffffffffu); break; }
case 0xE6: case 0xE7: case 0xEE: case 0xEF: { if (op == 0xE6 || op == 0xEE) fetch8(d); else if (op == 0xE7) fetch8(d); break; }
case 0xE8: { int32_t rel = fetch_imm(d, 32); push32(c, d->eip); d->eip = (uint32_t)(d->eip + rel); break; }
case 0xE9: { int32_t rel = fetch_imm(d, 32); d->eip = (uint32_t)(d->eip + rel); break; }
case 0xEA: exec_fault_unsup(c, d, "far JMP unsupported"); return -1;
case 0xEB: { int32_t rel = (int32_t)(int8_t)fetch8(d); d->eip = (uint32_t)(d->eip + rel); break; }
case 0xF1: c->fault_kind = X86_FAULT_BREAKPOINT; c->eip = d->eip - 1; return -1;
case 0xF4: return -1; /* HLT treated like privileged stop (unsupported) */
case 0xF5: c->eflags ^= CF_BIT; break;
case 0xF6: case 0xF7: {
    int bits = (op == 0xF6) ? 8 : osz(d, 32); decode_modrm(d, &m);
    uint32_t a = get_rm(d, &m, bits); int ovf = 0;
    switch (m.reg) {
    case 0: case 1: { uint32_t imm = (bits == 8) ? fetch8(d) : (uint32_t)fetch_imm(d, bits); alu_logic(c, a & imm, bits); break; }
    case 2: set_rm(d, &m, bits, ~a & mask_bits(bits)); break;
    case 3: { uint32_t r = alu_sub(c, 0, a, 0, bits); set_cf(c, (a & mask_bits(bits)) != 0); set_rm(d, &m, bits, r); break; }
    default: group3_muldiv(c, m.reg, a, bits, &ovf); if (m.reg == 4 || m.reg == 5) { if (ovf) c->eflags |= (CF_BIT | OF_BIT); else c->eflags &= ~(CF_BIT | OF_BIT); } break;
    }
    break; }
case 0xF8: c->eflags &= ~CF_BIT; break;
case 0xF9: c->eflags |= CF_BIT; break;
case 0xFA: c->eflags &= ~0x200u; break;
case 0xFB: c->eflags |= 0x200u; break;
case 0xFC: c->eflags &= ~DF_BIT; break;
case 0xFD: c->eflags |= DF_BIT; break;
case 0xFE: { decode_modrm(d, &m); uint32_t a = get_rm(d, &m, 8); if (m.reg == 0) set_rm(d, &m, 8, alu_inc(c, a, 8)); else if (m.reg == 1) set_rm(d, &m, 8, alu_dec(c, a, 8)); else { exec_fault_unsup(c, d, "0xFE /reg"); return -1; } break; }
case 0xFF: {
    int bits = osz(d, 32); decode_modrm(d, &m);
    switch (m.reg) {
    case 0: { uint32_t a = get_rm(d, &m, bits); set_rm(d, &m, bits, alu_inc(c, a, bits)); break; }
    case 1: { uint32_t a = get_rm(d, &m, bits); set_rm(d, &m, bits, alu_dec(c, a, bits)); break; }
    case 2: { uint32_t tgt = get_rm32(d, &m); push32(c, d->eip); d->eip = tgt; break; }
    case 4: { uint32_t tgt = get_rm32(d, &m); d->eip = tgt; break; }
    case 6: { uint32_t v = get_rm(d, &m, bits); if (bits == 16) push16(c, (uint16_t)v); else push32(c, v); break; }
    default: exec_fault_unsup(c, d, "0xFF /reg unsupported (far call/jmp)"); return -1;
    }
    break; }
