import sys
from capstone import *

path = r'D:\幸福噩梦\ハピメア\cmvs32.exe'
d = open(path, 'rb').read()

start = int(sys.argv[1], 16) if len(sys.argv) > 1 else 0x54D30
end = int(sys.argv[2], 16) if len(sys.argv) > 2 else 0x54E80

md = Cs(CS_ARCH_X86, CS_MODE_32)
code = d[start:end]
for i in md.disasm(code, start):
    print(f"{i.address:06X}  {i.bytes.hex():<22} {i.mnemonic:<8} {i.op_str}")
