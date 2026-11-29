# SPDX-License-Identifier: GPL-2.0-or-later
"""Build R_UI.PROMPTS.WAD: the original R_UI.WAD plus Xbox and keyboard variants of the 3D interaction prompts.

Each variant record (MX_/MK_ + the mesh's name) keeps the native mesh's groups and parts and replaces the geometry of
some parts. The port swaps those parts' vertex streams and segment in the resident native mesh when the prompt device
changes, and republishes the prompt textures: the Xbox ones from the G3_PROMPTS record, the keyboard legends drawn
from the bindings. The native HUD keeps its shaders, lights, animation and fire."""

import argparse
import hashlib
import math
from pathlib import Path
import struct
import sys
import tempfile

from PIL import Image, ImageDraw

ROOT = Path(__file__).resolve().parent
sys.path[:0] = [str(ROOT), str(ROOT / "art")]
import native
from native_glyphs import prompt_alphabet, xbox_legend
from surfaces import glyph_paths, subdivide_shell, xbox_cap

R_ATLAS, L_ATLAS = "TX0FFF3CCB.E7CE8D75.dds", "TXFB91136E.B22AD3A4.dds"
FACE = {"Y": ("bee0ba21", "TXE8889579.E5F96F15.dds", "triangle"), "X": ("c0a83b92", "TX1F5FC983.E279E7A6.dds", "square"),
        "A": ("884e7963", "TX7FF61BF7.CC842B4F.dds", "cross"), "B": ("1e10737d", "TX9D590CC8.27D5BB88.dds", "circle")}
INKS = {"A": (113, 222, 61), "B": (240, 51, 44), "X": (0, 160, 241), "Y": (247, 215, 3)}  # sRGB, from the controller
KEY_FACE, KEY_INK = (7, 7, 7), (219, 217, 211)
# The face textures' corners are outside the native buttons' UVs: a black and an ink swatch for the Xbox shells.
SHELL_UV, INK_UV = (0.0625, 0.0625), (0.9375, 0.0625)


def flip(indices):
    """Native packets are clockwise; the art surfaces are counterclockwise."""
    return [i for a, b, c in zip(*[iter(indices)] * 3) for i in (a, c, b)]


def button_attributes(pos, normals, uv, color):
    """The 36-byte button stream: color, texcoords, a zero half4 and the color again as half4."""
    return {0x01: pos, 0x02: normals, 0x0C: color, 0x0F: uv, 0x12: [(0, 0, 0, 0)] * len(pos),
            0x13: [(*c, 0) for c in color]}


def subdivided(mesh, part, transform=lambda x, y, z: (x, y, z)):
    """The native shell subdivided like the review models, keeping its vertex colors."""
    a = mesh.attributes(part)
    pos = [transform(*p) for p in a[0x01]]
    carried = [(*uv, *c) for uv, c in zip(a[0x0F], a[0x0C])]
    pos, normals, carried, indices = subdivide_shell((pos, None, carried, flip(mesh.triangles(part))), levels=2, close=False)
    return pos, normals, [c[2:5] for c in carried], flip(indices)


def squared(x, y, z, inset=0.368, edge=0.60):
    """R1 shell to a square key: keep the edge profile and narrow the center (the review keycap)."""
    width = abs(x) - inset if abs(x) >= edge else abs(x) * (edge - inset) / edge
    return math.copysign(width, x), y, z


def square_key(mesh, part, dome=0.7):
    """The R1 shell squared into a key, its face (+y) flattened: the bumper's face is a cylinder across x, which reads
    as a dented key. The fitted parabola y0 - k x^2 is added back to every vertex and the normals tilted to match."""
    pos, normals, color, indices = subdivided(mesh, part, squared)
    face = [(x * x, y) for (x, y, _), n in zip(pos, normals) if n[1] > 0.8 and abs(x) < 0.35]
    mx, my = sum(f[0] for f in face) / len(face), sum(f[1] for f in face) / len(face)
    k = -sum((a - mx) * (b - my) for a, b in face) / sum((a - mx) ** 2 for a, _ in face)
    pos = [(x, y + k * x * x, z) for x, y, z in pos]
    # Flat geometry, domed shading: the face's normals lean out like the native cap's, so its light falls off the same way.
    zc = (min(p[2] for p in pos) + max(p[2] for p in pos)) / 2
    tilted = [(nx + (dome - 2 * k) * x * ny, ny, nz + dome * (z - zc) * ny) for (x, _, z), (nx, ny, nz) in zip(pos, normals)]
    normals = [tuple(v / math.hypot(*n) for v in n) for n in tilted]
    return pos, normals, color, indices


def keycap(mesh, part, region):
    """The square key on an R1/L1 shell; its top face maps to `region` (u0, v0, u1, v1) of the atlas."""
    pos, normals, color, indices = square_key(mesh, part)
    (x0, x1), _, (z0, z1) = [(min(v), max(v)) for v in zip(*pos)]
    u0, v0, u1, v1 = region
    uv = [(u0 + (u1 - u0) * (x - x0) / (x1 - x0), v0 + (v1 - v0) * (z - z0) / (z1 - z0)) for x, _, z in pos]
    return button_attributes(pos, normals, uv, [(1, 1, 1)] * len(pos)), indices


def face_key(mesh, part, key, half=0.6):
    """The square key where a round face button is: the R1 key (`key`) turned to the camera, `half` wide each side."""
    (x0, x1), (y0, y1), (_, front) = [(min(v), max(v)) for v in zip(*mesh.attributes(part)[0x01])]
    pos, normals, _, indices = key
    (kx0, kx1), (_, ky1), (kz0, kz1) = [(min(v), max(v)) for v in zip(*pos)]
    s = 2 * half / (kx1 - kx0)
    cx, cy = (x0 + x1) / 2, (y0 + y1) / 2
    pos = [(cx + (x - (kx0 + kx1) / 2) * s, cy - (z - (kz0 + kz1) / 2) * s, front + (y - ky1) * s) for x, y, z in pos]
    normals = [(nx, -nz, ny) for nx, ny, nz in normals]
    uv = [((x - cx) / (2 * half) + 0.5, (cy - y) / (2 * half) + 0.5) for x, y, _ in pos]
    a = button_attributes(pos, normals, uv, [(1, 1, 1)] * len(pos))
    a[0x12], a[0x13] = button_shading(pos, normals, (cx, cy), half), [(0.9, 0.9, 0.9, 0)] * len(pos)
    return a, indices


def button_shading(pos, normals, centre, half, radius=0.675):
    """The minigamebutton shader's rounded normal (half4 0x12) for a key, as the native round cap has it: xy twice and a
    bit its position (the key's rounded square mapped to the cap's circle), z 1.07 at the dome's top, 0.99 at its edge,
    then 0.42 down to -0.42 along the side."""
    side = [z for (_, _, z), n in zip(pos, normals) if n[2] <= 0.5]
    top, bottom = (max(side), min(side)) if side else (0, -1)
    out = []
    for (x, y, z), n in zip(pos, normals):
        dx, dy = x - centre[0], y - centre[1]
        r = math.hypot(dx, dy)
        rc = min(1, (abs(dx) ** 8 + abs(dy) ** 8) ** (1 / 8) / half) * radius
        k = 2.05 * rc / r if r else 0
        if n[2] > 0.5:
            h = 1.074 - 0.085 * min(1, rc / 0.65) ** 2
        else:
            h = 0.415 - 0.83 * min(1, max(0, (top - z) / (top - bottom or 1)))
        out.append((dx * k, dy * k, h, 0))
    return out


def bumper(mesh, part):
    """RB/LB: the subdivided bumper with its legend projected on the printed face (the review models)."""
    pos, normals, color, indices = subdivided(mesh, part)
    uv = [(0.5 + x / 2.55, 0.705 + z / 2.55) for x, _, z in pos]
    return button_attributes(pos, normals, uv, color), indices


def trigger(mesh, part):
    """RT/LT: the subdivided trigger with its legend projected on the printed patch, which faces about (0, 3, 1)."""
    a = mesh.attributes(part)
    carried = [(*uv, *c) for uv, c in zip(a[0x0F], a[0x0C])]
    pos, normals, carried, indices = subdivide_shell((a[0x01], None, carried, flip(mesh.triangles(part))), levels=2, close=False)
    uv = [(.5 - x / 2.15, .295 + (y - .28 - 3 * (z - .65)) / (math.sqrt(10) * 2.15)) if c[1] < .7 and c[:2] != (0, 0) else (0, 0)
          for (x, y, z), c in zip(pos, carried)]
    return button_attributes(pos, normals, uv, [c[2:5] for c in carried]), flip(indices)


# The trigger prompt's camera: the fire's plane normal. Screen right is +x and screen down is TRIGGER_DOWN (the legend's
# rows grow with -z, from the native UVs).
TRIGGER_VIEW = (0.0, 0.83 / math.hypot(0.83, 0.56), 0.56 / math.hypot(0.83, 0.56))
TRIGGER_DOWN = (0.0, -TRIGGER_VIEW[2], TRIGGER_VIEW[1])


def trigger_key(mesh, part, key):
    """The square R1 key where a trigger is, turned to the camera; its legend fills the trigger's atlas region, which
    the native UVs read upside down."""
    dot = lambda p, d: sum(a * b for a, b in zip(p, d))
    shell = mesh.attributes(part)[0x01]
    across = [dot(p, TRIGGER_DOWN) for p in shell]
    cx, cd = sum(p[0] for p in shell) / len(shell), (min(across) + max(across)) / 2
    front = max(dot(p, TRIGGER_VIEW) for p in shell)
    pos, normals, _, indices = key
    (kx0, kx1), (_, ky1), (kz0, kz1) = [(min(v), max(v)) for v in zip(*pos)]
    frame = lambda x, n, d: tuple(x * (i == 0) + n * v + d * w for i, (v, w) in enumerate(zip(TRIGGER_VIEW, TRIGGER_DOWN)))
    centre = frame(cx, front, cd)
    moved = [tuple(c + o for c, o in zip(centre, frame(x - (kx0 + kx1) / 2, y - ky1, z - (kz0 + kz1) / 2))) for x, y, z in pos]
    uv = [(.75 - .5 * (x - kx0) / (kx1 - kx0), .5 - .5 * (z - kz0) / (kz1 - kz0)) for x, _, z in pos]
    return button_attributes(moved, [frame(*n) for n in normals], uv, [(1, 1, 1)] * len(pos)), indices


def fire_trigger(mesh, part):
    """The trigger's fire ring around the square key: the same vertices, its hole narrowed to the key's width."""
    a = mesh.attributes(part, raw=True)
    a[0x01] = [struct.pack("<3f", *squared(x, y, z, inset=0.08, edge=0.5)) for x, y, z in mesh.attributes(part)[0x01]]
    return a, mesh.triangles(part)


def face_cap(mesh, part, letter):
    """A/B/X/Y: the round polished shell and the molded letter, colored by the face texture's swatches."""
    a = mesh.attributes(part)
    body, inlay = xbox_cap((a[0x01], None, None, None), letter, segments=64, rows=(6, 6, 3), curve=6)
    pos, normals = list(body[0]) + list(inlay[0]), list(body[1]) + list(inlay[1])
    uv = [SHELL_UV] * len(body[0]) + [INK_UV] * len(inlay[0])
    color = [(1, 1, 1)] * len(body[0]) + [tuple(s) for s in inlay[4]]
    indices = flip(list(body[3]) + [i + len(body[0]) for i in inlay[3]])
    return button_attributes(pos, normals, uv, color), indices


def fire_square(mesh, part):
    """The R1/L1 fire ring around the square key: the same vertices and skinning, narrowed like the key."""
    a = mesh.attributes(part, raw=True)
    positions = mesh.attributes(part)[0x01]
    a[0x01] = [struct.pack("<3f", *squared(x, y, z)) for x, y, z in positions]
    return a, mesh.triangles(part)


def fire_squircle(mesh, part, scale=0.6 / 0.675, power=5):
    """The round fire around the square key: each vertex pushed out to a rounded square, scaled from the button to the key."""
    a = mesh.attributes(part, raw=True)
    moved = []
    for x, y, z in mesh.attributes(part)[0x01]:
        r = math.hypot(x, y)
        k = scale * (abs(x / r) ** power + abs(y / r) ** power) ** (-1 / power) if r else scale
        moved.append(struct.pack("<3f", x * k, y * k, z))
    a[0x01] = moved
    return a, mesh.triangles(part)


def face_texture(letter, size=128):
    """The letter where the native symbol is, for the parts that keep the native shell (win and fail), and swatches."""
    image = Image.new("RGB", (size, size), (0, 0, 0))
    draw = ImageDraw.Draw(image)
    draw.ellipse((size * 0.13, size * 0.13, size * 0.87, size * 0.87), fill=(10, 10, 10))
    scale, ink = size * 0.62 / 128, INKS[letter]
    for k, path in enumerate(glyph_paths(letter)):
        draw.polygon([(size / 2 + (x - 100) * scale, size / 2 + (y - 100) * scale) for x, y in path],
                     fill=ink if k == 0 else (10, 10, 10))
    s = size // 8
    draw.rectangle((size - s, 0, size - 1, s - 1), fill=ink)
    draw.rectangle((0, 0, s - 1, s - 1), fill=(0, 0, 0))
    return image


def shoulder_atlas(glyphs, bumper_text, trigger_text):
    """The native layout: the bumper's legend in the lower half, the trigger's upside down in the upper half."""
    atlas = xbox_legend(glyphs, bumper_text, size=256)
    atlas.paste(xbox_legend(glyphs, trigger_text, size=256).crop((0, 0, 256, 128)), (0, 0))
    return atlas


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("wad", type=Path, help="original CUSA01715 R_UI.WAD")
    parser.add_argument("output", type=Path, help="the generated R_UI.PROMPTS.WAD")
    args = parser.parse_args()
    wad = args.wad.read_bytes()
    if hashlib.sha256(wad).hexdigest() != native.WAD_SHA256:
        parser.error("unsupported R_UI.WAD revision")
    listed = native.records(wad)
    by_name = {}
    for r in listed:
        if r[2]:  # the definition, not a reference
            by_name.setdefault(r[3], r)
    if listed[-1][3] != "GroupEnd" or len(wad) != native.WAD_SIZE:
        parser.error("unexpected R_UI.WAD layout")
    glyphs = prompt_alphabet(args.wad)

    def mesh(name):
        offset, _, size, _ = by_name[name]
        return native.Mesh(wad[offset + 64:offset + 64 + size])

    variants = []  # (record name, payload)

    def emit(prefix, model, replace):
        m = mesh(f"MG_{model}_0")
        # A leading space keeps the name out of the loader's registry (011E7E70), whose node pool R_UI nearly fills.
        variants.append((f" {prefix}_{model}_0", m.variant({k: f(m, m.groups[k[0]][k[1]]) for k, f in replace.items()})))

    r1_key, l1_key = (0.25, 0.5, 0.75, 1.0), (0.25, 0.5, 0.75, 1.0)
    emit("MX", "53e0c022", {(0, 0): bumper})
    emit("MK", "53e0c022", {(0, 0): lambda m, p: keycap(m, p, r1_key)})
    emit("MX", "220561e", {(0, 0): bumper, (1, 0): bumper})
    emit("MK", "220561e", {(0, 0): lambda m, p: keycap(m, p, r1_key), (1, 0): lambda m, p: keycap(m, p, l1_key)})
    emit("MK", "e681102c", {(g, 0): fire_square for g in range(4)})
    emit("MK", "ca5c0bf0", {(g, 0): fire_squircle for g in range(3)})
    r1 = mesh("MG_53e0c022_0")
    key = square_key(r1, r1.groups[0][0])
    for letter, (model, _, _) in FACE.items():
        button = (0, 1) if model != "c0a83b92" else (0, 0)
        emit("MX", model, {button: lambda m, p, l=letter: face_cap(m, p, l)})
        emit("MK", model, {button: lambda m, p: face_key(m, p, key)})
    emit("MX", "adcef4bd", {(0, 0): lambda m, p: face_cap(m, p, "B")})
    emit("MK", "adcef4bd", {(0, 0): lambda m, p: face_key(m, p, key)})
    # R2 and L2 (groups 0 and 1, the R and L atlases) and their fire (groups 2 and 3).
    emit("MX", "8af8a354", {(0, 0): trigger, (1, 0): trigger})
    emit("MK", "8af8a354", {**{(g, 0): lambda m, p: trigger_key(m, p, key) for g in (0, 1)},
                            **{(g, j): fire_trigger for g in (2, 3) for j in range(3)}})
    # L3 and R3 keep their caps for Xbox (the port writes LS and RS in their texts); the keyboard keys show the binding.
    emit("MK", "310e5102", {(1, 0): lambda m, p: face_key(m, p, key), (3, 0): lambda m, p: face_key(m, p, key)})

    # Textures the port republishes: the native pixels, the Xbox ones, and the keyboard legends' regions.
    textures = []  # (name, native pixels, xbox pixels or None, regions)

    def texture(name, xbox, regions):
        width, height, mips, fourcc, start, size = native.texture_payload(wad, by_name[name][0])
        if fourcc != b"DXT1":
            raise ValueError(f"{name}: expected BC1")
        pixels = native.bc1(xbox, mips) if xbox else None
        if pixels and len(pixels) != size:
            raise ValueError(f"{name}: {len(pixels)} BC1 bytes, the native texture has {size}")
        textures.append((name, wad[start:start + size], pixels, width, height, mips, regions))

    texture(R_ATLAS, shoulder_atlas(glyphs, "RB", "RT"), [("r1", (64, 128, 192, 256), 0), ("r2", (64, 0, 192, 128), 1)])
    texture(L_ATLAS, shoulder_atlas(glyphs, "LB", "LT"), [("l1", (64, 128, 192, 256), 0), ("l2", (64, 0, 192, 128), 1)])
    for letter, (_, name, output) in FACE.items():
        texture(name, face_texture(letter), [(output, (0, 0, 128, 128), 0)])

    texts = [("SCP_L3Text", "LS", "l3"), ("SCP_RL3Text", "RS", "r3")]
    data = native.prompt_data(textures, texts, KEY_FACE, KEY_INK)
    inserted = native.record(native.DATA_KIND, native.DATA_NAME.decode(), data)
    inserted += b"".join(native.record(0x520001, name, payload) for name, payload in variants)
    output = wad + inserted

    if args.output.resolve() == args.wad.resolve():
        parser.error("the original WAD must remain intact")
    args.output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile(dir=args.output.parent, delete=False) as temp:
        temp.write(output)
    try:
        Path(temp.name).replace(args.output)
    finally:
        Path(temp.name).unlink(missing_ok=True)
    print(f"{args.output.resolve()}: {len(variants)} mesh variants, {len(textures)} textures, +{len(inserted)} bytes")


if __name__ == "__main__":
    main()
