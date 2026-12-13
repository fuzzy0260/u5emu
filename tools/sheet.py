import sys, glob, os
from PIL import Image, ImageDraw
d = sys.argv[1]
fs = sorted(glob.glob(os.path.join(d, '*.png')), key=lambda p: (not os.path.basename(p).startswith('start'), p))
fs = [f for f in fs if not f.endswith('sheet.png')]
cols = 3; W, H = 256, 128
c = Image.new('L', (cols * (W + 8), ((len(fs) + cols - 1) // cols) * (H + 22)), 60)
dr = ImageDraw.Draw(c)
for i, p in enumerate(fs):
    x, y = (i % cols) * (W + 8), (i // cols) * (H + 22)
    c.paste(Image.open(p).resize((W, H)), (x, y + 18)); dr.text((x + 2, y + 3), os.path.basename(p)[:-4], fill=255)
c.save(os.path.join(d, 'sheet.png'))
