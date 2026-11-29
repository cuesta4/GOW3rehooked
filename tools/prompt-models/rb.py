# SPDX-License-Identifier: GPL-2.0-or-later
"""Author and convert a topology-compatible GLB for the R1 interaction prompt."""

import argparse
import hashlib
import io
import json
import math
from pathlib import Path
import struct
import tempfile

from PIL import Image, ImageDraw, ImageFont


WAD_SHA256 = "3e8bb3d49dcd97a3fced9b0edb3386286915d8dd706579d68f93db4c8d95ac71"
TEXTURE_START, TEXTURE_END = 0x15527C0, 0x155D380
DDS_START = 0x155284C
MATERIAL_TEXTURE = 0x172C8D8  # MAT_templatens200:csr1poundbtn
ORIGINAL_NAME = b"TX0FFF3CCB.E7CE8D75.dds"
RB_NAME = b"TX52425231.00000001.dds"
MESH = 0x19F1780  # MG_53e0c022_0 payload
VERTICES, POSITIONS, UVS = 58, MESH + 0x270, MESH + 0x6F8


def native_mesh(wad):
    positions = [struct.unpack_from("<3f", wad, POSITIONS + i * 20) for i in range(VERTICES)]
    uvs = [struct.unpack_from("<2f", wad, UVS + i * 36) for i in range(VERTICES)]
    indices = []
    strip = struct.unpack_from("<170H", wad, MESH + 0xF4)
    for i, (a, b, c) in enumerate(zip(strip, strip[1:], strip[2:])):
        if len({a, b, c}) == 3:
            indices.extend((b, a, c) if i % 2 else (a, b, c))
    return positions, uvs, indices


def prototype(wad):
    positions, uvs, indices = native_mesh(wad)
    # Fit a slightly smaller bumper to the original joint and retain the vertex order.
    positions = [tuple(0.95 * axis for axis in vertex) for vertex in positions]
    font_path = Path(__file__).resolve().parents[2] / "src/ui/fonts/Cinzel-Bold.ttf"
    font = ImageFont.truetype(font_path, 76)
    atlas = Image.new("RGB", (256, 256))
    ImageDraw.Draw(atlas).text((128, 184), "RB", fill="white", font=font, anchor="mm")
    png = io.BytesIO()
    atlas.save(png, format="PNG")

    binary, views = bytearray(), []
    for data in (
        b"".join(struct.pack("<3f", *p) for p in positions),
        b"".join(struct.pack("<2f", *uv) for uv in uvs),
        struct.pack(f"<{len(indices)}H", *indices),
        png.getvalue(),
    ):
        views.append({"buffer": 0, "byteOffset": len(binary), "byteLength": len(data)})
        binary += data + bytes(-len(data) % 4)

    gltf = {
        "asset": {"version": "2.0"},
        "scene": 0,
        "scenes": [{"nodes": [0]}],
        "nodes": [{"mesh": 0, "name": "RB"}],
        "meshes": [{"primitives": [{"attributes": {"POSITION": 0, "TEXCOORD_0": 1}, "indices": 2, "material": 0}]}],
        "materials": [{"pbrMetallicRoughness": {"baseColorTexture": {"index": 0}}}],
        "textures": [{"source": 0}],
        "images": [{"bufferView": 3, "mimeType": "image/png"}],
        "accessors": [
            {"bufferView": 0, "componentType": 5126, "count": VERTICES, "type": "VEC3",
             "min": list(map(min, zip(*positions))), "max": list(map(max, zip(*positions)))},
            {"bufferView": 1, "componentType": 5126, "count": VERTICES, "type": "VEC2"},
            {"bufferView": 2, "componentType": 5123, "count": len(indices), "type": "SCALAR"},
        ],
        "bufferViews": views,
        "buffers": [{"byteLength": len(binary)}],
    }
    metadata = json.dumps(gltf, separators=(",", ":")).encode()
    metadata += b" " * (-len(metadata) % 4)
    return (struct.pack("<4sII", b"glTF", 2, 28 + len(metadata) + len(binary))
            + struct.pack("<I4s", len(metadata), b"JSON") + metadata
            + struct.pack("<I4s", len(binary), b"BIN\0") + binary)


def convert(wad, glb):
    if struct.unpack_from("<4sII", glb) != (b"glTF", 2, len(glb)):
        raise ValueError("expected a GLB 2.0 file")
    json_size, json_tag = struct.unpack_from("<I4s", glb, 12)
    binary_size, binary_tag = struct.unpack_from("<I4s", glb, 20 + json_size)
    binary = memoryview(glb)[28 + json_size:]
    if json_tag != b"JSON" or binary_tag != b"BIN\0" or len(binary) != binary_size:
        raise ValueError("expected embedded JSON and BIN chunks")
    gltf = json.loads(glb[20:20 + json_size])
    node, = gltf["nodes"]
    if {"scale", "rotation", "translation", "matrix"} & node.keys():
        raise ValueError("apply object transforms before exporting")
    primitive, = gltf["meshes"][node["mesh"]]["primitives"]
    if primitive.get("mode", 4) != 4:
        raise ValueError("expected one indexed triangle primitive")

    def buffer_view(i):
        view = gltf["bufferViews"][i]
        offset = view.get("byteOffset", 0)
        data = binary[offset:offset + view["byteLength"]]
        if view["buffer"] != 0 or offset < 0 or len(data) != view["byteLength"]:
            raise ValueError("invalid embedded buffer view")
        return data

    def accessor(i, kind, formats, count):
        acc = gltf["accessors"][i]
        if (acc["type"] != kind or acc["count"] != count or "sparse" in acc
                or acc["componentType"] not in formats or acc.get("normalized")):
            raise ValueError(f"unexpected accessor for {kind}, expected {count} elements")
        view = gltf["bufferViews"][acc["bufferView"]]
        data = buffer_view(acc["bufferView"])
        layout = struct.Struct(formats[acc["componentType"]])
        offset, stride = acc.get("byteOffset", 0), view.get("byteStride", layout.size)
        if offset < 0 or stride < layout.size:
            raise ValueError("invalid accessor layout")
        return [layout.unpack_from(data, offset + stride * i) for i in range(count)]

    _, _, native_indices = native_mesh(wad)
    indices = accessor(primitive["indices"], "SCALAR", {5121: "<B", 5123: "<H", 5125: "<I"}, len(native_indices))
    if [i for i, in indices] != native_indices:
        raise ValueError("keep the native R1 triangle and vertex order")
    positions = accessor(primitive["attributes"]["POSITION"], "VEC3", {5126: "<3f"}, VERTICES)
    uvs = accessor(primitive["attributes"]["TEXCOORD_0"], "VEC2", {5126: "<2f"}, VERTICES)
    if any(not math.isfinite(x) for vertex in positions + uvs for x in vertex):
        raise ValueError("vertex data must be finite")

    material = gltf["materials"][primitive["material"]]["pbrMetallicRoughness"]
    texture = gltf["textures"][material["baseColorTexture"]["index"]]
    image = gltf["images"][texture["source"]]
    with Image.open(io.BytesIO(buffer_view(image["bufferView"]))) as source:
        atlas = source.convert("RGB")
    if atlas.size != (256, 256):
        raise ValueError("expected a 256x256 base color texture")

    # Reuse the native DDS descriptor and emit its 8 BC1 mip levels.
    pixels = bytearray()
    for level in range(8):
        side = 256 >> level
        dds = io.BytesIO()
        atlas.resize((side, side), Image.Resampling.LANCZOS).save(dds, format="DDS", pixel_format="DXT1")
        pixels += dds.getvalue()[128:]
    texture_tag = bytearray(wad[TEXTURE_START:TEXTURE_END])
    payload_start = DDS_START - TEXTURE_START + 128
    if payload_start + len(pixels) != len(texture_tag) - 4:
        raise ValueError(f"unexpected BC1 mip chain size ({len(pixels)} bytes)")
    texture_tag = texture_tag[:payload_start].replace(ORIGINAL_NAME, RB_NAME) + pixels + texture_tag[-4:]

    result = bytearray(wad)
    for i, (position, uv) in enumerate(zip(positions, uvs)):
        struct.pack_into("<3f", result, POSITIONS + i * 20, *position)
        struct.pack_into("<2f", result, UVS + i * 36, *uv)
    result[MATERIAL_TEXTURE:MATERIAL_TEXTURE + len(RB_NAME)] = RB_NAME
    result[TEXTURE_END:TEXTURE_END] = texture_tag
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("wad", type=Path, help="original CUSA01715 R_UI.WAD")
    commands = parser.add_subparsers(dest="command", required=True)
    commands.add_parser("prototype", help="export a provisional RB model").add_argument("model", type=Path)
    compile_model = commands.add_parser("convert", help="compile a GLB for the native HUD")
    compile_model.add_argument("model", type=Path)
    compile_model.add_argument("output", type=Path, help="path to the generated R_UI.RB.WAD")
    args = parser.parse_args()
    try:
        wad = args.wad.read_bytes()
        if hashlib.sha256(wad).hexdigest() != WAD_SHA256:
            raise ValueError("unsupported R_UI.WAD revision")
        if args.command == "prototype":
            output, data = args.model, prototype(wad)
        else:
            output, data = args.output, convert(wad, args.model.read_bytes())
        if output.resolve() == args.wad.resolve():
            raise ValueError("the original WAD must remain intact")
        output.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.NamedTemporaryFile(dir=output.parent, delete=False) as temp:
            temp.write(data)
        try:
            Path(temp.name).replace(output)
        finally:
            Path(temp.name).unlink(missing_ok=True)
        print(output.resolve())
    except (OSError, ValueError, struct.error, KeyError, IndexError) as error:
        parser.error(str(error))


if __name__ == "__main__":
    main()
