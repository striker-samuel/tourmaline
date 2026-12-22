"""Native scan atlases for river shelves, the strand and graded island roads."""
from pathlib import Path
import shutil
from tempfile import TemporaryDirectory

import cv2
from foliage_fit import CardFitter
import numpy as np


def material_from_scan(scan, target, *, atlas=None, allow_derived=False, side=2048):
    """Bake a matched atlas on its native UV islands. Convert scalar
    displacement to a tangent normal if the scan has no usable normal.
    """
    def channel(key, color=False):
        path = next(scan.glob((atlas or "*") + "_" + key + ".jpg"), None)
        if path is None:
            return None
        image = cv2.imread(str(path), cv2.IMREAD_REDUCED_COLOR_2 if color else cv2.IMREAD_REDUCED_GRAYSCALE_2)
        if image is None:
            raise ValueError(f"Bad scan channel {path}")
        return cv2.resize(image, (side, side), interpolation=cv2.INTER_AREA)

    rgb = channel("Albedo", True)
    if rgb is None:
        raise ValueError(f"Missing albedo in {scan}")
    rough = channel("Roughness")
    authored = channel("Normal_LOD0", True) if atlas else None
    if atlas and not allow_derived and (authored is None or rough is None):
        raise ValueError(f"Missing LOD0 normal or roughness for {atlas}")
    cavity = channel("Cavity")
    displacement = channel("Displacement")
    # Keep authored colour inside the UV islands and extend the edge so
    # a distant mip does not introduce black triangles in the seams.
    blank = np.max(rgb, axis=2) < 3
    if np.all(blank):
        raise ValueError(f"No valid UV islands in {scan}")
    if np.any(blank):
        _, labels = cv2.distanceTransformWithLabels(blank.astype("u1"), cv2.DIST_L2, 5,
                                                    labelType=cv2.DIST_LABEL_PIXEL)
        nearest = labels[blank]-1
        for image in (rgb, rough, displacement, cavity, authored):
            if image is not None:
                image[blank] = image[~blank][nearest]
    level = displacement if displacement is not None else cavity
    if level is None:
        # Keep the low-frequency albedo independent of the detail normal.
        value = cv2.cvtColor(rgb, cv2.COLOR_BGR2GRAY).astype("f")
        level = value - cv2.GaussianBlur(value, (0, 0), 2.4)
    level = level.astype("f")/255.
    # OpenGL tangent +Y points up the atlas. OpenCV stores BGR.
    if authored is not None:
        normal = authored.astype("f") - 127.5
        length = np.linalg.norm(normal, axis=2, keepdims=True)
        normal /= np.maximum(length, 1.e-6)
    else:
        gain = 5. if displacement is not None else 1.65
        dy, dx = np.gradient(level*gain)
        iz = 1./np.sqrt(1.+dx*dx+dy*dy)
        normal = np.dstack((iz, dy*iz, -dx*iz))
    normal = np.rint(127.5 + 127.5*normal).clip(0, 255).astype("u1")
    if rough is None:
        rough = np.rint(201.-np.clip(level-np.mean(level), -.28, .28)*102).astype("u1")
    if authored is not None:
        # Keep fine cracks in colour and normal. The scalar response changes
        # slowly across a large ledge, so use a quarter of the texels.
        rough = cv2.resize(rough, None, fx=.5, fy=.5, interpolation=cv2.INTER_AREA)
    if cavity is not None:
        rgb = np.rint(rgb * (.84+.16*cavity[:, :, None]/255.)).clip(0, 255).astype("u1")
    target.mkdir(parents=True, exist_ok=True)
    for name, image in (("Diffuse", rgb), ("nor_gl", normal), ("Rough", rough)):
        if not cv2.imwrite(str(target/(name+".png")), image):
            raise OSError(target)


def measured_prototype(path, target, metadata):
    """Apply the matching scan dimensions to the unit-normalised mesh.

    Older FBX exports can have a 2.54x unit mismatch. OBJ has no declared
    unit. The scan label supplies the physical longest axis for both. Check
    all three proportions before accepting a change of scale.
    """
    import json

    key = path.stem.partition("_LOD")[0].rsplit("_", 1)[-1]
    record = json.loads((metadata/(key+".json")).read_bytes())
    if record.get("id") != key:
        raise ValueError(f"Wrong measurement record for {path.name}")
    fields = {a["key"]: a.get("value") for a in record["meta"]}
    dims = []
    for axis in ("length", "width", "height"):
        text = str(fields.get(axis, ""))
        if not text.endswith("m"):
            raise ValueError(f"Missing metric {axis} for {key}")
        value = float(text[:-1])
        if not np.isfinite(value) or value <= 0.:
            raise ValueError(f"Bad {axis} for {key}")
        dims.append(value)
    size = max(dims)
    with np.load(path, allow_pickle=False) as src:
        payload = dict(src)
    shape = np.ptp(payload["vertices"][:, :3], axis=0)
    # The source records round to centimetres, and rotations can swap axes.
    if not np.allclose(np.sort(shape)*size, sorted(dims), rtol=.03, atol=.012):
        raise ValueError(f"Scan dimensions do not match {path.name}")
    payload["extentMetres"] = np.float32(size)
    np.savez(target, **payload)


def split_shore_scan(path, target):
    """Separate disconnected rocks, keeping one atlas and the source UV seams.

    Some single-object scans contain several standing pillars laid out in a
    row. A shared cut plane would submerge the short pieces on a slope.
    Weld positions only for connectivity. Index the original corners again
    for each output so normals and texture islands remain untouched.
    """
    from scipy.sparse import coo_matrix
    from scipy.sparse.csgraph import connected_components

    with np.load(path, allow_pickle=False) as data:
        vertices = data["vertices"]
        triangles = data["indices"].reshape(-1, 3)
        size = float(data["extentMetres"])
    points, welded = np.unique(vertices[:, :3], return_inverse=True, axis=0)
    faces = welded.ravel()[triangles]
    edges = np.vstack((faces[:, :2], faces[:, 1:]))
    graph = coo_matrix((np.ones(len(edges), dtype="u1"), edges.T), shape=(len(points),)*2)
    _, labels = connected_components(graph, directed=False)
    parts = labels[faces[:, 0]]
    groups = np.unique(parts)
    if not len(groups):
        raise ValueError(f"No triangles in {path.name}")
    if len(groups) == 1:
        return
    written = 0
    for part in groups:
        source, indices = np.unique(triangles[parts == part], return_inverse=True)
        chunk = vertices[source].copy()
        xyz = chunk[:, :3]
        extent = float(np.ptp(xyz, axis=0).max())
        # Do not promote loose scanning debris to a standalone boulder.
        if len(source) < 12 or extent*size < .24:
            continue
        xyz -= .5*(xyz.max(axis=0) + xyz.min(axis=0))
        xyz[:, 1] -= xyz[:, 1].min()
        xyz /= extent
        name = path.stem.rsplit("-", 1)[0] + f"-{written}.npz"
        np.savez(target/name, vertices=chunk, indices=indices.ravel().astype("u4"),
                 extentMetres=np.float32(extent*size))
        written += 1
    if not written:
        raise ValueError(f"No usable shore rock in {path.name}")


def stage_river_rocks(source, scans, library, *, kind="ledge", measurements=None):
    """Stage LOD0 shore and river scans with matching OpenGL normals in separate directories.

    Their rims seat against the final terrain. Closing or projecting the
    mesh here would discard the original surface coordinates.
    """
    patterns = {
        "wash": "Aset_rock_*_S_*_LOD0-0.npz",
        "ledge": "Aset_rock_granite_*_LOD0-0.npz",
        "bank": "Aset_rock_*_LOD0-0.npz",
        "strand": "Aset_*_LOD0-0.npz",
    }
    sources = sorted(source.glob(patterns[kind]))
    if not sources:
        raise ValueError(f"No LOD0 {kind} scans in {source}")
    target = library / "prototypes" / kind / "painted"
    target.mkdir(parents=True, exist_ok=True)
    for path in sources:
        prefix = path.stem.split("_LOD")[0]
        if len(list(source.glob(prefix+"_LOD0-*.npz"))) != 1:
            raise ValueError(f"Expected a single surface for {prefix}")
        colors = list(scans.glob("*/"+prefix+"_*_Albedo.jpg"))
        if len(colors) != 1:
            raise ValueError(f"Expected one albedo for {path.name}")
        compact = kind == "wash" or (kind in {"bank", "strand"} and any(tag in prefix for tag in ("_S_", "_M_")))
        with TemporaryDirectory(dir=target) as folder:
            work = Path(folder)
            if measurements is not None:
                measured_prototype(path, work/path.name, measurements)
            else:
                shutil.copyfile(path, work/path.name)
            if kind == "strand" and prefix.startswith("Aset_rock_"):
                split_shore_scan(work/path.name, work)
            # Never include pieces left over from an older, differently split scan.
            staged = sorted(work.glob("*.npz"))
            if any(not (work/p.name).exists() for p in target.glob(prefix+"_LOD0-*.npz")):
                raise ValueError(f"Stale pieces in {target} for {prefix}. Stage into a fresh library.")
            material_from_scan(colors[0].parent, library/"sources"/prefix,
                               atlas=colors[0].stem.removesuffix("_Albedo"), side=1024 if compact else 2048)
            for piece in staged:
                piece.replace(target/piece.name)
        print("Staged", prefix, "with scan normals", flush=True)


def wayside_material(scan, target):
    """Match every map to the selected colour atlas, including its resolution."""
    # A partial scan can still use the derived normal. Never substitute an
    # unrelated atlas (including a different LOD) from the same directory.
    material_from_scan(scan.parent, target, atlas=scan.stem.removesuffix("_Albedo"),
                       allow_derived=True)


def stage(source, scans, library, sealed=None):
    """Match the scan by its full mesh prefix, never by a generic LOD filename."""
    from island_rock import rock_shell

    target = library / "prototypes/wayside"
    target.mkdir(parents=True, exist_ok=True)
    for path in sorted(source.rglob("Aset_*.npz")):
        painted = path.parent.name == "painted"
        if sealed is not None and (sealed/path.name).is_file() and not painted:
            path = sealed/path.name
        with np.load(path, allow_pickle=False) as data:
            if rock_shell(data["vertices"], data["indices"]) is not None:
                print(f"Skipping unsealed surface {path.name}")
                continue
        dest = target / "painted" if painted else target
        dest.mkdir(exist_ok=True)
        if painted:
            prefix = path.stem.split("_LOD")[0]
            colors = list(scans.glob("*/"+prefix+"_*_Albedo.jpg"))
            if len(colors) != 1:
                raise ValueError(f"Expected one albedo for {path.name}")
            wayside_material(colors[0], library/"sources"/prefix)
        shutil.copyfile(path, dest / path.name)
        print("Staged", path.stem, "scan UVs" if painted else "projected UVs", flush=True)



def verge_sites(roads, height, density, sand, bumps, sea, levels, snow_line, *, timber=False, blocks=False):
    """Sample in metres on both banks. Bedrock follows exposed cuts,
    mossy logs favour shelter and small debris gathers below the cut.
    """
    from island_population import cell_noise, near_ground
    from island_skirts import terrain_y

    for path, half, tracks, _ in roads.paths:
        src = path[:, ::2]
        t = np.r_[0., np.linalg.norm(np.diff(src, axis=0), axis=1).cumsum()]
        for side in (-1, 1):
            # Quantise the first anchor for a stable per-route seed.
            seed = (round(src[0, 0]*10)*73471 + round(src[0, 1]*10)*159733 + side*59533) & 0xffffffff
            for lane, (kind, spacing) in enumerate((
                ("wall", 9.), ("spur", 4.9), ("log", 6.4), ("chips", 2.8), ("edge", 1.65)
            )):
                if (kind == "wall" and not blocks) or (kind == "log" and not timber):
                    continue
                stations = np.arange(.6, t[-1], spacing)
                ids = np.arange(len(stations), dtype="u4") + np.uint32((seed+lane*314159) & 0xffffffff)
                def rnd(n):
                    return cell_noise(ids, n)
                stations += (rnd(1)-.5)*spacing*.83
                base = np.column_stack([np.interp(stations, t, c) for c in path.T])
                xz = base[:, ::2]
                # Sample the original spline tangent, even for short spurs.
                tangent = np.column_stack([np.interp(stations+1, t, c) -
                                            np.interp(stations-1, t, c) for c in src.T])
                tangent /= np.maximum(1.e-5, np.linalg.norm(tangent, axis=1, keepdims=True))
                normal = side * tangent[:, ::-1] * [1., -1.]
                # A continuous deposit profile, shared by large and small
                # stones, avoids regularly spaced chains along the spline.
                x, z = xz.T
                bank = .49 + .21*np.sin(.052*x+.103*z+side) + .24*np.cos(.192*x-.127*z)
                offset = half + {"wall": 13.+rnd(2)*9., "spur": .9+7.*rnd(2)**2,
                                 "log": 1.3+5.8*rnd(2), "chips": -.98+2.7*rnd(2),
                                 "edge": -.33+2.2*rnd(2)}[kind]
                spot = xz + normal*offset[:, None]
                elev = near_ground(height, spot, bumps, sea)
                lip = near_ground(height, xz+normal*(half+24.), bumps, sea) - base[:, 1]
                exposed = np.clip((lip-1.3)/10., 0, 1)
                shade = terrain_y(density, xz+normal*(half+18.))/255.
                dry = terrain_y(sand, spot) > 102
                wet = np.maximum(terrain_y(levels, spot)*(5120./65535.)-512., sea) if levels is not None else sea
                gap, _, _ = roads.query(spot, 36.)
                ok = (elev > wet+1.6) & (elev < snow_line-90.)
                yaw = np.arctan2(-tangent[:, 1], tangent[:, 0])
                if kind == "wall":
                    family = "roadwall"
                    ok &= rnd(4) < exposed * (.34+.73*bank)
                    size = 5.2 + 8.6*rnd(5)
                    stretch = .46 + .55*rnd(6)
                    yaw += side*(rnd(7)-.5)*.81
                elif kind == "spur":
                    family = "roadrock"
                    ok &= rnd(4) < .13 + .58*bank + .26*exposed
                    size = .66 + (2.1 + 1.65*exposed)*rnd(5)**2
                    stretch = .59 + .69*rnd(6)
                    yaw += rnd(7)*6.283
                elif kind == "log":
                    family = "roadlog"
                    ok &= (~dry) & (rnd(4) < .029+.25*shade)
                    size = 1.7 + 2.6*rnd(5)
                    stretch = .74+.39*rnd(6)
                    yaw += (rnd(7)-.5)*1.44
                elif kind == "chips":
                    family = "roadbar"
                    ok &= tracks > 0
                    ok &= (rnd(4) < .19+.45*bank+.25*exposed) & (~dry)
                    size = .25+.49*rnd(5)
                    stretch = np.ones_like(size)
                    yaw += rnd(7)*6.283
                else:
                    family = "roadheath"
                    ok &= (rnd(4) < .46*bank+.26*shade) & (~dry)
                    size = .39+.75*rnd(5)
                    stretch = .82+.51*rnd(6)
                    yaw += rnd(7)*6.283
                ok &= gap > (.64*size+.18 if kind in ("wall", "spur", "log") else
                             -.91 if kind == "chips" else -.12)
                for i in np.flatnonzero(ok):
                    yield family, *map(float, (spot[i, 0], elev[i], spot[i, 1], yaw[i], size[i], stretch[i]))


def meadow_sprays(scans, library):
    """Build four masked, matched bunches for a two-layer moorland verge."""
    from vegetation_textures import reduce_cutout_color
    target = library / "sources" / "MoorGrass"
    sources = []
    for code in ("olcfP2", "okqoB2", "pbnlo2", "qhetk2"):
        source, = scans.glob(f"*_{code}_*atlas_ms")
        sources.append(source)
    target.mkdir(parents=True, exist_ok=True)
    for channel, label in (("Albedo", "Diffuse"), ("Normal", "nor_gl"),
                           ("Opacity", "Alpha"), ("Roughness", "Rough")):
        tiles = []
        for i, folder in enumerate(sources):
            path, = folder.glob(f"*_{channel}.jpg")
            if channel == "Albedo":
                mask, = folder.glob("*_Opacity.jpg")
                image = reduce_cutout_color(cv2.imread(str(path)), cv2.imread(str(mask), 0),
                                            (1024, 1024))
                # The dry scans already contain bright seed heads. Lift
                # only the deep green rushes. Vertex colours supply the
                # differences between colonies.
                if i == 3:
                    image = image.astype("f") * [1.12, 1.29, 1.43]
            else:
                image = cv2.imread(str(path), cv2.IMREAD_REDUCED_COLOR_4)
                if image is None:
                    raise ValueError(f"Bad meadow scan {path}")
            if channel == "Opacity":
                image = image.astype("f")*1.72
                image[[0, -1]] = 0
                image[:, [0, -1]] = 0
            tiles.append(image.clip(0, 255).astype("u1"))
        atlas = np.vstack([np.hstack(tiles[:2]), np.hstack(tiles[2:])])
        if not cv2.imwrite(str(target/(label+".png")), atlas):
            raise OSError("Cannot stage meadow atlas")


# Two silhouettes per pigment share the existing atlas and material.
# Linear vertex colours compensate for the warm, sun-bleached scan.
MOOR_PIGMENTS = ((.57, .96, .56), (.79, .94, .68), (.96, .91, .81))


def moor_tint(vertices, pigment, *, upland=False):
    """Keep the contact dark and let short leaves catch light above the mat."""
    blade = np.clip(vertices[:, 1]/.24, 0., 1.)
    light = .51 + .49*(1.-(1.-blade)**2)
    colors = np.ones((len(vertices), 4), dtype="f")
    colors[:, :3] = light[:, None]*pigment
    if upland:
        # Last season's brown leaves stay close to the roots. Exposed
        # seed heads bleach above the tussock. Keep the same fitted cards.
        head = np.clip((vertices[:, 1]-.23)/.25, 0., 1.)
        colors[:, :3] *= np.array([.59, .25, .16]) + head[:, None]*[.43, .47, .36]
    return colors


def moor_colonies(points, density, sand):
    """Choose one pigment pair per tuft, independent of placement order."""
    from island_skirts import terrain_y
    points = np.asarray(points)
    x, z = points.T
    shade = terrain_y(density, points)/255.
    dry = terrain_y(sand, points)/255.
    # Break up the broad woodland and sand masks at clump scale. The
    # shorter wave bends the patch boundary without a grid of hard cells.
    patch = np.sin(.41*x+.67*z+1.6*np.sin(.39*z-.18*x))
    patch += .85*np.sin(.74*x-.28*z+.71*np.sin(1.7*z+.65*x))
    maturity = .53 + .24*patch + .48*dry - .48*shade
    return np.searchsorted((.33, .70), maturity)


def grass_patch(library):
    """A patch has low shoots, green tussocks and higher seed-bearing culms."""
    key = "MoorGrass"
    folder = library / "sources" / key
    if not (folder/"Alpha.png").is_file():
        return []
    fitter = CardFitter.load(folder)
    paths = []
    for variant in range(2*len(MOOR_PIGMENTS)):
        rng = np.random.default_rng(43563+variant)
        verts, faces = [], []
        # Droop two layers of sprigs in the same clump, rather than a
        # billboard always facing the viewer. Some gaps between clumps.
        peak = 0.
        for j in range(27+variant):
            theta = 2.4*j+rng.uniform(-.6,.6)
            r = rng.uniform(.04,.87)
            pos = r*np.array([np.cos(theta), 0., .72*np.sin(theta)])
            tile = rng.choice([0, 1, 2, 3], p=[.43, .23, .14, .2])
            height = [.29, .52, .48, .36][tile] * rng.uniform(.58,1.31)
            width = height * [2.81, 1.20, 1.18, 1.32][tile]
            # Cross the exposed panicles. Short grass is a thick tangle
            # of overlapping neighbours, so a second plane adds overdraw.
            angles = (theta, theta+1.48) if height > .39 or j % 4 == 0 else (theta,)
            for angle in angles:
                d = np.array([np.cos(angle), 0., np.sin(angle)])
                right = np.array([-d[2], 0., d[0]])
                start = len(verts)
                # Only tall sprays need an extra segment to bend.
                for k, t in enumerate((0., .44, 1.) if height > .52 else (0., 1.)):
                    for i, side in enumerate([-.49,.49]):
                        p = pos + width*side*right + d*height*(.18*t*t-.05)
                        p[1] = t*(height+.05)-.05
                        n = d*.38 + side*right*.78 + [0., .55+.43*t, 0.]
                        u = .5+side
                        v = 1.-t
                        if tile == 0:
                            v = .477*v + (0. if j%2 else .5)
                        uv = (np.array([tile % 2, tile // 2])+.006+.988*np.array([u,v]))*.5
                        verts.append((*p, *(n/np.linalg.norm(n)), *uv))
                peak = max(peak, _fit_last(fitter, verts, faces, start, 2))
        path = folder / f"Moor_{variant}.npz"
        np.savez(path, vertices=np.array(verts, "f"), indices=np.array(faces, "u4"),
                 rootHeight=np.float32(peak), pigment=np.array(MOOR_PIGMENTS[variant//2], "f"))
        paths.append((path, key))
    fitter.report("Grass")
    return paths


def _fit_last(fitter, verts, faces, start, columns):
    # The planting datum uses the uncut height. Trimming transparent
    # tips must not move the roots, or rescale the terrain offset.
    peak = max(v[1] for v in verts[start:])
    v, f = fitter.fit(verts[start:], columns, flip=True)
    verts[start:] = v
    faces.extend(f+start)
    return peak


def flowering_heath(library):
    """Fold a scanned flowering spray over radially growing stems."""
    root = library / "boughs"
    key = "FloweringHeath"
    if not (root/"qgpj12_Albedo.jpg").exists():
        return []
    folder = library / "sources" / key
    folder.mkdir(parents=True, exist_ok=True)
    for channel, label in (("Albedo", "Diffuse"), ("Normal", "nor_gl"),
                           ("Opacity", "Alpha"), ("Roughness", "Rough")):
        img = cv2.imread(str(root/f"qgpj12_{channel}.jpg"), cv2.IMREAD_REDUCED_COLOR_4)
        if img is None:
            raise ValueError(f"Missing qgpj12 {channel}")
        if channel == "Albedo":
            # Warm the flower spikes without bleaching the leaf clusters.
            red = np.clip((img[:, :, 2].astype(float)-img[:, :, 1]-2)/19., 0, 1)
            img = np.clip(img * [1.29, 1.21, 1.32] + red[:, :, None]*[51., 15., 54.], 0, 255)
            # The single qgpj12 scan runs from tip to stem base in V.
            # Muted lower leaves frame the crown. Leave cutout coverage
            # and the response to changing light intact.
            v = (np.arange(img.shape[0]) + .5) / img.shape[0]
            cover = np.clip((v - .29) / .38, 0., 1.)
            img *= (1. - .33*cover*cover*(3. - 2.*cover))[:, None, None]
        if channel == "Opacity":
            img = np.minimum(255, img.astype(float)*1.45)
        if not cv2.imwrite(str(folder/(label+".png")), img.astype("u1")):
            raise OSError("Cannot stage flowering spray")
    paths = []
    fitter = CardFitter.load(folder)
    rng = np.random.default_rng(21601)
    for variant in range(4):
        verts, faces = [], []
        peak = 0.
        for j in range(28 + 7*variant):
            a = 2.4*j+rng.uniform(-.26, .26)
            u = np.array([np.cos(a), 0., np.sin(a)])
            v = np.array([-u[2], 0., u[0]])
            r = rng.uniform(.03, 1.)
            length = rng.uniform(.34, .57)
            orig = u*r*.23
            count = len(verts)
            for k, t in enumerate([0., .45, 1.]):
                stem = orig + length*(r*(.58*t+.21*t*t)*u + [0., t*(1.-r*.29), 0.])
                for s in (-.48, 0., .48):
                    pos = stem + length*(s*v - .52*s*s*u)
                    n = u*(.21+.65*r) + 1.3*s*v + [0., .51+t*.26, 0.]
                    verts.append((*pos, *(n/np.linalg.norm(n)), .447+.895*s, .91-t*.84))
            peak = max(peak, _fit_last(fitter, verts, faces, count, 3))
        path = folder / f"Heather_{variant}.npz"
        np.savez(path, vertices=np.array(verts, "f"), indices=np.array(faces, "u4"), rootHeight=np.float32(peak))
        paths.append((path, key))
    fitter.report("Heath")
    return paths


# Atlas cell, where the stem meets the foot of the scan, and BGR gain.
SHRUBS = (("qhtlz2", .523, (1.05, 1.17, 1.26)), ("qibjy2", .476, (1.04, 1.13, 1.14)),
          ("qicjD2", .504, (1.22, 1.3, 1.23)), ("qifhY2", .521, (1.25, 1.36, 1.37)))


def brushwood(library):
    """Four scanned sprays shared by open, upright and low spreading bushes."""
    root = library / "boughs"
    key = "Brushwood"
    if not all((root / f"{code}_Albedo.jpg").is_file() for code, _, _ in SHRUBS):
        return []
    folder = library / "sources" / key
    folder.mkdir(parents=True, exist_ok=True)
    for channel, label in (("Albedo", "Diffuse"), ("Normal", "nor_gl"),
                           ("Opacity", "Alpha"), ("Roughness", "Rough")):
        tiles = []
        if channel != "Opacity":
            bark = library / "sources/bark_brown_02" / (label+".png")
            patch = cv2.imread(str(bark), cv2.IMREAD_COLOR)
            if patch is None:
                raise ValueError(f"Cannot read {bark}")
            patch = cv2.resize(patch, (1024, 1024), interpolation=cv2.INTER_AREA)
        for code, _, gain in SHRUBS:
            file = root / f"{code}_{channel}.jpg"
            img = cv2.imread(str(file), cv2.IMREAD_REDUCED_COLOR_4)
            if img is None:
                raise ValueError(f"Cannot read {file}")
            img = cv2.resize(img, (1024, 1024), interpolation=cv2.INTER_AREA)
            if channel == "Albedo":
                img = np.clip(img*gain, 0, 255).astype("u1")
            if channel == "Opacity":
                img = cv2.convertScaleAbs(img, alpha=1.35)
                img[[0, -1]] = 0
                img[:, [0, -1]] = 0
            # The leaf mask ends above row 930. Use the same UV cell
            # for a thin strip of bark on each woody branch.
            if channel == "Opacity":
                img[956:] = 255
            else:
                img[956:] = patch[224:292]
            tiles.append(img)
        atlas = np.vstack([np.hstack(tiles[:2]), np.hstack(tiles[2:])])
        if not cv2.imwrite(str(folder/(label+".png")), atlas):
            raise OSError(f"Cannot stage {label} for {key}")
    paths = []
    fitter = CardFitter.load(folder)
    for variant in range(8):
        v, f, peak = shrub_mesh(variant, fitter)
        path = folder / f"Thicket_{variant}.npz"
        np.savez(path, vertices=v, indices=f, rootHeight=np.float32(peak))
        paths.append((path, key))
    fitter.report("Brushwood")
    return paths


def shrub_mesh(variant, fitter=None):
    """Woody shoots fork into short leaf sprays with rounded crown normals."""
    rng = np.random.default_rng(74471 + variant)
    verts, faces = [], []
    tile = variant % len(SHRUBS)
    peak = 0.
    root_u = SHRUBS[tile][1]
    cell = np.array([tile % 2, tile // 2])

    def stem(base, tip, radius):
        # Taper the same ring towards the leaf spray. The narrow bark
        # strip occupies the otherwise empty bottom margin of each scan.
        axis = tip-base
        axis /= np.linalg.norm(axis)
        x = np.cross(axis, [0., 0., 1.])
        x /= np.linalg.norm(x)
        z = np.cross(axis, x)
        start = len(verts)
        for center, r, u in ((base, radius, .12), (tip, radius*.35, .88)):
            for i in range(3):
                a = i*np.pi*2/3.
                n = np.cos(a)*x+np.sin(a)*z
                uv = .5*(cell + (u, .949+.015*i))
                verts.append((*(center + n*r), *n, *uv))
        for i in range(3):
            a = start+i
            b = start+(i+1)%3
            faces.extend((a, b, a+3, b, b+3, a+3))

    def tuft(origin, angle, elevation, length, roll):
        nonlocal peak
        # Rotate a shallow leaf fan about the stem. Avoid looking along
        # rows of coplanar edge-on sprays when approaching the shrub.
        d = np.array([np.cos(angle), 0., np.sin(angle)])
        axis = d*np.cos(elevation)+[0., np.sin(elevation), 0.]
        across = np.array([-d[2], 0., d[0]])
        across = np.cos(roll)*across + np.sin(roll)*np.cross(axis, across)
        outward = np.cross(axis, across)
        width = length*rng.uniform(.91, 1.22)
        first = len(verts)
        for k, t in enumerate((0., .45, 1.)):
            # Start inside the wood to cover the transparent foot of the scan.
            shaft = origin + length*((t-.044)*axis+.14*t*t*outward)
            for i, u in enumerate((.018, root_u, .982)):
                side = u-root_u
                p = shaft + width*(side*across-.49*side*side*outward)
                n = p*[1., 1.41, 1.]-[0., .285, 0.] + .24*outward+.32*side*across
                n[1] = max(.13, n[1])
                uv = .5*(cell+(u, .916-.842*t))
                verts.append((*p, *(n/np.linalg.norm(n)), *uv))
                if not fitter and i and k:
                    start = first+3*(k-1)+i-1
                    faces.extend(start+b for b in (0,3,1,1,3,4))
        if fitter:
            peak = max(peak, _fit_last(fitter, verts, faces, first, 3))
        else:
            peak = max(peak, max(v[1] for v in verts[first:]))

    # Inner shoots stand upright. The final loose whorl follows the
    # ground and flares out beneath the taller central shoots.
    broad = variant >= 4
    shoots = 12 if broad else 10
    for j in range(shoots):
        theta = j*2.39996 + rng.uniform(-.51, .51)
        radial = np.array([np.cos(theta), 0., np.sin(theta)])
        r = (j+.5)/shoots
        h = (.64-.45*r)*(.71 if broad else 1.)*rng.uniform(.8, 1.21)
        reach = (.18 + .44*r)*r*(1.15 if broad else .91)
        root = radial*(.085*r) + [0., -.11, 0.]
        tip = radial*reach + [0., h, 0.]
        stem(root, tip, rng.uniform(.009, .021))
        tuft(tip, theta, rng.uniform(1.11, 1.66)-.86*r, rng.uniform(.41, .61),
             rng.uniform(-1.1, 1.1))
        for side, fraction in ((-1, .64), (1, .83)):
            fork = root + (tip-root)*fraction
            tuft(fork, theta+side*rng.uniform(.66, 1.57), rng.uniform(.51, .97)-.42*r,
                 rng.uniform(.34, .58), rng.uniform(-1.2, 1.2))
    return np.array(verts, "f"), np.array(faces, "u4"), peak


def thicket_sites(roads, height, density, sand, bumps, sea, levels, snow_line, route, palette):
    """Populate broken stands outside the short, individually dressed cuts."""
    from island_population import near_ground, route_clearance, surface_grade
    from island_skirts import terrain_y

    for (path, half, _, _), (sections, _) in zip(roads.paths, roads.dressing):
        src = path[:, ::2]
        t = np.r_[0., np.linalg.norm(np.diff(src, axis=0), axis=1).cumsum()]
        seed = round(src[0, 0]*19841+src[0, 1]*7537) & 0xffffffff
        for hand in (-1, 1):
            rng = np.random.default_rng([seed, hand+1, 380])
            s = np.arange(.5, t[-1], 6.4)
            s += rng.uniform(-3., 3., len(s))
            def at(k):
                return np.stack([np.interp(k, t, c) for c in src.T], axis=-1)
            axis = at(s+.5)-at(s-.5)
            right = axis[:, ::-1]*[-hand, hand] / np.maximum(1.e-6, np.linalg.norm(axis, axis=1)[:, None])
            centre = at(s) + right*(half+1.6+10.*rng.random((len(s), 1))**2)
            open_bank = (s > 0) & (s < t[-1])
            for start, stop, _ in sections:
                open_bank &= (s < start-2.) | (s > stop+2.)
            # Group the woody stems on the lee side of the hills. Carry
            # grass beyond the fringe so bushes do not sit on bare soil.
            forest = terrain_y(density, centre)/255.
            active = open_bank & (rng.random(len(s)) < .41+.55*forest)
            if not active.any():
                continue
            for kind, count, scatter, low, high in (("brushwood", 3, 1.24, .58, 1.66),
                                                     ("roadtuft", 6, 1.71, .81, 1.64)):
                if kind not in palette:
                    continue
                q = centre[active].repeat(count, axis=0)
                q += rng.normal(0., scatter, q.shape)
                elev = near_ground(height, q, bumps, sea)
                wet = np.maximum(terrain_y(levels, q)*(5120./65535.)-512., sea) if levels is not None else sea
                grade = np.linalg.norm(surface_grade(height, q, bumps, sea), axis=1)
                gap, _, _ = roads.query(q, 9.)
                scale = rng.uniform(low, high, len(q))
                live = (elev > wet+2.5) & (elev < min(1230., snow_line-90.)) & (grade < .48)
                live &= (terrain_y(sand, q) <= 97) & (route_clearance(*q.T, route) > 42.+scale)
                live &= gap > (.9+.71*scale if kind == "brushwood" else .18)
                for i in np.flatnonzero(live):
                    yield (kind, float(q[i,0]), float(elev[i]), float(q[i,1]), rng.uniform(0., 6.283),
                           float(scale[i]), rng.uniform(.72, 1.09))


def camp_sites(roads, height, density, sand, bumps, sea, levels, snow_line, route, palette):
    """Plant broken colonies around a camp, leaving its travel lane clear."""
    from island_population import near_ground, route_clearance, surface_grade
    from island_skirts import terrain_y

    # Centres in clearing coordinates with separate longitudinal and
    # lateral variation. Leave gaps at the door, stores, hearth and seat.
    pockets = np.array([
        [-6.7, 3.2, 1.15, .81], [-4.7, 5.4, .94, 1.38],
        [-7.3, -3.4, .97, .81], [-2.9, -4.5, 1.22, 1.44],
        [4.1, -3.6, 1.28, 1.22], [6.8, -2.6, .95, .76],
        [6.5, 3.6, 1.18, 1.46], [4.1, 5.7, .8, 1.16],
        [-6.1, -7.5, 1.59, 1.73], [5.7, -7.4, 1.67, 1.98]])
    for center, yaw in roads.camps:
        c, s = np.cos(yaw), np.sin(yaw)
        seed = round(center[0]*19841+center[2]*7537) & 0xffffffff
        for lane, (kind, count, lo, hi, reach) in enumerate((
                ("roadrock", 3, .64, 1.83, .77),
                ("roadtuft", 47, .48, 1.42, .45),
                ("roadheath", 10, .57, 1.24, .52),
                ("brushwood", 4, .86, 1.43, .76),
                ("roadbar", 16, .15, .44, .12))):
            if kind not in palette and kind != "roadbar":
                continue
            rng = np.random.default_rng([seed, 842, lane])
            sites = np.repeat(pockets, count, axis=0)
            local = sites[:, :2]+sites[:, 2:]*rng.normal(size=(len(sites), 2))
            if kind == "roadbar":
                local *= rng.uniform(.53, 1., (len(sites), 1))
            p = local@np.array([[c, -s], [s, c]])+center[::2]
            size = rng.uniform(lo, hi, len(p))
            margin = size*reach
            y = near_ground(height, p, bumps, sea)
            x, z = local.T
            ok = np.abs(x) > 1.98+margin
            ok &= (np.abs(x) < 13.) & (np.abs(z) < 13.)
            for path, half, _, index in roads.paths:
                ok &= index.query(p)[0] > half+.19+margin
            if kind == "roadbar":
                # Keep the coarser gravel fans out from under the groundsheet.
                ok &= ((x < -7.08) | (x > -1.96) | (z < -3.7) | (z > 2.03))
                ok &= np.hypot(x-4.65, z-.97) > 1.13
            else:
                for left, right, back, front in ((-7.57, -1.99, -3.22, 2.92),
                                                 (3.45, 6.72, -.56, 2.1)):
                    ok &= (x < left-margin) | (x > right+margin) | (z < back-margin) | (z > front+margin)
                ok &= np.hypot(x-4.95, z+2.72) > .27+margin
            if kind == "brushwood":
                ok &= np.hypot(x, z) > 7.6
            wet = np.maximum(terrain_y(levels, p)*(5120./65535.)-512., sea) if levels is not None else sea
            ok &= (y > wet+1.6) & (y < min(1230., snow_line-90.))
            ok &= (terrain_y(sand, p) < 102) & (route_clearance(*p.T, route) > 42.+margin)
            ok &= np.linalg.norm(surface_grade(height, p, bumps, sea), axis=1) < .41
            if kind == "roadheath":
                ok &= terrain_y(density, p) < 143
            for i in np.flatnonzero(ok):
                scale = rng.uniform(.41, .68) if kind == "roadrock" else rng.uniform(.67, .99)
                yield (kind, float(p[i, 0]), float(y[i]), float(p[i, 1]), rng.uniform(0., 6.283),
                       float(size[i]), scale)


def bank_sites(roads, height, density, sand, bumps, sea, levels, snow_line, route, palette):
    """Continue heath and stone seams up the sculpted banks of dressed cuts."""
    from island_population import near_ground, route_clearance, surface_grade
    from island_roads import road_frames
    from island_skirts import terrain_y

    for (path, half, _, _), (sections, _), relief in zip(roads.paths, roads.dressing, roads.relief):
        if not relief or not sections:
            continue
        src = path[:, ::2]
        t = np.r_[0., np.linalg.norm(np.diff(src, axis=0), axis=1).cumsum()]
        for start, stop, width in sections:
            # Follow the local contour in short broken mats. Scatter their
            # centres freely so the far edge never follows the road exactly.
            seed = round(src[0, 0]*19841+src[0, 1]*7537+start*397) & 0xffffffff
            rng = np.random.default_rng([seed, 719])
            n = int(np.ceil((stop-start)*.68))
            station = rng.uniform(start, stop, n)
            origin, right, _ = road_frames(src, t, station)
            reach = min(62., width*3.6)
            span = rng.uniform(width*.62, reach, n)
            hand = rng.choice([-1., 1.], n)
            centers = origin + right*((half+span)*hand)[:, None]
            slope = surface_grade(height, centers, bumps, sea)
            grade = np.linalg.norm(slope, axis=1)
            across = slope/np.maximum(.001, grade[:, None])
            across = np.where((grade < .07)[:, None], right, across)
            along = across[:, ::-1]*[-1., 1.]
            crowns = terrain_y(density, centers)/255.
            # Exposed faces show the bedrock. Seed sheltered bushes in
            # pockets between them, with heather on the sunnier flanks.
            bare = rng.random(n) < np.clip(.11+.60*grade, .11, .65)
            scrub = ~bare & (rng.random(n) < .20+.48*crowns)
            for lane, (kind, active, count, lo, hi, max_grade) in enumerate((
                    ("roadrock", bare, 3, 1.32, 4.1, .77),
                    ("brushwood", scrub, 6, 1.08, 2.25, .48),
                    ("roadheath", ~bare & ~scrub, 12, 1.04, 2.21, .59),
                    ("roadtuft", ~bare, 7, 1.13, 1.96, .54))):
                if kind not in palette or not active.any():
                    continue
                # Independent streams keep all other roots stable as the
                # artist adds or removes a family from the palette.
                prng = np.random.default_rng([seed, 973, lane])
                rows = np.flatnonzero(active).repeat(count)
                x = prng.normal(0., 2.31, len(rows))
                z = prng.normal(0., 1.01, len(rows))
                spot = centers[rows]+along[rows]*x[:, None]+across[rows]*z[:, None]
                elev = near_ground(height, spot, bumps, sea)
                wet = np.maximum(terrain_y(levels, spot)*(5120./65535.)-512., sea) if levels is not None else sea
                tilt = np.linalg.norm(surface_grade(height, spot, bumps, sea), axis=1)
                gap, _, _ = roads.query(spot, 12.)
                size = prng.uniform(lo, hi, len(rows))
                ok = (gap > 3.+size) & (tilt < max_grade)
                ok &= (elev > wet+2.5) & (elev < min(1230., snow_line-90.))
                ok &= (terrain_y(sand, spot) < 98) & (route_clearance(*spot.T, route) > 42.+size)
                if kind == "roadheath":
                    ok &= terrain_y(density, spot) < 143
                for i in np.flatnonzero(ok):
                    stretch = prng.uniform(.39, .74) if kind == "roadrock" else prng.uniform(.61, .94)
                    yield (kind, float(spot[i, 0]), float(elev[i]), float(spot[i, 1]),
                           prng.uniform(0., 6.283), float(size[i]), stretch)


def grove_sites(roads, height, density, sand, bumps, sea, levels, snow_line, route, palette):
    """Use canopy paint at the final root to populate authored woodland pockets."""
    from island_population import near_ground, route_clearance, surface_grade
    from island_skirts import terrain_y

    for center, radius in roads.groves:
        seed = round(center[0]*19841+center[1]*7537) & 0xffffffff
        # The plant colonies are denser on sheltered slopes. Keep timber
        # sparse and use the same scan library as the main road cuts.
        for lane, (kind, rate, count, spread, lo, hi) in enumerate((
                ("roadrock", .009, 3, 1.7, .54, 2.45),
                ("roadlog", .003, 1, .2, 1.48, 3.43),
                ("twig", .018, 3, .92, .48, 1.71),
                ("roadheath", .28, 8, 1.3, .53, 1.57),
                ("woodfern", .13, 5, .82, .33, .92),
                ("oxalis", .36, 11, .38, .14, .44),
                ("roadtuft", 1.42, 10, 1.91, .68, 1.52),
                ("brushwood", .126, 6, 1.67, .72, 2.24))):
            if kind not in palette:
                continue
            rng = np.random.default_rng([seed, lane])
            total = int(np.ceil(rate*np.pi*radius**2/count))
            a = rng.uniform(-np.pi, np.pi, total)
            parents = center + np.column_stack((np.cos(a), np.sin(a)))*(radius*np.sqrt(rng.random((total,1))))
            p = parents.repeat(count, 0) + rng.normal(0., spread, (total*count, 2))
            y = near_ground(height, p, bumps, sea)
            tilt = np.linalg.norm(surface_grade(height, p, bumps, sea), axis=1)
            forest = terrain_y(density, p)/255.
            water = np.maximum(terrain_y(levels, p)*(5120./65535.)-512., sea) if levels is not None else sea
            size = rng.uniform(lo, hi, total*count)
            gap, _, _ = roads.query(p, 12.)
            keep = (gap > .9+.54*size) & (route_clearance(*p.T, route) > 42.+size)
            keep &= (y > water+3.) & (y < min(1230., snow_line-90.)) & (tilt < .67)
            if kind != "roadrock":
                keep &= (terrain_y(sand, p) <= 97) & (forest > .19)
            if kind in ("woodfern", "oxalis"):
                keep &= (forest > (.25 if kind == "woodfern" else .32)) & (tilt < .38)
            if kind == "roadtuft":
                keep &= rng.random(len(p)) > .47*forest
            if kind == "brushwood":
                # Keep the tallest clumps off exposed rock faces.
                keep &= (tilt < .48) & (forest > .24)
            # Thin at the margins without cutting an abrupt circle in the cover.
            keep &= (np.linalg.norm(p-center, axis=1)/radius < .75+.25*rng.random(len(p)))
            for i in np.flatnonzero(keep):
                yield (kind, float(p[i,0]), float(y[i]), float(p[i,1]), rng.uniform(0., 6.283),
                       float(size[i]), rng.uniform(.72, 1.09))


def dress_cut(roads, height, density, sand, bumps, sea, levels, snow_line, *,
              timber=False, blocks=False, median=False, bushes=False):
    """Cluster natural deposits around authored outcrops and drainage pockets.
    Coordinates are station and signed metres to the right of the route.
    """
    from island_population import near_ground
    from island_skirts import terrain_y
    from island_roads import road_frames

    for (path, half, tracks, _), (sections, landmarks) in zip(roads.paths, roads.dressing):
        if not sections and not landmarks:
            continue
        src = path[:, ::2]
        t = np.r_[0., np.linalg.norm(np.diff(src, axis=0), axis=1).cumsum()]
        def frames(s):
            return road_frames(src, t, s)

        for family, x, z, yaw, scale, stretch in landmarks:
            if ((family == "roadlog" and not timber) or (family == "roadwall" and not blocks)
                    or (family == "brushwood" and not bushes)):
                continue
            p = np.array([[x, z]])
            # Keep the entire rock beyond the walking line at inside turns.
            clearance = .65*scale if family == "crag" else .36*scale-.3
            if roads.query(p, 40.)[0][0] > clearance:
                y = near_ground(height, p, bumps, sea)[0]
                yield family, x, float(y), z, yaw, scale, stretch

        for start, stop, width in sections:
            seed = round(379*start + 113*stop) & 0xffffffff
            if median and tracks > .5 and half >= 2.:
                # The narrow, raised strip between the two wheel tracks
                # supports stunted tufts. Keep traffic openings and skip
                # the wheel paths of crossing roads, clearings and pads.
                prng = np.random.default_rng(seed ^ 0x7b84)
                s = np.arange(start+.06, stop, .17)
                s += prng.uniform(-.06, .06, len(s))
                origin, right, yaw = frames(s)
                drift = .11*np.sin(.81*s) + prng.uniform(-.095, .095, len(s))
                spot = origin + right*drift[:, None]
                elev = near_ground(height, spot, bumps, sea)
                wet = np.maximum(terrain_y(levels, spot)*(5120./65535.)-512., sea) if levels is not None else sea
                live = .59+.25*np.sin(.71*s)+.17*np.sin(1.84*s)
                ok = terrain_y(sand, spot) < 102
                for other, reach, _, index in roads.paths:
                    if other is not path:
                        ok &= index.query(spot)[0] > reach+.35
                for center, radius in roads.pads:
                    ok &= np.linalg.norm(spot-center[::2], axis=1) > radius+.35
                ok &= (elev > wet+1.6) & (elev < snow_line-90.) & (live > prng.random(len(s)))
                for i in np.flatnonzero(ok):
                    size = min(.65, half*.25)*prng.uniform(.70, 1.)
                    yield ("roadtuft", float(spot[i, 0]), float(elev[i]), float(spot[i, 1]),
                           float(yaw[i]), size, .92+.32*live[i])
            rng = np.random.default_rng(seed)
            # A few dense mats separated by eroded openings, with debris
            # concentrated on the shoulder and lower face of each outcrop.
            for family, rate, size_lo, size_hi in (
                    ("roadwall", .069, 3.8, 10.), ("roadrock", .82, .55, 2.23),
                    ("roadlog", .072, 1.1, 2.88), ("roadbar", 3.1, .16, .43),
                    ("roadheath", 6., .48, 1.52), ("roadtuft", 33., .73, 1.72),
                    ("brushwood", 4.4, .59, 1.77)):
                if family == "brushwood" and not bushes:
                    continue
                if family == "roadwall" and not blocks or family == "roadlog" and not timber:
                    continue
                total = int((stop-start)*rate)
                anchors = (total+6)//7
                station = np.clip(rng.uniform(start, stop, anchors).repeat(7)[:total]
                                  + rng.normal(0, 1.44, total), start, stop)
                origin, right, yaw = frames(station)
                hand = rng.choice([-1., 1.], anchors).repeat(7)[:total]
                offset = half + rng.uniform(.1, 1., anchors).repeat(7)[:total]**2 * width
                offset += rng.normal(0, 1.36, total)
                size = size_lo+(size_hi-size_lo)*rng.uniform(size=total)**1.68
                stretch = rng.uniform(.66, 1.03, total)
                if family == "roadwall":
                    offset = np.maximum(half+size*.81, offset+width*.47)
                    stretch *= .63
                elif family == "roadrock":
                    offset = np.maximum(half+size*.58, offset)
                    stretch *= .8
                elif family == "roadbar":
                    # Scatter a little below the outside edge of each
                    # rut, thinning towards the centre of the trail.
                    offset = half*rng.uniform(.51, 1.52, total)
                elif family == "roadlog":
                    offset = np.maximum(half+size*.5, offset)
                elif family == "brushwood":
                    # The outside of a bend carries clumps at varied depths.
                    # Never let the tall woody layer grow over a wheel track.
                    offset = np.maximum(half+1., offset + .65*size)
                elif family == "roadtuft":
                    # Grow through the unpaved margin, in broken bands
                    # that carry uphill beyond the denser heath.
                    spread = rng.random(total)
                    offset = np.where(spread > .69, rng.uniform(half, half+width*1.76, total),
                                      np.maximum(half-.25, offset))
                    stretch *= .91
                else:
                    offset = np.maximum(half-.27, offset)
                spot = origin + right*(hand*offset)[:, None]
                elev = near_ground(height, spot, bumps, sea)
                wet = np.maximum(terrain_y(levels, spot)*(5120./65535.)-512., sea) if levels is not None else sea
                gap, _, _ = roads.query(spot, width+20.)
                ok = (elev > wet+1.6) & (elev < snow_line-90.)
                if family in ("roadheath", "roadtuft", "roadlog", "brushwood"):
                    ok &= terrain_y(sand, spot) < 102
                if family in ("roadrock", "roadwall", "roadbar"):
                    # Let outcrops interrupt the grass in runs, without
                    # turning both edges into parallel rows of boulders.
                    ok &= .78*np.sin(.18*station + hand*1.8) + .58*np.sin(.31*station) > -.23
                elif family == "brushwood":
                    from island_population import surface_grade
                    grade = surface_grade(height, spot, bumps, sea)
                    ok &= (np.linalg.norm(grade, axis=1) < .48) & (gap > .9+.71*size)
                    ok &= .68*np.sin(.162*station+hand*1.6)+.36*np.cos(.75*offset) > -.23
                elif family == "roadheath":
                    ok &= .7*np.sin(.39*station+hand*1.3) + .48*np.cos(.87*offset) > -.17
                if family in ("roadtuft", "roadheath"):
                    # Reject overhanging clumps on narrow walking trails.
                    # Snapping them outwards creates a hedge along the verge.
                    clearance = .24*size-.03 if tracks < .5 else -.3
                    # The distance to the nearest sampled road point can
                    # overstate the exact offset between two samples.
                    ok &= offset > half+clearance
                else:
                    clearance = -half*.5 if family == "roadbar" else .50*size
                ok &= gap > clearance
                yaw += rng.uniform(-.53, .53, total) if family in ("roadlog", "roadwall") else rng.uniform(0, 6.28, total)
                # Jitter can clamp several children to exactly the same
                # end station and verge offset. A prototype's identity is
                # its family and XZ, so keep only the first at each end.
                ends = set()
                for i in np.flatnonzero(ok):
                    if station[i] == start or station[i] == stop:
                        key = tuple(spot[i])
                        if key in ends:
                            continue
                        ends.add(key)
                    yield family, *map(float, (spot[i, 0], elev[i], spot[i, 1], yaw[i], size[i], stretch[i]))


if __name__ == "__main__":
    import argparse
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ("source", "scans", "library"):
        parser.add_argument("--"+key, type=Path, required=True)
    modes = parser.add_mutually_exclusive_group()
    modes.add_argument("--sealed", type=Path)
    modes.add_argument("--ledges", dest="river", action="store_const", const="ledge", help="Stage granite shelves with native LOD0 maps")
    modes.add_argument("--cobbles", dest="river", action="store_const", const="wash", help="Stage small river rocks with 1K scan atlases")
    modes.add_argument("--banks", dest="river", action="store_const", const="bank",
                       help="Stage riverbank outcrops with their native LOD0 materials")
    modes.add_argument("--shore", dest="river", action="store_const", const="strand",
                       help="Stage beach rocks and stranded timber with their native LOD0 materials")
    parser.add_argument("--measurements", type=Path,
                        help="Directory of per-scan JSON dimensions for ledges, cobbles, banks or shore")
    args = parser.parse_args()
    if args.measurements and not args.river:
        parser.error("--measurements requires --ledges, --cobbles, --banks or --shore")
    if args.river:
        stage_river_rocks(args.source, args.scans, args.library, kind=args.river, measurements=args.measurements)
    else:
        stage(args.source, args.scans, args.library, args.sealed)
