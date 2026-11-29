# SPDX-License-Identifier: GPL-2.0-or-later
"""Native R_UI records: mesh groups (MG) read and extended with device variants, textures, and the WAD layout."""

import io
import math
import struct

from PIL import Image

WAD_SHA256 = "3e8bb3d49dcd97a3fced9b0edb3386286915d8dd706579d68f93db4c8d95ac71"
WAD_SIZE = 0x1A812D0
DATA_NAME = b"G3_PROMPTS"
DATA_KIND = 0x16       # no loader handler (table 02A7D650 entry 22): the game skips the payload


def records(data):
    """(offset, kind, payload size, name) of every record, in file order."""
    out, offset = [], 0
    while offset < len(data):
        kind, size = struct.unpack_from("<II", data, offset)
        out.append((offset, kind, size, data[offset + 8:offset + 40].split(b"\0")[0].decode("ascii", "replace")))
        offset += 64 + ((size + 15) & ~15)
    return out


def record(kind, name, payload):
    header = struct.pack("<II", kind, len(payload)) + name.encode().ljust(56, b"\0")
    return header + payload + bytes(-len(payload) % 16)


u16 = lambda b, o: struct.unpack_from("<H", b, o)[0]
u32 = lambda b, o: struct.unpack_from("<I", b, o)[0]
s32 = lambda b, o: struct.unpack_from("<i", b, o)[0]


class Part:
    """One drawable of a group: its mesh descriptor, streams (relative to their entry) and its only segment."""

    def __init__(self, mg, part):
        self.offset, self.material = part, u16(mg, part + 8)
        self.mesh = ms = part + u32(mg, part + 24)
        if ms != part + 0x20:
            raise ValueError("unexpected part layout")
        table = ms + 20 + u32(mg, ms + 20)
        self.streams = []
        for k in range(u16(mg, ms)):
            entry = table + 12 * k
            self.streams.append((entry, entry + u32(mg, entry), u32(mg, entry + 4), u32(mg, entry + 8)))
        self.segment = ms + 0x18 + u32(mg, ms + 0x18)
        if u16(mg, ms + 8) != 1:
            raise ValueError("expected one segment")
        self.vertices, command = u32(mg, self.segment), u32(mg, self.segment + 4)
        self.indices = self.segment + 8 + s32(mg, self.segment + 8)
        self.triangles = command >> 8

    def buffers(self):
        """Interleaved vertex buffers: start -> (stride, [(attribute id, offset, size, encoding)])."""
        out = {}
        for _, data, encoding, size in sorted(self.streams, key=lambda s: s[1]):
            stride = (encoding >> 24) * 4
            if size != stride * self.vertices:
                raise ValueError("stream size does not match the vertex count")
            base = next((b for b, (st, _) in out.items() if b <= data < b + st), data)
            out.setdefault(base, [stride, []])[1].append([encoding >> 8 & 0xFF, data - base, 0, encoding])
        for stride, attrs in out.values():
            for a, b in zip(attrs, attrs[1:] + [[0, stride]]):
                a[2] = b[1] - a[1]
        return out


class Mesh:
    """An MG payload: CPU part (resident copy: headers, indices, bounds) then GPU part (vertex buffers)."""

    def __init__(self, payload):
        self.data = bytes(payload)
        if u32(self.data, 0) & 0xFFFF00FF != 0x1000D:
            raise ValueError("not a mesh group")
        self.cpu = u32(self.data, 4)
        self.groups = []
        for g in range(u16(self.data, 8)):
            group = u32(self.data, 24 + 4 * g)
            lod = group + u32(self.data, group + 4)
            table = lod + 16 + u32(self.data, lod + 16)
            self.groups.append([Part(self.data, table + 4 * j + s32(self.data, table + 4 * j))
                                for j in range(u16(self.data, lod + 4))])

    def attributes(self, part, raw=False):
        """Every attribute of a part: id -> per-vertex values (floats, or the element's bytes when raw or unknown)."""
        out = {}
        for base, (stride, attrs) in part.buffers().items():
            for ident, offset, size, encoding in attrs:
                fmt = None if raw else ATTRIBUTE_FORMATS.get((encoding >> 16 & 0xFF, ident))
                at = [base + offset + stride * i for i in range(part.vertices)]
                out[ident] = [unpack(fmt, self.data, a) if fmt else self.data[a:a + size] for a in at]
        return out

    def triangles(self, part):
        return list(struct.unpack_from(f"<{3 * part.triangles}H", self.data, part.indices))

    def variant(self, replace):
        """A copy whose replaced parts draw new geometry. replace[(group, part)] = (attributes, indices).

        The original bytes stay in place: new indices extend the CPU part and new vertex buffers the GPU part. Only the
        replaced parts' stream entries and segments change, and every stream entry moves with the GPU part."""
        cpu, gpu = bytearray(self.data[:self.cpu]), bytearray(self.data[self.cpu:])
        placed = []
        for key, (attributes, indices) in replace.items():
            part = self.groups[key[0]][key[1]]
            if len(indices) % 3 or max(indices) >= len(next(iter(attributes.values()))) or len(indices) // 3 > 0xFFFFFF:
                raise ValueError(f"invalid indices for part {key}")
            cpu += bytes(-len(cpu) % 4)
            start = len(cpu)
            cpu += struct.pack(f"<{len(indices)}H", *indices)
            placed.append((part, attributes, start, len(indices) // 3))
        cpu += bytes(-len(cpu) % 16)
        shift = len(cpu) - self.cpu
        for group in self.groups:
            for part in group:
                for entry, data, _, _ in part.streams:
                    struct.pack_into("<I", cpu, entry, data - entry + shift)
        for part, attributes, start, triangles in placed:
            count = len(next(iter(attributes.values())))
            for base, (stride, attrs) in part.buffers().items():
                gpu += bytes(-len(gpu) % 16)
                block = bytearray(stride * count)
                for ident, offset, size, encoding in attrs:
                    values = attributes[ident]
                    if len(values) != count:
                        raise ValueError(f"attribute {ident:#x} of part {part.offset:#x} has {len(values)} values, not {count}")
                    fmt = ATTRIBUTE_FORMATS.get((encoding >> 16 & 0xFF, ident))
                    for i, value in enumerate(values):
                        if isinstance(value, (bytes, bytearray)):
                            block[offset + stride * i:offset + stride * i + size] = value
                        else:
                            pack(fmt, block, offset + stride * i, value)
                vb = len(cpu) + len(gpu)
                gpu += block
                for entry, data, encoding, _ in part.streams:
                    if base <= data < base + stride:
                        struct.pack_into("<III", cpu, entry, vb + data - base - entry, encoding, stride * count)
            command = u32(cpu, part.segment + 4)
            struct.pack_into("<III", cpu, part.segment, count, triangles << 8 | command & 0xFF, start - part.segment - 8)
        struct.pack_into("<I", cpu, 4, len(cpu))
        return bytes(cpu + gpu)


# (format byte, attribute id) -> element layout. Positions float3 (+ the float in the slot after them), normals snorm16x4,
# color float3, texcoords float2, the two half4 attributes of the 36-byte button stream.
ATTRIBUTE_FORMATS = {
    (0x07, 0x01): "f3", (0x05, 0x02): "n4",
    (0x02, 0x0C): "f3", (0x00, 0x0F): "f2", (0x02, 0x0F): "f2", (0x00, 0x12): "h4", (0x00, 0x13): "h4",
}


def unpack(fmt, data, offset):
    if fmt == "f3":
        return struct.unpack_from("<3f", data, offset)
    if fmt == "f2":
        return struct.unpack_from("<2f", data, offset)
    if fmt == "n4":
        return tuple(v / 32767 for v in struct.unpack_from("<4h", data, offset))
    if fmt == "h4":
        return struct.unpack_from("<4e", data, offset)
    raise ValueError(fmt)


def pack(fmt, data, offset, value):
    if fmt == "f3":
        struct.pack_into("<3f", data, offset, *value[:3])
    elif fmt == "f2":
        struct.pack_into("<2f", data, offset, *value[:2])
    elif fmt == "n4":
        n = value[:3]
        length = math.hypot(*n) or 1
        struct.pack_into("<4h", data, offset, *(round(32767 * v / length) for v in n), 32767)
    elif fmt == "h4":
        struct.pack_into("<4e", data, offset, *(tuple(value) + (0, 0, 0, 0))[:4])
    else:
        raise ValueError(fmt)


def texture_payload(data, offset):
    """(width, height, mips, fourcc, start, size) of a WAD texture's linear pixels (all mips, after the DDS header)."""
    _, size = struct.unpack_from("<II", data, offset)
    payload = data[offset + 64:offset + 64 + size]
    dds = payload.index(b"DDS ")
    height, width = struct.unpack_from("<II", payload, dds + 12)
    mips = u32(payload, dds + 28)
    fourcc = payload[dds + 84:dds + 88]
    start = offset + 64 + dds + 128
    return width, height, mips, fourcc, start, offset + 64 + size - start


def prompt_data(textures, texts, key_face, key_ink):
    """The G3_PROMPTS payload the port reads (little endian, offsets from the payload's start):
    "G3PM", u32 version 1, u32 key face RGB, u32 key ink RGB, u32 texture count, u32 text count;
    per texture: char name[32], u32 width, height, mips, pixel bytes, native offset, Xbox offset (0: none), region count,
    then per region: char binding[16], u16 x0, y0, x1, y1 (texels of mip 0), u32 flags (1: upside down);
    per text: char script[32], char xbox[16], char binding[16]; then the BC1 pixels."""
    rgb = lambda c: c[0] | c[1] << 8 | c[2] << 16
    table = bytearray(b"G3PM" + struct.pack("<5I", 1, rgb(key_face), rgb(key_ink), len(textures), len(texts)))
    fixups, blobs = [], []
    for name, native_pixels, xbox_pixels, width, height, mips, regions in textures:
        table += name.encode().ljust(32, b"\0") + struct.pack("<4I", width, height, mips, len(native_pixels))
        for pixels in (native_pixels, xbox_pixels):
            fixups.append((len(table), pixels))
            table += bytes(4)
        table += struct.pack("<I", len(regions))
        for binding, (x0, y0, x1, y1), flags in regions:
            table += binding.encode().ljust(16, b"\0") + struct.pack("<4HI", x0, y0, x1, y1, flags)
    for script, xbox, binding in texts:
        table += script.encode().ljust(32, b"\0") + xbox.encode().ljust(16, b"\0") + binding.encode().ljust(16, b"\0")
    out = table + bytes(-len(table) % 16)
    for at, pixels in fixups:
        if pixels:
            struct.pack_into("<I", out, at, len(out))
            out += pixels + bytes(-len(pixels) % 16)
    return bytes(out)


def bc1(image, mips):
    """Linear BC1 mip chain for the native uploader, each level resized from the full image."""
    out = bytearray()
    for level in range(mips):
        w, h = max(1, image.width >> level), max(1, image.height >> level)
        dds = io.BytesIO()
        image.convert("RGB").resize((max(4, w), max(4, h)), Image.Resampling.LANCZOS).save(dds, format="DDS", pixel_format="DXT1")
        out += dds.getvalue()[128:]
    return bytes(out)
