import io

p = r'G:\VGEmu\tools\GroundTruth.cs'
s = io.open(p, encoding='utf-8').read()

pairs = [
 ('Console.WriteLine($"ver={cpz.Version} DirCount={cpz.DirCount} DirSize={cpz.DirEntriesSize} FileSize={cpz.FileEntriesSize}");',
  'Console.WriteLine("ver={0} DirCount={1} DirSize={2} FileSize={3}", cpz.Version, cpz.DirCount, cpz.DirEntriesSize, cpz.FileEntriesSize);'),
 ('Console.WriteLine($"MasterKey=0x{cpz.MasterKey:X8} Enc={cpz.IsEncrypted}");',
  'Console.WriteLine("MasterKey=0x{0:X8} Enc={1}", cpz.MasterKey, cpz.IsEncrypted);'),
 ('Console.WriteLine($"index md5 {(ok ? "OK" : "MISMATCH")}");',
  'Console.WriteLine("index md5 " + (ok ? "OK" : "MISMATCH"));'),
 ('Console.WriteLine($"CmvsMd5: {cmvs[0]:X8} {cmvs[1]:X8} {cmvs[2]:X8} {cmvs[3]:X8}");',
  'Console.WriteLine("CmvsMd5: {0:X8} {1:X8} {2:X8} {3:X8}", cmvs[0], cmvs[1], cmvs[2], cmvs[3]);'),
 ('Console.WriteLine($"dir_size read = {ds}");',
  'Console.WriteLine("dir_size read = {0}", ds);'),
 ('Console.WriteLine($"dir[{di}] \'{dirName}\' size={dirSize} files={fileCount} off={entriesOffset} key=0x{dirKey:X8}");',
  'Console.WriteLine("dir[{0}] \'{1}\' size={2} files={3} off={4} key=0x{5:X8}", di, dirName, dirSize, fileCount, entriesOffset, dirKey);'),
 ('Console.WriteLine($"   {fn,-28} off=0x{off:X} size={size} chk=0x{chk:X8} esize={esize}");',
  'Console.WriteLine("   {0,-28} off=0x{1:X} size={2} chk=0x{3:X8} esize={4}", fn, off, size, chk, esize);'),
]

for a, b in pairs:
    if a in s:
        s = s.replace(a, b)
    else:
        print("MISS:", a[:60])

io.open(p, 'w', encoding='utf-8').write(s)
print("done")
