# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
"""Sparse, tide-polished stones in front of the island's high shingle ridge."""
import numpy as np
from scipy.spatial import cKDTree
from scipy.spatial.transform import Rotation

from island_dunes import coast_crossings, exterior_sea
from island_population import bump_field, cell_noise, near_ground, route_clearance
from island_shingle import flakes, unwrap
from island_skirts import terrain_y


# Local X, Z and diameter in units of the principal stone. Reuse an entire
# pair or trio as one instance, with open sand between the stones.
GROUPS = (
    ((0., 0., 1.),),
    ((0., 0., 1.),),
    ((0., 0., 1.), (.97, -.27, .61)),
    ((0., 0., 1.), (-1.23, .38, .56), (.92, .17, .72)),
)


def _mesh(choice):
    """Closed, worn crowns with a buried foot. Use the usual shingle UVs."""
    rng = np.random.default_rng(12816 + choice)
    n = 10
    j = np.arange(n)
    angle = j * (2*np.pi/n)
    roll = 1. + .05*np.sin(3*angle + choice) + .032*np.cos(5*angle)
    rings = []
    for radius, y, turn in ((.33, -.54, -.17), (.49, -.02, 0.), (.37, .22, .21)):
        rings.append(np.column_stack((radius*roll*np.cos(angle+turn),
                                      y + .028*np.sin(2*angle+choice),
                                      radius*roll*np.sin(angle+turn)*(.85-.13*(choice % 2)))))
    points = np.vstack((*rings, [0., -.61, 0.], [.08, .36, -.04]))
    k = (j+1) % n
    strip = np.vstack((np.c_[j, j+n, k], np.c_[k, j+n, k+n]))
    faces = np.vstack((strip, strip+n, np.c_[j, k, j*0+3*n], np.c_[j+2*n, j*0+3*n+1, k+2*n]))
    x, z, width = np.asarray(GROUPS[choice]).T
    count = len(x)
    geometry = flakes((points, faces), np.c_[x, x*0, z], width, rng.uniform(-2., 2., count),
                      rng.uniform(.86, 1.16, count), rng.random((count, 2)))
    pos, normals, uv, indices = unwrap(*geometry)
    tint = np.ones((len(pos), 4), dtype="f")
    # Dark basalt over the existing pale rock material, with a damp contact rim.
    crown = np.clip(pos[:, 1]*3.7+.13, 0., 1.)
    tint[:, :3] = (.11 + (.17+.035*choice)*crown[:, None])*[.71, .86, 1.]
    return (pos, normals, uv, indices), tint


def _grain(p, spacing, axis):
    """TerrainGrain's near-field value, including its negative-cell hash."""
    c, s = axis
    a = p.astype("f") @ np.array([[c, -s], [s, c]], "f") / spacing
    cell = np.floor(a)
    x, z = cell.astype("i4").view("u4").T
    h = x*np.uint32(1597334677) + z*np.uint32(3812015801)
    b = h[:, None] + np.array([0, 1597334677, 3812015801, 1114383182], "u4")
    b = (b ^ (b >> 16))*np.uint32(2246822519)
    b = (b ^ (b >> 13))*np.uint32(3266489917)
    f = a-cell
    u, v = (f*f*(3.-2.*f)).T
    w = np.column_stack(((1.-u)*(1.-v), u*(1.-v), (1.-u)*v, u*v))
    return (((b >> 8).astype("f") / 16777216. - .5)*w).sum(axis=1)


def _bed(height, p, bumps, sea):
    # Match the 16-way split of each near_ground cell in terrain_grid.hlsli.
    # The wet lip can lift the sand by more than the width of a stone.
    # Evaluate the dominant displacement and bumps at the three corners
    # before fitting the contact plane. Leave the fine scanned ripples alone.
    step = (1000./128) / 16
    cell, uv = np.divmod((p+20000.) / step, 1.)
    upper = uv.sum(axis=1, keepdims=True) > 1.
    stride = np.where(upper, -step, step)
    a = (cell+upper)*step - 20000.
    q = np.vstack((a, a+stride*[1., 0.], a+stride*[0., 1.]))
    y = near_ground(height, q, 0., sea)
    bars = _grain(q, 7.1, (.96, -.28))
    pockets = _grain(q, 2.3, (.28, .96))
    bed = .32*(.17*bars + .10*pockets)
    lip = np.clip(.065 + .22*_grain(q, 1.35, (.8, -.6)) + .62*bed, 0., .14)

    def dry(level):
        f = np.clip((level-sea-.15)/1.15, 0., 1.)
        return f*f*(3.-2.*f)

    y += lip + dry(y)*(bed-lip)
    y += bumps*bump_field(q)*dry(y)
    h, b, c = y.reshape(3, -1)
    grade = np.column_stack((b-h, c-h))/stride
    return h + (grade*(p-a)).sum(axis=1), grade


def _candidates(coast):
    # Visit a jittered cell once even when several coast crossings touch
    # the same bend. The jitter bounds leave room for the widest trio.
    step = 2.
    c = np.floor((coast+20000.) / step).astype(int)
    delta = np.arange(-8, 9)
    code = np.unique((c[:, 0] + 32768*c[:, 1])[:, None, None] + delta + 32768*delta[:, None])
    keys = code.astype("u4")
    cell = np.column_stack((code % 32768, code // 32768))
    jitter = np.column_stack((cell_noise(keys, 4700), cell_noise(keys, 4701)))
    p = (cell + .16 + .68*jitter)*step - 20000.
    take = (np.abs(p).max(axis=1) < 19998.) & (cell_noise(keys, 4702) < .67)
    return p[take], keys[take]


def _sites(coast, height, sand, density, route, bumps, sea, levels, roads):
    p, keys = _candidates(coast)
    y, grade = _bed(height, p, bumps, sea)
    shore = y-sea
    # ShingleLevel and the pocket shift in terrain_grass.vert.hlsl. Leave a
    # margin before the dense GPU line and a clear lip at mean sea level.
    limit = (1.81 - 1.14*_grain(p, 26., (.8, .6)) - .38*_grain(p, 7.1, (.96, -.28))
             + .14*_grain(p, 2.3, (.28, .96)))
    valid = (shore > .18) & (shore < limit-.20) & (np.linalg.norm(grade, axis=1) < .32)
    valid &= (terrain_y(sand, p) >= 176) & (terrain_y(density, p) < 22)
    valid &= route_clearance(*p.T, route) > 90.5
    if levels is not None:
        # Keep the whole neighbourhood clear of river and lake atlas pixels.
        ij = np.floor((p+20000.)*(len(levels)/40000.)).astype(int)
        x, z = np.clip(ij[:, :, None]+[-1, 0, 1], 0, len(levels)-1).transpose(1, 0, 2)
        valid &= levels[z[:, :, None], x[:, None, :]].max(axis=(1, 2)) == 0
    if roads is not None:
        valid &= roads.query(p, 12.)[0] > 4.
    p, keys, y, grade = p[valid], keys[valid], y[valid], grade[valid]
    if not len(p):
        return
    # Use the local tangent across this small deposit, then check the
    # companions against the final tilted positions to reject sharp steps.
    slope = np.linalg.norm(grade, axis=1)
    angle = np.arctan(slope) / np.maximum(slope, 1.e-9)
    tilt = Rotation.from_rotvec(np.c_[-grade[:, 1], np.zeros(len(p)), grade[:, 0]]*angle[:, None])
    rotation = tilt*Rotation.from_euler("y", 2.*np.pi*cell_noise(keys, 4703))
    choice = np.searchsorted([.32, .66, .90], cell_noise(keys, 4704))
    diameter = np.where(choice < 2, .055, .097)
    diameter += (.177-diameter)*cell_noise(keys, 4705)
    # Require the foot to stay buried when the lip fades at distance.
    planted = y-near_ground(height, p, bumps, sea) < .41*diameter
    for i, group in enumerate(GROUPS):
        rows = np.flatnonzero(planted & (choice == i))
        for dx, dz, width in group[1:]:
            if not len(rows):
                break
            delta = rotation[rows].apply(diameter[rows, None]*[dx, 0., dz])
            point = p[rows]+delta[:, ::2]
            bed, tangent = _bed(height, point, bumps, sea)
            center = y[rows]+delta[:, 1]
            keep = np.abs(bed-center) < .16*width*diameter[rows]
            keep &= np.linalg.norm(tangent, axis=1) < .32
            keep &= center-near_ground(height, point, bumps, sea) < .41*width*diameter[rows]
            rows = rows[keep]
        for j in rows:
            center = (float(p[j, 0]), float(y[j]), float(p[j, 1]))
            yield i, int(keys[j]), center, float(diameter[j]), rotation[j].as_quat().tolist()


def swash_stones(model, material, height, sand, density, route, bumps, sea, anchors, *,
                 levels=None, roads=None):
    """Register at most four instanced meshes in the existing shingle rule."""
    if not len(anchors):
        return
    crossings = coast_crossings(height, exterior_sea(height, sea), sea)
    coast = (crossings+.5)*(40000./len(height))-20000.
    coast = coast[cKDTree(np.asarray(anchors)[:, :2]).query(coast)[0] < 372.]
    if not len(coast):
        return
    meshes = {}
    for choice, key, center, size, rotation in _sites(coast, height, sand, density, route, bumps,
                                                      sea, levels, roads):
        if choice not in meshes:
            geometry, tint = _mesh(choice)
            meshes[choice] = model.mesh(f"Swash_{choice}", material, *geometry, instanced=True, colors=tint)
            yield meshes[choice]
        model.instance(meshes[choice], f"SwashStone_{key:08x}", center, scale=size)
        model.doc["nodes"][-1]["rotation"] = rotation
