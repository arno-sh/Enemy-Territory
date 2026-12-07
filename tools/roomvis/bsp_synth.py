#!/usr/bin/env python3
"""Build a tiny but structurally real Q3/ET BSP for RoomVis tests.

The BSP produced here contains:

  - one leaf per grid cell, each leaf tagged with its own cluster
  - a real node tree built from axis aligned split planes
  - one axis aligned brush per wall segment (so tree walks and brush tests
    have something to hit)
  - a visibility lump whose PVS is "cell sees cell" according to the links
    the caller passes, i.e. exactly the thing the map compiler would bake

It is not a playable map.  It exists so the room visibility tool and the
runtime simulator can be tested end to end without shipping game data.

Grid format: rows of strings, one character per cell:

    col 0..(W-1), row 0..(H-1)
    '#'  solid cell (no room)
    '.'  empty cell allocated to the room whose box covers it
    letter/other -> room name, see `names` argument

Every cell is CELL units wide and deep, 256 units tall, lying at z=0.
"""

import struct

Q3_BSP_IDENT = 0x50534249
Q3_BSP_VERSION = 47
HEADER_LUMPS = 19

CONTENTS_SOLID = 1

CELL = 256.0

LUMP_ENTITIES = 0
LUMP_PLANES = 1
LUMP_VISIBILITY = 3
LUMP_NODES = 4
LUMP_LEAFS = 8
LUMP_LEAFBRUSHES = 10
LUMP_MODELS = 13
LUMP_BRUSHES = 14
LUMP_BRUSHSIDES = 15


def _node(planenum, c0, c1):
    """ET dnode_t, 36 bytes: 3 ints, 10 shorts, 2 ushorts."""
    return struct.pack("<3i10h2H", planenum, c0, c1,
                       0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0)


def _leaf(contents, cluster, area, mins, maxs, firstbrush, numbrushes):
    """Leaf record, 40 bytes: int contents, short cluster, short area,
    int mins[3], int maxs[3], 4 ushorts."""
    assert struct.calcsize("<i2h6i4H") == 40
    return struct.pack("<i2h6i4H",
                       contents, cluster, area,
                       int(mins[0]), int(mins[1]), int(mins[2]),
                       int(maxs[0]), int(maxs[1]), int(maxs[2]),
                       0, 0, firstbrush, numbrushes)


def _plane(n, d):
    return struct.pack("<4fI", n[0], n[1], n[2], d, 0)


def _brush(firstside, numsides):
    return struct.pack("<3i", firstside, numsides, CONTENTS_SOLID)


def _side(planenum):
    return struct.pack("<Hh", planenum, 0)


class SyntheticBsp(object):
    def __init__(self, grid, names, links=None):
        """
        grid   : list of strings, one per z row
        names  : dict cell-char -> room name (room boxes are derived)
        links  : list of (room_name, room_name) PVS links
        """
        self.grid = [row.ljust(max(len(r) for r in grid)) for row in grid]
        self.names = dict(names)
        self.links = list(links or [])
        self.height = len(self.grid)
        self.width = len(self.grid[0]) if self.grid else 0
        self.planes = []
        self.nodes = []
        self.leafs = []
        self.leaf_brushes = []
        self.brushes = []
        self.brushsides = []
        self.entities = ""
        self.room_names = []
        self.cell_room = {}

        self._assign_cells()
        self._build_tree()
        self._build_entities()

    # -- cells -------------------------------------------------------------

    def _assign_cells(self):
        for j, row in enumerate(self.grid):
            for i, ch in enumerate(row):
                if ch in (" ", "\n"):
                    continue
                if ch == "#":
                    self.cell_room[(i, j)] = None
                    continue
                name = self.names.get(ch, "cell_%d_%d" % (i, j))
                if name not in self.room_names:
                    self.room_names.append(name)
                self.cell_room[(i, j)] = name

    def room_boxes(self, name):
        """One box per contiguous horizontal run of cells of this room."""
        boxes = []
        for j in range(self.height):
            i = 0
            while i < self.width:
                if self.cell_room.get((i, j)) != name:
                    i += 1
                    continue
                start = i
                while i < self.width and self.cell_room.get((i, j)) == name:
                    i += 1
                boxes.append((start * CELL, j * CELL, 0.0,
                              i * CELL, (j + 1) * CELL, CELL))
        return boxes

    def room_box(self, name):
        boxes = self.room_boxes(name)
        if not boxes:
            raise KeyError(name)
        return (min(b[0] for b in boxes), min(b[1] for b in boxes), 0.0,
                max(b[3] for b in boxes), max(b[4] for b in boxes), CELL)

    def rooms_text(self, doors=None):
        out = ["# synthetic map"]
        for name in self.room_names:
            for b in self.room_boxes(name):
                out.append("room %-8s %8.1f %8.1f %8.1f  %8.1f %8.1f %8.1f"
                           % (name, b[0], b[1], b[2], b[3], b[4], b[5]))
        for dname, a, b in (doors or []):
            out.append("door %s %s %s" % (dname, a, b))
        return "\n".join(out) + "\n"

    # -- tree --------------------------------------------------------------

    def _build_tree(self):
        # Each cells row is one leaf.  The tree splits on x until a single
        # column is left, then on y.
        self.leafs = []
        self.nodes = []
        row_roots = []
        for j in range(self.height):
            prev = None
            for i in range(self.width):
                name = self.cell_room.get((i, j))
                leaf_index = len(self.leafs)
                cluster = -1 if name is None else self.room_names.index(name)
                self.leafs.append((name, cluster, i, j))
                cur = -(leaf_index + 1)
                if prev is None:
                    prev = cur
                else:
                    # split exactly on the boundary between the two cells;
                    # the new cell is always on the front side
                    planenum = self._plane_x(i * CELL)
                    node = len(self.nodes)
                    self.nodes.append((planenum, prev, cur))
                    prev = node
            row_roots.append(prev)

        root = row_roots[0]
        for j in range(1, self.height):
            # the new row is on the front side of its boundary plane
            planenum = self._plane_y(j * CELL)
            node = len(self.nodes)
            self.nodes.append((planenum, root, row_roots[j]))
            root = node

        # a real BSP always has its root at node 0; move it there and remap
        remap = {root: 0}
        others = [i for i in range(len(self.nodes)) if i != root]
        for new_index, old_index in enumerate(others, 1):
            remap[old_index] = new_index
        if root != 0:
            old_nodes = list(self.nodes)
            self.nodes = [None] * len(old_nodes)
            self.nodes[0] = old_nodes[root]
            for new_index, old_index in enumerate(others, 1):
                self.nodes[new_index] = old_nodes[old_index]
            for i, (planenum, c0, c1) in enumerate(self.nodes):
                self.nodes[i] = (planenum,
                                 remap[c0] if c0 >= 0 else c0,
                                 remap[c1] if c1 >= 0 else c1)
        self.root = self.nodes[0]

        # walls: one long brush per distinct solid run, as aabb brushes
        self._build_wall_brushes()

    def _plane_x(self, x):
        self.planes.append(((1.0, 0.0, 0.0), x))
        return len(self.planes) - 1

    def _plane_y(self, y):
        self.planes.append(((0.0, 1.0, 0.0), y))
        return len(self.planes) - 1

    def _build_wall_brushes(self):
        # solid cells become tiny 4-sided boxes
        for (i, j), name in sorted(self.cell_room.items()):
            if name is not None:
                continue
            b = (i * CELL, j * CELL, 0.0,
                 (i + 1) * CELL, (j + 1) * CELL, CELL)
            self._add_aabb_brush(b)

    def _add_aabb_brush(self, b):
        planes = [
            ((1.0, 0.0, 0.0), b[0]), ((-1.0, 0.0, 0.0), -b[3]),
            ((0.0, 1.0, 0.0), b[1]), ((0.0, -1.0, 0.0), -b[4]),
            ((0.0, 0.0, 1.0), b[2]), ((0.0, 0.0, -1.0), -b[5]),
        ]
        firstside = len(self.brushsides)
        for n, d in planes:
            planenum = len(self.planes)
            self.planes.append((n, d))
            self.brushsides.append(_side(planenum))
        self.brushes.append((firstside, len(planes)))

    # -- entities ----------------------------------------------------------

    def _build_entities(self):
        ents = ['{"classname" "worldspawn" "message" "roomvis test"}']
        for i, name in enumerate(self.room_names):
            b = self.room_box(name)
            ents.append(
                '{"classname" "func_roominfo" "roomname" "%s" "origin" "%f %f %f"}'
                % (name, (b[0] + b[3]) * 0.5, (b[1] + b[4]) * 0.5, (b[2] + b[5]) * 0.5))
        self.entities = "\n".join(ents) + "\n"

    # -- serialization -----------------------------------------------------

    def build(self):
        lumps = [b""] * HEADER_LUMPS

        lumps[LUMP_ENTITIES] = self.entities.encode("latin-1")

        planes = b"".join(_plane(n, d) for n, d in self.planes)
        lumps[LUMP_PLANES] = planes

        lumps[LUMP_VISIBILITY] = self._visibility_lump()

        nodes = b"".join(_node(p, c0, c1) for p, c0, c1 in self.nodes)
        lumps[LUMP_NODES] = nodes

        leafs = []
        for name, cluster, i, j in self.leafs:
            contents = CONTENTS_SOLID if name is None else 0
            leafs.append(_leaf(contents, cluster, 0,
                               (i * CELL, j * CELL, 0),
                               ((i + 1) * CELL, (j + 1) * CELL, CELL),
                               0, 0))
        lumps[LUMP_LEAFS] = b"".join(leafs)

        lumps[LUMP_LEAFBRUSHES] = b""
        lumps[LUMP_BRUSHES] = b"".join(_brush(f, n) for f, n in self.brushes)
        lumps[LUMP_BRUSHSIDES] = b"".join(self.brushsides)

        # header + lumps: reserve the full header up front, then patch it
        header = bytearray(8 + HEADER_LUMPS * 8)
        struct.pack_into("<2I", header, 0, Q3_BSP_IDENT, Q3_BSP_VERSION)
        out = bytearray(header)
        for i in range(HEADER_LUMPS):
            data = lumps[i]
            if not data:
                struct.pack_into("<2I", header, 8 + i * 8, 0, 0)
                continue
            while len(out) % 4:
                out.append(0)
            struct.pack_into("<2I", header, 8 + i * 8, len(out), len(data))
            out += data
        out[0:len(header)] = header
        return bytes(out)

    def _visibility_lump(self):
        clusters = [c for (name, c, _i, _j) in self.leafs if c >= 0]
        n = (max(clusters) + 1) if clusters else 0
        names = self.room_names
        index = dict((nm, i) for i, nm in enumerate(names))
        vis = [[i == j for j in range(n)] for i in range(n)]
        for a, b in self.links:
            if a not in index or b not in index:
                continue
            ia, ib = index[a], index[b]
            if ia < n and ib < n:
                vis[ia][ib] = True
                vis[ib][ia] = True
        bytes_per = max(1, (n + 7) // 8)
        data = bytearray()
        for i in range(n):
            row = bytearray(bytes_per)
            for j in range(n):
                if vis[i][j]:
                    row[j >> 3] |= 1 << (j & 7)
            data += row
        ofs_table = b"".join(struct.pack("<2i", 8 + n * 8, 0) for _ in range(n))
        return struct.pack("<2i", n, bytes_per) + ofs_table + bytes(data)
