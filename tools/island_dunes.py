"""Wind deposits on exposed sand in the 40 km island build."""
import cv2
import numpy as np

from forest_descent import _groves
from island_population import cell_noise, near_ground, route_clearance, surface_grade


def _fade(t):
    a = np.clip(t, 0., 1.)
    return a*a*(3.-2.*a)


def exterior_sea(height, sea):
    """Exclude inland depressions, even those below mean sea level."""
    _, labels = cv2.connectedComponents((height <= sea).astype("u1"), connectivity=4)
    coast = np.unique(np.r_[labels[0], labels[-1], labels[:, 0], labels[:, -1]])
    return np.isin(labels, coast[coast != 0])


def coast_crossings(height, ocean, sea):
    """Interpolated zero crossings in sample coordinates, returned as (x, z)."""
    parts = []
    for field, water, axis in ((height, ocean, 0), (height.T, ocean.T, 1)):
        j, i = np.nonzero(water[:, 1:] != water[:, :-1])
        a, b = field[j, i], field[j, i+1]
        t = (sea-a)/(b-a)
        parts.append(np.column_stack((i+t, j) if axis == 0 else (j, i+t)))
    return np.concatenate(parts)


def foreshore(height, dry, trees, protected, route, sea, *, span=40000.):
    """Cut a sloping swash zone into sand at the foot of exposed dunes.

    Work from the connected, interpolated shoreline. A height band alone
    would also flatten rock headlands, inland hollows and the river mouths.
    The active beach narrows in steep coves and fades into the slip face.
    """
    from scipy.spatial import cKDTree

    pitch = span/len(height)
    ocean = exterior_sea(height, sea)
    coast = coast_crossings(height, ocean, sea)
    if not len(coast):
        return
    eligible = (dry > 83) & (trees < 28) & (height > sea) & (height < sea+28.)
    if protected is not None:
        eligible &= protected < .01
    j, i = np.nonzero(eligible[1:-1, 1:-1])
    i, j = i+1, j+1
    d = cKDTree(coast).query(np.column_stack((i, j)), distance_upper_bound=79./pitch)[0]
    use = np.isfinite(d)
    if not use.any():
        return
    i, j, d = i[use], j[use], d[use]*pitch
    x, z = (np.array([i, j], dtype="f")+.5)*pitch - .5*span
    rise = height[j, i]-sea
    slope = np.hypot(height[j, i+1]-height[j, i-1], height[j+1, i]-height[j-1, i])/(2*pitch)
    weight = _fade((dry[j, i]-83.)/79.) * _fade((28.-trees[j, i])/23.)
    weight *= _fade((route_clearance(x, z, route)-135.)/44.)
    weight *= _fade((.73-slope)/.29)*_fade((28.-rise)/12.)
    # Use a broad, shallow ramp and a slightly raised line of storm debris.
    # Near the water keep the sign of every sample and never fill a hollow.
    swell = _groves(x/143.+13., z/121.-87.)
    drift = _groves(x/56.-9., z/45.+27.)
    width = np.clip(23.+7.*swell+5.*drift-9.*slope, 12., 34.)
    weight *= _fade((width+43.-d)/43.)
    berm = .47*np.exp(-((d-width)*.135)**2)
    grade = np.clip(.109+.029*drift+.017*swell, .082, .156)
    cut = np.clip(rise-np.maximum(.09, d*grade+berm), 0., 8.5)
    height[j, i] -= weight*cut


def sculpt(height, sand, canopy, clearing, route, sea, *, span=40000.):
    """Displace the source bed before quantization, collision and placement.

    All coordinates refer to sample centres. Analysing the original grade
    before the write keeps one deposit from seeding the next across a tile.
    """
    size = len(height)
    pitch = span / size
    dry = cv2.resize(sand, (size, size), interpolation=cv2.INTER_AREA)
    trees = cv2.resize(canopy, (size, size), interpolation=cv2.INTER_AREA)
    viable = (dry > 112) & (trees < 56) & (height > sea+2) & (height < sea+490)
    if clearing is not None:
        viable &= clearing < .02
    # Work on the dry fraction of the map, including the neighbours used
    # for the grade. Leave the outside border intact.
    j, i = np.nonzero(viable[1:-1, 1:-1])
    i, j = i+1, j+1
    x, z = (np.array([i, j], dtype="f") + .5)*pitch - .5*span
    slope = np.hypot(height[j, i+1]-height[j, i-1], height[j+1, i]-height[j-1, i]) / (2*pitch)
    shore = height[j, i]-sea
    weight = _fade((dry[j, i]-112.)/104.) * _fade((56.-trees[j, i])/48.)
    weight *= _fade((shore-2.)/7.) * _fade((490.-shore)/200.)
    weight *= _fade((.35-slope)/.26) * _fade((route_clearance(x, z, route)-90.)/100.)

    # Long transverse crests with an upwind ramp and shorter slip face.
    # Split the ends into secondary ridges where the wind changes direction.
    u, v = .94*x - .34*z, .34*x + .94*z
    fetch = _groves(u/170.+72., v/120.-41.)
    bend = _groves(u/138.-17., v/88.+51.)
    phase = (u+31.*bend+17.*fetch) * (2*np.pi/74.)
    crest = np.sin(phase-.40*np.sin(phase))
    slip = np.sin(2.08*phase + .049*v + 2.7*_groves(u/82., v/65.))
    # The troughs remain above high tide even at the edge of the mask.
    height[j, i] += weight * ((2.57+1.16*fetch)*(.64+crest) + .86*slip)
    foreshore(height, dry, trees, clearing, route, sea, span=span)


def pasture_sites(height, sand, canopy, route, bumps, sea, levels, roads):
    """Broken granite and sheltered tussocks on open turf above the strand."""
    from island_skirts import terrain_y

    n = len(height)
    dry = cv2.resize(sand, (n, n), interpolation=cv2.INTER_AREA)
    shade = cv2.resize(canopy, (n, n), interpolation=cv2.INTER_AREA)
    # Select shallow shelves, excluding the tide line, dunes, forest
    # and uplands. Leave empty runs between the wind-aligned deposits.
    kernel = np.ones((3, 3), "u1")
    rise = cv2.dilate(height, kernel) - cv2.erode(height, kernel)
    j, i = np.nonzero((height > sea+6.) & (height < sea+34.) & (rise < 3.3) &
                      (shade < 30) & (dry > 10) & (dry < 95))
    cell = (j*n+i).astype("u4")
    def jitter(k):
        return cell_noise(cell, k).astype(float)

    center = (np.column_stack((i+jitter(71), j+jitter(72)))*(40000./n))-20000.
    keep = jitter(68) < .28 + .24 * _groves(*(center/54.).T)
    center, cell = center[keep], cell[keep]
    if not len(cell):
        return
    flood = cv2.dilate(levels, kernel) if levels is not None else None
    def sites(q, size):
        y = near_ground(height, q, bumps, sea)
        soil = terrain_y(sand, q)
        ok = (y > sea+5.) & (y < sea+36.) & (soil > 6.) & (soil < 99.)
        ok &= (terrain_y(canopy, q) < 33.) & (np.linalg.norm(surface_grade(height, q, bumps, sea), axis=1) < .19)
        if flood is not None:
            ok &= y > terrain_y(flood, q)*(5120./65535.) - 512. + 2. + size
        ok &= route_clearance(*q.T, route) > 90.+size
        if roads is not None:
            ok &= roads.query(q, 16.)[0] > 9.+size
        return y, ok

    size = 1.65 + 1.65*jitter(74)**2
    y, ok = sites(center, size)
    angle = .44 + .91*(jitter(75)-.5)
    axis = np.column_stack((np.cos(angle), -np.sin(angle)))
    cross = axis[:, ::-1]*[-1., 1.]
    # The boulders are half embedded by the existing erratic placement
    # rule. The lee side carries the taller growth, thinning downwind.
    for k in np.flatnonzero(ok):
        yield "erratic", center[k,0], y[k], center[k,1], angle[k], size[k], 1.
    # A weathered outcrop sheds a few smaller fragments along its
    # strike. Keep the centre open, with occasional pairs tucked against
    # one end. Retain the host granite and avoid touching parallel faces.
    flank = np.where(jitter(121) < .5, -1., 1.)
    broken = jitter(122) < .83
    previous = []
    for m in range(4):
        lane = 123 + 6*m
        tip = flank if m < 3 else -flank
        length = (.63+.65*jitter(lane)**1.5)*(1. if m == 0 else .82)
        across = (jitter(lane+1)-.5)*(.60+.25*m)
        radial = .41*size + (.1+.37*m)*jitter(lane+2) + .24*length
        q = center + axis*(tip*radial)[:,None] + cross*across[:,None]
        h, valid = sites(q, length)
        valid &= ok & broken & (jitter(lane+3) < 1.-.19*m)
        for other, width, placed in previous:
            gap = .35*(width+length)
            valid &= ~placed | (np.sum((q-other)**2, axis=1) > gap**2)
        previous.append((q, length, valid))
        yaw = angle + (jitter(lane+4)-.5)*2.1
        stretch = .86+.24*jitter(lane+5)
        for k in np.flatnonzero(valid):
            yield "turfchip", q[k,0], h[k], q[k,1], yaw[k], length[k], stretch[k]
    for m in range(7):
        lane = 76+6*m
        kind = "roadheath" if m in (0, 6) else "roadtuft"
        drift = .58 + 2.7*jitter(lane)**1.8
        side = 2.*jitter(lane+1)-1.
        q = center + axis*(.45*size+drift)[:, None] + cross*(side*(.56+.48*drift))[:, None]
        # Small flowering heath spills past the ends of the stones.
        # Taller seed heads still stand in their wind shadow.
        bloom = kind == "roadheath"
        if bloom:
            sign = -flank if m else flank
            q = center + axis*(sign*(.49*size+.18+.29*drift))[:,None] + cross*(side*.88)[:,None]
        scale = (.57+.69*jitter(lane+2))*(.68 if bloom else 1.14)
        h, valid = sites(q, scale)
        valid &= ok & (jitter(lane+3) < (.63 if bloom else .97-.1*drift))
        yaw = 2.*np.pi*jitter(lane+4)
        stretch = .78+.48*jitter(lane+5)
        for k in np.flatnonzero(valid):
            yield kind, q[k,0], h[k], q[k,1], yaw[k], scale[k], stretch[k]


def turf_variants(sites, groups):
    """Use distinct granite scans for a stone and its nearest fragments."""
    from island_population import prototype_at
    from scipy.spatial import cKDTree

    scans = groups["erratic"]
    palette = {"erratic": ["erratic"], "turfchip": ["erratic"]}
    rocks = [s for s in sites if s[0] in palette]
    if not rocks or len(scans) < 2:
        return {}
    # Lock the host choices first. Assign the largest fragments next.
    # An undersized palette falls back to prototype_at for the remainder.
    rocks.sort(key=lambda s: (s[0] != "erratic", -s[5], s[1], s[3]))
    coords = np.array([(s[1], s[3]) for s in rocks])
    tree = cKDTree(coords)
    chosen = {}
    result = {}
    for i, (kind, x, _, z, _, width, _) in enumerate(rocks):
        _, _, path, _ = prototype_at(kind, x, z, palette, groups)
        if kind == "erratic":
            chosen[i] = path
            continue
        used = {chosen[j] for j in tree.query_ball_point(coords[i], 3.25) if j in chosen}
        if path in used:
            for scan, key in scans:
                if scan not in used:
                    result[kind, x, z] = "erratic", scan, key
                    path = scan
                    break
        chosen[i] = path
    return result


def beach_scans(library):
    """Match the LOD0 palettes once. Require a complete atlas for each scan."""
    stones, timbers, ribs = [], [], []
    root = library / "prototypes"
    for path in sorted((root / "strand/painted").glob("Aset_*_LOD0-*.npz")):
        key = path.stem.partition("_LOD")[0]
        if not all((library / "sources" / key / layer).is_file()
                   for layer in ("Diffuse.png", "nor_gl.png", "Rough.png")):
            raise ValueError(f"Incomplete strand material for {key}")
        with np.load(path, allow_pickle=False) as data:
            length = float(data["extentMetres"])
        if not np.isfinite(length) or length <= 0.:
            raise ValueError(f"Bad strand extent for {key}")
        group = stones if key.startswith("Aset_rock_") else timbers
        group.append((path, key, length))
    if stones:
        # A long wall of exposed basement can stand at the head of a
        # beach. Do not blow a metre-wide granite scan up to cliff scale.
        for path in sorted((root / "bank/painted").glob("Aset_rock_granite_X_*_LOD0-0.npz")):
            with np.load(path, allow_pickle=False) as data:
                length = float(data["extentMetres"])
            if np.isfinite(length) and length > 6.:
                ribs.append((path, path.stem.partition("_LOD")[0], length))
    return stones, timbers, ribs


def beach_variants(sites, sand, sea, scans, *, palette=None, groups=None):
    """Choose stock by physical width on the exposed strand only."""
    from island_population import prototype_at
    from island_skirts import terrain_y
    from scipy.spatial import cKDTree
    import hashlib
    import struct

    stones, timbers, ribs = scans
    if not (stones or timbers):
        return {}
    volcanic = [item for item in stones if item[1].startswith("Aset_rock_volcanic_")]
    rows = [s for s in sites if s[0] in ("coast", "shingle", "wrack", "beachblock")]
    if not rows:
        return {}
    # Reserve the larger trunks first. When several scans fit, the closest
    # previously placed fork gets first veto. Keep the choice local to each
    # beach and independent of the order the terrain tiles were visited in.
    logs = sorted((s for s in rows if s[0] == "wrack"), key=lambda s: (-s[5], s[1], s[3]))
    neighbours = None
    if len(logs) > 1 and len(timbers) > 1:
        rows = logs + [s for s in rows if s[0] != "wrack"]
        points = np.array([(s[1], s[3]) for s in logs])
        neighbours = cKDTree(points).query_ball_point(points, 15.)
    soil = terrain_y(sand, np.array([(s[1], s[3]) for s in rows]))
    result = {}
    for i, ((kind, x, y, z, _, width, _), dry) in enumerate(zip(rows, soil)):
        if kind == "wrack":
            pool, group = timbers, "jetsam"
        elif kind == "beachblock":
            # Use the geology of the wall even where it meets bare soil.
            pool, group = volcanic or stones, "tidestone"
        else:
            if dry < 100. or y >= sea+110.:
                # The same scatter also reaches higher banks. Preserve
                # their existing variants except for oversized pebbles.
                if (kind != "shingle" or palette is None or
                        prototype_at(kind, x, z, palette, groups)[1] != "aggregate"):
                    continue
            pool = stones + ribs if width > 7. else stones
            group = "tidestone"
        if not pool:
            continue
        digest = hashlib.blake2b(struct.pack("<dd", x, z), digest_size=8).digest()
        choices = [item for item in pool if .58*width <= item[2] <= 1.94*width]
        if not choices:
            choices = [min(pool, key=lambda row: abs(row[2]-width))]
        if kind == "wrack" and neighbours is not None and len(choices) > 1:
            local = (j for j in neighbours[i] if j < i)
            for j in sorted(local, key=lambda j: ((logs[j][1]-x)**2+(logs[j][3]-z)**2, j)):
                previous = result[kind, logs[j][1], logs[j][3]][0][2]
                choices = [entry for entry in choices if entry[1] != previous] or choices
                if len(choices) == 1:
                    break
        path, key, extent = choices[int.from_bytes(digest, "little") % len(choices)]
        if (path, key, extent) in ribs:
            group = "strandrib"
        result[kind, x, z] = (group, path, key), min(width, 1.76*extent)
    return result


# Windward Strand. The rock headlands frame the sand opening and leave
# the central runout clear. X, Z, width in metres and relative exposure.
# Each seam strikes across the local slope. The short spurs at its foot
# crop out independently, leaving pockets for strips of dry sand.
WINDWARD_HEADLANDS = (
    (-768., -13629., 116., 1.26), (-696., -13712., 97., 1.64),
    (-637., -13782., 83., 1.51), (-592., -13863., 73., 1.38),
    (-575., -13941., 96., 1.53), (-556., -14005., 59., 1.38),
    (-16., -14101., 59., 1.37), (38., -14071., 95., 1.71),
    (95., -14043., 132., 1.48), (133., -14074., 83., 1.46),
    (206., -14035., 119., 1.66), (288., -13995., 103., 1.38),
)


# Two storm catches in the upper reach of Windward Strand. Values are
# existing root X/Z, palette key, span in metres, yaw and height scale.
WINDWARD_WRACK = (
    (-117.70, -14166.92, "Aset_wood_log_X_qbtt7", 4.30, 2.48, .80),
    (-118.84, -14169.11, "Aset_wood_log_M_phyr5", 3.10, 2.21, .94),
)


def windward_wrack(sites, timbers, height, sand, canopy, route, bumps, sea, roads=None):
    """Dress existing storm-line sites without reseeding their neighbours."""
    from island_skirts import terrain_y

    scans = {key: (path, span) for path, key, span in timbers}
    roots = [(x, z) for kind, x, _, z, *_ in sites if kind == "wrack"]
    selected = {}
    for cx, cz, key, width, yaw, stretch in WINDWARD_WRACK:
        if key not in scans:
            continue
        path, span = scans[key]
        local = [(x, z) for x, z in roots if (x-cx)**2 + (z-cz)**2 < .15**2]
        if len(local) != 1 or width > 1.76*span:
            continue
        x, z = local[0]
        # Check both ends and shoulders, including the heavier fork.
        along = np.array([np.cos(yaw), -np.sin(yaw)])
        side = along[::-1]*[-1., 1.]
        offsets = np.linspace(-.5, .5, 7)[:, None, None]*along
        offsets = offsets + np.array([-.15, 0., .15])[None, :, None]*side
        q = [x, z] + width*offsets.reshape(-1, 2)
        rise = near_ground(height, q, bumps, sea) - sea
        slope = np.linalg.norm(surface_grade(height, q, bumps, sea), axis=1)
        if not np.all((rise > 2.08) & (rise < 4.4) & (slope < .32)
                      & (terrain_y(sand, q) >= 113) & (terrain_y(canopy, q) < 22)
                      & (route_clearance(*q.T, route) > 90. + width)):
            continue
        if roads is not None and np.any(roads.query(q, 12.)[0] <= 3.+width):
            continue
        selected[x, z] = (("jetsam", path, key), width, yaw, stretch)
    return selected


def headland_sites(height, ocean, route, bumps, sea, *, anchors=WINDWARD_HEADLANDS):
    """Fit broken ribs to steep grades facing the connected sea."""
    from island_skirts import terrain_y

    if not len(anchors):
        return
    points = np.asarray(anchors, dtype=float)
    centers, width = points[:, :2], points[:, 2]
    reach = np.clip(width*.2, 8., 21.)[:, None]
    grade = np.column_stack([terrain_y(height, centers+reach*axis) -
                             terrain_y(height, centers-reach*axis) for axis in np.eye(2)])
    uphill = grade / np.maximum(1.e-6, np.linalg.norm(grade, axis=1, keepdims=True))
    along = uphill[:, ::-1]*[1., -1.]
    yaw = np.arctan2(*uphill.T)
    # Test the toe beyond the potential apron. An isolated depression
    # or valley behind the ridge must not gain a row of marine cliffs.
    horizon = centers - uphill*(width[:, None]+78.)
    exposed = terrain_y(ocean, horizon) != 0
    exposed &= np.linalg.norm(grade, axis=1) > .62*reach[:, 0]
    phase = np.sin(centers @ [.315, .741])
    side = np.where(phase < 0., -1., 1.)
    for step, cross, fraction, turn, lift in (
            (0., 0., 1., 0., 1.), (.34, .18, .66, .32, .92),
            (.54, -.18, .43, -.21, 1.08), (.665, .05, .34, .18, .79)):
        q = centers + width[:, None]*(along*(cross*side[:, None]) - step*uphill)
        scale = width*fraction
        ground = near_ground(height, q, bumps, sea)
        keep = exposed & (ground > sea+.05*scale) & (ground < sea+255.)
        keep &= route_clearance(*q.T, route) > 135.+1.06*scale
        for i in np.flatnonzero(keep):
            yield ("headland", q[i, 0], ground[i], q[i, 1], yaw[i]+turn*phase[i],
                   scale[i], points[i, 3]*lift)


# Bedrock reappears through the thinner, wind-scoured inland side
# of the strand. Centres follow the two projecting coastal ridges.
# X, Z, width across the slope in metres and exposed thickness.
DUNE_OUTCROPS = (
    (-517., -14017., 17., 1.47), (-528., -14026., 12., 1.24),
    (-470., -13990., 23., 1.37), (-455., -14010., 14., 1.44),
    (-428., -14041., 19., 1.40),
    (-474., -13911., 18., 1.51), (-463., -13919., 11., 1.49),
    (-101., -14051., 23., 1.60), (-89., -14071., 17., 1.37),
    (-48., -14084., 15., 1.77), (-34., -14078., 13., 1.35),
)


def dune_beds(height, sand, canopy, route, bumps, sea, *, anchors=DUNE_OUTCROPS):
    """Expose the underlying volcanic beds only on open, dry slopes."""
    from island_skirts import terrain_y

    if not len(anchors):
        return
    points = np.asarray(anchors, dtype=float)
    p, width = points[:, :2], points[:, 2]
    grade = surface_grade(height, p, bumps, sea)
    slope = np.linalg.norm(grade, axis=1)
    yaw = np.arctan2(*grade.T)
    bed = near_ground(height, p, bumps, sea)
    valid = (bed > sea+10.) & (bed < sea+90.) & (slope > .16) & (slope < .93)
    valid &= route_clearance(*p.T, route) > 90.+1.06*width
    # Reject a site if its shoulders enter wet sand, woods or water.
    # Sample the exposed portion of the bed in its own local frame.
    along = np.column_stack((np.cos(yaw), -np.sin(yaw)))
    across = along[:, ::-1]*[-1., 1.]
    u, v = np.meshgrid(np.linspace(-.71, .71, 7), np.linspace(-.32, .32, 5))
    offsets = along[:, None, :]*u.reshape(1, -1, 1) + across[:, None, :]*v.reshape(1, -1, 1)
    q = (p[:, None, :] + width[:, None, None]*offsets).reshape(-1, 2)
    open_sand = (terrain_y(sand, q) >= 145) & (terrain_y(canopy, q) < 23)
    open_sand &= terrain_y(height, q) > sea+4.
    valid &= open_sand.reshape(len(p), -1).all(axis=1)
    for i in np.flatnonzero(valid):
        yield ("headland", p[i, 0], bed[i], p[i, 1], yaw[i], width[i], points[i, 3])


def separated_sites(p, width, fraction):
    """Keep the wider deposit where two footprints would overlap too much.

    Process ties in placement order. A discarded site cannot suppress a
    third site farther down the beach.
    """
    from scipy.spatial import cKDTree

    keep = np.ones(len(width), dtype=bool)
    if len(width) < 2:
        return keep
    ij = cKDTree(p).query_pairs(fraction*width.max(), output_type="ndarray")
    i, j = ij.T
    gap = .5*fraction*(width[i] + width[j])
    close = np.sum((p[i]-p[j])**2, axis=1) < gap*gap
    if not close.any():
        return keep
    neighbors = {}
    for a, b in ij[close]:
        neighbors.setdefault(a, []).append(b)
        neighbors.setdefault(b, []).append(a)
    for k in sorted(neighbors, key=lambda a: (-width[a], a)):
        if keep[k]:
            keep[neighbors[k]] = False
    return keep


def cliff_debris(cover, height, route, bumps, sea):
    """Gather angular blocks where the headlands meet the beach.

    Use a shared metre grid so two overlapping ribs cannot double up the
    deposit. Larger fragments sit against the wall, finer ones roll out
    into the wash. An open beach has no wall to feed the deposit.
    """
    if not cover.beds:
        return
    pitch = 3.2
    ij = cover.cells(pitch, 6.)
    ix, iz = ij.astype("u4").T
    key = ix*np.uint32(0x9e3779b9) ^ iz*np.uint32(0x85ebca6b)

    def jitter(lane):
        return cell_noise(key, 4610+lane)

    p = pitch*(ij + .15 + .7*np.column_stack((jitter(0), jitter(1))))
    bed = near_ground(height, p, bumps, sea)
    keep = (bed > sea-.35) & (bed < sea+19.) & (jitter(2) < .66)
    keep &= route_clearance(*p.T, route) > 143.
    p, key, bed = p[keep], key[keep], bed[keep]
    keep = cover.height_at(p) < bed+.08
    p, key = p[keep], key[keep]
    if not len(key):
        return
    angles = np.arange(8)*np.pi/4.
    rays = np.column_stack((np.cos(angles), np.sin(angles)))
    rim = p[:, None, :] + (3.4+2.*jitter(3))[:, None, None]*rays
    rim = rim.reshape(-1, 2)
    wall = (cover.height_at(rim)-near_ground(height, rim, bumps, sea)).reshape(-1, 8)
    keep = wall.max(axis=1) > 1.15
    p, key, wall = p[keep], key[keep], wall[keep]
    if not len(key):
        return
    toward = rays[np.argmax(wall, axis=1)]
    along = toward[:, ::-1]*[1., -1.]
    yaw = np.arctan2(*toward.T)
    width = np.minimum(3.9, .92 + 2.71*jitter(4)**2 + .09*wall.max(axis=1))
    rows = []
    for member in range(4):
        lane = 5+6*member
        if member:
            run = width*(.36+.44*member*jitter(lane))
            scatter = width*(jitter(lane+1)-.5)*(1.3+.38*member)
            dst = p - run[:, None]*toward + scatter[:, None]*along
            length = np.maximum(.55, width*(.18+.36*jitter(lane+2)))
        else:
            dst, length = p, width
        floor = near_ground(height, dst, bumps, sea)
        keep = (floor > sea-.12*length) & (floor < sea+20.)
        keep &= route_clearance(*dst.T, route) > 135.+length
        keep &= cover.height_at(dst) < floor+.08
        keep &= np.linalg.norm(surface_grade(height, dst, bumps, sea), axis=1) < .83
        keep &= jitter(lane+3) >= .16*member
        angle = yaw + (jitter(lane+4)-.5)*(.92+member)
        stretch = .86+.39*jitter(lane+5)
        for k in np.flatnonzero(keep):
            rows.append(("beachblock", dst[k, 0], floor[k], dst[k, 1], angle[k], length[k], stretch[k]))
    # Let adjoining fracture faces touch. Suppress nearly coincident
    # centres before selecting scan variants for each surviving block.
    if rows:
        positions = np.array([(r[1], r[3]) for r in rows])
        lengths = np.array([r[5] for r in rows])
        take = separated_sites(positions, lengths, .49)
        for k in np.flatnonzero(take):
            yield rows[k]


def cliff_scree(cover, patches, height, route, bumps, sea, roads=None):
    """Anchor a discontinuous fringe of scree to the actual lava-sand contact."""
    if not cover.beds or not patches.fans:
        return
    # Keep one sample per cell even where many of the ledges overlap.
    # March across the zero of the combined cliff-ground distance.
    pitch = 1.24
    ij = cover.cells(pitch, pitch)
    p = ij * pitch
    ground = near_ground(height, p, bumps, sea)
    keep = (ground > sea-.6) & (ground < sea+24.)
    keep &= route_clearance(*p.T, route) > 140.
    p, ij, ground = p[keep], ij[keep], ground[keep]
    if not len(p):
        return
    # Pick the most exposed side of a low cell. Do not scatter where
    # the parent is itself covered by a different bed.
    level = cover.height_at(p)-ground
    keep = level <= 0.
    p, ij, level = p[keep], ij[keep], level[keep]
    axes = pitch*np.array([[1.,0.], [0.,1.], [-1.,0.], [0.,-1.]])
    around = (p[:,None] + axes).reshape(-1,2)
    wall = (cover.height_at(around) - near_ground(height, around, bumps, sea)).reshape(-1,4)
    tallest = wall.max(axis=1)
    pick = np.flatnonzero(tallest > .14)
    if not len(pick):
        return
    normal = axes[wall[pick].argmax(axis=1)]
    excess = np.maximum(0., -level[pick])
    w = 1. - tallest[pick]/(excess+tallest[pick])
    edge = p[pick] + normal*w[:,None]
    ix, iz = ij[pick].astype('u4').T
    key = ix*np.uint32(0xa6e29125) ^ iz*np.uint32(0x9e3779b9)
    # Keep pockets open. Rock projects over the buried side of a fan.
    band = np.sin(edge@[.25, .48]) + .74*np.cos(edge@[.83,-.2])
    amount = np.clip(.63+.36*band, .08, .96)
    reach = .26+.82*cell_noise(key, 4410)**2
    spot = edge-normal*reach[:,None]
    size = .64+.71*cell_noise(key, 4411)
    yaw = 2*np.pi*cell_noise(key, 4412)
    take = cell_noise(key, 4413) < amount
    take &= cover.height_at(spot) < near_ground(height, spot, bumps, sea)
    if roads is not None:
        take &= roads.query(spot, 12.)[0] > 3.2
    # Adjacent edges sometimes converge into the same pocket. Keep the
    # larger fragment group, with the cell as the tie-break.
    ready = np.flatnonzero(take)
    for i in ready[separated_sites(spot[ready], size[ready], 1.)]:
        variant = int(key[i]) % len(patches.fans)
        patches.place(variant, f"Apron_{ix[i]:08x}{iz[i]:08x}", spot[i], size[i], yaw[i],
                      height, None, bumps, sea, route)


def storm_line(height, sand, canopy, ocean, route, bumps, sea, anchors, *, rocks=True):
    """Timber catches behind the shingle bar on exposed sandy beaches.

    Use a strip on the uphill side of the open sea. Leave gaps across
    steep landforms, woodland and the protected descent.
    Hash each sea crossing separately so reopening one cove is local.
    """
    from scipy.spatial import cKDTree
    from island_skirts import terrain_y

    if not len(anchors):
        return
    crossings = coast_crossings(height, ocean, sea)
    coast = (crossings+.5)*(40000./len(height))-20000.
    # Limit the heavy deposits to the shoreline of the authored headlands.
    reach = np.asarray(anchors)[:,:2]
    coast = coast[cKDTree(reach).query(coast)[0] < 372.]
    if not len(coast):
        return
    keys = np.floor((coast+20000.)*4).astype('u4')
    ids = keys[:,0]*np.uint32(73856093) ^ keys[:,1]*np.uint32(19349663)

    def jitter(seed):
        return cell_noise(ids,seed).astype(float)
    # Aim across the beach using the macro grade. An offshore bar can
    # produce several crossings in a profile. Choose the first dry one.
    grade = np.column_stack([terrain_y(height,coast+7*ax)-terrain_y(height,coast-7*ax)
                             for ax in np.eye(2)])
    up = grade / np.maximum(.001,np.linalg.norm(grade,axis=1,keepdims=True))
    along = up[:,::-1]*[1.,-1.]
    p = coast + (jitter(751)-.5)[:,None]*7.*along
    level = sea + 2.61 + .75*jitter(753)
    dist = np.arange(0.,51.,2.5)
    sample = p[:,None,:]+dist[None,:,None]*up[:,None,:]
    elevations = near_ground(height,sample,bumps,sea).reshape(sample.shape[:2])
    above = elevations>=level[:,None]
    index = np.argmax(above,axis=1)
    valid = (index>=3)&(index<len(dist)-1)
    profile = np.arange(len(coast))
    y0,y1 = elevations[profile,index-1],elevations[profile,index]
    t = dist[index-1]+2.5*np.clip((level-y0)/np.maximum(.001,y1-y0),0.,1.)
    p += t[:,None]*up
    # Reject neighbouring roots that would pile logs up in a tight bend.
    neighbours = cKDTree(p).query_ball_point(p, 4.8)
    for row in np.argsort(ids, kind="stable"):
        if valid[row]:
            valid[neighbours[row]] = False
            valid[row] = True

    rows = []

    def scatter(kind, q, size, yaw, stretch, active, band):
        bed = near_ground(height,q,bumps,sea)
        slope = np.linalg.norm(surface_grade(height,q,bumps,sea),axis=1)
        use = valid & active & (slope < .32) & (bed>sea+band[0]) & (bed<sea+band[1])
        use &= (terrain_y(sand,q)>=113.) & (terrain_y(canopy,q)<22.)
        use &= route_clearance(*q.T,route)>90.+size
        # A pivot on dry sand can still bridge a channel at a sharp bend.
        # Test both ends of the long axis in the final yaw frame.
        half = .5*size[:, None]*np.column_stack((np.cos(yaw), -np.sin(yaw)))
        for tip in (q-half, q+half):
            use &= (terrain_y(sand,tip)>=113.) & (terrain_y(canopy,tip)<22.)
            use &= near_ground(height,tip,bumps,sea)>sea+1.4
        for k in np.flatnonzero(use):
            rows.append((kind,q[k,0],bed[k],q[k,1],yaw[k],size[k],stretch[k]))

    yaw = np.arctan2(*up.T)
    # Long logs lodge diagonally behind the bar. The broad end of the
    # scans is at local -X. Usually catch that end against the bank.
    # Keep most trunks within the span of more than one timber scan.
    lodged = jitter(761) < .67
    trunk = 1.83 + 1.42*jitter(755) + .21*jitter(752)**3
    for i in range(3):
        lane = 755+8*i
        if i:
            # Short broken sections collect at the ends of the lodged
            # trunk. A few sit alone where the parent has washed away.
            size = (1.24+.72*jitter(lane))*(1. if i == 1 else .79)
            spread = (.44+.22*jitter(lane+1))*(trunk+size)
            q = p + along*((1 if i == 1 else -1)*spread)[:, None]
            q += up*(1.85*jitter(lane+2)-.41)[:, None]
            active = jitter(lane+6) < np.where(lodged, .83 if i == 1 else .51, .12)
            angle = yaw + (jitter(lane+3)-.5)*2.65 + np.pi*(jitter(lane+4)>.5)
            stretch = .91+.25*jitter(lane+5)
        else:
            q, size, active = p, trunk, lodged
            reverse = jitter(lane+4) > .5
            swing = .16+.89*jitter(lane+3)
            angle = yaw + np.where(reverse, np.pi-swing, swing) + np.pi*(jitter(754)<.22)
            stretch = .67+.26*jitter(lane+5)
        scatter("wrack", q, size, angle, stretch, active, (2.08,4.4))
    if rocks:
        # A lodged trunk often marks a large block. Leave a broken fan
        # of smaller fragments in the lee of the block toward the bar.
        centre = p+up*(2.26+2.14*jitter(789))[:,None]
        active = jitter(790)<np.where(lodged,.77,.36)
        # Two-metre blocks can use compact volcanic scans. Asking for
        # oversize fragments here leaves only the thin horizontal plates.
        block = 1.42+.65*jitter(798)
        for i in range(6):
            lane = 798+6*i
            q, size, stretch = centre, block, 1.13+.34*jitter(lane+4)
            if i:
                size = .45+(.99-.11*i)*jitter(lane)
                run = (.48*block+.45*i)*np.where(jitter(lane+1)>.5,1.,-1.)
                q = centre+along*run[:,None]-up*(.73*i*jitter(lane+2))[:,None]
                stretch = .78+.54*jitter(lane+4)
            scatter("beachblock",q,size,yaw+jitter(lane+3)*3., stretch,
                    active & (jitter(lane+5)>.09*i), (2.52,10.))

    if rows:
        positions = np.array([(s[1], s[3]) for s in rows])
        lengths = np.array([s[5] for s in rows])
        for k in np.flatnonzero(separated_sites(positions, lengths, .82)):
            yield rows[k]


def strand_sites(height, sand, canopy, route, bumps, sea, *, wood, rocks, pavement=False, headlands=()):
    """Stranded timber near the tide and broken, buried shelves inland."""
    from scipy.ndimage import map_coordinates

    n = len(height)
    dry = cv2.resize(sand, (n, n), interpolation=cv2.INTER_AREA)
    candidates = (dry >= 153) | ((dry >= 45) & (height < sea+5.) & wood)
    j, i = np.nonzero((height > sea-.5) & (height < sea+115.) & candidates)
    # Hash by DEM cell, never by ordinal in the filtered set. A changed
    # patch of sand must not move objects elsewhere on the coast.
    cell = (j*n+i).astype("u4")
    def jitter(k):
        return cell_noise(cell, k).astype(float)

    p = np.column_stack((i+jitter(1), j+jitter(2)))*(40000./n)-20000.
    def eligible(q, size, sand_min):
        def sample(a):
            return map_coordinates(a, ((q[:, ::-1]+20000)*(len(a)/40000)-.5).T,
                                   order=1, mode="nearest")
        return ((route_clearance(*q.T, route) > 90.+size) & (sample(sand) >= sand_min)
                & (sample(canopy) <= 23))

    # Trace the exterior sea only, excluding isolated inland depressions.
    if wood or len(headlands):
        ocean = exterior_sea(height, sea)
        yield from headland_sites(height, ocean, route, bumps, sea, anchors=headlands)
    if wood:
        yield from storm_line(height, sand, canopy, ocean, route, bumps, sea, headlands, rocks=rocks)
        shore = cv2.dilate(ocean.astype("u1"), np.ones((7, 7), "u1"))
    pick = jitter(3)
    retain = ((pick < .047) | ((pick < .098) & (height[j,i] < sea+8.))) & (dry[j,i] >= 153)
    keep = retain | ((pick < .34) & (height[j,i] < sea+5.) & wood)
    p, cell = p[keep], cell[keep]
    h = near_ground(height, p, bumps, sea)
    gx, gz = surface_grade(height, p, bumps, sea).T
    grade = np.hypot(gx, gz)
    yaw = np.arctan2(gx, gz) + (jitter(4)-.5)*.8
    if wood:
        size = 1.2 + 2.45*jitter(5)
        use = (shore[j[keep],i[keep]] != 0) & (h > sea+.39) & (h < sea+2.6)
        use &= (grade < .30) & eligible(p, size, 45)
        angles = yaw + np.pi*(jitter(6) > .5)
        for k in np.flatnonzero(use):
            yield "wrack", p[k,0], h[k], p[k,1], angles[k], size[k], 1.
    if not rocks:
        return
    # Troughs retain stones while the wind builds bare crests between them.
    smooth = cv2.GaussianBlur(height, (0,0), 2.)
    hollow = smooth[j[keep], i[keep]]-height[j[keep], i[keep]]
    use = retain[keep] & (grade < .32) & (h > sea+2.8) & (jitter(7) < _fade(.61+.51*hollow))
    p, cell, yaw = p[use], cell[use], yaw[use]
    axis = np.column_stack((np.cos(yaw), -np.sin(yaw)))
    size = 1.6 + 4.8*jitter(8)**2
    for m in range(5):
        seed = 9+6*m
        advance = (jitter(seed)-.5)*(1.6+.7*m) if m else np.zeros(len(size))
        q = p + size[:,None]*(advance[:,None]*axis + .47*(jitter(seed+1)-.5)[:,None]*axis[:,::-1]*[1,-1])
        length = size*(.07+.42*jitter(seed+2)) if m else size
        y = near_ground(height, q, bumps, sea)
        valid = eligible(q, length, 153) & (y > sea+2.) & (jitter(seed+3) >= .13*m)
        angles = yaw + (jitter(seed+4)-.5)*(1.+m)
        stretch = .34 + .41*jitter(seed+5)
        for k in np.flatnonzero(valid):
            yield "shelf", q[k,0], y[k], q[k,1], angles[k], length[k], stretch[k]
    if pavement:
        # Wind leaves angular clasts exposed on the windward shoulder
        # of each sheet. Use independent hash lanes so changes to this
        # scatter never move the parent or the other strand deposits.
        side = axis[:, ::-1]*[1., -1.]
        direction = np.where(side @ [.94, -.34] < 0., 1., -1.)
        tail = p + side*(direction*(.46+.75*jitter(48))*size)[:, None]
        for m in range(5):
            lane = 50 + 6*m
            offset = (jitter(lane)-.5) * (1.2 + .76*m)
            q = tail + size[:, None]*(axis*offset[:, None] +
                                      side*((jitter(lane+1)-.5)*.88)[:, None])
            length = (1.12+1.93*jitter(lane+2)**2)*(1.-.097*m)
            y = near_ground(height, q, bumps, sea)
            grade = np.linalg.norm(surface_grade(height, q, bumps, sea), axis=1)
            valid = eligible(q, length, 164) & (y > sea+2.35) & (grade < .35)
            valid &= jitter(lane+3) > .154*m
            angles = yaw + (jitter(lane+4)-.5)*3.
            stretch = .56 + .41*jitter(lane+5)
            for k in np.flatnonzero(valid):
                yield "pavement", q[k,0], y[k], q[k,1], angles[k], length[k], stretch[k]
