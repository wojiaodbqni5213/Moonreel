// CPZ5 ground truth —— 逐字照抄 GARbro (MIT) ArcFormats/Cmvs/*，只把 Infrastructure 换成本地实现
using System;
using System.Collections.Generic;
using System.IO;
using System.Text;

static class LE
{
    public static int ToInt32(byte[] b, int o) { return b[o] | b[o + 1] << 8 | b[o + 2] << 16 | b[o + 3] << 24; }
    public static uint ToUInt32(byte[] b, int o) { return (uint)(b[o] | b[o + 1] << 8 | b[o + 2] << 16 | b[o + 3] << 24); }
    public static long ToInt64(byte[] b, int o) { return (uint)ToInt32(b, o) | ((long)ToInt32(b, o + 4) << 32); }
}

static class Bin
{
    public static uint RotR(uint v, int c) { return (v >> c) | (v << (32 - c)); }
    public static uint RotL(uint v, int c) { return (v << c) | (v >> (32 - c)); }
}

class CpzHeader
{
    public int Version, DirCount, DirEntriesSize, FileEntriesSize, IndexKeySize, EntryNameOffset;
    public uint[] CmvsMd5 = new uint[4];
    public uint MasterKey, EntryKey;
    public bool IsEncrypted;
    public uint Checksum, InitChecksum = 0x923A564Cu;
    public uint IndexOffset, IndexSize;
    public byte[] IndexMd5;
    public const int V5 = 5;

    public static CpzHeader Parse(byte[] file)
    {
        var cpz = new CpzHeader { Version = file[3] - '0' };
        byte[] header = new byte[0x40];
        Buffer.BlockCopy(file, 0, header, 0, 0x40);
        cpz.ParseV5(header);
        cpz.IndexOffset = 0x40;
        cpz.IndexSize = (uint)(cpz.DirEntriesSize + cpz.FileEntriesSize);
        cpz.Checksum = LE.ToUInt32(header, 0x3C);
        if (cpz.Checksum != CheckSum(header, 0, 0x3C, cpz.InitChecksum))
        {
            Console.WriteLine("  !! checksum mismatch");
            return null;
        }
        cpz.IndexMd5 = new byte[0x10];
        Buffer.BlockCopy(header, 0x10, cpz.IndexMd5, 0, 0x10);
        return cpz;
    }

    void ParseV5(byte[] h)
    {
        DirCount = -0x1C5AC27 ^ LE.ToInt32(h, 4);
        DirEntriesSize = 0x37F298E7 ^ LE.ToInt32(h, 8);
        FileEntriesSize = 0x7A6F3A2C ^ LE.ToInt32(h, 0x0C);
        MasterKey = 0xAE7D39BF ^ LE.ToUInt32(h, 0x30);
        IsEncrypted = 0 != (0xFB73A955 ^ LE.ToUInt32(h, 0x34));
        EntryKey = 0;
        EntryNameOffset = 0x18;
        CmvsMd5[0] = 0x43DE7C19 ^ LE.ToUInt32(h, 0x20);
        CmvsMd5[1] = 0xCC65F415 ^ LE.ToUInt32(h, 0x24);
        CmvsMd5[2] = 0xD016A93C ^ LE.ToUInt32(h, 0x28);
        CmvsMd5[3] = 0x97A3BA9A ^ LE.ToUInt32(h, 0x2C);
    }

    public static uint CheckSum(byte[] data, int index, int length, uint crc)
    {
        int dwords = length / 4;
        for (int i = 0; i < dwords; ++i)
            crc += LE.ToUInt32(data, index + i * 4);
        index += length & -4;
        for (int i = 0; i < (length & 3); ++i)
            crc += data[index + i];
        return crc;
    }
}

// ---- MD5Base 照抄（含 SineTable / ShiftsTable）----
abstract class MD5Base
{
    protected uint[] m_state = new uint[4];
    protected uint[] m_buffer = new uint[16];
    static readonly byte[,] ShiftsTable = {
        { 7, 12, 17, 22 }, { 5, 9, 14, 20 }, { 4, 11, 16, 23 }, { 6, 10, 15, 21 },
    };
    static readonly uint[] SineTable = {
        0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
        0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
        0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
        0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
        0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
        0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
        0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
        0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391,
    };

    protected void Transform()
    {
        uint a = m_state[0], b = m_state[1], c = m_state[2], d = m_state[3];
        for (int i = 0; i < 64; ++i)
        {
            uint f; int g;
            if (i < 16) { f = d ^ (b & (c ^ d)); g = i; }
            else if (i < 32) { f = c ^ (d & (b ^ c)); g = (5 * i + 1) & 0xF; }
            else if (i < 48) { f = b ^ c ^ d; g = (3 * i + 5) & 0xF; }
            else { f = c ^ (b | ~d); g = (7 * i) & 0xF; }
            uint t = d; d = c; c = b;
            b += Bin.RotL(a + f + m_buffer[g] + SineTable[i], ShiftsTable[i >> 4, i & 3]);
            a = t;
        }
        m_state[0] += a; m_state[1] += b; m_state[2] += c; m_state[3] += d;
    }
}

class CmvsMD5 : MD5Base
{
    public CmvsMD5() { InitState(); }
    protected virtual void InitState()
    {
        m_state[0] = 0x67452301; m_state[1] = 0xEFCDAB89; m_state[2] = 0x98BADCFE; m_state[3] = 0x10325476;
    }
    protected virtual void SetResult(uint[] data)
    {
        data[0] = m_state[0]; data[1] = m_state[1]; data[2] = m_state[2]; data[3] = m_state[3];
    }
    public void Compute(uint[] data)
    {
        m_buffer[0] = data[0]; m_buffer[1] = data[1]; m_buffer[2] = data[2]; m_buffer[3] = data[3];
        m_buffer[4] = 0x80;
        m_buffer[14] = 0x80;
        Transform();
        SetResult(data);
    }
}

class Decoder
{
    byte[] table = new byte[0x100];
    public byte[] Table { get { return table; } }
    public Decoder(uint key, uint summand) { Init(key, summand); }
    public void Init(uint key, uint summand)
    {
        for (int i = 0; i < 0x100; ++i) table[i] = (byte)i;
        for (int i = 0; i < 0x100; ++i)
        {
            uint i0 = (key >> 16) & 0xFF;
            uint i1 = key & 0xFF;
            var tmp = table[i0]; table[i0] = table[i1]; table[i1] = tmp;
            i0 = (key >> 8) & 0xFF;
            i1 = key >> 24;
            tmp = table[i0]; table[i0] = table[i1]; table[i1] = tmp;
            key = summand + 0x1A743125 * Bin.RotR(key, 2);
        }
    }
    public void Decode(byte[] data, int offset, int length, byte key)
    {
        for (int i = 0; i < length; ++i)
            data[offset + i] = table[key ^ data[offset + i]];
    }
}

class Program
{
    static uint[] Cpz5Secret = {
        0xCD90F089, 0xE982B782, 0xA282AB88, 0xCD82718E, 0x52838A83, 0xA882AA82, 0x7592648E, 0xB582AB82,
        0xE182BF82, 0xDC82A282, 0x4281B782, 0xED82F48E, 0xBF82EA82, 0xA282E182, 0xB782DC82, 0x6081E682,
        0xC6824181, 0xA482A282, 0xE082A982, 0xF48EA482, 0xBF82C182, 0xA282E182, 0xB582DC82, 0xF481BD82,
    };
    const uint IndexAddend = 0x784C5962;
    const byte IndexSubtrahend = 0x79;

    static unsafe void DecryptIndexStage1(byte[] data, uint key)
    {
        var secret_key = new uint[24];
        for (int i = 0; i < 24; ++i) secret_key[i] = Cpz5Secret[i] - key;
        int shift = (int)(((key >> 24) ^ (key >> 16) ^ (key >> 8) ^ key ^ 0xB) & 0xF) + 7;
        fixed (byte* raw = data)
        {
            uint* data32 = (uint*)raw;
            int i = 5;
            for (int n = data.Length / 4; n > 0; --n)
            {
                *data32 = Bin.RotR((secret_key[i] ^ *data32) + IndexAddend, shift) + 0x01010101;
                ++data32;
                i = (i + 1) % 24;
            }
            byte* data8 = (byte*)data32;
            for (int n = data.Length & 3; n > 0; --n)
            {
                *data8 = (byte)((*data8 ^ (secret_key[i] >> (n * 4))) - IndexSubtrahend);
                ++data8; i = (i + 1) % 24;
            }
        }
    }

    static unsafe void DecryptIndexDirectory(byte[] data, int length, uint[] key, uint arc_key)
    {
        uint seed = 0x76548AEF;
        fixed (byte* raw = data)
        {
            uint* data32 = (uint*)raw;
            int i;
            for (i = 0; i < length / 4; ++i)
            {
                *data32 = Bin.RotL((*data32 ^ key[i & 3]) - 0x4A91C262, 3) - seed;
                ++data32;
                seed += 0x10FB562A ^ arc_key;
            }
            byte* data8 = (byte*)data32;
            for (int j = length & 3; j > 0; --j)
            {
                *data8 = (byte)((*data8 ^ (key[i++ & 3] >> 6)) + 0x37);
                ++data8;
            }
        }
    }

    static unsafe void DecryptIndexEntry(byte[] data, int offset, int length, uint[] key, uint seed, uint arc_key)
    {
        fixed (byte* raw = &data[offset])
        {
            uint* data32 = (uint*)raw;
            int i;
            for (i = 0; i < length / 4; ++i)
            {
                *data32 = Bin.RotL((*data32 ^ key[i & 3]) - seed, 2) + 0x37A19E8B;
                ++data32;
                seed -= 0x139FA9B ^ arc_key;
            }
            byte* data8 = (byte*)data32;
            for (int j = length & 3; j > 0; --j)
            {
                *data8 = (byte)((*data8 ^ (key[i++ & 3] >> 4)) + 5);
                ++data8;
            }
        }
    }

    static void Main(string[] args)
    {
        var file = File.ReadAllBytes(args[0]);
        var cpz = CpzHeader.Parse(file);
        if (cpz == null) return;
        Console.WriteLine("ver={0} DirCount={1} DirSize={2} FileSize={3}", cpz.Version, cpz.DirCount, cpz.DirEntriesSize, cpz.FileEntriesSize);
        Console.WriteLine("MasterKey=0x{0:X8} Enc={1}", cpz.MasterKey, cpz.IsEncrypted);

        var index = new byte[cpz.IndexSize];
        Buffer.BlockCopy(file, (int)cpz.IndexOffset, index, 0, (int)cpz.IndexSize);

        var md5check = System.Security.Cryptography.MD5.Create().ComputeHash(index);
        bool ok = true;
        for (int i = 0; i < 16; i++) if (md5check[i] != cpz.IndexMd5[i]) ok = false;
        Console.WriteLine("index md5 " + (ok ? "OK" : "MISMATCH"));

        var cmvs = cpz.CmvsMd5;
        new CmvsMD5().Compute(cmvs);
        Console.WriteLine("CmvsMd5: {0:X8} {1:X8} {2:X8} {3:X8}", cmvs[0], cmvs[1], cmvs[2], cmvs[3]);

        DecryptIndexStage1(index, cpz.MasterKey ^ 0x3795B39A);
        var dec = new Decoder(cpz.MasterKey, cmvs[1]);
        dec.Decode(index, 0, cpz.DirEntriesSize, 0x3A);

        var key = new uint[4];
        key[0] = cmvs[0] ^ (cpz.MasterKey + 0x76A3BF29);
        key[1] = cmvs[1] ^ cpz.MasterKey;
        key[2] = cmvs[2] ^ (cpz.MasterKey + 0x10000000);
        key[3] = cmvs[3] ^ cpz.MasterKey;
        DecryptIndexDirectory(index, cpz.DirEntriesSize, key, 0);

        Console.WriteLine("index[0..24]: " + BitConverter.ToString(index, 0, Math.Min(24, index.Length)));
        int ds = LE.ToInt32(index, 0);
        Console.WriteLine("dir_size read = {0}", ds);

        dec.Init(cpz.MasterKey, cmvs[2]);
        int baseOffset = (int)(cpz.IndexOffset + cpz.IndexSize);
        int dirOffset = 0;
        for (int di = 0; di < cpz.DirCount; ++di)
        {
            int dirSize = LE.ToInt32(index, dirOffset);
            int fileCount = LE.ToInt32(index, dirOffset + 4);
            int entriesOffset = LE.ToInt32(index, dirOffset + 8);
            uint dirKey = LE.ToUInt32(index, dirOffset + 0xC);
            int nameEnd = Array.IndexOf(index, (byte)0, dirOffset + 0x10, Math.Max(dirSize - 0x10, 1));
            string dirName = Encoding.GetEncoding(932).GetString(index, dirOffset + 0x10, nameEnd - (dirOffset + 0x10));
            Console.WriteLine("dir[{0}] '{1}' size={2} files={3} off={4} key=0x{5:X8}", di, dirName, dirSize, fileCount, entriesOffset, dirKey);

            int nextEntries = (di + 1 == cpz.DirCount) ? cpz.FileEntriesSize : LE.ToInt32(index, dirOffset + dirSize + 8);
            int curSize = nextEntries - entriesOffset;
            int cur = cpz.DirEntriesSize + entriesOffset;
            if (curSize <= 0 || cur < 0 || cur + curSize > index.Length) { Console.WriteLine("  !! cur out of range"); return; }
            dec.Decode(index, cur, curSize, 0x7E);
            for (int j = 0; j < 4; ++j) key[j] = cmvs[j] ^ (dirKey + (j == 1 ? 0x00112233u : j == 3 ? 0x34258765u : 0u));
            DecryptIndexEntry(index, cur, curSize, key, 0x2A65CB4E, 0);

            for (int j = 0; j < fileCount; ++j)
            {
                int esize = LE.ToInt32(index, cur);
                int ne = Array.IndexOf(index, (byte)0, cur + cpz.EntryNameOffset, Math.Max(esize - cpz.EntryNameOffset, 1));
                string fn = Encoding.GetEncoding(932).GetString(index, cur + cpz.EntryNameOffset, ne - (cur + cpz.EntryNameOffset));
                long off = LE.ToInt64(index, cur + 4) + baseOffset;
                uint size = LE.ToUInt32(index, cur + 0xC);
                uint chk = LE.ToUInt32(index, cur + 0x10);
                uint ek = LE.ToUInt32(index, cur + 0x14) + dirKey;
                Console.WriteLine("   {0,-28} off=0x{1:X} size={2} chk=0x{3:X8} esize={4}", fn, off, size, chk, esize);
                cur += esize;
            }
            dirOffset += dirSize;
        }
    }
}
