import sys
sys.path.insert(0, 'G:/VGEmu/tools')
import ps2a_vm as V

script = sys.argv[1] if len(sys.argv) > 1 else 'sir0200.ps3'
max_sys = int(sys.argv[2]) if len(sys.argv) > 2 else 1500
watch = set()
for a in sys.argv[3:]:
    watch.add(int(a, 16))
raw = open('G:/VGEmu/out/unpacked/script/start.ps3', 'rb').read()
vm = V.VM(V.Script(raw))
names = V.load_names()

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
    for i in range(8):
        vm.integers[0xc8 + i * 0xa] = -1

V.VM.h_replace_main = patched_replace
vm.handlers[0x80] = patched_replace
steps = 0
sysc = 0
last = None
same = 0
while steps < 40000000 and sysc < max_sys:
    r = vm.step()
    steps += 1
    if r[0] == 'system':
        _, pc, cmd, end, nargs = r
        sysc += 1
        if not watch or cmd in watch:
            args = []
            for i in range(nargs):
                w = vm.peek_u32(4 * (i + 1))
                sel = w >> 30
                off = w & 0x3fffffff
                s = '%08x' % w
                if sel == 0 and off < len(vm.sc.text):
                    try:
                        b = vm.sc.cstring_text(off)
                        if b and all(0x20 <= x < 0x7f or x >= 0x81 for x in b):
                            s += '("%s")' % b.decode('cp932', 'replace')[:28]
                    except V.VMError:
                        pass
                args.append(s)
            print('#%d [%s] pc=%#x cmd=%04x %-26s | %s' % (
                sysc, vm.img.name, pc, cmd, names.get(cmd, '?'), ' '.join(args)))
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
        vm.run_system(pc, cmd, end, nargs)
print('done sys', sysc, 'steps', steps)
