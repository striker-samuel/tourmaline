# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
"""Build a GPU canopy from scanned root flares, bark and alpha-cut boughs.

The generator uses only the local scan library. Its mesh order is also the
CPU collision species order. Changing the number of drawing tiers never
changes the population seed or the number of species.
"""
from functools import lru_cache
from pathlib import Path
import math
import subprocess

import cv2
import numpy as np

from nvforest_scene import Model
from foliage_fit import CardFitter

UP = np.array([0., 1., 0.])
# Form, height, spread radius, first live whorl, trunk radius at breast height.
FORMS = (
    ("oak", 17.6, 4.9, .26, .37), ("birch", 13.3, 3.8, .21, .24),
    ("oak", 19.8, 6.0, .35, .43), ("fir", 20.7, 4.5, .15, .29),
    ("fir", 23.8, 5.2, .19, .37), ("pine", 31.4, 6.0, .45, .45),
    ("fir", 7.3, 1.8, .11, .13), ("birch", 7.4, 2.4, .18, .16),
)
# Scan, stem attachment in the packed colour cell, relative pigmentation.
BOUGHS = (("qhtlz2", (.524, .893), (.83, .91, .86)), ("qibjy2", (.477, .893), (.95, 1.03, .95)),
          ("rfee72", (.5, .965), (.99, 1.12, 1.01)), ("rfeiT2", (.5, .965), (1.14, 1.31, 1.22)),
          ("rfee72", (.5, .965), (.98, 1.22, 1.09)), ("olzmL2", (.396, .975), (.85, .91, .75)))


def bough_cell(image, code, channel):
    """Align the isolated stem with the longitudinal axis of the card."""
    if code == "rfee72":
        image = image[:2400]
    elif code == "olzmL2":
        image = image[:2600, :1380]
    else:
        return image
    if channel == "Opacity":
        # These scans contain separate sprays. The bounding rectangles
        # overlap, including a few needles from a neighbouring branch.
        _, labels, stats, _ = cv2.connectedComponentsWithStats((image[:, :, 0] > 64).astype("u1"))
        if len(stats) < 2:
            raise ValueError(f"No branch silhouette in {code}")
        root = 1+np.argmax(stats[1:, cv2.CC_STAT_AREA])
        # Include the partially covered pixels at the silhouette edge.
        keep = cv2.dilate((labels == root).astype("u1"), np.ones((3,3), "u1"))
        image = image * keep[:, :, None]
    if code == "rfee72":
        image = cv2.rotate(image, cv2.ROTATE_90_COUNTERCLOCKWISE)
        if channel == "Normal":
            # The normal is stored in BGR. Rotate its tangent axes with the scan.
            image[:, :, 1:3] = np.stack((image[:, :, 2], 255-image[:, :, 1]), axis=-1)
    return image


def stage_boughs(source, scans, library):
    """Read only complete, CRC-verified members, and keep original source names."""
    from zipfile import ZipFile
    target = library / "boughs"
    target.mkdir(exist_ok=True, parents=True)
    from island_wayside import SHRUBS
    required = [b[0] for b in BOUGHS] + ["qgpj12"]
    for code in dict.fromkeys(required + [b[0] for b in SHRUBS]):
        matches = list(source.glob(f"*_{code}_*atlas_ms.zip"))
        if not matches and code not in required:
            continue
        archive, = matches
        with ZipFile(archive) as data:
            for channel in ("Albedo", "Normal", "Opacity", "Roughness"):
                name, = (n for n in data.namelist() if n.endswith("_" + channel + ".jpg"))
                (target / f"{code}_{channel}.jpg").write_bytes(data.read(name))
    stage_root(scans, library)


def stage_root(scans, library):
    """Preserve the trunk scan's UVs and the moss on the lower stem."""
    import shutil
    from island_wayside import material_from_scan
    scan = scans / "Tree_qkduW_8K_3d_ms"
    target = library / "boughs"
    target.mkdir(exist_ok=True, parents=True)
    material_from_scan(scan, target / "roots")
    shutil.copyfile(scan / "Aset_qkduW_LOD0.obj", target / "root.obj")


ROOT_HEIGHT = 6.4


def root_bark(tiles, scan, *, groom=False):
    """Project the first trunk wrap into the scan UVs once at cook time."""
    pos, _, uv, _ = scan
    n = 1024
    xz = np.zeros((n, n, 3), "f")
    # Keep one interpolated local position per covered texel. Barycentric
    # coordinates cross the cylinder seam without interpolating UVs across it.
    for p, st in zip(pos.reshape(-1, 3, 3), uv.reshape(-1, 3, 2)):
        if not groom and p[:, 1].max() < 1.25:
            continue
        a, b, c = st*n-.5
        d, e = b-a, c-a
        det = d[0]*e[1]-d[1]*e[0]
        if abs(det) < 1.e-6:
            continue
        x0, y0 = np.maximum(0, np.floor(st.min(0)*n-.5).astype(int))
        x1, y1 = np.minimum(n, np.ceil(st.max(0)*n+.5).astype(int))
        y, x = np.ogrid[y0:y1, x0:x1]
        x, y = x-a[0], y-a[1]
        u = (x*e[1]-y*e[0])/det
        v = (y*d[0]-x*d[1])/det
        mask = (u >= 0.) & (v >= 0.) & (u+v <= 1.)
        xz[y0:y1, x0:x1][mask] = p[0]+u[mask,None]*(p[1]-p[0])+v[mask,None]*(p[2]-p[0])
    # Extrude into the gutter as well as over the edge of each UV island.
    empty = (~np.any(xz, axis=2)).astype("u1")
    if empty.all():
        return
    dist, labels = cv2.distanceTransformWithLabels(empty, cv2.DIST_L2, 5, labelType=cv2.DIST_LABEL_PIXEL)
    gutter = (empty != 0) & (dist < 4.)
    xz[gutter] = xz[empty == 0][labels[gutter]-1]
    x, y, z = xz.transpose(2, 0, 1)
    u = np.mod(np.arctan2(-x, -z) / (2.*np.pi), 1.) * .49
    v = 1.-np.clip(y / ROOT_HEIGHT, 0., 1.)
    a = np.clip((y-1.25)/1.77, 0., 1.)
    w = (a*a*(3.-2.*a))[:, :, None]
    for image in tiles:
        base = image[n:, :n]
        bark = cv2.remap(image[:n,:n], (.006+.988*u)*n-.5, (.006+.988*v)*n-.5, cv2.INTER_LINEAR)
        base[:] = np.rint(base*(1.-w)+bark*w).astype("u1")
    if groom:
        from island_winter_bark import finish_flare
        finish_flare(tiles, xz)


def needle_fan(scan, narrow, dense=False):
    """Assemble a bough at card scale from the much smaller scanned twig.

    The root of every spray lands on a bent stem. Rotate tangent normals
    with the colour and coverage, including the mirror on alternate forks.
    """
    width = .64 if narrow else 1.
    side = 1024
    rng = np.random.default_rng(814 if narrow else 923)
    rgba = np.dstack((scan("Albedo"), scan("Opacity")[:, :, 0]))
    packed = np.dstack((scan("Normal"), scan("Roughness")[:, :, 0]))
    origin = np.array([.142,.978] if narrow else [.956,.953])
    extent = np.array([.59, 1.] if narrow else [1.,1.])
    # Rows are right and base-to-tip in the scan, before the mirror.
    forward = unit(np.array([.12,-1.] if narrow else [-1.,-1.]))
    src = np.array([[-forward[1],forward[0]],forward]) * extent
    height = .79 if narrow else .77
    def stem(t):
        curve = .035*math.sin(5.3*t) + .032*t
        return np.array([.5+curve, .965-t*height]) * side
    color = np.zeros_like(rgba)
    color[:,:,:3] = (37,51,59)
    detail = np.empty_like(packed)
    detail[:] = (255,128,128,192)
    last = tuple(np.rint(stem(0)).astype(int))
    for k in range(1,33):
        tip = tuple(np.rint(stem(k/32)).astype(int))
        cv2.line(color, last, tip, (37,51,59,255), round(12-9*k/32), cv2.LINE_AA)
        last = tip
    occupied = cv2.findNonZero((rgba[:, :, 3] > 28).astype("u1"))
    if occupied is None:
        raise ValueError("The evergreen scan has no visible needles")
    hull = cv2.convexHull(occupied)[:, 0] - origin*side
    def place(t, angle, reach, sign):
        anchor = stem(t)
        c, s = math.cos(angle), math.sin(angle)
        orient = np.array([[sign*c,s],[sign*s,-c]])
        m = (orient @ src)/np.array([[width],[1.]])
        projected = (hull @ m.T)
        radius = min(reach, np.min((side*.986-anchor)/np.maximum(projected.max(0),.01)),
                     np.min((anchor-side*.014)/np.maximum(-projected.min(0),.01)))
        m *= radius
        transform = np.column_stack((m,anchor-m@(origin*side)))
        layer = cv2.warpAffine(rgba, transform, (side,side))
        material = cv2.warpAffine(packed, transform, (side,side))
        a = layer[:,:,3].astype('f')/255.
        hit = a > 0
        alpha = a[hit,None]
        base = color[hit].astype('f')
        opacity = alpha+(1.-alpha)*base[:,3:4]/255.
        w = alpha/opacity
        rgb = layer[hit,:3] * (.88+.22*t)
        color[hit,:3] = np.clip(base[:,:3]+w*(rgb-base[:,:3]),0,255)
        color[hit,3] = np.rint(opacity[:,0]*255)
        samples = material[hit].astype('f')
        # BGR normal convention. Texture V points down.
        rot = orient @ (src/extent)
        xy = (samples[:,[2,1]]-127.5)*[1.,-1.]
        samples[:,[2,1]] = 127.5 + (xy @ rot.T)*[1.,-1.]
        under = detail[hit]
        detail[hit] = np.clip(under+w*(samples-under),0,255)
    # The long central bough and its side sprays share a scan. Keep the
    # individual twig silhouettes visible through the gaps between forks.
    count = 10 if narrow else 9
    for i in range(count):
        for flank in (1,-1):
            t = (.47+i+rng.uniform(-.22,.22))/count
            bend = flank*(rng.uniform(.52,1.08)-.38*t)
            reach = rng.uniform(.36,.47)*(1.-.42*t)
            place(t,bend,reach,flank)
    if dense:
        for i in range(6):
            place(.08+.132*i, rng.uniform(-.42,.42), rng.uniform(.18,.28), (-1)**i)
    place(.77, .05, .30, 1)
    # Pad the uncovered filter footprint without increasing coverage.
    empty = (color[:,:,3] < 16).astype("u1")
    _, labels = cv2.distanceTransformWithLabels(empty, cv2.DIST_L2, 5, labelType=cv2.DIST_LABEL_PIXEL)
    for pic in (color[:,:,:3], detail):
        pic[empty==1] = pic[empty==0][labels[empty==1]-1]
    if dense:
        # Keep the inner normals soft. Expanding alpha here sealed the
        # space between needles before the coverage mip chain was built.
        detail[:,:,:3] = .43*detail[:,:,:3] + .57*np.array([255,128,128])

    return color[:,:,:3], color[:,:,3], detail[:,:,:3], detail[:,:,3]


def atlas(lib, folder, root):
    # Share a tile between the upper bark strips. Reserve one for
    # the full scan and leave the six cutout tiles at 1K each.
    color = np.zeros((2048, 4096, 4), np.uint8)
    normal = np.empty_like(color)
    surface = np.empty_like(color)
    bark = lib / "sources/bark_brown_02"
    def image(p):
        a = cv2.imread(str(p))
        if a is None:
            raise ValueError(f"Missing canopy scan {p}")
        return a
    for i in range(8):
        tile = np.s_[i//4*1024:i//4*1024+1024, i%4*1024:i%4*1024+1024]
        if i % 4 == 0:
            def timber(name):
                if i == 4:
                    pixels = image(lib / "boughs/roots" / name)
                    return cv2.resize(pixels, (1024, 1024), interpolation=cv2.INTER_AREA)
                strip = cv2.resize(image(bark / name), (512, 1024), interpolation=cv2.INTER_AREA)
                return np.hstack((strip, strip))
            diffuse = timber("Diffuse.png")
            normal[tile][:, :, :3] = timber("nor_gl.png")
            rough = timber("Rough.png")[:, :, 0]
            if i == 0:
                # Fade from shared root bark to pale birch once. The lower
                # quarter is sampled only by the first pale trunk section.
                weight = np.clip((1024.-np.arange(1024, dtype="f"))/225., 0., 1.)
                gain = (weight*weight*(3.-2.*weight))[:, None, None]
                paper = np.clip(diffuse[:, 512:] * (1.45, 1.26, 1.13) + 27, 0, 255)
                diffuse[:, 512:] = diffuse[:, 512:]*(1.-gain) + paper*gain
            color[tile][:, :, :3] = diffuse
            color[tile][:, :, 3] = 255
            surface[tile] = (0, 0, 235, 0)
        else:
            code, _, tint = BOUGHS[i-1-(i//4)]
            def scan(channel):
                a = image(lib / "boughs" / f"{code}_{channel}.jpg")
                a = bough_cell(a, code, channel)
                return cv2.resize(a, (1024, 1024), interpolation=cv2.INTER_AREA)
            if i in (3, 5, 6):
                rgb, alpha, gradients, rough = needle_fan(scan, i != 5, i == 3)
            else:
                rgb, alpha = scan("Albedo"), scan("Opacity")[:, :, 0]
                gradients, rough = scan("Normal"), scan("Roughness")[:, :, 0]
            rgb = rgb.astype(float) * tint
            alpha = np.minimum(255, alpha.astype(float) * 1.34).astype("u1")
            alpha[[0, -1]] = 0
            alpha[:, [0, -1]] = 0
            color[tile][:, :, :3] = np.clip(rgb, 0, 255)
            color[tile][:, :, 3] = alpha
            normal[tile][:, :, :3] = gradients
            # BGR file layout -> AO, roughness, transmission, tint in the shader.
            mask = np.clip((rgb[:, :, 1] - .8*rgb[:, :, 2]) * 9, 0, 255)
            surface[tile] = (0, 0, 220, 0)
            surface[tile][:, :, 0] = mask * .82
            # Keep evergreen needles green through copper birch ecotopes.
            surface[tile][:, :, 3] = mask * (.19 if i in (3, 5, 6) else .91)
            if i == 3:
                surface[tile][:, :, 0] = 92
                surface[tile][:, :, 2] = 240
        normal[tile][:, :, 3] = 255
        surface[tile][:, :, 1] = rough
    root_bark((color, normal, surface), root, groom=True)
    for label, pixels in (("Sprays", color), ("SpraysNormal", normal), ("SpraysSurface", surface)):
        if not cv2.imwrite(str(folder / (label + ".png")), pixels, [cv2.IMWRITE_PNG_COMPRESSION, 2]):
            raise OSError("Cannot write canopy atlas")
    return color[:, :, 3]


def unit(v):
    return v / np.maximum(1.e-9, np.linalg.norm(v, axis=-1, keepdims=True))


def root_scan(path):
    vertices, texcoords, faces, corners = [], [], [], []
    for line in path.read_text().splitlines():
        if line.startswith("v "):
            vertices.append([float(c) for c in line.split()[1:4]])
        elif line.startswith("vt "):
            u, v = map(float, line.split()[1:3])
            texcoords.append((u, 1.-v))
        elif line.startswith("f "):
            keys = [token.split("/") for token in line.split()[1:]]
            if len(keys) != 3 or any(len(key) < 2 or not key[1] for key in keys):
                raise ValueError(f"Expected triangles with root scan UVs in {path}")
            faces.append([int(key[0])-1 for key in keys])
            corners.append([int(key[1])-1 for key in keys])
    # The source pivot is below the bole. Convert centimetres to units
    # of breast-height radius, keeping the offset of the spreading roots.
    v = (np.asarray(vertices)+[2., -2., -4.])/11.6
    f = np.asarray(faces)
    radial = np.linalg.norm(v[:, ::2], axis=1)
    keep = (v[f, 1].min(axis=1) < 4.45) & (radial[f].min(axis=1) < 3.35)
    f = f[keep]
    uv = np.asarray(texcoords)[np.asarray(corners)[keep]]
    # Keep the trunk junction high but bed the moss in the soil. Raising
    # the whole scan to meet the bole exposes its ground as a pedestal.
    v[:, 1] += 1.78 - 1.78*np.maximum(0., radial-1.76)
    apron = np.clip((radial-1.04)/.96, 0., 1.)
    v[:, 1] -= .94*apron**2*(3.-2.*apron)
    # Pin only the open margins of the scanned ground below the bed.
    # Dropping the whole ring would also bury the raised moss and knots.
    pairs = np.sort(np.stack((f, np.roll(f, 1, axis=1)), axis=2).reshape(-1, 2), axis=1)
    edges, counts = np.unique(pairs, axis=0, return_counts=True)
    margin = np.unique(edges[counts == 1])
    skirt = margin[(radial[margin] > 1.48) & (v[margin, 1] < 1.3)]
    v[skirt, 1] = np.minimum(v[skirt, 1], -1.35*radial[skirt])
    v[:, 1] = np.maximum(-4.4, v[:, 1])
    top = np.clip((v[:, 1]-3.4)/2.3, 0., 1.)
    flare = 1.12 + .14*np.clip(1.-v[:, 1]/2.8, 0., 1.)
    v[:, ::2] *= (flare*(1.-top)+.58*top)[:, None]
    n = np.zeros_like(v)
    a, b, c = v[f].transpose(1, 0, 2)
    for corner in f.T:
        np.add.at(n, corner, np.cross(b-a, c-a))
    axial = unit(v * [1., 0., 1.])
    w = np.clip((v[:, 1:2]-2.7)/1.45, 0., 1.)
    n = unit(unit(n)*(1.-w) + axial*w)
    # Split the UV seam after averaging normals across shared positions.
    return (v[f].reshape(-1, 3), n[f].reshape(-1, 3), uv.reshape(-1, 2),
            np.arange(f.size))



@lru_cache(maxsize=8)
def snow_faces(rings, sides):
    j = np.arange(sides)
    k = (j+1) % sides
    faces = [np.column_stack((j*0, k+1, j+1))]
    for i in range(rings-1):
        a = 1+i*sides+j
        b = 1+i*sides+k
        faces.extend((np.column_stack((a,b,a+sides)), np.column_stack((a+sides,b,b+sides))))
    last = 1+sides*(rings-1)
    faces.append(np.column_stack((last+j,last+k,j*0+last+sides)))
    return np.vstack(faces)


class Tree:
    def __init__(self, species, reduced, scan, roundness=1., fitter=None):
        self.fitter = fitter
        if not 0. <= roundness <= 1.:
            raise ValueError("Canopy roundness must be in [0,1]")
        self.roundness = roundness
        self.parts = []
        self.foliage = []
        self.reduced = reduced
        self.kind, self.height, self.width, self.live, self.radius = FORMS[species]
        self.scan = scan
        self.rng = np.random.default_rng(108065 + 173*species)

    def emit(self, p, n, uv, indices, tile, weight, *, flip=False):
        # Scan seams must sample the texels they were unwrapped onto.
        local = np.clip(uv, .0005, .9995) if tile == 4 else .006 + uv*.988
        st = ((tile % 4, tile // 4) + local) / (4, 2)
        rgb = np.ones((len(p), 4))
        rgb[:, 0] = np.sqrt(np.clip(p[:, 1]/48., 0., 1.))
        rgb[:, 1] = weight
        if self.fitter and tile not in (0, 4):
            # At the smaller tier most blades cover only a few pixels.
            # Prefer cuts which move an edge without splitting triangles.
            card, indices = self.fitter.fit(np.hstack((p, n, st, rgb)), 2 if self.reduced and tile != 3 else 3,
                                            flip=flip, triangle_cost=.18 if self.reduced else .026)
            p, n, st, rgb = np.split(card, [3, 6, 8], axis=1)
        elif flip:
            indices = np.asarray(indices).reshape(-1,3)[:,::-1]
        # Half opacity here is a metadata tag for the live snow carrier.
        # The atlas remains the only source of needle coverage.
        if tile in (3, 5, 6):
            rgb[:, 2:] = np.array([17., 128.])/255.
        if tile not in (0, 4):
            self.foliage.append(len(self.parts))
        self.parts.append((p, n, st, rgb, np.asarray(indices).ravel()))

    def limb(self, spine, radii, sides, bark=False, *, broken=False):
        spine = np.asarray(spine)
        axis = unit(np.gradient(spine, axis=0))
        guide = np.array([1., 0., 0.]) if bark else UP
        x = unit(np.cross(axis, guide))
        z = np.cross(axis, x)
        t = np.linspace(0, 2*math.pi, sides+1)
        n = x[:, None, :]*np.cos(t)[None, :, None] + z[:, None, :]*np.sin(t)[None, :, None]
        p = spine[:, None, :] + n * np.asarray(radii)[:, None, None]
        # Cut bark into wraps along the bole to keep a useful texel scale.
        v = np.r_[0., np.cumsum(np.linalg.norm(np.diff(spine, axis=0), axis=1))]
        # Derive the frame once for the full spine. Both copies of a
        # texture seam must have identical ring positions and normals.
        stride = 2 if bark else len(spine)-1
        if not bark:
            # A trunk wrap stretched over a four-metre limb filters to
            # stripes. Repeat along existing rings and use only as much of
            # the bark as the circumference needs. Keep the growth RNG
            # independent of these UV choices.
            wraps = max(1, round(v[-1]/2.1))
            stride = max(1, round(stride/wraps))
            seed = spine[0] @ [.271, .379, -.623]
        for start in range(0, len(spine)-1, stride):
            span = slice(start, start+stride+1)
            level = v[span]-v[start]
            length = level[-1]
            level /= max(.001, length)
            if bark and start == 0:
                level = np.clip(spine[span, 1]/(self.radius*ROOT_HEIGHT), 0., 1.)
            uv = np.stack(np.meshgrid(t/(2*math.pi), 1-level), axis=-1)
            base = np.arange((len(level)-1)*(sides+1)).reshape(-1, sides+1)[:, :-1]
            f = base[..., None]+[0, 1, sides+1, 1, sides+2, sides+1]
            birch = self.kind == "birch" and not (bark and start == 0)
            if not bark:
                # The source scan is square. The atlas holds a half-width
                # copy per pigment, with a transition at the birch base.
                wrap = max(2.1, length)
                width = np.clip(2*math.pi*np.asarray(radii[span])/wrap, .04, 1.)
                centre = width.max()*.5 + (1.-width.max())*(seed % 1.)
                uv[..., 0] = centre + (uv[..., 0]-.5)*width[:, None]
                height = length/wrap
                uv[..., 1] = uv[..., 1]*height + (1.-height)*((seed*.73+start*.37) % 1.)
            if birch and not (bark and start == stride):
                uv[..., 1] *= .76
            uv[..., 0] = .49*uv[..., 0] + (.51 if birch else 0.)
            self.emit(p[span].reshape(-1, 3), n[span].reshape(-1, 3),
                      uv.reshape(-1, 2), f, 0, 0.)

        if broken:
            # Close the snapped branch using the terminal ring. Keep its
            # end normal separate from the smooth bark around the edge.
            uv = [.245, .38]+.083*np.column_stack((np.cos(t[:-1]), np.sin(t[:-1])))
            j = np.arange(1, sides-1)
            faces = np.column_stack((np.zeros_like(j), j, j+1))
            self.emit(p[-1, :-1], np.tile(axis[-1], (sides, 1)), uv, faces, 0, 0.)

    def spray(self, root, direction, size, tile, roll, bough):
        axis = unit(direction)
        side = unit(np.cross(UP, axis))
        side = math.cos(roll)*side + math.sin(roll)*np.cross(axis, side)
        face = np.cross(axis, side)
        attach, base = BOUGHS[tile-1-(tile//4)][1]
        # Undo emit()'s texture gutter when locating the root in geometry.
        attach, base = (attach-.006)/.988, (base-.006)/.988
        # Curl the two sides of each leafy spray around its midrib up close.
        if self.reduced:
            uv = np.array([[0., 1], [1., 1], [0., 0], [1., 0]])
            faces = [0, 1, 2, 1, 3, 2]
        else:
            uv = np.array([[0., 1], [.5, 1], [1, 1], [0., 0], [.5, 0], [1., 0]])
            faces = [0, 1, 3, 1, 4, 3, 1, 2, 4, 2, 5, 4]
        a, b = (uv[:, 0]-attach)[:, None], (1.-uv[:, 1])[:, None]
        bend = (uv[:, :1]-.5)**2
        # Along the two linear halves of the folded card the interpolated
        # sag at the attachment is .5*abs(attach-.5). Anchor the actual
        # bark junction there, including the transparent border below it.
        width = .64 if tile == 6 else .69 if tile == 7 else 1.
        length = base - uv[:, 1:]
        flat = root + size*(side*a*width + (axis-.11*UP)*length)
        folded = flat + size*face*.4*width*(bend - .5*abs(attach-.5))
        # Sphere normals at two scales. The broad ellipsoid carries the
        # terminator across the whole canopy. Round each individual bough
        # around its fork to keep readable clumps on that larger shape.
        # Neither field depends on the plane of the cutout or its winding.
        # Evaluate both tiers on the same curved reference so dropping
        # the central fold cannot change the lighting at the corners.
        crown = unit((folded-self.crown_center) / self.crown_radii**2)
        tuft = unit((folded-bough)*[1., 1.28 if self.needle else 1., 1.])
        sprig = unit(axis*.66 + UP*.58 + side*a*1.35 + (b-.5)*UP + .16*face)
        n = unit(sprig + self.roundness*(.59*(crown-sprig) + .30*(tuft-sprig)))
        if self.needle:
            # Give each horizontal shelf of needles a distinct terminator.
            # Both drawing tiers keep an outward-facing crown normal.
            tuft = unit(tuft * [1., 1.94, 1.])
            n = unit(n + (.40*self.roundness)*(tuft-n))
            close = unit(folded-self.crown_center)
            far = unit(flat-self.crown_center)
            margin = np.minimum(np.sum(n*close, axis=1, keepdims=True),
                                np.sum(n*far, axis=1, keepdims=True))
            n = unit(n + unit(close+far)*np.maximum(.17-margin, 0.)*self.roundness)
        self.emit(flat if self.reduced else folded, n, uv, faces, tile, .23+.74*b[:, 0])

    def needle_bed(self, spine, length, width, phase):
        # A mature bough can be five metres long. Distribute short fans
        # along it instead of stretching a single cutout from base to tip.
        # Keep identical anchors and coverage on both sides of the LOD swap.
        count = max(1, math.ceil(.90*length / 1.18))
        step = .90/count
        for index in range(count):
            start = .21 + index*step
            stop = min(1.11, start + step*1.23)
            self.needle_segment(spine, width, phase, start, stop, index)

    def needle_segment(self, spine, width, phase, start, stop, index):
        rows = 3 if self.reduced else 4
        along = np.linspace(start, stop, rows)
        u = np.linspace(-1., 1., 3)[None, :, None]
        v = np.linspace(0., 1., rows)[:, None, None]
        roll = .25*math.sin(phase+index*2.4)
        progress = (along[:, None, None]-.21)/.90
        skirt = min(.78, width)*(.58+.29*np.sin(progress*math.pi)+.10*np.sin(phase+progress*5))
        centres = spine(along[:, None])
        axes = unit(np.gradient(centres, axis=0))
        side = unit(np.cross(axes, UP))[:, None, :]
        core = centres[:, None]
        seam = roll*u + .065*np.sin(v*4+phase) - .085*v**2
        uv = np.concatenate(np.broadcast_arrays(u*.5+.5, 1.-v), axis=-1)
        ids = np.arange(rows*3).reshape(-1, 3)[:-1, :-1].ravel()
        faces = (ids[:, None]+[0, 1, 3, 1, 4, 3]).reshape(-1,3)
        for upper in (True, False):
            # Keep the central mat below the rounded load even where
            # the branch turns down. A tall smooth ridge here pierces
            # the upper crust in wedges between the individual shoots.
            arch = (.19 if upper else -.22)*(1.-u**2)
            pos = core + skirt*(u*side + (arch+seam)*UP)
            normal = unit(((1.-.91*np.abs(u))*UP - side*roll)*(1. if upper else -1.) +
                          u*side*1.3 + np.zeros_like(core))
            self.emit(pos.reshape(-1,3), normal.reshape(-1,3), uv.reshape(-1,2), faces, 3,
                      np.broadcast_to(.11+.42*progress, uv[:,:,:1].shape).ravel(), flip=not upper)

    def snow_solid(self, pos, face, pivot, flex, retention):
        a,b,c = pos[face].transpose(1,0,2)
        n = np.zeros_like(pos)
        fn = unit(np.cross(b-a,c-a))
        for col in face.T:
            np.add.at(n, col, fn)
        # One shared anchor and exposure for the entire solid. In
        # particular, a pole and its neighbouring rings must move together.
        if abs(pivot[0]) >= 8. or not 0. <= pivot[1] < 48.:
            raise ValueError("Snow anchor outside the crown vertex format")
        st = np.tile([pivot[0]-16., pivot[2]], (len(pos),1))
        color = np.tile([math.sqrt(pivot[1]/48.), flex, retention, 0.], (len(pos),1))
        self.parts.append((pos, unit(n), st, color, face.ravel()))

    def root_drift(self, phase):
        # A low tongue of snow on the sheltered side of the tree. Sweep
        # broad folds between the root flares, exposing bark on the other
        # side. Both tiers share the same profile and attachment.
        sides = 12 if self.reduced else 24
        a = np.arange(sides)*(2.*math.pi/sides)
        r = self.radius
        scale = .42+1.65*r
        lee = np.cos(a+phase+.28*np.sin(2*a+.55*phase))
        folds = .68*np.cos(3*a+phase)+.32*np.sin(5*a-.7*phase)
        wing = .64*np.sin(2*a-.82*phase)+.36*np.cos(4*a+phase)
        core = 1.04*r
        span = scale*(.975+.36*lee+.135*wing+.078*folds)
        crest = scale*(.23+.082*lee+.073*folds)
        tail = span*(.014+.007*lee+.006*wing)
        shoulder = span*(.071+.029*lee+.029*folds)+tail
        # Cross terrain gradually before the perimeter. The closing fan
        # stays under the bed even at the thinnest part of the bank.
        profile = [(0., crest+.02*scale), (.17, .87*crest), (.365, shoulder),
                   (.60, tail), (.80, -.013*span), (1., np.full(sides, -.13*scale)),
                   (.70, np.full(sides, -.31*scale))]
        pos = [[0., .16*scale, 0.]]
        for t, y in profile:
            radius = core + t*span
            pos.append(np.column_stack((radius*np.cos(a), y, radius*np.sin(a))))
        pos.append([0., -.35*scale, 0.])
        pos = np.vstack(pos)
        self.snow_solid(pos, snow_faces(len(profile), sides), np.zeros(3), 0., .9)
        # Blend the bank normal into the local snowpack. Contact
        # draping transforms UP into the sampled terrain normal.
        n = self.parts[-1][1]
        rim = (pos[:, 1] > -.04*scale) & (pos[:, 1] < .08*scale)
        t = np.maximum(0., pos[rim, 1:2]/(.08*scale))
        n[rim] = unit(UP + (n[rim]-UP)*t*t*(3.-2.*t))

    def snow_load(self, spine, length, width, phase):
        # Shape the main load along the bowed spine, then hang smaller
        # cushions across the edge. Samples are analytic in both tiers.
        # Nothing here advances the seed shared by the summer LODs.
        roll = .25*math.sin(phase)
        lean = .5+.5*math.sin(phase*5.41)
        if lean < .032:
            return

        def pillow(start, end, size, lateral, twist, seed, tip):
            if self.reduced:
                rings, sides = (1, 5) if tip else (3, 5)
                # The inscribed pentagon loses mass at the tier change.
                # Recover the profile without moving poles or anchors.
                size *= 1.22 if tip else 1.10
            elif length < 1.25:
                rings, sides = (2, 5) if tip else (4, 7)
            else:
                rings, sides = (3, 6) if tip else (7, 8)
            # Poles are single vertices. The rings in between close under
            # the needles, including where the viewer can see under a lip.
            t = np.linspace(0., math.pi, rings+2)
            v = (.5-.5*np.cos(t))[:, None]
            h = start+(end-start)*v
            centres = spine(h)
            across = unit(np.cross(centres[-1]-centres[0], UP))
            bend = .066*np.sin(seed+5.*v)
            x = lateral + twist*v + bend
            shelf = .355+.061*np.cos(phase+v*5.) + roll*x
            if tip:
                # The smaller shelves are thickest at the fork. A heavy
                # tongue of snow hangs over a tassel of exposed needles.
                # Loaded shoulders droop unevenly. A narrow, exposed
                # fork often holds a short tuft close to the branch.
                shelf += .064 - (.24+.125*math.sin(4.31*seed)) * v**2
            else:
                shelf -= .16*v**3
            centres += width*(across*x + UP*shelf)
            arm = centres[-1]-centres[0]
            side = unit(np.cross(arm, UP))
            a = (np.arange(sides)*2*math.pi/sides)[None, :]
            u = v[1:-1]
            wave = np.sin(u*math.pi*5.+seed)
            span = np.sin(t[1:-1, None])**(.72 if tip else .64)
            waist = np.exp(-((u-.56-.15*math.sin(seed*13.))/.153)**2)
            crest = 1. + .167*wave + .115*np.cos(seed+3*a+u*5.)
            crest *= 1.-waist*(.094+.147*lean)*(1.+.47*np.sin(a+seed))
            # Shift the ridgeline to one side. A concave notch between
            # two deposits breaks the long smooth edge in silhouette.
            spread = crest*np.sin(a)*span
            # A broken, bowed ridge. Soften the angular transition into
            # the lower return and leave unequal lobes at the sides.
            lift = ((.75 if tip else .58)*np.cos(a)-.16*spread**2)*span
            lift += spread*(roll+.072*wave) - .11*np.cos(a*2+u*6.+phase)*span
            lift += .153*span*np.cos(u*11.3+seed*3.+a)
            lift -= .133*waist*span*np.maximum(0.,np.cos(a))
            shape = spread[...,None]*side + lift[...,None]*UP
            skin = centres[1:-1, None, :]+size*shape
            pos = np.vstack((centres[0], skin.reshape(-1,3), centres[-1]))
            face = snow_faces(rings, sides)
            s = (start+end)*.5
            pivot = spine(s) + width*(across*lateral + .16*UP)
            self.snow_solid(pos, face, pivot, .11+.42*(s-.21)/.9, .5+.47*math.sin(seed*17.))

        start = .13+.17*lean
        end = .975+.144*math.sin(phase*3.)
        pillow(start, end, width*(.461+.19*lean), -.054, .095, phase, False)
        count = (4 if length > 2.45 else 3) if length > 1.2 else 1
        for i in range(count):
            sign = 1 if i % 2 == 0 else -1
            q = math.sin(phase*2.7+i*19.72)
            at = (.42+.41*i/max(1,count-1))+.068*q
            fill = math.cos(phase*4.2+i*7.9)
            girth = .312+.13*fill
            # Let the main load show between forks. Slide some round,
            # heavy shelves inboard and expose a dark tip beyond them.
            end = min(1.035,at+.152+.104*q)
            pillow(at-.152-.036*fill, end, width*girth, sign*(.197-.107*q),
                   sign*(.516+.119*q+.154*fill), phase+1.57*(i+1), True)

    def grow(self):
        rand = self.rng.uniform
        h, radius = self.height, self.radius
        conifer = self.kind in ("fir", "pine")
        phase = rand(0., 6.28)
        def radial(a):
            return np.array([math.cos(a), 0., math.sin(a)])
        def centre(t):
            lean = .012 if conifer else .046
            above = max(0., t-ROOT_HEIGHT*radius/h)
            return UP*(h*t) + radial(phase)*above*h*lean + radial(phase+t*8)*min(1., above*5.)*radius*.5
        self.needle = conifer
        span = 1.-self.live
        self.crown_center = centre(self.live+span*(.32 if conifer else .46))
        self.crown_radii = np.array([self.width, .54*h*span, self.width])
        def taper(t):
            return radius*max(.015, (1.-t)**.77)*(1.+.38*math.exp(-t*t*190.))
        # A continuous core overlaps the trunk scan and goes below the terrain.
        t = np.r_[-1.42/h, 0, np.linspace(ROOT_HEIGHT*radius/h, .996, 13)]
        core = [taper(s) for s in t]
        if not self.reduced and len(self.scan[0]):
            p, n, uv, indices = self.scan
            self.emit(p*radius, n, uv, indices, 4, 0.)
            # The scan contains the complete root flare and buried edge.
            # Extra radial branches here protrude through the moss.
            # Keep the continuous core inside the scan until both meet
            # above the moss. The distant core keeps the full silhouette.
            core = [r*(.58+.42*np.clip((s*h/radius-2.6)/2., 0., 1.))
                    for s, r in zip(t, core)]
        self.limb([centre(s) for s in t], core, 7 if self.reduced else 21, True)
        if conifer:
            from island_pine_litter import add_litter
            self.root_drift(phase)
            add_litter(self, phase)
        # Adjacent years of growth form incomplete whorls. Avoid perfectly
        # horizontal rings while leaving glimpses through to the trunk.
        branches = int((4.15 if conifer else 2.45)*h + 9)
        years = max(6, round(h*span/(1.59 if self.kind == "pine" else 1.36)))
        for k in range(branches):
            fraction = (k+rand(.05,.94))/branches
            if conifer:
                year = int(fraction*years)
                fraction = (year + .17 + .64*(fraction*years-year)
                            + .14*math.sin(2.42*year+phase))/years
            t = self.live + (.97-self.live)*fraction
            layer = (t-self.live) / (1-self.live)
            angle = phase + 2.39996*k + rand(-.40, .40)
            ray = radial(angle)
            length = self.width * rand(.73, 1.16)
            if conifer:
                # Keep the middle of the spire full, especially on the young
                # fir where a narrow upper third exposes bare trunk at a distance.
                length *= (1.075-1.00*layer)**.91
                length *= .95 + .19*math.cos(3*angle-phase) + .15*math.sin(5.2*year)
                # Heavy older limbs bend downwards and their tips recover.
                # A partially broken bough stays on the lee side below it.
                exposure = .5+.5*math.sin(angle-phase+.81*year)
                hang = (.33+.36*exposure)*(1.-.75*layer)
                climb = .19*layer - hang + rand(-.15, .12)
                if layer < .75 and math.sin(phase+9.04*k) > .84:
                    length *= .44
                climb = max(climb, -.82*(h*t)/max(length, .01))
            else:
                # Older limbs carry the widest sprays. Let them extend
                # sideways before lifting their tips. A steep uniform
                # climb crowds the longest limbs into a flat roof.
                birch = self.kind == "birch"
                shoulder = math.sin(math.pi*(.23+.77*layer))**(.86 if birch else .66)
                length *= (.12+.92*shoulder)*(.98+.09*math.cos(3*angle-phase))
                climb = rand(-.08 if birch else .04, .39) + .49*layer
            start = centre(t)
            end = start + length*(ray + UP*climb)
            if conifer:
                end[1] = min(h*.972, end[1])
            else:
                # Reserve headroom for forks without clipping whole
                # whorls to the same height near the leader.
                end[1] = start[1] + min(length*climb, .56*(h-start[1]))
            kink = radial(angle+math.pi*.5)*length*rand(-.16, .16)
            sag = kink - UP*(length*(.095 if conifer else .078))
            def limb_at(u):
                return start + u*(end-start) + (4.*u*(1.-u))*sag
            r = min(.67*taper(t), radius*(.15 if conifer else .32)) * rand(.72, 1.19)
            u = np.array([0., .14, .36, .58, .81, 1.])
            spine = limb_at(u[:, None])
            if not self.reduced or not conifer or k % 2 == 0:
                # A swollen collar tapers into the bowed limb. Both tiers
                # sample the same curve as the fork origins below.
                rings = np.array([0., .5, 1.]) if self.reduced else u
                girth = r*(.08 + .92*(1.-rings)**.83 + .32*np.exp(-rings*rings*127.))
                self.limb(limb_at(rings[:, None]) if self.reduced else spine,
                          girth, 3 if self.reduced else 5)
            if conifer and layer < .931 and length > .324:
                width = min(1.05, length*.235)*(.95+.14*math.sin(phase+4.41*k))
                self.needle_bed(limb_at, length, width, k*1.64+phase)
                self.snow_load(limb_at, length, width, k*1.64+phase)
            # Secondary forks use the same positions and rolls for both meshes.
            forks = (5 if length > .58 else 4) if conifer else 12
            for j in range(forks):
                s = (j+rand(.1, .9))/forks
                # The rendered limb is piecewise linear. Near its tapered
                # end even a small gap to the analytic curve is visible.
                i = np.searchsorted(u, s)
                b = spine[i-1]+(spine[i]-spine[i-1])*((s-u[i-1])/(u[i]-u[i-1]))
                spread = (1 if j % 2 else -1)*rand(.36, 1.57)
                out = radial(angle+spread)
                if conifer:
                    pitch = rand(-.32, .21) - .24*hang
                else:
                    pitch = rand(-.39 if birch else -.14, .91) + .35*layer
                direction = unit(out + UP*pitch)
                size = min(1.95, self.width*(.285 if conifer else .32))*rand(.71, 1.36)
                size *= .68+.32*math.sin(math.pi*layer)
                if conifer:
                    size *= (.84+.13*math.cos(angle*2.7+phase))*min(1.05, .69+.44*length)
                else:
                    size *= 1.09-.38*layer**3
                if self.kind == "fir":
                    size *= 1.31 - layer*.48
                elif self.kind == "pine":
                    size *= 1.29 - layer*.48
                stem = direction*size*rand(.24,.57)
                fork = b+.27*stem
                tip = b+.72*stem
                curved = j % 3 == 0
                if curved:
                    fork -= .027*size*UP
                if not self.reduced:
                    # The outside sprays share the fork, the middle spray
                    # terminates the twig. No bare points past the leaves.
                    girth = r*(.43-.23*s)
                    if curved:
                        self.limb([b, fork, tip],
                                  [girth, girth*.58, girth*.15], 3)
                    else:
                        self.limb([b, tip], [girth, girth*.15], 3)
                for l in range(3):
                    a = angle+spread + (l-1)*rand(.38, 1.18)
                    if conifer:
                        pitch = rand(-.57, .34) + .19*layer + .23*s - .35*hang
                    else:
                        pitch = rand(-.63 if birch else -.21, 1.17) + .52*layer
                    aim = radial(a) + UP*pitch
                    roll = rand(-1.32, 1.32) if not conifer else rand(-.66,.66)
                    if conifer:
                        tile = 6 if (k+j+l) % 4 < (3 if self.kind == "fir" else 1) else 5
                    elif self.kind == "oak":
                        tile = 1 if l != 0 else 2
                    else:
                        tile = 2 if l != 1 else 7
                    # Keep lower boughs connected even after reducing twig geometry.
                    origin = tip if l == 1 else fork
                    scale = size*rand(.78,1.19)
                    if tile == 7:
                        scale = min(.81, scale)
                    elif conifer:
                        # Keep the physical needle scale bounded even on the
                        # largest pine. Retain the full reach of its branches.
                        scale = min(1.34, scale * (1.12 if tile == 6 else 1.))
                    self.spray(origin, aim, scale, tile, roll, b+.25*stem)
        # Leader sprigs and the broken, bare limbs below living foliage.
        for k in range(15):
            direction = radial(k*2.4) + UP*rand(1.13 if conifer else .42, 2.6)
            self.spray(centre(rand(.92,.983)), direction, min(1.22, .074*h) if conifer else .075*h,
                       6 if conifer else 1, k*.82, centre(.94))
        if not self.reduced:
            # Sparse broken stubs below the live crown. Avoid regularly
            # spaced spikes around the eye-height part of the bole.
            count = max(2, round(self.live*h*.82))
            for k in range(count):
                t = self.live*(.49+.50*(k+rand(.1, .95))/count)
                start = centre(t)
                a = phase+k*2.37+rand(-.4,.4)
                extent = rand(1.11, 1.58) if k % 4 != 3 else rand(1.88, 2.67)
                offset = (radial(a)+UP*rand(-.08,.54))*taper(t)*extent
                shaft = start+offset*.72
                end = start+offset+UP*radius*rand(-.16,.19)
                self.limb([start, shaft, end], radius*np.array([.27,.15,.082]), 5, broken=True)
        return self

    def crown_mesh(self):
        parts = [self.parts[i] for i in self.foliage]
        p, _, uv, _, faces = zip(*parts)
        offsets = np.cumsum([0]+[len(q) for q in p[:-1]])
        f = np.concatenate([a+i for a, i in zip(faces, offsets)])
        return np.vstack(p), f.reshape(-1, 3), np.vstack(uv)

    def shade_crown(self, surface, blend):
        # Keep fitted card seams, snow tags, wind weights and draw order intact.
        p, n = zip(*(self.parts[i][:2] for i in self.foliage))
        shaded = surface.transfer(np.vstack(p), np.vstack(n), blend)
        start = 0
        for i in self.foliage:
            pos, _, uv, rgba, faces = self.parts[i]
            self.parts[i] = (pos, shaded[start:start+len(pos)], uv, rgba, faces)
            start += len(pos)

    def append(self, model, name, material):
        p, n, uv, rgba, f = zip(*self.parts)
        base = np.cumsum([0]+[len(q) for q in p[:-1]])
        indices = np.concatenate([a+i for a, i in zip(f, base)])
        print(f"{name} {len(indices)//3:,} triangles")
        model.mesh(name, material, np.vstack(p), np.vstack(n), np.vstack(uv),
                   indices, colors=np.vstack(rgba))


def emit(folder, library, *, roundness=1., iso_blend=0., iso_folder=None, crown_file=None):
    folder.mkdir(exist_ok=True, parents=True)
    scan = root_scan(library / "boughs/root.obj")
    alpha = atlas(library, folder, scan)
    model = Model(folder / "Trees.gltf", canopy=False)
    material = model.plant_material("Sprays")
    references, fields = {}, {}
    for reduced in (False, True):
        fitter = CardFitter(alpha)
        for i, form in enumerate(FORMS):
            label = f"{form[0]}_{i}" + ("_reduced" if reduced else "")
            tree = Tree(i, reduced, scan, roundness, fitter).grow()
            if iso_blend or iso_folder is not None or crown_file is not None:
                from isosurface import bake
                from touriso import export
                if not reduced:
                    p, f, uv = tree.crown_mesh()
                    field = bake(p, f, resolution=24, uv=uv, alpha=alpha)
                    if crown_file is not None:
                        fields[canopy_mesh_uri(i)] = field
                    references[i] = (export(field, iso_folder / label) if iso_folder is not None
                                     else field.surface())
                if iso_blend:
                    tree.shade_crown(references[i], iso_blend)
            tree.append(model, label, material)
        fitter.report("Reduced canopy" if reduced else "Canopy")
    model.save()
    if crown_file is not None:
        from isosurface import write_crowns
        write_crowns(crown_file, fields)


def import_trees(folder, tools, resolution=96):
    from vegetation_textures import cook_cutouts
    cook_cutouts(folder / "Trees.gltf", tools, {"Sprays": "4x2"})
    subprocess.run([tools / "Import", folder / "Trees.gltf", "--lods", "on",
                    "--meshlets", "on", "--raster-impostor", "octahedral",
                    "--raster-impostor-count", str(len(FORMS)),
                    "--raster-impostor-res", str(resolution)], cwd=tools, check=True)


# Ecotope row, crown tint (copper to frost), then one relative weight
# per prototype in FORMS order. Keep tall pines sparse on exposed ridges.
STANDS = (
    (3, 116, (6, 5, 4, 2, 1, 1, 2, 4)),  # Coastal lime
    (4,  76, (7, 3, 7, 3, 2, 1, 2, 3)),  # Copper foothills
    (5, 160, (0, 1, 0, 6, 7, 5, 4, 1)),  # Cedar belt
    (6, 202, (0, 0, 0, 4, 2, 1, 7, 0)),  # Frost pine
)


def canopy_mesh_uri(i, suffix=""):
    return f"models/Trees/Trees{suffix}.geometry#mesh.{i}/prim.0"


def canopy_rules():
    def mesh(i, suffix=""):
        return f'"{canopy_mesh_uri(i, suffix)}"'
    palette = "".join(f'canopy {mesh(i)} {mesh(i+len(FORMS))} {mesh(i, "_Octahedral")}\n'
                      for i in range(len(FORMS)))
    return palette + "".join(f"canopyMix {row} {tint} " + " ".join(map(str, weights)) + "\n"
                             for row, tint, weights in STANDS)


OCTAHEDRAL_SOURCE = ('source -n 0 -p "models/Trees/Trees_Octahedral.geometry" '
                     '-name "TreeOctahedra" -resident -t 0 -5000 0 0 0 0;')


if __name__ == "__main__":
    import argparse
    parser = argparse.ArgumentParser(description="Prepare local scans for --scanned-trees")
    parser.add_argument("--source", type=Path, required=True, help="Local bough atlas ZIP directory")
    parser.add_argument("--scans", type=Path, required=True, help="Extracted root and grass scans")
    parser.add_argument("--library", type=Path, required=True, help="Destination island library")
    parser.add_argument("--meadow", action="store_true", help="Stage the optional moorland ground cover")
    args = parser.parse_args()
    stage_boughs(args.source, args.scans, args.library)
    if args.meadow:
        from island_wayside import meadow_sprays
        meadow_sprays(args.scans, args.library)
