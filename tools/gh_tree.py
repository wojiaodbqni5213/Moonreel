import json, sys, urllib.request, base64

def get(url):
    req = urllib.request.Request(url, headers={'User-Agent': 'curl/8.0', 'Accept': 'application/vnd.github+json'})
    with urllib.request.urlopen(req, timeout=60) as r:
        return r.read()

repo = sys.argv[1]
ref = sys.argv[2] if len(sys.argv) > 2 else 'main'
data = json.loads(get(f'https://api.github.com/repos/{repo}/git/trees/{ref}?recursive=1'))
for it in data.get('tree', []):
    if it['type'] == 'blob':
        print(it['path'], it.get('size', 0))
