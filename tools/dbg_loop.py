import sys
sys.path.insert(0, 'G:/VGEmu/tools')
import ps2a_vm as V
raw = open('G:/VGEmu/out/unpacked/script/start.ps3', 'rb').read()
sc = V.Script(raw)
vm = V.VM(sc)
script = 'sir0200.ps3'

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

V.VM.h_replace_main = patched_replace
vm.handlers[0x80] = patched_replace
sysc = 0
steps = 0
watch = {}
while steps < 3000000 and sysc < 1697:
    r = vm.step()
    steps += 1
    if r[0] == 'system':
        sysc += 1
        if sysc == 1:
            print('first system in', vm.img.name, 'pc', hex(r[1]))
        vm.run_system(r[1], r[2], r[3], r[4])
    if vm.img.name.lower() == 'sir0200.ps3':
        pc = vm.pc
        if pc in (0x27510, 0x1b9f8, 0x1ca0a, 0x27400, 0x27450):
            watch[pc] = watch.get(pc, 0) + 1
print('reached sys', sysc, 'steps', steps, 'pc', hex(vm.pc), 'img', vm.img.name)
print('watch', {hex(k): v for k, v in watch.items()})
print('int6e', vm.integers.get(0x6e), 'intc8', vm.integers.get(0xc8), 'intc9', vm.integers.get(0xc9))
# find frames / stack backtrace
print('stack len', len(vm.stack), 'frames', vm.frames)
