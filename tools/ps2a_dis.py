import sys
sys.path.insert(0, 'G:/VGEmu/tools')
from ps2a_vm import Script, Image, VMError

def fmt_expr(e):
    out = []
    for t in e['terms']:
        if t[0] == 'scalar':
            nm = {0x100:'imm',0x103:'arg',0x108:'loc',0x10a:'loc',0x104:'data',0x106:'data',0x10e:'label',0x10f:'sys',0x129:'argf',0x12a:'fimm',0x12c:'locf',0x12e:'?12e'}.get(t[1], 'tag%x' % t[1])
            out.append('%s:%#x' % (nm, t[2]))
        elif t[0] == 'nested':
            nm = {0x200:'',0x101:'int[',0x102:'bit[',0x121:'str[',0x12b:'flt['}.get(t[1], 'n%x(' % t[1])
            out.append('%s(%s)' % (nm, fmt_expr(t[2])))
        elif t[0] == 'indexed':
            out.append('idx%x[%#x,s%d,%s]' % (t[1], t[2], t[3], ','.join(fmt_expr(x) for x in t[4])))
        else:
            out.append('op%x' % t[1])
    return ' '.join(out)

def main():
    path = sys.argv[1]
    target = int(sys.argv[2], 16) if len(sys.argv) > 2 else None
    before = int(sys.argv[3]) if len(sys.argv) > 3 else 12
    after = int(sys.argv[4]) if len(sys.argv) > 4 else 40
    sc = Script(open(path, 'rb').read())
    img = Image(path, sc)
    lines = []
    for i, ins in enumerate(img.insns):
        pc = img.pcs[i]
        k = ins[0]
        if k == 'expr':
            s = 'EXPR%x %s' % (ins[1], fmt_expr(ins[2]))
        elif k == 'system':
            s = 'SYSTEM %04x' % ins[2]
        elif k == 'label':
            tgt = sc.labels[ins[2]] if ins[2] < len(sc.labels) else 0
            s = ('CALL' if ins[1] == 0x410 else 'JMPLBL') + ' %d -> %#x' % (ins[2], tgt)
        elif k == 'stackadj':
            s = 'STACKADJ %04x %d' % (ins[1], ins[2])
        elif k == 'simple':
            s = 'SIMPLE %04x' % ins[1]
        elif k == 'stackimm':
            s = 'STACKIMM %04x bytes=%d raw=%#x' % (ins[1], ins[2], ins[3])
        elif k == 'jump':
            s = 'JUMP %#x' % ins[2]
        elif k == 'cjump':
            s = 'CJUMP %04x %#x' % (ins[1], ins[2])
        elif k == 'cmpjump':
            s = 'CMPJUMP val=%#x -> %#x' % (ins[2], ins[3])
        elif k == 'longjump':
            s = 'LONGJUMP %#x' % ins[3]
        elif k == 'sret':
            s = 'SRET %d' % ins[2]
        else:
            s = str(ins)
        lines.append((pc, s, ins[-1]))
    if target is None:
        lo, hi = 0, len(lines)
    else:
        idx = None
        for j, (pc, s, end) in enumerate(lines):
            if pc == target:
                idx = j
                break
        if idx is None:
            # find nearest preceding
            idx = max(j for j, (pc, s, end) in enumerate(lines) if pc <= target)
            print('note: %#x not a boundary; nearest %#x' % (target, lines[idx][0]))
        lo = max(0, idx - before)
        hi = min(len(lines), idx + after)
    for pc, s, end in lines[lo:hi]:
        mark = '>>' if target is not None and pc == target else '  '
        print('%s %06x: %-64s' % (mark, pc, s))

if __name__ == '__main__':
    main()
