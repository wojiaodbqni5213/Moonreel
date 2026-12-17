#!/usr/bin/env python3
# VGEmu — 当 github.com:443 被本机网络/DNS 干扰无法 `git push` 时，改用 GitHub Git Data API
# （api.github.com 可直连）把“本地工作树/HEAD 与远端 main 的差异”推成一个远端提交。
# 用法：GH_TOKEN=ghp_xxx python tools/git_push_api.py
# 说明：远端提交为单提交快照（SHA 与本地不同，树内容一致）；github.com 恢复后
#   本地执行 `git fetch origin main && git reset --soft origin/main` 对齐历史。
import base64, hashlib, json, os, subprocess, sys, urllib.request, urllib.error

TOKEN = os.environ.get('GH_TOKEN') or os.environ.get('GH_TOK')
REPO = os.environ.get('GH_REPO', 'wojiaodbqni5213/VGEmu')
BRANCH = os.environ.get('GH_BRANCH', 'main')
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
API = 'https://api.github.com'
GIT = ['git', '-C', ROOT, '-c', 'core.quotepath=false']


def api(method, path, body=None):
    data = json.dumps(body).encode() if body is not None else None
    req = urllib.request.Request(API + path, data=data, method=method, headers={
        'Authorization': 'Bearer ' + TOKEN,
        'Accept': 'application/vnd.github+json',
        'Content-Type': 'application/json',
        'User-Agent': 'vgemu-push',
    })
    try:
        with urllib.request.urlopen(req, timeout=60) as r:
            txt = r.read().decode()
            return json.loads(txt) if txt else {}
    except urllib.error.HTTPError as e:
        print('HTTP', e.code, e.read().decode()[:500]); sys.exit(1)


def blob_sha(content: bytes) -> str:
    return hashlib.sha1(b'blob %d\0' % len(content) + content).hexdigest()


def main():
    if not TOKEN:
        print('missing GH_TOKEN / GH_TOK'); sys.exit(1)
    ref = api('GET', '/repos/%s/git/ref/heads/%s' % (REPO, BRANCH))
    remote_sha = ref['object']['sha']
    parent = api('GET', '/repos/%s/git/commits/%s' % (REPO, remote_sha))
    rtree = api('GET', '/repos/%s/git/trees/%s?recursive=1' % (REPO, parent['tree']['sha']))
    remote = {x['path']: x['sha'] for x in rtree.get('tree', []) if x.get('type') == 'blob'}
    print('remote', BRANCH, remote_sha[:8], 'files', len(remote))
    local_files = subprocess.check_output(GIT + ['ls-files', '-z']).decode('utf-8').split('\0')
    local_files = [f for f in local_files if f]
    tree, changed = [], 0
    local_set = set()
    for f in local_files:
        local_set.add(f)
        content = open(os.path.join(ROOT, f), 'rb').read()
        sha = blob_sha(content)
        if remote.get(f) == sha:
            continue
        blob = api('POST', '/repos/%s/git/blobs' % REPO,
                   {'content': base64.b64encode(content).decode(), 'encoding': 'base64'})
        print('blob', f, len(content), blob['sha'][:8])
        tree.append({'path': f, 'mode': '100644', 'type': 'blob', 'sha': blob['sha']})
        changed += 1
    for f in remote:
        if f not in local_set:
            tree.append({'path': f, 'mode': '100644', 'type': 'blob', 'sha': None})
            changed += 1
    if not changed:
        print('nothing to push'); return
    new_tree = api('POST', '/repos/%s/git/trees' % REPO, {'base_tree': parent['tree']['sha'], 'tree': tree})
    msg = subprocess.check_output(GIT + ['log', '-1', '--format=%B']).decode('utf-8', 'replace').strip()
    commit = api('POST', '/repos/%s/git/commits' % REPO,
                 {'message': msg, 'tree': new_tree['sha'], 'parents': [remote_sha]})
    print('new commit', commit['sha'])
    upd = api('PATCH', '/repos/%s/git/refs/heads/%s' % (REPO, BRANCH),
              {'sha': commit['sha'], 'force': False})
    print('updated', BRANCH, '->', upd['object']['sha'])


if __name__ == '__main__':
    main()
