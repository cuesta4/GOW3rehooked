# SPDX-License-Identifier: GPL-2.0-or-later
"""Build the adapted HUD models and the local review catalog from R_UI.WAD."""

import argparse
import base64
import hashlib
import io
import json
import math
from pathlib import Path
import re
import struct
import sys

from PIL import Image, ImageDraw, ImageFont

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from rb import WAD_SHA256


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


def mesh(data, descriptor, orient=lambda x, y, z: (x, y, z), uv_offset=12, normal_orient=None):
    relative, encoding, size = struct.unpack_from("<III", data, descriptor - 4)
    layouts = {0x05070100: (20, 12, 20), 0x07070100: (28, 20, 32)}
    step, normal_offset, uv_stream = layouts[encoding]
    if size % step:
        raise ValueError("unexpected native position stream")
    count = size // step
    position_start = descriptor - 4 + relative
    vertices = [orient(*struct.unpack_from("<3f", data, position_start + i * step)) for i in range(count)]
    normals = [(normal_orient or orient)(*struct.unpack_from("<3h", data, position_start + i * step + normal_offset))
               for i in range(count)]
    normals = [tuple(x / length for x in n) if (length := math.hypot(*n)) else (0, 0, 1) for n in normals]
    span, = struct.unpack_from("<I", data, descriptor - 20)
    strip_start = descriptor + span - 8
    if struct.unpack_from("<I", data, strip_start - 12)[0] != count:
        raise ValueError("unexpected native strip header")
    strip = []
    for i in range(strip_start, len(data) - 1, 2):
        index, = struct.unpack_from("<H", data, i)
        if index >= count:
            break
        strip.append(index)
    triangles = []
    seen = set()
    for i, (a, b, c) in enumerate(zip(strip, strip[1:], strip[2:])):
        if i % 2:
            a, b = b, a
        if len({a, b, c}) != 3:
            continue
        signature = tuple(sorted((vertices[a], vertices[b], vertices[c])))
        if signature in seen:
            continue
        u, v = ([vertices[j][axis] - vertices[a][axis] for axis in range(3)] for j in (b, c))
        normal = [u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2], u[0] * v[1] - u[1] * v[0]]
        if sum(x * x for x in normal) < 1e-14:
            continue
        alignment = sum(normal[axis] * (normals[a][axis] + normals[b][axis] + normals[c][axis])
                        for axis in range(3))
        triangles.extend((a, c, b) if alignment < 0 else (a, b, c))
        seen.add(signature)
    texcoords = None
    if uv_offset is not None:
        uv_descriptor = descriptor + uv_stream
        uv_relative, _, uv_size = struct.unpack_from("<III", data, uv_descriptor)
        stride = uv_size // count
        if stride < uv_offset + 8 or uv_size % count:
            raise ValueError("unexpected native UV stream")
        texcoords = [struct.unpack_from("<2f", data, uv_descriptor + uv_relative + i * stride + uv_offset)
                     for i in range(count)]
    return vertices, normals, texcoords, triangles


def glb(parts):
    doc = {"asset": {"version": "2.0"}, "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
           "meshes": [{"primitives": []}], "accessors": [], "bufferViews": [], "buffers": [],
           "materials": [], "textures": [], "images": [], "samplers": [{"wrapS": 33071, "wrapT": 33071}]}
    binary = bytearray()

    def view(raw):
        offset = len(binary)
        binary.extend(raw)
        binary.extend(bytes(-len(raw) % 4))
        index = len(doc["bufferViews"])
        doc["bufferViews"].append({"buffer": 0, "byteOffset": offset, "byteLength": len(raw)})
        return index

    def vector(data, dims, position=False):
        raw = b"".join(struct.pack(f"<{dims}f", *item) for item in data)
        record = {"bufferView": view(raw), "count": len(data), "type": f"VEC{dims}", "componentType": 5126}
        if position:
            record.update(min=list(map(min, zip(*data))), max=list(map(max, zip(*data))))
        doc["accessors"].append(record)
        return len(doc["accessors"]) - 1

    for label, (vertices, normals, uvs, indices), atlas, color, emissive in parts:
        attrs = {"POSITION": vector(vertices, 3, position=True), "NORMAL": vector(normals, 3)}
        pbr = {"metallicFactor": .08, "roughnessFactor": .61, "baseColorFactor": [*color, 1]}
        material = {"name": label, "doubleSided": True, "pbrMetallicRoughness": pbr}
        if atlas:
            png = io.BytesIO()
            atlas.save(png, format="PNG")
            tex = len(doc["textures"])
            doc["images"].append({"bufferView": view(png.getvalue()), "mimeType": "image/png"})
            doc["textures"].append({"source": tex, "sampler": 0})
            attrs["TEXCOORD_0"] = vector(uvs, 2)
            pbr["baseColorTexture"] = {"index": tex}
            if atlas.mode == "RGBA":
                material["alphaMode"] = "BLEND"
            if emissive:
                material.update(emissiveFactor=[emissive] * 3, emissiveTexture={"index": tex})
        doc["accessors"].append({"bufferView": view(struct.pack(f"<{len(indices)}H", *indices)),
                                 "type": "SCALAR", "count": len(indices), "componentType": 5123})
        doc["meshes"][0]["primitives"].append({"attributes": attrs, "indices": len(doc["accessors"]) - 1,
                                                "material": len(doc["materials"])})
        doc["materials"].append(material)

    doc["buffers"].append({"byteLength": len(binary)})
    for key in ("images", "textures", "samplers"):
        if not doc["textures"]:
            doc.pop(key, None)
    header = json.dumps(doc, separators=(",", ":")).encode()
    header += b" " * (-len(header) % 4)
    return (struct.pack("<4sIII4s", b"glTF", 2, 28 + len(header) + len(binary), len(header), b"JSON")
            + header + struct.pack("<I4s", len(binary), b"BIN\0") + binary)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("wad", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    data = args.wad.read_bytes()
    if hashlib.sha256(data).hexdigest() != WAD_SHA256:
        parser.error("unsupported R_UI.WAD revision")
    records = wad_records(data)
    font = Path(__file__).resolve().parents[3] / "src/ui/fonts/Cinzel-Bold.ttf"

    def geo(model, offset, orient=lambda x, y, z: (x, y, z), uv=12, normal_orient=None):
        return mesh(records[0x520001, f"MG_{model}_0"], offset, orient, uv, normal_orient)

    def atlas(name):
        tag, = (payload for (kind, tag_name), payload in records.items()
                if kind == 0xD0001 and tag_name.startswith(name + "."))
        return Image.open(io.BytesIO(tag[tag.index(b"DDS "):])).convert("RGB")

    def label(text, at=(128, 184), ink=(249, 245, 238), rotate=False, background=None, size=76):
        base = background.copy() if background is not None else Image.new("RGB", (256, 256), (7, 7, 7))
        layer = Image.new("RGBA", (256, 256))
        ImageDraw.Draw(layer).text(at, text, fill=ink, font=ImageFont.truetype(font, size), anchor="mm")
        if rotate:
            layer = layer.rotate(180)
        if base.mode == "RGBA":
            base.alpha_composite(layer)
        else:
            base.paste(layer, mask=layer.getchannel("A"))
        return base

    def face_texture(texture, text):
        original = atlas(texture).resize((256, 256), Image.Resampling.LANCZOS)
        rgb = original.tobytes()
        colors = list(zip(rgb[::3], rgb[1::3], rgb[2::3]))
        ink = sorted(colors, key=max)[-40]
        neutral = sorted(max(c) for c in colors if max(c) < 30)
        background = max(7, neutral[len(neutral) // 2])
        cleaned = Image.new("RGB", original.size, (background,) * 3)
        return label(text, (128, 126), ink=ink, background=cleaned, size=154)

    def textured(name, geometry, texture, light=.65):
        return name, geometry, texture, (1, 1, 1), light

    def bumper(x, y, z):
        return x, -z, y

    def square(x, y, z):
        # Preserve the edge profile and narrow the center of the R1 shell.
        edge, inset = .60, .368
        width = abs(x) - inset if abs(x) >= edge else abs(x) * (edge - inset) / edge
        return math.copysign(width, x), -z, y

    args.output.mkdir(parents=True, exist_ok=True)
    models = {}

    def emit(name, *parts):
        data = glb(parts)
        (args.output / f"{name}.glb").write_bytes(data)
        models[name] = base64.b64encode(data).decode("ascii")

    for name, model, descriptor, texture in (
        ("A", "884e7963", 0x154, "TX7FF61BF7"), ("B", "1e10737d", 0x1B4, "TX9D590CC8"),
        ("X", "c0a83b92", 0xAC, "TX1F5FC983"), ("Y", "bee0ba21", 0x1B4, "TXE8889579"),
        ("B-Repeat", "adcef4bd", 0xD4, "TX9D590CC8"),
    ):
        emit(name, textured(name, geo(model, descriptor), face_texture(texture, name[0])))

    for name, model, descriptor in (("RB", "53e0c022", 0xA4), ("LB", "220561e", 0x364)):
        emit(name, textured(name, geo(model, descriptor, bumper), label(name)))
    for name, descriptor in (("RT", 0x12C), ("LT", 0x454)):
        emit(name, textured(name, geo("8af8a354", descriptor), label(name, rotate=True)))

    for name, cap, legend in (("LS", 0x2C4, 0x1CC), ("RS", 0x6F4, 0x5FC)):
        emit(name, ("shell", geo("310e5102", cap, uv=None), None, (.018, .017, .017), 0),
             textured(name, geo("310e5102", legend),
                      label(name, (128, 119), background=Image.new("RGBA", (256, 256)), size=115)))

    emit("Left-Stick",
         ("shaft", geo("4bc4adb4", 0x5A4, bumper, uv=None), None, (.06, .05, .04), 0),
         ("base", geo("4bc4adb4", 0xCFC, bumper, uv=None), None, (.028, .024, .019), 0),
         textured("grip", geo("4bc4adb4", 0xD4, bumper, uv=0, normal_orient=lambda x, y, z: (x, -y, z)),
                  atlas("TX439209E0"), .04))
    emit("Keycap", textured("KeyLegend", geo("53e0c022", 0xA4, square, normal_orient=bumper), label("")))

    # Embed the same GLBs in the HTML review so the view stays usable offline.
    (args.output / "models.json").write_text(json.dumps(models, separators=(",", ":")), encoding="utf-8")
    print(f"{len(models)} GLBs in {args.output.resolve()}")


if __name__ == "__main__":
    main()
