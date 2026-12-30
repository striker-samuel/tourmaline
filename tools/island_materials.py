"""Cook a 40 km ecotope overview and the five material layers of an alpine set."""
import json
from pathlib import Path
import shutil

import cv2
import numpy as np

from nvforest_scene import mip_chain, read, write


# Order follows TerrainGroundMaterial. Source textures are tileable, with
# normal + displacement for relief and linear roughness + cavity for PBR.
LAYERS = (
    ("rocky_terrain_02", (1.10, 1.16, 1.12)),
    ("sand_03", (1.65, 1.61, 1.56)),
    ("leaves_forest_ground", (.87, .92, .87)),
    ("lichen_rock", (1., 1., 1.05)),
    ("snow_02", (1.32, 1.37, 1.4)),
)

# Metres per complete repeat and parallax depth. Keep the finite differences
# in the same units as AlpinePeriod and AlpineDepth in terrain_grain.hlsli.
TURF_PERIOD, TURF_DEPTH = 2., .036
LEAF_PERIOD, LEAF_DEPTH = 1.26, .024675


def valley_visibility(h, pitch):
    """Approximate sky access from eight horizon samples at four scales."""
    radius = 32
    hh = np.pad(h, radius, mode="edge")
    occlusion = np.zeros_like(h, dtype="f")
    for dz, dx in ((1, 0), (0, 1), (-1, 0), (0, -1), (1, 1), (-1, 1), (-1, -1), (1, -1)):
        horizon = np.zeros_like(occlusion)
        step = pitch * np.hypot(dx, dz)
        for r in (1, 4, 12, radius):
            i, j = radius+dz*r, radius+dx*r
            rise = hh[i:i+h.shape[0], j:j+h.shape[1]] - h
            np.maximum(horizon, rise / float(r*step), out=horizon)
        occlusion += horizon / np.sqrt(1.+horizon*horizon)
    return np.clip(1.-occlusion/8., .38, 1.)


def overview(folder, height):
    # Filter the painted weights at world scale before mixing the materials.
    weights = np.empty((2048, 2048, 3), "f")
    for j in range(40):
        row = np.hstack([cv2.imread(str(folder / f"m_{i:02}_{j:02}.png")) for i in range(40)])
        a, b = round(2048*j/40), round(2048*(j+1)/40)
        weights[a:b] = cv2.resize(row, (2048, b-a), interpolation=cv2.INTER_AREA)/255.
    wet, trees, heath = cv2.split(weights)
    h = cv2.resize(height, (2048, 2048), interpolation=cv2.INTER_AREA)
    slope = np.hypot(*np.gradient(h, 40000/2048))
    def smooth(x):
        t = np.clip(x, 0, 1)
        return t*t*(3-2*t)
    rock = np.maximum(smooth((slope-.47)/.83), smooth((h-900)/540))
    meadow = np.maximum(0, 1 - wet - heath)
    mean = (meadow[..., None]*[96, 103, 55] + heath[..., None]*[188, 165, 133]
            + wet[..., None]*[60, 67, 45])
    stone = 1 - smooth((h - 900) / 1350)
    cliffs = np.array([70,68,71]) + stone[..., None]*[25,19,4]
    rgb = mean + (cliffs-mean)*rock[..., None]
    # The multiscale convexity term follows the drainage, without burning a
    # particular sun direction into the world albedo.
    large = h - cv2.GaussianBlur(h, (0, 0), 8)
    fine = h - cv2.GaussianBlur(h, (0, 0), 1.3)
    shading = np.clip(1 + .002*large + .012*fine, .68, 1.25)
    rgb *= (shading * (1-.18*trees))[..., None]
    ao = np.clip(1 + .0013*large + .007*fine, .64, 1) * (1-.26*trees)
    # Coastal escarpments read as dark mineral ribs with lighter sloping
    # turf. Keep the dune brush, tree line and alpine palette untouched.
    low = (1-smooth((h-640.)/360.)) * (1-smooth((heath-.11)/.34))
    exposed = low * smooth((slope-.16)/.56)
    stratum = np.clip(.55 + .013*large + .055*fine, 0., 1.)
    tint = np.array([.59, .64, .77]) + stratum[..., None]*[.24, .26, .21]
    rgb *= 1.+(tint-1.)*exposed[..., None]
    ao *= 1.-(1.-valley_visibility(h, 40000/2048))*low
    return np.dstack((rgb, ao*255)).clip(0,255).astype("u1")


def grass_clumps(opacity):
    """Split a two-tuft scan by rooted components, retaining overhanging stems."""
    h, w = opacity.shape
    mid = w // 2
    # Close subpixel gaps for labelling only. Use the original opacity
    # below so the temporary dilation never fattens the rendered blades.
    radius = round(min(h, w) / 2048)
    mask = cv2.dilate((opacity > 55).astype("u1"), np.ones((2*radius+1,)*2, "u1"))
    count, labels = cv2.connectedComponents(mask, connectivity=8)
    owner = np.zeros(count, "u1")
    for j in range(2):
        roots = labels[4*h//5:, j*mid:(j+1)*mid]
        owner[np.unique(roots)] |= 1 << j
    owner[0] = 0
    for j in range(2):
        # If both tufts touch, fall back to the authored dividing line
        # for that component. Leave unrelated airborne fragments out.
        keep = owner[labels] == (1 << j)
        half = slice(j * mid, (j+1) * mid)
        keep[:, half] |= owner[labels[:, half]] == 3
        columns = np.flatnonzero(keep.any(axis=0))
        left = min(half.start, int(columns[0])) if len(columns) else half.start
        right = max(half.stop, int(columns[-1])+1) if len(columns) else half.stop
        span = slice(left, right)
        yield span, opacity[:, span] * keep[:, span]


# Keep each plant cell at 512 pixels. A complete set extends the grass
# quadrant without lowering its density or changing the material bindings.
EXTRA_PLANTS = ("forest.png", "verge.png", "wetland.png")


def plant_grid(folder):
    present = [(folder / name).is_file() for name in EXTRA_PLANTS]
    if any(present) and not all(present):
        raise ValueError(f"Incomplete plant atlas in {folder}, expected {EXTRA_PLANTS}")
    return 4 if all(present) else 2


def plant_rgba(path, rows=2):
    sprite = cv2.imread(str(path), cv2.IMREAD_UNCHANGED)
    if sprite is None or sprite.shape != (rows*512, 1024, 4) or sprite.dtype != np.uint8:
        raise ValueError(f"Expected 1024 by {rows*512} RGBA grass atlas at {path}")
    rgba = cv2.cvtColor(sprite, cv2.COLOR_BGRA2RGBA).astype("f") / 255.
    # Average premultiplied linear colour. Match the fractional area above
    # the material's alpha cutoff each mip to retain the thinner stalks.
    a = rgba[:, :, 3:]
    rgba[:, :, :3] = rgba[:, :, :3] ** 2.2 * a
    return rgba


def gather_reed_roots(wetland):
    """Bend the satellite shoots towards the central tussock before mip filtering."""
    # The wetland cutouts combine shoots rooted at x = 0, -57 and +65.
    # Preserve the centre and the top two thirds of the 512 px cell.
    # Keep the central 32 px intact and cap travel at 25 px. Larger
    # shifts lose ground contact in the coverage-corrected 16 px mip.
    y, x = np.indices((174, 512), dtype="f")
    t = np.minimum(y/112., 1.)
    t *= t*(3.-2.*t)
    offset = x - 255.5
    lookup = x + t*np.sign(offset)*np.clip(np.abs(offset)-16., 0., 25.)
    for row in (0, 512):
        for col in (0, 512):
            base = wetland[row+338:row+512, col:col+512]
            # Leave full-width strips alone. Keep each gather inside its
            # own cell so no colour or coverage crosses an atlas boundary.
            if base[:, (0, -1), 3].any():
                continue
            base[:] = cv2.remap(base, lookup, y, cv2.INTER_LINEAR)


def meadow_sprites(sheet):
    """Pack four free-standing RGBA plants into root-aligned cutout cells.

    Source stems can extend well across the middle of the sheet. Use
    connected silhouettes instead of cutting at the quadrant boundaries.
    """
    if sheet is None or sheet.ndim != 3 or sheet.shape[2] != 4 or sheet.dtype != np.uint8:
        raise ValueError("Expected an RGBA meadow sprite sheet")
    h, w = sheet.shape[:2]
    # Ignore transparent padding. Only structural stems and crowns own
    # a cell. Threshold at low alpha to keep fine seed heads attached.
    _, ids, boxes, centers = cv2.connectedComponentsWithStats(
        (sheet[:, :, 3] >= 20).astype("u1"))
    picks = np.flatnonzero(boxes[1:, 4] > .01*h*w)+1
    tiles = np.zeros((1024, 1024, 4), "f")
    seen = set()
    for label in picks:
        x, y, width, height, _ = boxes[label]
        col, row = int(centers[label, 0] >= w/2), int(centers[label, 1] >= h/2)
        if (row, col) in seen:
            raise ValueError("Overlapping meadow sprite roots in a quadrant")
        seen.add((row, col))
        mask = ids[y:y+height, x:x+width] == label
        local = sheet[y:y+height, x:x+width]
        alpha = (local[:, :, 3].astype("f")/255.*mask)[:, :, None]
        rgb = (local[:, :, 2::-1].astype("f")/255.)**2.2
        # Card width is about twice its height in the pasture. Compensate
        # here and leave room for the tip to overhang the planted root.
        base = alpha[-max(1, height//12):, :, 0].sum(axis=0)
        anchor = ((np.arange(width)+.5) @ base)/base.sum()
        scale = min(492./height, 242./(.57*max(anchor, width-anchor)))
        tw, th = max(1, round(width*.57*scale)), max(1, round(height*scale))
        left = round(256-anchor*tw/width) + 512*col
        bottom = 502 + 512*row
        tiles[bottom-th:bottom, left:left+tw] = cv2.resize(
            np.dstack((rgb*alpha, alpha)), (tw, th), interpolation=cv2.INTER_AREA)
    if len(seen) != 4:
        raise ValueError("Expected one connected meadow sprite in each quadrant")
    return tiles


def _meadow_stems(alpha, cut):
    """Follow faint stalks on the original scan, without dilating the seed heads."""
    from scipy.sparse import coo_matrix
    from scipy.sparse.csgraph import dijkstra

    # Work on the nonempty 8-connected texels only. The cost favours the
    # centre of a shoot over a shortcut crossing nearly transparent edges.
    src = np.pad(alpha, 1)
    points = np.flatnonzero(src > .024)
    stride = src.shape[1]
    roots = np.flatnonzero(points >= (1+430)*stride)
    if not len(roots):
        return np.zeros_like(alpha)
    ids = np.full(src.size, -1, "i")
    ids[points] = np.arange(len(points))
    neighbour = ids[points[None, :] + np.array([1, stride-1, stride, stride+1])[:, None]]
    _, i = np.nonzero(neighbour >= 0)
    j = neighbour[neighbour >= 0]
    level = src.ravel()[points]
    cost = 1./(.035+np.minimum(level[i], level[j]))**1.5
    graph = coo_matrix((cost, (i, j)), shape=(len(points),)*2).tocsr()
    dist, parent, _ = dijkstra(graph, directed=False, indices=roots,
                               min_only=True, return_predecessors=True)
    # Trace the strongest grain of each surviving spray back to the root.
    # An isolated UV island cannot create a line across empty space.
    stem = np.zeros_like(src)
    _, labels, boxes, _ = cv2.connectedComponentsWithStats((cut >= .38).astype("u1"))
    for label, (x, y, w, h, area) in enumerate(boxes[1:], 1):
        if y >= 256 or area < 19:
            continue
        box = np.s_[y:y+h, x:x+w]
        j, i = np.unravel_index(np.argmax(alpha[box]*(labels[box] == label)), (h, w))
        node = ids[(1+y+j)*stride+1+x+i]
        if node < 0 or not np.isfinite(dist[node]):
            continue
        while node >= 0 and not stem.flat[points[node]]:
            stem.flat[points[node]] = 1.
            node = parent[node]
    line = cv2.dilate(stem[1:-1, 1:-1], cv2.getStructuringElement(cv2.MORPH_ELLIPSE, (3, 3)))
    # Subthreshold fringe contributes only as the texture minifies.
    return np.maximum(line, .35*cv2.dilate(line, np.ones((3, 3), "u1")))


def _seed_cutout(heads):
    """Taper dry awns around bright grains and retain the brown understructure."""
    a = heads[:, :, 3]
    pigment = heads[:, :, :3] / np.maximum(a[:, :, None], .0001)
    density = cv2.GaussianBlur(a, (0, 0), 3.)
    t = np.clip((340.-np.arange(len(heads), dtype='f'))/165., 0., 1.)[:, None]
    luma = pigment @ np.array([.36, .55, .09], "f")
    signal = np.clip((luma-.21)/.52, 0., 1.)
    thin = np.clip((.21-density)/.12, 0., 1.)
    strand = thin*np.clip((a-.035)*11., 0., 1.)
    grain = a*(1.-t)+t*a*np.clip(.24+1.15*signal, 0., 1.)
    alpha = np.maximum(grain, t*strand*.92)
    alpha = np.maximum(alpha, _meadow_stems(a, alpha))
    # Leave headroom for the ripe tint on the crossed cards. Darken the
    # overlap between sunlit grains, keeping only exposed faces pale.
    gain = .77+t*(.32+.6*signal-.64*density)
    rgb = pigment*gain[:, :, None]
    rgb *= 1.+t[:, :, None]*np.array([-.10, -.07, .16], "f")
    stem = (.72+.4*signal[:, :, None])*np.array([.23, .154, .072], "f")
    heads[:, :, :3] = np.minimum(rgb, 1.)*grain[:, :, None]+(alpha-grain)[:, :, None]*stem
    heads[:, :, 3] = alpha


def meadow_thatch(scans, sprites):
    """Anchor worn seed sprays and a broader basal fan in the existing cutouts.

    Inputs are premultiplied linear RGBA at 512 pixels per cell. All layers
    share the root at x=256. Keep a little open space above the leaves.
    """
    if scans.shape != (1024, 1024, 4) or sprites.shape != scans.shape:
        raise ValueError("Expected 2x2 meadow cells")

    def place(image, width, height):
        x = (512-width)//2
        target = np.zeros_like(image)
        target[507-height:507, x:x+width] = cv2.resize(
            image, (width, height), interpolation=cv2.INTER_AREA)
        return target

    def over(top, below):
        return top + below*(1.-top[:, :, 3:])

    result = scans.copy()
    # Mirror the short fan on the second tall card. The source flower and
    # every non-meadow family keep their own independent coverage target.
    fan = sprites[:512, 512:]
    for y, x in ((0, 0), (512, 512), (0, 512)):
        cell = np.s_[y:y+512, x:x+512]
        short = y != x
        skirt = place(fan if not y else fan[:, ::-1],
                      232 if short else 188, 203 if short else 117)
        skirt[:, :, :3] *= [.79, .84, .74]
        if short:
            result[cell] = over(scans[cell], skirt)
        else:
            # Leave the thin blades and nicks in front. Above that line
            # favour the bowed stems, whose heads span more than one mip texel.
            scan = place(scans[cell], 481, 236)
            heads = place(sprites[cell], 218 if not y else 265, 462 if not y else 435)
            _seed_cutout(heads)
            result[cell] = over(scan, over(heads, skirt))
    return result


def coverage_tile(alpha, target, cutoff=.38, samples=1024):
    """Match the native cutout cooker on a prefiltered, linear alpha tile.

    Sample bilinearly before forming the histogram. Smaller mip levels
    never inherit the gain, which would otherwise thicken the stems.
    """
    raw = np.rint(255*alpha).astype("u1")
    def filtered(tile):
        return cv2.resize(tile.astype("f"), (samples, samples), interpolation=cv2.INTER_LINEAR)
    values = filtered(raw)
    threshold = 255*cutoff
    before = np.count_nonzero(values >= threshold)
    want = int(target * values.size + .5)
    if want == before:
        return raw
    # A perfectly uniform mip has only two possible cutout areas. Choose
    # the nearer one and land on the corresponding side of the byte
    # threshold so the next trilinear transition still sees the stems.
    if raw.max() == raw.min() and raw.flat[0]:
        return np.full_like(raw, int(np.ceil(threshold)) - int(target < .5))
    # The 4096 bins retain sub-byte alpha near the threshold.
    bins = cv2.calcHist([values*(4095./255.)+.5], [0], None, [4096], [0,4096]).ravel()
    pivot = 4095 - np.searchsorted(np.cumsum(bins[::-1]), want)
    if pivot <= 0:
        return raw
    gain = cutoff*4095/pivot if want else 0.
    def scale(gain):
        return np.minimum(raw.astype("f")*gain+.5, 255).astype("u1")
    corrected = scale(gain)
    after = np.count_nonzero(filtered(corrected) >= threshold)
    if want and after != want and bins[pivot]*100 >= values.size:
        # Match the native cooker's adjacent-byte check for flat regions.
        adjacent = scale((np.ceil(threshold) - int(after > want)) * (4095./255.) / pivot)
        count = np.count_nonzero(filtered(adjacent) >= threshold)
        if abs(count-want) < abs(after-want):
            corrected, after = adjacent, count
    return corrected if abs(after-want) < abs(before-want) else raw


def meadow_fescue(pasture):
    """Gather four curved sprays from a premultiplied 2x2 pasture sheet."""
    if pasture.shape != (1024, 1024, 4):
        raise ValueError("Expected 2x2 meadow cells")
    y, x = np.indices((512, 512), dtype="f")
    px = x-255.5

    def smooth(v):
        t = np.clip(v, 0., 1.)
        return t*t*(3.-2.*t)

    # Move whole sheaves so the photographed blade edges form the tips.
    # Source, tip X, height, root X, source X, lateral scale and exposure.
    left, right = pasture[:512, :512], pasture[:512, 512:]
    sprays = (
        (left, -160., 322., -15., 211., .42, 1.10),
        (right, 174., 317., 12., 205., .42, 1.04),
        (pasture[512:, :512], -74., 452., -6., 217., .54, 1.09),
        (right, 94., 422., 7., 210., .45, .95),
    )
    result = np.zeros_like(left)
    for j, (source, end, height, root, center, spread, gain) in enumerate(sprays):
        t = (506.-y)/height
        reach = spread*(.70+.43*smooth(t+.08))
        line = root+(end-root)*(.41*t+.59*t*t) + 10.*np.sin(4.5*t+j*2.)*t
        p = (px-line)/reach
        v = 501.-359.*t + 19.*np.sin(.058*p+j)*t
        layer = cv2.remap(source, center+p, v, cv2.INTER_LINEAR)
        layer *= (smooth((126.-np.abs(p))/52.)*smooth((1.-t)*5.)*(t>=0.))[..., None]
        layer[:, :, :3] *= gain*([1.36, 1.02, 1.32]+np.clip(t, 0., 1.)[..., None]*[1.21, .67, 1.17])
        result = layer + result*(1.-layer[:, :, 3:])
    # Fold a low skirt across the exposed bases. Preserve the open tips
    # and keep the colour in linear space until each mip is packed.
    skirt = cv2.remap(left, 200.+px*.61, 503.-(506.-y)*2.12, cv2.INTER_LINEAR)
    skirt *= .45*smooth((129.-np.abs(px))/85.)[..., None]*smooth((y-335.)/115.)[..., None]
    skirt[:, :, :3] *= [1.49, 1.11, 1.36]
    return skirt + result*(1.-skirt[:, :, 3:])


def _trim_fescue_tips(alpha):
    """Suppress isolated islands introduced by bilinear coverage correction."""
    # The basal fan has one dominant connected crown at these mip sizes.
    # Recheck after each trim because bilinear neighbours share coverage.
    n = len(alpha)
    center = np.rint((np.arange(n)+.5)*512/n-.5).astype(int)
    for _ in range(3):
        sample = cv2.resize(alpha, (512, 512), interpolation=cv2.INTER_LINEAR)
        count, labels, stats, _ = cv2.connectedComponentsWithStats((sample>=97).astype("u1"))
        if count <= 2:
            break
        crown = 1+int(np.argmax(stats[1:, cv2.CC_STAT_AREA]))
        ids = labels[np.ix_(center, center)]
        alpha[(ids!=0) & (ids!=crown)] = 91


def _fescue_mips(tile, min_cell):
    target = (np.rint(tile[:, :, 3]*255) >= 97).mean()
    while True:
        n = len(tile)
        pixels = _cutout_pixels(tile)
        if min_cell and min_cell <= n < 512:
            alpha = coverage_tile(tile[:, :, 3], target)
            if 8 <= n <= 64:
                _trim_fescue_tips(alpha)
            pixels[:, :, 3] = alpha
        yield pixels
        if n == 1:
            break
        tile = cv2.resize(tile, (n//2, n//2), interpolation=cv2.INTER_AREA)


def grass_mips(stream, path, *, min_cell=4):
    if not 0 <= min_cell <= 512:
        raise ValueError("Grass coverage minimum must be 0..512 texels per cell")
    grid = plant_grid(path.parent)
    meadow = path.with_name("pasture.png")
    rgba = plant_rgba(meadow if grid == 4 and meadow.exists() else path)
    replacements = {}
    if grid == 4:
        scans = path.with_name("pasture_scans.png")
        sheet = path.with_name("grassland.png")
        if meadow.is_file() and scans.is_file() and sheet.is_file():
            # Read the intact pasture before any wild-stem placement.
            # Keep the original fan if this source lacks rooted blades.
            fan = meadow_fescue(rgba)
            if np.any(fan[-64:, 192:320, 3] >= .38):
                replacements[0, 1] = _fescue_mips(fan, min_cell)
        forest, verge, wetland = [plant_rgba(path.with_name(n)) for n in EXTRA_PLANTS]
        gather_reed_roots(wetland)
        # Replace just the two upright verge cells. Keep the low wild
        # clump and the flower in their existing slots, with no change to
        # the atlas footprint or the crossed-card budget.
        beach = path.with_name("marram.png")
        if beach.is_file():
            verge[:512] = plant_rgba(beach, rows=1)
    # An optional two-clump wild-grass atlas supplies photographed
    # stalks above a shorter Blender understorey. Downsample in linear
    # premultiplied space so padded background texels do not tint the cut.
    colour_path = path.with_name("wild_albedo.jpg")
    alpha_path = path.with_name("wild_opacity.jpg")
    if colour_path.exists() or alpha_path.exists():
        colour = cv2.imread(str(colour_path), cv2.IMREAD_COLOR)
        opacity = cv2.imread(str(alpha_path), cv2.IMREAD_GRAYSCALE)
        if (colour is None or opacity is None or opacity.shape != colour.shape[:2]
                or opacity.shape[1] % 2):
            raise ValueError("Both wild grass maps must have the same dimensions and an even width")
        if grid == 4:
            # One windblown tuft amongst the upright verge plants. Preserve
            # the bases of the photographed stems and a shorter dry crown.
            tuft = verge[512:, :512]
            roots = cv2.resize(tuft, (512, 213), interpolation=cv2.INTER_AREA)
            tuft.fill(0)
            tuft[-213:] = roots
        for j, (span, mask) in enumerate(grass_clumps(opacity)):
            alpha = mask.astype("f") / 255.
            colour_lin = (colour[:, span, ::-1].astype("f") / 255.) ** 2.2
            spr = cv2.resize(np.dstack((colour_lin*alpha[..., None], alpha)),
                             (304, 496), interpolation=cv2.INTER_AREA)
            tile = rgba[512*j:512*(j+1), 512*j:512*(j+1)]
            roots = cv2.resize(tile, (512, 291), interpolation=cv2.INTER_AREA)
            tile.fill(0)
            tile[-291:] = roots
            base = tile[8:504, 104:408]
            base[:] = spr + (1.-spr[:, :, 3:])*base
            if grid == 4:
                stalk = cv2.resize(np.dstack((colour_lin*alpha[..., None], alpha)),
                                   (263, 414+75*j), interpolation=cv2.INTER_AREA)
                base = tuft[506-len(stalk):506, 44+142*j:307+142*j]
                base[:] = stalk + (1.-stalk[:, :, 3:])*base
    if grid == 4:
        if scans.is_file():
            rgba = plant_rgba(scans)
            if sheet.is_file():
                sprites = meadow_sprites(cv2.imread(str(sheet), cv2.IMREAD_UNCHANGED))
                rgba = meadow_thatch(rgba, sprites)
        elif sheet.is_file():
            rgba = meadow_sprites(cv2.imread(str(sheet), cv2.IMREAD_UNCHANGED))
        rgba = np.vstack((np.hstack((rgba, forest)), np.hstack((verge, wetland))))
    cutout_mips(stream, rgba, grid, min_cell, replacements=replacements)


def ground_card_mips(stream, path, min_cell):
    with np.load(path) as src:
        pixels = src["rgba"]
    if pixels.shape != (512, 512, 4) or pixels.dtype != np.uint8:
        raise ValueError("Expected a 512 by 512 RGBA8 ground card sheet")
    rgba = pixels.astype("f")/255.
    rgba[:, :, :3] = rgba[:, :, :3]**2.2 * rgba[:, :, 3:]
    cutout_mips(stream, rgba, 2, min_cell)


def _cutout_pixels(rgba):
    a = rgba[:, :, 3]
    rgb = np.clip(rgba[:, :, :3] / np.maximum(.00001, a[..., None]), 0, 1) ** (1/2.2)
    rgb = np.where(a[..., None] > .001, rgb, cv2.dilate(rgb, np.ones((3, 3), "u1")))
    return np.rint(255*np.dstack((rgb, a))).astype("u1")


def cutout_mips(stream, rgba, grid, min_cell, *, replacements=None):
    replacements = replacements or {}
    # Use the final combined masks. Thin stems and dense leaves need
    # independent coverage at each mip, otherwise one erases the other.
    cell = len(rgba)//grid
    target = (np.rint(rgba[:, :, 3]*255) >= .38*255).reshape(grid,cell,grid,cell).mean(axis=(1,3))
    while True:
        a = rgba[:, :, 3]
        pixels = _cutout_pixels(rgba)
        step = len(a) // grid
        if min_cell and min_cell <= step < cell:
            for y in range(grid):
                for x in range(grid):
                    if (y, x) in replacements:
                        continue
                    tile = np.s_[y*step:(y+1)*step, x*step:(x+1)*step]
                    pixels[tile][:, :, 3] = coverage_tile(a[tile], target[y,x], samples=4096//grid)
        # Stack independently filtered cutouts after padding, keeping
        # neighbouring colours and the shared sub-cell tail unchanged.
        if step:
            for (y, x), levels in replacements.items():
                pixels[y*step:(y+1)*step, x*step:(x+1)*step] = next(levels)
        stream.write(pixels.tobytes())
        if len(a) == 1:
            break
        rgba = cv2.resize(rgba, (len(a)//2,)*2, interpolation=cv2.INTER_AREA)


def beach_pair(material):
    """Two low, rounded shingle stones in one 32-triangle detail mesh."""
    # The broad bottom ring stays buried on either side of the projected
    # centre. Different shoulders and a staggered smaller neighbour break
    # up the repetition along a ridge without another instance stream.
    from scipy.spatial import ConvexHull
    positions, indices = [], []
    for side, (x, z, w, h, depth, angle) in enumerate((
            (-.238, -.055, .39, .293, .354, .22),
            ( .423,  .158, .247, .184, .218, 1.53))):
        rings = []
        # Tide-worn profiles. Broaden the buried foot and taper the
        # shoulders so the graph's normal fit spans the exposed facets.
        for n, radius, elevation in ((5, 1.20, -.38), (4, .68, .55)):
            t = np.arange(n)*2*np.pi/n + angle
            if n == 4:
                t += .74
            radius *= 1.+.05*np.sin(t*2.+side)
            rings.extend(np.column_stack((x+w*radius*np.cos(t),
                         h*(elevation+.05*np.sin(t*2.+.72)), z+depth*radius*np.sin(t))))
        rings.append([x-.09*w,.87*h,z+.13*depth])
        vertices = np.round(rings,5)
        offset = len(positions)
        positions.extend(vertices.tolist())
        faces = ConvexHull(vertices).simplices.copy()
        p,q,r = vertices[faces].transpose(1,0,2)
        inward = (np.cross(q-p,r-p)*(p-vertices.mean(axis=0))).sum(axis=1) < 0
        faces[inward] = faces[inward,::-1]
        indices.extend((faces.ravel()+offset).tolist())
    return dict(positions=positions, indices=indices, terrainMaterial=material)


def stage_ground_cards(folder, enabled):
    """Attach the default graph only to worlds with a cutout atlas."""
    asset = Path(__file__).with_name("procedurals") / "ground_litter.procedural"
    meta = asset.with_suffix(".procedural.meta")
    guid = dict(line.split("=", 1) for line in meta.read_text().splitlines())["guid"]
    effects = folder / "world.effects"
    doc = read(effects)
    graphs = doc["procedurals"]
    target = folder / "effects" / (guid+".procedural")
    if enabled:
        if not target.exists():
            shutil.copyfile(asset, target)
        if not target.with_suffix(".procedural.meta").exists():
            shutil.copyfile(meta, target.with_suffix(".procedural.meta"))
        if guid not in graphs:
            graphs.append(guid)
    elif guid in graphs and (not target.exists() or read(target) == read(asset)):
        graphs.remove(guid)
    else:
        return
    write(effects, json.dumps(doc, indent=2)+"\n")


def stage_scree(folder, source):
    meta = source / "scree.procedural.meta"
    guid = dict(line.split("=", 1) for line in meta.read_text().splitlines())["guid"]
    for ext in (".procedural", ".procedural.meta"):
        shutil.copyfile(source / ("scree"+ext), folder/"effects"/(guid+ext))
    # Upgrade only the unedited demo graph. Retain its identity, links,
    # shoreline mask and altitude ceiling, and respect project overrides.
    template = Path(__file__).with_name("procedurals") / "beach_stones.procedural"
    beach_id = dict(line.split("=", 1) for line in
                    template.with_suffix(".procedural.meta").read_text().splitlines())["guid"]
    beach = folder / "effects" / (beach_id + ".procedural")
    if beach.is_file() and read(beach) == read(template):
        graph = read(beach)
        chip = next(n for n in read(source / "scree.procedural")["nodes"]
                    if n["type"] == "GpuMeshInstances")
        for node in graph["nodes"]:
            if node.get("name") == "stoneCover":
                node["values"]["value"] = .005
            if node["type"] == "GpuMeshInstances":
                node["mesh"] = beach_pair(chip["mesh"]["terrainMaterial"])
                node["values"].update(scale=.64, width=1.1, red=.98, green=.96, blue=.88,
                                      siteSeed=5846594, shoreBoost=28., shapeVariation=.68)
        write(beach, json.dumps(graph, indent=2)+"\n")
    # Tussocks need the non-flowering dry sprites in the extended atlas.
    template = template.with_name("island_surface.procedural")
    surface_id = dict(line.split("=", 1) for line in
                      template.with_suffix(".procedural.meta").read_text().splitlines())["guid"]
    surface = folder / "effects" / (surface_id + ".procedural")
    if plant_grid(source) == 4 and surface.is_file() and read(surface) == read(template):
        graph = read(surface)
        # Give the meadow more distinct roots, keeping the sprite scale
        # and the sparser response of the dry strand independent.
        for node in graph["nodes"]:
            if node["type"] == "TerrainScatter":
                node["values"]["heath"] = .22
            elif node["type"] == "GpuMeshInstances":
                # The last 250 m below the ceiling are a density fade.
                # Keep the 780-1020 m meadow walk below that band.
                node["values"].update(width=1.19, siteSeed=1929380, ceiling=1270,
                                      meadowPockets=.87, cardDensity=6.)
            elif node.get("name") == "grassCover":
                node["values"]["value"] = 3.25
            elif node.get("name") == "bladeScale":
                node["values"]["value"] = 1.23
        write(surface, json.dumps(graph, indent=2)+"\n")
    effects = folder / "world.effects"
    doc = read(effects)
    if guid not in doc["procedurals"]:
        doc["procedurals"].append(guid)
    write(effects, json.dumps(doc, indent=2)+"\n")


def strata_material(source, target, size=2048, *, name="strata", jointed=False):
    """Reduce a tileable OpenGL rock set together for distant cliff sheets."""
    maps = sorted(source.glob("*_Albedo.jpg"))
    if len(maps) != 1:
        raise ValueError(f"Expected one rock surface set under {source}")
    prefix = maps[0].name.removesuffix("Albedo.jpg")
    extent = None

    def layer(channel, rgb=False):
        nonlocal extent
        path = source / f"{prefix}{channel}.jpg"
        image = cv2.imread(str(path), cv2.IMREAD_COLOR if rgb else cv2.IMREAD_GRAYSCALE)
        if image is None or image.shape[0] != image.shape[1]:
            raise ValueError(f"Expected a square map at {path}")
        if extent is not None and image.shape[0] != extent:
            raise ValueError(f"Mismatched rock surface extent at {path}")
        extent = image.shape[0]
        return cv2.resize(image, (size, size), interpolation=cv2.INTER_AREA).astype("f")/255.

    def save(name, value):
        if not cv2.imwrite(str(target / name), np.rint(value.clip(0., 1.)*255.).astype("u1")):
            raise OSError(target / name)
        return name

    # Broad colour comes from the original atlas at the vertices. Keep
    # the relief, fine veins and occluded cavities in the repeated layer.
    rock = layer("Albedo", True)
    rock /= np.maximum(.05, rock.mean(axis=(0, 1)))
    ao = layer("AO")
    rock *= .39+.19*ao[:, :, None]
    n = layer("Normal", True)*2.-1.
    n /= np.maximum(1.e-6, np.linalg.norm(n, axis=2, keepdims=True))
    rough = layer("Roughness")
    if jointed:
        from island_crags import jointed_surface
        rock, n, rough, ao = jointed_surface(rock, n, rough, ao)
    color = save(name + ".png", rock)
    normal = save(name + "_normal.png", n*.5+.5)
    arm = save(name + "_arm.png", np.dstack((np.zeros_like(ao), rough, ao)))
    return color, normal, arm


def coastal_basalt(sources, target):
    """Bake salt-weathered strata with lichen in sheltered fissures."""
    def layer(key, channel, rgb=False):
        path = sources / key / (channel + ".png")
        image = cv2.imread(str(path), cv2.IMREAD_COLOR if rgb else cv2.IMREAD_GRAYSCALE)
        if image is None or image.shape[:2] != (1024, 1024):
            raise ValueError(f"Expected a 1024 square map at {path}")
        if key == "lichen_rock":
            image = np.tile(image, (2, 2, 1) if rgb else (2, 2))
        else:
            image = cv2.resize(image, (2048, 2048), interpolation=cv2.INTER_CUBIC)
        return image.astype("f")/255.

    def pair(name, rgb=False):
        return layer("cliff_side", name, rgb), layer("lichen_rock", name, rgb)

    def save(name, value):
        if not cv2.imwrite(str(target / name), np.rint(value.clip(0., 1.)*255.).astype("u1")):
            raise OSError(target / name)
        return name

    h, crust = pair("Displacement")
    # Preserve the individual pale colonies. Additional patches cling to
    # darker, recessed beds. All inputs repeat on the atlas boundary.
    stone, moss = pair("Diffuse", True)
    hollow = .57-h
    mask = np.clip(4.5*(moss[:, :, 0]-.21 + .82*hollow + .25*(crust-.5)), 0., 1.)
    mask = (mask*mask*(3.-2.*mask))[:, :, None]
    mineral = .61*stone + .39*stone.mean(axis=2, keepdims=True)
    mineral *= (.88 + .21*(h-.55))[:, :, None]
    moss *= np.array([1.13, 1.16, 1.06], "f")
    base = np.sqrt(mineral**2*(1.-mask) + moss**2*mask)
    color = save("marine_basalt.png", base)
    a, b = pair("nor_gl", True)
    n = (a*2.-1.)*(1.-.56*mask) + (b*2.-1.)*(.22+.61*mask)
    n /= np.maximum(1.e-6, np.linalg.norm(n, axis=2, keepdims=True))
    normal = save("marine_basalt_normal.png", n*.5+.5)
    ra, rb = pair("Rough")
    rough = ra + (rb-ra)*mask[:, :, 0]
    arm = save("marine_basalt_arm.png", np.dstack((np.zeros_like(ra), rough, np.ones_like(ra))))
    return color, normal, arm


def turf_layer(folder, size, repeat):
    """Sample a complete set in the ground UV basis, at its own repeat width."""
    if not 1 <= repeat <= size:
        raise ValueError("Invalid turf repeat count")
    edge = (size + repeat - 1) // repeat

    def load(channel, rgb=False):
        path = folder / (channel + ".jpg")
        image = cv2.imread(str(path), cv2.IMREAD_COLOR if rgb else cv2.IMREAD_GRAYSCALE)
        if image is None or image.shape[0] != image.shape[1] or image.shape[0] < edge:
            raise ValueError(f"Expected a square {channel} map of at least {edge} pixels at {path}")
        tile = cv2.resize(image, (edge, edge), interpolation=cv2.INTER_AREA)
        # Five moss repeats span 1024 px. Resample the entire tile after
        # filtering the scan so the last repeat wraps without a cropped edge.
        tiled = cv2.repeat(tile, repeat, repeat)
        if len(tiled) != size:
            tiled = cv2.resize(tiled, (size, size), interpolation=cv2.INTER_AREA)
        return tiled.astype("f")

    normal = load("Normal", True)[:, :, 2:0:-1]
    normal[:, :, 1] = 255 - normal[:, :, 1]
    return (load("Albedo", True)[:, :, ::-1], normal, load("Roughness"),
            load("AO"), load("Displacement"))


def field_flowers(path, size, hill, grit):
    """Cover, pigment and shallow petal relief for a square forb albedo.

    Feather the crop into the continuous scanned bed at tile edges. A
    warm seed head or pale petal should sit over its own leaves, while
    soil furrows remain visible between patches.
    """
    src = cv2.imread(str(path), cv2.IMREAD_COLOR)
    if src is None or src.shape[0] != src.shape[1] or src.shape[0] < size:
        raise ValueError(f"Expected a square forb albedo at least {size} pixels wide at {path}")
    rgb = cv2.resize(src, (size, size), interpolation=cv2.INTER_AREA)[:, :, ::-1].astype("f")
    r, g, b = rgb.transpose(2, 0, 1)
    petal = np.clip((r-136.)/58., 0., 1.) * np.clip((np.maximum(g, b)-78.)/57., 0., 1.)
    leaf = np.clip((g-26.)/72., 0., 1.)
    edge = np.arange(size, dtype="f")
    edge = np.minimum(edge, edge[::-1])
    weight = np.clip(np.minimum(edge[:, None], edge[None, :])*(25./size), 0., 1.)
    weight *= weight*(3.-2.*weight)
    thicket = np.clip(.48 + .037*hill - .019*grit, 0., 1.)
    cover = weight*np.clip(.27*leaf + .58*thicket + .72*petal, 0., 1.)
    # Preserve the measured normals and roughness. Supply only enough
    # height for parallax and for the normal derivation below.
    rise = weight*(cover*(leaf-.43)*25. + 38.*petal)
    return cover, rgb, rise


def moss_pads(folder, soil, hill):
    """Stamp 25 cm scan sheets at their measured size across a periodic bed.

    The stamps wrap, including the normal basis. An opacity-weighted
    reduction keeps the black background out of the moss tips. This cooks
    into the existing ground pair, so covering more ground needs no cards.
    """
    energy, normal, rough, cavity, height = soil
    size = len(height)
    side = round(size * .25 / TURF_PERIOD)
    rng = np.random.default_rng(907721)
    for name, count, tint in (("carpet", 116, [53., 65., 22.]),
                              ("tufts", 54, [70., 79., 35.]),
                              ("sprigs", 108, [135., 139., 65.])):
        path = folder / name
        if not path.is_dir():
            continue

        def read_map(channel, color=False):
            image = cv2.imread(str(path / (channel + ".jpg")), cv2.IMREAD_COLOR if color else cv2.IMREAD_GRAYSCALE)
            if image is None or image.shape[0] != image.shape[1] or len(image) < side:
                raise ValueError(f"Expected square moss {channel} at {path}")
            return image[..., ::-1] if color else image

        mask = read_map("Opacity")
        alpha = mask.astype("f") / 255.
        coverage = cv2.resize(alpha, (side, side), interpolation=cv2.INTER_AREA)

        def sample(channel, color=False):
            field = read_map(channel, color)
            if field.shape[:2] != alpha.shape:
                raise ValueError(f"Moss {channel} and opacity sizes differ at {path}")
            use = alpha[..., None] if color else alpha
            weight = np.maximum(coverage, .001)
            reduced = cv2.resize(field * use, (side, side), interpolation=cv2.INTER_AREA)
            return reduced / (weight[..., None] if color else weight)

        if not (coverage > .01).any():
            continue
        pigment = sample("Albedo", True)
        mean = np.average(pigment.reshape(-1, 3), axis=0, weights=coverage.ravel())
        color = np.clip(tint + 46*np.tanh((pigment-mean)/42.), 4., 208.)**2
        normals = sample("Normal", True)[..., :2] - 127.5
        normals[..., 1] *= -1.
        grit = sample("Roughness")
        ao = sample("AO") if (path / "AO.jpg").is_file() else np.full_like(grit, 229.)
        scan = sample("Displacement")
        thickness = cv2.distanceTransform((coverage > .5).astype("u1"), cv2.DIST_L2, 5)
        clump = np.clip(thickness * (1. / (.115 * side)), 0., 1.)
        contour = (scan-np.average(scan, weights=coverage))*1.24 + 31.*clump
        # The finest points only cover a fraction of a ground texel.
        # Let these lie on the pad and leave soil crevices uncovered.
        tips = name == "sprigs"
        strength = np.clip(coverage * (2.6 if tips else .94), 0., 1.)
        for _ in range(count):
            turn = int(rng.integers(4))
            y, x = rng.integers(size, size=2)
            loc = np.ix_((np.arange(side)+y) % size, (np.arange(side)+x) % size)
            level = np.rot90(contour, turn)
            base = height[loc]
            top = base + 14. if tips else 146. + level + hill[loc] * .64
            weight = np.rot90(strength, turn) * np.clip(.46 + hill[loc]*.041, 0., 1.)
            if not tips:
                weight *= np.clip(.61 + (top-base)*.024, 0., 1.)
            xy = np.rot90(normals, turn)
            for _ in range(turn):
                xy = xy[..., ::-1] * [1., -1.]
            for field, tile in ((energy, np.rot90(color, turn)), (normal, 127.5+xy),
                                (rough, np.rot90(grit, turn)), (cavity, np.rot90(ao, turn)), (height, top)):
                blend = weight[..., None] if field.ndim == 3 else weight
                old = field[loc]
                field[loc] = old + blend*(tile-old)


def turf_quilt(patch):
    """Cover the two-metre sheet with overlapping crops at the scan's pitch."""
    side = len(patch)
    n = 2*side
    # Cover each axis exactly once. Neighbouring shoulders add to one,
    # including across the repeat. Stagger each row to avoid aligned joints.
    pad = n // 64
    t = (np.arange(2*pad, dtype="f") + .5)/(2*pad)
    ramp = t*t*(3.-2.*t)

    def span(i, offset=0):
        points = np.arange(i*n//3-pad, (i+1)*n//3+pad)
        blend = np.ones(len(points), "f")
        blend[:2*pad] = ramp
        blend[-2*pad:] = 1.-ramp
        return (points+offset) % n, blend

    rgb = np.zeros((n, n, 3), "f")
    variance = np.zeros((n, n), "f")
    rng = np.random.default_rng(21697)
    for row in range(3):
        v, wz = span(row)
        for col in range(3):
            u, wx = span(col, row*n//7)
            z, x = rng.integers([side-len(v)+1, side-len(u)+1])
            # Use all eight orientations before reusing one. Only colour
            # is transformed here. Gradients are reconstructed below.
            index = 3*row+col
            study = np.rot90(patch, index % 4)
            if 4 <= index < 8:
                study = study[:, ::-1]
            tile = study[z:z+len(v), x:x+len(u)]
            loc = np.ix_(v, u)
            w = wz[:, None]*wx[None, :]
            rgb[loc] += tile*w[..., None]
            variance[loc] += w*w
    # Blending unrelated stems reduces RMS contrast by sqrt(sum(w²)).
    # Compensate only the fine relief, leaving constant colours unchanged.
    return rgb, np.sqrt(variance, out=variance)


def turf_filaments(path, energy, normal, rough, cavity, height, hill):
    """Fold a one-metre artist reference into the small-scale PBR detail.

    Derive only short-stem relief from local contrast. The scanned bed
    carries the larger clumps and tangent normals. Fit the dry pigment
    to the range of the scans so shading remains consistent over a LOD.
    """
    src = cv2.imread(str(path), cv2.IMREAD_COLOR)
    n = len(height)
    side = n // 2
    if n < 128 or n % 2 or src is None or src.shape[0] != src.shape[1] or len(src) < side:
        raise ValueError(f"Expected a square one-metre turf study of at least {side} pixels at {path}")
    patch = cv2.resize(src, (side, side), interpolation=cv2.INTER_AREA)[..., ::-1].astype("f")
    rgb, contrast = turf_quilt(patch)
    # Filter only after joining. Both the contrast window and the slope
    # taps must see the same neighbouring stems as the wrapping sampler.
    pitch = TURF_PERIOD/n
    brightness = rgb @ np.array([.27, .62, .11], "f")
    radius = int(np.ceil(.012/pitch))
    padded = np.pad(brightness, radius, mode="wrap")
    fine = brightness - cv2.GaussianBlur(
        padded, (2*radius+1,)*2, .003/pitch)[radius:-radius, radius:-radius]
    fine /= contrast
    del padded, brightness, contrast
    # Exposed straw sits above short moss. Leave flower heads and
    # thick raised pads intact and retain open pockets of soil.
    straw = np.clip((rgb[..., 0]-rgb[..., 1]+4.)*.041, 0., 1.)
    w = np.clip(.46 + .004*hill + .003*fine + .16*straw, .09, .84)
    w *= np.clip((196.-height)/56., 0., 1.)
    target = np.clip(rgb*np.array([.92, .99, 1.05], "f") + np.array([1., 5., 4.], "f"), 0., 218.)
    target **= 2
    target -= energy
    energy += w[..., None]*target
    del target, rgb
    rough += w*(204.-13.*straw-rough)
    # Fine stem ridges have less than 2 mm of standalone relief.
    dy = w*np.clip(.000039*fine + .00052*straw, -.0009, .0019)
    height += dy*(255./TURF_DEPTH)
    cavity += np.clip(dy*11800., -10., 8.)
    for k, axis in enumerate((1, 0)):
        diff = np.roll(dy, 1, axis)-np.roll(dy, -1, axis)
        # dy already includes the bed mask. Only skip protected tops.
        diff[w == 0.] = 0.
        normal[..., k] += diff*(127.5/(2.*pitch))


def turf_bed(folder, soil, hill, grit, *, weave=None):
    """Raise moss cushions on convex ground. Tuck flattened stems in the gaps."""
    color, normal, rough, cavity, height = soil
    energy = color**2
    # Cover comes from the original terrain height. Use all three scans at
    # different scales without spending any additional material slots.
    # Wild grass and thatch are 1 m scans. The 37 cm moss scan gets
    # the nearest whole number of repeats to keep the result seamless.
    for name, repeat, tint in (("thatch", 2, (.93, .95, .96)),
                               ("wild", 2, (.96, 1., 1.07)),
                               ("moss", round(TURF_PERIOD / .37), (1., 1., 1.))):
        rgb, xy, r, ao, h = turf_layer(folder / name, len(height), repeat)
        h -= h.mean()
        if name == "thatch":
            t = .46 - .026*hill - .035*grit + .014*h
            rise = 98 + 1.85*h
        elif name == "wild":
            t = .66 + .061*hill - .013*grit + .018*h
            rise = 136 + 2.42*h + .92*hill
        else:
            # Dark cushions contain isolated pale mineral flecks. Limit
            # their contrast so reflected glare cannot mark out the tile.
            rgb = np.asarray([66, 75, 29], "f") + 32*np.tanh(
                (rgb - np.asarray([29, 34, 5], "f")) / 42)
            t = -.08 + .052*hill + .022*h
            rise = 146 + 1.48*h + 1.62*hill
        t = np.clip(t, 0., 1.)
        w = t*t*(3.-2.*t)
        energy += w[..., None]*((rgb*np.asarray(tint, "f"))**2-energy)
        normal += w[..., None]*(xy-normal)
        rough += w*(r-rough)
        cavity += w*(ao-cavity)
        height += w*(rise-height)
    moss_pads(folder, (energy, normal, rough, cavity, height), hill)
    forbs = folder / "forbs.png"
    if forbs.is_file():
        # Small flower sheets keep their scale at higher ground resolutions.
        size = min(1024, len(height))
        if size == len(height):
            cover, pigment, rise = field_flowers(forbs, size, hill, grit)
        else:
            cover, pigment, rise = field_flowers(
                forbs, size, *(cv2.resize(v, (size, size), interpolation=cv2.INTER_AREA)
                               for v in (hill, grit)))
            cover, pigment, rise = (cv2.resize(v, height.shape) for v in (cover, pigment, rise))
        energy += cover[..., None]*(pigment**2 - energy)
        height += rise
    if weave is not None:
        # Project fine stems and moss between the measured cushions. Keep
        # their local slope in the normal map even below the POM threshold.
        turf_filaments(weave, energy, normal, rough, cavity, height, hill)
    # Derive a matching normal for the lips between scans. Fine leaf
    # normals remain in the measured texture. Wrap for continuous tiling.
    pitch = len(height) / 1024.
    radius = max(1, round(8 * pitch))
    padded = np.pad(height, radius, mode="wrap")
    hills = cv2.GaussianBlur(padded, (2*radius+1,)*2, 3.*pitch)[radius:-radius, radius:-radius]
    slope = np.stack([np.roll(hills, 1, ax)-np.roll(hills, -1, ax) for ax in (1, 0)], axis=-1)
    # Reconstruct positive Z before adding the lip gradient. Project
    # the result back to a unit normal. Adding directly in packed XY
    # pushes some steep fragments outside the unit disk.
    xy = normal/127.5 - 1.
    z = np.sqrt(np.maximum(.25, 1. - (xy**2).sum(axis=-1, keepdims=True)))
    grad = .88*xy/z + slope*(TURF_DEPTH*len(height)/(2*TURF_PERIOD*255))
    normal = 127.5 + 127.5*grad/np.sqrt(1. + (grad**2).sum(axis=-1, keepdims=True))
    cavity -= .65*np.maximum(hills-height, 0.)
    return np.sqrt(energy), normal, rough, cavity, height


def leaf_duff(maps, soil):
    """Weathered leaves in the gaps below the fresh litter.

    Turn the scanned bed by a quarter turn, including the tangent basis.
    Preserve the 1.26 m scan width. Use the same height coverage for
    pigment, roughness, occlusion, slope and displacement.
    """
    color, normal, rough, cavity, height = maps
    leaves = np.rot90(color)
    direction = np.rot90(normal)[..., ::-1].copy()
    direction[..., 1] = 255. - direction[..., 1]
    h = np.rot90(height)
    relief = h-h.mean()
    grain = (leaves[..., 0]-leaves[..., 2])*.007
    edge = np.clip(.24 + .042*relief + .58*grain, 0., 1.)
    coverage = .87*edge*edge*(3.-2.*edge)
    # The older layer is fractured and damp. Leave some dark, soft soil
    # beneath the brightest rims of the fresh leaves.
    worn = .69*leaves + .31*leaves.mean(axis=2, keepdims=True)
    colors, slopes, soil_rough, shade, bed = soil
    visible = coverage[..., None]
    return (np.sqrt(visible*(worn*[.92, .91, .88])**2 + (1.-visible)*(.85*colors)**2),
            slopes + visible*(direction-slopes),
            soil_rough + coverage*(np.rot90(rough)-soil_rough),
            shade + coverage*(np.rot90(cavity)-shade),
            bed + coverage*(108.+.82*relief-bed))


def mix_floor(sources, ground, maps, litter, *, turf_size=1024, weave=None):
    """Build moist litter hollows and fractured turf from scanned heights.

    Always mix the five channels together. The optional moss and sorrel
    scans provide colour only. Relief comes from the two measured PBR sets.
    """
    base = sources / "forest_ground_04"
    def sample(name, rgb=False):
        path = base / (name + ".png")
        src = cv2.imread(str(path), cv2.IMREAD_COLOR if rgb else cv2.IMREAD_GRAYSCALE)
        if src is None or src.shape[:2] != (1024, 1024):
            raise ValueError(f"Expected a 1024 square map at {path}")
        return (src[:, :, ::-1] if rgb else src).astype("f")

    color, normal, rough, cavity, height = (v.astype("f") for v in maps)
    base_color = sample("Diffuse", True)
    base_normal = sample("nor_gl", True)[:, :, :2]
    base_normal[:, :, 1] = 255 - base_normal[:, :, 1]
    base_height = sample("Displacement")
    # Broad soil exposure follows convexity. A small crevice term keeps
    # individual leaves intact. Periodic filtering preserves wrap edges.
    def low_pass(data, sigma):
        radius = int(sigma*3)
        padded = np.pad(data, radius, mode="wrap")
        blur = cv2.GaussianBlur(padded, (radius*2+1,)*2, sigma)
        return blur[radius:-radius, radius:-radius]

    hill = low_pass(height, 27) - height.mean()
    grit = base_height - low_pass(base_height, 11)
    ramp = .57 if litter else .7
    mask = np.clip(ramp + .061*hill + .014*(height-height.mean()) - .023*grit, 0, 1)
    mask = mask**2 * (3.-2.*mask)
    base_color *= (.81, .87, .84) if litter else (.81, .92, .78)
    if litter:
        # Copper leaves collect in sheltered beds. Leave gaps of exposed
        # brown earth between them instead of filling the hollows with grass.
        color *= (1.03, .86, .77)
        base_color *= (1.07, .88, .81)
    else:
        color *= (.87, 1.03, 1.12)
    path = ground / ("sorrel.jpg" if litter else "moss.jpg")
    if path.exists():
        pigment = cv2.imread(str(path))
        if pigment is None or pigment.shape[0] != pigment.shape[1]:
            raise ValueError(f"Invalid square albedo at {path}")
        pigment = cv2.resize(pigment, (1024, 1024), interpolation=cv2.INTER_AREA)
        amount = .18 + .59 * np.clip(.52 - .045*hill - .012*grit, 0, 1)
        if litter:
            base_color += .48*amount[..., None]*(pigment[:, :, ::-1] - base_color)
        else:
            color += amount[..., None]*(pigment[:, :, ::-1]*[1.16, 1.19, 1.] - color)

    def mix(a, b):
        t = mask if a.ndim == 2 else mask[..., None]
        return b + (a-b)*t

    if litter:
        # Retain raised edges in the displacement, parallax and tangent
        # normal together. Both slope taps wrap across the texture edges.
        fold = height-low_pass(height, 3.)
        lips = .86 * fold
        height += lips
        slope = np.stack([np.roll(lips, 1, ax)-np.roll(lips, -1, ax) for ax in (1, 0)], axis=-1)
        normal += slope * (127.5*LEAF_DEPTH*len(height)/(2*LEAF_PERIOD*255))
        cavity -= np.maximum(-fold, 0.)*.63
        color *= np.clip(1.+.0048*fold, .68, 1.21)[..., None]
    soil = (base_color, base_normal, sample("Rough"), sample("AO"),
            98 + 1.73*(base_height-base_height.mean()))
    if litter:
        soil = leaf_duff((color, normal, rough, cavity, height), soil)
    data = (np.sqrt(mix(color**2, soil[0]**2)),
            mix(normal, soil[1]), mix(rough, soil[2]), mix(cavity, soil[3]),
            mix(136 + 1.38*(height-height.mean()), soil[4]))
    if not litter and (ground / "turf").is_dir():
        if turf_size not in (1024, 2048):
            raise ValueError("Expected a 1024 or 2048 square turf layer")
        if turf_size != len(hill):
            # Only the underlying loam is enlarged. Load all scan detail
            # directly at the final texel pitch, wrapping across the border.
            def up(a):
                s = turf_size // len(a)
                pad = cv2.copyMakeBorder(a, 1, 1, 1, 1, cv2.BORDER_WRAP)
                return cv2.resize(pad, (turf_size+2*s,)*2)[s:-s, s:-s]
            data = tuple(up(a) for a in data)
            hill, grit = up(hill), up(grit)
        data = turf_bed(ground / "turf", data, hill, grit, weave=weave)
    return tuple(np.rint(v).clip(0,255).astype("u1") for v in data)


def author_gravel(source, target):
    """Make one tileable alluvial surface from three verified local PBR scans."""
    target.mkdir(exist_ok=True, parents=True)
    z, x = np.indices((1024, 1024), dtype="f") * (2*np.pi / 1024)
    # Periodic masks, identical across every channel. Fine material
    # collects in depressions, breaking up the coarser bed.
    deposits = np.sin(x + .8*np.sin(3*z)) + .66*np.cos(2*z-x) + .4*np.sin(4*x-3*z)
    fines = np.clip(.34 + .35*deposits, 0, 1)
    debris = np.clip(.27 + .06*np.cos(z+2*x) - .06*deposits, .08, .47)
    layers = [("omCin_2K", (1-fines)*(1-debris)), ("omChD_2K", fines*(1-debris)),
              ("pfijbfp_4K", debris)]
    for kind in ("Albedo", "Normal", "Displacement", "AO", "Roughness"):
        combined = 0.
        for prefix, weight in layers:
            path = source / f"{prefix}_{kind}.jpg"
            color = kind in ("Albedo", "Normal")
            img = cv2.imread(str(path), cv2.IMREAD_COLOR if color else cv2.IMREAD_GRAYSCALE)
            size = 4096 if prefix.endswith("4K") else 2048
            if img is None or img.shape[:2] != (size, size):
                raise ValueError(f"Missing or incomplete bank scan {path}")
            tile = cv2.resize(img, (1024, 1024), interpolation=cv2.INTER_AREA).astype("f")
            if kind == "Albedo":
                # Weathered alpine gravel has a colder, less ochre hue.
                tile = .52 * tile + .48 * tile.mean(axis=2, keepdims=True)
                tile *= np.array([1.03, .97, .90], dtype="f")
                # The debris is much darker than the washed gravel. Remove
                # low frequencies so the repeating deposit mask does not
                # read as bands. Larger patches follow world-space grain.
                base = cv2.GaussianBlur(cv2.copyMakeBorder(
                    tile, 96, 96, 96, 96, cv2.BORDER_WRAP), (0, 0), 29.)[96:-96, 96:-96]
                tile = 1.16*(tile-base) + .27*base + .73*np.array([117., 124., 131.], dtype="f")
            elif kind == "Displacement":
                tile += 128 - tile.mean()
            combined += tile * (weight[:, :, None] if color else weight)
        path = target / (kind + ".png")
        if not cv2.imwrite(str(path), np.rint(combined).clip(0, 255).astype("u1")):
            raise OSError(path)


def stone_stamp(vertices, indices, side=80):
    """Top envelope in unit diameter, seated partway into a gravel bed."""
    pos = np.asarray(vertices[:, :3], dtype=float)
    xz = pos[:, ::2] - .5*(pos[:, ::2].min(axis=0)+pos[:, ::2].max(axis=0))
    span = 2*np.linalg.norm(xz, axis=1).max()
    if not span > 0. or not np.ptp(pos[:, 1]) > 0.:
        raise ValueError("Degenerate stone scan")
    # Keep a small margin around the silhouette for rotated filtering.
    grid = xz * ((side-4.)/span) + (side-1.)*.5
    y = (pos[:, 1] - pos[:, 1].min()) / np.ptp(pos[:, 1])
    top = np.zeros((side, side), dtype="f")
    for a, b, c in indices.reshape(-1, 3):
        p = grid[a]
        u, v = grid[b]-p, grid[c]-p
        det = u[0]*v[1] - u[1]*v[0]
        if abs(det) < 1.e-7:
            continue
        triangle = grid[[a, b, c]]
        x0, z0 = np.ceil(triangle.min(axis=0)).astype(int)
        x1, z1 = np.floor(triangle.max(axis=0)).astype(int)+1
        if x1 <= x0 or z1 <= z0:
            continue
        z, x = np.ogrid[z0:z1, x0:x1]
        s = ((x-p[0])*v[1] - (z-p[1])*v[0])/det
        t = ((z-p[1])*u[0] - (x-p[0])*u[1])/det
        h = y[a] + (y[b]-y[a])*s + (y[c]-y[a])*t
        inside = (s >= -1.e-6) & (t >= -1.e-6) & (s+t <= 1.+1.e-6)
        tile = top[z0:z1, x0:x1]
        np.maximum(tile, h, out=tile, where=inside)
    return np.clip((top-.38)*1.62, 0., 1.)


def gravel_caps(stamps, color, normal, relief, rough, cavity, *, bed="gravel"):
    """Project the smallest size class into the existing pair of PBR maps."""
    if bed not in ("pasture", "gravel", "dune"):
        raise ValueError(f"Unknown stone bed {bed}")
    pasture, dune = bed == "pasture", bed == "dune"
    rng = np.random.default_rng(8654 if dune else 5152)
    n = len(relief)
    cap = np.zeros_like(relief, dtype="f")
    mineral = np.zeros_like(color, dtype="f")
    # Granite, quartz, ironstone, slate. Place the fines in loose groups.
    colors = np.array([[119,109,91], [157,147,132], [137,100,78],
                       [79,83,91], [147,130,103], [91,96,81], [97,95,95], [111,106,100]], dtype="f")
    # Fine fragments collect between moss cushions. Most of the plant
    # surface remains exposed. Shore gravel covers a much larger fraction.
    # Wind sorts the sand into low bands with intermittent patches of
    # exposed stone. Keep the high ripples clear and vary the group sizes.
    groups, count, min_size, max_size = {
        "pasture": (43, 740, 5., 33.),
        "dune": (16, 558, 5., 46.),
        "gravel": (83, 1600, 8., 44.),
    }[bed]
    # Preserve the physical size, spacing and relief of the embedded
    # stone fragments when doubling the meadow texture resolution.
    pitch = n/1024. if pasture and n > 1024 else 1.
    centers = rng.uniform(0., n, (groups, 2))
    if dune:
        # Keep a close family of sun-bleached minerals under the sand
        # film. Align the denser deposits with the ripple troughs.
        colors = colors * .51 + np.array([146., 127., 104.], dtype="f") * .49
        spread = rng.uniform(.68, 1.45, groups)
    for k in range(count):
        group = k % groups
        if dune:
            along, across = rng.normal(0., [49., 17.]) * spread[group]
            shift = [.82*along + .57*across, .57*along - .82*across]
            x, z = np.rint(centers[group] + shift).astype(int)
            if relief[z % n, x % n] > 129:
                continue
        else:
            x, z = np.rint(centers[group] + rng.normal(0, 62*pitch, 2)).astype(int)
        if pasture and relief[z % n, x % n] > 137:
            continue
        size = int(pitch*np.exp(rng.uniform(np.log(min_size), np.log(max_size))))
        stamp = stamps[rng.integers(len(stamps))]
        angle = rng.uniform(0., 360.)
        rotate = cv2.getRotationMatrix2D(((len(stamp)-1)*.5,)*2, angle, size/len(stamp))
        rotate[:, 2] += .5*(size-len(stamp))
        patch = cv2.warpAffine(stamp, rotate, (size, size))
        patch *= (size/(32.*pitch))**.68 * rng.uniform(.68, 1.03)
        if dune:
            # Test the whole silhouette, including across tile edges.
            # Bury the base and let the next sand crest overlap the stone.
            x, z = x-size//2, z-size//2
            bed_height = relief[(z+np.arange(size))[:,None] % n, (x+np.arange(size)) % n]
            patch *= np.clip((159.-bed_height.astype("f"))/30., 0., 1.)
        # Wrapping both axes also keeps cavity and the slope continuous.
        rows = (z + np.arange(size))[:, None] % n
        cols = (x + np.arange(size)) % n
        keep = patch > cap[rows, cols]
        iz, ix = np.nonzero(keep)
        dst = rows[iz, 0], cols[ix]
        cap[dst] = patch[keep]
        mineral[dst] = colors[rng.integers(len(colors))]
    def blur(a, sigma):
        r = int(10*pitch)
        b = cv2.copyMakeBorder(a, r, r, r, r, cv2.BORDER_WRAP)
        return cv2.GaussianBlur(b, (0, 0), sigma*pitch)[r:-r, r:-r]

    film = blur(cap, .82)
    wet = np.clip(film*4., 0., 1.)
    rim = np.clip(blur(cap, 2.45)-film, 0., 1.)
    cover = np.clip(cap*6., 0., 1.)[:, :, None]
    grit = color.astype("f")-blur(color.astype("f"), 1.8)
    rgb = color + cover*(mineral + .56*grit - color)
    rgb *= (1.-.91*rim+.18*film)[:, :, None]
    slopes = np.stack([np.roll(film, 1, axis=i)-np.roll(film, -1, axis=i) for i in (1, 0)], axis=-1)
    xy = ((normal.astype("f")-127.5)/127.5) * (1.-.65*wet[:, :, None])
    xy += 1.48*pitch*slopes
    xy /= np.maximum(1., np.linalg.norm(xy, axis=2, keepdims=True)/.94)
    polish = 22. if pasture or dune else 59.
    data = (rgb, 127.5*(1.+xy), relief+67.*film-41.*rim, rough-polish*wet, cavity*(1.-1.74*rim)+18.*film)
    return tuple(np.rint(v).clip(0,255).astype("u1") for v in data)


def append_gravel(stream, source, river_data, scans=()):
    from island_waters import water_heights

    def layer(kind, color=False):
        path = source / (kind + ".png")
        img = cv2.imread(str(path), cv2.IMREAD_COLOR if color else cv2.IMREAD_GRAYSCALE)
        if img is None or img.shape[:2] != (1024, 1024):
            raise ValueError(f"Expected a 1024 square map at {path}")
        return cv2.cvtColor(img, cv2.COLOR_BGR2RGB) if color else img

    # DirectX normals already use the positive image-row axis for green.
    maps = (layer("Albedo", True), layer("Normal", True)[:, :, :2], layer("Displacement"),
            layer("Roughness"), layer("AO"))
    stamps = []
    for path in scans:
        with np.load(path, allow_pickle=False) as mesh:
            stamps.append(stone_stamp(mesh["vertices"], mesh["indices"]))
    color, normal, relief, rough, cavity = gravel_caps(stamps, *maps) if stamps else maps
    mip_chain(stream, np.dstack((color, rough)), srgb=True)
    mip_chain(stream, np.dstack((normal, relief, cavity)))
    levels = water_heights(river_data)
    stream.write(levels.tobytes())
    return levels


def sand_minerals(folder, color, normal, relief, rough, cavity):
    """Sort scanned mineral grains into the wind ripples of a 3.2 m tile."""
    # The source widths are .88 m, 1 m and .25 m. Use integer repeats
    # to close all four edges. Sample only after filtering to texel size.
    size = len(relief)
    dry = turf_layer(folder / "crest", size, 4)
    coarse = turf_layer(folder / "lag", size, 3)
    fine = turf_layer(folder / "fines", size, 13)

    def center(a):
        return a - a.mean(axis=(0, 1))

    # Concentrate heavy grains below the crest. Break up the edges
    # with a different period from each scan to avoid a regular grid.
    def band(a, width):
        blur = cv2.copyMakeBorder(a, width, width, width, width, cv2.BORDER_WRAP)
        return cv2.GaussianBlur(blur, (2*width+1,)*2, width*.38)[width:-width, width:-width]

    height = relief.astype("f")
    floor = band(height, 18)
    grain = center(coarse[4])
    pits = np.clip(grain - band(grain, 15), -21., 21.)
    from island_noise import periodic_cubic

    rng = np.random.default_rng(7441)

    def drift(n, skew):
        return periodic_cubic(rng.uniform(-1., 1., (n, n)).astype("f"), size, skew)

    # Break up the bands at several scales. The wet film in the shader
    # already darkens the lower beach, so keep the mean pigment stable.
    patch = .48*drift(4, -2) + .21*drift(12, -6) + .14*drift(38, -19)
    mix = np.clip(.265 + (126.-floor)/230. + patch + .018*pits, 0., 1.)
    mix = mix*mix*(3.-2.*mix)
    weight = mix[..., None]
    # The wetness response belongs to the shader. Keep the dry colour
    # of each deposit while retaining the mineral flecks in the scans.
    specks = center(fine[0])
    crust = center(dry[0])
    rock = center(coarse[0])
    rgb = color + (1.-weight)*1.75*crust + (1.04+1.55*weight)*specks + 2.1*weight*rock
    rgb *= (1.008 - .034*mix + .0021*mix*pits)[..., None]
    rgb += mix[..., None]*np.array([-1., 1., 2.], dtype="f")
    slope = normal.astype("f")-127.5
    slope += (1.-weight)*center(dry[1]) + weight*.54*center(coarse[1]) + 1.18*center(fine[1])
    slope *= np.minimum(1., 119./np.maximum(1., np.linalg.norm(slope, axis=2, keepdims=True)))
    height += .46*mix*pits + .49*center(fine[4]) + .72*(1.-mix)*center(dry[4])
    grain_rough = rough + .6*center(dry[2]) + .88*mix*center(coarse[2]) + center(fine[2])-6.*mix
    ao = cavity + (1.-mix)*center(dry[3]) + mix*(center(coarse[3]) + .66*pits) + 1.9*center(fine[3])
    return tuple(np.rint(v).clip(0, 255).astype("u1") for v in (rgb, 127.5+slope, height, grain_rough, ao))


def wind_ripples(color, normal, relief, rough):
    """Make wind ripples fade into sheltered deposits within a 3.2 m tile."""
    z, x = np.indices(relief.shape, dtype=np.float32) * (2*np.pi / len(relief))
    # Keep whole periods across both borders. The two advancing fronts
    # have similar wavelengths. Where they cross, a crest grows a spur
    # or vanishes into a patch of smooth sand.
    bend = 1.08*np.sin(x+2*z) + .64*np.sin(2*x+3*z) + .21*np.sin(3*x-5*z)
    phase = 4*x-7*z + bend
    side = 6*x-8*z + 1.44*np.sin(2*z-x)
    gust = np.sin(x+z) + .67*np.sin(2*z-x) + .46*np.cos(4*x-3*z)
    amount = np.clip(.69+.44*gust, 0., 1.)
    amount = amount*amount*(3.-2.*amount)
    # A shallow windward ramp meets the shorter lee face. Keep the
    # ripple within the 75 mm parallax range, including the measured bed.
    ridge = (.81*np.sin(phase-.48*np.sin(phase)) + .29*np.sin(side))*amount
    height = 70.*ridge
    # Differentiate the final deposit with wrapped neighbours. Positive
    # height gradients tilt the normal towards negative U and V.
    slope = np.stack([np.roll(height, 1, ax)-np.roll(height, -1, ax) for ax in (1, 0)], axis=-1)
    gradient = .72*(normal.astype("f")-127.5) + slope * (127.5*.075*len(relief)/(2*3.2*255))
    # Store normalized XY. The fragment shader reconstructs positive Z.
    xy = gradient/127.5
    gradient /= np.sqrt(1.+(xy*xy).sum(axis=-1,keepdims=True))
    data = (color * (1.+.050*ridge[...,None]-.028*amount[...,None]),
            127.5+gradient, 130.+.42*(relief.astype("f")-142.)+height,
            rough-17.*amount+9.*ridge)
    return tuple(np.rint(v).clip(0,255).astype("u1") for v in data)


def road_material(ground):
    """Compact dirt tile, normal XY + luminance + roughness. Prefer an
    authored scan, falling back to the existing pasture soil underneath.
    """
    folder = ground / "road"
    def load(path):
        image = cv2.imread(str(path), cv2.IMREAD_GRAYSCALE)
        if image is None:
            raise ValueError(f"Missing road material channel {path}")
        return cv2.resize(image, (1024, 1024), interpolation=cv2.INTER_AREA).astype("f")/255.

    def blur(tile, sigma):
        # Keep the edge derivative continuous through the texture repeat.
        pad = int(np.ceil(3.*sigma))
        return cv2.GaussianBlur(np.pad(tile, pad, mode="wrap"), (2*pad+1, 2*pad+1), sigma)[pad:-pad, pad:-pad]

    if folder.is_dir():
        value = load(folder / "Albedo.jpg")
        relief = load(folder / "Cavity.jpg")
        rough = load(folder / "Roughness.jpg")
        if (folder / "Displacement.jpg").exists():
            bed = load(folder / "Displacement.jpg")
            relief = .59*relief + 1.48*(bed - blur(bed, 24.)) + .29
            value *= np.clip(.51+.95*bed, .70, 1.28)
        if (folder / "FinesAlbedo.jpg").is_file():
            # Pack the recesses with finer silt. Sharpen its small fissures
            # independently so the larger stones keep their rounded profile.
            fines = load(folder / "FinesAlbedo.jpg")
            ao = load(folder / "FinesAO.jpg")
            grit = load(folder / "FinesRoughness.jpg")
            micro = (fines - blur(fines, 4.)) / max(.05, float(fines.mean()))
            weight = np.clip(.64 + 1.5*(relief.mean()-relief) + .58*micro, .15, .95)
            fines *= value.mean()/max(.05, float(fines.mean()))
            value += weight*(fines*np.clip(.94+.67*micro, .55, 1.38)-value)
            relief += weight*(.55*(ao-ao.mean()) + .66*micro - .73*(relief-relief.mean()))
            rough += weight*(grit-rough)
    else:
        folder = ground.parent / "sources/rocky_terrain_02"
        value = load(folder / "Diffuse.png")
        relief = load(folder / "Displacement.png")
        rough = load(folder / "Rough.png")
    # Preserve line work around the pebbles. Derivatives wrap exactly like
    # the material sampler. Broad mounds are already in the graded bed.
    value = np.clip(value / max(value.mean(), .04), .28, 1.7)
    ridge = relief + .17*value
    dy, dx = [2.4*(np.roll(ridge, 1, axis)-np.roll(ridge, -1, axis)) for axis in (0, 1)]
    normal = .5 / np.sqrt(1.+dx*dx+dy*dy)
    light = .5*value*value * (.66+.44*relief)
    return np.rint(255*np.dstack((.5+dx*normal, .5+dy*normal, light, rough))).clip(0, 255).astype("u1")


def detail_pair(stream, path):
    """Write a finished colour/roughness and normal/height/AO pair."""
    with np.load(path, allow_pickle=False) as tile:
        color, relief = tile["color"], tile["relief"]
    size = len(color)
    if (size not in (2048, 4096) or color.shape != (size, size, 4)
            or relief.shape != color.shape or color.dtype != np.uint8 or relief.dtype != np.uint8):
        raise ValueError(f"Expected matching 2K or 4K square RGBA8 maps in {path}")
    mip_chain(stream, color, srgb=True)
    mip_chain(stream, relief)
    return 1 if size == 2048 else 2


def build_surfaces(folder, sources, height, *, roads=None, grass_coverage_min=4, detail_root=None):
    ground = sources.parent / "ground"
    grid = plant_grid(ground)
    rivers = folder / "rivers.bin"
    riparian = grid == 4 and rivers.is_file() and (ground / "gravel").is_dir()
    dunes = sorted((sources.parent / "prototypes/strand/pavement").glob("Aset_rock_*.npz"))
    chips = sorted((ground / "turf/stones").glob("Aset_rock_granite_*.npz")) if grid == 4 else []
    if roads is not None and not riparian:
        raise ValueError("Missing gravel maps or watercourse data for roads")
    levels = None
    # A library can replace a subset of its five ground maps. The other
    # materials keep their original pitch, storage and shader footprint.
    detail = ground / "detail" if detail_root is None else Path(detail_root)
    overrides = {key: detail / (key+".npz") for key, _ in LAYERS if (detail / (key+".npz")).is_file()}
    sheet = detail / "ground_cards.npz"
    cards = sheet.is_file()
    if (overrides or cards) and roads is None:
        raise ValueError("High resolution layers require a complete road surface set")
    with (folder / "surfaces.bin").open("wb") as stream:
        if overrides or cards:
            stream.write((b"TSF7" if cards else b"TSF6") + bytes(4))
        else:
            stream.write(b"TSF5" if roads is not None else b"TSF4" if riparian else b"TSF3" if grid == 4 else b"TSF2")
        mip_chain(stream, overview(folder, height), srgb=True)
        sizes = 0
        for i, (key, tint) in enumerate(LAYERS):
            if key in overrides:
                sizes |= detail_pair(stream, overrides[key]) << (2*i)
                continue

            def tile(name, color=False):
                path = sources / key / (name + ".png")
                image = cv2.imread(str(path), cv2.IMREAD_COLOR if color else cv2.IMREAD_GRAYSCALE)
                if image is None or image.shape[:2] != (1024, 1024):
                    raise ValueError(f"Expected a 1024 square map at {path}")
                return cv2.cvtColor(image, cv2.COLOR_BGR2RGB) if color else image

            color = np.rint(tile("Diffuse", True) * tint).clip(0, 249).astype("u1")
            normal = tile("nor_gl", True)[:, :, :2]
            # GL green points up the image. Our UV basis is +row down.
            normal[:, :, 1] = 255 - normal[:, :, 1]
            rough = tile("Rough")
            cavity = tile("AO")
            relief = tile("Displacement")
            if grid == 4 and key in ("rocky_terrain_02", "leaves_forest_ground"):
                maps = (color, normal, rough, cavity, relief)
                color, normal, rough, cavity, relief = mix_floor(
                    sources, ground, maps, key == "leaves_forest_ground")
            if chips and key == "rocky_terrain_02":
                stamps = []
                for path in chips:
                    with np.load(path) as scan:
                        stamps.append(stone_stamp(scan["vertices"], scan["indices"]))
                color, normal, relief, rough, cavity = gravel_caps(
                    stamps, color, normal, relief, rough, cavity, bed="pasture")
            if key == "sand_03":
                color, normal, relief, rough = wind_ripples(color, normal, relief, rough)
                # Contact in the hollows follows the same parallax hit.
                valley = np.clip((129.-relief.astype("f"))/48., 0., 1.)
                cavity = np.rint(cavity*(1.-.15*valley)).astype("u1")
                if (ground / "sand").is_dir():
                    color, normal, relief, rough, cavity = sand_minerals(
                        ground / "sand", color, normal, relief, rough, cavity)
                if dunes:
                    stamps = []
                    for path in dunes:
                        with np.load(path) as scan:
                            stamps.append(stone_stamp(scan["vertices"], scan["indices"]))
                    color, normal, relief, rough, cavity = gravel_caps(
                        stamps, color, normal, relief, rough, cavity, bed="dune")
            mip_chain(stream, np.dstack((color, rough)), srgb=True)
            mip_chain(stream, np.dstack((normal, relief, cavity)))
        grass_mips(stream, ground / "tufts.png", min_cell=grass_coverage_min)
        if riparian:
            scans = sorted((sources.parent / "prototypes/ford").glob("Aset_rock_granite_*.npz"))
            levels = append_gravel(stream, ground / "gravel", rivers.read_bytes(), scans)
        if roads is not None:
            mip_chain(stream, road_material(ground))
            if cards:
                ground_card_mips(stream, sheet, grass_coverage_min)
            stream.write(roads.atlas().tobytes())
        if overrides or cards:
            stream.seek(4)
            stream.write(sizes.to_bytes(4, "little"))
    stage_scree(folder, ground)
    stage_ground_cards(folder, cards)
    credits = "Terrain layers (Poly Haven, CC0)\n" + "".join(
        f"https://polyhaven.com/a/{key}\n" for key, _ in LAYERS)
    if roads is not None and (ground / "road/source.txt").exists():
        credits += "\nRoad material\n" + (ground / "road/source.txt").read_text(encoding="utf-8") + "\n"
    if overrides:
        credits += "\nDetailed ground layers\n" + "".join(
            f"{key} at {1024 << ((sizes >> (i*2)) & 3)} px\n"
            for i,(key,_) in enumerate(LAYERS) if key in overrides)
        if (detail / "credits.txt").is_file():
            credits += (detail / "credits.txt").read_text(encoding="utf-8").strip() + "\n"
    if (ground / "sand").is_dir():
        source = ground / "sand/credits.txt"
        credits += "\nSand minerals\n" + (source.read_text(encoding="utf-8").strip()
            if source.is_file() else "Local sand scans from crest, lag and fines") + "\n"
    if dunes:
        credits += "\nLocal Quixel Megascans dune impressions (separate asset terms)\n"
        credits += "".join(p.stem + "\n" for p in dunes)
    if (ground / "wild_albedo.jpg").is_file():
        attribution = ground / "wild_credits.txt"
        credits += "\nGrass sprites\n" + (attribution.read_text(encoding="utf-8").strip()
            if attribution.is_file() else "Local wild_albedo.jpg and wild_opacity.jpg") + "\n"
    if grid == 4:
        credits += "https://polyhaven.com/a/forest_ground_04\n"
        attribution = ground / "plants_credits.txt"
        credits += "\nUnderstory sprites\n" + (attribution.read_text(encoding="utf-8").strip()
            if attribution.is_file() else ", ".join(EXTRA_PLANTS)) + "\n"
        if (ground / "pasture_scans.png").is_file():
            credits += "Meadow plants from local Quixel Megascans rbEla, rbdoo and qmBrl billboards.\n"
        if (ground / "grassland.png").is_file():
            credits += "Meadow silhouettes from the local grassland.png sprite sheet.\n"
        if (ground / "marram.png").is_file():
            credits += "Beach grass from the local marram.png sprite sheet.\n"
        turf = ground / "turf"
        if turf.is_dir():
            attribution = turf / "credits.txt"
            credits += "\nTurf surfaces\n" + (attribution.read_text(encoding="utf-8").strip()
                if attribution.is_file() else "Local wild, moss and thatch sets") + "\n"
            for name in ("carpet", "tufts", "sprigs"):
                if (turf / name).is_dir():
                    credits += f"Local moss {name} atlas, 25 cm scan area. See turf source credits.\n"
            if (turf / "forbs.png").is_file():
                credits += "Local forbs.png meadow albedo.\n"
            credits += "".join(p.stem + "\n" for p in chips)
    if riparian:
        credits += "\nLocal Quixel Megascans bank materials (separate asset terms)\n"
        credits += "Ground Gravel omChD0, omCin0 and River Debris pfijbfp0\n"
    write(folder.parent / "credits/ground.txt", credits)
    return levels
