"""Generate closed, terrain-fitted outcrops and broken slabs in local metres."""

import math
import numpy as np

from island_noise import noise


_LARGE = 3.5  # Minimum width in metres for secondary joints and mineral streaks.


def _unit(a):
    return a / np.maximum(1.e-10, np.linalg.norm(a, axis=1, keepdims=True))


def _smooth(t):
    t = np.clip(t, 0., 1.)
    return t*t*(3.-2.*t)


def _box(size):
    """Weld matching samples on six faces before any displacement."""
    counts = np.maximum(5, np.ceil(size/.49).astype(int))
    axes = [np.linspace(-1., 1., n+1) for n in counts]
    positions, indices = [], []
    start = 0
    for axis in range(3):
        i, j = (axis+1) % 3, (axis+2) % 3
        u, v = np.meshgrid(axes[i], axes[j])
        a = np.arange(u.size).reshape(u.shape)[:-1, :-1].ravel()
        b, c, d = a+1, a+u.shape[1], a+u.shape[1]+1
        faces = np.column_stack([a, b, c, b, d, c]).reshape(-1, 3)
        for side in (-1, 1):
            q = np.empty((u.size, 3))
            q[:, axis], q[:, i], q[:, j] = side, u.ravel(), v.ravel()
            positions.append(q)
            indices.append(start + (faces if side > 0 else faces[:, ::-1]))
            start += len(q)
    q, remap = np.unique(np.vstack(positions), axis=0, return_inverse=True)
    return q, remap.ravel()[np.vstack(indices)]


def _block(origin, width, roof, ground, rng):
    """Cut oblique facets from a block whose lower edge follows the bank."""
    x, y, z = origin
    ring = np.linspace(-.54, .54, 9)
    probe = width*np.column_stack([p.ravel() for p in np.meshgrid(ring, .66*ring)])
    floor = min(-.85, ground(probe).min()-y-.72)
    size = np.array([width, roof-floor, width*rng.uniform(.49, .69)])
    q, tri = _box(size)
    # Radial intersection with oblique joint faces and dipping cap planes.
    cut = np.array([[1., .12, .66], [-.67, .04, .96], [.58, .22, -.92], [-1., .16, -.48],
                    [-.49, 1., -.12], [.67, .79, .18], [-.15, .84, -.61], [.06, .94, .33]])
    cut += rng.uniform(-.135, .135, cut.shape)
    cut /= rng.uniform(.96, 1.22, (len(cut), 1))
    u = q/np.maximum(1., np.max(q@cut.T, axis=1, keepdims=True))
    local = u*.5*size
    local[:, 1] += .5*(roof+floor)
    strike, h, lip = local.T
    along = strike+.21*lip+.13*h+x
    across = lip-.09*strike+z
    dip = h-.27*strike+.16*lip+y
    fault = noise(along*.46, across*.13+dip*.085)
    crosscut = noise(dip*.74, along*.21-.16*across)
    grain = noise(along*1.41+dip*.23, across*.99+dip*.72)
    joint = np.maximum(0., 1.-5.1*abs(fault+.069*grain))
    step = np.maximum(0., 1.-3.6*abs(crosscut+.075*grain))
    patina = noise(along*.17+dip*.19, across*.32)
    ridge = np.minimum(.29, .048*width)
    rough = ridge*(.37*fault+.21*crosscut+.23*grain-.58*joint-.35*step)
    pos = local+rough[:, None]*_unit(u)
    pos[:, 0] += .16*pos[:, 1]-.08*pos[:, 2]
    pos[:, 2] += .073*pos[:, 1]-.09*pos[:, 0]
    bed = ground(pos[:, ::2])-y
    foot = np.clip((.23-u[:, 1])/.97, 0., 1.)
    pos[:, 1] -= foot*np.maximum(0., floor-bed+.55)

    tint = np.ones((len(u), 4))
    contact = np.clip((pos[:, 1]-bed)/1.07, 0., 1.)
    light = np.clip(.37+.11*grain+.10*patina+.08*crosscut-.15*joint-.08*step, .13, .69)
    tint[:, :3] = ((.43+.57*contact)*light)[:, None]*[.87, .88, .90]
    iron = np.clip(.39-.76*patina+.23*grain, 0., 1.)
    tint[:, :3] *= 1.+iron[:, None]*[.29, .08, -.13]
    moss = np.clip((u[:, 1]-.38)*2., 0., 1.)*np.clip(.44+.54*patina+.45*grain, 0., 1.)
    tint[:, :3] *= 1.+moss[:, None]*[.39, .58, -.35]
    return pos, tri, tint


def _cap(pos, tint, origin, width, roof, ground, rng):
    """Truncate the crown along a fault and tip small slabs onto one side."""
    x, y, z = origin
    crack = pos[:, 0]+pos[:, 2]*rng.uniform(-.61, .44)-width*rng.uniform(-.19, .24)
    notch = np.clip(1.-abs(crack)/max(.62, .119*width), 0., 1.)
    lip = np.clip((crack+.057*width)/(.114*width), 0., 1.)
    erosion = noise(pos[:, 0]*.91+x, pos[:, 2]*.74+z)
    cap = np.clip((pos[:, 1]-.28*roof)/(.72*roof), 0., 1.)
    tint[:, :3] *= 1.-(.24*cap*notch)[:, None]
    if width >= _LARGE:
        pos[:, 1] -= cap*roof*(.122*notch+.084*lip-.052*erosion)
        dip = pos[:, 1]+pos[:, 0]*.16-pos[:, 2]*.09
        step = np.clip((dip-rng.uniform(.25, .55)*roof)/.85, -1., 1.)
        pos[:, 0] += .16*step
        pos[:, 2] += .073*step
        tint[:, :3] *= 1.-(.14*np.maximum(0., 1.-abs(step)))[:, None]
    else:
        pos[:, 1] -= cap*roof*(.053*notch+.12*lip-.065*erosion)
        pos[:, 2] *= .84
        pos[:, 0] += .18*pos[:, 1]
        pos[:, 1] += (pos[:, 0]*rng.uniform(-.15, .18)+pos[:, 2]*.20)*cap
    soil = np.clip(1.-(pos[:, 1]+y-ground(pos[:, ::2]))/.47, 0., 1.)
    tint[:, :3] *= 1.+soil[:, None]*[.24, .13, -.11]


def _limit_displacement(base, tri, offset):
    """Ease sharp folds and avoid making existing thin corners thinner."""
    q = base[tri]
    normal = np.cross(q[:, 1]-q[:, 0], q[:, 2]-q[:, 0])
    length = np.linalg.norm(normal, axis=1)
    if np.any(length < 1.e-9):
        raise ValueError("Degenerate outcrop face before displacement")
    # Triangle quality is one at equilateral and tends to zero at collapse.
    shape = 2*np.sqrt(3)*length/((q-np.roll(q, 1, axis=1))**2).sum(axis=(1, 2))
    threshold = np.minimum(.195, .98*shape)
    # A thin displaced shelf must not turn a skylit cliff into a row of
    # downward-facing triangles. A naturally undercut wall keeps its dip.
    min_up = np.minimum(.03, normal[:, 1]/length-.04)
    strength = np.ones(len(base))
    p = base+offset
    offset = p-base
    for _ in range(32):
        q = p[tri]
        area = np.cross(q[:, 1]-q[:, 0], q[:, 2]-q[:, 0])
        magnitude = np.linalg.norm(area, axis=1)
        quality = 2*np.sqrt(3)*magnitude/((q-np.roll(q, 1, axis=1))**2).sum(axis=(1, 2))
        bad = ((quality < threshold) | (area[:, 1] < min_up*magnitude) |
               ((area*normal).sum(axis=1) < .81*magnitude*length))
        if not np.any(bad):
            return p
        strength[tri[bad].ravel()] *= .68
        p = base+offset*strength[:, None]
    raise ValueError("Unresolved sliver in fractured outcrop")


def _ledges(p, tri, tint, origin, width, roof, rng):
    """Expose harder rock below narrow recesses on the broad end faces."""
    x, _, z = origin
    scale = np.clip(width/7., .54, 1.)
    h, s = p[:, 1], p[:, 2]
    bed = h-rng.uniform(.26, .42)*s + .085*noise(s*.84+x, h*.48+z)
    grain = noise((s-.22*h)*.94+x, (h+.3*s)*.89+z)
    mask = np.clip((h+.28)/1.1, 0., 1.)
    slide, stain, shelf = np.zeros((3, len(h)))
    for f in ([.22, .55, .78] if roof > 8 else [.32, .71]):
        level = f*roof + rng.uniform(-.17, .17)*s + rng.uniform(-.25, .25)
        t = (bed-level)/(.77*scale+.04)
        drift = rng.uniform(-1.6, 1.6)
        broken = np.clip(.83+.38*noise(.51*s+drift+z, level*.35+x), .25, 1.)
        lip = np.maximum(0., 1.-abs(t+.58)*.76)
        groove = np.maximum(0., 1.-abs(t-.37)*1.31)
        slide += broken*(.51*groove-.37*lip)
        stain = np.maximum(stain, broken*groove)
        shelf = np.maximum(shelf, broken*lip)
    crack = s-.28*h+.11*grain+width*rng.uniform(.06, .27)
    fault = np.clip(1.-abs(crack)/(.85*scale+.08), 0., 1.)
    scar = np.clip(1.-abs(bed+.61*s-.49*roof)/(.53*scale+.18), 0., 1.)
    slide += .49*fault+.21*scar+.093*grain
    offset = np.zeros_like(p)
    offset[:, 0] = scale*mask*slide
    offset[:, 1] = -.34*scale*fault*np.clip((h-.5*roof)/(.30*roof), 0., 1.)
    shade = np.clip(1.+.18*shelf-.24*stain-.31*fault-.12*scar, .55, 1.22)
    tint[:, :3] *= (1.+mask*(shade-1.))[:, None]
    return _limit_displacement(p, tri, offset)


def _weather(pos, tri, tint, normals, origin, roof, ground):
    """Stain recesses with runoff and restrict lichen to high, open ledges."""
    x, y, z = origin
    # On a closed oriented mesh the outgoing edges visit each neighbor once.
    # Their mean direction points out of a concave corner.
    start = tri.ravel()
    end = np.roll(tri, -1, axis=1).ravel()
    delta = pos[end]-pos[start]
    inward = (delta*normals[start]).sum(axis=1)/np.maximum(1.e-9, np.linalg.norm(delta, axis=1))
    recess = _smooth((np.bincount(start, inward)/np.bincount(start)-.022)/.24)
    u, h, v = pos.T
    exposed = _smooth((h-(ground(pos[:, ::2])-y)-.19)/.64)
    rain = noise(1.09*v+x+.12*noise(v+z, h*.74), h*.21+u*.14)
    flow = _smooth((rain-.16)/.49)*(1.-_smooth((abs(normals[:, 1])-.24)/.45))
    mineral = noise((u-.39*h)*1.5+x, (v+.31*h)*1.4+z)
    pale = noise((u+.3*v)/.89+x, (v-.2*u)/1.07+z)
    high = _smooth((h/roof-.38)/.25)*_smooth((normals[:, 1]-.17)/.45)
    flakes = _smooth((pale+.28*mineral-.29)/.42)
    bloom = high*flakes*(1.-recess)*(1.-flow)*exposed
    # Linear RGB relative to the neutral rock sheet. Preserve contact and alpha.
    rgb = tint[:, :3]
    bed = rgb*(1.+exposed[:, None]*np.array([-.018, .012, .09]))
    weathered = bed*((1.+.09*mineral)*(1.-.44*recess)*(1.-.20*flow))[:, None]
    rgb[:] += exposed[:, None]*(weathered-rgb)
    rgb[:] += .88*bloom[:, None]*([.91, .88, .62]-rgb)
    np.clip(rgb, 0., 1., out=rgb)


def _projection(unit, tri):
    """Grow planar UV charts over smooth edges while preserving texel density."""
    edges = np.sort(tri[:, [[0, 1], [1, 2], [2, 0]]].reshape(-1, 2), axis=1)
    _, mapped = np.unique(edges, axis=0, return_inverse=True)
    pair = np.argsort(mapped.ravel()).reshape(-1, 2)//3
    concordance = np.sum(unit[pair[:, 0]]*unit[pair[:, 1]], axis=1)
    parent = list(range(len(tri)))
    counts = [1]*len(tri)
    # Each bit represents a signed axis that retains at least half the
    # sheet resolution in the most foreshortened direction of the face.
    score = np.column_stack([unit, -unit])
    bits = 1 << np.arange(6)
    valid = ((score >= .50)@bits).tolist()

    def root(i):
        while parent[i] != i:
            parent[i] = parent[parent[i]]
            i = parent[i]
        return i

    for i, j in pair[np.argsort(-concordance, kind='stable')].tolist():
        a, b = root(i), root(j)
        if a == b or not valid[a] & valid[b]:
            continue
        if counts[a] < counts[b]:
            a, b = b, a
        parent[b] = a
        counts[a] += counts[b]
        valid[a] &= valid[b]
    labels = np.array([root(i) for i in range(len(tri))])
    summed = np.zeros_like(score)
    np.add.at(summed, labels, score)
    choices = np.array(valid)[:, None] & bits
    return np.where(choices, summed, -np.inf).argmax(axis=1)[labels] % 3


def _surface(pos, tri, tint, normals, unit, period, phase):
    """Split only UV and normal seams, after all per-vertex operations."""
    axis = _projection(unit, tri)
    sign = (unit[np.arange(len(tri)), axis] < 0).astype(int)
    key, remap = np.unique(tri*6+(axis*2+sign)[:, None], return_inverse=True)
    tri = remap.reshape(-1, 3)
    idx = key//6
    pos, normals, tint = pos[idx], normals[idx], tint[idx]
    plane = (key % 6)//2
    uv = np.take_along_axis(pos, np.array([[2, 1], [0, 2], [0, 1]])[plane], axis=1)
    uv[:, 0] *= np.where((key % 2) == (plane == 2), 1., -1.)
    uv[:, 1] *= -1.
    uv = uv/period+phase
    # Split corners that would otherwise shade through a sharp break.
    faces, corners = np.where(np.einsum("ni,nji->nj", unit, normals[tri]) < .79)
    if len(faces):
        original = tri[faces, corners]
        tri[faces, corners] = len(pos)+np.arange(len(faces))
        pos = np.vstack((pos, pos[original]))
        normals = np.vstack((normals, unit[faces]))
        uv = np.vstack((uv, uv[original]))
        tint = np.vstack((tint, tint[original]))
    return pos, normals, uv, tri, tint


def _split_runoff(mesh, selected):
    """Split exposed triangles while retaining conforming edges across charts."""
    pos, normals, uv, tri, tint = mesh
    if not np.any(selected):
        return mesh
    edges = np.sort(tri[:, [[0, 1], [1, 2], [2, 0]]], axis=2).astype(np.int64)
    # Decide by position, allocate by original corner index pair. Two copies of a
    # crease get the same midpoint position, but each retains its own UV and normal.
    _, weld = np.unique(pos, axis=0, return_inverse=True)
    physical = np.sort(weld.ravel()[edges], axis=2)
    code = physical[:, :, 0]*len(pos)+physical[:, :, 1]
    mark = np.isin(code, code[selected])
    corner = edges[mark]
    pair, mid = np.unique(corner[:, 0]*len(pos)+corner[:, 1], return_inverse=True)
    pairs = np.column_stack(np.divmod(pair, len(pos)))
    ids = np.full_like(tri, -1, dtype=np.int64)
    ids[mark] = mid.ravel()+len(pos)

    def extend(data):
        return np.vstack((data, data[pairs].mean(axis=1)))

    # Cyclically rotate a transition triangle so that its first edge (or
    # its first two edges) is marked. Never add a T junction along a seam.
    p = extend(pos)
    count = mark.sum(axis=1)
    groups = [tri[count == 0]]
    for size in (1, 2, 3):
        keep = count == size
        start = (mark[keep] & ~np.roll(mark[keep], 1, axis=1)).argmax(axis=1)
        order = (start[:, None]+np.arange(3)) % 3
        a, b, c = np.take_along_axis(tri[keep], order, axis=1).T
        i, j, k = np.take_along_axis(ids[keep], order, axis=1).T
        if size == 1:
            children = [(a, i, c), (i, b, c)]
        elif size == 2:
            # Bisect the remaining quad along the shorter diagonal.
            first = np.sum((p[a]-p[j])**2, axis=1) < np.sum((p[c]-p[i])**2, axis=1)
            children = [(i, b, j), (a, i, np.where(first, j, c)), (np.where(first, a, i), j, c)]
        else:
            children = [(a, i, k), (i, b, j), (k, j, c), (i, j, k)]
        groups.extend(np.column_stack(child) for child in children)
    n = np.vstack((normals, _unit(normals[pairs].mean(axis=1))))
    return p, n, extend(uv), np.vstack(groups), extend(tint)


def _rainfall(points, faces, exposed):
    """Collect projected rain area and drain strictly downhill on a welded shell."""
    a, b, c = points[faces].transpose(1, 0, 2)
    cross = np.cross(b-a, c-a)
    up = np.maximum(0., cross[:, 1])
    start = faces.ravel()
    end = np.roll(faces, -1, axis=1).ravel()
    count = len(points)
    collected = np.bincount(start, np.repeat(up/6., 3), minlength=count)*exposed
    normal = np.zeros_like(points)
    for corners in faces.T:
        np.add.at(normal, corners, cross)
    # Each edge of a closed oriented mesh occurs in both directions. Only
    # the descending half carries water. Loss is per metre, independent of
    # how many subdivisions lie along that edge. Buried tips absorb flow.
    keep = points[start, 1] > points[end, 1]
    start, end = start[keep], end[keep]
    edge = points[start]-points[end]
    distance = np.linalg.norm(edge, axis=1)
    weight = (edge[:, 1]/distance)**6
    weight /= np.bincount(start, weight, minlength=count)[start]
    weight *= np.exp(-.26*distance)*exposed[end]
    flow = collected.copy()
    # Advect only the remaining pulse. This acyclic graph always drains.
    while collected.max() > 1.e-8:
        collected = np.bincount(end, collected[start]*weight, minlength=count)
        flow += collected
    # Each vertex collects a share of the adjacent faces. Express the stain
    # at a reference 20 cm spacing so coarse regions do not look soaked.
    patch = np.bincount(faces.ravel(), np.repeat(np.linalg.norm(cross, axis=1)/6., 3),
                        minlength=count)
    factor = np.clip(.20/np.sqrt(np.maximum(patch, .0001)), .25, 2.)
    return flow*factor, _unit(normal)


def apply_runoff(mesh, origin, yaw, sample, *, subdivide=True):
    """Stain a closed, oriented rock mesh in local metres before export.

    Use the same origin, yaw and world XZ ground sampler as blade(). The
    original mesh is untouched. Set subdivide=False for an existing dense
    surface. Output tints remain linear RGBA, including the input alpha.
    """
    x, y, z = origin
    rotation = np.array([[np.cos(yaw), -np.sin(yaw)], [np.sin(yaw), np.cos(yaw)]])

    def clearance(p):
        levels = np.asarray(sample(p[:, ::2]@rotation+[x, z]), dtype=float)
        if levels.shape != (len(p),) or not np.isfinite(levels).all():
            raise ValueError("Expected one finite ground elevation per XZ pair")
        return p[:, 1]+y-levels

    pos, normals, uv, tri, tint = mesh
    if subdivide:
        a, b, c = pos[tri].transpose(1, 0, 2)
        facing = _unit(np.cross(b-a, c-a))[:, 1]
        selected = (clearance(pos)[tri].mean(axis=1) > .12) & (facing > -.35)
        pos, normals, uv, tri, tint = _split_runoff(mesh, selected)
    points, weld = np.unique(pos, axis=0, return_inverse=True)
    weld = weld.ravel()
    exposed = _smooth((clearance(points)-.19)/.56)
    flow, face = _rainfall(points, weld[tri], exposed)

    u, h, v = points.T
    iron = noise(u*.91+v*1.11+x, h*.31+.24*v+z)
    flakes = noise(u*2.35+v*.63+x, v*1.94-h*.74+z)
    # Confine the darkest tracks to concentrated channels. Fragments of
    # lichen follow dipping strata and break where the water scours them.
    streak = _smooth((flow-.035)/.094)
    drip = _smooth((.74-np.abs(face[:, 1]))/.54)*_smooth((flow*(1.+.46*iron)-.032)/.076)
    strata = noise(u*.77+v*1.04+x, h*3.84-.91*u+.36*v+.22*iron+z)
    pale = _smooth((face[:, 1]-.24)/.42)*_smooth((.58*flakes+.92*strata+.23*iron-.31)/.36)
    pale *= 1.-.76*streak
    tone = (.89+.10*iron+.14*flakes)*(1.-.57*drip)*(1.-.23*streak)
    rgb = tint[:, :3]*tone[weld, None]
    rgb *= 1.+iron[weld, None]*[.16, .035, -.075]
    rgb += .32*pale[weld, None]*([.48, .48, .39]-rgb)
    result = tint.copy()
    result[:, :3] += exposed[weld, None]*(np.clip(rgb, 0., 1.)-tint[:, :3])
    return pos, normals, uv, tri, result


def blade(origin, yaw, width, stretch, sample, *, weathering=False, runoff=False, period_metres=None):
    """Build a jointed rock in local metres for an opaque, tiling material.

    origin is a world XYZ point on the ground, yaw is in radians, width is
    in metres and width*stretch is nominal height above ground. sample takes
    an (N, 2) world XZ array and returns N ground elevations in metres.

    Returns local positions, unit normals, repeating UVs, triangular indices
    and linear RGBA vertex tints. Weathering adds only vertex color to large
    outcrops. Opt-in runoff refines exposed faces and bakes the flow into
    the vertex tints. Small fragments retain their original contact tint.
    period_metres sets a measured UV repeat on the projection plane.
    """
    x, y, z = origin
    if not np.all(np.isfinite([x, y, z, yaw, width, stretch])) or width <= 0. or stretch <= 0.:
        raise ValueError("Expected finite coordinates and positive rock dimensions")
    rotation = np.array([[np.cos(yaw), -np.sin(yaw)], [np.sin(yaw), np.cos(yaw)]])

    def ground(local):
        levels = np.asarray(sample(local@rotation+[x, z]), dtype=float)
        if levels.shape != (len(local),) or not np.isfinite(levels).all():
            raise ValueError("Expected one finite ground elevation per XZ pair")
        return levels

    seed = int(round(abs(x)*71+abs(z)*17))
    roof = width*stretch
    pos, tri, tint = _block(origin, width, roof, ground, np.random.default_rng(seed))
    rng = np.random.default_rng(seed+847)
    large = width >= _LARGE
    # Canonical ordering for chart ties, before the final chips or slab tilt.
    order = None if large else np.lexsort(pos.T[::-1])
    _cap(pos, tint, origin, width, roof, ground, rng)
    if large:
        order = np.lexsort(pos.T[::-1])
    pos, tri, tint = pos[order], np.argsort(order)[tri], tint[order]
    if large:
        rng = np.random.default_rng(seed+1023)
        pos = _ledges(pos, tri, tint, origin, width, roof, rng)
        period = np.clip(.11*width, .74, 1.16)*rng.uniform(.96, 1.10)
    else:
        period = rng.uniform(.96, 1.10)
    np.clip(tint, 0., 1., out=tint)
    a, b, c = pos[tri].transpose(1, 0, 2)
    area = np.cross(b-a, c-a)
    normals = np.zeros_like(pos)
    for indices in tri.T:
        np.add.at(normals, indices, area)
    normals = _unit(normals)
    if large and weathering:
        _weather(pos, tri, tint, normals, origin, roof, ground)
    if period_metres is not None:
        if not math.isfinite(period_metres) or period_metres <= 0.:
            raise ValueError("Expected a finite positive rock sheet period")
        period = period_metres
    mesh = _surface(pos, tri, tint, normals, _unit(area), period, rng.uniform(0., 1., 2))
    return apply_runoff(mesh, origin, yaw, sample) if large and runoff else mesh
