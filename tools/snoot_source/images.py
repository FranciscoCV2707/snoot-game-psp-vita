"""Imágenes PSP renderizadas desde las recetas y assets del fuente Ren'Py."""
import math
import struct
from concurrent.futures import ProcessPoolExecutor
from pathlib import Path

import lz4.block
import numpy as np
from PIL import Image

from . import render
from .config import PROFILE

HEADER = "<4sBBHHHHHH4BH"
BAYER = np.array([[0, 8, 2, 10], [12, 4, 14, 6], [3, 11, 1, 9], [15, 7, 13, 5]], dtype=np.int16) - 8


def encode(image: Image.Image, kind: int, full: tuple[int, int], offset=(0, 0), opaque=False, half=False) -> bytes:
    flag_half = 0x02 if half else 0
    if PROFILE.true_color:
        # Color verdadero: RGBA8888 sin cuantizacion ni tramado, alfa intacto.
        rgba = image.convert("RGBA")
        raw = rgba.tobytes()
        compressed = lz4.block.compress(raw, mode="high_compression", compression=9, store_size=False)
        return struct.pack(HEADER, b"IMG1", kind, (3 << 3) | flag_half, *full, *offset, *rgba.size, 0, 0, 0, 0,
                           0) + struct.pack("<II", len(raw), len(compressed)) + compressed
    rgba = np.asarray(image.convert("RGBA")).astype(np.int16)
    h, w = rgba.shape[:2]
    if w % 2:
        rgba = np.pad(rgba, ((0, 0), (0, 1), (0, 0)), mode="edge" if opaque else "constant")
        w += 1
    x, y = offset
    noise = BAYER[(np.arange(h)[:, None] + y) % 4, (np.arange(w)[None, :] + x) % 4]
    rgba = np.clip(rgba + noise[:, :, None] // 2, 0, 255).astype(np.uint16)
    if kind == 0 or opaque:
        pixels = ((rgba[:, :, 0] >> 3) << 11) | ((rgba[:, :, 1] >> 2) << 5) | (rgba[:, :, 2] >> 3)
        fmt = 1
    else:
        pixels = ((rgba[:, :, 0] >> 4) << 12) | ((rgba[:, :, 1] >> 4) << 8)
        pixels |= ((rgba[:, :, 2] >> 4) << 4) | (rgba[:, :, 3] >> 4)
        fmt = 2
    raw = pixels.astype("<u2").tobytes()
    compressed = lz4.block.compress(raw, mode="high_compression", compression=9, store_size=False)
    return struct.pack(HEADER, b"IMG1", kind, (fmt << 3) | flag_half, *full, x, y, w, h, 0, 0, 0, 0, 0) + struct.pack(
        "<II", len(raw), len(compressed)) + compressed


def convert(task) -> dict:
    ident, entry, directory = task
    if entry["recipe"]["op"] == "solid":
        color = render.parse_color(entry["recipe"]["color"])
        if color[3] in (0, 255):
            kind = 2 if color[3] else 3
            blob = struct.pack(HEADER, b"IMG1", kind, 1 << 3, *PROFILE.view, 0, 0, 0, 0, *color, 0) + bytes(8)
            (Path(directory) / f"I{ident:04d}.IMG").write_bytes(blob)
            return {"id": ident, "name": entry["names"][0], "kind": kind, "size": PROFILE.view, "bytes": len(blob)}
    image = render.render(entry["recipe"])
    ow, oh = image.size
    scale = 1920 / PROFILE.view[0]
    full = (max(1, round(ow / scale)), max(1, round(oh / scale)))
    opaque = float((np.asarray(image.getchannel("A")) >= 250).mean()) >= 0.97
    kind = 0 if opaque and ow >= 1000 else 1
    if kind == 0 and full[0] == PROFILE.view[0] and 0 < PROFILE.view[1] - full[1] <= 8:
        full = (full[0], PROFILE.view[1])
    if kind == 0 and not PROFILE.true_color:
        flat = Image.new("RGBA", image.size, (0, 0, 0, 255))
        flat.alpha_composite(image)
        image = flat
    image = image.convert("RGBa").resize(full, Image.Resampling.LANCZOS).convert("RGBA")
    ox = oy = 0
    if kind == 1 and entry.get("visible"):
        visible = entry["visible"]
        box = (max(0, math.floor(visible[0] / scale)), max(0, math.floor(visible[1] / scale)),
               min(full[0], math.ceil(visible[2] / scale)), min(full[1], math.ceil(visible[3] / scale)))
        if box[2] > box[0] and box[3] > box[1]:
            image = image.crop(box)
            ox, oy = box[:2]
    if kind == 1:
        box = image.getchannel("A").getbbox()
        if box:
            image = image.crop(box)
            ox += box[0]
            oy += box[1]
    # Parche de video (cuadro de una animacion Movie): dentro de su rectangulo es opaco. En RGB565 pesa la mitad en
    # memoria que en RGBA4444 expandido y conserva mas color; `kind` sigue en 1 porque no cubre toda la vista.
    layers = entry["recipe"].get("layers") or []
    patch = kind == 1 and entry["recipe"]["op"] == "composite" and bool(layers) and all(
        layer["src"]["op"] == "videoframe" for layer in layers)
    if patch and not PROFILE.true_color:
        # el reescalado deja un borde casi transparente y sin color: fuera, o saldria como un marco negro
        solid = image.getchannel("A").point(lambda a: 255 if a >= 250 else 0).getbbox()
        if solid:
            image = image.crop(solid)
            ox += solid[0]
            oy += solid[1]
        image.putalpha(255)
    half = (
        PROFILE.name == "ps2"
        and kind == 0
        and (image.width > PROFILE.view[0] or image.height > PROFILE.view[1])
    )
    if half:
        image = image.convert("RGBa").resize(
            (max(1, image.width // 2), max(1, image.height // 2)),
            Image.Resampling.LANCZOS,
        ).convert("RGBA")
        ox //= 2
        oy //= 2
    blob = encode(image, kind, full, (ox, oy), opaque=patch, half=half)
    path = Path(directory) / f"I{ident:04d}.IMG"
    path.write_bytes(blob)
    return {"id": ident, "name": entry["names"][0], "kind": kind, "size": image.size, "bytes": len(blob)}


def build(meta: dict, output: Path, table) -> list[dict]:
    output.mkdir(parents=True, exist_ok=True)
    tasks = [(i, dict(entry, recipe=render.expand(table, entry["recipe"])), str(output))
             for i, entry in enumerate(meta["images"]) if entry is not None]
    with ProcessPoolExecutor(max_workers=4) as pool:
        return list(pool.map(convert, tasks))
