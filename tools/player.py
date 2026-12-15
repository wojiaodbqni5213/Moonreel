#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
VGEmu 桌面壳原型（渲染 + 音频 + 输入的最小球）
- 窗口 1280x720，等比 letterbox
- 点左键下一张，右键上一张，ESC 退出
- 自动播 data/music 下的 bgm
--snap N  无窗口渲染 N 帧后截图存盘（用于自动化验证）
"""
import os, sys, glob, time
os.environ.setdefault('PYGAME_HIDE_SUPPORT_PROMPT', '1')

import pygame

GAME = r'D:\幸福噩梦\ハピメア'
W, H = 1280, 720


def collect_images():
    out = []
    for p in glob.glob(os.path.join(GAME, 'mai', 'pic', '*.mai')):
        out.append(p)
    return sorted(out)


def letterbox(surf, w, h):
    iw, ih = surf.get_size()
    s = min(w / iw, h / ih)
    nw, nh = int(iw * s), int(ih * s)
    scaled = pygame.transform.smoothscale(surf, (nw, nh))
    canvas = pygame.Surface((w, h))
    canvas.fill((16, 17, 22))
    canvas.blit(scaled, ((w - nw) // 2, (h - nh) // 2))
    return canvas


def main():
    snap = None
    if '--snap' in sys.argv:
        snap = int(sys.argv[sys.argv.index('--snap') + 1])
        os.environ['SDL_VIDEODRIVER'] = 'dummy'
        os.environ['SDL_AUDIODRIVER'] = 'dummy'

    pygame.init()
    screen = pygame.display.set_mode((W, H))
    pygame.display.set_caption('VGEmu prototype')
    clock = pygame.time.Clock()

    images = collect_images()
    print(f"{len(images)} 张图可用")
    idx = 0
    cur = None

    # 音频
    bgm = None
    musics = sorted(glob.glob(os.path.join(GAME, 'data', 'music', '*.ogg')))
    if musics:
        try:
            pygame.mixer.init()
            pygame.mixer.music.load(musics[0])
            pygame.mixer.music.set_volume(0.5)
            pygame.mixer.music.play(-1)
            bgm = os.path.basename(musics[0])
            print("BGM:", bgm)
        except Exception as e:
            print("audio fail:", e)

    def load(i):
        try:
            return pygame.image.load(images[i]).convert_alpha()
        except Exception as e:
            print("load fail", images[i], e)
            return None

    cur = load(idx)
    frame = 0
    running = True
    while running:
        for e in pygame.event.get():
            if e.type == pygame.QUIT:
                running = False
            elif e.type == pygame.KEYDOWN and e.key == pygame.K_ESCAPE:
                running = False
            elif e.type == pygame.MOUSEBUTTONDOWN:
                if e.button == 1:
                    idx = (idx + 1) % len(images)
                elif e.button == 3:
                    idx = (idx - 1) % len(images)
                cur = load(idx)

        if cur:
            screen.blit(letterbox(cur, W, H), (0, 0))
            pygame.display.flip()

        frame += 1
        if snap and frame >= snap:
            pygame.image.save(screen, r'G:\VGEmu\out\player_snap.png')
            print("saved player_snap.png")
            running = False
        clock.tick(60)

    pygame.quit()


if __name__ == '__main__':
    main()
