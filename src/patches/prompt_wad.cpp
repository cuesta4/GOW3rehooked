// SPDX-License-Identifier: GPL-2.0-or-later
// R_UI.PROMPTS.WAD: the original R_UI.WAD plus Xbox and keyboard variants of the 3D interaction prompts.
//
// Each variant record (" MX_"/" MK_" and the mesh's name) keeps the native mesh's groups and parts and replaces the geometry
// of some parts. prompt_models.cpp swaps those parts' vertex streams and segment in the resident native mesh when the prompt
// device changes and republishes the prompt textures: the Xbox ones from the G3_PROMPTS record, the keyboard legends drawn
// from the bindings. The native HUD keeps its shaders, lights, animation and fire. The shapes are the review models'
// (tools/prompt-models/art), subdivided less: R_UI has a fixed 40 MB budget.
#include "patches/prompt_wad.h"
#include "main/host.h"
#include <xxhash.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <format>
#include <fstream>
#include <functional>
#include <map>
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
constexpr u64 kUiHash = 0xb7994722e0935b6a;  // CUSA01715's R_UI.WAD (XXH3-64)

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
    for (size_t at = 0; at + 64 <= d.size();) {
        const auto* name = reinterpret_cast<const char*>(d.data() + at + 8);
        const Record r{at, Get<u32>(d, at), Get<u32>(d, at + 4), std::string(name, strnlen(name, 32))};
        if (r.size) out.try_emplace(r.name, r);
        at += 64 + ((u64(r.size) + 15) & ~u64(15));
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

Part ReadPart(std::span<const u8> d, u32 part) {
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
    auto sorted = p.streams;
    std::ranges::sort(sorted, {}, &Stream::data);
    for (const Stream& s : sorted) {
        const u32 stride = (s.encoding >> 24) * 4;
        if (s.size != stride * p.vertices) Fail("stream size does not match the vertex count");
        auto b = std::ranges::find_if(p.buffers, [&](const Buffer& b) { return b.base <= s.data && s.data < b.base + b.stride; });
        if (b == p.buffers.end()) b = p.buffers.insert(p.buffers.end(), Buffer{s.data, stride, {}});
        const u8 id = u8(s.encoding >> 8);
        b->attrs.push_back({id, s.data - b->base, 0, FormatOf(s.encoding, id)});
    }
    for (Buffer& b : p.buffers)
        for (size_t i = 0; i < b.attrs.size(); ++i) b.attrs[i].size = (i + 1 < b.attrs.size() ? b.attrs[i + 1].offset : b.stride) - b.attrs[i].offset;
    return p;
}

struct Mesh {
    Bytes data;
    u32 cpu;
    std::vector<std::vector<Part>> groups;

    explicit Mesh(std::span<const u8> payload) : data(payload.begin(), payload.end()) {
        const std::span<const u8> d(data);
        if ((Get<u32>(d, 0) & 0xffff00ff) != 0x1000d) Fail("not a mesh group");
        cpu = Get<u32>(d, 4);
        for (u32 g = 0; g < Get<u16>(d, 8); ++g) {
            const u32 group = Get<u32>(d, 24 + 4 * g), lod = group + Get<u32>(d, group + 4), table = lod + 16 + Get<u32>(d, lod + 16);
            auto& parts = groups.emplace_back();
            for (u32 j = 0; j < Get<u16>(d, lod + 4); ++j) parts.push_back(ReadPart(d, table + 4 * j + Get<std::int32_t>(d, table + 4 * j)));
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
        std::vector<V3> out;
        for (const V4& v : Decode(p).at(0x01)) out.push_back(Xyz(v));
        return out;
    }
    std::vector<u32> Triangles(const Part& p) const {
        std::vector<u32> out(3 * p.triangles);
        for (size_t i = 0; i < out.size(); ++i) out[i] = Get<u16>(data, p.indices + 2 * i);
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

// ---- Surfaces (tools/prompt-models/art/surfaces.py) ----

using Carried = std::array<double, 5>;  // texcoords and color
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
    return {std::move(body), XboxInlay(letter, cx, cy, radius, front - sphere * std::cos(angle), sphere, curve)};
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

// The native shell subdivided like the review models, keeping its texcoords and vertex colors.
Shell Subdivided(const Mesh& m, const Part& part, V3 (*transform)(V3) = nullptr) {
    const Attributes a = m.Decode(part);
    std::vector<V3> pos;
    std::vector<Carried> carried;
    for (u32 i = 0; i < part.vertices; ++i) {
        const V4 &p = a.at(0x01)[i], &uv = a.at(0x0f)[i], &c = a.at(0x0c)[i];
        pos.push_back(transform ? transform(Xyz(p)) : Xyz(p));
        carried.push_back({uv[0], uv[1], c[0], c[1], c[2]});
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
    return {ButtonAttributes(s.pos, s.normals, uv, std::vector<V3>(s.pos.size(), kWhite)), std::move(s.indices)};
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
    return {ButtonAttributes(s.pos, s.normals, uv, Colors(s)), std::move(s.indices)};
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
    return {ButtonAttributes(s.pos, s.normals, uv, Colors(s)), std::move(s.indices)};
}

// The square R1 key where a trigger is, turned to the trigger prompt's camera (the fire's plane normal; screen right is +x
// and screen down kDown, the legend's rows growing with -z). Its legend fills the trigger's atlas region, which the native
// UVs read upside down.
Geometry TriggerKey(const Mesh& m, const Part& part, const Shell& key) {
    const V3 view{0, 0.83 / std::hypot(0.83, 0.56), 0.56 / std::hypot(0.83, 0.56)}, down{0, -view[2], view[1]};
    const auto frame = [&](double x, double n, double d) { return V3{x, 0, 0} + view * n + down * d; };
    const auto shell = m.Positions(part);
    double cx = 0, front = -INFINITY, d0 = INFINITY, d1 = -INFINITY;
    for (const V3& p : shell)
        cx += p[0] / shell.size(), front = std::max(front, Dot(p, view)), d0 = std::min(d0, Dot(p, down)), d1 = std::max(d1, Dot(p, down));
    const auto [kx, ky, kz] = Bounds(key.pos);
    const V3 centre = frame(cx, front, (d0 + d1) / 2);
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

struct Image {
    int w = 0, h = 0, c = 1;
    std::vector<float> px;
    Image() = default;
    Image(int w, int h, int c, float fill = 0) : w(w), h(h), c(c), px(size_t(w) * h * c, fill) {}
    float& at(int x, int y, int k = 0) { return px[(size_t(y) * w + x) * c + k]; }
    float at(int x, int y, int k = 0) const { return px[(size_t(y) * w + x) * c + k]; }
};

double Bicubic(double x) {
    constexpr double a = -0.5;
    x = std::fabs(x);
    return x < 1 ? ((a + 2) * x - (a + 3)) * x * x + 1 : x < 2 ? (((x - 5) * x + 8) * x - 4) * a : 0;
}
double Lanczos(double x) {
    const auto sinc = [](double v) { return v ? std::sin(v * kPi) / (v * kPi) : 1.; };
    return -3 < x && x < 3 ? sinc(x) * sinc(x / 3) : 0;
}

// Pillow's resampling (the filter widened when shrinking), one axis at a time.
Image Resize(const Image& src, int w, int h, double (*filter)(double), double support) {
    if (w == src.w && h == src.h) return src;
    struct Taps { int first; std::vector<double> w; };
    const auto taps = [&](int in, int out) {
        const double scale = double(in) / out, filterscale = std::max(scale, 1.), reach = support * filterscale;
        std::vector<Taps> t(out);
        for (int i = 0; i < out; ++i) {
            const double center = (i + 0.5) * scale;
            const int lo = std::max(int(center - reach + 0.5), 0), hi = std::min(int(center + reach + 0.5), in);
            double total = 0;
            t[i].first = lo;
            for (int x = lo; x < hi; ++x) total += t[i].w.emplace_back(filter((x - center + 0.5) / filterscale));
            if (total)
                for (double& v : t[i].w) v /= total;
        }
        return t;
    };
    const auto across = taps(src.w, w), down = taps(src.h, h);
    Image mid(w, src.h, src.c), out(w, h, src.c);
    for (int y = 0; y < src.h; ++y)
        for (int x = 0; x < w; ++x)
            for (int k = 0; k < src.c; ++k) {
                double v = 0;
                for (size_t i = 0; i < across[x].w.size(); ++i) v += across[x].w[i] * src.at(across[x].first + int(i), y, k);
                mid.at(x, y, k) = float(v);
            }
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            for (int k = 0; k < src.c; ++k) {
                double v = 0;
                for (size_t i = 0; i < down[y].w.size(); ++i) v += down[y].w[i] * mid.at(x, down[y].first + int(i), k);
                out.at(x, y, k) = float(v);
            }
    return out;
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
    const int height = int(Get<u32>(texture, dds + 12)), width = int(Get<u32>(texture, dds + 16));
    if (Get<u16>(smf, 68) != width || Get<u16>(smf, 70) != height || Get<u32>(texture, dds + 88) != 8 || dds + 128 + size_t(width) * height > texture.size())
        Fail("unexpected glyph atlas layout");
    const auto atlas = texture.subspan(dds + 128);
    std::map<char, Glyph> glyphs;
    for (u32 i = 0, count = Get<u16>(smf, 76); i < count; ++i) {
        const size_t at = 84 + 20 * size_t(i);
        const char ch = char(Get<u32>(smf, at + 16));
        if (!std::strchr("LRBT", ch) || !ch) continue;
        const int u = Get<std::int16_t>(smf, at), v = Get<std::int16_t>(smf, at + 2), ascent = Get<std::int16_t>(smf, at + 4);
        const int descent = Get<std::int16_t>(smf, at + 6), bearing = Get<std::int16_t>(smf, at + 8), right = Get<std::int16_t>(smf, at + 10);
        const int left = int(std::floor(u / 16.)) - 2, top = int(std::floor(v / 16.)) - 2;
        const int fw = int(std::ceil((u + right + bearing) / 16.)) + 2 - left, fh = int(std::ceil((v + ascent + descent) / 16.)) + 2 - top;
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
        Glyph g{Image(x1 - x0, y1 - y0, 1), left * 16 - u - bearing + x0, top * 16 - v - ascent + y0, Get<std::int16_t>(smf, at + 12)};
        for (int y = y0; y < y1; ++y)
            for (int x = x0; x < x1; ++x) g.mask.at(x - x0, y - y0) = Byte(smooth.at(x, y)) >= 128 ? 255.f : 0.f;
        glyphs.insert_or_assign(ch, std::move(g));
    }
    if (glyphs.size() != 4) Fail("incomplete prompt alphabet");
    return glyphs;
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
    const double r = size * 0.37, scale = size * 0.62 / 128;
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

u16 To565(const u8* c) { return u16((c[0] >> 3) << 11 | (c[1] >> 2) << 5 | c[2] >> 3); }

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

namespace {
Bytes Bc1(const Image& full, u32 mips) {
    Bytes out;
    for (u32 level = 0; level < mips; ++level) {
        const int w = std::max(4, std::max(1, full.w >> level)), h = std::max(4, std::max(1, full.h >> level));
        const Image image = Resize(full, w, h, Lanczos, 3);
        for (int by = 0; by < (h + 3) / 4; ++by)
            for (int bx = 0; bx < (w + 3) / 4; ++bx) {
                u8 texels[16][3];
                for (int i = 0; i < 16; ++i)
                    for (int k = 0; k < 3; ++k) texels[i][k] = Byte(image.at(std::min(bx * 4 + i % 4, w - 1), std::min(by * 4 + i / 4, h - 1), k));
                out.resize(out.size() + 8);
                EncodeBc1Block(texels, out.data() + out.size() - 8);
            }
    }
    return out;
}

// The G3_PROMPTS payload prompt_models.cpp reads (little endian, offsets from the payload's start):
// "G3PM", u32 kFormat, u32 key face RGB, u32 key ink RGB, u32 texture count, u32 text count;
// per texture: char name[32], u32 width, height, mips, pixel bytes, native offset, Xbox offset (0: none), region count,
// then per region: char binding[16], u16 x0, y0, x1, y1 (texels of mip 0), u32 flags (1: upside down);
// per text: char script[32], char xbox[16], char binding[16]; then the BC1 pixels.
struct Region { const char* binding; u16 x0, y0, x1, y1; u32 flags; };
struct Texture { std::string name; std::span<const u8> native; Bytes xbox; u32 width, height, mips; std::vector<Region> regions; };
struct Text { const char *script, *xbox, *binding; };
Bytes PromptData(const std::vector<Texture>& textures, std::span<const Text> texts, u32 key_face, u32 key_ink) {
    Bytes out{'G', '3', 'P', 'M'};
    for (const u32 v : {kFormat, key_face, key_ink, u32(textures.size()), u32(texts.size())}) Append(out, v);
    std::vector<std::pair<size_t, std::span<const u8>>> fixups;
    for (const Texture& t : textures) {
        AppendName(out, t.name, 32);
        for (const u32 v : {t.width, t.height, t.mips, u32(t.native.size())}) Append(out, v);
        for (const std::span<const u8> pixels : {t.native, std::span<const u8>(t.xbox)}) fixups.push_back({out.size(), pixels}), Append(out, u32(0));
        Append(out, u32(t.regions.size()));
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
    const auto mesh = [&](std::string_view model) { return Mesh(Payload(wad, defs, std::format("MG_{}_0", model))); };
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
    emit('K', "220561e", [&](const Mesh& m) { return Replace{{{0, 0}, Keycap(m, m.At(0, 0), key_region)}, {{1, 0}, Keycap(m, m.At(1, 0), key_region)}}; });
    emit('K', "e681102c", [](const Mesh& m) {
        Replace r;
        for (int g = 0; g < 4; ++g) r.push_back({{g, 0}, Fire(m, m.At(g, 0), [](V3 p) { return Squared(p); })});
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
        for (int g = 2; g < 4; ++g)
            for (int j = 0; j < 3; ++j) r.push_back({{g, j}, Fire(m, m.At(g, j), [](V3 p) { return Squared(p, 0.08, 0.5); })});
        return r;
    });
    // L3 and R3 keep their caps for Xbox (the port writes LS and RS in their texts); the keyboard keys show the binding.
    emit('K', "310e5102", [&](const Mesh& m) { return Replace{{{1, 0}, FaceKey(m, m.At(1, 0), key)}, {{3, 0}, FaceKey(m, m.At(3, 0), key)}}; });

    // Textures the port republishes: the native pixels, the Xbox ones, and the keyboard legends' regions.
    std::vector<Texture> textures;
    const auto texture = [&](std::string name, const Image& xbox, std::vector<Region> regions) {
        const auto payload = Payload(wad, defs, name);
        const auto dds = std::string_view(reinterpret_cast<const char*>(payload.data()), payload.size()).find("DDS ");
        if (dds == std::string_view::npos || std::memcmp(payload.data() + dds + 84, "DXT1", 4)) Fail(std::format("{}: expected BC1", name));
        Texture t{std::move(name), payload.subspan(dds + 128), {}, Get<u32>(payload, dds + 16), Get<u32>(payload, dds + 12), Get<u32>(payload, dds + 28), std::move(regions)};
        t.xbox = Bc1(xbox, t.mips);
        if (t.xbox.size() != t.native.size()) Fail(std::format("{}: {} BC1 bytes, the native texture has {}", t.name, t.xbox.size(), t.native.size()));
        textures.push_back(std::move(t));
    };
    texture("TX0FFF3CCB.E7CE8D75.dds", ShoulderAtlas(glyphs, "RB", "RT"), {{"r1", 64, 128, 192, 256, 0}, {"r2", 64, 0, 192, 128, 1}});
    texture("TXFB91136E.B22AD3A4.dds", ShoulderAtlas(glyphs, "LB", "LT"), {{"l1", 64, 128, 192, 256, 0}, {"l2", 64, 0, 192, 128, 1}});
    const std::tuple<char, const char*, const char*, std::array<float, 3>> face_textures[]{  // the inks are the controller's (sRGB)
        {'Y', "TXE8889579.E5F96F15.dds", "triangle", {247, 215, 3}}, {'X', "TX1F5FC983.E279E7A6.dds", "square", {0, 160, 241}},
        {'A', "TX7FF61BF7.CC842B4F.dds", "cross", {113, 222, 61}}, {'B', "TX9D590CC8.27D5BB88.dds", "circle", {240, 51, 44}}};
    for (const auto& [letter, name, binding, ink] : face_textures) texture(name, FaceTexture(letter, ink), {{binding, 0, 0, 128, 128, 0}});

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
        if (wad.size() != kUiWadSize || XXH3_64bits(wad.data(), wad.size()) != kUiHash) Fail("unsupported R_UI.WAD revision");
        const Bytes out = Build(wad, PromptAlphabet(ui_wad.parent_path() / "R_LANG_EN.WAD"));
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
} // namespace Gow3::PromptModels
