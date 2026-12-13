"""Display panel models fed by the LCDIF (8080 bus: D/C flag + bytes).

Recorder keeps the raw command/data stream so the controller type and the
frame geometry can be worked out from what the firmware actually sends.

The YP-U5 OLED is a 4-bit grayscale controller (SSD1325-style command set):
  remap A0 54 -> vertical address increment, so a frame of 4096 bytes is
  32 columns x 128 rows written column by column, 2 pixels per byte (low
  nibble first). The glass is mounted rotated: on screen it is 128 x 64,
  screen x = controller row, screen y = controller pixel column.
"""

W, H = 128, 64
FRAME = 4096


def decode(frame):
    """4096 controller bytes -> 128x64 list of rows of 0..15 levels."""
    img = [[0] * W for _ in range(H)]
    for k, v in enumerate(frame[:FRAME]):
        c, r = divmod(k, 128)
        img[2 * c][r] = v & 15
        img[2 * c + 1][r] = v >> 4
    return img


def to_image(frame, scale=4):
    from PIL import Image
    im = Image.new('L', (W, H))
    im.putdata([v * 17 for row in decode(frame) for v in row])
    return im.resize((W * scale, H * scale), Image.NEAREST) if scale != 1 else im


class Recorder:
    def __init__(self, keep=4000):
        self.runs = []          # [(dc, bytearray)] merged while dc stays the same
        self.keep = keep; self.total = [0, 0]
        self.frames = []        # (t, bytes) every complete 4096-byte frame

    def feed(self, dc, data):
        self.total[dc] += len(data)
        if self.runs and self.runs[-1][0] == dc and len(self.runs[-1][1]) < 1 << 20:
            self.runs[-1][1].extend(data)
        else:
            if self.runs and self.runs[-1][0] == 1 and len(self.runs[-1][1]) == FRAME:
                self._frame(bytes(self.runs[-1][1]))
            self.runs.append((dc, bytearray(data)))
            if len(self.runs) > self.keep: del self.runs[:len(self.runs) - self.keep]

    def _frame(self, b):
        if not self.frames or self.frames[-1] != b:   # keep only changes
            self.frames.append(b)

    def flush(self):
        if self.runs and self.runs[-1][0] == 1 and len(self.runs[-1][1]) == FRAME:
            self._frame(bytes(self.runs[-1][1]))
        return self.frames

    def save(self, folder, scale=4, gif=True):
        """Write every distinct frame as PNG (+ an animated GIF). Returns paths."""
        import os
        os.makedirs(folder, exist_ok=True)
        fr = self.flush(); out = []
        ims = [to_image(f, scale) for f in fr]
        for i, im in enumerate(ims):
            p = os.path.join(folder, f'frame_{i:03d}.png'); im.save(p); out.append(p)
        if gif and len(ims) > 1:
            p = os.path.join(folder, 'screen.gif')
            ims[0].save(p, save_all=True, append_images=ims[1:], duration=150, loop=0)
            out.append(p)
        return out

    def summary(self, n=40):
        out = [f"panel: {self.total[0]} command bytes, {self.total[1]} data bytes, "
               f"{len(self.runs)} runs, {len(self.flush())} distinct frames"]
        for dc, b in self.runs[:n]:
            out.append(f"  {'D' if dc else 'C'} {len(b):6}  {b[:24].hex(' ')}{' ...' if len(b) > 24 else ''}")
        return '\n'.join(out)
