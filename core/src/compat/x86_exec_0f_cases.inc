/* 0F 00-7F, 80-FF (non-SSE; SSE handled in x86_sse.inc) */
case 0x00: { decode_modrm(d, &m); if (m.reg == 4 || m.reg == 5) { exec_fault_unsup(c, d, "0F00 /4 /5"); return -1; } break; }
case 0x01: { decode_modrm(d, &m);
    if (m.is_mem && (m.reg == 0 || m.reg == 1)) { wr16(c, m.addr, 0xffff); wr32(c, m.addr + 2, 0); }
    else if (m.reg == 4) { if (m.is_mem) wr16(c, m.addr, 0x1f80); else set_r(c, m.rm, osz(d, 32), 0x1f80); }
    else if (m.reg == 6 || m.reg == 7) { /* LMSW/INVLPG: ignore */ }
    else if (m.reg >= 2 && m.reg <= 3) { /* LGDT/LIDT: accept and ignore */ }
    else if (m.reg == 5) { /* ISSTOR: ignore */ }
    break; }
case 0x02: case 0x03: { decode_modrm(d, &m); set_rm(d, &m, osz(d, 32), 0); break; } /* LAR/LSL -> invalid */
case 0x05: exec_fault_unsup(c, d, "SYSCALL unsupported"); return -1;
case 0x06: break; /* CLTS */
case 0x07: exec_fault_unsup(c, d, "SYSRET unsupported"); return -1;
case 0x08: break; /* INVD */
case 0x09: break; /* WBINVD */
case 0x0B: c->fault_kind = X86_FAULT_INVALID_OP; c->fault_addr = d->start; c->eip = d->start; return -1;
case 0x0D: { decode_modrm(d, &m); break; } /* PREFETCHW etc */
case 0x18: case 0x19: case 0x1A: case 0x1B: case 0x1C: case 0x1D: case 0x1E: { decode_modrm(d, &m); break; } /* hints */
case 0x1F: { decode_modrm(d, &m); break; } /* multi-byte NOP */
case 0x20: case 0x21: case 0x22: case 0x23: { decode_modrm(d, &m); set_r(c, m.rm, 32, 0); break; } /* MOV CR/DR: return 0 */
case 0x30: case 0x32: exec_fault_unsup(c, d, "WRMSR/RDMSR unsupported"); return -1;
case 0x31: { uint64_t tsc = c->insns * 3 + 0x12345678ull; c->r[0] = (uint32_t)tsc; c->r[2] = (uint32_t)(tsc >> 32); break; } /* RDTSC */
case 0x40: case 0x41: case 0x42: case 0x43: case 0x44: case 0x45: case 0x46: case 0x47:
case 0x48: case 0x49: case 0x4A: case 0x4B: case 0x4C: case 0x4D: case 0x4E: case 0x4F: {
    int bits = osz(d, 32); decode_modrm(d, &m);
    if (cc_true(c, op2 & 0xf)) set_r(c, m.reg, bits, get_rm(d, &m, bits));
    break; }
case 0x77: break; /* EMMS */
case 0x80: case 0x81: case 0x82: case 0x83: case 0x84: case 0x85: case 0x86: case 0x87:
case 0x88: case 0x89: case 0x8A: case 0x8B: case 0x8C: case 0x8D: case 0x8E: case 0x8F: {
    int32_t rel = fetch_imm(d, 32);
    if (cc_true(c, op2 & 0xf)) d->eip = (uint32_t)(d->eip + rel);
    break; }
case 0x90: case 0x91: case 0x92: case 0x93: case 0x94: case 0x95: case 0x96: case 0x97:
case 0x98: case 0x99: case 0x9A: case 0x9B: case 0x9C: case 0x9D: case 0x9E: case 0x9F: {
    decode_modrm(d, &m); set_rm(d, &m, 8, cc_true(c, op2 & 0xf) ? 1u : 0u); break; }
case 0xA0: push16(c, 0); break;
case 0xA1: set_r(c, 1, 16, pop16(c)); break;
case 0xA2: { /* CPUID */
    uint32_t leaf = c->r[0], sub = c->r[1]; (void)sub;
    uint32_t a = 0, b = 0, cc = 0, dd = 0;
    if (leaf == 0) { a = 1; b = 0x756e6547u; dd = 0x49656e69u; cc = 0x6c65746eu; } /* GenuineIntel */
    else if (leaf == 1) { a = 0x000006F6u; b = 0x00000800u; cc = 0x00000001u; dd = 0x078BFBFFu; }
    else if (leaf == 0x80000000u) { a = 0x80000008u; b = 0; cc = 0; dd = 0; }
    else if (leaf == 0x80000001u) { a = 0; b = 0; cc = 1; dd = 0x20100000u; }
    else if (leaf == 0x80000002u) { a = 0x756d6947u; b = 0x5320656eu; cc = 0x654c464fu; dd = 0x61776172u; }
    else if (leaf == 0x80000003u) { a = 0x76695420u; b = 0x4c206025u; cc = 0x6d6c6c61u; dd = 0x61727469u; }
    else if (leaf == 0x80000004u) { a = 0x20202075u; b = 0; cc = 0; dd = 0; }
    c->r[0] = a; c->r[3] = b; c->r[1] = cc; c->r[2] = dd; break; }
case 0xA3: { int bits = osz(d, 32); decode_modrm(d, &m); uint32_t v = get_rm(d, &m, bits), bit = get_r(c, m.reg, bits) % bits; set_cf(c, (v >> bit) & 1); break; }
case 0xA4: case 0xA5: { int bits = osz(d, 32); decode_modrm(d, &m); uint32_t dst = get_rm(d, &m, bits); uint32_t cnt = (op2 == 0xA4) ? fetch8(d) : (c->r[REG_ECX] & 0x1f); uint32_t src = get_r(c, m.reg, bits); uint32_t r = dst;
    if (bits == 32) { cnt &= 31; if (cnt) { r = (cnt >= 32) ? 0 : ((dst << cnt) | (src >> (32 - cnt))); set_cf(c, (dst >> (32 - cnt)) & 1); if (cnt == 1) { if (((r >> 31) ^ (dst >> 31)) & 1) c->eflags |= OF_BIT; else c->eflags &= ~OF_BIT; } } if (cnt) flags_zsp(c, r, 32); }
    else { cnt %= 32; if (cnt) { uint32_t v16 = (dst & 0xffff) | ((src & 0xffff) << 16); r = ((v16 << cnt) >> 16) & 0xffff; set_cf(c, (v16 >> (32 - cnt)) & 1); flags_zsp(c, r, 16); } }
    set_rm(d, &m, bits, r); break; }
case 0xA8: push16(c, 0); break;
case 0xA9: set_r(c, 2, 16, pop16(c)); break;
case 0xAB: { int bits = osz(d, 32); decode_modrm(d, &m); uint32_t v = get_rm(d, &m, bits), bit = get_r(c, m.reg, bits) % bits; set_cf(c, (v >> bit) & 1); set_rm(d, &m, bits, v | (1u << bit)); break; }
case 0xAC: case 0xAD: { int bits = osz(d, 32); decode_modrm(d, &m); uint32_t dst = get_rm(d, &m, bits); uint32_t cnt = (op2 == 0xAC) ? fetch8(d) : (c->r[REG_ECX] & 0x1f); uint32_t src = get_r(c, m.reg, bits); uint32_t r = dst;
    if (bits == 32) { cnt &= 31; if (cnt) { r = (dst >> cnt) | (src << (32 - cnt)); set_cf(c, (dst >> (cnt - 1)) & 1); if (cnt == 1) { if (((r ^ dst) >> 31) & 1) c->eflags |= OF_BIT; else c->eflags &= ~OF_BIT; } } if (cnt) flags_zsp(c, r, 32); }
    else { cnt %= 32; if (cnt) { uint32_t v16 = (dst & 0xffff) | ((src & 0xffff) << 16); r = ((v16 >> cnt)) & 0xffff; set_cf(c, (v16 >> (cnt - 1)) & 1); flags_zsp(c, r, 16); } }
    set_rm(d, &m, bits, r); break; }
case 0xAE: return sse_exec(d, op2);
case 0xAF: { int bits = osz(d, 32); decode_modrm(d, &m); int64_t a = (bits == 16) ? (int16_t)get_r(c, m.reg, 16) : (int32_t)c->r[m.reg]; int64_t b = (bits == 16) ? (int16_t)get_rm(d, &m, 16) : (int32_t)get_rm(d, &m, 32); int64_t p = a * b; set_r(c, m.reg, bits, (uint32_t)p);
    int64_t t = (bits == 16) ? (int64_t)(int16_t)p : (int64_t)(int32_t)p; if (p != t) c->eflags |= (CF_BIT | OF_BIT); else c->eflags &= ~(CF_BIT | OF_BIT); break; }
case 0xB0: { decode_modrm(d, &m); if (m.is_mem) { uint32_t a = rd8(c, m.addr), b = get_r8(c, m.reg); alu_sub(c, a, b, 0, 8); if (a == b) set_rm(d, &m, 8, b); else set_r8(c, m.reg, a); } else { uint32_t a = get_r8(c, m.rm), b = get_r8(c, m.reg); alu_sub(c, a, b, 0, 8); if (a == b) set_r8(c, m.rm, b); else set_r8(c, m.reg, a); } break; }
case 0xB1: { int bits = osz(d, 32); decode_modrm(d, &m); if (m.is_mem) { uint32_t a = get_rm(d, &m, bits), b = get_r(c, m.reg, bits); alu_sub(c, a, b, 0, bits); if (a == b) set_rm(d, &m, bits, b); else set_r(c, m.reg, bits, a); } else { uint32_t a = get_r(c, m.rm, bits), b = get_r(c, m.reg, bits); alu_sub(c, a, b, 0, bits); if (a == b) set_r(c, m.rm, bits, b); else set_r(c, m.reg, bits, a); } break; }
case 0xB2: case 0xB4: case 0xB5: { decode_modrm(d, &m); if (!m.is_mem) { exec_fault_unsup(c, d, "LSS/LFS/LGS reg"); return -1; } set_r(c, m.reg, osz(d, 32), rd32(c, m.addr)); break; }
case 0xB3: { int bits = osz(d, 32); decode_modrm(d, &m); uint32_t v = get_rm(d, &m, bits), bit = get_r(c, m.reg, bits) % bits; uint32_t bv = 1u << bit; set_cf(c, (v >> bit) & 1); set_rm(d, &m, bits, v & ~bv); break; }
case 0xB6: { int bits = osz(d, 32); decode_modrm(d, &m); set_r(c, m.reg, bits, get_rm(d, &m, 8)); break; }
case 0xB7: { int bits = osz(d, 32); decode_modrm(d, &m); set_r(c, m.reg, bits, get_rm(d, &m, 16)); break; }
case 0xBA: { int bits = osz(d, 32); decode_modrm(d, &m); uint8_t imm = fetch8(d); uint32_t v = get_rm(d, &m, bits); uint32_t bit = imm % bits; uint32_t mask = 1u << bit; switch (m.reg) { case 4: set_cf(c, (v >> bit) & 1); break; case 5: set_cf(c, (v >> bit) & 1); set_rm(d, &m, bits, v | mask); break; case 6: set_cf(c, (v >> bit) & 1); set_rm(d, &m, bits, v & ~mask); break; case 7: set_cf(c, (v >> bit) & 1); set_rm(d, &m, bits, v ^ mask); break; default: exec_fault_unsup(c, d, "0F BA /reg"); return -1; } break; }
case 0xBB: { int bits = osz(d, 32); decode_modrm(d, &m); uint32_t v = get_rm(d, &m, bits), bit = get_r(c, m.reg, bits) % bits; uint32_t bv = 1u << bit; set_cf(c, (v >> bit) & 1); set_rm(d, &m, bits, v ^ bv); break; }
case 0xBC: { int bits = osz(d, 32); decode_modrm(d, &m); uint32_t v = get_rm(d, &m, bits) & mask_bits(bits); if (!v) { c->eflags |= ZF_BIT; } else { c->eflags &= ~ZF_BIT; int n = 0; while (!(v & 1)) { v >>= 1; n++; } set_r(c, m.reg, bits, (uint32_t)n); } break; }
case 0xBD: { int bits = osz(d, 32); decode_modrm(d, &m); uint32_t v = get_rm(d, &m, bits) & mask_bits(bits); if (!v) { c->eflags |= ZF_BIT; } else { c->eflags &= ~ZF_BIT; int n = bits - 1; while (!(v >> n)) n--; set_r(c, m.reg, bits, (uint32_t)n); } break; }
case 0xBE: { int bits = osz(d, 32); decode_modrm(d, &m); set_r(c, m.reg, bits, (uint32_t)(int32_t)(int8_t)get_rm(d, &m, 8)); break; }
case 0xBF: { int bits = osz(d, 32); decode_modrm(d, &m); set_r(c, m.reg, bits, (uint32_t)(int32_t)(int16_t)get_rm(d, &m, 16)); break; }
case 0xC0: { decode_modrm(d, &m); uint32_t a = get_rm(d, &m, 8), b = get_r8(c, m.reg); uint32_t r = alu_add(c, a, b, 0, 8); set_r8(c, m.reg, a); set_rm(d, &m, 8, r); break; }
case 0xC1: { int bits = osz(d, 32); decode_modrm(d, &m); uint32_t a = get_rm(d, &m, bits), b = get_r(c, m.reg, bits); uint32_t r = alu_add(c, a, b, 0, bits); set_r(c, m.reg, bits, a); set_rm(d, &m, bits, r); break; }
case 0xC8: case 0xC9: case 0xCA: case 0xCB: case 0xCC: case 0xCD: case 0xCE: case 0xCF: { int r = op2 & 7; uint32_t v = c->r[r]; uint32_t b = ((v & 0x000000ffu) << 24) | ((v & 0x0000ff00u) << 8) | ((v & 0x00ff0000u) >> 8) | ((v & 0xff000000u) >> 24); c->r[r] = b; break; }
/* SSE / SSE2 / MMX families routed to x86_sse.inc */
case 0x10: case 0x11: case 0x12: case 0x13: case 0x14: case 0x15: case 0x16: case 0x17:
case 0x28: case 0x29: case 0x2A: case 0x2B: case 0x2C: case 0x2D: case 0x2E: case 0x2F:
case 0x50: case 0x51: case 0x52: case 0x53: case 0x54: case 0x55: case 0x56: case 0x57:
case 0x58: case 0x59: case 0x5A: case 0x5B: case 0x5C: case 0x5D: case 0x5E: case 0x5F:
case 0x60: case 0x61: case 0x62: case 0x63: case 0x64: case 0x65: case 0x66: case 0x67:
case 0x68: case 0x69: case 0x6A: case 0x6B: case 0x6C: case 0x6D: case 0x6E: case 0x6F:
case 0x70: case 0x71: case 0x72: case 0x73: case 0x74: case 0x75: case 0x76:
case 0x7C: case 0x7D: case 0x7E: case 0x7F:
case 0xD0: case 0xD1: case 0xD2: case 0xD3: case 0xD4: case 0xD5: case 0xD6: case 0xD7:
case 0xD8: case 0xD9: case 0xDA: case 0xDB: case 0xDC: case 0xDD: case 0xDE: case 0xDF:
case 0xE0: case 0xE1: case 0xE2: case 0xE3: case 0xE4: case 0xE5: case 0xE6: case 0xE7:
case 0xE8: case 0xE9: case 0xEA: case 0xEB: case 0xEC: case 0xED: case 0xEE: case 0xEF:
case 0xF0: case 0xF1: case 0xF2: case 0xF3: case 0xF4: case 0xF5: case 0xF6: case 0xF7:
case 0xF8: case 0xF9: case 0xFA: case 0xFB: case 0xFC: case 0xFD: case 0xFE: case 0xFF:
    return sse_exec(d, op2);
