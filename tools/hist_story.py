import sys
sys.path.insert(0, 'G:/VGEmu/tools')
import ps2a_vm as V
from collections import Counter

script = sys.argv[1] if len(sys.argv) > 1 else 'sir0200.ps3'
max_sys = int(sys.argv[2]) if len(sys.argv) > 2 else 3000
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
cnt = Counter()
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
        cnt[cmd] += 1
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
print('steps', steps, 'sys', sysc, 'texts', len(vm.text_log))
for cmd, c in cnt.most_common(45):
    print('%04x %-32s x%d' % (cmd, names.get(cmd, '?'), c))
