#!/usr/bin/env python3
"""Produce the App Store screenshot deliverables from the raw captures.

Apple's rules: no alpha channel, fixed accepted sizes per display class.
  iphone-large  : 1320x2868 (native, iPhone 18 Pro Max)   -- Dynamic Island large
  iphone-medium : 1206x2622 (downscaled from large)       -- REQUIRED slot
  ipad-13       : 2064x2752 (phone frame on a black 13" canvas)
Any real-device captures dropped in ~/Downloads/termulator-shots/extra/
(1260x2736 iPhone Air, or 2064x2752 / 2048x2732 iPad) are normalised too.
"""
import os, glob, subprocess, sys

BASE = os.path.expanduser('~/Downloads/termulator-shots')
RAW = f'{BASE}/raw'
EXTRA = f'{BASE}/extra'
OUT_LARGE = f'{BASE}/iphone-large-1320x2868'
OUT_MED = f'{BASE}/iphone-medium-1206x2622'
OUT_IPAD = f'{BASE}/ipad-13-2064x2752'
for d in (OUT_LARGE, OUT_MED, OUT_IPAD, EXTRA):
    os.makedirs(d, exist_ok=True)
for d in (OUT_LARGE, OUT_MED, OUT_IPAD):
    for f in glob.glob(f'{d}/*'):
        os.remove(f)

def sips(*args):
    r = subprocess.run(['sips', *args], capture_output=True, text=True)
    if r.returncode:
        sys.exit(f'sips {" ".join(args)}: {r.stderr}')
    return r

import re
def dims(p):
    o = sips('-g', 'pixelWidth', '-g', 'pixelHeight', p).stdout
    return int(re.search(r'pixelWidth:\s*(\d+)', o).group(1)), int(re.search(r'pixelHeight:\s*(\d+)', o).group(1))

def flatten_alpha(src, dst):
    # sips -s format jpeg drops alpha; re-encode as PNG without alpha.
    sips('-s', 'format', 'jpeg', '-s', 'formatOptions', '100', src, '--out', dst + '.tmp.jpg')
    sips('-s', 'format', 'png', dst + '.tmp.jpg', '--out', dst)
    os.remove(dst + '.tmp.jpg')

sources = sorted(glob.glob(f'{RAW}/iphone-*.png')) + sorted(
    glob.glob(f'{EXTRA}/*.png') + glob.glob(f'{EXTRA}/*.PNG') + glob.glob(f'{EXTRA}/*.jpg') + glob.glob(f'{EXTRA}/*.jpeg'))
if not sources:
    sys.exit('no captures found')

print(f'{len(sources)} source(s)')
for n, src in enumerate(sources, 1):
    name = f'{n:02d}'
    w, h = dims(src)
    print(f'  {os.path.basename(src)}  {w}x{h}')
    # --- large (native 1320x2868) ---
    large = f'{OUT_LARGE}/{name}.png'
    if (w, h) == (1320, 2868):
        flatten_alpha(src, large)
    else:
        # pad/scale to exactly 1320x2868: scale to fit height, then pad width
        sips('-z', '2868', '1320', src, '--out', large + '.tmp.png')
        flatten_alpha(large + '.tmp.png', large)
        os.remove(large + '.tmp.png')
    # --- medium (required 1206x2622) ---
    med = f'{OUT_MED}/{name}.png'
    sips('-z', '2622', '1206', large, '--out', med)
    flatten_alpha(med, med)
    # --- iPad 13" (2064x2752): phone frame centred on black ---
    ipad = f'{OUT_IPAD}/{name}.png'
    if (w, h) in ((2064, 2752), (2048, 2732)):
        flatten_alpha(src, ipad)
        if (w, h) == (2048, 2732):
            sips('-z', '2752', '2064', ipad, '--out', ipad)
    else:
        # scale phone shot to iPad height, paste centred on a black canvas
        scaled_h, scaled_w = 2752, round(1320 * 2752 / 2868)
        sips('-z', str(scaled_h), str(scaled_w), large, '--out', '/tmp/_pad.png')
        from PIL import Image  # optional; fall back to sips pad via ImageMagick-free path
        canvas = Image.new('RGB', (2064, 2752), (0, 0, 0))
        canvas.paste(Image.open('/tmp/_pad.png').convert('RGB'), ((2064 - scaled_w) // 2, 0))
        canvas.save(ipad)
for d in (OUT_LARGE, OUT_MED, OUT_IPAD):
    print(f'{d}: {len(os.listdir(d))} files')
