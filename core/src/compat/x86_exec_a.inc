/* 0x00-0x3F: ALU groups */
case 0x00: case 0x08: case 0x10: case 0x18: case 0x20: case 0x28: case 0x30: case 0x38: {
    int bits = osz(d, 8); decode_modrm(d, &m);
    uint32_t a = get_rm(d, &m, bits), b = get_r(c, m.reg, bits);
    uint32_t r = alu_op(c, op >> 3, a, b, bits);
    if ((op >> 3) != 7) set_rm(d, &m, bits, r);
    break; }
case 0x01: case 0x09: case 0x11: case 0x19: case 0x21: case 0x29: case 0x31: case 0x39: {
    int bits = osz(d, 32); decode_modrm(d, &m);
    uint32_t a = get_rm(d, &m, bits), b = get_r(c, m.reg, bits);
    uint32_t r = alu_op(c, op >> 3, a, b, bits);
    if ((op >> 3) != 7) set_rm(d, &m, bits, r);
    break; }
case 0x02: case 0x0A: case 0x12: case 0x1A: case 0x22: case 0x2A: case 0x32: case 0x3A: {
    int bits = osz(d, 8); decode_modrm(d, &m);
    uint32_t a = get_r(c, m.reg, bits), b = get_rm(d, &m, bits);
    uint32_t r = alu_op(c, op >> 3, a, b, bits);
    if ((op >> 3) != 7) set_r(c, m.reg, bits, r);
    break; }
case 0x03: case 0x0B: case 0x13: case 0x1B: case 0x23: case 0x2B: case 0x33: case 0x3B: {
    int bits = osz(d, 32); decode_modrm(d, &m);
    uint32_t a = get_r(c, m.reg, bits), b = get_rm(d, &m, bits);
    uint32_t r = alu_op(c, op >> 3, a, b, bits);
    if ((op >> 3) != 7) set_r(c, m.reg, bits, r);
    break; }
case 0x04: case 0x0C: case 0x14: case 0x1C: case 0x24: case 0x2C: case 0x34: case 0x3C: {
    uint32_t a = get_r(c, 0, 8), b = (uint32_t)fetch8(d);
    uint32_t r = alu_op(c, op >> 3, a, b, 8);
    if ((op >> 3) != 7) set_r(c, 0, 8, r);
    break; }
case 0x05: case 0x0D: case 0x15: case 0x1D: case 0x25: case 0x2D: case 0x35: case 0x3D: {
    int bits = osz(d, 32);
    uint32_t a = get_r(c, 0, bits), b = (uint32_t)fetch_imm(d, bits);
    uint32_t r = alu_op(c, op >> 3, a, b, bits);
    if ((op >> 3) != 7) set_r(c, 0, bits, r);
    break; }
case 0x06: push16(c, get_r(c, 1, 16)); break;      /* PUSH ES */
case 0x07: set_r(c, 1, 16, pop16(c)); break;       /* POP ES */
case 0x0E: push16(c, get_r(c, 1, 16)); break;      /* PUSH CS */
case 0x0F: { /* two-byte escape */
    uint8_t op2 = fetch8(d);
    if (d->fault) return -1;
    return exec_opcode0f(d, op2);
}
case 0x16: push16(c, get_r(c, 2, 16)); break;      /* PUSH SS */
case 0x17: set_r(c, 2, 16, pop16(c)); break;       /* POP SS */
case 0x1E: push16(c, get_r(c, 2, 16)); break;      /* PUSH DS */
case 0x1F: set_r(c, 2, 16, pop16(c)); break;       /* POP DS */
case 0x27: { /* DAA */
    uint32_t al = get_r(c, 0, 8); uint32_t old_al = al; int cf = (c->eflags & CF_BIT) != 0;
    if ((al & 0xf) > 9 || (c->eflags & AF_BIT)) { al += 6; c->eflags |= AF_BIT; } else c->eflags &= ~AF_BIT;
    if (old_al > 0x99 || cf) { al += 0x60; c->eflags |= CF_BIT; } else c->eflags &= ~CF_BIT;
    set_r(c, 0, 8, al); flags_zsp(c, al & 0xff, 8); break; }
case 0x2F: { /* DAS */
    uint32_t al = get_r(c, 0, 8); uint32_t old_al = al; int cf = (c->eflags & CF_BIT) != 0;
    if ((al & 0xf) > 9 || (c->eflags & AF_BIT)) { al -= 6; c->eflags |= AF_BIT; } else c->eflags &= ~AF_BIT;
    if (old_al > 0x99 || cf) { al -= 0x60; c->eflags |= CF_BIT; } else c->eflags &= ~CF_BIT;
    set_r(c, 0, 8, al); flags_zsp(c, al & 0xff, 8); break; }
case 0x37: { /* AAA */
    uint32_t ax = get_r(c, 0, 16);
    if ((ax & 0xf) > 9 || (c->eflags & AF_BIT)) { ax += 0x106; c->eflags |= AF_BIT | CF_BIT; } else c->eflags &= ~(AF_BIT | CF_BIT);
    ax &= 0xff0f; set_r(c, 0, 16, ax); break; }
case 0x3F: { /* AAS */
    uint32_t ax = get_r(c, 0, 16);
    if ((ax & 0xf) > 9 || (c->eflags & AF_BIT)) { ax -= 6; ax &= 0xff; set_r(c, 4, 8, get_r(c, 4, 8) - 1); c->eflags |= AF_BIT | CF_BIT; } else c->eflags &= ~(AF_BIT | CF_BIT);
    ax &= 0xff0f; set_r(c, 0, 16, ax); break; }
