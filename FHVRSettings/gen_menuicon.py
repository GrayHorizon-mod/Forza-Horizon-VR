# gen_menuicon.py - writes ghmenuicon.h (the headset menu's header icon) from res\grayhorizon_256.png (2026-12-11).
# Run from FHVRSettings, then copy ghmenuicon.h into each mod folder beside ghmenudraw.inc.
from PIL import Image
N = 60
s = Image.open('res/grayhorizon_256.png').convert('RGBA').resize((N, N), Image.LANCZOS)
px = [s.getpixel((x, y)) for y in range(N) for x in range(N)]
out = ["// ghmenuicon.h - the GrayHorizon Settings icon (res\\grayhorizon_256.png) for the headset menu's header, %dx%d," % (N, N),
       '// 0xAARRGGBB, not premultiplied. Made by gen_menuicon.py from FHVRSettings (2026-12-11).',
       '#pragma once', 'const int kGhMenuIconN = %d;' % N, 'const unsigned int kGhMenuIcon[%d] = {' % (N * N)]
for i in range(0, len(px), 8):
    out.append('    ' + ', '.join('0x%02X%02X%02X%02X' % (a, r, g, b) for r, g, b, a in px[i:i + 8]) + ',')
out.append('};')
open('ghmenuicon.h', 'w', newline='\r\n').write('\n'.join(out) + '\n')
