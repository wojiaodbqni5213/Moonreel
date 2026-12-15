import os, glob
from PIL import Image

SRC = r'D:\幸福噩梦\ハピメア\mai\pic'
OUT = r'G:\VGEmu\out'
os.makedirs(OUT, exist_ok=True)

files = sorted(glob.glob(os.path.join(SRC, '*.mai')), key=os.path.getsize, reverse=True)
print("=== 尺寸一览 ===")
info = []
for f in files[:15]:
    try:
        im = Image.open(f)
        info.append((os.path.basename(f), im.size, im.mode))
        print(f"  {os.path.basename(f):<28} {im.size[0]:>5}x{im.size[1]:<5} {im.mode}")
    except Exception as e:
        print(f"  {os.path.basename(f)} -> {e}")

# 合成一张假游戏画面
W, H = 1280, 720
canvas = Image.new('RGBA', (W, H), (24, 26, 34, 255))

def load(name):
    p = os.path.join(SRC, name + '.pb3.mai')
    return Image.open(p).convert('RGBA') if os.path.exists(p) else None

# 底板：拿最大的那张铺满（等比裁切）
base = None
for cand in ['message_ara00', 'title_chip', 'scene_chip']:
    im = load(cand)
    if im and im.size[0] >= 400:
        base = im
        print(f"\n底板用 {cand} {im.size}")
        break

if base:
    scale = max(W / base.width, H / base.height)
    nb = base.resize((int(base.width * scale), int(base.height * scale)), Image.LANCZOS)
    left = (nb.width - W) // 2
    top = (nb.height - H) // 2
    canvas.paste(nb.crop((left, top, left + W, top + H)), (0, 0))

# 叠一个对话框底
dlg = Image.new('RGBA', (W - 160, 150), (0, 0, 0, 190))
canvas.alpha_composite(dlg, (80, H - 190))

# 叠一点 UI 素材
for i, cand in enumerate(['load_chip', 'save_chip']):
    im = load(cand)
    if im:
        im.thumbnail((260, 260), Image.LANCZOS)
        canvas.alpha_composite(im, (80 + i * 280, H - 360))

out = os.path.join(OUT, 'demo_frame.png')
canvas.convert('RGB').save(out)
print("saved", out)
