import sys
sys.path.insert(0, 'G:/VGEmu/tools')
import ps2a_vm as V

def main():
    raw = open('G:/VGEmu/out/unpacked/script/start.ps3', 'rb').read()
    vm = V.VM(V.Script(raw))
    names = V.load_names()
    steps = 0
    sysc = 0
    while steps < 6000000 and sysc < 6000:
        r = vm.step()
        steps += 1
        if r[0] == 'system':
            _, pc, cmd, end, nargs = r
            sysc += 1
            if cmd in (0x80, 0x81):
                print('#%d [%s] pc=%#x cmd=%04x %s nargs=%d | %s' % (
                    sysc, vm.img.name, pc, cmd, names.get(cmd, '?'), nargs, V.describe_stack(vm, 6)))
            vm.run_system(pc, cmd, end, nargs)
    print('done steps', steps, 'sys', sysc, 'img', vm.img.name, 'pc', hex(vm.pc), 'slot', vm.slot)

main()
