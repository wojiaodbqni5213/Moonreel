import json, sys, base64, urllib.request, os

repo = 'Shizuku-in/cmvs-rs'
ref = 'main'
outdir = 'G:/VGEmu/ref/cmvs_rs2/'
os.makedirs(outdir, exist_ok=True)

for path in sys.argv[1:]:
    url = 'https://api.github.com/repos/%s/contents/%s?ref=%s' % (repo, path, ref)
    req = urllib.request.Request(url, headers={'User-Agent': 'curl/8.0', 'Accept': 'application/vnd.github+json'})
    try:
        with urllib.request.urlopen(req, timeout=120) as r:
            data = json.loads(r.read())
    except Exception as e:
        print('FAIL', path, e)
        continue
    if isinstance(data, list):
        print('DIR', path)
        continue
    raw = base64.b64decode(data['content'])
    name = path.replace('/', '_')
    open(outdir + name, 'wb').write(raw)
    print('OK', path, len(raw))
