# SPDX-License-Identifier: GPL-2.0-or-later
"""Rasterize the original GoWIII distance-field alphabet for fixed Xbox legends."""

import math
import struct

from PIL import Image


def wad_records(data):
    records = {}
    offset = 0
    while offset < len(data):
        kind, size = struct.unpack_from("<II", data, offset)
        if size:
            name = data[offset + 8:offset + 40].split(b"\0")[0].decode("ascii", errors="replace")
            records.setdefault((kind, name), data[offset + 64:offset + 64 + size])
        offset += 64 + ((size + 15) & ~15)
    return records


def prompt_alphabet(ui_wad_path):
    records = wad_records(ui_wad_path.with_name("R_LANG_EN.WAD").read_bytes())
    smf = records[7, "SMF_0"]
    if smf[:4] != b"SMF2" or smf[4:68].rstrip(b"\0") != b"GoWIII_en":
        raise ValueError("expected the GoWIII_en SMF2 font")
    texture = records[0xD0001, "TXR_GoWIII_en"]
    dds = texture.index(b"DDS ")
    height, width = struct.unpack_from("<II", texture, dds + 12)
    if struct.unpack_from("<2H", smf, 68) != (width, height) or struct.unpack_from("<I", texture, dds+88)[0] != 8:
        raise ValueError("unexpected glyph atlas layout")
    atlas = Image.frombytes("L", (width, height), texture[dds+128:])
    glyphs = {}
    # SMF2 positions, advances and line metrics use sixteenths of an atlas texel.
    count, = struct.unpack_from("<H", smf, 76)
    for u,v,ascent,descent,bearing,right,advance,_,code in struct.iter_unpack("<8hI", smf[84:84+count*20]):
        ch = chr(code)
        if ch not in "LRBTS":
            continue
        left, top = u//16-2, v//16-2
        box = (left, top, math.ceil((u+right+bearing)/16)+2, math.ceil((v+ascent+descent)/16)+2)
        field = atlas.crop(box)
        smooth = field.resize((field.width*16, field.height*16), Image.Resampling.BICUBIC)
        ink = smooth.point(lambda value: 255 if value >= 128 else 0)
        bounds = ink.getbbox()
        glyphs[ch] = (ink.crop(bounds), left*16-u-bearing+bounds[0], top*16-v-ascent+bounds[1], advance)
    if set(glyphs) != set("LRBTS"):
        raise ValueError("incomplete prompt alphabet")
    return glyphs


def xbox_legend(glyphs, text, size=512):
    """Compose on the native baseline, then place in the bumper, trigger or click atlas."""
    pen = 0
    run = []
    for ch in text:
        mask, dx, y, advance = glyphs[ch]
        run.append((mask, pen+dx, y))
        pen += advance
    left, top = min(x for _,x,_ in run), min(y for _,_,y in run)
    right = max(x+mask.width for mask,x,_ in run)
    bottom = max(y+mask.height for mask,_,y in run)
    ink = Image.new("L", (right-left, bottom-top))
    for mask,x,y in run:
        ink.paste(255, (x-left,y-top,x-left+mask.width,y-top+mask.height), mask)

    click = text.endswith("S")
    # R1/L1 in R_UI have a 51-texel cap height and a baseline at y=206 in the 256px atlas.
    # Align the cap line across each pair even when R descends below the baseline.
    scale = (.385 if click else 51/256)*size/370
    mark = ink.resize((round(ink.width*scale),round(ink.height*scale)), Image.Resampling.LANCZOS)
    x = (size-mark.width)//2
    y = round(size*(.67 if click else 206/256) + top*scale)
    if click:
        image = Image.new("RGBA", (size,size), (255,255,255,0))
        alpha = Image.new("L", image.size)
        alpha.paste(mark,(x,y))
        image.putalpha(alpha)
        return image
    image = Image.new("RGB", (size,size), (7,7,7))
    image.paste((255,255,255), (x,y,x+mark.width,y+mark.height), mark)
    return image.transpose(Image.Transpose.ROTATE_180) if text.endswith("T") else image
