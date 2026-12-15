import sys
sys.path.insert(0, 'G:/VGEmu/tools')
import ps2a_vm as V
import struct

path = 'G:/VGEmu/out/unpacked/script/sir0200.ps3'
sc = V.Script(open(path, 'rb').read())
dec = V.Decoder(sc.code)
pc = int(sys.argv[1], 16)
end = int(sys.argv[2], 16)
while pc < end:
    d = dec.decode(pc)
    print('%#06x: %s' % (pc, d))
    pc = d[-1]
