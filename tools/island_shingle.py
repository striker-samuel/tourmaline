"""Broken stone at the base of sea cliffs, shared at a local patch scale."""
import numpy as np
from scipy.spatial import ConvexHull

from island_skirts import footprint, terrain_y


def fracture(vertices):
    """Split a granite scan into closed convex flakes with a rough outer face."""
    points = np.unique(vertices[:, :3], axis=0).astype(float)
    points -= points.mean(axis=0)
    rng = np.random.default_rng(9073)
    # Crop shallow slices from different faces, then retain extreme points.
    # The hull closes the fracture plane. No thin cards or open scan backs.
    for angle in np.arange(8) * (np.pi / 4):
        x = points @ [np.cos(angle), 0., -np.sin(angle)]
        y = points @ [np.sin(angle), 0., np.cos(angle)]
        p = np.column_stack((x, y, -points[:, 1]))
        p = p[y >= np.quantile(y, .67)]
        dirs = np.vstack((np.eye(3), -np.eye(3), rng.normal(size=(10, 3))))
        q = p[np.unique((p @ dirs.T).argmax(axis=0))]
        yield _closed_chip(q)


def _closed_chip(points):
    hull = ConvexHull(points)
    tri = hull.simplices.copy()
    a, b, c = points[tri].transpose(1, 0, 2)
    flip = (np.cross(b-a, c-a)*hull.equations[:, :3]).sum(axis=1) < 0
    tri[flip] = tri[flip, ::-1]
    points -= points.mean(axis=0)
    points /= np.ptp(points, axis=0).max()
    # Limit the relief over the tangent plane for tall or fractured scans.
    points[:, 1] *= min(1., .30 / points[:, 1].max())
    return points, tri


def pebble(vertices):
    """Bound the scanned silhouette cost for a cluster of small shore stones."""
    # Use support points in a fixed spread of directions, not a decimated
    # planar patch. The hull stays closed from every camera angle.
    points = vertices[:, :3].astype(float)
    points -= points.mean(axis=0)
    directions = np.vstack((np.eye(3), -np.eye(3), np.random.default_rng(815).normal(size=(18, 3))))
    pts = points[np.unique((points @ directions.T).argmax(axis=0))]
    return _closed_chip(pts)


def flakes(shape, centers, size, yaw, stretch, offset):
    """Keep chip centers on the tangent plane for placement on a slope."""
    q, tri = shape
    c, s = np.cos(yaw)[:, None], np.sin(yaw)[:, None]
    x = (c*q[:, 0] + s*q[:, 2])*size[:, None]
    z = (c*q[:, 2] - s*q[:, 0])*size[:, None]
    y = q[:, 1]*(size*stretch)[:, None]
    p = np.stack((x, y, z), axis=2)
    a, b, c = p[:, tri, :].transpose(2, 0, 1, 3)
    n = np.cross(b-a, c-a)
    normals = np.zeros_like(p)
    for corner in tri.T:
        np.add.at(normals, (slice(None), corner), n)
    normals /= np.maximum(1.e-9, np.linalg.norm(normals, axis=2, keepdims=True))
    faces = tri + len(q)*np.arange(len(size))[:, None, None]
    uv = p[:, :, ::2]*.84 + offset[:, None, :]
    return ((p + centers[:, None, :]).reshape(-1, 3), normals.reshape(-1, 3),
            uv.reshape(-1, 2), faces.reshape(-1, 3))


def unwrap(positions, normals, uv, faces):
    """Split only at export. Keep the closed, indexed stone for contact tests."""
    a, b, c = positions[faces].transpose(1, 0, 2)
    plane = np.abs(np.cross(b-a, c-a)).argmax(axis=1)
    keys, remap = np.unique(faces*3 + plane[:, None], return_inverse=True)
    source, axis = np.divmod(keys, 3)
    # Retain top projection and per-chip phase. Replace the short
    # axis by height on steeper sides without changing vertex normals.
    axes = np.array([[1,2], [0,2], [0,1]])[axis]
    local = positions[source]
    phase = uv[source] - local[:, ::2]*.84
    st = np.take_along_axis(local, axes, axis=1)*.84 + phase
    return local, normals[source], st, remap.reshape(-1, 3)


def river_stones(positions, normals, uv, faces, *, dry=False):
    """Embedded stream gravel or dry scree from the same closed chips as a lake bar."""
    # The UV offset is constant over a single pebble, including its buried
    # underside. Vary the rock, never individual triangles within a rock.
    phase = uv - positions[:, ::2]*.84
    variation = .5 + .5*np.sin(phase @ [13.71, 27.1])
    fleck = np.clip((variation-.92)/.08, 0., 1.)
    colour = np.array([.21, .29, .41]) + fleck[:, None]*[.24, .20, .09]
    if dry:
        colour = np.array([.56, .55, .54]) + fleck[:, None]*[.21, .19, .13]
    crown = np.clip(.27 + 6.5*positions[:, 1], 0., 1.)
    shade = (.22+.56*variation)*(.29+.71*crown)
    tint = np.ones((len(positions), 4), dtype="f")
    tint[:, :3] = colour * shade[:, None]
    # The displaced bed can recede under one edge of a cluster. Extend
    # the buried part of each closed hull. Preserve the scanned crown
    # and keep the original lake and coast prototypes unchanged.
    pos = positions.copy()
    pos[:, 1] -= .195*np.clip(-positions[:, 1]*18., 0., 1.)
    geometry = unwrap(pos, normals, uv, faces)
    # Match the exact corner order in unwrap, including UV seam splits.
    source = np.empty(len(geometry[0]), dtype=np.intp)
    source[geometry[3]] = faces
    return geometry, tint[source]


def fan(shapes, variant, *, tail=False):
    """One reusable, irregular patch with larger stones near its core."""
    rng = np.random.default_rng(9073 + variant)
    if tail:
        # Positive local X points downstream. A few coarse chips collect
        # against the parent. Smaller fragments trail away in a narrow fan.
        x = rng.uniform(-.53, 1.26, 54)
        xz = np.column_stack((x, rng.normal(size=len(x))*(.21-.072*x)))
        size = rng.uniform(.18, .43, len(x)) / (1. + .86*np.maximum(x, 0.))
    else:
        xz = rng.normal(size=(90, 2)) * [.74, .44]
        size = rng.uniform(.19, .65, len(xz)) / (1. + .38*np.linalg.norm(xz, axis=1))
    occupied = []
    for i, p in enumerate(xz):
        if np.linalg.norm(p) > 1.32 or size[i] < .15:
            continue
        if occupied:
            delta = xz[occupied]-p
            if np.any((delta*delta).sum(axis=1) < (.41*(size[occupied]+size[i]))**2):
                continue
        occupied.append(i)
    p = xz[occupied]
    n = len(p)
    centers = np.column_stack((p[:, 0], np.zeros(n), p[:, 1]))
    spin = rng.uniform(-np.pi, np.pi, n)
    stretch = rng.uniform(.82, 1.23, n)
    offset = rng.random((n, 2))
    pick = rng.integers(len(shapes), size=n)
    groups = []
    for i, shape in enumerate(shapes):
        m = pick == i
        if m.any():
            groups.append(flakes(shape, centers[m], size[occupied][m], spin[m],
                                 stretch[m], offset[m]))
    positions, normals, uvs, faces = zip(*groups)
    offsets = np.cumsum([0]+[len(v) for v in positions[:-1]])
    ids = np.vstack([f+k for f, k in zip(faces, offsets)])
    return centers, (np.vstack(positions), np.vstack(normals), np.vstack(uvs), ids)


class Shingle:
    def __init__(self, path=None, *, gravel=()):
        self.fans = []
        if path:
            with np.load(path, allow_pickle=False) as data:
                shapes = list(fracture(data["vertices"]))
            self.fans = [fan(shapes, i) for i in range(16)]
        if gravel:
            shapes = []
            for stone in gravel:
                with np.load(stone, allow_pickle=False) as data:
                    shapes.append(pebble(data["vertices"]))
            self.fans = [fan(shapes, i+16) for i in range(16)]
        self.instances = []
        self.count = 0

    def deposit(self, rocks, scans, ribbons, height, sand, bumps, sea, route):
        """Sort loose gravel in the lee of exposed stones in flowing water."""
        from island_population import near_ground
        from island_waters import water_at

        if not rocks or not scans:
            return
        roots = np.asarray([n["translation"] for n in rocks])[:, ::2]
        offsets = np.array([[0., 0.], [1., 0.], [0., 1.], [-1., 0.], [0., -1.]])
        water = water_at(ribbons, roots[:, None, :] + offsets, sea).reshape(-1, 5)
        flow = .5*(water[:, 3:]-water[:, 1:3])
        grade = np.linalg.norm(flow, axis=1)
        level = near_ground(height, roots, bumps, sea) - water[:, 0]
        # An absent ribbon sample at the edge would turn a dry bank into
        # an extremely steep waterfall. Still pools do not form tails.
        keep = (water.min(axis=1) > sea) & (grade > .06) & (grade < 1.)
        keep &= (level > -.46) & (level < 1.88)
        if not keep.any():
            return

        shapes = []
        for scan in scans:
            with np.load(scan, allow_pickle=False) as data:
                shapes.append(pebble(data["vertices"]))
        # Reuse the river material. Keep the existing lake and road fans
        # unchanged, including their choice indices.
        first = len(self.fans)
        self.fans = self.fans + [fan(shapes, i+32, tail=True) for i in range(12)]
        for i in np.flatnonzero(keep):
            rock = rocks[i]
            key = rock["name"].rsplit("_", 1)[1]
            rng = np.random.default_rng(int(key, 16))
            if rng.random() > .78:
                continue
            current = flow[i]/grade[i]
            across = current[::-1]*[-1., 1.]
            width = rock["scale"][0]
            scale = np.clip(.55 + .29*width, .66, 1.) * rng.uniform(.78, 1.17)
            spot = roots[i] + (.34*width + .34*scale)*current + rng.uniform(-.24, .24)*across
            yaw = np.arctan2(-current[1], current[0]) + rng.uniform(-.31, .31)
            self.place(first + rng.integers(12), "GravelTail_" + key, spot, scale,
                       yaw, height, sand, bumps, sea, route)

    def add(self, seed, vertices, indices, root, yaw, scale, height, sand, bumps, sea, route):
        from island_population import near_ground, surface_grade

        origin = np.asarray(root)[::2]
        grade = surface_grade(height, origin[None, :], bumps, sea)[0]
        c, s = np.cos(yaw), np.sin(yaw)
        rot = np.array([[c, -s], [s, c]])
        level = (near_ground(height, origin, bumps, sea)[0] - root[1])/scale
        section = footprint(vertices, indices, grade=rot @ grade, level=level)
        if section is None:
            return
        rim = origin + (section @ rot)*scale
        rng = np.random.default_rng(seed)
        # Detached splinters collect in irregular fans, biased downslope.
        # Sample each parent independently so a mask edit stays local.
        radial = rim - rim.mean(axis=0)
        radial /= np.maximum(1.e-6, np.linalg.norm(radial, axis=1, keepdims=True))
        weight = np.clip(1.-1.4*radial @ grade, .34, 2.)
        sites = rng.choice(len(rim), 7, replace=False, p=weight/weight.sum())
        slide = rng.uniform(.19, 1.12, (len(sites), 1))
        spots = rim[sites] + slide*(radial[sites]-grade)
        for j, spot in enumerate(spots):
            choice = rng.integers(len(self.fans))
            mag = rng.uniform(.79, 1.36)
            self.place(choice, f"Flakes_{seed:016x}_{j}", spot, mag, rng.uniform(0., 2.*np.pi),
                       height, sand, bumps, sea, route)

    def place(self, choice, name, spot, mag, yaw, height, sand, bumps, sea, route, *, bed_offset=None):
        """Check every contact. A sand mask excludes the dry beach from inland bars."""
        from island_population import near_ground, route_clearance
        from scipy.spatial.transform import Rotation

        local, _ = self.fans[choice]
        twist = Rotation.from_rotvec([0., yaw, 0.])
        def bed(xz):
            y = near_ground(height, xz, bumps, sea)
            return y if bed_offset is None else y + bed_offset(xz)

        # Fit the actual bed at all chip centers. Reject entire patches
        # crossing a step. Only the transform varies per placement.
        flat = twist.apply(local*mag)[:, ::2]
        heights = bed(spot+flat)
        gx, gz, h = np.linalg.lstsq(np.c_[flat, np.ones(len(flat))], heights, rcond=None)[0]
        slope = np.hypot(gx, gz)
        if slope > .96:
            return
        tilt = Rotation.from_rotvec(np.array([-gz, 0., gx])*(np.arctan(slope)/max(slope, 1.e-8)))
        rotation = tilt*twist
        centers = rotation.apply(local*mag)
        xz = spot+centers[:, ::2]
        ground = bed(xz)
        delta = ground - centers[:, 1] - h
        if (np.ptp(delta) > .086 or ground.min() < sea+.18 or
                (sand is not None and terrain_y(sand, xz).max() >= 89) or
                route_clearance(*xz.T, route).min() < 42.+mag*.4):
            return
        root_y = h + delta.min()
        # These transforms go straight into glTF. Hash-derived scales
        # and positions can be NumPy scalars that JSON cannot encode.
        center = (float(spot[0]), float(root_y), float(spot[1]))
        self.instances.append((int(choice), name, center, float(mag), rotation.as_quat().tolist()))
        self.count += len(local)

    def emit(self, model, material, label="Shingle"):
        meshes = {}
        for choice, name, center, size, rotation in self.instances:
            if choice not in meshes:
                if label in ("RiverBar", "Scree"):
                    geometry, tint = river_stones(*self.fans[choice][1], dry=label == "Scree")
                else:
                    geometry = unwrap(*self.fans[choice][1])
                    tint = None
                if label == "RoadBar":
                    # Moisture and packed soil darken the buried margins.
                    h = np.clip(geometry[0][:,1]*5., 0., 1.)
                    tint = np.ones((len(h), 4), dtype="f")
                    tint[:, :3] = (.19+.41*h[:, None])*[1., .93, .86]
                meshes[choice] = model.mesh(f"{label}_{choice}", material,
                                            *geometry, instanced=True, colors=tint)
                yield meshes[choice]
            model.instance(meshes[choice], name, center, scale=size)
            model.doc["nodes"][-1]["rotation"] = rotation
