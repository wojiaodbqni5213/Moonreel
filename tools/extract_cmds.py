import re, sys
base = 'G:/VGEmu/ref/cmvs_rs/'
src = open(base + 'crates_cmvs-core_src_vm_dispatch_registry_root.rs', encoding='utf-8').read()
entries = re.findall(r'command:\s*(0x[0-9a-fA-F]+),\s*name:\s*"([^"]*)",\s*capability:\s*([A-Za-z:]+),\s*handler:\s*(\w+)', src)
out = open(base + 'root_commands.txt', 'w', encoding='utf-8')
for c, n, cap, h in entries:
    out.write('%04x %s | %s | %s\n' % (int(c, 16), n, cap, h))
out.close()
print(len(entries))
