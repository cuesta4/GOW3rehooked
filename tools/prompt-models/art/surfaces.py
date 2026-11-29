# SPDX-License-Identifier: GPL-2.0-or-later
"""Surfaces used by the offline prompt art exporter."""

from collections import defaultdict
import math

def xbox_cap(native, letter, segments=96, rows=(12, 10, 6), curve=16):
    # Keep the native footprint, pivot, skirt depth and bevel height for each animation.
    vertices = native[0]
    (left, right), (bottom, top), (back, front) = [(min(axis), max(axis)) for axis in zip(*vertices)]
    cx, cy = (left + right) / 2, (bottom + top) / 2
    radius = (right - left) / 2
    angle = .32
    fillet = min(.103 * radius, (front - back) * .54)
    shoulder = radius - fillet * (1 - math.sin(angle))
    sphere = shoulder / math.sin(angle)
    rim_z = front - fillet * math.cos(angle)
    profile = []
    for step in range(1, rows[0] + 1):
        t = angle * step / rows[0]
        profile.append((sphere * math.sin(t), front + sphere * (math.cos(t) - math.cos(angle)), t))
    for step in range(1, rows[1] + 1):
        t = angle + (math.pi / 2 - angle) * step / rows[1]
        profile.append((shoulder + fillet * (math.sin(t) - math.sin(angle)), rim_z + fillet * math.cos(t), t))
    heel = .018 * radius
    for step in range(rows[2] + 1):
        t = math.pi / 2 + math.pi / 2 * step / rows[2]
        profile.append((radius - heel + heel * math.sin(t), back + heel * (1 + math.cos(t)), t))

    positions = [(cx, cy, front + sphere * (1 - math.cos(angle)))]
    normals, indices = [(0, 0, 1)], []
    for row, (r, z, normal_angle) in enumerate(profile):
        for i in range(segments):
            x, y = math.cos(math.tau * i / segments), math.sin(math.tau * i / segments)
            positions.append((cx + r*x, cy + r*y, z))
            normals.append((math.sin(normal_angle)*x, math.sin(normal_angle)*y, math.cos(normal_angle)))
            a = 1 + row * segments + i
            b = 1 + row * segments + (i + 1) % segments
            if row:
                indices.extend((a-segments, a, b, a-segments, b, b-segments))
            else:
                indices.extend((0, a, b))
    first = len(positions) - segments
    positions.append((cx,cy,back))
    normals.append((0,0,-1))
    for i in range(segments):
        indices.extend((first + segments, first + (i+1) % segments, first+i))
    body = positions, normals, None, indices
    center_z = front - sphere*math.cos(angle)
    return body, xbox_inlay(letter, cx, cy, radius, center_z, sphere, curve)


def glyph_paths(letter, curve=16):
    # Face-on contours in a 200-unit button diameter, traced from the controller reference.
    outlines = {
        "A": [[(47,165),(88,36),(112,36),(155,165),(132,165),(122,135),(79,135),(70,165)],
              [(84,115),(115,115),(99,62)]],
        "X": [[(47,38),(73,38),(100,82),(127,38),(153,38),(113,99),
               (154,162),(129,162),(100,115),(71,162),(46,162),(87,99)]],
        "Y": [[(48,36),(74,36),(100,84),(127,36),(152,36),(111,108),
               (111,165),(89,165),(89,108)]],
    }
    if letter == "B":
        def contour(start, *runs):
            points = [start]
            for end in runs:
                if len(end) == 2:
                    points.append(end)
                    continue
                x, y = points[-1]
                a, b, c, d, e, f = end
                for k in range(1, curve + 1):
                    t, u = k/curve, 1-k/curve
                    points.append((u**3*x + 3*u*u*t*a + 3*u*t*t*c + t**3*e,
                                   u**3*y + 3*u*u*t*b + 3*u*t*t*d + t**3*f))
            return points
        outlines["B"] = [
            contour((59,37), (99,37), (143,37,148,80,124,96), (154,106,149,163,104,163), (59,163)),
            contour((80,56), (100,56), (125,56,125,88,100,88), (80,88)),
            contour((80,106), (102,106), (132,106,132,143,102,143), (80,143)),
        ]
    return outlines[letter]


def xbox_inlay(letter, cx, cy, radius, center_z, sphere, curve=16):
    # A molded insert follows the dome, including the walls around both counters of B.
    paths = [[(round((x-100)*.01, 7), round((100-y)*.01, 7)) for x,y in path]
             for path in glyph_paths(letter, curve)]
    edges = [(a,b) for pts in paths for a,b in zip(pts,pts[1:]+pts[:1]) if a[1] != b[1]]
    levels = sorted({y for pts in paths for _,y in pts} | {k/20 for k in range(-12,13)})

    def x_at(edge, y):
        (x0,y0),(x1,y1) = edge
        return round(x0+(x1-x0)*(y-y0)/(y1-y0), 7)

    # Every span on a row uses the same breakpoints, including where a counter opens.
    rows = {y: sorted({x_at(e,y) for e in edges if min(e[0][1],e[1][1]) <= y <= max(e[0][1],e[1][1])}
                      | {k/20 for k in range(-12,13)}) for y in levels}
    positions, normals, shades, indices = [], [], [], []
    def vertex(x, y, lift, nx=0., ny=0., nz=1., shade=1.):
        sx, sy = x*radius, y*radius
        sz = math.sqrt(sphere*sphere-sx*sx-sy*sy)
        positions.append((cx+sx, cy+sy, center_z+sz+lift*radius))
        normal = (nx+nz*sx/sz, ny+nz*sy/sz, nz)
        norm = math.hypot(*normal)
        normals.append(tuple(v/norm for v in normal))
        shades.append((shade,)*3)
        return len(positions)-1

    top = {}
    def span(y,left,right):
        result = []
        for x in rows[y]:
            if left <= x <= right:
                if (x,y) not in top:
                    top[x,y] = vertex(x,y,.043)
                result.append(top[x,y])
        return result

    for lo,hi in zip(levels,levels[1:]):
        mid = (lo+hi)/2
        active = sorted((e for e in edges if min(e[0][1],e[1][1]) < mid < max(e[0][1],e[1][1])),
                        key=lambda e:x_at(e,mid))
        for left,right in zip(active[::2],active[1::2]):
            lower = span(lo,x_at(left,lo),x_at(right,lo))
            upper = span(hi,x_at(left,hi),x_at(right,hi))
            i = j = 0
            while i+1 < len(lower) or j+1 < len(upper):
                if j+1 == len(upper) or (i+1 < len(lower) and positions[lower[i+1]][0] <= positions[upper[j+1]][0]):
                    indices.extend((lower[i],lower[i+1],upper[j]))
                    i += 1
                else:
                    indices.extend((lower[i],upper[j+1],upper[j]))
                    j += 1

    # Use the actual boundary of the tessellated top for each beveled wall.
    boundary = set()
    for a,b,c in zip(*[iter(indices)]*3):
        for i,j in ((a,b),(b,c),(c,a)):
            if (j,i) in boundary:
                boundary.remove((j,i))
            else:
                boundary.add((i,j))
    following = dict(sorted(boundary))
    xy = list(top)
    while following:
        start = next(iter(following))
        loop = [start]
        while (nxt := following.pop(loop[-1])) != start:
            loop.append(nxt)
        pts = [xy[k] for k in loop]
        sides = []
        for (x,y),(u,v) in zip(pts,pts[1:]+pts[:1]):
            length = math.hypot(u-x, v-y)
            sides.append(((v-y)/length, (x-u)/length))
        # A dark seat and progressively brighter colored bevel match the molded letter edge.
        prev = loop
        for out,lift,tilt,shade in ((.006,.041,32,.93),(.011,.036,59,.79),(.013,.027,85,.56),
                                    (.013,.010,90,.24),(.020,.007,45,.028),(.023,-.002,75,.018)):
            angle = math.radians(tilt)
            ring = []
            for j,(x,y) in enumerate(pts):
                a,b = sides[j-1],sides[j]
                dx,dy = a[0]+b[0],a[1]+b[1]
                miter = 1+a[0]*b[0]+a[1]*b[1]
                scale = math.sin(angle)/math.hypot(dx,dy)
                ring.append(vertex(x+out*dx/miter,y+out*dy/miter,lift,dx*scale,dy*scale,math.cos(angle),shade))
            for j in range(len(ring)):
                k = (j+1)%len(ring)
                indices.extend((prev[j],ring[j],ring[k],prev[j],ring[k],prev[k]))
            prev = ring
    return positions,normals,None,indices,shades


def subdivide_shell(native, levels=3, planar_label=False, close=True):
    # Subdivide the welded control mesh; keep independent UVs on either side of every native seam.
    pos, _, uv, indices = native
    bounds = [(min(axis), max(axis)) for axis in zip(*pos)]
    faces = list(zip(*[iter(indices)]*3))
    for _ in range(levels):
        neighbors, opposite = defaultdict(set), defaultdict(list)
        for a, b, c in faces:
            for i, j, k in ((a,b,c), (b,c,a), (c,a,b)):
                p, q = pos[i], pos[j]
                neighbors[p].add(q)
                neighbors[q].add(p)
                opposite[tuple(sorted((p,q)))].append(pos[k])
        boundary = defaultdict(list)
        edge_pos = {}
        for (p,q), across in opposite.items():
            if len(across) == 1:
                boundary[p].append(q)
                boundary[q].append(p)
                edge_pos[p,q] = tuple((a+b)/2 for a,b in zip(p,q))
            else:
                r,s = across
                edge_pos[p,q] = tuple((3*(a+b)+c+d)/8 for a,b,c,d in zip(p,q,r,s))
        vertex_pos = {}
        for p, near in neighbors.items():
            if p in boundary:
                a,b = boundary[p]
                vertex_pos[p] = tuple((6*c+i+j)/8 for c,i,j in zip(p,a,b))
            else:
                n = len(near)
                beta = (5/8 - (3/8 + math.cos(math.tau/n)/4)**2)/n
                vertex_pos[p] = tuple((1-n*beta)*p[k] + beta*sum(q[k] for q in near) for k in range(3))
        new_pos, new_uv, new_faces = [vertex_pos[p] for p in pos], list(uv), []
        mids = {}
        def split(i, j):
            edge = tuple(sorted((i,j)))
            if edge not in mids:
                mids[edge] = len(new_pos)
                new_pos.append(edge_pos[tuple(sorted((pos[i],pos[j])))])
                new_uv.append(tuple((a+b)/2 for a,b in zip(uv[i],uv[j])))
            return mids[edge]
        for a,b,c in faces:
            ab,bc,ca = split(a,b),split(b,c),split(c,a)
            new_faces.extend(((a,ab,ca),(ab,b,bc),(ca,bc,c),(ab,bc,ca)))
        pos, uv, faces = new_pos, new_uv, new_faces
    limits = [(min(axis), max(axis)) for axis in zip(*pos)]
    pos = [tuple(lo+(v-a)*(hi-lo)/(b-a) for v,(a,b),(lo,hi) in zip(p,limits,bounds)) for p in pos]
    sums = defaultdict(lambda: [0., 0., 0.])
    boundary = set()
    for a,b,c in faces:
        for p,q in ((pos[a],pos[b]),(pos[b],pos[c]),(pos[c],pos[a])):
            if (q,p) in boundary:
                boundary.remove((q,p))
            else:
                boundary.add((p,q))
        u = tuple(j-i for i,j in zip(pos[a],pos[b]))
        v = tuple(j-i for i,j in zip(pos[a],pos[c]))
        cross = (u[1]*v[2]-u[2]*v[1], u[2]*v[0]-u[0]*v[2], u[0]*v[1]-u[1]*v[0])
        for i in (a,b,c):
            for k in range(3):
                sums[pos[i]][k] += cross[k]
    normals = [tuple(v/math.hypot(*sums[p]) for v in sums[p]) for p in pos]
    if planar_label:
        (left,right),(bottom,top),_ = bounds
        uv = [((x-left)/(right-left),(top-y)/(top-bottom)) for x,y,_ in pos]
    # The HUD omits the hidden back. Close the mounting opening for inspection from any angle.
    boundary = boundary if close else ()
    center = tuple(sum(a[k] for a,_ in boundary)/max(1, len(boundary)) for k in range(3))
    for a,b in sorted(boundary):
        u,v = (tuple(x-y for x,y in zip(p,center)) for p in (b,a))
        cross = (u[1]*v[2]-u[2]*v[1],u[2]*v[0]-u[0]*v[2],u[0]*v[1]-u[1]*v[0])
        normal = tuple(x/math.hypot(*cross) for x in cross)
        first = len(pos)
        pos.extend((center,b,a))
        uv.extend([(0,0)]*3)
        normals.extend([normal]*3)
        faces.append((first,first+1,first+2))
    return pos, normals, uv, [i for face in faces for i in face]
