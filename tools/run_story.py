import sys
sys.path.insert(0, 'G:/VGEmu/tools')
import ps2a_vm as V
from collections import deque

def main():
    script = sys.argv[1] if len(sys.argv) > 1 else 'sir0200.ps3'
    max_sys = int(sys.argv[2]) if len(sys.argv) > 2 else 400000
    raw = open('G:/VGEmu/out/unpacked/script/start.ps3', 'rb').read()
    sc = V.Script(raw)
    vm = V.VM(sc)
    names = V.load_names()
    orig_replace = V.VM.h_replace_main

    @staticmethod
    def patched_replace(vm, pc, nargs):
        name = vm.resolve_strref(vm.peek_u32(4)).decode('cp932', 'replace')
        if name.lower() == 'main.ps3':
            name = script
        img = V.Image(name, vm.load_script(name.encode('cp932')))
        vm.images[0] = img
        vm.slot = 0
        vm.pc = img.sc.entry_pc
        vm.repeat_count = 0
        vm.stack = bytearray()
        vm.frames = []
        vm.cross_calls = []
        # seed the 8 audio/scene slot states to "free" as the scene setup routine does
        for i in range(8):
            vm.integers[0xc8 + i * 0xa] = -1

    V.VM.h_replace_main = patched_replace
    vm.handlers[0x80] = patched_replace
    steps = 0
    sys_count = 0
    last = None
    same = 0
    hist = deque(maxlen=40)
    while steps < 30000000:
        try:
            r = vm.step()
        except V.VMError as e:
            print('VM ERROR at slot=%d pc=%#x: %s' % (vm.slot, vm.pc, e))
            img = vm.img
            idx = img.index.get(vm.pc)
            if idx is not None:
                print('  insn:', str(img.insns[idx])[:200])
            print('  stack:', V.describe_stack(vm, 10))
            return
        steps += 1
        if steps % 1000000 == 0:
            print('progress: steps=%d sys=%d slot=%d pc=%#x [%s]' % (steps, sys_count, vm.slot, vm.pc, vm.img.name))
        if r[0] == 'system':
            _, pc, cmd, end, nargs = r
            sys_count += 1
            hist.append('#%d [%s] pc=%#06x cmd=%04x %-26s | %s' % (sys_count, vm.img.name, pc, cmd, names.get(cmd, '?'), V.describe_stack(vm, 5)))
            key = (vm.slot, pc, cmd)
            if key == last:
                same += 1
            else:
                last = key
                same = 1
            if same == 300:
                vm.input_released[0] = True
                vm.input_released[20] = True
                same = 0
            try:
                vm.run_system(pc, cmd, end, nargs)
            except V.VMError as e:
                print('SYSTEM ERROR cmd=%04x at [%s] pc=%#x: %s' % (cmd, vm.img.name, pc, e))
                print('  stack:', V.describe_stack(vm, 10))
                return
            if sys_count >= max_sys:
                print('stopped at max sys calls; slot=%d pc=%#x [%s]' % (vm.slot, vm.pc, vm.img.name))
                break
    print('done: steps=%d sys=%d texts=%d slot=%d pc=%#x [%s]' % (
        steps, sys_count, len(vm.text_log), vm.slot, vm.pc, vm.img.name))
    for h in hist:
        print('  ', h)

if __name__ == '__main__':
    main()
