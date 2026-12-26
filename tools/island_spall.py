"""Build a closed outcrop with angled fractures, worn edges and contact tint.

The result follows island_blade.blade's local-metre mesh contract. Coordinates
are Y-up. No scene, material selection or asset registry is required.
"""
from itertools import combinations
from typing import NamedTuple

import numpy as np
from scipy.sparse import coo_matrix
from scipy.sparse.csgraph import connected_components
from scipy.spatial import Delaunay

from island_blade import _smooth, _split_runoff, _surface, _unit
from island_noise import noise


# Relative thickness, skew, cap dip, far corner cut and front-face incline.
_SHAPES = {
    "crown": (.56, .06, .87, 1.46, .18),
    "ledge": (.48, -.08, 1.37, .84, .13),
    "block": (.61, .04, .62, 1.03, .22),
    "slab":  (.50, -.02, .37, 1.95, .11),
}
PROFILE_NAMES = tuple(_SHAPES)
_PROFILES = tuple(_SHAPES.values())


class Neighbor(NamedTuple):
    """Another grounded outcrop. The elevation is sampled at its XZ centre."""
    x: float
    z: float
    yaw: float
    width: float
    stretch: float
    profile: int = 0


def _planes(width, rise, floor, settings, seed):
    """Intersect eight side planes, three cap planes and the buried sole."""
    depth, strike, dip, drop, rake = settings
    rng = np.random.default_rng(seed)
    sides = np.array([[0., rake, -1.], [1., .04, .0], [-1., .11, 0.], [0., .07, 1.],
                      [-.82, .15, -.76], [.55, .10, -.86], [.84, .17, .88], [-.96, .14, .63]])
    offsets = width*np.array([depth*.5, .515, .505, depth*.5, .51, .405, .56, .52])
    # The crown rises along strike. A back-cut leaves a narrow broken edge.
    caps = np.array([[-dip*rise/width, 1., -.39], [drop*rise/width, 1., -.31],
                     [-.28, 1., 1.02], [0., -1., 0.]])
    limits = np.array([.955*rise, 1.34*rise, 1.088*rise, -floor])
    planes = np.vstack([sides, caps])
    planes[:, ::2] = planes[:, ::2] @ _rotation(strike)
    bounds = np.r_[offsets, limits]
    triples = np.array(list(combinations(range(len(planes)), 3)))
    triples = triples[abs(np.linalg.det(planes[triples])) > 1.e-6]
    inv = np.linalg.inv(planes[triples])

    # Pick a deterministic joint offset without almost coincident corners.
    # A thin lens may never attain the ideal separation. Keep the best
    # separation in that case, subject to the same mesh quality checks.
    best, gap = None, 0.
    for _ in range(64):
        limit = bounds.copy()
        limit[:-1] *= rng.uniform(.94, 1.06, len(limit)-1)
        hits = np.einsum("ijk,ik->ij", inv, limit[triples])
        inside = (hits @ planes.T <= limit+1.e-7).all(axis=1)
        corners = hits[inside]
        if len(corners) < 10:
            continue
        dist = np.linalg.norm(corners[:, None]-corners[None, :], axis=2)
        np.fill_diagonal(dist, np.inf)
        if dist.min() > gap:
            best, gap = (corners, triples[inside], planes), dist.min()
            if gap > min(.4, .083*width):
                break
    if best is None or gap < 1.e-5*width:
        raise ValueError("Degenerate joint planes")
    return best


def _rotation(yaw):
    return np.array([[np.cos(yaw), -np.sin(yaw)], [np.sin(yaw), np.cos(yaw)]])


def _stock(origin, yaw, width, stretch, profile, sample):
    x, y, z = origin
    if not np.all(np.isfinite([x, y, z, yaw, width, stretch])) or width <= 0. or stretch <= 0.:
        raise ValueError("Expected finite coordinates and positive outcrop dimensions")
    if not isinstance(profile, (int, np.integer)) or not 0 <= profile < len(_PROFILES):
        raise ValueError("Expected a fracture profile from 0 to 3")
    rotation = _rotation(yaw)
    axis = np.linspace(-.65, .65, 9)
    probe = np.column_stack([a.ravel() for a in np.meshgrid(axis, axis*.72)])*width
    floor = min(-.66, float(sample(probe @ rotation+[x, z]).min()-y)-.58)
    seed = int(round(71*abs(x)+17*abs(z)))
    stock = _planes(width, width*stretch, floor, _PROFILES[profile], seed)
    return (*stock, rotation, seed)


def _skin(vertices, membership, planes, spacing):
    """Sample each convex facet on a triangular grid, sharing all edge nodes."""
    triangles = []
    positions = list(vertices)
    edges = {}
    for i, axis in enumerate(planes):
        normal = axis/np.linalg.norm(axis)
        ids = np.flatnonzero((membership == i).any(axis=1))
        if not len(ids):
            continue
        tangent = np.eye(3)[np.argmin(abs(normal))]
        u = np.cross(tangent, normal)
        u /= np.linalg.norm(u)
        basis = np.column_stack([u, np.cross(normal, u)])
        center = vertices[ids].mean(axis=0)
        q = (vertices[ids]-center) @ basis
        ids = ids[np.argsort(np.arctan2(q[:, 1], q[:, 0]))]
        ring = []
        for a, b in zip(ids, np.roll(ids, -1)):
            key = tuple(sorted((a, b)))
            if key not in edges:
                start, end = vertices[list(key)]
                count = max(1, int(round(np.linalg.norm(end-start)/spacing)))
                mid = list(range(len(positions), len(positions)+count-1))
                edges[key] = [key[0]]+mid+[key[1]]
                positions.extend(np.linspace(start, end, count+1)[1:-1])
            edge = edges[key]
            ring.extend(edge[:-1] if a < b else edge[:0:-1])

        q = (vertices[ids]-center) @ basis
        delta = np.roll(q, -1, axis=0)-q
        inward = _unit(delta[:, ::-1]*[-1., 1.])
        lo, hi = q.min(axis=0), q.max(axis=0)
        grid = np.mgrid[lo[0]:hi[0]:spacing, lo[1]:hi[1]:spacing*.866].reshape(2, -1).T
        grid[:, 0] += .5*spacing*(np.rint((grid[:, 1]-lo[1])/(.866*spacing)) % 2)
        dist = np.einsum("ijk,jk->ij", grid[:, None]-q[None], inward)
        grid = grid[dist.min(axis=1) > spacing*.64]
        ids = np.array(ring+list(range(len(positions), len(positions)+len(grid))))
        positions.extend(center+grid @ basis.T)
        points = (np.asarray(positions)[ids]-center) @ basis
        tri = Delaunay(points).simplices
        faces = points[tri]
        # Delaunay may include collinear triples on the sampled boundary.
        valid = np.linalg.det(faces[:, 1:]-faces[:, 0, None]) > 1.e-7
        triangles.extend(ids[tri[valid]])
    return np.array(positions), np.array(triangles)


def _quality(xyz):
    a, b, c = xyz.transpose(1, 0, 2)
    area = np.linalg.norm(np.cross(b-a, c-a), axis=1)
    return 2*np.sqrt(3)*area/((xyz-np.roll(xyz, 1, axis=1))**2).sum((1, 2))


def _chip(p, tri, pivot, fraction):
    """Contract the convex hull along radial lines from a strict interior point.

    The angular domains of the original triangles are unchanged. Fade relief
    locally where the projected face becomes too thin or tips under a cap.
    """
    a, b, c = p[tri].transpose(1, 0, 2)
    guide = _unit(np.cross(b-a, c-a))
    up = np.where(guide[:, 1] > .40, .055, np.minimum(.0, guide[:, 1]-.30))
    for step in range(64):
        carved = p + (pivot-p)*fraction[:, None]
        xyz = carved[tri]
        a, b, c = xyz.transpose(1, 0, 2)
        normal = np.cross(b-a, c-a)
        area = np.linalg.norm(normal, axis=1)
        shape = 2*np.sqrt(3)*area/((xyz-np.roll(xyz, 1, axis=1))**2).sum((1, 2))
        bad = ((normal*guide).sum(1) < .56*area) | (normal[:, 1] < up*area) | (shape < .18)
        if not bad.any():
            return carved
        # Relax all three corners towards a common radial scale. A
        # uniform scale restores the original normal and aspect ratio.
        edges = tri[bad]
        ids = edges.ravel()
        count = np.bincount(ids, minlength=len(p))
        mean = np.bincount(ids, np.repeat(fraction[edges].mean(1), 3), minlength=len(p))
        nodes = count > 0
        fraction[nodes] = .15*fraction[nodes]+.85*mean[nodes]/count[nodes]
        if step >= 40:
            # Residual steep folds are rare. Ease the relief as a
            # whole so a local fix cannot transfer a fold next door.
            fraction *= .85
        elif step >= 20:
            fraction *= .98
    raise ValueError("Unsafe facet after weathering")


def _creases(mesh, tri, area):
    """Smooth across UV splits, stopping at physical breaks over 27 degrees."""
    p, _, uv, k, tint = mesh
    start = tri.ravel()
    end = np.roll(tri, -1, axis=1).ravel()
    edge = np.minimum(start, end)*len(start)+np.maximum(start, end)
    a, b = np.argsort(edge).reshape(-1, 2).T
    if not np.all((start[a] == end[b]) & (start[b] == end[a])):
        raise ValueError("Open or inconsistent outcrop boundary")
    unit = _unit(area)
    sharp = (unit[a//3]*unit[b//3]).sum(1) < .891
    # The outgoing corner of one edge meets the incoming one opposite.
    a, b = a[~sharp], b[~sharp]
    forward, back = np.r_[a, b], np.r_[b, a]
    back = back//3*3+(back+1) % 3
    links = coo_matrix((np.ones(len(back)), (forward, back)), shape=(len(start), len(start)))
    count, labels = connected_components(links, directed=False)
    mean = np.zeros((count, 3))
    np.add.at(mean, labels, np.repeat(area, 3, axis=0))
    smooth = _unit(mean)[labels]
    face = np.repeat(unit, 3, axis=0)
    split = (smooth*face).sum(1) < .882
    smooth[split] = face[split]
    labels[split] = count+np.flatnonzero(split)
    key = k.ravel()*(count+len(start))+labels
    _, pick, remap = np.unique(key, return_index=True, return_inverse=True)
    records = k.ravel()[pick]
    return p[records], smooth[pick], uv[records], remap.reshape(-1, 3), tint[records]


def spall(origin, yaw, width, stretch, sample, *, profile=0, period_metres=1., neighbors=()):
    """Build a jointed low outcrop in local metres for a tiling material.

    Supply world XYZ, yaw in radians, width in metres and the nominal
    height/width ratio. sample(world_xz) returns one elevation per point.
    Profiles 0..3 select a broken crown, tilted ledge, broad block or low
    slab. Nearby Neighbor records affect tint only. Their elevation comes
    from the same ground sampler. The sheet repeats every period_metres
    on each chart's projection plane.

    Returns local positions, unit normals, UVs, triangular indices and
    linear RGBA vertex tints. Use at the supplied position and yaw with
    unit scale. Intended for metre-scale boulders and low ledges.
    """
    if not np.isfinite(period_metres) or period_metres <= 0.:
        raise ValueError("Expected a finite positive rock sheet period")

    def ground(xz):
        result = np.asarray(sample(xz), dtype=float)
        if result.shape != (len(xz),) or not np.isfinite(result).all():
            raise ValueError("Expected one finite ground elevation per XZ pair")
        return result

    x, y, z = origin
    corners, labels, planes, rot, seed = _stock(origin, yaw, width, stretch, profile, ground)
    rng = np.random.default_rng(seed+86)
    phase = rng.random(2)
    roof = width*stretch
    pitch = np.clip(width*.084, .157, .285)
    p, tri = _skin(corners, labels, planes, pitch)
    soil = ground(p[:, ::2] @ rot+[x, z])-y
    # Double the sampling around the exposed shoulders and face edges.
    # No vertex attributes exist yet. Reuse the conforming splitter with
    # empty channels so both sides of each shared edge get one midpoint.
    selected = (p[:, 1]-soil)[tri].max(axis=1) > -.06
    empty = np.empty((len(p), 0))
    mesh = p, empty, empty, tri, empty
    p, _, _, tri, _ = _split_runoff(mesh, selected)
    # A two-to-one subdivision transition can bisect a thin buried cut.
    # Uniform subdivision there retains the original triangle quality.
    if _quality(p[tri]).min() < .18:
        p, _, _, tri, _ = _split_runoff(mesh, np.ones_like(selected))
    pivot = corners.mean(axis=0)

    a, h, b = p.T
    scale = np.clip(width*.27, .54, 1.22)
    creep = noise(1.11*a+x-.42*h, 1.21*b+z+.25*h)
    flake = noise((2.89*a+.57*h-.41*b)/scale+x, (3.18*b+2.35*h)/scale+z)
    seam = noise((1.93*b+.19*h+.73*a)/scale+z, (2.27*a-.54*h)/scale+x)
    # Inclined cuts open on different faces. Steep returns and shallow
    # ledges are two expressions of the same cross-cutting layer.
    u = a + rng.uniform(-.72, .72)*b + rng.choice([-1., 1.])*rng.uniform(.36, .79)*(h-.65*roof)
    bed = h + rng.choice([-1., 1.])*rng.uniform(.32, .68)*a + rng.uniform(-.47, .47)*b
    u += scale*(.061*flake+.09*creep) - rng.uniform(-.22, .19)*width
    bed += scale*(.072*seam+.04*flake) - rng.uniform(.26, .65)*roof
    # Two families of cuts. Preserve intact planes between joints and
    # stagger the scar on the upthrown side of the bedding fracture.
    u += .12*scale*_smooth(bed/(.17*scale)+.45)
    split = np.maximum(0., 1.-abs(u)/(.29*scale))
    strand = .33*seam+.5*creep-.17*flake
    second = np.maximum(0., 1.-abs(u+.46*bed+scale*(.89+.15*strand))/(.19*scale))
    gouge = np.maximum(0., 1.-abs(bed)/(.31*scale))
    cut = split*np.clip(.93+.66*creep, .26, 1.)
    gouge *= np.clip(.54+.78*seam, .14, 1.)

    cut = np.maximum(cut, second*_smooth(.49+strand)*.70)

    # Leave hard facets between intermittent chips along each exposed edge.
    n = _unit(planes)
    margin = (corners @ n.T).max(0)-p @ n.T
    near = np.partition(margin, (1, 2), axis=1)[:, :3]
    tooth = np.clip(.17+.68*seam+.56*flake+.26*creep, 0., 1.)
    bevel = np.maximum(0., .22*scale*tooth-near[:, 1])
    bevel += .26*np.maximum(0., .26*scale-near[:, 2])
    depth = (.48*cut+.23*gouge+.024-.020*flake-.022*creep)*scale+.54*bevel
    depth *= _smooth((p[:, 1]+y-ground(p[:, ::2] @ rot+[x, z])+.66)/.60)
    length = np.linalg.norm(p-pivot, axis=1)
    carved = _chip(p, tri, pivot, np.clip(depth/length, 0., .43))
    world = carved[:, ::2] @ rot+[x, z]

    # Approximate adjacent rock by its uncarved supporting planes. The
    # 8 cm bias leaves the chipped, exposed shoulders slightly brighter.
    clearance = carved[:, 1]+y-ground(world)
    for sx, sz, turn, w, t, other_profile in neighbors:
        sy = ground(np.array([[sx, sz]]))[0]
        cs, _, ns, r, _ = _stock((sx, sy, sz), turn, w, t, other_profile, ground)
        ns = _unit(ns)
        q = carved.copy()
        q[:, ::2] = (world-[sx, sz]) @ r.T
        q[:, 1] += y-sy
        gap = (q @ ns.T-(cs @ ns.T).max(0)).max(1)
        clearance = np.minimum(clearance, gap+.08)
    contact = _smooth(clearance/.53)
    a, b, c = carved[tri].transpose(1, 0, 2)
    area = np.cross(b-a, c-a)
    normals = np.zeros_like(carved)
    for k in tri.T:
        np.add.at(normals, k, area)
    normals = _unit(normals)
    # Estimate ambient occlusion from signed edge curvature.
    start, end = tri.ravel(), np.roll(tri, -1, axis=1).ravel()
    inward = (_unit(carved[end]-carved[start])*normals[start]).sum(1)
    cavity = _smooth((np.bincount(start, inward)/np.bincount(start)-.015)/.27)
    shade = (.295+.064*flake+.075*creep+.044*seam)*(.29+.71*contact)
    shade *= (1.-.64*cut)*(1.-.52*gouge)*(1.-.49*cavity)
    # Pale mineral ribbon displaced along one side of the fault.
    lens = _smooth(1.-abs(bed/scale-.34+.05*flake)/.10)
    shade *= 1.+lens*_smooth(.44+.68*seam+.34*creep)*.64
    tint = np.ones((len(p), 4))
    tint[:, :3] = shade[:, None]*[.94, .964, .99]
    ochre = _smooth((.63*flake+.73*seam+.43*creep-.15)/.94)
    tint[:, :3] *= 1.+ochre[:, None]*[.47, .22, -.18]
    moss = _smooth((normals[:, 1]-.54)/.38)*_smooth((.43*seam-.63*creep-.28)/.54)
    tint[:, :3] *= 1.+moss[:, None]*[.40, .53, -.42]
    mesh = _surface(carved, tri, tint, normals, _unit(area), period_metres, phase)
    return _creases(mesh, tri, area)
