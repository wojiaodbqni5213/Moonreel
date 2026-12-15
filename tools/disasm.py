import sys
from capstone import *

path = r'D:\幸福噩梦\ハピメア\cmvs64.exe'
d = open(path, 'rb').read()

start = int(sys.argv[1], 16) if len(sys.argv) > 1 else 0x5D600
end = int(sys.argv[2], 16) if len(sys.argv) > 2 else 0x5D700

md = Cs(CS_ARCH_X86, CS_MODE_64)
code = d[start:end]
for i in md.disasm(code, start):
    print(f"{i.address:06X}  {i.bytes.hex():<22} {i.mnemonic:<8} {i.op_str}")
