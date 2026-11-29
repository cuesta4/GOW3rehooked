# SPDX-License-Identifier: GPL-2.0-or-later
"""Build the adapted HUD models and the local review catalog from R_UI.WAD."""

import argparse
import base64
import hashlib
import io
import json
import math
from pathlib import Path
import struct
import sys

from PIL import Image, ImageDraw, ImageFont

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from native import WAD_SHA256
from native_glyphs import prompt_alphabet, wad_records, xbox_legend
from surfaces import xbox_cap, subdivide_shell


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
    packet = descriptor + span - 8
    vertex_count, command = struct.unpack_from("<II", data, packet - 12)
    if vertex_count != count or struct.unpack_from("<I", data, packet)[0] != 0x10000:
        raise ValueError("unexpected native triangle list header")
    index_count = 3 * (command >> 8)
    triangles = struct.unpack_from(f"<{index_count}H", data, packet + 4)
    if max(triangles) >= count:
        raise ValueError("native triangle index out of range")
    # These MG packets use clockwise front faces; glTF uses counterclockwise.
    triangles = [i for a,b,c in zip(*[iter(triangles)]*3) for i in (a,c,b)]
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

    def texture(bitmap):
        png = io.BytesIO()
        bitmap.save(png, format="PNG")
        index = len(doc["textures"])
        doc["images"].append({"bufferView": view(png.getvalue()), "mimeType": "image/png"})
        doc["textures"].append({"source": index, "sampler": 0})
        return {"index": index}

    for label, geometry, atlas, color, emissive, roughness in parts:
        vertices, normals, uvs, indices = geometry[:4]
        attrs = {"POSITION": vector(vertices, 3, position=True), "NORMAL": vector(normals, 3)}
        if len(geometry) == 5:
            attrs["COLOR_0"] = vector(geometry[4], 3)
        pbr = {"metallicFactor": 0, "roughnessFactor": roughness, "baseColorFactor": [*color, 1]}
        material = {"name": label, "doubleSided": True, "pbrMetallicRoughness": pbr}
        if atlas:
            attrs["TEXCOORD_0"] = vector(uvs, 2)
            pbr["baseColorTexture"] = texture(atlas)
            if atlas.mode == "RGBA":
                material["alphaMode"] = "BLEND"
            if emissive:
                material.update(emissiveFactor=[emissive] * 3, emissiveTexture=pbr["baseColorTexture"])
        doc["accessors"].append({"bufferView": view(struct.pack(f"<{len(indices)}H", *indices)),
                                 "type": "SCALAR", "count": len(indices), "componentType": 5123})
        doc["meshes"][0]["primitives"].append({"attributes": attrs, "indices": len(doc["accessors"]) - 1,
                                                "material": len(doc["materials"])})
        doc["materials"].append(material)

    doc["buffers"].append({"byteLength": len(binary)})
    if not doc["textures"]:
        for key in ("images", "textures", "samplers"):
            del doc[key]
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
    glyphs = prompt_alphabet(args.wad)

    def geo(model, offset, orient=lambda x, y, z: (x, y, z), uv=12, normal_orient=None):
        return mesh(records[0x520001, f"MG_{model}_0"], offset, orient, uv, normal_orient)

    def textured(name, geometry, texture, light=.55, roughness=.41):
        return name, geometry, texture, (1, 1, 1), light, roughness

    def bumper(x, y, z):
        return x, -z, y

    def square(x, y, z):
        # Preserve the edge profile and narrow the center of the R1 shell.
        edge, inset = .60, .368
        width = abs(x) - inset if abs(x) >= edge else abs(x) * (edge - inset) / edge
        return math.copysign(width, x), -z, y

    def shoulder(geometry, name):
        pos, normals, uv, indices = subdivide_shell(geometry)
        # Project onto the printed face after subdivision. Interpolating the coarse
        # native UVs across the rounded shell bends straight glyph strokes.
        if name.endswith("T"):
            # The original trigger's printed patch faces approximately (0,3,1).
            uv = [(.5-x/2.15, .295+(y-.28-3*(z-.65))/(math.sqrt(10)*2.15))
                  if v < .7 and (u,v) != (0,0) else (0,0) for (x,y,z),(u,v) in zip(pos,uv)]
        else:
            uv = [(.5+x/2.55, .705-y/2.55) if old != (0,0) else old for (x,y,_),old in zip(pos,uv)]
        return textured(name, (pos,normals,uv,indices), xbox_legend(glyphs,name))

    args.output.mkdir(parents=True, exist_ok=True)
    models = {}

    def emit(name, *parts):
        data = glb(parts)
        (args.output / f"{name}.glb").write_bytes(data)
        models[name] = base64.b64encode(data).decode("ascii")

    for name, model, descriptor in (("A","884e7963",0x154), ("B","1e10737d",0x1B4),
                                    ("X","c0a83b92",0xAC), ("Y","bee0ba21",0x1B4),
                                    ("B-Repeat","adcef4bd",0xD4)):
        shell, inlay = xbox_cap(geo(model, descriptor), name[0])
        # glTF baseColorFactor is linear. These pigments are sampled in sRGB from the Xbox reference.
        inks = {"A": (113,222,61), "B": (240,51,44), "X": (0,160,241), "Y": (247,215,3)}
        pigment = tuple(((v/255+.055)/1.055)**2.4 if v > 10 else v/(255*12.92) for v in inks[name[0]])
        emit(name, ("Shell", shell, None, (.008,.008,.009), 0, .15),
             (name[0], inlay, None, pigment, 0, .25))

    for name, model, descriptor in (("RB", "53e0c022", 0xA4), ("LB", "220561e", 0x364)):
        emit(name, shoulder(geo(model, descriptor, bumper), name))
    for name, descriptor in (("RT", 0x12C), ("LT", 0x454)):
        emit(name, shoulder(geo("8af8a354", descriptor), name))

    for name, cap, legend in (("LS", 0x2C4, 0x1CC), ("RS", 0x6F4, 0x5FC)):
        emit(name, ("shell", geo("310e5102", cap, uv=None), None, (.018, .017, .017), 0, .5),
             textured(name, geo("310e5102", legend), xbox_legend(glyphs, name)))

    key = subdivide_shell(geo("53e0c022", 0xA4, square, normal_orient=bumper), planar_label=True)
    # Default face for standalone GLB viewers; the HTML replaces this image on each binding change.
    key_texture = Image.new("RGB", (1024,1024), (7,7,7))
    cinzel = ImageFont.truetype(Path(__file__).resolve().parents[3] / "src/ui/fonts/Cinzel-Bold.ttf", 512)
    left,top,right,bottom = cinzel.getbbox("E")
    ImageDraw.Draw(key_texture).text(((1024-left-right)/2,(1024-top-bottom)/2),"E",font=cinzel,fill=(219,217,211))
    emit("Keycap", textured("KeyLegend", key, key_texture, light=.20))

    # Embed the same GLBs in the HTML review so the view stays usable offline.
    (args.output / "models.json").write_text(json.dumps(models, separators=(",", ":")), encoding="utf-8")
    print(f"{len(models)} GLBs in {args.output.resolve()}")


if __name__ == "__main__":
    main()
