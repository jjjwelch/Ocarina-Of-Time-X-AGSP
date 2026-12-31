#!/usr/bin/env python3
"""sheet.py OUT.png COLUMNS WIDTH PICTURES... -- the pictures side by side."""
import sys
from PIL import Image
out, cols, w = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]); ims = [Image.open(f).convert('RGB') for f in sys.argv[4:]]
h = w * ims[0].height // ims[0].width; s = Image.new('RGB', (cols * w, (len(ims) + cols - 1) // cols * h))
for i, m in enumerate(ims): s.paste(m.resize((w, h)), (i % cols * w, i // cols * h))
s.save(out)
