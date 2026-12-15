import sys
sys.path.insert(0, 'G:/VGEmu/tools')
import ps2a_vm as V

WATCH = {0x91, 0x92, 0x93, 0x94, 0x1d, 0x1e, 0x1f, 0x90}

def main():
    raw = open('G:/VGEmu/out/unpacked/script/start.ps3', 'rb').read()
    vm = V.VM(V.Script(raw))
    names = V.load_names()
    steps = 0
    sysc = 0
    while steps < 2000000 and sysc < 4000:
        r = vm.step()
        steps += 1
        if r[0] == 'system':
            _, pc, cmd, end, nargs = r
            sysc += 1
            if cmd in WATCH:
                args = [vm.peek_u32(4 * (i + 1)) for i in range(min(nargs, 5))]
                print('#%d [%s] pc=%#x cmd=%04x %s nargs=%d args=%s' % (
                    sysc, vm.img.name, pc, cmd, names.get(cmd, '?'), nargs,
                    ' '.join('%08x' % a for a in args)))
            vm.run_system(pc, cmd, end, nargs)
    print('done steps', steps, 'sys', sysc)

main()
