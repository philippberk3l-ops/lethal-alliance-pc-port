#!/usr/bin/env python3
"""Make a local HD texture pack from this port's own texture dumps.

1. Dump: in PowerShell, $env:NATIVE_DUMP_TEX = "all", then play. Every texture the game uses is saved
   once to textures_dump\\, named after a fingerprint of its pixels (tex_<hash>_f<format>_<w>x<h>.bmp).
2. Upscale:  python -I LethalAlliancePC_update\\tools\\upscale_textures.py
   writes the bigger copies to textures\\, where the game finds them at the next start.

Two ways to upscale:
- Lanczos (default, needs Pillow and numpy): sharper resampling, no new detail.
- An AI super-resolution model in ONNX format (--model FILE.onnx, needs onnxruntime), for example a
  Real-ESRGAN x4 export. It runs on the processor only (CPUExecutionProvider), never the graphics
  card, in tiles so memory stays small. The model's own factor (usually 4) is used, then --scale
  sets the final size.

Alpha (transparency) is always upscaled with Lanczos on its own and kept sharp where the original was
fully on or off, so cut-out edges (grates, foliage, hair cards) stay clean. Files already in the output
folder are skipped, so a dump can grow and the tool be run again. Everything stays beside your game: the
pictures come from your own ISO and are not part of the port.
"""
import argparse
import struct
import sys
import time
from pathlib import Path


def bar(done, total, t0, width=30):
    f = done / total if total else 1
    el = time.time() - t0
    eta = el / f - el if f > 0 else 0
    sys.stdout.write(f"\r[{'#' * int(width * f):<{width}}] {done}/{total}  {el:5.0f}s  about {eta:4.0f}s left ")
    sys.stdout.flush()


def load_bmp(path):
    """The port's 32-bit BMP dump as an RGBA image. Not Image.open: for plain 32-bit BMPs Pillow drops
    the alpha byte, and every see-through texture (HUD frames, shadows, fonts) would come out solid."""
    import numpy as np
    from PIL import Image
    d = path.read_bytes()
    off, = struct.unpack_from("<I", d, 10)
    w, h = struct.unpack_from("<ii", d, 18)
    bpp, comp = struct.unpack_from("<HI", d, 28)
    if d[:2] != b"BM" or bpp != 32 or comp != 0:
        with Image.open(path) as im:
            return im.convert("RGBA")
    px = np.frombuffer(d, np.uint8, w * abs(h) * 4, off).reshape(abs(h), w, 4)
    if h > 0:
        px = px[::-1]
    return Image.fromarray(px[..., [2, 1, 0, 3]].copy(), "RGBA")


def repeats(a, axis):
    """True when the picture carries on from one edge to the opposite one, as floors and walls do."""
    import numpy as np
    a = np.moveaxis(a, axis, 0)
    inner = np.abs(np.diff(a, axis=0)).mean()
    return np.abs(a[0] - a[-1]).mean() <= 1.6 * inner + 0.01


def pad_edges(a, pad):
    """Edges for the upscaler to look past: the opposite side for repeating pictures, else the edge itself.
    Without this each copy of a repeating texture ends in a visible seam."""
    import numpy as np
    for axis in (0, 1):
        n = [(0, 0)] * a.ndim
        n[axis] = (pad, pad)
        a = np.pad(a, n, mode="wrap" if repeats(a, axis) else "edge")
    return a


class OnnxUpscaler:
    def __init__(self, path, tile=128, threads=0):
        import onnxruntime as ort
        so = ort.SessionOptions()
        so.intra_op_num_threads = threads
        self.s = ort.InferenceSession(str(path), so, providers=["CPUExecutionProvider"])
        self.inp = self.s.get_inputs()[0].name
        self.tile = tile
        self.factor = None

    def run(self, rgb):
        """rgb: float32 HxWx3 in 0..1 -> upscaled float32 array."""
        import numpy as np
        h, w, _ = rgb.shape
        t, pad = self.tile, 8
        out = None
        for y0 in range(0, h, t):
            for x0 in range(0, w, t):
                y1, x1 = min(y0 + t, h), min(x0 + t, w)
                ya, xa, yb, xb = max(y0 - pad, 0), max(x0 - pad, 0), min(y1 + pad, h), min(x1 + pad, w)
                tile = np.ascontiguousarray(rgb[ya:yb, xa:xb].transpose(2, 0, 1)[None])
                r = self.s.run(None, {self.inp: tile})[0][0].transpose(1, 2, 0)
                if self.factor is None:
                    self.factor = r.shape[0] // (yb - ya)
                k = self.factor
                if out is None:
                    out = np.zeros((h * k, w * k, 3), np.float32)
                out[y0 * k:y1 * k, x0 * k:x1 * k] = r[(y0 - ya) * k:(y0 - ya + y1 - y0) * k, (x0 - xa) * k:(x0 - xa + x1 - x0) * k]
        return np.clip(out, 0, 1)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("source", nargs="?", type=Path, default=Path("textures_dump"),
                    help="folder made by NATIVE_DUMP_TEX=all (default: ./textures_dump)")
    ap.add_argument("--output", type=Path, default=Path("textures"), help="the game's texture folder (default: ./textures)")
    ap.add_argument("--scale", type=int, choices=(2, 3, 4), default=2, help="final size factor (default: 2)")
    ap.add_argument("--model", type=Path, help="an ONNX super-resolution model (runs on the processor)")
    ap.add_argument("--min-size", type=int, default=16, help="leave textures smaller than this (either side) alone")
    ap.add_argument("--max-size", type=int, default=1024, help="longest side of a written texture (default: 1024)")
    ap.add_argument("--threads", type=int, default=0, help="processor threads for the model (default: all)")
    args = ap.parse_args()
    try:
        import numpy as np
        from PIL import Image, ImageFilter
    except ImportError:
        print("This tool needs Pillow and numpy: python -m pip install Pillow numpy", file=sys.stderr)
        return 2
    ai = None
    if args.model:
        try:
            ai = OnnxUpscaler(args.model, threads=args.threads)
        except ImportError:
            print("--model needs onnxruntime: python -m pip install onnxruntime", file=sys.stderr)
            return 2

    files = sorted(args.source.glob("tex_*.bmp"))
    if not files:
        print(f"No dumped textures in {args.source.resolve()}", file=sys.stderr)
        return 1
    args.output.mkdir(parents=True, exist_ok=True)
    todo = [p for p in files if not (args.output / p.name).exists()]
    print(f"{len(files)} dumped textures, {len(todo)} to do, x{args.scale}, " + (f"model {args.model.name}" if ai else "Lanczos"))
    done, skipped, t0 = 0, 0, time.time()
    for path in todo:
        rgba = load_bmp(path)
        w, h = rgba.size
        scale = args.scale
        while scale > 1 and max(w, h) * scale > args.max_size:
            scale //= 2
        if w < args.min_size or h < args.min_size or scale < 2:
            skipped += 1
            done += 1
            bar(done, len(todo), t0)
            continue
        size = (w * scale, h * scale)
        a = np.asarray(rgba, np.float32) / 255.0
        if ai:
            up = ai.run(pad_edges(a[..., :3], 8))
            e = 8 * ai.factor
            up = up[e:-e, e:-e]
            rgb = Image.fromarray((up * 255 + 0.5).astype(np.uint8), "RGB")
            if rgb.size != size:
                rgb = rgb.resize(size, Image.Resampling.LANCZOS)
        else:
            rgb = rgba.convert("RGB").resize(size, Image.Resampling.LANCZOS)
            rgb = rgb.filter(ImageFilter.UnsharpMask(radius=1.0, percent=40, threshold=2))
        alpha = rgba.getchannel("A")
        av = np.asarray(alpha)
        alpha_up = alpha.resize(size, Image.Resampling.LANCZOS)
        if av.min() >= 255:
            pass
        elif np.isin(av, (0, 255)).all():
            # on/off transparency: keep it on/off
            alpha_up = alpha_up.point(lambda v: 255 if v >= 128 else 0)
        out = rgb.convert("RGBA")
        out.putalpha(alpha_up)
        out.save(args.output / path.name, format="BMP")
        done += 1
        bar(done, len(todo), t0)
    print(f"\nWrote {done - skipped} textures to {args.output.resolve()} ({skipped} too small or too big, left as they are).")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
