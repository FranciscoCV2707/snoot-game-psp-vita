"""Genera FONT.BIN para PSP: atlas de fuente de 4 bits (16 niveles de gris) para el motor.

Los glifos salen de las cadenas de TEXT_ES.BIN (todo lo que el juego puede mostrar) mas el ASCII imprimible y los
nombres de hablantes. Cada glifo existe en estilo normal y cursiva (inclinada). El motor suma el color al fondo con
mezcla aditiva, asi el borde suavizado se funde con la caja de texto.

El cuerpo y la altura de linea los decide el perfil PSP, igual que hace el compilador de
guiones con su caja de texto: medir con un cuerpo y dibujar con otro parte las lineas donde no toca.

Formato FNT1 (little-endian) - ABI compartido:
  "FNT1", u8 alto de linea, u8 ascenso, u16 cantidad de glifos
  glifos ordenados por clave (cp*2+estilo): u16 cp, u8 estilo, u8 u, u8 v, u8 ancho, u8 alto, s8 xoff, s8 yoff, u8 avance (10 bytes)
  relleno a multiplo de 4
  atlas 256x256 de 4 bits, 2 pixeles por byte (el izquierdo en el nibble bajo)

Formato FNT2 - para los perfiles cuyo cuerpo necesita una hoja mas grande de lo que FNT1 puede expresar (u y v son
de 8 bits, o sea como maximo 255):
  "FNT2", u8 alto de linea, u8 ascenso, u16 cantidad, u16 atlas_ancho, u16 atlas_alto
  glifos: u16 cp, u8 estilo, u16 u, u16 v, u8 ancho, u8 alto, s8 xoff, s8 yoff, u8 avance (12 bytes)
  relleno a multiplo de 4, atlas del tamano declarado
Lo lee engine/core/text.c (font_load).
PS3 agrega la variante 2 (nombre, 30 px) al mismo atlas FNT2.
PS4 y PS5 agregan la variante 2 (nombre, 45 px) con el cuerpo del original (gui.rpy:97,101).
La tabla se ordena por (cp, variante); sus yoff compensan el ascenso del cuerpo principal (28 px en PS3, 42 en PS4).
"""
import json
import struct

import numpy as np
from PIL import Image, ImageDraw, ImageFont

from tools.snoot_source.config import GAME, DATA, ROOT, PROFILE
from tools.snoot_source.vnb import TextTable

FONT_PATH = GAME / "gui" / "fonts" / "FallingSky.otf"

SIZE = PROFILE.text_size
LINE_HEIGHT = round(SIZE * 14 / 13)
EXTRA_TEXT = "Comenzar Continuar Galería Opciones Guardar Cargar Volumen Música Efectos Seguir ▼▶◀↑↓ 0123456789 ñÑáéíóúÁÉÍÓÚ¿¡"
SHEAR = 0.22


def codepoints():
    text = TextTable((DATA / "TEXT_ES.BIN").read_bytes())
    chars = set(chr(c) for c in range(32, 127)) | set(EXTRA_TEXT)
    for block in text.blocks:
        for s in block:
            chars.update(c for c in s if ord(c) >= 32)
    meta = json.loads((DATA / "meta.json").read_text(encoding="utf-8"))
    for sp in meta["speakers"]:
        chars.update(sp["name"])
    return sorted(chars)


def render_glyph(font, ch, italic):
    """Devuelve (mapa de 4 bits, ancho, alto, xoff, yoff, avance) con el origen en la linea base."""
    advance = font.getlength(ch)
    box = font.getbbox(ch, anchor="ls")
    if box[2] <= box[0] or box[3] <= box[1]:
        return None, 0, 0, 0, 0, max(1, round(advance))
    w, h = box[2] - box[0] + 3, box[3] - box[1] + 2
    img = Image.new("L", (w, h), 0)
    ImageDraw.Draw(img).text((1 - box[0], 1 - box[1]), ch, font=font, fill=255, anchor="ls")
    if italic:
        img = img.transform((w + 3, h), Image.AFFINE, (1, SHEAR, -SHEAR * h, 0, 1, 0), resample=Image.BICUBIC)
        w += 3
    arr = np.asarray(img, dtype=np.float32) / 255.0
    levels = np.clip(np.round(arr ** 0.8 * 15), 0, 15).astype(np.uint8)
    return levels, w, h, box[0] - 1, box[1] - 1, max(1, round(advance))


def glyph_box(font, ch, italic):
    """(ancho, alto) del recorte que habria que guardar, sin renderizarlo: es la cuenta que usa el empaquetado."""
    box = font.getbbox(ch, anchor="ls")
    w, h = box[2] - box[0] + 3, box[3] - box[1] + 2
    if w <= 3 or h <= 2:
        return 0, 0
    return (w + 3, h) if italic else (w, h)


def sheet_needed(cps, faces, width):
    """Alto que ocupan las variantes empaquetadas en una hoja de `width` pixeles."""
    x = y = row_h = 0
    for _, font, italic in faces:
        for ch in cps:
            w, h = glyph_box(font, ch, bool(italic))
            if not w:
                continue
            if x + w + 1 > width:
                x, y, row_h = 0, y + row_h + 1, 0
            x += w + 1
            row_h = max(row_h, h)
    return y + row_h


def choose_sheet(cps, faces):
    """Ancho, alto y si hace falta FNT2. El atlas PSP actual cabe en 256x256/FNT1."""
    width = 256
    needed = sheet_needed(cps, faces, width)
    if needed > 256:                      # FNT1 no puede pasar de la fila 255 (v es u8): hoja mas ancha
        width = 512
        needed = sheet_needed(cps, faces, width)
    height = 256 if needed <= 256 else ((needed + 63) // 64) * 64
    return width, height, not (width == 256 and height == 256)


def build():
    font = ImageFont.truetype(str(FONT_PATH), SIZE)
    faces = [(0, font, False), (1, font, True)]
    if PROFILE.name == "ps3":
        # gui.rpy:101 (45 * 2/3).
        faces.append((2, ImageFont.truetype(str(FONT_PATH), 30), False))
    elif PROFILE.name in ("ps4", "ps5"):
        # gui.rpy:101: nombre a cuerpo del original (PS5 rinde como PS4).
        faces.append((2, ImageFont.truetype(str(FONT_PATH), 45), False))
    cps = codepoints()
    if PROFILE.name in ("ps3", "ps4", "ps5"):
        # Flecha del indicador de salto (screens.rpy:1511-1513, "skip_triangle" con
        # DejaVuSans porque la fuente del juego no la trae): el port HD la dibuja con
        # su propia fuente (T-1081). Solo perfiles HD para no tocar PS1/PSP/Vita/PS2.
        cps = sorted(set(cps) | {"▶"})
    aw, ah, fnt2 = choose_sheet(cps, faces)
    atlas = np.zeros((ah, aw), np.uint8)
    glyphs = []
    x = y = row_h = 0
    ascent = -font.getbbox("Ág", anchor="ls")[1]
    for variant, face, italic in faces:
        # Cada variante conserva su linea base con el ascenso comun del atlas.
        baseline = -face.getbbox("Ág", anchor="ls")[1] - ascent
        for ch in cps:
            levels, w, h, xoff, yoff, adv = render_glyph(face, ch, italic)
            if levels is None:
                glyphs.append((ord(ch), variant, 0, 0, 0, 0, 0, 0, adv))
                continue
            if x + w + 1 > aw:
                x, y, row_h = 0, y + row_h + 1, 0
            if y + h > ah:
                raise RuntimeError(f"el atlas de {aw}x{ah} no alcanza con el cuerpo {SIZE}")
            atlas[y:y + h, x:x + w] = levels
            glyphs.append((ord(ch), variant, x, y, w, h, xoff, yoff + baseline, adv))
            x += w + 1
            row_h = max(row_h, h)
    glyphs.sort(key=lambda g: (g[0], g[1]))
    if fnt2:
        blob = b"FNT2" + struct.pack("<BBHHH", LINE_HEIGHT, ascent, len(glyphs), aw, ah)
    else:
        blob = b"FNT1" + struct.pack("<BBH", LINE_HEIGHT, ascent, len(glyphs))
    for cp, st, u, v, w, h, xo, yo, adv in glyphs:
        blob += (struct.pack("<HBHHBBbbB", cp, st, u, v, w, h, xo, yo, adv) if fnt2 else
                 struct.pack("<HBBBBBbbB", cp, st, u, v, w, h, xo, yo, adv))
    blob += b"\x00" * (-len(blob) % 4)
    flat = atlas.reshape(-1)
    packed = (flat[0::2] | (flat[1::2] << 4)).astype(np.uint8)
    blob += packed.tobytes()
    (DATA / "FONT.BIN").write_bytes(blob)
    preview = Image.fromarray((atlas * 17).astype(np.uint8), "L")
    preview.save(ROOT / "build" / "reports" / "fuente_atlas.png")
    return len(glyphs), y + row_h, aw, ah, fnt2


def main():
    (ROOT / "build" / "reports").mkdir(parents=True, exist_ok=True)
    count, used, aw, ah, fnt2 = build()
    print(f"FONT.BIN[{PROFILE.name}]: {count} glifos, cuerpo {SIZE}, linea {LINE_HEIGHT}, "
          f"atlas {aw}x{ah} ({'FNT2' if fnt2 else 'FNT1'}), usado hasta la fila {used}")
    return 0
