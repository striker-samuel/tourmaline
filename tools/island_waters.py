"""Carve the three catchments of the 40 km Snow Island heightfield."""
import struct

import numpy as np

from island_noise import noise


# Downstream x, z, water surface and half-width, in metres. Level reaches
# widen into glacial lakes. The mouths finish below the 29 m ocean plane.
# Keep the northern descent course and its collision strip untouched.
COURSES = (
    ((-4290, -3500, 1810, 55), (-5110, -3410, 1280, 72), (-5530, -2900, 978, 103),
     (-6100, -2730, 785, 88), (-6700, -3000, 494, 148), (-7460, -3130, 494, 605),
     (-8060, -3250, 494, 490), (-8550, -3350, 494, 126), (-8980, -3190, 369, 108),
     (-9280, -2620, 315, 124), (-9860, -2450, 255, 116), (-10180, -1940, 141, 130),
     (-10440, -1800, 31, 170), (-10700, -1660, 21, 215)),
    ((3800, -3100, 1790, 54), (4430, -2800, 1520, 75), (4750, -2260, 1430, 90),
     (5450, -1990, 1190, 104), (6280, -1980, 927, 92), (7220, -1770, 537, 124),
     (7720, -1630, 386, 132), (8540, -1600, 386, 636), (9330, -1570, 386, 530),
     (9900, -1500, 386, 152), (10410, -1080, 239, 120), (11200, -890, 199, 157),
     (11500, -110, 150, 132), (12100, 220, 91, 158), (12570, 260, 30, 180),
     (12780, 271, 20, 214)),
    ((810, -7900, 1370, 50), (1310, -8430, 950, 73), (1990, -8610, 695, 80),
     (2400, -9180, 545, 97), (2900, -9540, 358, 119), (3540, -9920, 358, 471),
     (4290, -10320, 358, 322), (4680, -10530, 358, 102), (5190, -10650, 165, 92),
     (5620, -10600, 132, 121), (6130, -9900, 119, 106), (6900, -9600, 92, 130),
     (7550, -9900, 78, 118), (8200, -10020, 60, 142), (8530, -10020, 30, 158),
     (8770, -10020, 22, 185)),
)


def lake_air(courses=COURSES):
    """Cover the open basin and taper into the high shoulders and tributaries."""
    zones = []
    for path in courses:
        # Only the level runs are lakes. Ellipsoids overlap along the long
        # axis so a crooked inlet can clear without clearing the whole valley.
        for (x, z, y, width), (xx, zz, yy, radius) in zip(path, path[1:]):
            if y != yy:
                continue
            reach = max(width, radius) + 175.
            zones.append(dict(center=[(x+xx)/2, y, (z+zz)/2],
                              radii=[1.68*reach + .63*abs(x-xx), 400., 1.14*reach + .58*abs(z-zz)],
                              fogScale=.128, aerialScale=.026))
    return zones


def channel(points):
    """Keep the plan smooth and the water height monotonic between stations."""
    from scipy.interpolate import CubicSpline, PchipInterpolator

    p = np.asarray(points, dtype=float)
    distance = np.linalg.norm(np.diff(p[:, :2], axis=0), axis=1)
    stations = np.r_[0, np.cumsum(distance)]
    # Include every authored station, particularly both ends of each lake.
    t = np.concatenate([np.linspace(a, b, int(np.ceil((b-a)/40)), endpoint=False)
                        for a, b in zip(stations, stations[1:])] + [stations[-1:]])
    xz = CubicSpline(stations, p[:, :2], bc_type="natural")(t)
    yr = PchipInterpolator(stations, p[:, 2:])(t)
    return np.column_stack((xz, yr)).astype("f")


def ribbon_edges(points):
    """Match the two shared miters of WaterSettings::AddRiver (x, y, z, full width)."""
    delta = np.diff(points[:, [0, 2]], axis=0)
    step = np.linalg.norm(delta, axis=1)
    if len(points) < 2 or not np.isfinite(points).all() or np.any(step <= .001) or np.any(points[:, 3] <= 0):
        raise ValueError("Invalid river cross section")
    normal = delta[:, ::-1] * [-1, 1] / step[:, None]
    a = np.vstack((normal[0], normal))
    b = np.vstack((normal, normal[-1]))
    denom = 1 + np.sum(a * b, axis=1)
    if np.any(denom < .5):
        raise ValueError("River bend exceeds 120 degrees")
    offset = (a+b) * (.5 * points[:, 3] / denom)[:, None]
    sides = points[:, None, [0, 2]] + offset[:, None, :] * np.array([[[-1.], [1.]]])
    return sides


def _triangles(data, origin=(0., 0.), scale=1., offset=0.):
    """Match the two triangles between each pair of authored sections."""
    if data[:4] != b"TRV1":
        raise ValueError("Expected TRV1 water ribbons")
    cursor = 4
    while cursor < len(data):
        if cursor + 12 > len(data):
            raise ValueError("Short river header")
        n, _, _ = struct.unpack_from("<Iff", data, cursor)
        cursor += 12
        if n < 2 or cursor + 16 * n > len(data):
            raise ValueError("Short river segment")
        p = np.frombuffer(data, "<f4", n*4, cursor).reshape(n, 4)
        cursor += n * 16
        xy = (ribbon_edges(p) - origin)*scale + offset
        for i in range(n-1):
            a, b, c, d = xy[i:i+2].reshape(4, 2)
            for corner, s, t, lo, hi in ((a, b, c, i, i+1), (d, c, b, i+1, i)):
                u, v = s-corner, t-corner
                det = u[0]*v[1] - u[1]*v[0]
                if abs(det) < 1.e-10:
                    continue
                yield np.array([corner, s, t]), (u, v, det, p[lo, 1], p[hi, 1]-p[lo, 1])


def _surface(dx, dz, u, v, det, start, delta):
    across = (dx*v[1] - dz*v[0])/det
    along = (dz*u[0] - dx*u[1])/det
    inside = (across >= -1.e-6) & (along >= -1.e-6) & (across+along <= 1.000001)
    return inside, start + along[inside]*delta


def water_at(data, xz, sea):
    """Sample actual water at proposed roots between the coarser map samples."""
    from scipy.spatial import cKDTree
    xz = np.asarray(xz, dtype=float).reshape(-1, 2)
    result = np.full(len(xz), sea, dtype=float)
    tree = cKDTree(xz)
    for tri, weights in _triangles(data):
        low, high = tri.min(axis=0), tri.max(axis=0)
        # Chebyshev radius includes the entire AABB, even for long lake strips.
        idx = tree.query_ball_point((low+high)*.5, (high-low).max()*.500002, p=np.inf)
        if not idx:
            continue
        dx, dz = (xz[idx]-tri[0]).T
        inside, level = _surface(dx, dz, *weights)
        ids = np.asarray(idx)[inside]
        result[ids] = np.maximum(result[ids], level)
    return result


def water_heights(data, size=2048, *, origin=(-20000., -20000.), span=40000.):
    """Rasterise the actual TRV1 triangles, without joining separate rivers.

    Height above the terrain datum is encoded at the same precision as the
    island DEM. Zero denotes dry land. Shared triangle boundaries overlap
    by a numerical tolerance and the top surface wins at confluences.
    """
    result = np.zeros((size, size), dtype="<u2")
    for tri, weights in _triangles(data, origin, size/span, -.5):
        x0, z0 = np.maximum(0, np.floor(tri.min(axis=0)).astype(int))
        x1, z1 = np.minimum(size, np.ceil(tri.max(axis=0)).astype(int)+1)
        if x0 >= x1 or z0 >= z1:
            continue
        z, x = np.ogrid[z0:z1, x0:x1]
        inside, level = _surface(x-tri[0, 0], z-tri[0, 1], *weights)
        block = result[z0:z1, x0:x1]
        block[inside] = np.maximum(block[inside], np.rint((level+512)*(65535/5120)).clip(1,65535))
    return result


def _smooth(t):
    t = np.clip(t, 0, 1)
    return t * t * (3 - 2 * t)


def bank_radius(x, z, radius):
    """Local waterline before adding the exposed rock ribs."""
    # Keep the broad inlets. A ripple proportional to half-width cut
    # metre-high parallel ridges across the wide reaches of every lake.
    # Rotate two world-space fields and cap the displacement in metres.
    u, v = .8*x+.6*z, .8*z-.6*x
    headland = .13*radius*np.sin(x/107 + z/191)
    fold = np.minimum(.133*radius, 30.)*noise(u/128.+54., v/125.-31.)
    ledge = np.minimum(.064*radius, 8.)*noise((.96*x-.28*z)/45., (.28*x+.96*z)/52.)
    ripple = .08*np.cos(x/38 - z/53)+.045*np.sin(x/14 + z/27)
    wide = _smooth((radius-105.)/68.)
    return radius+headland+wide*(fold+ledge)+(1.-wide)*radius*ripple


def bank_profile(x, z, edge, radius):
    """Alternate alluvial shelves with exposed rock on either bank.

    The sign of edge owns the waterline. The shallows follow the same
    cross section as the exposed bank, including at a lake inlet. Use
    broad shapes that survive the island's ten-metre height samples.
    """
    spur = (np.sin(x/158 + z/89 + .66*np.sin(z/198)) +
            .72*np.cos(z/136 - x/71) + .41*np.sin(x/37 + z/53))
    exposed = _smooth(.42 + .49*spur)
    fan = np.cos(x/27 - z/43 + np.sin(z/23)) * np.sin(x/20 + z/31)
    grade = .14 + .42*exposed + .062*fan
    # Retain the deep channel and the large-scale valley profile. Do
    # not let a wide shelf lift the centre of a high-altitude stream.
    width = np.clip(radius*.28, 16., 45.) * (1. + .24*fan)
    fade = _smooth((abs(edge)-.29*width)/width)
    bank = edge * (grade + fade*(.44-grade))
    ledge = 65. + 13.*spur + 4.*fan
    return np.clip(bank, -np.minimum(.41*radius, 84.), ledge)


def rapid_bed(x, z, arc, side, radius, grade, bed):
    """Expose scoured ribs on steep reaches, keeping a winding chute open.

    All heights are relative to the rendered water surface. The channel
    axis runs downstream in metres. Avoid steps at spline control points
    and keep the relief broad enough to survive a 10 m terrain grid.
    """
    wave = .21*np.sin(arc/92 + z/129) + .11*np.sin(x/69 - z/56)
    chute = _smooth((abs(side - radius*wave) - 13.) / (12. + .11*radius))
    ribs = (np.cos(arc/14 + side/29 + 1.8*np.sin(x/70 + z/102)) +
            .76*np.sin(x/26 + z/13) + .57*np.sin(x/17 - z/24))
    bars = .55*np.cos(side/17 + .64*np.sin(arc/38)) + .59*np.sin(x/69 - z/73)
    ledge = .4 + 5.7*bars + 3.9*ribs
    target = -7.5 + chute*(np.maximum(ledge, -6.5) + 7.5)
    blend = _smooth((grade-.09)/.072) * _smooth((-bed-1.6)/10.)
    return bed + blend * np.maximum(0., target-bed)


def scour_chute(height, ribbons, start, end, *, width, drop):
    """Clear a local sill across a steep side channel in world metres.

    The near mesh interpolates the sculpted samples twice. Concentrate
    the cut against the exposed rock, leaving the opposite shore intact.
    """
    a, b = np.asarray(start, dtype=float), np.asarray(end, dtype=float)
    v = b-a
    if not np.isfinite([*a, *b, width, drop]).all() or width <= 0. or drop < 0. or v@v < 1.e-6:
        raise ValueError("A chute needs two distinct ends, positive width and nonnegative drop")
    pitch = 40000./len(height)
    axis = (np.arange(len(height))+.5)*pitch-20000.
    x0, z0 = axis.searchsorted(np.minimum(a, b)-width)
    x1, z1 = axis.searchsorted(np.maximum(a, b)+width)
    region = np.s_[z0:z1, x0:x1]
    x = axis[None, x0:x1]-a[0]
    z = axis[z0:z1, None]-a[1]
    t = np.clip((x*v[0]+z*v[1])/(v@v), 0., 1.)
    distance = np.hypot(x-v[0]*t, z-v[1]*t)
    y = height[region]
    if not y.size:
        return
    q = np.stack(np.broadcast_arrays(x+a[0], z+a[1]), axis=-1)
    level = water_at(ribbons, q, -np.inf).reshape(y.shape)
    bank = _smooth((6.-(y-level))/3.)
    y -= drop * _smooth(1.-distance/width) * bank


def open_west_mouth(height, ribbons, sea=29.):
    """Lower the blocking ridge after erosion. Return the affected window.

    The river's offshore fade leaves the cliff across the last western
    rapid. Tie the wet rapid at its head to the existing tidal channel.
    Keep the seaward sand fan and all dry ground beyond the valley.
    """
    start = np.array([-10308., -1873.])
    end = np.array([-10522., -1759.])
    length = np.linalg.norm(end-start)
    along = (end-start)/length
    left = np.array([-along[1], along[0]])
    pitch = 40000./len(height)
    axis = (np.arange(len(height))+.5)*pitch-20000.
    x0, z0 = axis.searchsorted(np.minimum(start, end)-180.)
    x1, z1 = axis.searchsorted(np.maximum(start, end)+180.)
    region = np.s_[z0:z1, x0:x1]
    bed = height[region]
    if not bed.size:
        return region
    x, z = np.meshgrid(axis[x0:x1], axis[z0:z1])
    dx, dz = x-start[0], z-start[1]
    u = (dx*along[0] + dz*along[1])/length
    # Bend towards the low side of the saddle. The scour widens into
    # the estuary and fades before the far side of the sand fan.
    bend = _smooth(u/.42) * _smooth((.86-u)/.48)
    side = dx*left[0] + dz*left[1] - 25.*bend
    width = 14. + 18.*_smooth((u-.10)/.46)
    edge = abs(side) - width - 3.*np.sin(x/22.+z/43.)
    ribbon = water_at(ribbons, np.stack((x, z), axis=-1), -np.inf).reshape(bed.shape)
    level = np.maximum(sea, ribbon)
    # A shallow strand on the inside of the bend and rock on the outside.
    grade = .21 + .13*_smooth(.5-side/30.)
    ramp = _smooth((edge-4.)/48.)
    profile = edge*(grade + (.59-grade)*ramp)
    profile = np.maximum(profile, -6.5)
    taper = _smooth((u-.17)/.21)*_smooth((1.-u)/.25)*_smooth((104.-edge)/48.)
    cut = np.maximum(0., bed-level-profile)
    bed -= np.isfinite(ribbon)*taper*cut*_smooth(cut/2.)
    return region

def fit_west_outlet(ribbons, sea=29.):
    """Keep the western tidal ribbon buried in both banks at the sea.

    The wide valley cut is intentional. Narrow the visible ribbon only
    after shaping the terrain, or a vertical lip survives in the valley.
    """
    if ribbons[:4] != b"TRV1" or len(ribbons) < 16:
        raise ValueError("Expected TRV1 water ribbons")
    count, = struct.unpack_from("<I", ribbons, 4)
    if count < 2 or 16+count*16 > len(ribbons):
        raise ValueError("Invalid western reach")
    result = bytearray(ribbons)
    # COURSES[0] is the western catchment. Its sand fan reaches the
    # 29 m ocean plane well before the last cross section. Fit that
    # channel to the 192 m throat, widening smoothly into the rapids.
    west = np.frombuffer(result, "<f4", count*4, 16).reshape(count, 4)
    rise = np.maximum(0., west[:, 1] - sea - 2.)
    west[:, 3] = np.minimum(west[:, 3], 192. + 4.*rise*rise)
    return bytes(result)


def finish_bed(height, ribbons):
    """Sculpt fine drainage after erosion, so local edits keep the original seed."""
    # Broken Steps. A braid rejoins the west inlet below a sloping
    # granite shelf. It needs room for the bank and the glacier-fed run.
    scour_chute(height, ribbons, (-6398., -2735.), (-6414., -2741.), width=9.5, drop=3.2)


def _cut(height, clearing, valley, points, water):
    """Project onto the ribbon in metres, once across all tile boundaries."""
    from scipy.spatial import cKDTree

    pitch = 40000 / len(height)
    axis = (np.arange(len(height), dtype="f") + .5) * pitch - 20000
    centers = points[:, :2]
    arc = np.r_[0., np.linalg.norm(np.diff(centers, axis=0), axis=1).cumsum()]
    grade = -np.gradient(points[:, 2], arc)
    margin = 2.8 * points[:, 3].max() + 210
    x0, z0 = np.searchsorted(axis, centers.min(axis=0) - margin)
    x1, z1 = np.searchsorted(axis, centers.max(axis=0) + margin)
    tree = cKDTree(centers)
    for row in range(z0, z1, 96):
        area = np.s_[row:min(z1, row+96), x0:x1]
        x, z = np.meshgrid(axis[area[1]], axis[area[0]])
        pos = np.stack((x, z), axis=-1)
        _, k = tree.query(pos)
        # Choose the closest of the two adjoining line segments. Interpolate
        # the same profile the GPU uses rather than cutting discrete steps.
        def project(i):
            step = points[i+1] - points[i]
            vec = step[:, :, :2]
            t = ((pos - centers[i]) * vec).sum(axis=2) / (vec * vec).sum(axis=2)
            p = points[i] + t.clip(0, 1)[:, :, None] * step
            dx, dz = x - p[:, :, 0], z - p[:, :, 1]
            side = np.copysign(np.hypot(dx, dz), dz*vec[:, :, 0] - dx*vec[:, :, 1])
            return side, p[:, :, 2], p[:, :, 3], arc[i] + t.clip(0, 1)*(arc[i+1]-arc[i])

        a = project(np.maximum(k-1, 0))
        b = project(np.minimum(k, len(points)-2))
        use_a = abs(a[0]) < abs(b[0])
        side, level, radius, s = (np.where(use_a, u, v) for u, v in zip(a, b))
        dist = abs(side)
        # Vary both banks independently. Keep the water mesh buried under
        # the bank, well beyond its intersection with the sculpted ground.
        reach = bank_radius(x, z, radius)
        edge = dist - reach
        bank = bank_profile(x, z, edge, radius)
        # A steep, curving ribbon can be several metres higher on one
        # side than projection onto its centreline predicts. Reference
        # the same triangle surface as the game when lifting the bed.
        wet = (bank < -1.6) & (water[area] > 0) & (radius < 200.)
        surface = water[area][wet] * (5120./65535.) - 512.
        y = level[wet] + bank[wet] - surface
        lifted = rapid_bed(x[wet], z[wet], s[wet], side[wet], radius[wet],
                           np.interp(s[wet], arc, grade), y)
        bank[wet] += lifted-y
        weight = 1 - _smooth((edge - 50 - .17*radius) / (170 + 1.18*radius))
        # Bury the head of the ribbon in the spring and let its outlet
        # pass under the ocean. Do not construct a levee out at sea.
        tangent = centers[1] - centers[0]
        spring = ((x-centers[0, 0])*tangent[0] + (z-centers[0, 1])*tangent[1]) / np.linalg.norm(tangent)
        weight *= _smooth((spring - 110) / 135) * _smooth((level - 24) / 18)
        source = height[area]
        source += weight * (level + bank - source)
        stream = _smooth(spring / 100)
        clearing[area] = np.maximum(clearing[area], stream * (1 - _smooth((edge - 16) / 64)))
        wet = stream * (1 - _smooth((edge - 45) / (240 + 95*np.sin(z/210 + x/300))))
        valley[area] = np.maximum(valley[area], wet * _smooth((level-45)/85))


def carve(height, folder):
    """Write TRV1 chains and return canopy exclusion and riparian masks."""
    clearing = np.zeros_like(height)
    valley = np.zeros_like(height)
    data = bytearray(b"TRV1")
    channels = [channel(course) for course in COURSES]
    for points in channels:
        ribbon = points[:, [0, 2, 1, 3]].astype("<f4")
        ribbon[:, 3] = 2 * (1.25 * ribbon[:, 3] + 42)
        data.extend(struct.pack("<Iff", len(points), 3.4, .57))
        data.extend(ribbon.tobytes())
    water = water_heights(data, len(height))
    for points in channels:
        _cut(height, clearing, valley, points, water)
    (folder / "rivers.bin").write_bytes(data)
    return clearing, valley
