"""Waterlogged seaweed and splinters caught behind the shingle bar."""
import numpy as np

from island_dunes import separated_sites
from island_population import bed_rotation, cell_noise, route_clearance
from island_skirts import terrain_y
from island_swash_stones import _grain


VARIANTS = 8


def tangle(variant):
    """A low compressed mat with trailing ribbons and finer curled tips.

    Local X follows the tide line. Use the same opaque double-sided rock
    texture throughout. The folds keep a faint wet amber edge over umber.
    """
    rng = np.random.default_rng(8155 + variant)
    rand = rng.uniform
    vertices, triangles = [], []

    def unit(v):
        return v / np.linalg.norm(v, axis=-1, keepdims=True)

    def strip(points, normals, uv, colors):
        rows, cols = points.shape[:2]
        for j in range(rows):
            for i in range(cols):
                k = len(vertices)
                vertices.append((*points[j, i], *normals[j, i], *uv[j, i], *colors[j, i], 1.))
                if j and i:
                    triangles.extend(((k-cols-1, k-cols, k-1), (k-1, k-cols, k)))

    # Caught fibres compress into one irregular ridge, with both margins
    # buried. Keep the dark base connected as finer tips simplify away.
    t = np.linspace(0., 1., 8)
    taper = np.sin(np.pi*t)**.7
    half = rand(.39, .475)
    width = (.033 + .104*taper)*rand(.7, 1.23, len(t))
    x = half*(2.*t-1.)
    z = rand(-.035, .035, len(t))
    core = np.empty((len(t), 5, 3))
    core[:, :, 0] = x[:, None]
    core[:, :, 2] = z[:, None] + width[:, None]*[-1., -.66, .05, .6, 1.]
    core[:, :, 1] = -.078
    core[:, 1:4, 1] = -.017 + taper[:, None]*rand(.75, 1.21, (len(t), 3))*[.029, .059, .037]
    normal = unit(np.cross(np.gradient(core, axis=1), np.gradient(core, axis=0)))
    color = rand(.72, 1.18, (len(t), 5, 1))*[.086, .039, .023]
    strip(core, normal, .79*core[:, :, ::2], color)

    def ribbon(root, angle, reach, width, tint, steps, chip=False):
        t = np.linspace(0., 1., steps + 1)
        turn = 0. if chip else rng.choice((-1, 1))*rand(.65, 2.95)
        theta = angle + turn*t[1:]**1.8 + rand(-.12, .12, steps)
        spine = np.empty((len(t), 3))
        spine[0] = root
        spine[1:, (0, 2)] = root[[0, 2]] + np.cumsum(
            np.column_stack((np.cos(theta), np.sin(theta))) * (reach / steps), axis=0)
        # Long blades lie over the top of the mat, then curl back down.
        # Side shoots start flush with the parent and end in the sand.
        lift = rand(.023, .038) if chip else rand(.046, .078)*min(1., reach*2.)
        spine[:, 1] = root[1]*(1.-t) + t*rand(-.018, .003) + lift*np.sin(np.pi*t)
        if not chip:
            spine[1:, 1] += rand(-.009, .009, steps)

        tangent = unit(np.gradient(spine, axis=0))
        side = unit(np.cross(tangent, [0., 1., 0.]))
        roll = rand(-.18, .18) if chip else rand(.32, .81)*np.sin(rand(5., 10.)*t[:, None]+angle)
        side = np.cos(roll)*side + np.sin(roll)*np.cross(side, tangent)
        normal = np.cross(side, tangent)
        span = width * (.12+.53*(1.-t)+.56*np.sin(np.pi*t))
        off = span[:, None]*[-.5, .5]
        pos = spine[:, None, :] + off[:, :, None]*side[:, None, :]
        uv = np.stack((np.broadcast_to(t[:, None]*reach, off.shape), off), axis=2)
        shade = np.outer(.65+.37*t, tint) if not chip else np.outer(1.-.2*t, tint)
        strip(pos, np.broadcast_to(normal[:, None, :], pos.shape), uv + rand(0., 1., 2),
              shade[:, None, :] * np.array([.78, 1.])[:, None])
        return spine, theta

    # A common sweep along the strand, broken by a few returning folds.
    for i in range(10):
        direction = 1 if i < 7 else -1
        root = np.array([rand(-.23, .02)*direction, -.013, rand(-.08, .08)])
        angle = (0. if direction == 1 else np.pi) + rand(-.76, .76)
        tint = np.array(((.112, .046, .026), (.20, .068, .024), (.36, .12, .028),
                         (.075, .039, .027), (.15, .081, .024))[rng.integers(5)])
        spine, theta = ribbon(root, angle, rand(.42, .69), rand(.034, .068), tint, 6)
        if i % 4:
            k = rng.integers(2, 5)
            ribbon(spine[k], theta[k-1] + rng.choice((-1, 1))*rand(.53, 1.03),
                   rand(.16, .263), rand(.013, .023), tint*rand(1., 1.45), 4)
    if variant % 2:
        # A few pale slivers only. The stranded trunks carry the long white shapes.
        for _ in range(1 + (variant == 7)):
            z = rng.choice((-1, 1))*rand(.14, .23)
            ribbon(np.array([rand(-.34, -.1), -.011, z]), rand(-.47, .47),
                   rand(.29, .51), rand(.021, .034), (.99, .90, .77), 3, chip=True)
    v = np.asarray(vertices, dtype="f")
    return v[:, :3], v[:, 3:6], v[:, 6:8], np.asarray(triangles, dtype="u4"), v[:, 8:]


def _sand_relief(p, shore):
    """Dominant dry-sand offset in TerrainDisplacement, in metres.

    The contacts already include TerrainBumps. Only estimate the two
    low-frequency bands and the wind ridge, never the camera fade or
    the parallax material. Retain some clearance for the far flat bed.
    """
    bars = _grain(p, 7.1, (.96, -.28))
    pockets = _grain(p, 2.3, (.28, .96))
    bed = .32*(.17*bars + .10*pockets)
    phase = (p @ [.52, -.854])*2.22 + 4.7*bars + 1.35*pockets
    wave = np.sin(phase)*(1.-.56*np.cos(phase))
    t = np.clip(.18+1.24*bars+1.91*pockets, 0., 1.)
    drift = t*t*(3.-2.*t)
    a = np.clip((shore-1.1)/3.1, 0., 1.)
    gain = .097*a*a*(3.-2.*a)
    return bed + gain*(.89*wave + .96*(drift-.38))


def deposits(timber, bed_sample, sand, canopy, route, sea, levels=None, roads=None):
    """Short, broken fans seeded only by settled exterior-sea timber.

    Work on a few points per log. Recheck the new footprints on the near
    bed, including the downhill edge, before declumping neighbouring fans.
    """
    if not timber:
        return
    rows = sorted(timber)
    keys = np.array([(k ^ (k >> 32)) & 0xffffffff for k, *_ in rows], dtype="u4")
    roots = np.array([(x, z) for _, x, z, _ in rows])
    length = np.array([s[3] for s in rows])

    def noise(lane):
        return cell_noise(keys, 8540 + lane).astype(float)

    def grade(p, r):
        return np.column_stack([bed_sample(p+d)-bed_sample(p-d)
                                for d in np.eye(2)*r])/(2.*r)

    slope = grade(roots, 2.)
    rise = np.linalg.norm(slope, axis=1)
    up = slope / np.maximum(.001, rise[:, None])
    along = up[:, ::-1]*[1., -1.]
    # A pulse of detritus reaches the back of the shingle, short of
    # the timber in most places. Some gathers around the lodged logs.
    level = sea + 1.98 + noise(0)*.47
    step = np.clip((level-bed_sample(roots))/np.maximum(.05, rise), -6., 4.)
    centers = roots + step[:, None]*up + ((noise(1)-.5)*3.8)[:, None]*along
    # Broad trunks snag more debris than scattered short fragments.
    lodged = noise(2) < np.clip(.40*length, .32, 1.)
    sites = []
    for i in range(4):
        lane = 4+8*i
        active = (rise > .037) & lodged & (noise(lane) < 1.-.18*i)
        if not active.any():
            continue
        size = .82+.56*noise(lane+1) if i == 0 else .34+.48*noise(lane+1)
        offset = (1 if i % 2 else -1)*(.38*i+.94*noise(lane+2))
        q = centers + offset[:, None]*along + ((noise(lane+3)-.5)*1.57)[:, None]*up
        if i == 3:
            q = roots + offset[:, None]*along - noise(lane+3)[:, None]*up
        yaw = np.arctan2(*up.T) + (noise(lane+4)-.5)*1.52 + np.pi*(noise(lane+5)>.5)
        variant = (VARIANTS*noise(lane+6)).astype(int)
        for k in np.flatnonzero(active):
            sites.append((f"Kelp_{rows[k][0]:016x}_{i}", q[k], size[k], yaw[k], variant[k]))

    if not sites:
        return
    p = np.array([s[1] for s in sites])
    size = np.array([s[2] for s in sites])
    slope = grade(p, .53)
    y = bed_sample(p)
    keep = (y > sea+1.68) & (y < sea+3.46) & (np.linalg.norm(slope, axis=1) < .31)
    keep &= route_clearance(*p.T, route) > 90.+size
    if roads is not None:
        keep &= roads.query(p, 12.)[0] > 3.+size
    for d in ((0., 0.), (1., 0.), (-1., 0.), (0., 1.), (0., -1.)):
        tip = p + size[:, None]*d
        keep &= (terrain_y(sand, tip) >= 113) & (terrain_y(canopy, tip) < 22)
        keep &= bed_sample(tip) > sea+1.36
        if levels is not None:
            keep &= terrain_y(levels, tip) == 0
    ids = np.flatnonzero(keep)
    # Refit over the selected clumps only. The weighted centre spans
    # the near terrain subcell. Limit the correction so the mat also
    # cuts into the static plane after the wind ridges fade with distance.
    ids = ids[separated_sites(p[ids], size[ids], .74)]
    if not len(ids):
        return
    q = p[ids]
    dx, dz = np.eye(2)*.34
    tips = np.vstack((q, q+dx, q-dx, q+dz, q-dz))
    bed = bed_sample(tips)
    relief = _sand_relief(tips, bed-sea)
    centre, east, west, north, south = (bed+relief).reshape(5, -1)
    tilt = np.column_stack((east-west, north-south))/.68
    seat = (4.*centre + east + west + north + south)*.125
    offset = np.clip(seat-y[ids], -.036*size[ids], .061*size[ids])
    # A small satellite can be thinner than the local dune shift. Skip
    # those extreme sites instead of suspending them above one of the beds.
    for j, k in enumerate(ids):
        if abs(relief[j]) > .12*size[k]:
            continue
        name, (x, z), scale, yaw, variant = sites[k]
        contact = y[k] + offset[j] - .006*scale
        yield name, (x, contact, z), scale, bed_rotation(yaw, tilt[j]), variant


def emit(model, material, sites):
    """Instance only the variants used. No new materials or texture pages."""
    meshes = {}
    for name, pos, scale, rotation, variant in sites:
        if variant not in meshes:
            p, n, uv, indices, tint = tangle(variant)
            meshes[variant] = model.mesh(f"Seaweed_{variant}", material, p, n, uv,
                                         indices, instanced=True, colors=tint)
        model.instance(meshes[variant], name, tuple(map(float, pos)), scale=float(scale))
        model.doc["nodes"][-1]["rotation"] = list(map(float, rotation))
    return meshes.values()
