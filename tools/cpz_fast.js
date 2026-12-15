#!/usr/bin/env node
'use strict';
/*
 * cpz_fast.js — CPZ5 高速解包器（Node.js 版，与 tools/cpz_unpack.py 算法逐字节一致）
 *
 * 用法:
 *   node cpz_fast.js <pack目录> <输出目录> [--only=bg,chip] [--workers=6] [--list] [--scan]
 *
 *   --list     只解析索引打印清单，不导出
 *   --scan     解密每个条目并统计魔数 / PB3 类型（不写盘）
 *   --only=    只处理指定包（逗号分隔，不带 .cpz）
 *   --workers= 并发线程数（默认 min(6, cpu)）
 */
const fs = require('fs');
const path = require('path');
const os = require('os');
const { Worker, isMainThread, parentPort } = require('worker_threads');

const M = 0xFFFFFFFF;

// ---------------- 常量（与 cpz_unpack.py 同步） ----------------
const SECRET = new Uint32Array([
  0xCD90F089, 0xE982B782, 0xA282AB88, 0xCD82718E, 0x52838A83, 0xA882AA82, 0x7592648E, 0xB582AB82,
  0xE182BF82, 0xDC82A282, 0x4281B782, 0x62838183, 0xA9824981, 0xA282ED82, 0xC682A282, 0xBE8CA982,
  0xC482C182, 0x968BE082, 0xC482B582, 0xB082A082, 0xA282C882, 0xBE82F182, 0xE782A982, 0x49819F82,
]);
const DECODER_FACTOR = 0x1A740235;
const ENTRY_INIT_KEY = 0x2547B39E;
const ENTRY_SUB_KEY = 0x5C29E87B;
const ENTRY_TAIL_KEY = 0xCB;
const ENTRY_KEY_POS = 9;
const INDEX_SEED = 0x2A65CB4E;
const INDEX_ADDEND = 0x784C5962;
const INDEX_SUB = 0x73;
const DIR_KEY_ADD = [0, 0x00112233, 0, 0x34258765];

function rotr(x, n) { n &= 31; return ((x >>> n) | (x << (32 - n))) >>> 0; }
function rotl(x, n) { n &= 31; return ((x << n) | (x >>> (32 - n))) >>> 0; }
function rotbyte_r(x, n) { n &= 7; return ((x >>> n) | (x << (8 - n))) & 0xFF; }

// ---------------- CMVS 变体 MD5 ----------------
const MD5_K = new Uint32Array([
  0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
  0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
  0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
  0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
  0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
  0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
  0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
  0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391,
]);
const MD5_S = new Uint8Array([
  7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
  5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
  4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
  6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21,
]);

function md5Compress(state, w) {
  const a = state[0], b = state[1], c = state[2], d = state[3];
  let A = a, B = b, C = c, D = d;
  for (let i = 0; i < 64; i++) {
    let f, g;
    if (i < 16) { f = (B & C) | (~B & D); g = i; }
    else if (i < 32) { f = (D & B) | (~D & C); g = (5 * i + 1) & 15; }
    else if (i < 48) { f = B ^ C ^ D; g = (3 * i + 5) & 15; }
    else { f = C ^ (B | ~D); g = (7 * i) & 15; }
    const t = (f + A + MD5_K[i] + w[g]) >>> 0;
    A = D; D = C; C = B;
    B = (B + rotl(t, MD5_S[i])) >>> 0;
  }
  return [(a + A) >>> 0, (b + B) >>> 0, (c + C) >>> 0, (d + D) >>> 0];
}

// 变体 B（本作使用）
const VAR_B_INIT = new Uint32Array([0x53FE9B2C, 0xF2C93EA8, 0xEE81BA59, 0xA2C8973E]);
function cmvsMd5B(data4) {
  const block = new Uint8Array(64);
  const dv = new DataView(block.buffer);
  for (let i = 0; i < 4; i++) dv.setUint32(i * 4, data4[i] >>> 0, true);
  block[16] = 0x80;
  dv.setUint32(56, 128, true);
  dv.setUint32(60, 0, true);
  const w = new Uint32Array(16);
  for (let i = 0; i < 16; i++) w[i] = dv.getUint32(i * 4, true);
  const s = md5Compress(VAR_B_INIT, w);
  return new Uint32Array([
    (s[1] ^ 0x49875325) >>> 0,
    (s[2] + 0x54F46D7D) >>> 0,
    (s[3] ^ 0xAD7948B7) >>> 0,
    (s[0] + 0x1D0638AD) >>> 0,
  ]);
}

// ---------------- Decoder ----------------
class Decoder {
  constructor() { this.table = new Uint8Array(256); }
  init(key, summand) {
    const t = this.table;
    for (let i = 0; i < 256; i++) t[i] = i;
    key = key >>> 0; summand = summand >>> 0;
    const factor = DECODER_FACTOR;
    for (let n = 0; n < 256; n++) {
      let i0 = (key >>> 16) & 0xFF, i1 = key & 0xFF, tmp = t[i0];
      t[i0] = t[i1]; t[i1] = tmp;
      i0 = (key >>> 8) & 0xFF; i1 = (key >>> 24) & 0xFF; tmp = t[i0];
      t[i0] = t[i1]; t[i1] = tmp;
      key = (summand + Math.imul(factor, rotr(key, 2))) >>> 0;
    }
  }
  decode(data, off, length, key) {
    const t = this.table;
    for (let i = 0; i < length; i++) data[off + i] = t[key ^ data[off + i]];
  }
}

function decryptIndexStage1(data, key, length) {
  const sk = new Uint32Array(24);
  for (let i = 0; i < 24; i++) sk[i] = (SECRET[i] - key) >>> 0;
  const shift = (((key >>> 24) ^ (key >>> 16) ^ (key >>> 8) ^ key ^ 0xB) & 0xF) + 7;
  const n4 = Math.floor(length / 4);
  let i = 5;
  for (let n = 0; n < n4; n++) {
    const o = n * 4;
    let v = data.readUInt32LE(o);
    v = (rotr(((sk[i] ^ v) + INDEX_ADDEND) >>> 0, shift) + 0x01010101) >>> 0;
    data.writeUInt32LE(v, o);
    i = (i + 1) % 24;
  }
  let m = length & 3;
  for (let n = 0; n < (length & 3); n++) {
    const o = n4 * 4 + n;
    data[o] = ((data[o] ^ ((sk[i] >>> (m * 4)) & 0xFF)) - INDEX_SUB) & 0xFF;
    i = (i + 1) % 24;
    m -= 1;
  }
}

function decryptIndexDirectory(data, length, key, arcKey) {
  let seed = 0x76548AEF;
  const n4 = Math.floor(length / 4);
  let i = 0;
  for (let n = 0; n < n4; n++) {
    const o = n * 4;
    let v = data.readUInt32LE(o);
    v = (rotl(((v ^ key[n & 3]) - 0x4A91C262) >>> 0, 3) - seed) >>> 0;
    data.writeUInt32LE(v, o);
    seed = (seed + (0x10FB562A ^ arcKey)) >>> 0;
    i++;
  }
  for (let n = 0; n < (length & 3); n++) {
    const o = n4 * 4 + n;
    data[o] = ((data[o] ^ (key[i & 3] >>> 6)) + 0x37) & 0xFF;
    i++;
  }
}

function decryptIndexEntry(data, offset, length, key, seed, arcKey) {
  const n4 = Math.floor(length / 4);
  let i = 0;
  for (let n = 0; n < n4; n++) {
    const o = offset + n * 4;
    let v = data.readUInt32LE(o);
    v = (rotl(((v ^ key[n & 3]) - seed) >>> 0, 2) + 0x37A19E8B) >>> 0;
    data.writeUInt32LE(v, o);
    seed = (seed - (0x139FA9B ^ arcKey)) >>> 0;
    i++;
  }
  for (let n = 0; n < (length & 3); n++) {
    const o = offset + n4 * 4 + n;
    data[o] = ((data[o] ^ (key[i & 3] >>> 4)) + 5) & 0xFF;
    i++;
  }
}

// ---------------- 头部 / 索引解析 ----------------
function readHeader(d) {
  const ver = d[3] - 0x30;
  const p = { ver };
  p.DirCount = ((-0x1C5AC27) ^ d.readInt32LE(4)) >>> 0;
  p.DirEntriesSize = (0x37F298E7 ^ d.readInt32LE(8)) >>> 0;
  p.FileEntriesSize = (0x7A6F3A2C ^ d.readInt32LE(0x0C)) >>> 0;
  p.MasterKey = (0xAE7D39BF ^ d.readUInt32LE(0x30)) >>> 0;
  p.IsEncrypted = (0xFB73A955 ^ d.readUInt32LE(0x34)) >>> 0;
  p.CmvsMd5 = [
    (0x43DE7C19 ^ d.readUInt32LE(0x20)) >>> 0,
    (0xCC65F415 ^ d.readUInt32LE(0x24)) >>> 0,
    (0xD016A93C ^ d.readUInt32LE(0x28)) >>> 0,
    (0x97A3BA9A ^ d.readUInt32LE(0x2C)) >>> 0,
  ];
  p.IndexOffset = 0x40;
  p.IndexSize = p.DirEntriesSize + p.FileEntriesSize;
  return p;
}

let _decoderSjis;
function decodeName(buf) {
  if (_decoderSjis === undefined) {
    try { _decoderSjis = new TextDecoder('shift_jis'); } catch (e) { _decoderSjis = null; }
  }
  if (_decoderSjis) return _decoderSjis.decode(buf);
  return buf.toString('latin1');
}

function tryIndex(rawIndex, p, cmvs) {
  const index = Buffer.from(rawIndex);
  const MK = p.MasterKey, DirCount = p.DirCount, DirSize = p.DirEntriesSize, FileSize = p.FileEntriesSize;
  decryptIndexStage1(index, (MK ^ 0x3795B39A) >>> 0, index.length);
  const dec = new Decoder();
  dec.init(MK, cmvs[1]);
  dec.decode(index, 0, DirSize, 0x3A);

  const key = [
    (cmvs[0] ^ ((MK + 0x76A3BF29) >>> 0)) >>> 0,
    (cmvs[1] ^ MK) >>> 0,
    (cmvs[2] ^ ((MK + 0x10000000) >>> 0)) >>> 0,
    (cmvs[3] ^ MK) >>> 0,
  ];
  decryptIndexDirectory(index, DirSize, key, 0);

  const ds0 = index.readInt32LE(0);
  if (ds0 < 0x11 || ds0 > 0x400) return null;
  dec.init(MK, cmvs[2]);

  const base = p.IndexOffset + p.IndexSize;
  const dirs = [];
  let dirOffset = 0;
  for (let di = 0; di < DirCount; di++) {
    const dirSize = index.readInt32LE(dirOffset);
    const fileCount = index.readInt32LE(dirOffset + 4);
    const entOff = index.readInt32LE(dirOffset + 8);
    const dirKey = index.readUInt32LE(dirOffset + 0xC);
    let nameEnd = index.indexOf(0, dirOffset + 0x10);
    if (nameEnd < 0 || nameEnd > dirOffset + dirSize) nameEnd = dirOffset + dirSize;
    const dirName = decodeName(index.subarray(dirOffset + 0x10, nameEnd));

    const nxt = (di + 1 === DirCount) ? FileSize : index.readInt32LE(dirOffset + dirSize + 8);
    const curSize = nxt - entOff;
    const cur = DirSize + entOff;
    if (cur < 0 || curSize <= 0 || cur + curSize > index.length) return null;
    dec.decode(index, cur, curSize, 0x7E);
    for (let j = 0; j < 4; j++) key[j] = (cmvs[j] ^ ((dirKey + DIR_KEY_ADD[j]) >>> 0)) >>> 0;
    decryptIndexEntry(index, cur, curSize, key, INDEX_SEED, 0);

    const files = [];
    let c = cur;
    for (let j = 0; j < fileCount; j++) {
      const esize = index.readInt32LE(c);
      if (esize <= 0 || c + esize > index.length) return null;
      let nend = index.indexOf(0, c + 0x18);
      if (nend < 0 || nend > c + esize) nend = c + esize;
      const fname = decodeName(index.subarray(c + 0x18, nend));
      files.push({
        name: fname,
        dir: dirName,
        offset: Number(index.readBigUInt64LE(c + 4)) + base,
        size: index.readUInt32LE(c + 0xC),
        checksum: index.readUInt32LE(c + 0x10),
        ekey: (index.readUInt32LE(c + 0x14) + dirKey) >>> 0,
      });
      c += esize;
    }
    dirs.push({ name: dirName, key: dirKey, files });
    dirOffset += dirSize;
  }
  if (p.IsEncrypted) dec.init(cmvs[3], MK);
  return { dirs, dec };
}

function loadPack(packPath) {
  const fd = fs.openSync(packPath, 'r');
  try {
    const hdr = Buffer.alloc(0x40);
    fs.readSync(fd, hdr, 0, 0x40, 0);
    const p = readHeader(hdr);
    const raw = Buffer.alloc(p.IndexSize);
    fs.readSync(fd, raw, 0, p.IndexSize, p.IndexOffset);
    const cmvs = cmvsMd5B(p.CmvsMd5);
    const r = tryIndex(raw, p, cmvs);
    if (!r) return null;
    return { p, cmvs, dirs: r.dirs, dec: r.dec, packPath };
  } finally { fs.closeSync(fd); }
}

// ---------------- 条目解密（热循环） ----------------
function makeEntryCtx(md5, seed, table) {
  const t = table;
  const key0 = md5[1] >>> 2;
  const kb = Buffer.alloc(64);
  for (let i = 0; i < 16; i++) kb.writeUInt32LE(SECRET[i], i * 4);
  for (let i = 0; i < 64; i++) kb[i] = (key0 ^ t[kb[i]]) & 0xFF;
  const sk = new Uint32Array(16);
  for (let i = 0; i < 16; i++) sk[i] = (kb.readUInt32LE(i * 4) ^ seed) >>> 0;
  return { t, sk, md5, seed: seed >>> 0 };
}

function decryptEntryInPlace(data, ctx) {
  const t = ctx.t, sk = ctx.sk, md5 = ctx.md5, seed = ctx.seed;
  const len = data.length;
  const n4 = len >>> 2;
  let k = ENTRY_KEY_POS;
  let key = ENTRY_INIT_KEY;
  for (let n = 0, o = 0; n < n4; n++, o += 4) {
    let v = data[o] | (data[o + 1] << 8) | (data[o + 2] << 16) | (data[o + 3] << 24);
    const x = v ^ sk[(key >>> 6) & 0xF] ^ (sk[k] >>> 1);
    v = (md5[key & 3] ^ ((x - seed) >>> 0)) >>> 0;
    data[o] = v & 0xFF; data[o + 1] = (v >>> 8) & 0xFF;
    data[o + 2] = (v >>> 16) & 0xFF; data[o + 3] = (v >>> 24) & 0xFF;
    k = (k + 1) & 0xF;
    key = (key + seed + v) >>> 0;
  }
  const tail = len & 3;
  for (let n = 0; n < tail; n++) {
    const o = n4 * 4 + n;
    data[o] = t[data[o] ^ ENTRY_TAIL_KEY];
  }
}

// ---------------- 后处理 ----------------
function decryptPs2(data) {
  let key = data.readUInt32LE(12);
  const shift = (Math.floor(key / 0x100000) % 5) + 1;
  key = ((key >>> 24) + (key >>> 3)) >>> 0;
  for (let i = 0x30; i < data.length; i++) {
    const b = (key ^ ((data[i] - 0x7C) & 0xFF)) & 0xFF;
    data[i] = rotbyte_r(b, shift);
  }
}

function unpackLzss(data) {
  const frame = new Uint8Array(0x800);
  let framePos = 0x7DF;
  const unpackedSize = data.readInt32LE(0x28);
  const out = Buffer.alloc(0x30 + Math.max(unpackedSize, 0));
  data.copy(out, 0, 0, Math.min(0x30, data.length));
  let src = 0x30, dst = 0x30, ctl = 1;
  while (dst < out.length && src < data.length) {
    if (ctl === 1) { ctl = data[src] | 0x100; src++; }
    if (ctl & 1) {
      const b = data[src++];
      out[dst++] = b;
      frame[framePos] = b; framePos = (framePos + 1) & 0x7FF;
    } else {
      const lo = data[src], hi = data[src + 1]; src += 2;
      const offset = lo | ((hi & 0xE0) << 3);
      const count = (hi & 0x1F) + 2;
      for (let k = 0; k < count; k++) {
        const b = frame[(offset + k) & 0x7FF];
        out[dst++] = b;
        frame[framePos] = b; framePos = (framePos + 1) & 0x7FF;
      }
    }
    ctl >>= 1;
  }
  return out;
}

function decryptPb3(data) {
  const key1 = data[data.length - 3], key2 = data[data.length - 2];
  let src = data.length - 0x2F;
  for (let i = 8; i < 0x34; i += 2) {
    data[i] = ((data[i] ^ key1) - data[src]) & 0xFF; src++;
    data[i + 1] = ((data[i + 1] ^ key2) - data[src]) & 0xFF; src++;
  }
}

function postProcess(buf) {
  if (buf.length > 0x30 && buf[0] === 0x50 && buf[1] === 0x53 && buf[2] === 0x32 && buf[3] === 0x41) {
    decryptPs2(buf);
    return unpackLzss(buf);
  }
  if (buf.length > 0x40 && buf[0] === 0x50 && buf[1] === 0x42 && buf[2] === 0x33 && buf[3] === 0x42) {
    decryptPb3(buf);
    return buf;
  }
  return buf;
}

function magicTag(buf) {
  if (buf.length >= 4) {
    const s = buf.toString('latin1', 0, 4);
    if (s === 'PS2A' || s === 'PB3B' || s === 'OggS' || s === 'RIFF' || s === 'CPZ5' || s === 'CPZ6') return s;
    if (buf[0] === 0x89 && buf[1] === 0x50) return 'PNG';
    if (s === 'JBP1') return 'JBP1';
  }
  return 'bin';
}

function safeName(s) { return s.replace(/[\\/:]/g, '_'); }

// ---------------- Worker ----------------
if (!isMainThread) {
  const fds = new Map();
  const dirsMade = new Set();
  let stats = { files: 0, bytes: 0, magic: {}, pb3: {} };
  const flushStats = () => {
    parentPort.postMessage(stats);
    stats = { files: 0, bytes: 0, magic: {}, pb3: {} };
  };
  parentPort.on('message', (job) => {
    if (job === null) {
      for (const fd of fds.values()) fs.closeSync(fd);
      parentPort.postMessage({ bye: true });
      process.exit(0);
    }
    let fd = fds.get(job.packPath);
    if (fd === undefined) { fd = fs.openSync(job.packPath, 'r'); fds.set(job.packPath, fd); }
    const ctx = makeEntryCtx(job.md5, job.seed, job.table);
    for (const f of job.files) {
      const buf = Buffer.allocUnsafe(f.size);
      fs.readSync(fd, buf, 0, f.size, f.offset);
      decryptEntryInPlace(buf, ctx);
      const out = postProcess(buf);
      stats.files++; stats.bytes += out.length;
      const tag = magicTag(out);
      stats.magic[tag] = (stats.magic[tag] || 0) + 1;
      if (tag === 'PB3B' && out.length >= 0x28) {
        const t1 = out.readUInt16LE(0x1C), w = out.readUInt16LE(0x1E), h = out.readUInt16LE(0x20), bpp = out.readUInt16LE(0x22), t2 = out.readInt32LE(0x18) >>> 0;
        const key = `${path.basename(job.packPath, '.cpz')}:T${t1}/${bpp}bpp`;
        if (!stats.pb3[key]) stats.pb3[key] = { n: 0, sample: f.name, w, h };
        stats.pb3[key].n++;
      }
      if (job.outPaths) {
        const op = job.outPaths.get(f.name + '\u0000' + f.offset);
        if (op) {
          const dn = path.dirname(op);
          if (!dirsMade.has(dn)) { fs.mkdirSync(dn, { recursive: true }); dirsMade.add(dn); }
          fs.writeFileSync(op, out);
        }
      }
    }
    flushStats();
  });
  parentPort.postMessage({ ready: true });
  return;
}

// ---------------- 主线程 ----------------
function main() {
  const args = process.argv.slice(2);
  const flags = args.filter(a => a.startsWith('--'));
  const pos = args.filter(a => !a.startsWith('--'));
  if (pos.length < 1) { console.error('usage: node cpz_fast.js <pack_dir> [out_dir] [--only=..] [--list] [--scan] [--workers=N]'); process.exit(1); }
  const packDir = pos[0];
  const outRoot = pos[1] || path.join(process.cwd(), 'unpacked');
  let only = null, listOnly = false, scan = false, workers = Math.min(6, os.cpus().length);
  for (const fl of flags) {
    if (fl.startsWith('--only=')) only = new Set(fl.slice(7).split(',').map(s => s.trim()).filter(Boolean));
    else if (fl === '--list') listOnly = true;
    else if (fl === '--scan') scan = true;
    else if (fl.startsWith('--workers=')) workers = Math.max(1, parseInt(fl.slice(10), 10) || 1);
  }

  const packs = fs.readdirSync(packDir).filter(f => f.toLowerCase().endsWith('.cpz')).sort();
  const parsed = [];
  for (const fn of packs) {
    const stem = fn.slice(0, -4);
    if (only && !only.has(stem)) continue;
    const packPath = path.join(packDir, fn);
    const t1 = Date.now();
    const info = loadPack(packPath);
    if (!info) { console.log(`## ${fn}: INDEX FAIL`); continue; }
    const totalFiles = info.dirs.reduce((a, d) => a + d.files.length, 0);
    console.log(`## ${fn} (${(fs.statSync(packPath).size / 1048576).toFixed(1)} MB) DirCount=${info.dirs.length} files=${totalFiles}  [${Date.now() - t1} ms]`);
    if (listOnly) {
      for (const dr of info.dirs) {
        console.log(`   dir '${dr.name}' key=0x${(dr.key >>> 0).toString(16).toUpperCase().padStart(8, '0')} files=${dr.files.length}`);
        for (const f of dr.files) console.log(`     ${f.name.padEnd(32)} off=0x${f.offset.toString(16).toUpperCase().padStart(8, '0')} size=${String(f.size).padEnd(10)} chk=0x${(f.checksum >>> 0).toString(16).toUpperCase().padStart(8, '0')}`);
      }
      continue;
    }
    parsed.push({ stem, info });
  }
  if (listOnly) return;

  // 构造任务
  const allJobs = [];
  let totalBytes = 0, totalFiles = 0;
  for (const { stem, info } of parsed) {
    const multi = info.dirs.length > 1;
    const outPaths = new Map();
    const flat = [];
    for (const dr of info.dirs) {
      const sub = multi ? path.join(outRoot, stem, safeName(dr.name)) : path.join(outRoot, stem);
      for (const f of dr.files) {
        const k = (((info.p.MasterKey ^ f.ekey) + info.p.DirCount) & M) >>> 0;
        const seed = (k - ENTRY_SUB_KEY) >>> 0;
        const op = path.join(sub, safeName(f.name));
        if (!scan) outPaths.set(f.name + '\u0000' + f.offset, op);
        flat.push({ offset: f.offset, size: f.size, name: f.name, seed });
        totalBytes += f.size; totalFiles++;
      }
    }
    // 按 seed 分组任务（同 seed 的条目共享 ctx），再按 12MB 切块
    const bySeed = new Map();
    for (const f of flat) {
      if (!bySeed.has(f.seed)) bySeed.set(f.seed, []);
      bySeed.get(f.seed).push(f);
    }
    for (const [seed, files] of bySeed) {
      const CHUNK = 12 * 1024 * 1024;
      let cur = [], curBytes = 0;
      const flush = () => {
        if (!cur.length) return;
        allJobs.push({ packPath: info.packPath, md5: info.cmvs, seed, table: info.dec.table, files: cur, outPaths: scan ? null : outPaths });
        cur = []; curBytes = 0;
      };
      for (const f of files) {
        cur.push({ offset: f.offset, size: f.size, name: f.name });
        curBytes += f.size;
        if (curBytes >= CHUNK) flush();
      }
      flush();
    }
  }
  console.log(`\n总计 ${totalFiles} 文件, ${(totalBytes / 1048576).toFixed(1)} MB -> ${scan ? '(scan only)' : outRoot}`);

  const nW = Math.min(workers, allJobs.length);
  const statsAll = { files: 0, bytes: 0, magic: {}, pb3: {} };
  let next = 0, done = 0;
  const tStart = Date.now();
  let lastPrint = 0;

  function dispatch(w) {
    if (next >= allJobs.length) { w.postMessage(null); return; }
    w.postMessage(allJobs[next++]);
  }
  function finish() {
    const el = ((Date.now() - tStart) / 1000).toFixed(1);
    console.log(`\nDONE: ${statsAll.files} files, ${(statsAll.bytes / 1048576).toFixed(1)} MB, ${el}s`);
    console.log('magic:', JSON.stringify(statsAll.magic));
    if (Object.keys(statsAll.pb3).length) console.log('pb3 types:', JSON.stringify(statsAll.pb3, null, 1));
  }

  for (let i = 0; i < nW; i++) {
    const w = new Worker(__filename);
    w.on('message', (msg) => {
      if (msg.ready) { dispatch(w); return; }
      if (msg.bye) return;
      statsAll.files += msg.files; statsAll.bytes += msg.bytes;
      for (const k in msg.magic) statsAll.magic[k] = (statsAll.magic[k] || 0) + msg.magic[k];
      for (const k in msg.pb3) {
        if (!statsAll.pb3[k]) statsAll.pb3[k] = { ...msg.pb3[k], n: 0 };
        statsAll.pb3[k].n += msg.pb3[k].n;
      }
      if (Date.now() - lastPrint > 3000) {
        lastPrint = Date.now();
        console.log(`  ... ${statsAll.files}/${totalFiles} files, ${(statsAll.bytes / 1048576).toFixed(0)} MB, ${((Date.now() - tStart) / 1000).toFixed(1)}s`);
      }
      dispatch(w);
    });
    w.on('error', (e) => { console.error('worker error', e); process.exit(1); });
    w.on('exit', () => { done++; if (done === nW) finish(); });
  }
}

if (isMainThread) main();
