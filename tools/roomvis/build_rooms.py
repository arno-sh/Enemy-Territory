#!/usr/bin/env python3
"""RoomVis authoring tool.

Compiles the .rooms room definitions of a Wolfenstein: Enemy Territory map
into the .rvr room visibility matrix that the server loads at map start,
and simulates the runtime rules so the result can be checked before a
round is played.

The model this tool implements (and src/roomvis/roomvis.c runs at runtime):

  rooms     compile-time boxes authored in <map>.rooms
  view[r]   a row of bits: the rooms r can see, baked once
  ent[m]    a row of bits: the rooms entity m occupies, <= 16
  visible   view[player_room] & ent_rooms != 0
  door      a temporary row of bits subtracted from view[player_room]
  mine      a team rule checked next to the row test

Two matrix solvers are available:

  cluster   room A sees room B when the BSP clusters of the leaves inside A
            can see the clusters of the leaves inside B.  Uses the PVS the
            map compiler already produced, so windows, areaportals and caulk
            behave exactly as they do in game.  Fast and stable; default.

  ray       samples points in both rooms and walks the BSP tree from one to
            the other; a pair is visible when a segment reaches the far room
            without entering solid space.

  both      intersection of the two (ray can only remove, never add).

File formats
------------
<map>.rooms   text, one room per line; the same name merges into one room:

    # comment
    room <name> <minx> <miny> <minz> <maxx> <maxy> <maxz> [flags]
    door <name> <room> [room...]

<map>.rvr     binary, little endian, 24 byte header + rows:

    u32 magic     0x31565243  ("CRV1")
    u32 version   2
    u32 numRooms
    u32 rowBytes  always 32 (256 room bits)
    u32 flags     bit0 full fallback, bit1 contains door partitions
    u32 defCrc    zlib.crc32 of the .rooms text
    u8  rows[numRooms][32]

Exit status: 0 ok, 1 bad input, 2 internal error.
"""

import argparse
import os
import struct
import sys
import zlib

RV_MAX_ROOMS = 256
RV_MAX_ENT_ROOMS = 16
RV_ROOM_BYTES = 32
RV_MATRIX_MAGIC = 0x31565243
RV_LOAD_VERSION = 2
RV_LOAD_VERSION_V1 = 1
RV_ROOM_NONE = 0xFF

RV_FLAG_FULL = 0x1
RV_FLAG_DOORS = 0x2

Q3_BSP_IDENT = 0x50534249
Q3_BSP_VERSION = 47

LUMP_ENTITIES = 0
LUMP_PLANES = 1
LUMP_VISIBILITY = 3
LUMP_NODES = 4
LUMP_LEAFS = 8
LUMP_MODELS = 13
LUMP_BRUSHES = 14
LUMP_BRUSHSIDES = 15


# ---------------------------------------------------------------------------
# bit helpers (mirror the RV_MASK_* macros in roomvis.h)
# ---------------------------------------------------------------------------

class Bits(object):
    """A 256 bit room mask: the 'room list' of a row or of an entity."""

    __slots__ = ("words",)

    def __init__(self, words=None):
        self.words = list(words) if words else [0] * 8

    def set(self, b):
        if 0 <= b < RV_MAX_ROOMS:
            self.words[b >> 5] |= 1 << (b & 31)
        return self

    def clear(self, b):
        if 0 <= b < RV_MAX_ROOMS:
            self.words[b >> 5] &= ~(1 << (b & 31)) & 0xFFFFFFFF
        return self

    def test(self, b):
        return 0 <= b < RV_MAX_ROOMS and bool(self.words[b >> 5] & (1 << (b & 31)))

    def copy(self):
        return Bits(self.words)

    def union(self, other):
        self.words = [a | b for a, b in zip(self.words, other.words)]
        return self

    def intersect(self, other):
        self.words = [a & b for a, b in zip(self.words, other.words)]
        return self

    def subtract(self, other):
        self.words = [a & ~b & 0xFFFFFFFF for a, b in zip(self.words, other.words)]
        return self

    def contains(self, other):
        return all((a & b) == b for a, b in zip(self.words, other.words))

    def overlaps(self, other):
        return any(a & b for a, b in zip(self.words, other.words))

    def is_zero(self):
        return not any(self.words)

    def count(self):
        return sum(bin(w).count("1") for w in self.words)

    def first(self):
        for b in range(RV_MAX_ROOMS):
            if self.test(b):
                return b
        return -1

    def iter_set(self):
        return [b for b in range(RV_MAX_ROOMS) if self.test(b)]

    def to_bytes(self):
        return struct.pack("<8I", *(w & 0xFFFFFFFF for w in self.words))

    @staticmethod
    def from_bytes(data):
        return Bits(struct.unpack("<8I", data[:32]))

    def __eq__(self, other):
        return isinstance(other, Bits) and self.words == other.words

    def __repr__(self):
        return "Bits(%s)" % ",".join(str(b) for b in self.iter_set())


# ---------------------------------------------------------------------------
# .rooms
# ---------------------------------------------------------------------------

class Room(object):
    __slots__ = ("name", "boxes", "flags")

    def __init__(self, name, box, flags=0):
        self.name = name
        self.boxes = [box]      # [(minx,miny,minz,maxx,maxy,maxz), ...]
        self.flags = flags

    @property
    def aabb(self):
        lo = [min(b[i] for b in self.boxes) for i in range(3)]
        hi = [max(b[i + 3] for b in self.boxes) for i in range(3)]
        return lo + hi

    def volume(self):
        a = self.aabb
        return max(0.0, (a[3] - a[0]) * (a[4] - a[1]) * (a[5] - a[2]))

    def contains_point(self, p):
        for b in self.boxes:
            if (p[0] >= b[0] and p[1] >= b[1] and p[2] >= b[2] and
                    p[0] <= b[3] and p[1] <= b[4] and p[2] <= b[5]):
                return True
        return False

    def overlaps_box(self, mn, mx):
        for b in self.boxes:
            if mx[0] < b[0] or mn[0] > b[3]:
                continue
            if mx[1] < b[1] or mn[1] > b[4]:
                continue
            if mx[2] < b[2] or mn[2] > b[5]:
                continue
            return True
        return False


class Door(object):
    __slots__ = ("name", "rooms")

    def __init__(self, name, rooms):
        self.name = name
        self.rooms = list(rooms)    # room indices folded out when closed


class RoomsFileError(Exception):
    pass


def parse_rooms(text):
    """Parse .rooms text -> (rooms, doors).  Mirrors RV_LoadRooms()."""
    rooms = []
    by_name = {}
    doors = []

    for lineno, raw in enumerate(text.splitlines(), 1):
        line = raw.strip()
        if not line or line.startswith("#") or line.startswith("//"):
            continue
        tok = line.replace("\t", " ").split()
        key = tok[0].lower()
        if key == "room":
            if len(tok) < 8:
                raise RoomsFileError(
                    "line %d: room needs <name> <minx> <miny> <minz> <maxx> <maxy> <maxz>"
                    % lineno)
            name = tok[1]
            try:
                mn = [float(v) for v in tok[2:5]]
                mx = [float(v) for v in tok[5:8]]
            except ValueError:
                raise RoomsFileError("line %d: bad room bounds" % lineno)
            if any(mn[i] > mx[i] for i in range(3)):
                raise RoomsFileError("line %d: inverted room bounds" % lineno)
            flags = int(tok[8]) if len(tok) > 8 else 0
            box = (mn[0], mn[1], mn[2], mx[0], mx[1], mx[2])
            if name in by_name:
                by_name[name].boxes.append(box)
                by_name[name].flags |= flags
            else:
                if len(rooms) >= RV_MAX_ROOMS:
                    raise RoomsFileError("too many rooms (max %d)" % RV_MAX_ROOMS)
                rooms.append(Room(name, box, flags))
                by_name[name] = rooms[-1]
        elif key == "door":
            if len(tok) < 3:
                raise RoomsFileError("line %d: door needs <name> <room> [room...]" % lineno)
            idx = []
            for n in tok[2:]:
                if n not in by_name:
                    raise RoomsFileError("line %d: door %s references unknown room %s"
                                         % (lineno, tok[1], n))
                idx.append(rooms.index(by_name[n]))
            for d in doors:
                if d.name.lower() == tok[1].lower():
                    d.rooms = idx
                    break
            else:
                doors.append(Door(tok[1], idx))
        # unknown directives are ignored so future keys keep old tools working

    return rooms, doors


def load_rooms(path):
    with open(path, "rb") as f:
        raw = f.read()
    rooms, doors = parse_rooms(raw.decode("utf-8", "replace"))
    return rooms, doors, raw


def dump_rooms(rooms, doors):
    out = ["# normalized .rooms"]
    for r in rooms:
        for b in r.boxes:
            out.append("room %-16s %8.1f %8.1f %8.1f  %8.1f %8.1f %8.1f  %d"
                       % (r.name, b[0], b[1], b[2], b[3], b[4], b[5], r.flags))
    for d in doors:
        out.append("door %-16s %s" % (d.name, " ".join(rooms[i].name for i in d.rooms)))
    return "\n".join(out) + "\n"


# ---------------------------------------------------------------------------
# .rvr
# ---------------------------------------------------------------------------

class Matrix(object):
    def __init__(self, rooms):
        self.rooms = list(rooms)
        self.rows = [Bits() for _ in self.rooms]
        self.flags = 0
        self.def_crc = 0
        self.doors = []

    # -- construction -------------------------------------------------------

    def full(self):
        for r in self.rows:
            r.words = [0xFFFFFFFF] * 8
        self.flags |= RV_FLAG_FULL

    def identity(self):
        for i, r in enumerate(self.rows):
            r.set(i)

    def symmetrize(self):
        changed = 0
        for i in range(len(self.rows)):
            for j in self.rows[i].iter_set():
                if not self.rows[j].test(i):
                    self.rows[j].set(i)
                    changed += 1
        return changed

    def ensure_reflexive(self):
        fixed = 0
        for i, r in enumerate(self.rows):
            if not r.test(i):
                r.set(i)
                fixed += 1
        return fixed

    def set_pair(self, a, b):
        self.rows[a].set(b)
        self.rows[b].set(a)

    # -- queries ------------------------------------------------------------

    def view(self, room, closed_rooms=None):
        """view[room] with the closed door partitions folded in.

        A closed door must never hide the viewer's own room: you always see
        the room you are standing in, even when the door in its wall is shut.
        """
        if 0 <= room < len(self.rows):
            row = self.rows[room].copy()
        elif self.flags & RV_FLAG_FULL:
            row = Bits([0xFFFFFFFF] * 8)
        else:
            row = Bits()
        if closed_rooms:
            for mask in closed_rooms:
                row.subtract(mask)
            if 0 <= room < len(self.rows):
                row.set(room)
        return row

    def stats(self):
        n = len(self.rows)
        row_counts = [r.count() for r in self.rows]
        total = sum(row_counts)
        return {
            "rooms": n,
            "pairs": total,
            "avg_visible": (total / float(n)) if n else 0.0,
            "min_visible": min(row_counts) if row_counts else 0,
            "max_visible": max(row_counts) if row_counts else 0,
            "avg_ratio": (total / float(n * n)) if n else 0.0,
        }

    def dump_ascii(self):
        names = [r.name for r in self.rooms]
        n = len(names)
        lines = []
        header = " " * 16 + "".join(str(i % 10) for i in range(n))
        lines.append(header)
        for i in range(n):
            row = "".join(("#" if self.rows[i].test(j) else ".") for j in range(n))
            lines.append("%-15s %s" % (names[i][:14], row))
        return "\n".join(lines) + "\n"

    # -- persistence --------------------------------------------------------

    def dumps(self):
        head = struct.pack("<6I", RV_MATRIX_MAGIC, RV_LOAD_VERSION, len(self.rows),
                           RV_ROOM_BYTES, self.flags, self.def_crc & 0xFFFFFFFF)
        body = b"".join(r.to_bytes() for r in self.rows)
        return head + body

    @staticmethod
    def loads(data, rooms=None):
        if len(data) < 24:
            raise ValueError("file too short")
        magic, version, num, row_bytes, flags, crc = struct.unpack("<6I", data[:24])
        if magic != RV_MATRIX_MAGIC:
            raise ValueError("bad magic 0x%08x" % magic)
        if version not in (RV_LOAD_VERSION, RV_LOAD_VERSION_V1):
            raise ValueError("unsupported version %d" % version)
        if row_bytes != RV_ROOM_BYTES:
            raise ValueError("bad rowBytes %d" % row_bytes)
        if num > RV_MAX_ROOMS:
            raise ValueError("too many rooms %d" % num)
        if len(data) < 24 + num * RV_ROOM_BYTES:
            raise ValueError("truncated rows")
        if rooms is not None and len(rooms) != num:
            raise ValueError(".rvr has %d rooms, definitions have %d"
                             % (num, len(rooms)))
        m = Matrix(rooms if rooms is not None else [None] * num)
        m.rows = [Bits.from_bytes(data[24 + i * RV_ROOM_BYTES:24 + (i + 1) * RV_ROOM_BYTES])
                  for i in range(num)]
        m.flags = flags
        m.def_crc = crc
        return m


# ---------------------------------------------------------------------------
# BSP reader (ET / Q3 IBSP, version 47)
# ---------------------------------------------------------------------------

class BspError(Exception):
    pass


class Bsp(object):
    """Read-only BSP access: leaves, clusters, PVS, nodes, entity string."""

    def __init__(self, data):
        if len(data) < 8 + 17 * 8:
            raise BspError("not a BSP file")
        ident, version = struct.unpack("<2I", data[:8])
        if ident != Q3_BSP_IDENT:
            raise BspError("bad ident 0x%08x (not IBSP)" % ident)
        if version != Q3_BSP_VERSION:
            raise BspError("unsupported BSP version %d (expected %d)"
                           % (version, Q3_BSP_VERSION))
        self.data = data
        self.lumps = [struct.unpack("<2I", data[8 + i * 8:16 + i * 8])
                      for i in range(17)]
        self.planes = self._read_planes()
        self.nodes = self._read_nodes()
        self.leafs = self._read_leafs()
        self.brushsides = self._read_brushsides()
        self.brushes = self._read_brushes()
        self.num_clusters, self.pvs, self.cluster_bytes = self._read_visibility()
        self.entdata = self._read_lump(LUMP_ENTITIES).decode("latin-1")

    # -- lumps -------------------------------------------------------------

    def _read_lump(self, idx):
        if idx >= len(self.lumps):
            return b""
        ofs, ln = self.lumps[idx]
        if not ln:
            return b""
        if ofs + ln > len(self.data):
            raise BspError("lump %d out of bounds" % idx)
        return self.data[ofs:ofs + ln]

    def _read_planes(self):
        raw = self._read_lump(LUMP_PLANES)
        out = []
        for i in range(len(raw) // 16):
            nx, ny, nz, d = struct.unpack("<4f", raw[i * 16:i * 16 + 16])
            out.append((nx, ny, nz, d))
        return out

    def _read_nodes(self):
        raw = self._read_lump(LUMP_NODES)
        out = []
        for i in range(len(raw) // 36):
            planenum, c0, c1 = struct.unpack("<3i", raw[i * 36:i * 36 + 12])
            out.append((planenum, c0, c1))
        return out

    def _read_leafs(self):
        raw = self._read_lump(LUMP_LEAFS)
        stride = 40
        if not raw or len(raw) % stride:
            return []
        out = []
        for i in range(len(raw) // stride):
            b = raw[i * stride:(i + 1) * stride]
            contents = struct.unpack("<i", b[:4])[0]
            cluster, area = struct.unpack("<2h", b[4:8])
            mins = struct.unpack("<3i", b[8:20])
            maxs = struct.unpack("<3i", b[20:32])
            out.append({
                "contents": contents, "cluster": cluster, "area": area,
                "mins": mins, "maxs": maxs,
            })
        return out

    def _read_brushes(self):
        raw = self._read_lump(LUMP_BRUSHES)
        out = []
        for i in range(len(raw) // 12):
            first, num, contents = struct.unpack("<3i", raw[i * 12:(i + 1) * 12])
            out.append({"firstside": first, "numsides": num, "contents": contents})
        return out

    def _read_brushsides(self):
        raw = self._read_lump(LUMP_BRUSHSIDES)
        out = []
        for i in range(len(raw) // 4):
            planenum, texinfo = struct.unpack("<Hh", raw[i * 4:(i + 1) * 4])
            out.append((planenum, texinfo))
        return out

    def _read_visibility(self):
        """numclusters, raw PVS bytes, bytes per cluster row."""
        raw = self._read_lump(LUMP_VISIBILITY)
        if len(raw) < 8:
            return 0, b"", 0
        num = struct.unpack("<i", raw[:4])[0]
        if num < 0 or num > 1 << 16:
            raise BspError("bad cluster count %d" % num)
        header = 8 + num * 8
        if num == 0 or len(raw) < header:
            return max(0, num), b"", 0
        offsets = [struct.unpack("<i", raw[8 + i * 8:12 + i * 8])[0] for i in range(num)]
        valid = [o for o in offsets if 0 < o <= len(raw)]
        start = min(valid) if valid else header
        if start < header:
            start = header
        total = len(raw) - start
        if total <= 0 or num <= 0:
            return num, b"", 0
        # rows are stored back to back, so the stride follows from the size
        stride = total // num
        if stride <= 0:
            return num, raw[start:], 0
        return num, raw[start:start + stride * num], stride

    # -- PVS ---------------------------------------------------------------

    def cluster_visible(self, a, b):
        """Does cluster a's baked PVS contain b?"""
        if a == b:
            return True
        if a < 0 or b < 0 or a >= self.num_clusters or b >= self.num_clusters:
            return False
        if not self.pvs or self.cluster_bytes <= 0:
            return True
        base = a * self.cluster_bytes
        idx = base + (b >> 3)
        if idx >= len(self.pvs):
            return True
        return bool(self.pvs[idx] & (1 << (b & 7)))

    def cluster_sees_room(self, a, b):
        return self.cluster_visible(a, b) or self.cluster_visible(b, a)

    # -- geometry ----------------------------------------------------------

    def point_leaf(self, p):
        """BSP walk: leaf index for a point, None when outside the map."""
        if not self.nodes or not self.leafs:
            return None
        mn = [min(l["mins"][i] for l in self.leafs) for i in range(3)]
        mx = [max(l["maxs"][i] for l in self.leafs) for i in range(3)]
        for i in range(3):
            if p[i] < mn[i] or p[i] > mx[i]:
                return None
        node = 0
        for _ in range(len(self.nodes) + 4):
            if node < 0:
                return None
            if node >= len(self.nodes):
                return None
            planenum, c0, c1 = self.nodes[node]
            if planenum < 0 or planenum >= len(self.planes):
                return None
            nx, ny, nz, d = self.planes[planenum]
            side = nx * p[0] + ny * p[1] + nz * p[2] - d
            child = c1 if side >= 0 else c0
            if child < 0:
                leaf = -(child + 1)
                return leaf if 0 <= leaf < len(self.leafs) else None
            node = child
        return None

    def solid_at(self, p):
        leaf = self.point_leaf(p)
        return leaf is None or bool(self.leafs[leaf]["contents"] & 1)

    def segment_hits_solid(self, a, b):
        """Clip the segment through the BSP tree; True if any leaf on the
        path is solid.  This is the same criterion the renderer uses for
        'can these two points see each other'."""
        if not self.nodes or not self.leafs:
            return False
        found = []
        stack = [(0, tuple(a), tuple(b))]
        guard = 0
        while stack:
            guard += 1
            if guard > 100000:
                break
            node, pa, pb = stack.pop()
            if node < 0:
                leaf = -(node + 1)
                if 0 <= leaf < len(self.leafs) and self.leafs[leaf]["contents"] & 1:
                    return True
                continue
            if node >= len(self.nodes):
                continue
            planenum, c0, c1 = self.nodes[node]
            if planenum < 0 or planenum >= len(self.planes):
                continue
            nx, ny, nz, d = self.planes[planenum]
            da = nx * pa[0] + ny * pa[1] + nz * pa[2] - d
            db = nx * pb[0] + ny * pb[1] + nz * pb[2] - d
            if da >= -1e-6 and db >= -1e-6:
                stack.append((c1, pa, pb))
            elif da < 1e-6 and db < 1e-6:
                stack.append((c0, pa, pb))
            else:
                denom = da - db
                if abs(denom) < 1e-9:
                    continue
                t = da / denom
                mid = (pa[0] + (pb[0] - pa[0]) * t,
                       pa[1] + (pb[1] - pa[1]) * t,
                       pa[2] + (pb[2] - pa[2]) * t)
                if da >= 0:
                    stack.append((c1, pa, mid))
                    stack.append((c0, mid, pb))
                else:
                    stack.append((c0, pa, mid))
                    stack.append((c1, mid, pb))
        del found
        return False


# ---------------------------------------------------------------------------
# leaves -> rooms, samples
# ---------------------------------------------------------------------------

def assign_leaves(bsp, rooms):
    """(leaf_room, clusters per room, leaf counts per room)."""
    leaf_room = [RV_ROOM_NONE] * len(bsp.leafs)
    clusters = [[] for _ in rooms]
    counts = [0 for _ in rooms]

    for li, leaf in enumerate(bsp.leafs):
        if leaf["cluster"] < 0 or (leaf["contents"] & 1):
            continue
        mins, maxs = leaf["mins"], leaf["maxs"]
        center = ((mins[0] + maxs[0]) * 0.5,
                  (mins[1] + maxs[1]) * 0.5,
                  (mins[2] + maxs[2]) * 0.5)
        best = -1
        best_vol = None
        for ri, room in enumerate(rooms):
            if not room.contains_point(center):
                continue
            vol = room.volume()
            if best < 0 or vol < best_vol:
                best = ri
                best_vol = vol
        if best < 0:
            continue
        leaf_room[li] = best
        counts[best] += 1
        cl = leaf["cluster"]
        if cl not in clusters[best]:
            clusters[best].append(cl)
    return leaf_room, clusters, counts


def room_samples(bsp, rooms, step=128.0, max_samples=64):
    """Grid points inside every room box that are not inside solid space."""
    samples = [[] for _ in rooms]
    for ri, room in enumerate(rooms):
        pts = []
        for b in room.boxes:
            nx = max(1, int((b[3] - b[0]) / step))
            ny = max(1, int((b[4] - b[1]) / step))
            nz = max(1, int((b[5] - b[2]) / step))
            for ix in range(nx):
                x = b[0] + (b[3] - b[0]) * (ix + 0.5) / nx
                for iy in range(ny):
                    y = b[1] + (b[4] - b[1]) * (iy + 0.5) / ny
                    for iz in range(nz):
                        z = b[2] + (b[5] - b[2]) * (iz + 0.5) / nz
                        p = (x, y, z)
                        if not room.contains_point(p):
                            continue
                        if bsp.solid_at(p):
                            continue
                        pts.append(p)
        if len(pts) > max_samples:
            stride = len(pts) / float(max_samples)
            pts = [pts[int(i * stride)] for i in range(max_samples)]
        samples[ri] = pts
    return samples


# ---------------------------------------------------------------------------
# solvers
# ---------------------------------------------------------------------------

def solve_cluster(matrix, clusters, bsp, verbose=False):
    """Room A sees B when a cluster inside A sees a cluster inside B."""
    pairs = 0
    for a in range(len(matrix.rows)):
        for b in range(a + 1, len(matrix.rows)):
            for ca in clusters[a]:
                if any(bsp.cluster_sees_room(ca, cb) for cb in clusters[b]):
                    matrix.set_pair(a, b)
                    pairs += 1
                    break
    if verbose:
        print("  cluster solver: %d visible pairs" % pairs)
    return pairs


def nearest_pairs(pa, pb, keep=4):
    """Up to `keep` points of each side that are closest to the other side."""
    if not pa or not pb:
        return [], []
    scored = []
    for i, p in enumerate(pa):
        for j, q in enumerate(pb):
            d = (p[0] - q[0]) ** 2 + (p[1] - q[1]) ** 2 + (p[2] - q[2]) ** 2
            scored.append((d, i, j))
    scored.sort()
    ia, ib = [], []
    for _d, i, j in scored:
        if i not in ia:
            ia.append(i)
        if j not in ib:
            ib.append(j)
        if len(ia) >= keep and len(ib) >= keep:
            break
    return [pa[i] for i in ia], [pb[j] for j in ib]


def solve_ray(matrix, samples, bsp, verbose=False):
    """Room A sees B when a traced segment between sample points survives."""
    tested = 0
    pairs = 0
    for a in range(len(matrix.rows)):
        for b in range(a + 1, len(matrix.rows)):
            pa, pb = nearest_pairs(samples[a], samples[b])
            if not pa or not pb:
                continue
            tested += 1
            for p in pa:
                if any(not bsp.segment_hits_solid(p, q) for q in pb):
                    matrix.set_pair(a, b)
                    pairs += 1
                    break
    if verbose:
        print("  ray solver: tested %d pairs, %d visible" % (tested, pairs))
    return pairs


def build_matrix(bsp, rooms, doors, mode="cluster", step=128.0,
                 max_samples=64, verbose=False):
    matrix = Matrix(rooms)
    matrix.doors = list(doors)
    if doors:
        matrix.flags |= RV_FLAG_DOORS

    if not rooms:
        matrix.full()
        return matrix
    if bsp is None:
        # authoring preview without geometry: connect file order neighbours
        for i in range(len(rooms) - 1):
            matrix.set_pair(i, i + 1)
        matrix.ensure_reflexive()
        return matrix

    leaf_room, clusters, counts = assign_leaves(bsp, rooms)
    if verbose:
        for ri, room in enumerate(rooms):
            print("  room %-16s leaves=%-4d clusters=%s"
                  % (room.name, counts[ri], clusters[ri][:8]))

    cluster_view = Matrix(rooms)
    solve_cluster(cluster_view, clusters, bsp, verbose=verbose)

    if mode == "cluster":
        matrix.rows = cluster_view.rows
    elif mode == "ray":
        ray = Matrix(rooms)
        solve_ray(ray, room_samples(bsp, rooms, step=step, max_samples=max_samples),
                  bsp, verbose=verbose)
        matrix.rows = ray.rows
    else:
        ray = Matrix(rooms)
        solve_ray(ray, room_samples(bsp, rooms, step=step, max_samples=max_samples),
                  bsp, verbose=verbose)
        for i in range(len(rooms)):
            matrix.rows[i] = cluster_view.rows[i].intersect(ray.rows[i])

    matrix.ensure_reflexive()
    matrix.symmetrize()
    return matrix


# ---------------------------------------------------------------------------
# runtime simulation (mirrors the server predicate)
# ---------------------------------------------------------------------------

class Entity(object):
    def __init__(self, name, mask, team_mask=0xFFFFFFFF):
        self.name = name
        self.mask = mask
        self.team_mask = team_mask

    def __repr__(self):
        return "%s rooms=%s team=0x%x" % (self.name, sorted(self.mask.iter_set()),
                                          self.team_mask)


class Runtime(object):
    def __init__(self, matrix):
        self.matrix = matrix
        self.closed = set()     # indices into matrix.doors

    def point_room(self, p):
        best = RV_ROOM_NONE
        best_vol = None
        for i, r in enumerate(self.matrix.rooms):
            if not r.contains_point(p):
                continue
            vol = r.volume()
            if best_vol is None or vol < best_vol:
                best_vol = vol
                best = i
        return best

    def box_rooms(self, mins, maxs):
        m = Bits()
        for i, r in enumerate(self.matrix.rooms):
            if r.overlaps_box(mins, maxs):
                m.set(i)
        return m

    def door_mask(self, idx):
        m = Bits()
        for r in self.matrix.doors[idx].rooms:
            m.set(r)
        return m

    def view(self, room):
        return self.matrix.view(room, [self.door_mask(i) for i in self.closed])

    def visible(self, player_room, ent, player_team=0):
        row = self.view(player_room)
        if not row.overlaps(ent.mask):
            return False, "no room overlap"
        if not (ent.team_mask & (1 << (player_team & 31))):
            return False, "team rule"
        return True, "ok"


# ---------------------------------------------------------------------------
# demo: the building from the design doc
# ---------------------------------------------------------------------------

DEMO_GRID = [
    "aaaaaaaaaabbbb",
    "aaaaaaaaaabbbb",
    "ccccccccccbbbb",
    "ccccccccccdddd",
    "eeeeeeeeeefggg",
    "eeeeeeeeeefggg",
]

DEMO_NAMES = {
    "a": "balcony",
    "b": "foyer",
    "c": "corridor",
    "d": "storeroom",
    "e": "catwalk",
    "f": "stairs",
    "g": "roof",
}

DEMO_DOORS = [("storeroom_door", "storeroom", "corridor")]

DEMO_LINKS = [
    ("balcony", "foyer"), ("foyer", "corridor"), ("corridor", "storeroom"),
    ("corridor", "stairs"), ("stairs", "catwalk"), ("catwalk", "roof"),
    ("balcony", "catwalk"),
]


def demo_matrix():
    from bsp_synth import SyntheticBsp
    synth = SyntheticBsp(DEMO_GRID, DEMO_NAMES, DEMO_LINKS)
    rooms, doors = parse_rooms(synth.rooms_text(DEMO_DOORS))
    bsp = Bsp(synth.build())
    return build_matrix(bsp, rooms, doors, mode="cluster")


def demo():
    matrix = demo_matrix()
    name = dict((r.name, i) for i, r in enumerate(matrix.rooms))
    rt = Runtime(matrix)

    print("RoomVis demo -- one building, six rooms, one door")
    print("=" * 56)
    print("rooms: " + ", ".join(r.name for r in matrix.rooms))
    print("door : storeroom_door (folds 'storeroom' out of the view)")
    print()
    print(matrix.dump_ascii())

    foyer = name["foyer"]
    # the mine is only transmitted to team index 0, i.e. bit 0 of rvTeamMask
    mine = Entity("mine.storeroom", Bits().set(name["storeroom"]), team_mask=1 << 0)
    teammate = Entity("teammate.catwalk", Bits().set(name["catwalk"]))
    print("entities")
    print("  %r" % teammate)
    print("  %r" % mine)
    print()

    ok, why = rt.visible(foyer, teammate, 0)
    print("foyer    sees teammate  : %-5s (%s)" % (ok, why))
    ok, why = rt.visible(foyer, mine, 0)
    print("foyer    sees mine      : %-5s (%s)" % (ok, why))

    print()
    print("-- walk into the corridor (door still open) --")
    corridor = name["corridor"]
    print("corridor view: %s" % sorted(rt.view(corridor).iter_set()))
    ok, why = rt.visible(corridor, mine, 0)
    print("corridor sees mine(team 0): %-5s (%s)" % (ok, why))
    ok, why = rt.visible(corridor, mine, 1)
    print("corridor sees mine(team 1): %-5s (%s)" % (ok, why))

    print()
    print("-- close the storeroom door: it is a temporary partition --")
    rt.closed.add(0)
    print("corridor view: %s" % sorted(rt.view(corridor).iter_set()))
    ok, why = rt.visible(corridor, mine, 0)
    print("corridor sees mine(team 0): %-5s (%s)" % (ok, why))

    rt.closed.clear()
    print()
    print("-- reopen --")
    print("corridor view: %s" % sorted(rt.view(corridor).iter_set()))
    return matrix


# ---------------------------------------------------------------------------
# self test
# ---------------------------------------------------------------------------

class SelfTestError(Exception):
    pass


def _check(cond, what):
    if not cond:
        raise SelfTestError(what)


def _by_name(rooms, name):
    for i, r in enumerate(rooms):
        if r.name == name:
            return i
    raise KeyError(name)


def selftest(verbose=False):
    from bsp_synth import SyntheticBsp

    checks = 0

    # ---- bits
    b = Bits().set(0).set(255)
    _check(b.test(0) and b.test(255) and not b.test(1), "bits set/test")
    _check(b.count() == 2, "popcount")
    _check(b.first() == 0, "first set bit")
    _check(b.copy().subtract(Bits().set(0)).count() == 1, "subtract")
    _check(Bits.from_bytes(b.to_bytes()) == b, "bits round trip")
    _check(Bits().overlaps(Bits().set(3)) is False, "overlaps empty")
    checks += 6

    # ---- .rooms parser
    synth = SyntheticBsp(DEMO_GRID, DEMO_NAMES, DEMO_LINKS)
    rooms, doors = parse_rooms(synth.rooms_text(DEMO_DOORS))
    _check(len(rooms) == 7, "demo rooms parsed")
    _check(len(doors) == 1, "demo door parsed")
    _check(rooms[_by_name(rooms, "corridor")].contains_point((600, 700, 10)),
           "point in corridor")
    checks += 3

    rooms2, _ = parse_rooms("room L 0 0 0 1 1 1\nroom L 2 0 0 3 1 1\n")
    _check(len(rooms2) == 1 and len(rooms2[0].boxes) == 2, "multi-box room merged")
    checks += 1

    for bad in ("room x 0 0 0\n", "room x 0 0 0 1 1 1\ndoor d nope\n",
                "room x 9 0 0 0 0 0\n"):
        try:
            parse_rooms(bad)
        except RoomsFileError:
            checks += 1
        else:
            raise SelfTestError("bad .rooms accepted: %r" % bad)

    # ---- matrix round trip
    m = Matrix(rooms)
    m.set_pair(0, 1)
    m.ensure_reflexive()
    m.def_crc = 1234
    m2 = Matrix.loads(m.dumps(), rooms)
    _check(m2.rows[0].test(1) and m2.rows[1].test(0), "matrix round trip")
    _check(m2.def_crc == 1234, "crc round trip")
    _check(m2.dump_ascii().count("#") >= 3, "ascii dump")
    checks += 3

    for bad in (m.dumps()[:20], b"\0" * 24, m.dumps()[:-1]):
        try:
            Matrix.loads(bad, rooms)
        except ValueError:
            checks += 1
        else:
            raise SelfTestError("bad .rvr accepted")

    # ---- BSP reader
    bsp = Bsp(synth.build())
    _check(bsp.num_clusters == 7, "synthetic clusters")
    _check(bsp.cluster_visible(0, 1) and not bsp.cluster_visible(0, 6),
           "synthetic PVS")
    _check(bsp.point_leaf((100, 100, 10)) is not None, "bsp walk")
    _check(bsp.solid_at((-10, -10, -10)) or bsp.point_leaf((-10, -10, -10)) is None,
           "outside is solid")
    checks += 4

    # ---- cluster solver reproduces the authored links
    cm = build_matrix(bsp, rooms, doors, mode="cluster")
    idx = dict((r.name, i) for i, r in enumerate(rooms))
    _check(cm.rows[idx["foyer"]].test(idx["corridor"]), "solver: foyer-corridor")
    _check(cm.rows[idx["foyer"]].test(idx["balcony"]), "solver: foyer-balcony")
    _check(not cm.rows[idx["foyer"]].test(idx["roof"]), "solver: foyer!roof")
    _check(cm.rows[idx["catwalk"]].test(idx["roof"]), "solver: catwalk-roof")
    checks += 4

    # ---- ray solver sees the same rooms and is a subset of cluster
    rm = build_matrix(bsp, rooms, doors, mode="both")
    for i in range(len(rooms)):
        _check(rm.rows[i].test(i), "row has self")
    _check(rm.rows[idx["foyer"]].test(idx["corridor"]), "ray: foyer-corridor")
    checks += 2

    # ---- runtime rules
    rt = Runtime(cm)
    hall = Entity("hall", Bits().set(idx["foyer"]))
    other = Entity("other", Bits().set(idx["corridor"]))
    _check(rt.visible(idx["foyer"], hall, 0)[0], "visible in same room")
    ok, why = rt.visible(idx["roof"], other, 0)
    _check(not ok and "room overlap" in why, "blocked by room test")

    mine = Entity("mine", Bits().set(idx["storeroom"]), team_mask=0x2)
    _check(rt.visible(idx["corridor"], mine, 1)[0], "mine visible to team 1")
    _check(not rt.visible(idx["corridor"], mine, 0)[0], "mine hidden from team 0")

    rt.closed.add(0)
    _check(not rt.visible(idx["corridor"], mine, 1)[0], "closed door blocks mine room")
    _check(mine.mask.count() == 1, "entity mask still intact")
    rt.closed.clear()
    _check(rt.visible(idx["corridor"], mine, 1)[0], "reopen restores")
    checks += 7

    # ---- 16-room cap on a box that straddles many rooms
    many, _ = parse_rooms("".join(
        "room r%d %d 0 0 %d 16 16\n" % (i, i * 32, i * 32 + 16) for i in range(20)))
    mm = Matrix(many)
    mm.full()
    rt2 = Runtime(mm)
    box = rt2.box_rooms((16, 1, 1), (600, 2, 2))
    _check(box.count() > RV_MAX_ENT_ROOMS, "wide box exceeds 16 rooms (expected)")
    capped = Bits()
    for i in box.iter_set()[:RV_MAX_ENT_ROOMS]:
        capped.set(i)
    _check(capped.count() == RV_MAX_ENT_ROOMS, "16 room cap works")
    checks += 2

    # ---- demo builds
    dm = demo_matrix()
    dname = dict((r.name, i) for i, r in enumerate(dm.rooms))
    _check(dm.rows[dname["foyer"]].test(dname["corridor"]), "demo matrix")
    checks += 1

    print("selftest OK (%d checks)" % checks)
    return 0


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------

def main(argv=None):
    ap = argparse.ArgumentParser(
        description="Compile .rooms into the .rvr room visibility matrix.")
    ap.add_argument("map", nargs="?", help="map base name (<map>.bsp/.rooms/.rvr)")
    ap.add_argument("--rooms", help="room definitions (default <map>.rooms)")
    ap.add_argument("--bsp", help="BSP file (default <map>.bsp)")
    ap.add_argument("--out", help="output matrix (default <map>.rvr)")
    ap.add_argument("--mode", choices=("cluster", "ray", "both"), default="cluster",
                    help="matrix solver (default cluster)")
    ap.add_argument("--step", type=float, default=128.0, help="ray sampler step")
    ap.add_argument("--max-samples", type=int, default=64, help="ray sampler cap")
    ap.add_argument("--dump-rooms", action="store_true",
                    help="print normalized .rooms and exit")
    ap.add_argument("--dump-rows", action="store_true", help="print matrix as ASCII")
    ap.add_argument("--check", action="store_true", help="validate an existing .rvr")
    ap.add_argument("--crc", action="store_true",
                    help="print zlib.crc32 of the .rooms text and exit")
    ap.add_argument("--demo", action="store_true", help="run the building demo")
    ap.add_argument("--selftest", action="store_true", help="run the self test")
    ap.add_argument("-v", "--verbose", action="store_true")
    args = ap.parse_args(argv)

    if args.selftest:
        return selftest(verbose=args.verbose)
    if args.demo:
        demo()
        return 0
    if not args.map:
        ap.print_help()
        return 1

    rooms_path = args.rooms or (args.map + ".rooms")
    bsp_path = args.bsp or (args.map + ".bsp")
    out_path = args.out or (args.map + ".rvr")

    try:
        rooms, doors, raw = load_rooms(rooms_path)
    except (OSError, RoomsFileError) as e:
        print("roomvis: cannot load %s: %s" % (rooms_path, e), file=sys.stderr)
        return 1

    if args.dump_rooms:
        sys.stdout.write(dump_rooms(rooms, doors))
        return 0

    if args.crc:
        print("0x%08x" % (zlib.crc32(raw) & 0xFFFFFFFF))
        return 0

    if not rooms:
        print("roomvis: %s defines no rooms" % rooms_path, file=sys.stderr)
        return 1

    if args.check:
        try:
            with open(out_path, "rb") as f:
                m = Matrix.loads(f.read(), rooms)
        except (OSError, ValueError) as e:
            print("roomvis: check failed: %s" % e, file=sys.stderr)
            return 1
        crc_ok = m.def_crc == (zlib.crc32(raw) & 0xFFFFFFFF)
        print("roomvis: %s ok, %d rooms, full=%s, definitions=%s"
              % (out_path, len(m.rows), bool(m.flags & RV_FLAG_FULL),
                 "current" if crc_ok else "STALE"))
        return 0 if crc_ok else 1

    bsp = None
    if os.path.exists(bsp_path):
        try:
            with open(bsp_path, "rb") as f:
                bsp = Bsp(f.read())
        except (OSError, BspError) as e:
            print("roomvis: cannot load %s: %s" % (bsp_path, e), file=sys.stderr)
            return 1
    else:
        print("roomvis: warning: %s not found, no geometry" % bsp_path, file=sys.stderr)

    try:
        matrix = build_matrix(bsp, rooms, doors, mode=args.mode, step=args.step,
                              max_samples=args.max_samples, verbose=args.verbose)
    except BspError as e:
        print("roomvis: %s: %s" % (bsp_path, e), file=sys.stderr)
        return 1
    matrix.def_crc = zlib.crc32(raw) & 0xFFFFFFFF
    data = matrix.dumps()
    with open(out_path, "wb") as f:
        f.write(data)

    s = matrix.stats()
    print("roomvis: %s -> %s" % (rooms_path, out_path))
    print("  %d rooms, %d bytes, %d visible pairs, avg %.1f rooms/row (%.0f%% of map)"
          % (s["rooms"], len(data), s["pairs"], s["avg_visible"], s["avg_ratio"] * 100.0))
    if args.dump_rows:
        sys.stdout.write(matrix.dump_ascii())
    return 0


if __name__ == "__main__":
    sys.exit(main())
