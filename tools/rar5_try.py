import struct, sys, mmap, hashlib

def vint(b, o):
    v = 0; sh = 0
    while True:
        x = b[o]; o += 1
        v |= (x & 0x7F) << sh
        if not (x & 0x80):
            break
        sh += 7
    return v & 0xFFFFFFFF, o

path = r'C:\Users\我叫对不起你\Downloads\【PC】幸福噩梦.rar'
f = open(path, 'rb'); mm = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)

# 精确按 RAR5 读：CRC(4) + HeaderSize(vint) + Type(vint) + Flags(vint) + extra/data size
o = 0x08 + 4
hsize, o = vint(mm, o)
htype, o = vint(mm, o)
hflags, o = vint(mm, o)
print("hsize", hsize, "type", htype, "flags", hflags, "p", hex(o))
# HEAD_CRYPT
ver, o = vint(mm, o)
cflags, o = vint(mm, o)
lg2 = None
if cflags & 1:
    lg2 = mm[o]; o += 1
salt = bytes(mm[o:o+16]); o += 16
iv   = bytes(mm[o:o+16]); o += 16
psw  = b''
if cflags & 1:
    psw = bytes(mm[o:o+8]); o += 8
print("ver", ver, "cflags", cflags, "lg2", lg2)
print("salt", salt.hex())
print("iv  ", iv.hex())
print("psw ", psw.hex(), "ends at", hex(o))
print("块结束应是", hex(0x0C + hsize + 1), "或", hex(0x0C + hsize))

cands = ['aPassword','apassword','APASSWORD','Apassword','aPassword ',' aPassword',
         'aPassword\n','a password','apass','password','Password','123456',
         'acg','acg123','acg456','sstm','tsk','2dj','galgame','hapi']
iters = 1 << (lg2 or 0)
for c in cands:
    key = hashlib.pbkdf2_hmac('sha256', c.encode('utf-8'), salt, iters, 32)
    calc = hashlib.sha256(key + salt).digest()[:8]
    mark = "  <<< HIT" if calc == psw else ""
    print(f"  {c!r:<20} {calc.hex()}{mark}")
