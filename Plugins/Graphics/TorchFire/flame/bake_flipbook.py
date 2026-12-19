"""TorchFire's flame flipbook, step 2: packs torch_flame.py's frames into the textures TorchFire embeds.

  python bake_flipbook.py <frames dir>

Writes, next to this script's plugin: Flame.bc3 (8x8 frames of 128x256, BC3: premultiplied colour, coverage; packed
with DirectXTex's texconv, path in TEXCONV or on PATH) and Motion.rg8 (half that resolution, RG8: each pixel's motion
to the next frame, in full-size frame texels, 128 = none, 1 = 1/8 texel),
in RenderLayer's upload order. The loop: the last frames cross-fade into the first so the book repeats without a jump.
Our own work, released under CC0 1.0 (public domain), as is everything it produces.
"""
import os
import subprocess
import sys
import tempfile
from pathlib import Path

import cv2
import numpy as np

SRC = Path(sys.argv[1])
OUT = Path(__file__).resolve().parents[1]
GRID, FW, FH = 8, 128, 256
COUNT = GRID * GRID
BLEND = 12  # frames the loop's seam is cross-faded over
MOTION_SCALE = 8.0

files = sorted(SRC.glob("frame_*.png"))
take = files[-(COUNT + BLEND):]
if len(take) < COUNT + BLEND:
    sys.exit(f"need {COUNT + BLEND} frames, found {len(files)}")
raw = [cv2.cvtColor(cv2.imread(str(p)), cv2.COLOR_BGR2RGB).astype(np.float32) / 255.0 for p in take]
# Cropped to what any frame lights (rows from the highest lit pixel to the base; centred columns at the frame's 1:2).
lit = np.max([f.max(axis=2) for f in raw], axis=0) > 0.03
rows, cols = np.nonzero(lit)
bottom = min(int(rows.max()) + 4, lit.shape[0])
top = max(int(rows.min()) - 8, 0)
height = bottom - top
width = height // 2
centre = (int(cols.min()) + int(cols.max())) // 2
left = max(centre - width // 2, 0)
raw = [cv2.resize(f[top:bottom, left:left + width], (FW, FH), interpolation=cv2.INTER_AREA) for f in raw]
print(f"crop rows {top}-{bottom}, columns {left}-{left + width}")

# The loop: frame i of the book is the sim's frame i, the first BLEND of them faded with the BLEND after the book.
frames = []
for i in range(COUNT):
    f = raw[i]
    if i < BLEND:
        w = (i + 0.5) / BLEND
        f = f * w + raw[COUNT + i] * (1.0 - w)
    frames.append(f)

colour = np.zeros((GRID * FH, GRID * FW, 4), np.uint8)
motion = np.zeros((GRID * FH // 2, GRID * FW // 2, 2), np.uint8)
grey = [cv2.cvtColor((f * 255).astype(np.uint8), cv2.COLOR_RGB2GRAY) for f in frames]
for i, f in enumerate(frames):
    r, c = divmod(i, GRID)
    # Lit on black: the colour is premultiplied, the coverage its brightest channel (an emitter hides what is behind it
    # as much as it shines).
    a = np.clip(f.max(axis=2) * 1.15, 0.0, 1.0)
    colour[r * FH:(r + 1) * FH, c * FW:(c + 1) * FW, :3] = (np.clip(f, 0, 1) * 255 + 0.5).astype(np.uint8)
    colour[r * FH:(r + 1) * FH, c * FW:(c + 1) * FW, 3] = (a * 255 + 0.5).astype(np.uint8)
    # Motion to the next frame (Farneback optical flow), for blending frames along it.
    flow = cv2.calcOpticalFlowFarneback(grey[i], grey[(i + 1) % COUNT], None, 0.5, 3, 15, 3, 5, 1.2, 0)
    m = np.clip(cv2.resize(flow, (FW // 2, FH // 2), interpolation=cv2.INTER_AREA) * MOTION_SCALE + 128.0, 0, 255)
    motion[r * FH // 2:(r + 1) * FH // 2, c * FW // 2:(c + 1) * FW // 2] = (m + 0.5).astype(np.uint8)

with tempfile.TemporaryDirectory() as tmp:
    png = Path(tmp) / "Flame.png"
    cv2.imwrite(str(png), cv2.cvtColor(colour, cv2.COLOR_RGBA2BGRA))
    subprocess.run([os.environ.get("TEXCONV", "texconv"), "-nologo", "-y", "-dx9", "-f", "BC3_UNORM", "-m", "1", "-o", tmp, str(png)],
                   check=True, stdout=subprocess.DEVNULL)
    dds = (Path(tmp) / "Flame.dds").read_bytes()
blocks = dds[128:]  # past the legacy DDS header: the blocks, in RenderLayer's upload order
assert len(blocks) == colour.shape[0] * colour.shape[1], len(blocks)
(OUT / "Flame.bc3").write_bytes(blocks)
(OUT / "Motion.rg8").write_bytes(motion.tobytes())
cv2.imwrite(str(SRC / "flipbook_preview.png"), cv2.cvtColor(colour[..., :3], cv2.COLOR_RGB2BGR))
print(f"Flame.bc3 {colour.shape}, Motion.rg8 {motion.shape}, max motion {np.abs(motion.astype(int) - 128).max() / MOTION_SCALE:.1f} px")
