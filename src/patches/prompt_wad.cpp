// SPDX-License-Identifier: GPL-2.0-or-later
// R_UI.PROMPTS.WAD: the original R_UI.WAD plus Xbox and keyboard variants of the 3D interaction prompts.
//
// Each variant record (" MX_"/" MK_" and the mesh's name) keeps the native mesh's groups and parts and replaces the geometry
// of some parts. prompt_models.cpp swaps those parts' vertex streams and segment in the resident native mesh when the prompt
// device changes and republishes the prompt textures: the Xbox ones from the G3_PROMPTS record, the keyboard legends drawn
// from the bindings. The native HUD keeps its shaders, lights, animation and fire. R_UI has a fixed 40 MB budget, so the
// shells are subdivided sparingly.
#include "patches/prompt_wad.h"
#include "main/host.h"
#include "main/image_resize.h"
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <format>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <numbers>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace Gow3::PromptModels {
namespace {
using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using V2 = std::array<double, 2>;
using V3 = std::array<double, 3>;
using V4 = std::array<double, 4>;
using Bytes = std::vector<u8>;
constexpr double kPi = std::numbers::pi;

[[noreturn]] void Fail(const std::string& why) { throw std::runtime_error(why); }

template <class T> T Get(std::span<const u8> d, size_t at) {
    if (at + sizeof(T) > d.size()) Fail("read past the end of a record");
    T v;
    std::memcpy(&v, d.data() + at, sizeof(T));
    return v;
}
template <class T> void Put(Bytes& d, size_t at, T v) { std::memcpy(d.data() + at, &v, sizeof(T)); }
template <class T> void Append(Bytes& d, T v) {
    d.resize(d.size() + sizeof(T));
    Put(d, d.size() - sizeof(T), v);
}
void AppendName(Bytes& d, std::string_view s, size_t size) {
    d.resize(d.size() + size);
    std::memcpy(d.data() + d.size() - size, s.data(), std::min(s.size(), size));
}
void Pad(Bytes& d, size_t align) { d.resize((d.size() + align - 1) / align * align); }

V3 operator+(V3 a, V3 b) { return {a[0] + b[0], a[1] + b[1], a[2] + b[2]}; }
V3 operator-(V3 a, V3 b) { return {a[0] - b[0], a[1] - b[1], a[2] - b[2]}; }
V3 operator*(V3 a, double s) { return {a[0] * s, a[1] * s, a[2] * s}; }
double Dot(V3 a, V3 b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
V3 Cross(V3 a, V3 b) { return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]}; }
V3 Normalized(V3 v) {
    const double length = std::hypot(v[0], v[1], v[2]);
    return {v[0] / length, v[1] / length, v[2] / length};
}
V3 Xyz(const V4& v) { return {v[0], v[1], v[2]}; }
V4 W(V3 v, double w = 0) { return {v[0], v[1], v[2], w}; }
std::array<std::pair<double, double>, 3> Bounds(const std::vector<V3>& points) {
    std::array<std::pair<double, double>, 3> b;
    b.fill({INFINITY, -INFINITY});
    for (const V3& p : points)
        for (int k = 0; k < 3; ++k) b[k] = {std::min(b[k].first, p[k]), std::max(b[k].second, p[k])};
    return b;
}
std::vector<u32> Flip(std::vector<u32> indices) {  // native packets are clockwise, the art surfaces counterclockwise
    for (size_t f = 0; f + 2 < indices.size(); f += 3) std::swap(indices[f + 1], indices[f + 2]);
    return indices;
}

// ---- WAD records: u32 kind, u32 payload size, char name[56], the payload padded to 16 bytes ----

struct Record { size_t at; u32 kind, size; std::string name; };
std::map<std::string, Record> Definitions(std::span<const u8> d) {  // the first record of each name with a payload
    std::map<std::string, Record> out;
    for (size_t at = 0; at < d.size();) {
        if (d.size() - at < 64) Fail("incomplete WAD record header");
        const auto* name = reinterpret_cast<const char*>(d.data() + at + 8);
        const Record r{at, Get<u32>(d, at), Get<u32>(d, at + 4), std::string(name, strnlen(name, 32))};
        const auto padded = (u64(r.size) + 15) & ~u64(15);
        if (padded > d.size() - at - 64) Fail(std::format("incomplete WAD record {}", r.name));
        if (r.size) out.try_emplace(r.name, r);
        at += 64 + padded;
    }
    return out;
}
std::span<const u8> Payload(std::span<const u8> d, const std::map<std::string, Record>& defs, const std::string& name, u32 kind = 0) {
    const auto r = defs.find(name);
    if (r == defs.end() || (kind && r->second.kind != kind) || r->second.at + 64 + r->second.size > d.size()) Fail(std::format("no {} record", name));
    return d.subspan(r->second.at + 64, r->second.size);
}
void AppendRecord(Bytes& out, u32 kind, std::string_view name, std::span<const u8> payload) {
    Append(out, kind), Append(out, u32(payload.size())), AppendName(out, name, 56);
    out.insert(out.end(), payload.begin(), payload.end());
    Pad(out, 16);
}

// ---- Mesh groups (MG): the CPU part (headers, indices, bounds) then the GPU part (vertex buffers) ----

// Per attribute (format byte, id): positions float3, normals snorm16x4, colors float3, texcoords float2, and the two half4
// of the 36-byte button stream. Others are copied as they are.
enum class Format { Raw, F3, N4, F2, H4 };
Format FormatOf(u32 encoding, u8 id) {
    switch ((encoding >> 16 & 0xff) << 8 | id) {
    case 0x0701: case 0x020c: return Format::F3;
    case 0x0502: return Format::N4;
    case 0x000f: case 0x020f: return Format::F2;
    case 0x0012: case 0x0013: return Format::H4;
    default: return Format::Raw;
    }
}
double FromHalf(u16 h) {
    const int e = h >> 10 & 31, m = h & 1023;
    const double v = e ? std::ldexp(1024 + m, e - 25) : std::ldexp(m, -24);
    return h & 0x8000 ? -v : v;
}
u16 ToHalf(double v) {  // round to nearest even
    const u16 sign = std::signbit(v) ? 0x8000 : 0;
    v = std::fabs(v);
    if (v < 0x1p-14) return u16(sign | u16(std::nearbyint(v * 0x1p24)));
    int e;
    u32 mantissa = u32(std::nearbyint(std::frexp(v, &e) * 2048));
    if (mantissa == 2048) mantissa = 1024, ++e;
    return e + 14 >= 31 ? u16(sign | 0x7c00) : u16(sign | (e + 14) << 10 | (mantissa - 1024));
}

struct Attr { u8 id; u32 offset, size; Format format; };
struct Buffer { u32 base, stride; std::vector<Attr> attrs; };  // interleaved
struct Stream { u32 entry, data, encoding, size; };
// A drawable of a group: its stream entries (relative offset, encoding, size) and its only segment.
struct Part { u32 segment, vertices, indices, triangles; std::vector<Stream> streams; std::vector<Buffer> buffers; };
using Attributes = std::map<u8, std::vector<V4>>;

Part ReadPart(std::span<const u8> d, u32 part, size_t mesh_size) {
    const u32 ms = part + Get<u32>(d, part + 24);
    if (ms != part + 0x20 || Get<u16>(d, ms + 8) != 1) Fail("unexpected part layout");
    Part p;
    for (u32 k = 0, table = ms + 20 + Get<u32>(d, ms + 20); k < Get<u16>(d, ms); ++k) {
        const u32 entry = table + 12 * k;
        p.streams.push_back({entry, entry + Get<u32>(d, entry), Get<u32>(d, entry + 4), Get<u32>(d, entry + 8)});
    }
    p.segment = ms + 0x18 + Get<u32>(d, ms + 0x18);
    p.vertices = Get<u32>(d, p.segment), p.triangles = Get<u32>(d, p.segment + 4) >> 8;
    p.indices = p.segment + 8 + Get<std::int32_t>(d, p.segment + 8);
    if (u64(p.segment) + 16 > d.size() || u64(p.indices) + u64(p.triangles) * 6 > d.size() || p.vertices > 0xffff)
        Fail("invalid mesh segment");
    auto sorted = p.streams;
    std::ranges::sort(sorted, {}, &Stream::data);
    for (const Stream& s : sorted) {
        const u32 stride = (s.encoding >> 24) * 4;
        if (!stride || s.size != stride * p.vertices || s.data < d.size() || s.data >= mesh_size)
            Fail("invalid vertex stream");
        auto b = std::ranges::find_if(p.buffers, [&](const Buffer& b) { return b.base <= s.data && s.data < b.base + b.stride; });
        if (b == p.buffers.end()) b = p.buffers.insert(p.buffers.end(), Buffer{s.data, stride, {}});
        if (stride != b->stride || u64(b->base) + s.size > mesh_size) Fail("invalid vertex buffer");
        const u8 id = u8(s.encoding >> 8);
        b->attrs.push_back({id, s.data - b->base, 0, FormatOf(s.encoding, id)});
    }
    for (Buffer& b : p.buffers)
        for (size_t i = 0; i < b.attrs.size(); ++i) {
            auto& attr = b.attrs[i];
            attr.size = (i + 1 < b.attrs.size() ? b.attrs[i + 1].offset : b.stride) - attr.offset;
            const u32 required = attr.format == Format::Raw ? 0 : attr.format == Format::F3 ? 12 : 8;
            if (attr.size < required) Fail("invalid vertex attribute");
        }
    return p;
}

struct Mesh {
    Bytes data;
    u32 cpu;
    std::vector<std::vector<Part>> groups;

    explicit Mesh(std::span<const u8> payload) : data(payload.begin(), payload.end()) {
        if ((Get<u32>(payload, 0) & 0xffff00ff) != 0x1000d) Fail("not a mesh group");
        cpu = Get<u32>(payload, 4);
        if (cpu > payload.size()) Fail("invalid mesh CPU section");
        const auto d = payload.first(cpu);
        for (u32 g = 0; g < Get<u16>(d, 8); ++g) {
            const u32 group = Get<u32>(d, 24 + 4 * g), lod = group + Get<u32>(d, group + 4), table = lod + 16 + Get<u32>(d, lod + 16);
            auto& parts = groups.emplace_back();
            for (u32 j = 0; j < Get<u16>(d, lod + 4); ++j)
                parts.push_back(ReadPart(d, table + 4 * j + Get<std::int32_t>(d, table + 4 * j), payload.size()));
        }
    }
    const Part& At(int group, int part) const { return groups.at(group).at(part); }
    Attributes Decode(const Part& p) const {
        Attributes out;
        const std::span<const u8> d(data);
        for (const Buffer& b : p.buffers)
            for (const Attr& a : b.attrs) {
                if (a.format == Format::Raw) continue;
                auto& values = out[a.id];
                for (u32 i = 0; i < p.vertices; ++i) {
                    const size_t at = b.base + a.offset + size_t(b.stride) * i;
                    V4 v{};
                    for (int k = 0; k < (a.format == Format::F3 ? 3 : a.format == Format::F2 ? 2 : 4); ++k)
                        v[k] = a.format == Format::N4   ? Get<std::int16_t>(d, at + 2 * k) / 32767.
                               : a.format == Format::H4 ? FromHalf(Get<u16>(d, at + 2 * k))
                                                        : Get<float>(d, at + 4 * k);
                    values.push_back(v);
                }
            }
        return out;
    }
    std::vector<V3> Positions(const Part& p) const {
        if (!p.vertices) Fail("empty prompt mesh");
        std::vector<V3> out;
        const auto attributes = Decode(p);
        for (const V4& v : attributes.at(0x01)) {
            if (!std::isfinite(v[0]) || !std::isfinite(v[1]) || !std::isfinite(v[2])) Fail("invalid vertex position");
            out.push_back(Xyz(v));
        }
        return out;
    }
    std::vector<u32> Triangles(const Part& p) const {
        std::vector<u32> out(3 * p.triangles);
        for (size_t i = 0; i < out.size(); ++i) {
            out[i] = Get<u16>(data, p.indices + 2 * i);
            if (out[i] >= p.vertices) Fail("mesh index is out of bounds");
        }
        return out;
    }
};

void Pack(Format f, u8* at, const V4& v) {
    switch (f) {
    case Format::F3: case Format::F2:
        for (int k = 0; k < (f == Format::F3 ? 3 : 2); ++k) {
            const float x = float(v[k]);
            std::memcpy(at + 4 * k, &x, 4);
        }
        break;
    case Format::N4: {
        const double length = std::hypot(v[0], v[1], v[2]);
        const std::int16_t n[4]{std::int16_t(std::nearbyint(32767 * v[0] / (length ? length : 1))),
                                std::int16_t(std::nearbyint(32767 * v[1] / (length ? length : 1))),
                                std::int16_t(std::nearbyint(32767 * v[2] / (length ? length : 1))), 32767};
        std::memcpy(at, n, 8);
        break;
    }
    case Format::H4:
        for (int k = 0; k < 4; ++k) {
            const u16 h = ToHalf(v[k]);
            std::memcpy(at + 2 * k, &h, 2);
        }
        break;
    case Format::Raw: Fail("an attribute of unknown format was replaced");
    }
}

// New geometry for a part: every attribute of its streams, or (native_vertices) the native vertices with some replaced.
struct Geometry { Attributes values; std::vector<u32> indices; bool native_vertices = false; };
using Replace = std::vector<std::pair<std::pair<int, int>, Geometry>>;

// A copy of the mesh whose replaced parts draw new geometry. The original bytes stay in place: new indices extend the CPU
// part and new vertex buffers the GPU part. Only the replaced parts' stream entries and segments change, and every stream
// entry moves with the GPU part.
Bytes Variant(const Mesh& m, const Replace& replace) {
    Bytes cpu(m.data.begin(), m.data.begin() + m.cpu), gpu(m.data.begin() + m.cpu, m.data.end());
    std::vector<u32> starts;
    for (const auto& [key, g] : replace) {
        const Part& part = m.At(key.first, key.second);
        const size_t count = g.native_vertices ? part.vertices : g.values.begin()->second.size();
        if (g.indices.empty() || g.indices.size() % 3 || std::ranges::max(g.indices) >= count || count > 0xffff)
            Fail(std::format("invalid indices for part {},{}", key.first, key.second));
        Pad(cpu, 4);
        starts.push_back(u32(cpu.size()));
        for (const u32 i : g.indices) Append(cpu, u16(i));
    }
    Pad(cpu, 16);
    const u32 shift = u32(cpu.size()) - m.cpu;
    for (const auto& group : m.groups)
        for (const Part& part : group)
            for (const Stream& s : part.streams) Put(cpu, s.entry, s.data - s.entry + shift);
    for (size_t r = 0; r < replace.size(); ++r) {
        const auto& [key, g] = replace[r];
        const Part& part = m.At(key.first, key.second);
        const u32 count = g.native_vertices ? part.vertices : u32(g.values.begin()->second.size());
        for (const Buffer& b : part.buffers) {
            Pad(gpu, 16);
            Bytes block(size_t(b.stride) * count);
            if (g.native_vertices) std::memcpy(block.data(), m.data.data() + b.base, block.size());
            for (const Attr& a : b.attrs) {
                const auto values = g.values.find(a.id);
                if (values == g.values.end()) {
                    if (!g.native_vertices) Fail(std::format("attribute {:#x} is missing", a.id));
                    continue;
                }
                if (values->second.size() != count) Fail(std::format("attribute {:#x} has {} values, not {}", a.id, values->second.size(), count));
                for (u32 i = 0; i < count; ++i) Pack(a.format, block.data() + a.offset + size_t(b.stride) * i, values->second[i]);
            }
            const u32 vb = u32(cpu.size() + gpu.size());
            gpu.insert(gpu.end(), block.begin(), block.end());
            for (const Stream& s : part.streams)
                if (b.base <= s.data && s.data < b.base + b.stride)
                    Put(cpu, s.entry, vb + s.data - b.base - s.entry), Put(cpu, s.entry + 4, s.encoding), Put(cpu, s.entry + 8, b.stride * count);
        }
        const u32 command = Get<u32>(cpu, part.segment + 4);
        Put(cpu, part.segment, count), Put(cpu, part.segment + 4, u32(g.indices.size() / 3) << 8 | (command & 0xff));
        Put(cpu, part.segment + 8, starts[r] - part.segment - 8);
    }
    Put(cpu, 4, u32(cpu.size()));
    cpu.insert(cpu.end(), gpu.begin(), gpu.end());
    return cpu;
}

// ---- Surfaces ----

// Texcoords, color (0x0c), the shader's light color (0x13) and position (0x12), and the native normal.
using Carried = std::array<double, 14>;
struct Shell { std::vector<V3> pos, normals; std::vector<Carried> carried; std::vector<u32> indices; };

// Loop subdivision of the welded control mesh (one vertex per position); the carried values stay independent on either
// side of every native seam. The result keeps the native bounds.
Shell Subdivide(std::vector<V3> pos, std::vector<Carried> carried, std::vector<u32> indices, int levels) {
    using Edge = std::pair<V3, V3>;
    const auto edge = [](const V3& p, const V3& q) { return p < q ? Edge{p, q} : Edge{q, p}; };
    const auto bounds = Bounds(pos);
    for (int level = 0; level < levels; ++level) {
        std::map<V3, std::set<V3>> neighbors;
        std::map<Edge, std::vector<V3>> opposite;
        for (size_t f = 0; f < indices.size(); f += 3)
            for (int r = 0; r < 3; ++r) {
                const V3 &p = pos[indices[f + r]], &q = pos[indices[f + (r + 1) % 3]];
                neighbors[p].insert(q), neighbors[q].insert(p);
                opposite[edge(p, q)].push_back(pos[indices[f + (r + 2) % 3]]);
            }
        std::map<V3, std::vector<V3>> boundary;
        std::map<Edge, V3> edge_pos;
        for (const auto& [e, across] : opposite) {
            if (across.size() == 1) {
                boundary[e.first].push_back(e.second), boundary[e.second].push_back(e.first);
                edge_pos[e] = (e.first + e.second) * 0.5;
            } else if (across.size() == 2) {
                edge_pos[e] = ((e.first + e.second) * 3 + across[0] + across[1]) * 0.125;
            } else {
                Fail("non-manifold shell");
            }
        }
        std::map<V3, V3> vertex_pos;
        for (const auto& [p, adjacent] : neighbors) {
            if (const auto b = boundary.find(p); b != boundary.end()) {
                if (b->second.size() != 2) Fail("non-manifold shell boundary");
                vertex_pos[p] = (p * 6 + b->second[0] + b->second[1]) * 0.125;
            } else {
                const double n = double(adjacent.size()), beta = (5 / 8. - std::pow(3 / 8. + std::cos(2 * kPi / n) / 4, 2)) / n;
                V3 sum{};
                for (const V3& q : adjacent) sum = sum + q;
                vertex_pos[p] = p * (1 - n * beta) + sum * beta;
            }
        }
        std::vector<V3> next;
        for (const V3& p : pos) next.push_back(vertex_pos.at(p));
        std::vector<Carried> next_carried = carried;
        std::map<std::pair<u32, u32>, u32> mids;
        const auto split = [&](u32 i, u32 j) {
            const auto [it, fresh] = mids.try_emplace(std::minmax(i, j), u32(next.size()));
            if (fresh) {
                next.push_back(edge_pos.at(edge(pos[i], pos[j])));
                Carried c;
                for (size_t k = 0; k < c.size(); ++k) c[k] = (carried[i][k] + carried[j][k]) / 2;
                next_carried.push_back(c);
            }
            return it->second;
        };
        std::vector<u32> faces;
        for (size_t f = 0; f < indices.size(); f += 3) {
            const u32 a = indices[f], b = indices[f + 1], c = indices[f + 2];
            const u32 ab = split(a, b), bc = split(b, c), ca = split(c, a);
            faces.insert(faces.end(), {a, ab, ca, ab, b, bc, ca, bc, c, ab, bc, ca});
        }
        pos = std::move(next), carried = std::move(next_carried), indices = std::move(faces);
    }
    const auto limits = Bounds(pos);
    for (V3& p : pos)
        for (int k = 0; k < 3; ++k)
            p[k] = bounds[k].first + (p[k] - limits[k].first) * (bounds[k].second - bounds[k].first) / (limits[k].second - limits[k].first);
    std::map<V3, V3> sums;
    for (size_t f = 0; f < indices.size(); f += 3) {
        const V3 &a = pos[indices[f]], &b = pos[indices[f + 1]], &c = pos[indices[f + 2]];
        const V3 cross = Cross(b - a, c - a);
        for (const V3* p : {&a, &b, &c}) sums[*p] = sums[*p] + cross;
    }
    std::vector<V3> normals;
    for (const V3& p : pos) normals.push_back(Normalized(sums.at(p)));
    return {std::move(pos), std::move(normals), std::move(carried), std::move(indices)};
}

// Face-on contours in a 200-unit button diameter, traced from the controller reference.
std::vector<std::vector<V2>> GlyphPaths(char letter, int curve = 16) {
    if (letter == 'A') return {{{47, 165}, {88, 36}, {112, 36}, {155, 165}, {132, 165}, {122, 135}, {79, 135}, {70, 165}}, {{84, 115}, {115, 115}, {99, 62}}};
    if (letter == 'X') return {{{47, 38}, {73, 38}, {100, 82}, {127, 38}, {153, 38}, {113, 99}, {154, 162}, {129, 162}, {100, 115}, {71, 162}, {46, 162}, {87, 99}}};
    if (letter == 'Y') return {{{48, 36}, {74, 36}, {100, 84}, {127, 36}, {152, 36}, {111, 108}, {111, 165}, {89, 165}, {89, 108}}};
    // B: lines and cubic Béziers (two control points and the end).
    using Run = std::vector<double>;
    const auto contour = [curve](V2 start, std::initializer_list<Run> runs) {
        std::vector<V2> points{start};
        for (const Run& r : runs) {
            if (r.size() == 2) {
                points.push_back({r[0], r[1]});
                continue;
            }
            const auto [x, y] = points.back();
            for (int k = 1; k <= curve; ++k) {
                const double t = double(k) / curve, u = 1 - double(k) / curve;
                points.push_back({u * u * u * x + 3 * u * u * t * r[0] + 3 * u * t * t * r[2] + t * t * t * r[4],
                                  u * u * u * y + 3 * u * u * t * r[1] + 3 * u * t * t * r[3] + t * t * t * r[5]});
            }
        }
        return points;
    };
    return {contour({59, 37}, {{99, 37}, {143, 37, 148, 80, 124, 96}, {154, 106, 149, 163, 104, 163}, {59, 163}}),
            contour({80, 56}, {{100, 56}, {125, 56, 125, 88, 100, 88}, {80, 88}}),
            contour({80, 106}, {{102, 106}, {132, 106, 132, 143, 102, 143}, {80, 143}})};
}

struct Surface { std::vector<V3> pos, normals; std::vector<u32> indices; std::vector<double> shades; };

// A molded insert on the dome, including the walls around both counters of B.
Surface XboxInlay(char letter, double cx, double cy, double radius, double center_z, double sphere, int curve) {
    const auto round7 = [](double v) { return std::nearbyint(v * 1e7) / 1e7; };
    std::vector<std::vector<V2>> paths;
    for (const auto& path : GlyphPaths(letter, curve)) {
        auto& pts = paths.emplace_back();
        for (const auto& [x, y] : path) pts.push_back({round7((x - 100) * .01), round7((100 - y) * .01)});
    }
    std::vector<std::pair<V2, V2>> edges;
    std::set<double> level_set;
    for (const auto& pts : paths)
        for (size_t i = 0; i < pts.size(); ++i) {
            level_set.insert(pts[i][1]);
            if (pts[i][1] != pts[(i + 1) % pts.size()][1]) edges.push_back({pts[i], pts[(i + 1) % pts.size()]});
        }
    for (int k = -12; k <= 12; ++k) level_set.insert(k / 20.);
    const std::vector<double> levels(level_set.begin(), level_set.end());
    const auto x_at = [&](const std::pair<V2, V2>& e, double y) {
        const auto [a, b] = e;
        return round7(a[0] + (b[0] - a[0]) * (y - a[1]) / (b[1] - a[1]));
    };
    const auto spans = [](const std::pair<V2, V2>& e, double y) { return std::min(e.first[1], e.second[1]) <= y && y <= std::max(e.first[1], e.second[1]); };
    // Every span on a row uses the same breakpoints, including where a counter opens.
    std::map<double, std::vector<double>> rows;
    for (const double y : levels) {
        std::set<double> xs;
        for (int k = -12; k <= 12; ++k) xs.insert(k / 20.);
        for (const auto& e : edges)
            if (spans(e, y)) xs.insert(x_at(e, y));
        rows[y].assign(xs.begin(), xs.end());
    }
    Surface s;
    const auto vertex = [&](double x, double y, double lift, double nx = 0, double ny = 0, double nz = 1, double shade = 1) {
        const double sx = x * radius, sy = y * radius, sz = std::sqrt(sphere * sphere - sx * sx - sy * sy);
        s.pos.push_back({cx + sx, cy + sy, center_z + sz + lift * radius});
        s.normals.push_back(Normalized({nx + nz * sx / sz, ny + nz * sy / sz, nz}));
        s.shades.push_back(shade);
        return u32(s.pos.size() - 1);
    };
    std::map<V2, u32> top;
    std::vector<V2> xy;  // the top's vertices, by index
    const auto span = [&](double y, double left, double right) {
        std::vector<u32> out;
        for (const double x : rows.at(y))
            if (left <= x && x <= right) {
                const auto [it, fresh] = top.try_emplace({x, y}, 0);
                if (fresh) it->second = vertex(x, y, .043), xy.push_back({x, y});
                out.push_back(it->second);
            }
        return out;
    };
    for (size_t l = 0; l + 1 < levels.size(); ++l) {
        const double lo = levels[l], hi = levels[l + 1], mid = (lo + hi) / 2;
        std::vector<std::pair<V2, V2>> active;
        for (const auto& e : edges)
            if (std::min(e.first[1], e.second[1]) < mid && mid < std::max(e.first[1], e.second[1])) active.push_back(e);
        std::ranges::stable_sort(active, {}, [&](const auto& e) { return x_at(e, mid); });
        for (size_t k = 0; k + 1 < active.size(); k += 2) {
            const auto lower = span(lo, x_at(active[k], lo), x_at(active[k + 1], lo)), upper = span(hi, x_at(active[k], hi), x_at(active[k + 1], hi));
            if (lower.empty() || upper.empty()) continue;
            for (size_t i = 0, j = 0; i + 1 < lower.size() || j + 1 < upper.size();) {
                if (j + 1 == upper.size() || (i + 1 < lower.size() && s.pos[lower[i + 1]][0] <= s.pos[upper[j + 1]][0])) {
                    s.indices.insert(s.indices.end(), {lower[i], lower[i + 1], upper[j]});
                    ++i;
                } else {
                    s.indices.insert(s.indices.end(), {lower[i], upper[j + 1], upper[j]});
                    ++j;
                }
            }
        }
    }
    // The tessellated top's boundary loops get the beveled walls: a dark seat and a progressively brighter colored bevel.
    std::set<std::pair<u32, u32>> boundary;
    for (size_t f = 0; f < s.indices.size(); f += 3)
        for (int r = 0; r < 3; ++r) {
            const u32 i = s.indices[f + r], j = s.indices[f + (r + 1) % 3];
            if (!boundary.erase({j, i})) boundary.insert({i, j});
        }
    std::map<u32, u32> following;
    for (const auto& [i, j] : boundary) following[i] = j;
    constexpr double walls[][4]{{.006, .041, 32, .93}, {.011, .036, 59, .79}, {.013, .027, 85, .56},
                                {.013, .010, 90, .24}, {.020, .007, 45, .028}, {.023, -.002, 75, .018}};
    while (!following.empty()) {
        const u32 start = following.begin()->first;
        std::vector<u32> loop{start};
        for (;;) {
            const auto it = following.find(loop.back());
            if (it == following.end()) Fail("open inlay boundary");
            const u32 next = it->second;
            following.erase(it);
            if (next == start) break;
            loop.push_back(next);
        }
        const size_t n = loop.size();
        std::vector<V2> pts, sides;
        for (const u32 k : loop) pts.push_back(xy.at(k));
        for (size_t j = 0; j < n; ++j) {
            const auto [x, y] = pts[j];
            const auto [u, v] = pts[(j + 1) % n];
            const double length = std::hypot(u - x, v - y);
            sides.push_back({(v - y) / length, (x - u) / length});
        }
        std::vector<u32> prev = loop;
        for (const auto& [out, lift, tilt, shade] : walls) {
            const double angle = tilt * (kPi / 180);
            std::vector<u32> ring;
            for (size_t j = 0; j < n; ++j) {
                const V2 a = sides[(j + n - 1) % n], b = sides[j];
                const double dx = a[0] + b[0], dy = a[1] + b[1], miter = 1 + a[0] * b[0] + a[1] * b[1], scale = std::sin(angle) / std::hypot(dx, dy);
                ring.push_back(vertex(pts[j][0] + out * dx / miter, pts[j][1] + out * dy / miter, lift, dx * scale, dy * scale, std::cos(angle), shade));
            }
            for (size_t j = 0; j < n; ++j) {
                const size_t k = (j + 1) % n;
                s.indices.insert(s.indices.end(), {prev[j], ring[j], ring[k], prev[j], ring[k], prev[k]});
            }
            prev = std::move(ring);
        }
    }
    return s;
}

// The round polished Xbox shell on the native footprint, pivot, skirt depth and bevel height, and its molded letter.
std::pair<Surface, Surface> XboxCap(const std::vector<V3>& native, char letter, int segments, std::array<int, 3> rows, int curve) {
    const auto [xs, ys, zs] = Bounds(native);
    const double cx = (xs.first + xs.second) / 2, cy = (ys.first + ys.second) / 2, radius = (xs.second - xs.first) / 2;
    const double back = zs.first, front = zs.second, angle = .32;
    const double fillet = std::min(.103 * radius, (front - back) * .54), shoulder = radius - fillet * (1 - std::sin(angle));
    const double sphere = shoulder / std::sin(angle), rim_z = front - fillet * std::cos(angle), heel = .018 * radius;
    std::vector<V3> profile;  // radius, height, normal angle
    for (int step = 1; step <= rows[0]; ++step) {
        const double t = angle * step / rows[0];
        profile.push_back({sphere * std::sin(t), front + sphere * (std::cos(t) - std::cos(angle)), t});
    }
    for (int step = 1; step <= rows[1]; ++step) {
        const double t = angle + (kPi / 2 - angle) * step / rows[1];
        profile.push_back({shoulder + fillet * (std::sin(t) - std::sin(angle)), rim_z + fillet * std::cos(t), t});
    }
    for (int step = 0; step <= rows[2]; ++step) {
        const double t = kPi / 2 + kPi / 2 * step / rows[2];
        profile.push_back({radius - heel + heel * std::sin(t), back + heel * (1 + std::cos(t)), t});
    }
    Surface body;
    body.pos.push_back({cx, cy, front + sphere * (1 - std::cos(angle))}), body.normals.push_back({0, 0, 1});
    const u32 seg = u32(segments);
    for (u32 row = 0; row < profile.size(); ++row) {
        const auto [r, z, normal_angle] = profile[row];
        for (u32 i = 0; i < seg; ++i) {
            const double x = std::cos(2 * kPi * i / segments), y = std::sin(2 * kPi * i / segments);
            body.pos.push_back({cx + r * x, cy + r * y, z});
            body.normals.push_back({std::sin(normal_angle) * x, std::sin(normal_angle) * y, std::cos(normal_angle)});
            const u32 a = 1 + row * seg + i, b = 1 + row * seg + (i + 1) % seg;
            if (row) body.indices.insert(body.indices.end(), {a - seg, a, b, a - seg, b, b - seg});
            else body.indices.insert(body.indices.end(), {0, a, b});
        }
    }
    const u32 first = u32(body.pos.size()) - seg;
    body.pos.push_back({cx, cy, back}), body.normals.push_back({0, 0, -1});
    for (u32 i = 0; i < seg; ++i) body.indices.insert(body.indices.end(), {first + seg, first + (i + 1) % seg, first + i});
    // the letter about as tall as the PlayStation symbols (~0.77 units; the outline at the cap's full radius is 0.86)
    constexpr double kLetter = 0.9;
    return {std::move(body), XboxInlay(letter, cx, cy, radius * kLetter, front - sphere * std::cos(angle), sphere, curve)};
}

// ---- The prompt parts ----

constexpr V2 kShellUv{0.0625, 0.0625}, kInkUv{0.9375, 0.0625};  // the face textures' black and ink swatches
constexpr V3 kWhite{1, 1, 1};

// The 36-byte button stream: color, texcoords, a zero half4 and the color again as half4.
Attributes ButtonAttributes(const std::vector<V3>& pos, const std::vector<V3>& normals, const std::vector<V2>& uv, const std::vector<V3>& color) {
    Attributes a;
    for (size_t i = 0; i < pos.size(); ++i) {
        a[0x01].push_back(W(pos[i])), a[0x02].push_back(W(normals[i])), a[0x0c].push_back(W(color[i]));
        a[0x0f].push_back({uv[i][0], uv[i][1], 0, 0}), a[0x12].push_back({}), a[0x13].push_back(W(color[i]));
    }
    return a;
}
std::vector<V3> Colors(const Shell& s) {
    std::vector<V3> out;
    for (const Carried& c : s.carried) out.push_back({c[2], c[3], c[4]});
    return out;
}
std::vector<V3> NativeNormals(const Shell& s) {
    std::vector<V3> out;
    for (const Carried& c : s.carried) out.push_back(Normalized({c[11], c[12], c[13]}));
    return out;
}
// The native shell's light (0x12 position, 0x13 color) on its subdivision, so the shading falls where the native's does.
Attributes NativeLight(Attributes a, const Shell& s) {
    for (size_t i = 0; i < s.carried.size(); ++i) {
        const Carried& c = s.carried[i];
        a[0x12][i] = {c[8], c[9], c[10], 0}, a[0x13][i] = {c[5], c[6], c[7], 0};
    }
    return a;
}

// The native shell subdivided like the review models, keeping its texcoords and vertex colors.
Shell Subdivided(const Mesh& m, const Part& part, V3 (*transform)(V3) = nullptr) {
    const Attributes a = m.Decode(part);
    std::vector<V3> pos;
    std::vector<Carried> carried;
    for (u32 i = 0; i < part.vertices; ++i) {
        const V4 &p = a.at(0x01)[i], &uv = a.at(0x0f)[i], &c = a.at(0x0c)[i], &l = a.at(0x13)[i], &lp = a.at(0x12)[i], &n = a.at(0x02)[i];
        pos.push_back(transform ? transform(Xyz(p)) : Xyz(p));
        carried.push_back({uv[0], uv[1], c[0], c[1], c[2], l[0], l[1], l[2], lp[0], lp[1], lp[2], n[0], n[1], n[2]});
    }
    Shell s = Subdivide(std::move(pos), std::move(carried), Flip(m.Triangles(part)), 2);
    s.indices = Flip(std::move(s.indices));
    return s;
}

// The R1 shell to a square key: the edge profile kept, the center narrowed (the review keycap).
V3 Squared(V3 p, double inset = 0.368, double edge = 0.60) {
    const double x = std::fabs(p[0]);
    return {std::copysign(x >= edge ? x - inset : x * (edge - inset) / edge, p[0]), p[1], p[2]};
}

// The R1 shell squared into a key, its face (+y) flattened: the bumper's face is a cylinder across x, which reads as a
// dented key. The fitted parabola y0 - k x^2 is added back to every vertex. Flat geometry, domed shading: the face's
// normals lean out like the native cap's, so its light falls off the same way.
Shell SquareKey(const Mesh& m, const Part& part, double dome = 0.7) {
    Shell s = Subdivided(m, part, [](V3 p) { return Squared(p); });
    std::vector<V2> face;
    for (size_t i = 0; i < s.pos.size(); ++i)
        if (s.normals[i][1] > 0.8 && std::fabs(s.pos[i][0]) < 0.35) face.push_back({s.pos[i][0] * s.pos[i][0], s.pos[i][1]});
    double mx = 0, my = 0, sxy = 0, sxx = 0;
    for (const auto& [a, b] : face) mx += a / face.size(), my += b / face.size();
    for (const auto& [a, b] : face) sxy += (a - mx) * (b - my), sxx += (a - mx) * (a - mx);
    const double k = -sxy / sxx;
    for (V3& p : s.pos) p[1] += k * p[0] * p[0];
    const auto bounds = Bounds(s.pos);
    const double zc = (bounds[2].first + bounds[2].second) / 2;
    for (size_t i = 0; i < s.pos.size(); ++i) {
        const auto [nx, ny, nz] = s.normals[i];
        s.normals[i] = Normalized({nx + (dome - 2 * k) * s.pos[i][0] * ny, ny, nz + dome * (s.pos[i][2] - zc) * ny});
    }
    return s;
}

// The square key on an R1/L1 shell; its top face maps to `region` (u0, v0, u1, v1) of the atlas.
Geometry Keycap(const Mesh& m, const Part& part, std::array<double, 4> region) {
    Shell s = SquareKey(m, part);
    const auto b = Bounds(s.pos);
    std::vector<V2> uv;
    for (const V3& p : s.pos)
        uv.push_back({region[0] + (region[2] - region[0]) * (p[0] - b[0].first) / (b[0].second - b[0].first),
                      region[1] + (region[3] - region[1]) * (p[2] - b[2].first) / (b[2].second - b[2].first)});
    return {NativeLight(ButtonAttributes(s.pos, s.normals, uv, Colors(s)), s), std::move(s.indices)};
}

// The minigamebutton shader's rounded normal (half4 0x12) for a key, as the native round cap has it: xy twice and a bit its
// position (the key's rounded square mapped to the cap's circle), z 1.07 at the dome's top, 0.99 at its edge, then 0.42
// down to -0.42 along the side.
std::vector<V4> ButtonShading(const std::vector<V3>& pos, const std::vector<V3>& normals, double cx, double cy, double half, double radius = 0.675) {
    double top = -INFINITY, bottom = INFINITY;
    for (size_t i = 0; i < pos.size(); ++i)
        if (normals[i][2] <= 0.5) top = std::max(top, pos[i][2]), bottom = std::min(bottom, pos[i][2]);
    if (top < bottom) top = 0, bottom = -1;
    std::vector<V4> out;
    for (size_t i = 0; i < pos.size(); ++i) {
        const double dx = pos[i][0] - cx, dy = pos[i][1] - cy, r = std::hypot(dx, dy);
        const double rc = std::min(1., std::pow(std::pow(std::fabs(dx), 8) + std::pow(std::fabs(dy), 8), 1 / 8.) / half) * radius;
        const double k = r ? 2.05 * rc / r : 0;
        const double h = normals[i][2] > 0.5 ? 1.074 - 0.085 * std::pow(std::min(1., rc / 0.65), 2)
                                             : 0.415 - 0.83 * std::min(1., std::max(0., (top - pos[i][2]) / (top - bottom ? top - bottom : 1)));
        out.push_back({dx * k, dy * k, h, 0});
    }
    return out;
}

// The square key where a round face button is: the R1 key turned to the camera, `half` wide each side.
Geometry FaceKey(const Mesh& m, const Part& part, const Shell& key, double half = 0.6) {
    const auto [xs, ys, zs] = Bounds(m.Positions(part));
    const auto [kx, ky, kz] = Bounds(key.pos);
    const double s = 2 * half / (kx.second - kx.first), cx = (xs.first + xs.second) / 2, cy = (ys.first + ys.second) / 2;
    std::vector<V3> pos, normals;
    std::vector<V2> uv;
    for (size_t i = 0; i < key.pos.size(); ++i) {
        const auto [x, y, z] = key.pos[i];
        const auto [nx, ny, nz] = key.normals[i];
        pos.push_back({cx + (x - (kx.first + kx.second) / 2) * s, cy - (z - (kz.first + kz.second) / 2) * s, zs.second + (y - ky.second) * s});
        normals.push_back({nx, -nz, ny});
        uv.push_back({(pos.back()[0] - cx) / (2 * half) + 0.5, (cy - pos.back()[1]) / (2 * half) + 0.5});
    }
    Geometry g{ButtonAttributes(pos, normals, uv, std::vector<V3>(pos.size(), kWhite)), key.indices};
    g.values[0x12] = ButtonShading(pos, normals, cx, cy, half), g.values[0x13].assign(pos.size(), {0.9, 0.9, 0.9, 0});
    return g;
}

// RB/LB: the subdivided bumper with its legend projected on the printed face.
Geometry Bumper(const Mesh& m, const Part& part) {
    Shell s = Subdivided(m, part);
    std::vector<V2> uv;
    for (const V3& p : s.pos) uv.push_back({0.5 + p[0] / 2.55, 0.705 + p[2] / 2.55});
    return {NativeLight(ButtonAttributes(s.pos, NativeNormals(s), uv, Colors(s)), s), std::move(s.indices)};
}

// RT/LT: the subdivided trigger with its legend projected on the printed patch, which faces about (0, 3, 1).
Geometry Trigger(const Mesh& m, const Part& part) {
    Shell s = Subdivided(m, part);
    std::vector<V2> uv;
    for (size_t i = 0; i < s.pos.size(); ++i) {
        const auto [x, y, z] = s.pos[i];
        const Carried& c = s.carried[i];
        uv.push_back(c[1] < .7 && (c[0] != 0 || c[1] != 0) ? V2{.5 - x / 2.15, .295 + (y - .28 - 3 * (z - .65)) / (std::sqrt(10.) * 2.15)} : V2{});
    }
    return {NativeLight(ButtonAttributes(s.pos, NativeNormals(s), uv, Colors(s)), s), std::move(s.indices)};
}

// The trigger prompt's camera: the fire's plane normal; screen right is +x and screen down kTriggerDown.
const V3 kTriggerView{0, 0.83 / std::hypot(0.83, 0.56), 0.56 / std::hypot(0.83, 0.56)}, kTriggerDown{0, -kTriggerView[2], kTriggerView[1]};

// The centre of a trigger shell's face as the camera sees it (the shell's space: the trigger's hinge is its origin).
V3 TriggerFace(const Mesh& m, const Part& part) {
    const auto shell = m.Positions(part);
    double cx = 0, front = -INFINITY, d0 = INFINITY, d1 = -INFINITY;
    for (const V3& p : shell)
        cx += p[0] / shell.size(), front = std::max(front, Dot(p, kTriggerView)), d0 = std::min(d0, Dot(p, kTriggerDown)),
            d1 = std::max(d1, Dot(p, kTriggerDown));
    return V3{cx, 0, 0} + kTriggerView * front + kTriggerDown * ((d0 + d1) / 2);
}

// The square R1 key on a trigger's hinge, turned to the trigger prompt's camera, its face just in front of the fire's plane:
// the trigger's pull only tilts it (a key moved by the swing showed the panel under it). Its legend fills the trigger's
// atlas region, which the native UVs read upside down (the legend's rows grow with -z).
Geometry TriggerKey(const Mesh& m, const Part& part, const Shell& key) {
    const V3 &view = kTriggerView, &down = kTriggerDown;
    const auto frame = [&](double x, double n, double d) { return V3{x, 0, 0} + view * n + down * d; };
    const auto [kx, ky, kz] = Bounds(key.pos);
    const V3 centre = frame(TriggerFace(m, part)[0], 0.1, 0);
    std::vector<V3> pos, normals;
    std::vector<V2> uv;
    for (size_t i = 0; i < key.pos.size(); ++i) {
        const auto [x, y, z] = key.pos[i];
        pos.push_back(centre + frame(x - (kx.first + kx.second) / 2, y - ky.second, z - (kz.first + kz.second) / 2));
        normals.push_back(frame(key.normals[i][0], key.normals[i][1], key.normals[i][2]));
        uv.push_back({.75 - .5 * (x - kx.first) / (kx.second - kx.first), .5 - .5 * (z - kz.first) / (kz.second - kz.first)});
    }
    return {ButtonAttributes(pos, normals, uv, std::vector<V3>(pos.size(), kWhite)), key.indices};
}

// A fire ring around a key: the same vertices, skinning and triangles, the positions moved.
Geometry Fire(const Mesh& m, const Part& part, const std::function<V3(V3)>& move) {
    Geometry g{{}, m.Triangles(part), true};
    for (const V3& p : m.Positions(part)) g.values[0x01].push_back(W(move(p)));
    return g;
}
// The bumper fire (MG_e681102c) seen tilted 30 degrees from its button: its top and bottom bands read thicker than its sides,
// which the button also hides in part. Their outer part is brought 20% towards the inner edge (y 0.498).
V3 ThinFire(V3 p) {
    constexpr double kInner = 0.498, kKeep = 0.8;
    return std::fabs(p[1]) <= kInner ? p : V3{p[0], std::copysign(kInner + (std::fabs(p[1]) - kInner) * kKeep, p[1]), p[2]};
}
V3 FireSquircle(V3 p) {  // the round fire pushed out to a rounded square, scaled from the button to the key
    constexpr double scale = 0.6 / 0.675, power = 5;
    const double r = std::hypot(p[0], p[1]);
    const double k = r ? scale * std::pow(std::pow(std::fabs(p[0] / r), power) + std::pow(std::fabs(p[1] / r), power), -1 / power) : scale;
    return {p[0] * k, p[1] * k, p[2]};
}

// A/B/X/Y: the round polished shell and the molded letter, colored by the face texture's swatches.
Geometry FaceCap(const Mesh& m, const Part& part, char letter) {
    auto [body, inlay] = XboxCap(m.Positions(part), letter, 64, {6, 6, 3}, 6);
    std::vector<V2> uv(body.pos.size(), kShellUv);
    std::vector<V3> color(body.pos.size(), kWhite);
    for (const double shade : inlay.shades) uv.push_back(kInkUv), color.push_back({shade, shade, shade});
    std::vector<u32> indices = body.indices;
    for (const u32 i : inlay.indices) indices.push_back(i + u32(body.pos.size()));
    body.pos.insert(body.pos.end(), inlay.pos.begin(), inlay.pos.end());
    body.normals.insert(body.normals.end(), inlay.normals.begin(), inlay.normals.end());
    return {ButtonAttributes(body.pos, body.normals, uv, color), Flip(std::move(indices))};
}

// ---- Textures ----

using ImageResize::Image;
using ImageResize::Lanczos;
using ImageResize::Resize;

double Bicubic(double x) {
    constexpr double a = -0.5;
    x = std::fabs(x);
    return x < 1 ? ((a + 2) * x - (a + 3)) * x * x + 1 : x < 2 ? (((x - 5) * x + 8) * x - 4) * a : 0;
}
u8 Byte(float v) { return u8(std::clamp(std::nearbyint(v), 0.f, 255.f)); }

// The GoWIII_en distance-field letters of the Xbox legends, at 16 times the atlas (the SMF2 metrics' sixteenths of a texel):
// the mask and its offset from the pen on the baseline.
struct Glyph { Image mask; int dx, dy, advance; };
std::map<char, Glyph> PromptAlphabet(const std::filesystem::path& lang_wad) {
    const Bytes wad = ReadFile(lang_wad);
    const auto defs = Definitions(wad);
    const auto smf = Payload(wad, defs, "SMF_0", 7), texture = Payload(wad, defs, "TXR_GoWIII_en", 0xd0001);
    if (smf.size() < 84) Fail("incomplete GoWIII_en SMF2 header");
    const std::string_view font(reinterpret_cast<const char*>(smf.data() + 4), strnlen(reinterpret_cast<const char*>(smf.data() + 4), 64));
    const auto dds = std::string_view(reinterpret_cast<const char*>(texture.data()), texture.size()).find("DDS ");
    if (std::memcmp(smf.data(), "SMF2", 4) || font != "GoWIII_en" || dds == std::string_view::npos) Fail("expected the GoWIII_en SMF2 font");
    const int height = Get<u16>(smf, 70), width = Get<u16>(smf, 68);
    if (!width || !height || Get<u32>(texture, dds + 16) != u32(width) || Get<u32>(texture, dds + 12) != u32(height) ||
        Get<u32>(texture, dds + 88) != 8 || dds + 128 + size_t(width) * height > texture.size())
        Fail("unexpected glyph atlas layout");
    const auto atlas = texture.subspan(dds + 128);
    std::map<char, Glyph> glyphs;
    for (u32 i = 0, count = Get<u16>(smf, 76); i < count; ++i) {
        const size_t at = 84 + 20 * size_t(i);
        const u32 code = Get<u32>(smf, at + 16);
        if (code < 32 || code > 126) continue;
        const char ch = char(code);
        const int adv = Get<std::int16_t>(smf, at + 12);
        if (ch == ' ') {
            glyphs.insert_or_assign(' ', Glyph{Image(1, 1, 1), 0, 0, adv});
            continue;
        }
        const int u = Get<std::int16_t>(smf, at), v = Get<std::int16_t>(smf, at + 2), ascent = Get<std::int16_t>(smf, at + 4);
        const int descent = Get<std::int16_t>(smf, at + 6), bearing = Get<std::int16_t>(smf, at + 8), right = Get<std::int16_t>(smf, at + 10);
        const int left = int(std::floor(u / 16.)) - 2, top = int(std::floor(v / 16.)) - 2;
        const int fw = int(std::ceil((u + right + bearing) / 16.)) + 2 - left, fh = int(std::ceil((v + ascent + descent) / 16.)) + 2 - top;
        if (fw <= 0 || fh <= 0 || fw > width + 4 || fh > height + 4) Fail("invalid prompt glyph dimensions");
        Image field(fw, fh, 1);
        for (int y = 0; y < fh; ++y)
            for (int x = 0; x < fw; ++x)
                if (left + x >= 0 && left + x < width && top + y >= 0 && top + y < height) field.at(x, y) = atlas[size_t(top + y) * width + left + x];
        const Image smooth = Resize(field, fw * 16, fh * 16, Bicubic, 2);
        int x0 = smooth.w, y0 = smooth.h, x1 = 0, y1 = 0;
        for (int y = 0; y < smooth.h; ++y)
            for (int x = 0; x < smooth.w; ++x)
                if (Byte(smooth.at(x, y)) >= 128) x0 = std::min(x0, x), y0 = std::min(y0, y), x1 = std::max(x1, x + 1), y1 = std::max(y1, y + 1);
        if (x1 <= x0) continue;
        Glyph g{Image(x1 - x0, y1 - y0, 1), left * 16 - u - bearing + x0, top * 16 - v - ascent + y0, adv};
        for (int y = y0; y < y1; ++y)
            for (int x = x0; x < x1; ++x) g.mask.at(x - x0, y - y0) = Byte(smooth.at(x, y)) >= 128 ? 255.f : 0.f;
        glyphs.insert_or_assign(ch, std::move(g));
    }
    for (const char req : {'L', 'R', 'B', 'T'})
        if (!glyphs.contains(req)) Fail("incomplete prompt alphabet");
    return glyphs;
}

const std::map<char, Glyph>* CachedAlphabet(const std::filesystem::path& lang_wad) {
    static std::mutex m;
    static std::filesystem::path cached_path;
    static std::map<char, Glyph> cached;
    std::scoped_lock lock(m);
    if (lang_wad.empty()) return cached.empty() ? nullptr : &cached;
    if (cached_path != lang_wad) {
        try {
            cached = PromptAlphabet(lang_wad);
            cached_path = lang_wad;
        } catch (...) {
            return nullptr;
        }
    }
    return &cached;
}

// A bumper or trigger legend in its 256-texel atlas: R1/L1 in R_UI have a 51-texel cap height and their baseline at y=206;
// a trigger's is upside down.
Image XboxLegend(const std::map<char, Glyph>& glyphs, std::string_view text, int size = 256) {
    struct Placed { const Glyph* g; int x, y; };
    std::vector<Placed> run;
    int pen = 0, left = INT32_MAX, top = INT32_MAX, right = INT32_MIN, bottom = INT32_MIN;
    for (const char ch : text) {
        const Glyph& g = glyphs.at(ch);
        run.push_back({&g, pen + g.dx, g.dy});
        left = std::min(left, pen + g.dx), top = std::min(top, g.dy);
        right = std::max(right, pen + g.dx + g.mask.w), bottom = std::max(bottom, g.dy + g.mask.h);
        pen += g.advance;
    }
    Image ink(right - left, bottom - top, 1);
    for (const auto& [g, x, y] : run)
        for (int j = 0; j < g->mask.h; ++j)
            for (int i = 0; i < g->mask.w; ++i)
                if (g->mask.at(i, j)) ink.at(x - left + i, y - top + j) = 255;
    const double scale = 51. / 256 * size / 370;
    const Image mark = Resize(ink, int(std::nearbyint(ink.w * scale)), int(std::nearbyint(ink.h * scale)), Lanczos, 3);
    const int x = (size - mark.w) / 2, y = int(std::nearbyint(size * 206. / 256 + top * scale));
    Image image(size, size, 3, 7);
    for (int j = 0; j < mark.h; ++j)
        for (int i = 0; i < mark.w; ++i)
            if (x + i >= 0 && x + i < size && y + j >= 0 && y + j < size)
                for (int k = 0; k < 3; ++k) image.at(x + i, y + j, k) = (255.f * Byte(mark.at(i, j)) + 7.f * (255 - Byte(mark.at(i, j)))) / 255;
    if (!text.ends_with('T')) return image;
    Image turned(size, size, 3);
    for (int j = 0; j < size; ++j)
        for (int i = 0; i < size; ++i)
            for (int k = 0; k < 3; ++k) turned.at(i, j, k) = image.at(size - 1 - i, size - 1 - j, k);
    return turned;
}

// The native layout: the bumper's legend in the lower half, the trigger's upside down in the upper half.
Image ShoulderAtlas(const std::map<char, Glyph>& glyphs, std::string_view bumper, std::string_view trigger) {
    Image atlas = XboxLegend(glyphs, bumper);
    const Image upper = XboxLegend(glyphs, trigger);
    std::copy_n(upper.px.begin(), size_t(atlas.w) * 128 * 3, atlas.px.begin());
    return atlas;
}

bool Inside(const std::vector<V2>& polygon, double x, double y) {  // even-odd
    bool in = false;
    for (size_t i = 0, j = polygon.size() - 1; i < polygon.size(); j = i++)
        if ((polygon[i][1] > y) != (polygon[j][1] > y) &&
            x < polygon[j][0] + (polygon[i][0] - polygon[j][0]) * (y - polygon[j][1]) / (polygon[i][1] - polygon[j][1]))
            in = !in;
    return in;
}

// The letter where the native symbol is, for the parts that keep the native shell (win and fail), and the swatches.
Image FaceTexture(char letter, std::array<float, 3> ink, int size = 128) {
    Image image(size, size, 3);
    const auto paint = [&](int x, int y, std::array<float, 3> c) { std::copy(c.begin(), c.end(), &image.at(x, y)); };
    const double r = size * 0.37, scale = size * 0.62 / 128 * 0.8;  // the letter about as tall as the native symbol
    auto paths = GlyphPaths(letter);
    for (auto& path : paths)
        for (V2& p : path) p = {size / 2. + (p[0] - 100) * scale, size / 2. + (p[1] - 100) * scale};
    for (int y = 0; y < size; ++y)
        for (int x = 0; x < size; ++x) {
            if (std::hypot(x - size / 2., y - size / 2.) <= r) paint(x, y, {10, 10, 10});
            for (size_t k = 0; k < paths.size(); ++k)
                if (Inside(paths[k], x, y)) paint(x, y, k ? std::array<float, 3>{10, 10, 10} : ink);
        }
    for (int y = 0; y < size / 8; ++y)
        for (int x = 0; x < size / 8; ++x) paint(size - 1 - x, y, ink), paint(x, y, {0, 0, 0});
    return image;
}

u16 To565(const u8* c) {
    const int r = (c[0] * 31 + 127) / 255, b = (c[2] * 31 + 127) / 255;
    const int g = (c[0] == c[1] && c[1] == c[2]) ? std::min(63, r * 2) : (c[1] * 63 + 127) / 255;
    return u16(r << 11 | g << 5 | b);
}

} // namespace

u32 ExpectedBlockBytes(u32 w, u32 h, u32 mips, bool bc3) {
    const u32 block_bytes = bc3 ? 16u : 8u;
    u32 total = 0;
    for (u32 level = 0; level < mips; ++level)
        total += block_bytes * std::max(1u, ((w >> level) + 3) / 4) * std::max(1u, ((h >> level) + 3) / 4);
    return total;
}

namespace {
void DecodeBc1Block(const u8* in, u8 (&texels)[16][3], bool bc3_color = false) {
    u16 c0, c1;
    u32 cbits;
    std::memcpy(&c0, in, 2), std::memcpy(&c1, in + 2, 2), std::memcpy(&cbits, in + 4, 4);
    const auto expand = [](u16 c, int i) { return i == 0 ? (c >> 11) * 255 / 31 : i == 1 ? (c >> 5 & 63) * 255 / 63 : (c & 31) * 255 / 31; };
    u8 cpal[4][3]{};
    for (int k = 0; k < 3; ++k) {
        cpal[0][k] = u8(expand(c0, k)), cpal[1][k] = u8(expand(c1, k));
        if (bc3_color || c0 > c1) {
            cpal[2][k] = u8((2 * cpal[0][k] + cpal[1][k] + 1) / 3), cpal[3][k] = u8((cpal[0][k] + 2 * cpal[1][k] + 1) / 3);
        } else {
            cpal[2][k] = u8((cpal[0][k] + cpal[1][k]) / 2);
        }
    }
    for (int i = 0; i < 16; ++i) std::memcpy(texels[i], cpal[cbits >> (2 * i) & 3], 3);
}

void DecodeBc3Block(const u8* in, u8 (&texels)[16][4]) {
    const u8 a0 = in[0], a1 = in[1];
    u8 apal[8]{a0, a1};
    if (a0 > a1) {
        for (int i = 1; i < 7; ++i) apal[i + 1] = u8(((7 - i) * a0 + i * a1 + 3) / 7);
    } else {
        for (int i = 1; i < 5; ++i) apal[i + 1] = u8(((5 - i) * a0 + i * a1 + 2) / 5);
        apal[6] = 0, apal[7] = 255;
    }
    u64 abits = 0;
    std::memcpy(&abits, in + 2, 6);
    u8 rgb[16][3];
    DecodeBc1Block(in + 8, rgb, true);
    for (int i = 0; i < 16; ++i) {
        std::memcpy(texels[i], rgb[i], 3);
        texels[i][3] = apal[abits >> (3 * i) & 7];
    }
}

// One 4x4 block: the darkest and brightest texels as endpoints (the legends are two colors and their blend).
} // namespace

void EncodeBc1Block(const u8 (&texels)[16][3], u8* out) {
    int lo = 0, hi = 0;
    const auto luma = [&](int i) { return texels[i][0] * 299 + texels[i][1] * 587 + texels[i][2] * 114; };
    for (int i = 1; i < 16; ++i) lo = luma(i) < luma(lo) ? i : lo, hi = luma(i) > luma(hi) ? i : hi;
    u16 c0 = To565(texels[hi]), c1 = To565(texels[lo]);
    u32 bits = 0;
    if (c0 != c1) {
        if (c0 < c1) std::swap(c0, c1);
        const auto expand = [](u16 c, int i) { return i == 0 ? (c >> 11) * 255 / 31 : i == 1 ? (c >> 5 & 63) * 255 / 63 : (c & 31) * 255 / 31; };
        int palette[4][3];
        for (int k = 0; k < 3; ++k) {
            palette[0][k] = expand(c0, k), palette[1][k] = expand(c1, k);
            palette[2][k] = (2 * palette[0][k] + palette[1][k]) / 3, palette[3][k] = (palette[0][k] + 2 * palette[1][k]) / 3;
        }
        for (int i = 0; i < 16; ++i) {
            int best = 0, best_d = 1 << 30;
            for (int p = 0; p < 4; ++p) {
                int d = 0;
                for (int k = 0; k < 3; ++k) d += (texels[i][k] - palette[p][k]) * (texels[i][k] - palette[p][k]);
                if (d < best_d) best_d = d, best = p;
            }
            bits |= u32(best) << (2 * i);
        }
    }
    std::memcpy(out, &c0, 2), std::memcpy(out + 2, &c1, 2), std::memcpy(out + 4, &bits, 4);
}

void EncodeBc3Block(const u8 (&texels)[16][4], u8* out) {
    u8 lo = 255, hi = 0;
    for (int i = 0; i < 16; ++i) lo = std::min(lo, texels[i][3]), hi = std::max(hi, texels[i][3]);
    out[0] = hi, out[1] = lo;
    u64 bits = 0;
    if (hi != lo) {
        u8 palette[8]{hi, lo};
        for (int p = 1; p < 7; ++p) palette[p + 1] = u8(((7 - p) * hi + p * lo + 3) / 7);
        for (int i = 0; i < 16; ++i) {
            int best = 0, best_d = 256;
            for (int p = 0; p < 8; ++p)
                if (const int d = std::abs(int(texels[i][3]) - palette[p]); d < best_d) best_d = d, best = p;
            bits |= u64(best) << (3 * i);
        }
    }
    std::memcpy(out + 2, &bits, 6);
    u8 rgb[16][3];
    for (int i = 0; i < 16; ++i) std::memcpy(rgb[i], texels[i], 3);
    EncodeBc1Block(rgb, out + 8);
}

namespace {
Bytes EncodeBlocks(const Image& full, u32 mips, bool bc3) {
    Bytes out;
    const size_t block_bytes = bc3 ? 16 : 8;
    for (u32 level = 0; level < mips; ++level) {
        const int w = std::max(4, std::max(1, full.w >> level)), h = std::max(4, std::max(1, full.h >> level));
        const Image image = Resize(full, w, h, Lanczos, 3);
        for (int by = 0; by < (h + 3) / 4; ++by)
            for (int bx = 0; bx < (w + 3) / 4; ++bx) {
                out.resize(out.size() + block_bytes);
                u8* dst = out.data() + out.size() - block_bytes;
                if (bc3) {
                    u8 texels[16][4];
                    for (int i = 0; i < 16; ++i) {
                        const int x = std::min(bx * 4 + i % 4, w - 1), y = std::min(by * 4 + i / 4, h - 1);
                        for (int k = 0; k < 3; ++k) texels[i][k] = Byte(image.at(x, y, k));
                        texels[i][3] = full.c >= 4 ? Byte(image.at(x, y, 3)) : 255;
                    }
                    EncodeBc3Block(texels, dst);
                } else {
                    u8 texels[16][3];
                    for (int i = 0; i < 16; ++i)
                        for (int k = 0; k < 3; ++k)
                            texels[i][k] = Byte(image.at(std::min(bx * 4 + i % 4, w - 1), std::min(by * 4 + i / 4, h - 1), k));
                    EncodeBc1Block(texels, dst);
                }
            }
    }
    return out;
}

// Some native DXT5 textures (TXD43D1443.2B12201C.dds) omit the smallest tail mipmaps despite declaring mips=6 in the DDS
// header, whereas 011C7540 reads the full chain. Decode the last stored level and synthesize the missing tail mips.
Bytes PadBc3Mips(std::span<const u8> native, u32 width, u32 height, u32 mips) {
    Bytes out(native.begin(), native.end());
    const u32 expected = ExpectedBlockBytes(width, height, mips, true);
    if (out.size() == expected) return out;
    if (out.size() > expected) Fail("native BC3 texture exceeds expected mip chain size");
    u32 at = 0, stored = 0, last_off = 0, last_w = 1, last_h = 1;
    for (u32 level = 0; level < mips; ++level) {
        const u32 lw = std::max(1u, width >> level), lh = std::max(1u, height >> level);
        const u32 bytes = 16u * ((lw + 3) / 4) * ((lh + 3) / 4);
        if (at + bytes > out.size()) break;
        last_off = at, last_w = lw, last_h = lh, at += bytes, stored = level + 1;
    }
    if (!stored || at != out.size()) Fail("truncated native BC3 mip chain");
    Image cur(int(last_w), int(last_h), 4);
    const u32 bwx = (last_w + 3) / 4, bhy = (last_h + 3) / 4;
    for (u32 by = 0; by < bhy; ++by)
        for (u32 bx = 0; bx < bwx; ++bx) {
            u8 texels[16][4];
            DecodeBc3Block(out.data() + last_off + (size_t(by) * bwx + bx) * 16, texels);
            for (u32 i = 0; i < 16; ++i) {
                const u32 x = bx * 4 + i % 4, y = by * 4 + i / 4;
                if (x < last_w && y < last_h)
                    for (int k = 0; k < 4; ++k) cur.at(int(x), int(y), k) = texels[i][k];
            }
        }
    const Bytes tail = EncodeBlocks(cur, mips - stored + 1, true);
    const u32 skip = 16u * bwx * bhy;
    out.insert(out.end(), tail.begin() + skip, tail.end());
    return out;
}
} // namespace

namespace {
struct PatchSlice {
    u16 x0, y0, x1, y1;
    std::span<const u8> px;
};

Bytes PatchAtlas(std::span<const u8> base, u32 w, u32 h, u32 mips, std::span<const PatchSlice> patches, bool bc3) {
    Bytes out(base.begin(), base.end());
    if (out.size() != ExpectedBlockBytes(w, h, mips, bc3)) return {};
    const size_t ch = bc3 ? 4 : 3, blk_bytes = bc3 ? 16 : 8;
    for (const PatchSlice& p : patches) {
        if (p.x0 >= p.x1 || p.y0 >= p.y1 || p.x1 > w || p.y1 > h || p.px.size() != size_t(p.x1 - p.x0) * (p.y1 - p.y0) * ch)
            continue;
        Bytes cur(p.px.begin(), p.px.end());
        size_t mip_off = 0;
        u32 lw = w, lh = h;
        for (u32 level = 0; level < mips; ++level) {
            const u32 lx0 = p.x0 >> level, ly0 = p.y0 >> level;
            const u32 lx1 = std::max(lx0 + 1, u32(p.x1 >> level)), ly1 = std::max(ly0 + 1, u32(p.y1 >> level));
            const u32 pw = lx1 - lx0, ph = ly1 - ly0;
            const u32 bw = std::max(1u, (lw + 3) / 4), bh = std::max(1u, (lh + 3) / 4);
            for (u32 by = ly0 / 4; by <= (ly1 - 1) / 4; ++by)
                for (u32 bx = lx0 / 4; bx <= (lx1 - 1) / 4; ++bx) {
                    u8* blk = out.data() + mip_off + (size_t(by) * bw + bx) * blk_bytes;
                    if (bc3) {
                        u8 texels[16][4];
                        DecodeBc3Block(blk, texels);
                        for (int i = 0; i < 16; ++i) {
                            const u32 gx = bx * 4 + i % 4, gy = by * 4 + i / 4;
                            if (gx >= lx0 && gx < lx1 && gy >= ly0 && gy < ly1)
                                std::memcpy(texels[i], &cur[(size_t(gy - ly0) * pw + (gx - lx0)) * 4], 4);
                        }
                        EncodeBc3Block(texels, blk);
                    } else {
                        u8 texels[16][3];
                        DecodeBc1Block(blk, texels);
                        for (int i = 0; i < 16; ++i) {
                            const u32 gx = bx * 4 + i % 4, gy = by * 4 + i / 4;
                            if (gx >= lx0 && gx < lx1 && gy >= ly0 && gy < ly1)
                                std::memcpy(texels[i], &cur[(size_t(gy - ly0) * pw + (gx - lx0)) * 3], 3);
                        }
                        EncodeBc1Block(texels, blk);
                    }
                }
            if (level + 1 < mips) {
                const u32 nx0 = p.x0 >> (level + 1), ny0 = p.y0 >> (level + 1);
                const u32 nx1 = std::max(nx0 + 1, u32(p.x1 >> (level + 1))), ny1 = std::max(ny0 + 1, u32(p.y1 >> (level + 1)));
                const u32 nw = nx1 - nx0, nh = ny1 - ny0;
                Bytes next(size_t(nw) * nh * ch);
                for (u32 y = 0; y < nh; ++y)
                    for (u32 x = 0; x < nw; ++x) {
                        const u32 sx0 = std::min((nx0 + x) * 2 - lx0, pw - 1), sx1 = std::min(sx0 + 1, pw - 1);
                        const u32 sy0 = std::min((ny0 + y) * 2 - ly0, ph - 1), sy1 = std::min(sy0 + 1, ph - 1);
                        for (size_t k = 0; k < ch; ++k) {
                            const int s = cur[(size_t(sy0) * pw + sx0) * ch + k] + cur[(size_t(sy0) * pw + sx1) * ch + k] +
                                          cur[(size_t(sy1) * pw + sx0) * ch + k] + cur[(size_t(sy1) * pw + sx1) * ch + k];
                            next[(size_t(y) * nw + x) * ch + k] = u8((s + 2) / 4);
                        }
                    }
                cur = std::move(next);
            }
            mip_off += size_t(bw) * bh * blk_bytes, lw = std::max(1u, lw / 2), lh = std::max(1u, lh / 2);
        }
    }
    return out;
}

Bytes DecodeAtlasCrop(std::span<const u8> base, u32 w, bool bc3, u16 x0, u16 y0, u16 x1, u16 y1) {
    const size_t ch = bc3 ? 4 : 3, blk_bytes = bc3 ? 16 : 8;
    const u32 pw = x1 - x0, ph = y1 - y0, bw = std::max(1u, (w + 3) / 4);
    Bytes out(size_t(pw) * ph * ch);
    for (u32 by = y0 / 4; by <= (y1 - 1) / 4; ++by)
        for (u32 bx = x0 / 4; bx <= (x1 - 1) / 4; ++bx) {
            const u8* blk = base.data() + (size_t(by) * bw + bx) * blk_bytes;
            if (bc3) {
                u8 texels[16][4];
                DecodeBc3Block(blk, texels);
                for (int i = 0; i < 16; ++i) {
                    const u32 gx = bx * 4 + i % 4, gy = by * 4 + i / 4;
                    if (gx >= x0 && gx < x1 && gy >= y0 && gy < y1)
                        std::memcpy(&out[(size_t(gy - y0) * pw + (gx - x0)) * 4], texels[i], 4);
                }
            } else {
                u8 texels[16][3];
                DecodeBc1Block(blk, texels);
                for (int i = 0; i < 16; ++i) {
                    const u32 gx = bx * 4 + i % 4, gy = by * 4 + i / 4;
                    if (gx >= x0 && gx < x1 && gy >= y0 && gy < y1)
                        std::memcpy(&out[(size_t(gy - y0) * pw + (gx - x0)) * 3], texels[i], 3);
                }
            }
        }
    return out;
}

struct InstrumentButtonSpec {
    float cx, cy;
    u16 x0, y0, x1, y1;
    char letter;
    std::array<u8, 3> ink;
};

// Cross, Circle, Square, Triangle button discs in the upper-right atlas corner (2048x2048 layout; /4 for 512x512 light).
constexpr InstrumentButtonSpec kInstrumentButtons[4]{
    {1704.5f, 110.5f, 1616, 24, 1796, 200, 'A', {113, 222, 61}},
    {1931.5f, 110.5f, 1844, 24, 2024, 200, 'B', {240, 51, 44}},
    {1703.5f, 334.5f, 1616, 248, 1796, 424, 'X', {0, 160, 241}},
    {1932.0f, 335.0f, 1844, 248, 2024, 424, 'Y', {247, 215, 3}},
};

float SmoothstepDisc(float r, float r_in, float r_out) {
    const float t = std::clamp((r - r_in) / (r_out - r_in), 0.f, 1.f);
    return t * t * (3.f - 2.f * t);
}

float SampleCoverageBilinear(std::span<const u8> cov, int cw, int ch, float fx, float fy) {
    if (fx < -0.5f || fy < -0.5f || fx > cw - 0.5f || fy > ch - 0.5f) return 0.f;
    const int x0 = int(std::floor(fx)), y0 = int(std::floor(fy));
    const float tx = fx - x0, ty = fy - y0;
    const auto at = [&](int x, int y) -> float {
        return (x >= 0 && x < cw && y >= 0 && y < ch) ? cov[size_t(y) * cw + x] / 255.f : 0.f;
    };
    const float a = at(x0, y0) * (1.f - tx) + at(x0 + 1, y0) * tx;
    const float b = at(x0, y0 + 1) * (1.f - tx) + at(x0 + 1, y0 + 1) * tx;
    return a * (1.f - ty) + b * ty;
}
} // namespace

Bytes PatchBc1Atlas(std::span<const u8> base, u32 w, u32 h, u32 mips, std::span<const AtlasPatch> patches) {
    std::vector<PatchSlice> slices;
    slices.reserve(patches.size());
    for (const AtlasPatch& p : patches) slices.push_back({p.x0, p.y0, p.x1, p.y1, p.rgb});
    return PatchAtlas(base, w, h, mips, slices, false);
}

void PaintKeycap(std::span<const u8> legend, u8* rgba, int stride, int w, int h, std::array<u8, 3> ink) {
    constexpr float kHalfOuter = 0.46875f, kRadius = 0.11f, kHalf = kHalfOuter - kRadius;  // 0.03125 AA pad outside 2D keycap
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            int hits = 0;
            float sum = 0.f;
            for (int sy = 0; sy < 4; ++sy)
                for (int sx = 0; sx < 4; ++sx) {
                    const float u = (x + (sx + 0.5f) / 4.f) / w, v = (y + (sy + 0.5f) / 4.f) / h;
                    const float d = std::hypot(std::max(std::fabs(u - 0.5f) - kHalf, 0.f), std::max(std::fabs(v - 0.5f) - kHalf, 0.f)) - kRadius;
                    if (d > 0.f) continue;
                    ++hits;
                    if (d > -0.016f) sum += 16.f;
                    else if (d > -0.064f) sum += 16.f + 33.f * std::clamp(0.5f + (0.5f - v) * 1.15f, 0.f, 1.f);
                    else sum += 24.f;
                }
            const float bg = hits ? sum / hits : 16.f;
            const u8 cov = legend.size() >= size_t(w) * h ? legend[size_t(y) * w + x] : 0;
            u8* dst = rgba + size_t(y) * stride + size_t(x) * 4;
            for (int k = 0; k < 3; ++k) dst[k] = u8(std::clamp(std::nearbyint((bg * (255 - cov) + ink[k] * cov) / 255.f), 0.f, 255.f));
            dst[3] = u8((hits * 255 + 8) / 16);
        }
}

namespace {
constexpr double kMenuMargin = 0.03125;  // keeps anti-aliased edge inside quad / tile bounds

Geometry MenuQuad(const Mesh& m, double unit, double scale, bool left_align, int tile = -1) {
    const Part& part = m.At(0, 0);
    const auto pos = m.Positions(part);
    const auto [tx, ty, tz] = Bounds(pos);
    const double nw = tx.second - tx.first, nh = ty.second - ty.first;
    const double side = unit * scale / (1.0 - 2.0 * kMenuMargin);
    const double x0 = left_align ? tx.first - kMenuMargin * side : (tx.first + tx.second - side) / 2.0;
    const double y0 = (ty.first + ty.second - side) / 2.0;
    std::vector<V4> new_pos, new_uv;
    new_pos.reserve(pos.size()), new_uv.reserve(pos.size());
    for (const V3& p : pos) {
        const double nx = nw ? (p[0] - tx.first) / nw : 0.0, ny = nh ? (p[1] - ty.first) / nh : 0.0, vu = nh ? (ty.second - p[1]) / nh : 0.0;
        new_pos.push_back({x0 + nx * side, y0 + ny * side, p[2], 0});
        new_uv.push_back(tile < 0 ? V4{nx, vu, 0, 0} : V4{((tile % 2) + nx) / 2.0, ((tile / 2) + vu) / 2.0, 0, 0});
    }
    return {{{0x01, std::move(new_pos)}, {0x0f, std::move(new_uv)}}, m.Triangles(part), true};
}

Image MenuFaceImage(char letter, std::array<float, 3> ink, int w, int h) {
    constexpr double kRadius = 0.46875, kRim = 0.422, kScale = 0.56 / 128.0;
    auto paths = GlyphPaths(letter);
    for (auto& path : paths)
        for (V2& p : path) p = {0.5 + (p[0] - 100.0) * kScale, 0.5 + (p[1] - 100.0) * kScale};
    Image image(w, h, 4);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            int hits = 0;
            double sr = 0, sg = 0, sb = 0;
            for (int sy = 0; sy < 8; ++sy)
                for (int sx = 0; sx < 8; ++sx) {
                    const double u = (x + (sx + 0.5) / 8.0) / w, v = (y + (sy + 0.5) / 8.0) / h;
                    const double r = std::hypot(u - 0.5, v - 0.5);
                    if (r > kRadius) continue;
                    ++hits;
                    bool in_glyph = false;
                    for (size_t k = 0; k < paths.size(); ++k)
                        if (Inside(paths[k], u, v)) in_glyph = (k == 0);
                    if (in_glyph) {
                        const double lit = 1.0 - 0.18 * std::clamp((v - 0.25) / 0.5, 0.0, 1.0);
                        sr += ink[0] * lit, sg += ink[1] * lit, sb += ink[2] * lit;
                    } else if (r > kRim) {
                        const double s = 16.0 + 33.0 * std::clamp(0.5 + (0.5 - v) * 1.15, 0.0, 1.0);
                        sr += s, sg += s, sb += s;
                    } else {
                        const double d = std::hypot(u - 0.5, v - 0.36);
                        const double s = d < 0.28 ? 32.0 : 24.0;
                        sr += s, sg += s, sb += s;
                    }
                }
            image.at(x, y, 0) = float(hits ? sr / hits : 16.0);
            image.at(x, y, 1) = float(hits ? sg / hits : 16.0);
            image.at(x, y, 2) = float(hits ? sb / hits : 16.0);
            image.at(x, y, 3) = float((hits * 255 + 32) / 64);
        }
    return image;
}

std::vector<u8> GlyphCoverage(const std::map<char, Glyph>& glyphs, std::string_view label, int w, int h, float max_h = 0.44f,
                              float max_w = 0.72f, bool normalize_cap = false, float cap_frac = 0.39f) {
    std::vector<u8> cov(size_t(w) * h);
    if (label.empty() || !std::ranges::all_of(label, [&](char c) { return glyphs.contains(c); })) return cov;
    struct Placed { const Glyph* g; int x, y; };
    auto layout = [&](std::string_view text, int y_off, std::vector<Placed>& run, int& l, int& t, int& r, int& b) {
        const size_t start = run.size();
        int pen = 0, ll = INT32_MAX, lr = INT32_MIN;
        for (const char ch : text) {
            const Glyph& g = glyphs.at(ch);
            run.push_back({&g, pen + g.dx, y_off + g.dy});
            if (g.mask.w > 1 || g.mask.h > 1) {
                ll = std::min(ll, pen + g.dx), lr = std::max(lr, pen + g.dx + g.mask.w);
                t = std::min(t, y_off + g.dy), b = std::max(b, y_off + g.dy + g.mask.h);
            }
            pen += g.advance;
        }
        if (lr > ll) {
            const int cx = (ll + lr) / 2;
            for (size_t i = start; i < run.size(); ++i) run[i].x -= cx;
            l = std::min(l, ll - cx), r = std::max(r, lr - cx);
        }
    };
    const Glyph* ref = glyphs.contains('E') ? &glyphs.at('E') : glyphs.contains('L') ? &glyphs.at('L') : nullptr;
    const int cap_top = ref ? ref->dy : 0, cap_bot = ref ? ref->dy + ref->mask.h : 1;
    const int cap_h = std::max(1, cap_bot - cap_top);
    std::vector<Placed> run;
    int left = INT32_MAX, top = INT32_MAX, right = INT32_MIN, bottom = INT32_MIN;
    layout(label, 0, run, left, top, right, bottom);
    if (right <= left || bottom <= top) return cov;
    const double aspect = double(w) / std::max(1, h);
    if (normalize_cap) {
        const double single_s = std::min({(h * double(cap_frac)) / cap_h, (w * double(max_w)) / std::max(1.0, (right - left) * aspect),
                                          (h * double(max_h)) / std::max(1, bottom - top)});
        if (const auto sp = label.rfind(' '); sp != label.npos && single_s * cap_h < h * (cap_frac * 0.56f)) {
            run.clear(), left = INT32_MAX, top = INT32_MAX, right = INT32_MIN, bottom = INT32_MIN;
            const int pitch = int(std::nearbyint(cap_h * 1.32));
            layout(label.substr(0, sp), -pitch / 2, run, left, top, right, bottom);
            layout(label.substr(sp + 1), pitch - pitch / 2, run, left, top, right, bottom);
        }
    }
    Image ink(right - left, bottom - top, 1);
    for (const auto& [g, x, y] : run)
        for (int j = 0; j < g->mask.h; ++j)
            for (int i = 0; i < g->mask.w; ++i)
                if (g->mask.at(i, j)) ink.at(x - left + i, y - top + j) = 255;
    const double sy = normalize_cap
        ? std::min({(h * double(cap_frac)) / cap_h, (w * double(max_w)) / std::max(1.0, ink.w * aspect),
                    (h * double(max_h)) / std::max(1, ink.h)})
        : std::min((w * double(max_w)) / std::max(1.0, ink.w * aspect), (h * double(max_h)) / std::max(1, ink.h));
    const Image mark = Resize(ink, std::max(1, int(std::nearbyint(ink.w * sy * aspect))),
                              std::max(1, int(std::nearbyint(ink.h * sy))), Lanczos, 3);
    const int ox = (w - mark.w) / 2;
    const int oy = normalize_cap && run.size() == label.size()
        ? int(std::nearbyint(h * 0.5 - ((cap_top + cap_bot) * 0.5 - top) * sy))
        : (h - mark.h) / 2;
    for (int y = 0; y < mark.h; ++y)
        for (int x = 0; x < mark.w; ++x)
            if (ox + x >= 0 && ox + x < w && oy + y >= 0 && oy + y < h)
                cov[size_t(oy + y) * w + ox + x] = u8(std::clamp(std::nearbyint(mark.at(x, y)), 0.f, 255.f));
    return cov;
}

Image MenuKeyImage(const std::map<char, Glyph>& glyphs, std::string_view label, int w, int h, bool use_glyphs) {
    const bool ok = use_glyphs && !label.empty() && std::ranges::all_of(label, [&](char c) { return glyphs.contains(c); });
    const std::vector<u8> cov = ok ? GlyphCoverage(glyphs, label, w, h) : KeyLegend(label, w, h, 0.44f, 0.72f, true);
    std::vector<u8> rgba(size_t(w) * h * 4);
    PaintKeycap(cov, rgba.data(), w * 4, w, h);
    Image image(w, h, 4);
    for (size_t i = 0; i < rgba.size(); ++i) image.px[i] = float(rgba[i]);
    return image;
}

Image MenuDpadImage(const std::map<char, Glyph>& glyphs, int w, int h) {
    Image image(w, h, 4, 0.f);
    constexpr const char* labels[4]{"UP", "DOWN", "LEFT", "RIGHT"};
    const int tw = w / 2, th = h / 2;
    for (int i = 0; i < 4; ++i) {
        const Image tile = MenuKeyImage(glyphs, labels[i], tw, th, false);
        const int ox = (i % 2) * tw, oy = (i / 2) * th;
        for (int y = 0; y < th; ++y)
            for (int x = 0; x < tw; ++x)
                for (int k = 0; k < 4; ++k) image.at(ox + x, oy + y, k) = tile.at(x, y, k);
    }
    return image;
}
} // namespace

std::vector<Bytes> CleanPumCells(std::span<const u8> native_bc1, u32 w, u32 h, std::span<const std::array<int, 4>> cells) {
    std::vector<Bytes> out;
    const u32 bw = std::max(1u, (w + 3) / 4), bh = std::max(1u, (h + 3) / 4);
    if (native_bc1.size() < size_t(bw) * bh * 8 || cells.empty()) return out;
    struct Cell {
        int w, h;
        std::vector<float> rgb, dist;
        std::vector<u8> mask;
    };
    std::vector<Cell> decoded;
    decoded.reserve(cells.size());
    constexpr int kPatchR = 5, kPatchSide = kPatchR * 2 + 1;
    std::vector<std::array<float, size_t(kPatchSide) * kPatchSide * 3>> pool;

    auto blur_step = [](std::vector<float>& dst, const std::vector<float>& src, int cw, int ch, int chs, const std::vector<u8>* gate = nullptr) {
        for (int y = 0; y < ch; ++y)
            for (int x = 0; x < cw; ++x) {
                if (gate && !(*gate)[size_t(y) * cw + x]) continue;
                const int ym = std::max(0, y - 1), yp = std::min(ch - 1, y + 1);
                const int xm = std::max(0, x - 1), xp = std::min(cw - 1, x + 1);
                for (int k = 0; k < chs; ++k)
                    dst[(size_t(y) * cw + x) * chs + k] =
                        0.25f * (src[(size_t(ym) * cw + x) * chs + k] + src[(size_t(yp) * cw + x) * chs + k] +
                                 src[(size_t(y) * cw + xm) * chs + k] + src[(size_t(y) * cw + xp) * chs + k]);
            }
    };

    for (const auto& rect : cells) {
        const int x0 = rect[0], y0 = rect[1], x1 = rect[2], y1 = rect[3], cw = x1 - x0, ch = y1 - y0;
        if (x0 < 0 || y0 < 0 || x1 > int(w) || y1 > int(h) || cw <= 0 || ch <= 0) return {};
        Cell c{cw, ch, std::vector<float>(size_t(cw) * ch * 3), std::vector<float>(size_t(cw) * ch), std::vector<u8>(size_t(cw) * ch)};
        for (int by = y0 / 4; by <= (y1 - 1) / 4; ++by)
            for (int bx = x0 / 4; bx <= (x1 - 1) / 4; ++bx) {
                u8 texels[16][3];
                DecodeBc1Block(native_bc1.data() + (size_t(by) * bw + bx) * 8, texels);
                for (int i = 0; i < 16; ++i) {
                    const int gx = bx * 4 + i % 4, gy = by * 4 + i / 4;
                    if (gx >= x0 && gx < x1 && gy >= y0 && gy < y1)
                        for (int k = 0; k < 3; ++k) c.rgb[(size_t(gy - y0) * cw + (gx - x0)) * 3 + k] = float(texels[i][k]);
                }
            }
        for (int y = 0; y < ch; ++y)
            for (int x = 0; x < cw; ++x) {
                const size_t idx = size_t(y) * cw + x;
                const float r = c.rgb[idx * 3], g = c.rgb[idx * 3 + 1], b = c.rgb[idx * 3 + 2];
                const float d = std::hypot((x + 0.5f) / cw - 0.5f, (y + 0.5f) / ch - 0.5f);
                c.dist[idx] = d;
                c.mask[idx] = d < 0.39f && (r > 88.f || g > 31.f || (r > 40.f && g > r * 0.40f) || (r > 54.f && b < 11.f));
            }
        for (int iter = 0; iter < 6; ++iter) {
            std::vector<u8> next = c.mask;
            for (int y = 0; y < ch; ++y)
                for (int x = 0; x < cw; ++x) {
                    u8 hit = 0;
                    for (int dy = -1; dy <= 1; ++dy)
                        for (int dx = -1; dx <= 1; ++dx)
                            hit |= c.mask[size_t(std::clamp(y + dy, 0, ch - 1)) * cw + std::clamp(x + dx, 0, cw - 1)];
                    next[size_t(y) * cw + x] = hit;
                }
            c.mask = std::move(next);
        }
        // Extract wide-band smoky detail relative to ~15px local mean over clean pixels and harvest crisp 11x11 patches.
        std::vector<float> bn(size_t(cw) * ch * 3), bn_tmp(size_t(cw) * ch * 3), bd(size_t(cw) * ch), bd_tmp(size_t(cw) * ch);
        for (size_t i = 0; i < c.mask.size(); ++i) {
            const float v = c.mask[i] ? 0.f : 1.f;
            bd[i] = v;
            for (int k = 0; k < 3; ++k) bn[i * 3 + k] = c.rgb[i * 3 + k] * v;
        }
        for (int iter = 0; iter < 45; ++iter) {
            blur_step(bn_tmp, bn, cw, ch, 3);
            blur_step(bd_tmp, bd, cw, ch, 1);
            bn.swap(bn_tmp), bd.swap(bd_tmp);
        }
        std::vector<float> det(size_t(cw) * ch * 3);
        for (size_t i = 0; i < c.mask.size(); ++i)
            if (!c.mask[i]) {
                const float inv = 1.f / std::max(bd[i], 1e-4f);
                for (int k = 0; k < 3; ++k) det[i * 3 + k] = c.rgb[i * 3 + k] - bn[i * 3 + k] * inv;
            }
        for (int y = kPatchR; y < ch - kPatchR; ++y)
            for (int x = kPatchR; x < cw - kPatchR; ++x) {
                if (c.dist[size_t(y) * cw + x] >= 0.36f) continue;
                bool clean_patch = true;
                for (int dy = -kPatchR; dy <= kPatchR && clean_patch; ++dy)
                    for (int dx = -kPatchR; dx <= kPatchR; ++dx)
                        if (c.mask[size_t(y + dy) * cw + (x + dx)] || c.dist[size_t(y + dy) * cw + (x + dx)] >= 0.36f) {
                            clean_patch = false;
                            break;
                        }
                if (!clean_patch) continue;
                std::array<float, size_t(kPatchSide) * kPatchSide * 3> pt{};
                double sum = 0, sum2 = 0;
                for (int dy = -kPatchR; dy <= kPatchR; ++dy)
                    for (int dx = -kPatchR; dx <= kPatchR; ++dx) {
                        const size_t si = size_t(y + dy) * cw + (x + dx), di = size_t(dy + kPatchR) * kPatchSide + (dx + kPatchR);
                        const float rv = det[si * 3];
                        sum += rv, sum2 += double(rv) * rv;
                        for (int k = 0; k < 3; ++k) pt[di * 3 + k] = det[si * 3 + k];
                    }
                constexpr double kCount = kPatchSide * kPatchSide;
                const double mean = sum / kCount;
                if (sum2 / kCount - mean * mean > 12.25) pool.push_back(pt);  // std > 3.5
            }
        decoded.push_back(std::move(c));
    }

    auto lnoise = [](u32& state, int grid, int cw, int ch) {
        auto next_f = [&] {
            state ^= state << 13, state ^= state >> 17, state ^= state << 5;
            return (state & 0xFFFFFFu) / float(0xFFFFFFu) * 2.f - 1.f;
        };
        std::vector<float> g(size_t(grid) * grid), out_n(size_t(cw) * ch);
        for (float& v : g) v = next_f();
        for (int y = 0; y < ch; ++y)
            for (int x = 0; x < cw; ++x) {
                const float fx = (x + 0.5f) / cw * (grid - 1), fy = (y + 0.5f) / ch * (grid - 1);
                const int ix = std::min(grid - 2, int(fx)), iy = std::min(grid - 2, int(fy));
                const float tx = fx - ix, ty = fy - iy;
                const float a = g[size_t(iy) * grid + ix] * (1 - tx) + g[size_t(iy) * grid + ix + 1] * tx;
                const float b = g[size_t(iy + 1) * grid + ix] * (1 - tx) + g[size_t(iy + 1) * grid + ix + 1] * tx;
                out_n[size_t(y) * cw + x] = a * (1 - ty) + b * ty;
            }
        return out_n;
    };

    out.reserve(decoded.size());
    for (size_t ci = 0; ci < decoded.size(); ++ci) {
        const Cell& c = decoded[ci];
        const int cw = c.w, ch = c.h;
        float mean[3]{};
        int cnt = 0;
        for (size_t i = 0; i < c.mask.size(); ++i)
            if (!c.mask[i] && c.dist[i] < 0.32f) {
                for (int k = 0; k < 3; ++k) mean[k] += c.rgb[i * 3 + k];
                ++cnt;
            }
        if (cnt)
            for (float& m : mean) m /= cnt;
        std::vector<float> low = c.rgb, low_tmp = c.rgb;
        for (size_t i = 0; i < c.mask.size(); ++i)
            if (c.mask[i])
                for (int k = 0; k < 3; ++k) low[i * 3 + k] = mean[k];
        for (int iter = 0; iter < 200; ++iter) {
            blur_step(low_tmp, low, cw, ch, 3, &c.mask);
            low.swap(low_tmp);
        }
        u32 rng = u32(101 + ci * 101);
        const std::vector<float> n1 = lnoise(rng, 7, cw, ch), n2 = lnoise(rng, 13, cw, ch);
        for (size_t i = 0; i < c.mask.size(); ++i) {
            const float clouds = n1[i] * 0.65f + n2[i] * 0.35f;
            const float dome = std::clamp(1.f - (c.dist[i] / 0.29f) * (c.dist[i] / 0.29f), 0.f, 1.f);
            low[i * 3 + 0] += dome * (22.f + clouds * 18.f);
            low[i * 3 + 1] += dome * (7.5f + clouds * 6.f);
            low[i * 3 + 2] += dome * (5.5f + clouds * 4.5f);
        }
        std::vector<float> acc_det(size_t(cw) * ch * 3), acc_w2(size_t(cw) * ch);
        if (!pool.empty()) {
            float win[kPatchSide][kPatchSide]{};
            for (int dy = -kPatchR; dy <= kPatchR; ++dy)
                for (int dx = -kPatchR; dx <= kPatchR; ++dx) {
                    const float t = std::clamp(1.f - std::hypot(float(dx), float(dy)) / (kPatchR + 0.5f), 0.f, 1.f);
                    win[dy + kPatchR][dx + kPatchR] = t * t * (3.f - 2.f * t);
                }
            for (int gy = 18; gy < ch - 18; gy += 4)
                for (int gx = 18; gx < cw - 18; gx += 4) {
                    if (c.dist[size_t(gy) * cw + gx] > 0.39f) continue;
                    rng ^= rng << 13, rng ^= rng >> 17, rng ^= rng << 5;
                    const auto& pt = pool[rng % pool.size()];
                    const int rot = (rng >> 16) & 3;
                    const bool flip = ((rng >> 18) & 1) != 0;
                    for (int dy = -kPatchR; dy <= kPatchR; ++dy)
                        for (int dx = -kPatchR; dx <= kPatchR; ++dx) {
                            const int px = dx + kPatchR, py = dy + kPatchR;
                            int sx = rot == 0 ? px : rot == 1 ? py : rot == 2 ? kPatchSide - 1 - px : kPatchSide - 1 - py;
                            int sy = rot == 0 ? py : rot == 1 ? kPatchSide - 1 - px : rot == 2 ? kPatchSide - 1 - py : px;
                            if (flip) sx = kPatchSide - 1 - sx;
                            const float wv = win[py][px];
                            const size_t di = size_t(gy + dy) * cw + (gx + dx), si = size_t(sy) * kPatchSide + sx;
                            for (int k = 0; k < 3; ++k) acc_det[di * 3 + k] += pt[si * 3 + k] * wv;
                            acc_w2[di] += wv * wv;
                        }
                }
        }
        std::vector<float> alpha(c.mask.size()), alpha_tmp(c.mask.size());
        for (size_t i = 0; i < c.mask.size(); ++i) alpha[i] = c.mask[i] ? 1.f : 0.f;
        for (int iter = 0; iter < 4; ++iter) {
            blur_step(alpha_tmp, alpha, cw, ch, 1);
            for (size_t i = 0; i < alpha.size(); ++i) alpha[i] = std::max(alpha_tmp[i], c.mask[i] ? 0.75f : 0.f);
        }
        Bytes clean_rgb(size_t(cw) * ch * 3);
        for (size_t i = 0; i < c.mask.size(); ++i) {
            const float env = std::clamp(1.f - (c.dist[i] / 0.37f) * (c.dist[i] / 0.37f), 0.f, 1.f);
            const float gain = (0.9f + 0.65f * env) / std::sqrt(std::max(acc_w2[i], 1e-4f));
            const float a = std::clamp(alpha[i], 0.f, 1.f);
            for (int k = 0; k < 3; ++k) {
                const float synth = low[i * 3 + k] + acc_det[i * 3 + k] * gain;
                clean_rgb[i * 3 + k] = u8(std::clamp(std::nearbyint(c.rgb[i * 3 + k] * (1.f - a) + synth * a), 0.f, 255.f));
            }
        }
        out.push_back(std::move(clean_rgb));
    }
    return out;
}

std::vector<u8> GameGlyphCoverage(const std::filesystem::path& lang_wad, std::string_view label, int w, int h, float cap_frac,
                                    float max_w, float max_h) {
    if (label.empty()) return std::vector<u8>(size_t(w) * h);
    std::string upper(label);
    for (char& ch : upper)
        if (ch >= 'a' && ch <= 'z') ch = char(ch - 'a' + 'A');
    if (const auto* glyphs = CachedAlphabet(lang_wad))
        if (std::ranges::all_of(upper, [&](char c) { return glyphs->contains(c); }))
            return GlyphCoverage(*glyphs, upper, w, h, max_h, max_w, true, cap_frac);
    return KeyLegend(label, w, h, cap_frac, max_w, true);
}

Bytes PaintPumBadge(std::span<const u8> base_rgb, std::span<const u8> cov, int w, int h) {
    Bytes out(base_rgb.begin(), base_rgb.end());
    if (w <= 0 || h <= 0 || base_rgb.size() < size_t(w) * h * 3 || cov.size() < size_t(w) * h) return out;
    const size_t n = size_t(w) * h;
    std::vector<float> cf(n), sdf(n), sdf_tmp(n);
    int y0 = h, y1 = -1;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const float c = cov[size_t(y) * w + x] / 255.f;
            cf[size_t(y) * w + x] = c;
            if (c > 0.1f) y0 = std::min(y0, y), y1 = std::max(y1, y);
            sdf[size_t(y) * w + x] = c > 0.35f ? 1e6f : 0.f;
        }
    if (y1 < y0) return out;
    for (int y = 1; y < h - 1; ++y)
        for (int x = 1; x < w - 1; ++x)
            if (cf[size_t(y) * w + x] > 0.35f)
                sdf[size_t(y) * w + x] = std::min({sdf[size_t(y) * w + x], sdf[size_t(y - 1) * w + x] + 1.f,
                                                   sdf[size_t(y) * w + x - 1] + 1.f, sdf[size_t(y - 1) * w + x - 1] + 1.4142f,
                                                   sdf[size_t(y - 1) * w + x + 1] + 1.4142f});
    for (int y = h - 2; y > 0; --y)
        for (int x = w - 2; x > 0; --x)
            if (cf[size_t(y) * w + x] > 0.35f)
                sdf[size_t(y) * w + x] = std::min({sdf[size_t(y) * w + x], sdf[size_t(y + 1) * w + x] + 1.f,
                                                   sdf[size_t(y) * w + x + 1] + 1.f, sdf[size_t(y + 1) * w + x + 1] + 1.4142f,
                                                   sdf[size_t(y + 1) * w + x - 1] + 1.4142f});
    for (size_t i = 0; i < n; ++i)
        sdf[i] = cf[i] > 0.35f ? sdf[i] + std::clamp(cf[i] - 0.35f, 0.f, 0.65f) : std::max(0.f, cf[i] - 0.1f);
    std::vector<float> s_smooth = sdf;
    auto blur = [&](std::vector<float>& dst, const std::vector<float>& src, bool take_max) {
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                const float avg = 0.25f * (src[size_t(std::max(0, y - 1)) * w + x] + src[size_t(std::min(h - 1, y + 1)) * w + x] +
                                           src[size_t(y) * w + std::max(0, x - 1)] + src[size_t(y) * w + std::min(w - 1, x + 1)]);
                dst[size_t(y) * w + x] = take_max ? std::max(src[size_t(y) * w + x], avg) : avg;
            }
    };
    for (int i = 0; i < 2; ++i) blur(sdf_tmp, s_smooth, false), s_smooth.swap(sdf_tmp);

    std::vector<float> sh(n), outline = cf, glow = cf;
    for (int y = 3; y < h; ++y)
        for (int x = 2; x < w; ++x) sh[size_t(y) * w + x] = cf[size_t(y - 3) * w + (x - 2)];
    for (int i = 0; i < 3; ++i) blur(sdf_tmp, sh, false), sh.swap(sdf_tmp);
    for (int i = 0; i < 2; ++i) blur(sdf_tmp, outline, true), outline.swap(sdf_tmp);
    for (int i = 0; i < 18; ++i) blur(sdf_tmp, glow, false), glow.swap(sdf_tmp);

    const float inv_span = 1.f / std::max(1, y1 - y0);
    for (int y = 0; y < h; ++y) {
        const float t = std::clamp((y - y0) * inv_span, 0.f, 1.f);
        const float br = 248.f - t * 25.f, bg = 180.f - t * 125.f, bb = 22.f - t * 19.f;
        for (int x = 0; x < w; ++x) {
            const size_t i = size_t(y) * w + x;
            const float c = cf[i];
            const float gx = 0.5f * (s_smooth[size_t(y) * w + std::min(w - 1, x + 1)] - s_smooth[size_t(y) * w + std::max(0, x - 1)]);
            const float gy = 0.5f * (s_smooth[size_t(std::min(h - 1, y + 1)) * w + x] - s_smooth[size_t(std::max(0, y - 1)) * w + x]);
            const float gn = std::hypot(gx, gy) + 1e-4f;
            const float slope = std::clamp(1.f - sdf[i] / 4.5f, 0.f, 1.f);
            const float nx = (gx / gn) * slope, ny = (gy / gn) * slope;
            const float nz = std::sqrt(std::max(0.f, 1.f - nx * nx - ny * ny));
            const float ndotl = nx * -0.50f + ny * -0.78f + nz * 0.38f;
            const float ridge = std::clamp((sdf[i] - 1.5f) / 3.5f, 0.f, 1.f);
            const float shade = std::clamp(ndotl * 1.45f + 0.35f * ridge, -0.65f, 1.1f);
            const float spec = std::pow(std::clamp(ndotl - 0.30f, 0.f, 1.f), 1.8f);
            const float gold[3]{std::clamp(br + shade * 30.f + spec * 42.f, 110.f, 255.f),
                                std::clamp(bg + shade * 65.f + spec * 78.f, 22.f, 248.f),
                                std::clamp(bb + shade * 26.f + spec * 55.f, 0.f, 175.f)};
            const float dark = std::clamp(1.f - 0.78f * std::max(sh[i] * 1.2f, outline[i] * 0.75f), 0.12f, 1.f);
            const float g_add[3]{glow[i] * 32.f, glow[i] * 16.f, glow[i] * 2.f};
            for (int k = 0; k < 3; ++k) {
                const float bg_lit = (base_rgb[i * 3 + k] + g_add[k]) * dark;
                out[i * 3 + k] = u8(std::clamp(std::nearbyint(bg_lit * (1.f - c) + gold[k] * c), 0.f, 255.f));
            }
        }
    }
    return out;
}

namespace {

// The G3_PROMPTS payload prompt_models.cpp reads (little endian, offsets from the payload's start):
// "G3PM", u32 kFormat, u32 key face RGB, u32 key ink RGB, u32 texture count, u32 text count;
// per texture: char name[32], u32 width, height, mips, pixel bytes, native offset, Xbox offset (0: none), region count, u32 flags,
// then per region: char binding[16], u16 x0, y0, x1, y1 (texels of mip 0), u32 flags (1: upside down);
// per text: char script[32], char xbox[16], char binding[16]; then the BC1/BC3 pixels.
struct Region { const char* binding; u16 x0, y0, x1, y1; u32 flags; };
struct Texture { std::string name; Bytes native, xbox; u32 width, height, mips, flags; std::vector<Region> regions; };
struct Text { const char *script, *xbox, *binding; };
Bytes PromptData(const std::vector<Texture>& textures, std::span<const Text> texts, u32 key_face, u32 key_ink) {
    Bytes out{'G', '3', 'P', 'M'};
    for (const u32 v : {kFormat, key_face, key_ink, u32(textures.size()), u32(texts.size())}) Append(out, v);
    std::vector<std::pair<size_t, std::span<const u8>>> fixups;
    for (const Texture& t : textures) {
        AppendName(out, t.name, 32);
        for (const u32 v : {t.width, t.height, t.mips, u32(t.native.size())}) Append(out, v);
        for (const std::span<const u8> pixels : {std::span<const u8>(t.native), std::span<const u8>(t.xbox)})
            fixups.push_back({out.size(), pixels}), Append(out, u32(0));
        Append(out, u32(t.regions.size()));
        Append(out, t.flags);
        for (const Region& r : t.regions) {
            AppendName(out, r.binding, 16);
            for (const u16 v : {r.x0, r.y0, r.x1, r.y1}) Append(out, v);
            Append(out, r.flags);
        }
    }
    for (const Text& t : texts) AppendName(out, t.script, 32), AppendName(out, t.xbox, 16), AppendName(out, t.binding, 16);
    Pad(out, 16);
    for (const auto& [at, pixels] : fixups)
        if (!pixels.empty()) {
            Put(out, at, u32(out.size()));
            out.insert(out.end(), pixels.begin(), pixels.end());
            Pad(out, 16);
        }
    return out;
}

Bytes Build(std::span<const u8> wad, const std::map<char, Glyph>& glyphs) {
    const auto defs = Definitions(wad);
    const auto mesh = [&](std::string_view model) { return Mesh(Payload(wad, defs, std::format("MG_{}_0", model), 0x520001)); };
    Bytes variants;
    const auto emit = [&](char prefix, std::string_view model, const std::function<Replace(const Mesh&)>& replace) {
        const Mesh m = mesh(model);
        // A leading space keeps the name out of the loader's registry (011E7E70), whose node pool R_UI nearly fills.
        AppendRecord(variants, 0x520001, std::format(" M{}_{}_0", prefix, model), Variant(m, replace(m)));
    };
    constexpr std::array<double, 4> key_region{0.25, 0.5, 0.75, 1.0};  // the legend's place in the R1 and L1 atlases
    emit('X', "53e0c022", [](const Mesh& m) { return Replace{{{0, 0}, Bumper(m, m.At(0, 0))}}; });
    emit('K', "53e0c022", [&](const Mesh& m) { return Replace{{{0, 0}, Keycap(m, m.At(0, 0), key_region)}}; });
    emit('X', "220561e", [](const Mesh& m) { return Replace{{{0, 0}, Bumper(m, m.At(0, 0))}, {{1, 0}, Bumper(m, m.At(1, 0))}}; });
    emit('K', "220561e", [&](const Mesh& m) {
        Replace r{{{0, 0}, Keycap(m, m.At(0, 0), key_region)}, {{1, 0}, Keycap(m, m.At(1, 0), key_region)}};
        // the pound splashes behind the keys (groups 2 and 3), narrowed like the key from the bumper
        const double edge = Bounds(m.Positions(m.At(0, 0)))[0].second, narrow = Squared({edge, 0, 0})[0] / edge;
        for (int g = 2; g < 4; ++g) {
            const auto xs = Bounds(m.Positions(m.At(g, 0)))[0];
            const double cx = (xs.first + xs.second) / 2;
            r.push_back({{g, 0}, Fire(m, m.At(g, 0), [=](V3 p) { return V3{cx + (p[0] - cx) * narrow, p[1], p[2]}; })});
        }
        return r;
    });
    emit('K', "e681102c", [](const Mesh& m) {
        Replace r;
        for (int g = 0; g < 4; ++g) r.push_back({{g, 0}, Fire(m, m.At(g, 0), [](V3 p) { return Squared(ThinFire(p)); })});
        return r;
    });
    emit('K', "ca5c0bf0", [](const Mesh& m) {
        Replace r;
        for (int g = 0; g < 3; ++g) r.push_back({{g, 0}, Fire(m, m.At(g, 0), FireSquircle)});
        return r;
    });
    const Mesh r1 = mesh("53e0c022");
    const Shell key = SquareKey(r1, r1.At(0, 0));
    const std::pair<char, const char*> faces[]{{'Y', "bee0ba21"}, {'X', "c0a83b92"}, {'A', "884e7963"}, {'B', "1e10737d"}};
    for (const auto& face : faces) {
        const char letter = face.first;
        const std::pair<int, int> button{0, letter == 'X' ? 0 : 1};
        emit('X', face.second, [&](const Mesh& m) { return Replace{{button, FaceCap(m, m.At(button.first, button.second), letter)}}; });
        emit('K', face.second, [&](const Mesh& m) { return Replace{{button, FaceKey(m, m.At(button.first, button.second), key)}}; });
    }
    emit('X', "adcef4bd", [](const Mesh& m) { return Replace{{{0, 0}, FaceCap(m, m.At(0, 0), 'B')}}; });
    emit('K', "adcef4bd", [&](const Mesh& m) { return Replace{{{0, 0}, FaceKey(m, m.At(0, 0), key)}}; });
    // R2 and L2 (groups 0 and 1, the R and L atlases) and their fire (groups 2 and 3).
    emit('X', "8af8a354", [](const Mesh& m) { return Replace{{{0, 0}, Trigger(m, m.At(0, 0))}, {{1, 0}, Trigger(m, m.At(1, 0))}}; });
    emit('K', "8af8a354", [&](const Mesh& m) {
        Replace r{{{0, 0}, TriggerKey(m, m.At(0, 0), key)}, {{1, 0}, TriggerKey(m, m.At(1, 0), key)}};
        // the fire follows the key up to the hinge (its joint is the trigger's moved, same axes)
        const V3 lift = kTriggerDown * -Dot(TriggerFace(m, m.At(0, 0)), kTriggerDown);
        for (int g = 2; g < 4; ++g)
            for (int j = 0; j < 3; ++j) r.push_back({{g, j}, Fire(m, m.At(g, j), [&](V3 p) { return Squared(p, 0.08, 0.5) + lift; })});
        return r;
    });
    // L3 and R3 keep their caps for Xbox (the port writes LS and RS in their texts); the keyboard keys show the binding.
    emit('K', "310e5102", [&](const Mesh& m) { return Replace{{{1, 0}, FaceKey(m, m.At(1, 0), key)}, {{3, 0}, FaceKey(m, m.At(3, 0), key)}}; });

    // Menu, Power Up Menu, and tutorial inline prompt icons: 16 native quads sized for Xbox buttons (0.77x) and keyboard keycaps (1.15x).
    struct MenuButton {
        const char *model, *binding, *xbox_label, *texture;
        double unit;
        int tile;
        char face;
        std::array<float, 3> ink;
    };
    constexpr MenuButton menu_buttons[]{
        {"add3824e", "circle", "B", "TXBA40AFD2.DB428DFA.dds", 1.0, -1, 'B', {240, 51, 44}},
        {"90b0d35f", "square", "X", "TX64F3D812.CD2FFD2F.dds", 1.0, -1, 'X', {0, 160, 241}},
        {"57bb7652", "cross", "A", "TX1BBACF4D.2E0253CF.dds", 1.0, -1, 'A', {113, 222, 61}},
        {"f77ff72e", "triangle", "Y", "TX573C282A.E4490DC0.dds", 1.0, -1, 'Y', {247, 215, 3}},
        {"78877c1f", "l1", "LB", "TX91A47980.237DCEAF.dds", 100. / 130, -1, 0, {}},
        {"e5f679dc", "l2", "LT", "TX6FC83ACE.80BC4E8C.dds", 100. / 130, -1, 0, {}},
        {"d37bed71", "r1", "RB", "TX5CED5AE9.16303354.dds", 100. / 130, -1, 0, {}},
        {"124b163a", "r2", "RT", "TX67E86446.3AAC9982.dds", 100. / 130, -1, 0, {}},
        {"cab2c28d", "pad_up", "UP", kDpadTexture, 1.0, 0, 0, {}},
        {"d258c72e", "pad_down", "DOWN", kDpadTexture, 1.0, 1, 0, {}},
        {"99e737ad", "pad_left", "LEFT", kDpadTexture, 1.0, 2, 0, {}},
        {"58ff6684", "pad_right", "RIGHT", kDpadTexture, 1.0, 3, 0, {}},
        {"c40a997e", "options", "MENU", "TX192AE9D1.6E1F6D78.dds", 100. / 130, -1, 0, {}},
        {"ecc1409e", "touchpad_right", "VIEW", "TXD43D1443.2B12201C.dds", 100. / 130, -1, 0, {}},
        {"b10f15e1", "l3", "LS", "TX9AE3BA81.58410055.dds", 100. / 120, -1, 0, {}},
        {"c30f321b", "r3", "RS", "TXFB33513A.DD087FC5.dds", 100. / 120, -1, 0, {}},
    };
    for (const MenuButton& b : menu_buttons) {
        emit('X', b.model, [&](const Mesh& m) { return Replace{{{0, 0}, MenuQuad(m, b.unit, 0.77, false, b.tile)}}; });
        emit('K', b.model, [&](const Mesh& m) { return Replace{{{0, 0}, MenuQuad(m, b.unit, 1.01 * 1.15, true, b.tile)}}; });
    }

    // Textures the port republishes: the native pixels, the Xbox ones, and the keyboard legends' regions.
    std::vector<Texture> textures;
    const auto texture = [&](std::string name, const Image& xbox, std::vector<Region> regions, bool bc3) {
        const auto payload = Payload(wad, defs, name);
        const auto dds = std::string_view(reinterpret_cast<const char*>(payload.data()), payload.size()).find("DDS ");
        const char* fourcc = bc3 ? "DXT5" : "DXT1";
        if (dds == std::string_view::npos || payload.size() - dds < 128 || std::memcmp(payload.data() + dds + 84, fourcc, 4))
            Fail(std::format("{}: expected {}", name, fourcc));
        const u32 width = Get<u32>(payload, dds + 16), height = Get<u32>(payload, dds + 12);
        const u32 mips = std::max(1u, Get<u32>(payload, dds + 28));
        if (width != u32(xbox.w) || height != u32(xbox.h) || !mips || mips > u32(std::bit_width(std::max(width, height))))
            Fail(std::format("{}: incompatible prompt atlas", name));
        Bytes native = bc3 ? PadBc3Mips(payload.subspan(dds + 128), width, height, mips)
                           : Bytes(payload.data() + dds + 128, payload.data() + payload.size());
        Bytes xbox_bytes = EncodeBlocks(xbox, mips, bc3);
        const u32 expected = ExpectedBlockBytes(width, height, mips, bc3);
        if (native.size() != expected || xbox_bytes.size() != expected)
            Fail(std::format("{}: unexpected {} pixel byte count", name, fourcc));
        textures.push_back({std::move(name), std::move(native), std::move(xbox_bytes), width, height, mips, bc3 ? kTextureMenu : 0u,
                            std::move(regions)});
    };
    texture("TX0FFF3CCB.E7CE8D75.dds", ShoulderAtlas(glyphs, "RB", "RT"), {{"r1", 64, 128, 192, 256, 0}, {"r2", 64, 0, 192, 128, 1}}, false);
    texture("TXFB91136E.B22AD3A4.dds", ShoulderAtlas(glyphs, "LB", "LT"), {{"l1", 64, 128, 192, 256, 0}, {"l2", 64, 0, 192, 128, 1}}, false);
    const std::tuple<char, const char*, const char*, std::array<float, 3>> face_textures[]{  // the inks are the controller's (sRGB)
        {'Y', "TXE8889579.E5F96F15.dds", "triangle", {247, 215, 3}}, {'X', "TX1F5FC983.E279E7A6.dds", "square", {0, 160, 241}},
        {'A', "TX7FF61BF7.CC842B4F.dds", "cross", {113, 222, 61}}, {'B', "TX9D590CC8.27D5BB88.dds", "circle", {240, 51, 44}}};
    for (const auto& [letter, name, binding, ink] : face_textures)
        texture(name, FaceTexture(letter, ink), {{binding, 0, 0, 128, 128, 0}}, false);
    std::set<std::string_view> added_menu;
    for (const MenuButton& b : menu_buttons) {
        if (!added_menu.insert(b.texture).second) continue;
        const auto payload = Payload(wad, defs, b.texture);
        const auto dds = std::string_view(reinterpret_cast<const char*>(payload.data()), payload.size()).find("DDS ");
        if (dds == std::string_view::npos || payload.size() - dds < 128) Fail(std::format("{}: missing DDS header", b.texture));
        const int w = int(Get<u32>(payload, dds + 16)), h = int(Get<u32>(payload, dds + 12));
        if (b.tile >= 0) {
            // Only the PlayStation art comes from the small atlas. Render Xbox and keyboard at full key resolution.
            if (w != 64 || h != 64 || dds != 0x4c || payload.size() != dds + 128 + 4096 ||
                Get<u32>(payload, dds + 28) > 1 || std::memcmp(payload.data() + dds + 84, "DXT5", 4))
                Fail("unexpected menu D-pad atlas");
            const auto rgba = DecodeAtlasCrop(payload.subspan(dds + 128), w, true, 0, 0, w, h);
            constexpr u16 side = kDpadSize, half = side / 2;
            const auto enlarged = ImageResize::ResizeRgba(rgba.data(), w, h, side, side);
            Image pad(side, side, 4);
            std::copy(enlarged.begin(), enlarged.end(), pad.px.begin());
            textures.push_back({b.texture, EncodeBlocks(pad, 1, true), EncodeBlocks(MenuDpadImage(glyphs, side, side), 1, true),
                                side, side, 1, kTextureMenu,
                                {{"pad_up", 0, 0, half, half, 0}, {"pad_down", half, 0, side, half, 0},
                                 {"pad_left", 0, half, half, side, 0}, {"pad_right", half, half, side, side, 0}}});
        } else {
            Image xbox = b.face ? MenuFaceImage(b.face, b.ink, w, h) : MenuKeyImage(glyphs, b.xbox_label, w, h, true);
            texture(b.texture, xbox, {{b.binding, 0, 0, u16(w), u16(h), 0}}, true);
        }
    }
    {   // Power Up Menu header L1/R1 tab buttons inside the 1024x1024 DXT1 PUM sheet (only cells (4,4) and (5,4) change).
        std::string name = "TX717943C8.BB70650A.dds";
        const auto payload = Payload(wad, defs, name);
        const auto dds = std::string_view(reinterpret_cast<const char*>(payload.data()), payload.size()).find("DDS ");
        if (dds == std::string_view::npos || payload.size() - dds < 128 || std::memcmp(payload.data() + dds + 84, "DXT1", 4))
            Fail(std::format("{}: expected DXT1", name));
        const u32 width = Get<u32>(payload, dds + 16), height = Get<u32>(payload, dds + 12), mips = std::max(1u, Get<u32>(payload, dds + 28));
        Bytes native(payload.data() + dds + 128, payload.data() + payload.size());
        constexpr std::array<int, 4> cells[]{{732, 684, 876, 828}, {876, 684, 1020, 828}};
        const auto bases = CleanPumCells(native, width, height, cells);
        if (bases.size() != 2) Fail(std::format("{}: incompatible PUM atlas", name));
        const Bytes lb = PaintPumBadge(bases[0], GlyphCoverage(glyphs, "LB", 144, 144, 0.52f, 0.65f, true, 0.39f), 144, 144);
        const Bytes rb = PaintPumBadge(bases[1], GlyphCoverage(glyphs, "RB", 144, 144, 0.52f, 0.65f, true, 0.39f), 144, 144);
        const AtlasPatch patches[]{{732, 684, 876, 828, lb}, {876, 684, 1020, 828, rb}};
        Bytes xbox_bytes = PatchBc1Atlas(native, width, height, mips, patches);
        if (xbox_bytes.empty()) Fail(std::format("{}: incompatible PUM atlas", name));
        textures.push_back({std::move(name), std::move(native), std::move(xbox_bytes), width, height, mips, kTexturePartial,
                            {{"l1", 732, 684, 876, 828, 0}, {"r1", 876, 684, 1020, 828, 0}}});
    }

    constexpr Text texts[]{{"SCP_L3Text", "LS", "l3"}, {"SCP_RL3Text", "RS", "r3"}};
    Bytes out(wad.begin(), wad.end());
    AppendRecord(out, 0x16, "G3_PROMPTS", PromptData(textures, texts, 0x070707, 211 << 16 | 217 << 8 | 219));  // no loader handler: skipped
    out.insert(out.end(), variants.begin(), variants.end());
    return out;
}
} // namespace

bool BuildWad(const std::filesystem::path& ui_wad, const std::filesystem::path& output) {
    const auto start = std::chrono::steady_clock::now();
    auto temporary = output;
#ifdef _WIN32
    temporary += L"." + std::to_wstring(GetCurrentProcessId()) + L".tmp";
#else
    temporary += "." + std::to_string(getpid()) + ".tmp";
#endif
    try {
        const Bytes wad = ReadFile(ui_wad);
        const Bytes out = Build(wad, PromptAlphabet(ui_wad.parent_path() / "R_LANG_EN.WAD"));
        if (out.size() > kUiWadLimit) Fail("prompt variants exceed the R_UI.WAD memory budget");
        std::filesystem::create_directories(output.parent_path());
        {
            std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
            file.write(reinterpret_cast<const char*>(out.data()), std::streamsize(out.size()));
            file.close();
            if (!file) Fail("cannot write the WAD");
        }
        if (!ReplaceFile(temporary, output)) Fail(HostError("cannot install the WAD"));
        Log(std::format("Prompt models: made R_UI.PROMPTS.WAD (+{} bytes) in {} ms", out.size() - wad.size(),
                        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count()));
        return true;
    } catch (const std::exception& e) {
        std::error_code ignored;
        std::filesystem::remove(temporary, ignored);
        Log(std::format("Prompt models: cannot make R_UI.PROMPTS.WAD ({}); the native prompts stay", e.what()));
        return false;
    }
}

// R_PERM MG_5cef139e group 0 part 0, the coin of the in-world circle prompt: the native profile on 32 segments instead of
// 20, with smooth normals, in the native buffers (466 vertices, 520 triangles). The shader's per-vertex light is refit from
// the native one (0x0c 0.589, 0x13 white, 0x12 xy = 1.175 p + 0.72 n and its z by radius). The back face's u is mirrored:
// both faces project the texture along z, so a legend read backwards there (the native circle is symmetric).
bool RoundCoin(std::span<std::uint8_t> payload) {
    u64 hash = 0xcbf29ce484222325;
    for (const u8 b : payload) hash = (hash ^ b) * 0x100000001b3;
    if (hash != 0xd2fefde1d0b14c35) return false;
    const Mesh m(payload);
    const Part& part = m.At(0, 0);
    if (part.vertices != 466 || part.triangles != 520) return false;
    constexpr int kSegments = 32;
    // (radius, z, normal radial, normal z, light z) of the native front profile; the back mirrors z.
    constexpr std::array<std::array<double, 5>, 4> kRings{{{.267, .095, .161, .986, 1.069}, {.384, .068, .330, .943, 1.009},
                                                           {.418, .052, .586, .808, .887}, {.443, .014, .983, .180, .451}}};
    constexpr double kScale = (.948 - .5) / .443;  // the native planar mapping: u = .5 + k x, v = .5 - k y
    std::vector<V3> pos, normals;
    std::vector<V2> uv;
    std::vector<double> light;
    std::vector<u32> indices;
    const auto vertex = [&](V3 p, V3 n, V2 t, double l) {
        pos.push_back(p), normals.push_back(Normalized(n)), uv.push_back(t), light.push_back(l);
        return u32(pos.size() - 1);
    };
    const auto triangle = [&](u32 a, u32 b, u32 c, V3 outward) {  // native packets are clockwise seen from outside
        const bool keep = Dot(Cross(pos[b] - pos[a], pos[c] - pos[a]), outward) < 0;
        indices.insert(indices.end(), {a, keep ? b : c, keep ? c : b});
    };
    const auto dir = [](double i) { return V3{std::cos(2 * kPi * i / kSegments), std::sin(2 * kPi * i / kSegments), 0}; };
    std::array<std::vector<u32>, 2> rims;
    for (const int side : {1, -1}) {
        const u32 center = vertex({0, 0, side * .113}, {0, 0, double(side)}, {.5, .5}, 1.104);
        std::vector<u32> prev;
        for (const auto& [r, z, nr, nz, l] : kRings) {
            std::vector<u32> ring;
            for (int i = 0; i < kSegments; ++i) {
                const V3 d = dir(i);
                ring.push_back(vertex({r * d[0], r * d[1], side * z}, {nr * d[0], nr * d[1], side * nz},
                                      {.5 + side * kScale * r * d[0], .5 - kScale * r * d[1]}, l));
            }
            for (int i = 0; i < kSegments; ++i) {
                const int j = (i + 1) % kSegments;
                const V3 out = dir(i + .5) + V3{0, 0, side * 2.};
                if (prev.empty()) triangle(center, ring[i], ring[j], {0, 0, double(side)});
                else triangle(prev[i], ring[i], ring[j], out), triangle(prev[i], ring[j], prev[j], out);
            }
            prev = std::move(ring);
        }
        rims[side < 0] = std::move(prev);
    }
    std::array<std::vector<u32>, 2> wall;  // the rim wall: its own vertices, front-mapped to the texture's dark border
    for (const int side : {1, -1})
        for (int i = 0; i < kSegments; ++i) {
            const V3 p = pos[rims[side < 0][i]], d = dir(i);
            wall[side < 0].push_back(vertex(p, {d[0], d[1], side * .18}, {.5 + kScale * p[0], .5 - kScale * p[1]}, kRings.back()[4]));
        }
    for (int i = 0; i < kSegments; ++i) {
        const int j = (i + 1) % kSegments;
        triangle(wall[0][i], wall[1][i], wall[1][j], dir(i + .5)), triangle(wall[0][i], wall[1][j], wall[0][j], dir(i + .5));
    }
    if (pos.size() > part.vertices || indices.size() > 3u * part.triangles) return false;
    indices.resize(3u * part.triangles, 0);  // the rest degenerate
    for (const Buffer& b : part.buffers)
        for (const Attr& a : b.attrs)
            for (u32 i = 0; i < part.vertices; ++i) {
                const size_t k = std::min<size_t>(i, pos.size() - 1);
                const V3 &p = pos[k], &n = normals[k];
                V4 v;
                switch (a.id) {
                case 0x01: v = W(p); break;
                case 0x02: v = W(n); break;
                case 0x0c: v = {.589, .589, .589, 0}; break;
                case 0x0f: v = {uv[k][0], uv[k][1], 0, 0}; break;
                case 0x12: v = {1.175 * p[0] + .72 * n[0], 1.175 * p[1] + .72 * n[1], light[k], 1.75}; break;
                case 0x13: v = {1, 1, 1, 1.75}; break;
                default: return false;
                }
                Pack(a.format, payload.data() + b.base + a.offset + size_t(b.stride) * i, v);
            }
    for (size_t i = 0; i < indices.size(); ++i) {
        const u16 index = u16(indices[i]);
        std::memcpy(payload.data() + part.indices + 2 * i, &index, 2);
    }
    return true;
}

namespace {
constexpr std::array<double, 3> kCircleBack{10, 10, 10}, kCircleInk{255, 108, 0};

// An orange ring on the circle symbol's near black, its radii in the native 128 texture's texels.
Image CircleRing(u32 size, double inner, double outer) {
    Image image(int(size), int(size), 3);
    const double unit = 128. / size;
    for (int y = 0; y < int(size); ++y)
        for (int x = 0; x < int(size); ++x) {
            const double r = std::hypot(x + .5 - size / 2., y + .5 - size / 2.) * unit;
            const double a = std::clamp((r - inner) / unit + .5, 0., 1.) * std::clamp((outer - r) / unit + .5, 0., 1.);
            for (int k = 0; k < 3; ++k) image.at(x, y, k) = float(kCircleBack[k] + (kCircleInk[k] - kCircleBack[k]) * a);
        }
    return image;
}

// Coverage (0..1) of polygons filled even-odd, `ss` samples a side per pixel.
std::vector<float> Fill(const std::vector<std::vector<V2>>& paths, int size, int ss = 4) {
    std::vector<float> cov(size_t(size) * size);
    std::vector<double> xs;
    for (int sy = 0; sy < size * ss; ++sy) {
        const double y = (sy + .5) / ss;
        xs.clear();
        for (const auto& p : paths)
            for (size_t i = 0, j = p.size() - 1; i < p.size(); j = i++)
                if ((p[i][1] > y) != (p[j][1] > y)) xs.push_back(p[j][0] + (p[i][0] - p[j][0]) * (y - p[j][1]) / (p[i][1] - p[j][1]));
        std::ranges::sort(xs);
        for (size_t k = 0; k + 1 < xs.size(); k += 2)
            for (int sx = std::max(0, int(std::ceil(xs[k] * ss - .5))); sx < std::min(size * ss, int(std::ceil(xs[k + 1] * ss - .5))); ++sx)
                cov[size_t(sy / ss) * size + sx / ss] += 1.f / (ss * ss);
    }
    return cov;
}

std::vector<float> Gaussian(std::vector<float> v, int size, double sigma) {
    const int reach = int(std::ceil(3 * sigma));
    std::vector<float> kernel(2 * reach + 1), tmp(v.size());
    float total = 0;
    for (int i = -reach; i <= reach; ++i) total += kernel[i + reach] = float(std::exp(-i * i / (2 * sigma * sigma)));
    for (float& k : kernel) k /= total;
    for (int pass = 0; pass < 2; ++pass) {
        for (int y = 0; y < size; ++y)
            for (int x = 0; x < size; ++x) {
                float s = 0;
                for (int i = -reach; i <= reach; ++i) {
                    const int u = std::clamp(pass ? y + i : x + i, 0, size - 1);
                    s += kernel[i + reach] * v[pass ? size_t(u) * size + x : size_t(y) * size + u];
                }
                tmp[size_t(y) * size + x] = s;
            }
        v.swap(tmp);
    }
    return v;
}
} // namespace

// R_UI's bumper fire (MG_e681102c, the L1/R1 prompts' outline) with ThinFire applied in place, for every prompt style.
bool ThinBumperFire(std::span<std::uint8_t> payload) {
    u64 hash = 0xcbf29ce484222325;
    for (const u8 b : payload) hash = (hash ^ b) * 0x100000001b3;
    if (hash != 0x3546831c67b42d85) return false;
    const Mesh m(payload);
    for (const auto& group : m.groups)
        for (const Part& part : group) {
            const auto positions = m.Positions(part);
            for (const Buffer& b : part.buffers)
                for (const Attr& a : b.attrs)
                    if (a.id == 0x01)
                        for (u32 i = 0; i < part.vertices; ++i)
                            Pack(a.format, payload.data() + b.base + a.offset + size_t(b.stride) * i, W(ThinFire(positions[i])));
        }
    return true;
}

// The native circle symbol (TX9D590CC8: an orange ring on near black) at `size`, as a linear BC1 mip chain.
std::vector<std::uint8_t> CircleSymbol(std::uint32_t size, std::uint32_t mips) {
    return EncodeBlocks(CircleRing(size, 32.5, 37), mips, false);
}

// The Xbox B for the circle prompt's coin: an Xbox 360 face button, the colored letter extruded inside a black glossy dome
// (soft edges, its sides darkening towards the back) under a faint reflection: a crescent upper right, a rim highlight left.
std::vector<std::uint8_t> CircleXboxB(std::uint32_t size, std::uint32_t mips) {
    const int n = int(size);
    const double c = n / 2., face = .415 * n, unit = n / 512.;  // the face's radius, the design's 512 texels
    constexpr std::array<double, 3> kInk{222, 36, 40};
    auto paths = GlyphPaths('B');
    double x0 = INFINITY, x1 = -INFINITY, y0 = INFINITY, y1 = -INFINITY;
    for (const auto& p : paths)
        for (const V2& v : p) x0 = std::min(x0, v[0]), x1 = std::max(x1, v[0]), y0 = std::min(y0, v[1]), y1 = std::max(y1, v[1]);
    const double k = .58 * 2 * face / (y1 - y0);
    for (auto& p : paths)
        for (V2& v : p) v = {c + (v[0] - (x0 + x1) / 2) * k, c + (v[1] - (y0 + y1) / 2) * k};
    const std::vector<float> letter = Gaussian(Fill(paths, n), n, 2 * unit);
    const auto at = [&](double x, double y) {  // the letter's coverage, bilinear
        const int ix = int(std::floor(x)), iy = int(std::floor(y));
        const double fx = x - ix, fy = y - iy;
        const auto get = [&](int u, int v) { return u < 0 || v < 0 || u >= n || v >= n ? 0. : double(letter[size_t(v) * n + u]); };
        return (get(ix, iy) * (1 - fx) + get(ix + 1, iy) * fx) * (1 - fy) + (get(ix, iy + 1) * (1 - fx) + get(ix + 1, iy + 1) * fx) * fy;
    };
    // a disc of radius r (in faces) blurred by sigma (in 512 texels)
    const auto disc = [&](double x, double y, double r, double cx, double cy, double sigma) {
        const double d = std::hypot(x - (c + cx * face), y - (c + cy * face)) - r * face;
        return .5 * std::erfc(d / (sigma * unit * std::numbers::sqrt2));
    };
    constexpr double kGloss = .12, kRim = .08, kFeather = 4;
    Image image(n, n, 3);
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x) {
            const double px = x + .5, py = y + .5, r = std::hypot(px - c, py - c) / face;
            const double dome = std::clamp(1.25 - .4 * r, .6, 1.2);
            std::array<double, 3> v{8 * dome, 8 * dome, 9 * dome};
            const auto over = [&](std::array<double, 3> color, double a) { for (int i = 0; i < 3; ++i) v[i] += (color[i] - v[i]) * a; };
            for (int layer = 0; layer < 20; ++layer) {  // the extrusion, back to front, offset down-right
                const double depth = (40 - 2 * layer) / 4. * unit, f = layer / 19.;
                over({kInk[0] * (.24 + .46 * f), kInk[1] * (.24 + .46 * f), kInk[2] * (.24 + .46 * f)}, at(px - .5 - depth * .55, py - .5 - depth * .85));
            }
            const double shade = 1.05 - .12 * ((py - c) / face + .6);
            over({std::min(255., kInk[0] * shade), std::min(255., kInk[1] * shade), std::min(255., kInk[2] * shade)}, at(px - .5, py - .5));
            const double crescent = std::clamp(disc(px, py, .92, .05, -.02, 6 * kFeather) - disc(px, py, .98, -.34, .30, 10 * kFeather), 0., 1.) *
                                    std::clamp(1 - .6 * std::clamp((py - c) / face + .2, 0., 1.), 0., 1.);
            over({215, 215, 220}, kGloss * crescent);
            const double rim = std::clamp(disc(px, py, .95, 0, 0, 1.5 * kFeather) - disc(px, py, .92, .03, 0, 1.5 * kFeather), 0., 1.) *
                               std::clamp(-(px - c) / face - .1, 0., 1.) * 1.6;
            over({235, 235, 235}, 1.2 * kRim * rim);
            for (int i = 0; i < 3; ++i) image.at(x, y, i) = float(std::clamp(v[i], 0., 255.));
        }
    return EncodeBlocks(image, mips, false);
}

// The keyboard face of the circle prompt's coin (RGB, size x size): a wider ring and the key's legend in the game's own
// GoWIII_en letters, both in the circle symbol's orange; the legend's box fills 79% of the ring's inner diameter.
std::vector<std::uint8_t> CircleKeyFace(const std::filesystem::path& lang_wad, std::string_view label, std::uint32_t size) {
    constexpr double kInner = 43, kOuter = 49, kFill = .79;
    Image image = CircleRing(size, kInner, kOuter);
    const int n = int(size);
    std::string upper(label);
    for (char& ch : upper) ch = ch >= 'a' && ch <= 'z' ? char(ch - 32) : ch;
    std::vector<u8> cov;
    const auto* glyphs = CachedAlphabet(lang_wad);
    if (glyphs && !upper.empty() && std::ranges::all_of(upper, [&](char ch) { return glyphs->contains(ch); })) {
        // laid out once at the full size, then again scaled so that the ink's diagonal fits
        const auto bounds = [&](const std::vector<u8>& v) {
            int l = n, t = n, r = -1, b = -1;
            for (int y = 0; y < n; ++y)
                for (int x = 0; x < n; ++x)
                    if (v[size_t(y) * n + x] > 127) l = std::min(l, x), r = std::max(r, x), t = std::min(t, y), b = std::max(b, y);
            return std::array<int, 4>{l, t, r, b};
        };
        const auto [l, t, r, b] = bounds(GlyphCoverage(*glyphs, upper, n, n, .5f, .5f));
        if (r > l && b > t) {
            const double scale = kFill * 2 * kInner * size / 128. / std::hypot(r - l + 1, b - t + 1);
            cov = GlyphCoverage(*glyphs, upper, n, n, float(.5 * scale), float(.5 * scale));
        }
    }
    if (cov.empty()) cov = KeyLegend(upper, n, n, float(kFill * kInner * 2 / 128 * .45), float(kFill * kInner * 2 / 128 * .9), false);
    std::vector<u8> out(size_t(n) * n * 3);
    for (size_t i = 0; i < size_t(n) * n; ++i)
        for (int k = 0; k < 3; ++k) {
            const double a = cov[i] / 255.;
            out[i * 3 + k] = u8(std::clamp(std::nearbyint(image.px[i * 3 + k] * (1 - a) + kCircleInk[k] * a), 0., 255.));
        }
    return out;
}

Bytes PatchInstrumentBase(std::span<const u8> native, u32 w, u32 h, u32 mips, InstrumentTexture kind) {
    const bool bc3 = kind == InstrumentTexture::Normal;
    if (native.size() != ExpectedBlockBytes(w, h, mips, bc3)) return {};
    const size_t ch = bc3 ? 4 : 3;
    const bool light = kind == InstrumentTexture::Light;
    const float r_in = light ? 19.5f : 78.f, r_out = light ? 21.f : 85.f;
    std::array<Bytes, 4> crops;
    std::array<PatchSlice, 4> slices{};
    for (size_t i = 0; i < 4; ++i) {
        const auto& b = kInstrumentButtons[i];
        const u16 x0 = light ? u16((b.x0 / 4) & ~3u) : b.x0, y0 = light ? u16((b.y0 / 4) & ~3u) : b.y0;
        const u16 x1 = light ? u16(((b.x1 + 3) / 4 + 3) & ~3u) : b.x1, y1 = light ? u16(((b.y1 + 3) / 4 + 3) & ~3u) : b.y1;
        const float cx = light ? b.cx * 0.25f : b.cx, cy = light ? b.cy * 0.25f : b.cy;
        crops[i] = DecodeAtlasCrop(native, w, bc3, x0, y0, x1, y1);
        const u32 pw = x1 - x0, ph = y1 - y0;
        for (u32 y = 0; y < ph; ++y)
            for (u32 x = 0; x < pw; ++x) {
                const float r = std::hypot(float(x0 + x) + 0.5f - cx, float(y0 + y) + 0.5f - cy);
                if (r >= r_out) continue;
                const float blend = SmoothstepDisc(r, r_in, r_out);
                u8* p = &crops[i][(size_t(y) * pw + x) * ch];
                std::array<u8, 4> flat{};
                if (kind == InstrumentTexture::Normal) {
                    flat = {255, 128, 0, 128};
                } else if (kind == InstrumentTexture::Gray) {
                    flat = {34, 34, 34, 0};
                } else {
                    const float glow = r < 18.f ? 42.f * std::pow(1.f - r / 18.f, 1.15f) : 0.f;
                    const u8 v = u8(std::clamp(std::nearbyint(glow), 0.f, 255.f));
                    flat = {v, v, v, 0};
                }
                for (size_t k = 0; k < ch; ++k)
                    p[k] = u8(std::clamp(std::nearbyint(flat[k] * (1.f - blend) + p[k] * blend), 0.f, 255.f));
            }
        slices[i] = {x0, y0, x1, y1, crops[i]};
    }
    return PatchAtlas(native, w, h, mips, slices, bc3);
}

Bytes PatchInstrumentDiffuse(std::span<const u8> native, u32 w, u32 h, u32 mips, const std::filesystem::path& lang_wad,
                             std::span<const std::string_view> key_labels) {
    if (native.size() != ExpectedBlockBytes(w, h, mips, false)) return {};
    const bool keyboard = key_labels.size() == 4;
    constexpr float kFaceRIn = 78.f, kFaceROut = 85.f, kXboxScale = 0.84f;
    constexpr std::array<u8, 3> kDiscBg{16, 16, 16}, kKeyInk{250, 245, 229};
    constexpr int kKeyBox = 128;
    std::array<Bytes, 4> crops;
    std::array<PatchSlice, 4> slices{};
    for (size_t i = 0; i < 4; ++i) {
        const auto& b = kInstrumentButtons[i];
        crops[i] = DecodeAtlasCrop(native, w, false, b.x0, b.y0, b.x1, b.y1);
        const u32 pw = b.x1 - b.x0, ph = b.y1 - b.y0;
        const auto paths = keyboard ? std::vector<std::vector<V2>>{} : GlyphPaths(b.letter);
        const Bytes cov = keyboard ? GameGlyphCoverage(lang_wad, key_labels[i], kKeyBox, kKeyBox, 0.56f, 0.72f, 0.64f) : Bytes{};
        for (u32 y = 0; y < ph; ++y)
            for (u32 x = 0; x < pw; ++x) {
                const float gx = float(b.x0 + x) + 0.5f, gy = float(b.y0 + y) + 0.5f;
                const float r = std::hypot(gx - b.cx, gy - b.cy);
                if (r >= kFaceROut) continue;
                std::array<float, 3> face{float(kDiscBg[0]), float(kDiscBg[1]), float(kDiscBg[2])};
                if (keyboard) {
                    const float a = r < 76.f ? SampleCoverageBilinear(cov, kKeyBox, kKeyBox, gx - b.cx + (kKeyBox - 1) * 0.5f,
                                                                      gy - b.cy + (kKeyBox - 1) * 0.5f) : 0.f;
                    for (int k = 0; k < 3; ++k) face[k] = kDiscBg[k] * (1.f - a) + kKeyInk[k] * a;
                } else {
                    int hits = 0;
                    for (int sy = 0; sy < 8; ++sy)
                        for (int sx = 0; sx < 8; ++sx) {
                            const double u = 100.0 + (double(b.x0 + x) + (sx + 0.5) / 8.0 - b.cx) / kXboxScale;
                            const double v = 100.0 + (double(b.y0 + y) + (sy + 0.5) / 8.0 - b.cy) / kXboxScale;
                            bool in = false;
                            for (size_t p = 0; p < paths.size(); ++p)
                                if (Inside(paths[p], u, v)) in = (p == 0);
                            if (in) ++hits;
                        }
                    const float a = hits / 64.f;
                    for (int k = 0; k < 3; ++k) face[k] = kDiscBg[k] * (1.f - a) + b.ink[k] * a;
                }
                const float blend = SmoothstepDisc(r, kFaceRIn, kFaceROut);
                u8* dst = &crops[i][(size_t(y) * pw + x) * 3];
                for (int k = 0; k < 3; ++k)
                    dst[k] = u8(std::clamp(std::nearbyint(face[k] * (1.f - blend) + dst[k] * blend), 0.f, 255.f));
            }
        slices[i] = {b.x0, b.y0, b.x1, b.y1, crops[i]};
    }
    return PatchAtlas(native, w, h, mips, slices, false);
}
} // namespace Gow3::PromptModels
