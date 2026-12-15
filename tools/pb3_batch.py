#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
批量把解包出来的 .pb3 转成 .png（多进程）
- Type 6/8 需要同目录底图，底图解码结果在进程内缓存
用法:
    python pb3_batch.py <输入根目录> <输出根目录> [--workers=8] [--only=bg,chip] [--limit=N]
输出:
    <输出根目录>/<相对路径去 .pb3>.png
"""
import os, sys, time, struct, traceback
import multiprocessing as mp

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import pb3_decode as P

_base_cache = {}
_base_cache_order = []
BASE_CACHE_MAX = 10


def decode_file(path):
    data = open(path, 'rb').read()
    meta = P.read_meta(data)
    typ = meta['type']
    if typ in (6, 8):
        bname = P.v6_base_name(data)
        key = (os.path.dirname(path), bname)
        if key in _base_cache:
            bw, bh, bbuf, _ = _base_cache[key]
        else:
            bpath = os.path.join(os.path.dirname(path), bname)
            bdata = open(bpath, 'rb').read()
            bw, bh, bbuf, _ = P.decode_pb3(bdata, None)
            _base_cache[key] = (bw, bh, bbuf, True)
            _base_cache_order.append(key)
            while len(_base_cache_order) > BASE_CACHE_MAX:
                _base_cache.pop(_base_cache_order.pop(0), None)
        if bw != meta['width'] or bh != meta['height']:
            raise ValueError(f'base {bname} size {bw}x{bh} != {meta["width"]}x{meta["height"]}')
        out = P.unpack_v6(data, meta, bbuf)
        return meta['width'], meta['height'], out, True
    return P.decode_pb3(data, None)


def work(job):
    src, dst = job
    try:
        w, h, buf, has_alpha = decode_file(src)
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        P.write_png(dst, w, h, buf, has_alpha)
        return (src, True, w, h, has_alpha, '')
    except Exception as e:
        return (src, False, 0, 0, False, f'{type(e).__name__}: {e}')


def main():
    args = [a for a in sys.argv[1:] if not a.startswith('--')]
    flags = [a for a in sys.argv[1:] if a.startswith('--')]
    if len(args) < 2:
        print(__doc__); return
    in_root, out_root = args[0], args[1]
    workers = 8
    only = None
    limit = 0
    for fl in flags:
        if fl.startswith('--workers='): workers = int(fl.split('=', 1)[1])
        elif fl.startswith('--only='): only = set(x.strip() for x in fl.split('=', 1)[1].split(',') if x.strip())
        elif fl.startswith('--limit='): limit = int(fl.split('=', 1)[1])

    jobs = []
    for dirpath, dirnames, filenames in os.walk(in_root):
        rel = os.path.relpath(dirpath, in_root)
        top = rel.split(os.sep)[0]
        if only and top not in only:
            continue
        for fn in sorted(filenames):
            if fn.lower().endswith('.pb3'):
                src = os.path.join(dirpath, fn)
                dst = os.path.join(out_root, os.path.splitext(rel and os.path.join(rel, fn) or fn)[0] + '.png')
                jobs.append((src, dst))
    jobs.sort()
    if limit: jobs = jobs[:limit]
    print(f'{len(jobs)} pb3 files -> {out_root}  workers={workers}', flush=True)
    t0 = time.time()
    ok = fail = 0
    fails = []
    with mp.Pool(workers) as pool:
        for i, (src, success, w, h, alpha, err) in enumerate(pool.imap_unordered(work, jobs, chunksize=4), 1):
            if success: ok += 1
            else:
                fail += 1
                fails.append((src, err))
            if i % 200 == 0 or i == len(jobs):
                el = time.time() - t0
                print(f'  {i}/{len(jobs)} ok={ok} fail={fail} {el:.0f}s ({i/max(el,0.1):.1f}/s)', flush=True)
    print(f'DONE ok={ok} fail={fail} in {time.time()-t0:.0f}s')
    for src, err in fails[:40]:
        print('  FAIL', src, err)

if __name__ == '__main__':
    main()
