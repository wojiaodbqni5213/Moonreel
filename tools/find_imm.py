import sys
sys.path.insert(0, 'G:/VGEmu/tools')
from ps2a_vm import Script, Image
from ps2a_dis import fmt_expr

def main():
    path = sys.argv[1]
    want = sys.argv[2] if len(sys.argv) > 2 else 'imm:0xc8'
    before = int(sys.argv[3]) if len(sys.argv) > 3 else 4
    after = int(sys.argv[4]) if len(sys.argv) > 4 else 8
    limit = int(sys.argv[5]) if len(sys.argv) > 5 else 10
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
        lines.append((pc, s))
    hits = 0
    for j, (pc, s) in enumerate(lines):
        if want in s:
            hits += 1
            print('=== hit %d at %#x ===' % (hits, pc))
            for q in range(max(0, j - before), min(len(lines), j + after)):
                print('%s %06x: %s' % ('>>' if q == j else '  ', lines[q][0], lines[q][1]))
            if hits >= limit:
                break
    print('total hits shown', hits)

if __name__ == '__main__':
    main()
