/* 0x40-0x9F */
case 0x40: case 0x41: case 0x42: case 0x43: case 0x44: case 0x45: case 0x46: case 0x47: {
    int bits = osz(d, 32); int r = op & 7;
    set_r(c, r, bits, alu_inc(c, get_r(c, r, bits), bits)); break; }
case 0x48: case 0x49: case 0x4A: case 0x4B: case 0x4C: case 0x4D: case 0x4E: case 0x4F: {
    int bits = osz(d, 32); int r = op & 7;
    set_r(c, r, bits, alu_dec(c, get_r(c, r, bits), bits)); break; }
case 0x50: case 0x51: case 0x52: case 0x53: case 0x54: case 0x55: case 0x56: case 0x57: {
    int bits = osz(d, 32); int r = op & 7;
    if (bits == 16) push16(c, (uint16_t)get_r(c, r, 16)); else push32(c, c->r[r]);
    break; }
case 0x58: case 0x59: case 0x5A: case 0x5B: case 0x5C: case 0x5D: case 0x5E: case 0x5F: {
    int bits = osz(d, 32); int r = op & 7;
    if (bits == 16) set_r(c, r, 16, pop16(c)); else c->r[r] = pop32(c);
    break; }
case 0x60: { /* PUSHA/PUSHAD */
    uint32_t sp = c->r[REG_ESP];
    if (d->opsize == 16) { uint16_t s = (uint16_t)sp; for (int i = 0; i < 8; i++) { push16(c, (uint16_t)(i == 4 ? s : c->r[i])); } }
    else { for (int i = 0; i < 8; i++) push32(c, i == 4 ? sp : c->r[i]); }
    break; }
case 0x61: { /* POPA/POPAD */
    if (d->opsize == 16) { for (int i = 7; i >= 0; i--) { uint16_t v = pop16(c); if (i != 4) set_r(c, i, 16, v); } }
    else { for (int i = 7; i >= 0; i--) { uint32_t v = pop32(c); if (i != 4) c->r[i] = v; } }
    break; }
case 0x62: exec_fault_unsup(c, d, "BOUND unsupported"); return -1;
case 0x63: exec_fault_unsup(c, d, "ARPL unsupported"); return -1;
case 0x68: { int bits = osz(d, 32); uint32_t v = (uint32_t)fetch_imm(d, bits); if (bits == 16) push16(c, (uint16_t)v); else push32(c, v); break; }
case 0x6A: { int32_t v = (int32_t)(int8_t)fetch8(d); if (d->opsize == 16) push16(c, (uint16_t)v); else push32(c, (uint32_t)v); break; }
case 0x69: case 0x6B: {
    int bits = osz(d, 32); decode_modrm(d, &m);
    uint32_t src = get_rm(d, &m, bits);
    int64_t imm = (op == 0x6B) ? (int32_t)(int8_t)fetch8(d) : fetch_imm(d, bits);
    int64_t a = (bits == 16) ? (int16_t)src : (int32_t)src;
    int64_t prod = a * imm;
    set_r(c, m.reg, bits, (uint32_t)prod);
    int trunc = (bits == 16) ? (int64_t)(int16_t)prod : (int64_t)(int32_t)prod;
    if (prod != trunc) c->eflags |= (CF_BIT | OF_BIT); else c->eflags &= ~(CF_BIT | OF_BIT);
    break; }
case 0x70: case 0x71: case 0x72: case 0x73: case 0x74: case 0x75: case 0x76: case 0x77:
case 0x78: case 0x79: case 0x7A: case 0x7B: case 0x7C: case 0x7D: case 0x7E: case 0x7F: {
    int32_t rel = (int32_t)(int8_t)fetch8(d);
    if (cc_true(c, op & 0xf)) d->eip = (uint32_t)(d->eip + rel);
    break; }
case 0x80: case 0x82: { decode_modrm(d, &m); uint32_t a = get_rm(d, &m, 8), b = fetch8(d); uint32_t r = alu_op(c, m.reg, a, b, 8); if (m.reg != 7) set_rm(d, &m, 8, r); break; }
case 0x81: { int bits = osz(d, 32); decode_modrm(d, &m); uint32_t a = get_rm(d, &m, bits), b = (uint32_t)fetch_imm(d, bits); uint32_t r = alu_op(c, m.reg, a, b, bits); if (m.reg != 7) set_rm(d, &m, bits, r); break; }
case 0x83: { int bits = osz(d, 32); decode_modrm(d, &m); uint32_t a = get_rm(d, &m, bits), b = (uint32_t)(int32_t)(int8_t)fetch8(d); uint32_t r = alu_op(c, m.reg, a, b, bits); if (m.reg != 7) set_rm(d, &m, bits, r); break; }
case 0x84: { decode_modrm(d, &m); uint32_t a = get_rm(d, &m, 8), b = get_r8(c, m.reg); alu_logic(c, a & b, 8); break; }
case 0x85: { int bits = osz(d, 32); decode_modrm(d, &m); uint32_t a = get_rm(d, &m, bits), b = get_r(c, m.reg, bits); alu_logic(c, a & b, bits); break; }
case 0x86: { decode_modrm(d, &m); uint32_t a = get_rm(d, &m, 8), b = get_r8(c, m.reg); set_rm(d, &m, 8, b); set_r8(c, m.reg, a); break; }
case 0x87: { int bits = osz(d, 32); decode_modrm(d, &m); uint32_t a = get_rm(d, &m, bits), b = get_r(c, m.reg, bits); set_rm(d, &m, bits, b); set_r(c, m.reg, bits, a); break; }
case 0x88: { decode_modrm(d, &m); set_rm(d, &m, 8, get_r8(c, m.reg)); break; }
case 0x89: { int bits = osz(d, 32); decode_modrm(d, &m); set_rm(d, &m, bits, get_r(c, m.reg, bits)); break; }
case 0x8A: { decode_modrm(d, &m); set_r8(c, m.reg, get_rm(d, &m, 8)); break; }
case 0x8B: { int bits = osz(d, 32); decode_modrm(d, &m); set_r(c, m.reg, bits, get_rm(d, &m, bits)); break; }
case 0x8C: { decode_modrm(d, &m); uint32_t sel = 0x1b; if (m.reg == 4) sel = 0x3b; else if (m.reg == 5) sel = 0x23; else if (m.reg == 0) sel = 0x23; else if (m.reg == 3) sel = 0x2b;
    if (m.is_mem) wr16(c, m.addr, (uint16_t)sel); else set_r(c, m.rm, 16, sel); break; }
case 0x8D: { decode_modrm(d, &m); if (!m.is_mem) { exec_fault_unsup(c, d, "LEA with register operand"); return -1; } set_r(c, m.reg, osz(d, 32), m.addr); break; }
case 0x8E: { decode_modrm(d, &m); uint32_t sel = get_rm(d, &m, 16); if (m.reg == 4 || m.reg == 5) { /* loading FS/GS: real selector limits; we keep bases */ } break; }
case 0x8F: { int bits = osz(d, 32); decode_modrm(d, &m); if (m.reg != 0) { exec_fault_unsup(c, d, "0x8F /reg!=0"); return -1; }
    uint32_t v = (bits == 16) ? pop16(c) : pop32(c); set_rm(d, &m, bits, v); break; }
case 0x90: break;
case 0x91: case 0x92: case 0x93: case 0x94: case 0x95: case 0x96: case 0x97: {
    int bits = osz(d, 32); int r = op - 0x90; uint32_t a = get_r(c, 0, bits), b = get_r(c, r, bits); set_r(c, 0, bits, b); set_r(c, r, bits, a); break; }
case 0x98: { if (d->opsize == 16) set_r(c, 0, 16, (uint32_t)(int32_t)(int16_t)(c->r[0] & 0xffff)); else c->r[0] = (uint32_t)(int32_t)(int16_t)(c->r[0] & 0xffff); break; }
case 0x99: { if (d->opsize == 16) c->r[2] = (c->r[2] & 0xffff0000u) | ((c->r[0] & 0x8000u) ? 0xffffu : 0u); else c->r[2] = (c->r[0] & 0x80000000u) ? 0xffffffffu : 0u; break; }
case 0x9A: exec_fault_unsup(c, d, "far CALL unsupported"); return -1;
case 0x9B: break; /* WAIT */
case 0x9C: { uint32_t f = c->eflags | 2u; if (d->opsize == 16) push16(c, (uint16_t)f); else push32(c, f); break; }
case 0x9D: { if (d->opsize == 16) c->eflags = (c->eflags & 0xffff0000u) | pop16(c); else c->eflags = pop32(c); c->eflags |= 2u; break; }
case 0x9E: { uint32_t ah = (c->r[0] >> 8) & 0xff; c->eflags = (c->eflags & ~0xD5u) | (ah & 0xD5u); break; }
case 0x9F: { uint32_t ah = 0x02u | (c->eflags & 0xD5u); c->r[0] = (c->r[0] & 0xffff00ffu) | (ah << 8); break; }
