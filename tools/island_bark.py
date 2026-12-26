"""Fit solid lower trunks to the island's six-slice canopy prototypes."""
import json

import cv2
import numpy as np

from nvforest_scene import Model, png, read, wind_channels, write


def trunk_section(alpha, extent):
    """Measure the stem above the root flare but below the first branches."""
    h, w = alpha.shape
    step = (extent[1] - extent[0]) / w
    axis = extent[0] + (np.arange(w) + .5) * step
    centers, widths = [], []
    for row in alpha[::-1][round(.083*h):round(.158*h)]:
        # Ignore disconnected leaves and shoots crossing the measurement band.
        edges = np.flatnonzero(np.diff(np.r_[False, row > 104, False])).reshape(-1, 2)
        if len(edges):
            left, right = min(edges, key=lambda e: abs(axis[e[0]] + axis[e[1]-1]))
            centers.append(.5 * (axis[left] + axis[right-1]))
            widths.append(.5 * (right-left) * step)
    if not widths:
        raise ValueError("No stem in central canopy slice")
    return np.median(centers), np.median(widths)


def stem(center, radius, foot, join, top, species, sides=6):
    """Flared, buried heel and gently leaning shaft. Duplicate the UV seam."""
    u = np.linspace(0., 1., sides+1)
    theta = 2*np.pi*u + species*2.4
    radial = np.column_stack((np.cos(theta), np.sin(theta)))
    # Keep a continuous, buried shaft even on a steep slope. Three
    # irregular buttresses reach the surface below a second ring. The
    # extra six quads keep the complete tree under 64 source vertices.
    roots = .5 + .5*np.cos(6*np.pi*u)
    flare = roots * (.82 + .18*np.cos(theta + species*.9))
    neck = min(.72, .46*join)
    heights = np.array([min(-1.35, foot), min(.24*neck, .65*radius), neck, join, top])
    scales = np.array([1.34, 1.19, 1.08, .97, .29])[:, None] + np.outer([2.57, 1.84, .17, .02, 0], flare)
    p = np.empty((len(heights), len(u), 3), "f")
    p[..., 1] = heights[:, None]
    lean = np.clip(heights / join, 0., 2.)[:, None, None] * np.asarray(center)
    p[..., ::2] = lean + radius * scales[..., None] * radial
    normals = np.empty_like(p)
    normals[..., ::2] = radial
    normals[..., 1] = -np.gradient(radius * scales, heights, axis=0)
    normals /= np.linalg.norm(normals, axis=-1, keepdims=True)
    # One padded 512x1024 bark strip per species in the unused bottom quarter.
    uv = np.empty((*p.shape[:2], 2), "f")
    uv[..., 0] = (512*species + 16 + u*480) / 4096
    # Reserve most of the scan for the eye-level shaft. Bury the upper
    # taper in the original branches so there is no horizontal cut.
    uv[..., 1] = np.array([4080, 3912, 3720, 3440, 3088])[:, None] / 4096
    base = np.arange(p.shape[0]*len(u)).reshape(p.shape[:2])[:-1, :-1]
    indices = base.ravel()[:, None] + [0, sides+1, 1, 1, sides+1, sides+2]
    return p.reshape(-1, 3), normals.reshape(-1, 3), uv.reshape(-1, 2), indices.ravel()


def fit_cards(p, uv, alpha, species):
    """Crop empty alpha rows and meet both central crown slices at the shaft."""
    low, high = p.min(axis=0), p.max(axis=0)
    cards = uv.reshape(6, 4, 2)
    bounds = np.rint(np.stack((cards.min(1), cards.max(1)), axis=1)*4096).astype(int)
    if np.any(bounds[:, 1, 1] > 3072) or np.any(bounds[:, 1]-bounds[:, 0] != 248):
        raise ValueError("Expected 248px canopy slices above the bark strips")
    tiles = [alpha[y:b, x:r] for (x, y), (r, b) in bounds]
    center, widths = np.array([trunk_section(tiles[i], (low[axis], high[axis]))
                               for i, axis in ((1, 0), (4, 2))]).T
    radius = np.clip(np.mean(widths)*1.13, .046, .34)
    cut = .17 if high[1] > 9. else .26
    join = low[1] + cut*(high[1]-low[1])
    for i, (q, tex, tile) in enumerate(zip(p.reshape(6, 4, 3), cards, tiles)):
        if i in (1, 4):
            frac = cut
            # The original card depth is the centre of the canopy bounding
            # box and can miss the trunk completely on asymmetric species.
            axis = 2 if i == 1 else 0
            q[:2, axis] += (center[axis//2] - q[0, axis]) / (1.-frac)
        else:
            row = np.flatnonzero(tile[::-1].max(axis=1) > 0)
            frac = max(0., (row[0]-3)/len(tile)) if len(row) else 0.
        for data in (q, tex):
            data[:2] += frac * (data[3:1:-1] - data[:2])
    return stem(center, radius, low[1], join, low[1]+.46*(high[1]-low[1]), species)


def leaf_detail(base, normal, surface, extent, seed):
    """Reconstruct small leaf edges inside a projected branch silhouette."""
    rng = np.random.default_rng(seed)
    color, n, packed = [cv2.resize(t, (512, 512), interpolation=cv2.INTER_LINEAR)
                        for t in (base, normal, surface)]
    alpha = color[..., 3].astype("f") / 255.
    foliage = np.clip((packed[..., 3].astype("f")-40)/120, 0., 1.)
    # Pixel footprints are anisotropic on the tall species. Scatter tilted
    # ovals in metres, with a different roll and facing for each leaf.
    metres = np.asarray(extent)/496
    keep = (alpha*foliage > .06)
    y, x = np.where(keep)
    if not len(y):
        return color, n, packed
    radius = np.clip(.115/metres, [3., 1.65], [8.2, 5.2])
    count = round(len(x)*1.34/(np.pi*.54*np.prod(radius)))
    samples = rng.integers(len(x), size=count)
    theta = rng.uniform(-np.pi, np.pi, count)
    lengths = rng.uniform(.72, 1.33, count)
    c, s = np.cos(theta), np.sin(theta)
    ring = np.arange(10)*(.2*np.pi)
    u = np.cos(ring)
    v = np.sin(ring)*.55*(1.-.24*u)
    hull = np.stack((np.outer(c,u)-np.outer(s,v), np.outer(s,u)+np.outer(c,v)), axis=2)
    centers = np.column_stack((x[samples], y[samples]))
    points = 4*(centers[:, None, :] + hull*radius*lengths[:, None, None])
    stamps = np.zeros((*alpha.shape, 4), dtype="f")
    values = np.column_stack((np.ones(count), rng.uniform(.66, 1.58, count), s*.62, c*.62))
    for poly, value in zip(np.rint(points).astype("i"), values.tolist()):
        cv2.fillConvexPoly(stamps, poly, value, shift=2)
    stamps = cv2.GaussianBlur(stamps, (3, 3), .41)
    mask = foliage * stamps[..., 0]
    # Preserve the measured projected coverage at the material cutoff, and
    # reserve the original wood channels for twigs, trunks and branches.
    # Open a few skylights in solid masses, then extend the tips across
    # the soft scan boundary. Keep each branch in its own padded tile.
    reach = cv2.dilate(alpha, np.ones((5, 5), "u1"))
    fine = alpha * (1.-.93*foliage) + (.44*alpha+.49*reach)*mask
    # Where several boughs already overlap there is no clear sky behind
    # a gap in the front layer. Retain the dense background there.
    core = np.clip((cv2.GaussianBlur(alpha, (0, 0), 3.)-.81)*8., 0., 1.)
    fine += core * (alpha-fine)
    wanted = np.count_nonzero((base[..., 3] > 104))*4
    if 0 < wanted < fine.size:
        edge = np.partition(fine.ravel(), -wanted)[-wanted]
        fine *= 1.+foliage*(np.clip(.41/max(.001, edge), .9, 1.45)-1.)
    color[..., 3] = np.rint(255*np.minimum(1., fine)).astype("u1")
    shade = 1. + foliage * (stamps[..., 1]-stamps[..., 0])
    color[..., :3] = np.clip(color[..., :3]*shade[..., None], 0, 255)
    tangent = n.astype("f")/127.5 - 1.
    tangent[..., 1:] += stamps[..., 2:]*foliage[..., None]
    tangent /= np.maximum(1.e-6, np.linalg.norm(tangent, axis=2, keepdims=True))
    n[:] = np.rint((tangent+1.)*127.5)
    packed[..., 0] = np.minimum(255, packed[..., 0]*(1.+.22*mask))
    return color, n, packed


def repack_crown(uv, position, species, source, target):
    """Eight species use only 48 of the source atlas's 256 tiles.

    Fit 48 double-resolution slices into the upper three quarters, keeping
    the 4K texture extent, sampler count and eight trunk strips unchanged.
    """
    for i, card in enumerate(uv.reshape(6, 4, 2)):
        src = np.floor(card.mean(axis=0)*16).astype(int)
        x, y = src * 256
        tiles = [t[y:y+256, x:x+256] for t in source]
        slot = species*6 + i
        tx, ty = slot % 8, slot // 8
        size = np.ptp(position, axis=0)[[0 if i < 3 else 2, 1]]
        for atlas, tile in zip(target, leaf_detail(*tiles, size, slot)):
            atlas[ty*512:(ty+1)*512, tx*512:(tx+1)*512] = tile
        card[:] = (card*16-src+[tx, ty])/8


def root_material(bark, moss, species):
    """Make one lower trunk strip, wrapping the padded seam through all maps."""
    # Pixel centres 16..495 cover the circumference. Use a full period
    # across those 480 pixels so the gutters extend the same neighbouring
    # fibres at both ends of the strip.
    x = ((np.arange(512)-16) % 480 + 179*species) % 480
    y = ((np.arange(1024) + 173*species) % 1024)[:, None]
    row = np.arange(1024, dtype='f')[:, None]
    grade = np.interp(row, [0, 355, 615, 817, 930], [.61, .68, .84, .71, .36])
    rgb = bark[0][y, x] * grade[..., None] * [.77, .87, 1.04]
    normal = bark[1][y, x].astype('f') - 127.5
    rough = bark[2][y, x].astype('f')
    ao = np.broadcast_to(np.interp(row, [0, 703, 1023], [255, 251, 132]), rough.shape)
    if moss is not None:
        # Raise damp tongues between the three root shoulders. Use the
        # scanned moss height for the boundary and the patch interiors.
        angle = ((np.arange(512)-15.5) % 480) * (2*np.pi/480)
        height = moss[4][y, x] / 255.
        toe = 740. + 59.*np.cos(3*angle) + 42.*np.sin(angle+species*2.7)
        weight = np.clip((row - toe + 175.*(height-.5)) / 77., 0., 1.)
        w = weight[..., None]
        rgb += w * (moss[0][y, x]*grade[..., None] - rgb)
        normal += w * (moss[1][y, x].astype('f') - 127.5 - normal)
        rough += weight * (moss[2][y, x] - rough)
        ao = ao * (1.-weight*(1.-moss[3][y, x]/255.))
    normal *= 127.5 / np.maximum(1., np.linalg.norm(normal, axis=-1, keepdims=True))
    return np.clip(rgb, 0, 255), normal + 127.5, rough, ao


def build_trunks(folder, source, moss_source=None):
    """Keep the original eight GPU draw bins and one masked PBR material."""
    path = folder / "Trees.gltf"
    doc = read(path)
    blob = path.with_suffix(".bin").read_bytes()

    def array(index):
        a = doc["accessors"][index]
        view = doc["bufferViews"][a["bufferView"]]
        dtype = {5126: "<f4", 5125: "<u4"}[a["componentType"]]
        return np.frombuffer(blob, dtype, view["byteLength"]//4, view["byteOffset"]).reshape(a["count"], -1).copy()

    def texture(path, mode):
        data = cv2.imread(str(path), mode)
        if data is None or data.dtype != np.uint8:
            raise ValueError(f"Missing or invalid canopy texture {path}")
        return data

    atlas = [texture(folder / f"Branches{s}.png", -1) for s in ("", "Normal", "Surface")]
    if len(doc["meshes"]) != 8 or atlas[0].shape != (4096, 4096, 4):
        raise ValueError("Expected the eight-species 4K canopy atlas")
    result = [np.empty_like(t) for t in atlas]
    color, normal, surface = result
    bark = [cv2.resize(texture(source / f"{s}.png", mode), (480, 1024), interpolation=cv2.INTER_AREA) for s, mode in
            (("Diffuse", 1), ("nor_gl", 1), ("Rough", 0))]
    moss = None
    if moss_source and moss_source.is_dir():
        moss = [cv2.resize(texture(moss_source / f"{s}.jpg", mode), (480, 1024),
                           interpolation=cv2.INTER_AREA) for s, mode in
                (("Albedo", 1), ("Normal", 1), ("Roughness", 0), ("AO", 0), ("Displacement", 0))]
        moss[1][..., 1] = 255 - moss[1][..., 1]  # Match the OpenGL bark normal.
    meshes = []
    for i, mesh in enumerate(doc["meshes"]):
        prim, = mesh["primitives"]
        attr = prim["attributes"]
        p, n, uv = (array(attr[k]) for k in ("POSITION", "NORMAL", "TEXCOORD_0"))
        v, vn, vt, indices = fit_cards(p, uv, atlas[0][..., 3], i)
        repack_crown(uv, p, i, atlas, result)
        wind = np.vstack((wind_channels(p[:, 1], .38, .5), wind_channels(v[:, 1], .025, .5)))
        meshes.append((mesh["name"], prim["material"], np.vstack((p, v)), np.vstack((n, vn)),
                       np.vstack((uv, vt)), np.r_[array(prim["indices"]).ravel(), indices+len(p)], wind))
        # Choose a different phase of the tileable bark per tree. Wood has no
        # leaf transmission (B) or seasonal tint (A). R holds root occlusion.
        region = np.s_[3072:, 512*i:512*(i+1)]
        base, directions, rough, occlusion = root_material(bark, moss, i)
        color[region][..., :3] = base
        color[region][..., 3] = 255
        normal[region] = directions
        surface[region] = 0
        surface[region][..., 1] = rough
        surface[region][..., 2] = occlusion
    for suffix, data in zip(("", "Normal", "Surface"), result):
        png(folder / f"Branches{suffix}.png", data)
    model = Model(path, canopy=False)
    try:
        for name, material, pos, norm, uv, indices, wind in meshes:
            model.mesh(name, material, pos, norm, uv, indices, instanced=True, colors=wind)
        for key in ("meshes", "accessors", "bufferViews"):
            doc[key] = model.doc[key]
        doc["buffers"][0]["byteLength"] = model.blob.tell()
    finally:
        model.blob.close()
    write(path, json.dumps(doc))
