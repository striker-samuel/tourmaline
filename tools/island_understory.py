"""Author three ground-cover quadrants from local paired plant scans.

Run before island_materials.build_surfaces. Inputs are RGB/opacity JPGs
from the same named atlas. Keeps the original scan images out of the
source tree. Only the resulting linear-filtered cutouts go in the cook.
"""
import argparse
from pathlib import Path

import cv2
import numpy as np


def components(mask):
    """Separate the stems at quarter scale, largest silhouettes first."""
    small = cv2.resize(mask, (mask.shape[1]//4, mask.shape[0]//4), interpolation=cv2.INTER_AREA)
    solid = cv2.dilate((small >= 70).astype("u1"), np.ones((3, 3), "u1"))
    _, labels, stats, _ = cv2.connectedComponentsWithStats(solid)
    for i in np.argsort(-stats[:, 4]):
        if not i or stats[i, 4] < small.size * .003:
            continue
        x, y, w, h = stats[i, :4]
        region = np.s_[4*y:4*(y+h), 4*x:4*(x+w)]
        hull = cv2.resize(labels[y:y+h, x:x+w], (4*w, 4*h), interpolation=cv2.INTER_NEAREST)
        yield region, mask[region] * (hull == i)


def parts(folder, key, required):
    files = list(folder.glob(key + "_*K_Opacity.jpg"))
    if len(files) != 1:
        raise ValueError(f"Expected one opacity scan for {key}")
    colour_path = files[0].with_name(files[0].name.replace("_Opacity", "_Albedo"))
    rgb = cv2.imread(str(colour_path))
    mask = cv2.imread(str(files[0]), cv2.IMREAD_GRAYSCALE)
    if rgb is None or mask is None or rgb.shape[:2] != mask.shape or any(n % 4 for n in mask.shape):
        raise ValueError(f"Unmatched plant pair for {key}")
    images = []
    for region, cut in components(mask):
        # Use premultiplied linear colour for both reduction and rotation.
        a = cut.astype("f") / 255
        data = (rgb[region].astype("f") / 255) ** 2.2 * a[..., None]
        scale = min(1., 720. / cut.shape[0])
        images.append(cv2.resize(np.dstack((data, a)), None, fx=scale, fy=scale,
                                 interpolation=cv2.INTER_AREA))
        if len(images) == required:
            return images
    raise ValueError(f"Expected {required} independent stems for {key}")


def compose(sprites, *, crown=False):
    """Plant several leaves on a common ground plane with varied inclinations."""
    tile = np.zeros((512, 512, 4), "f")
    for image, x, height, angle, width, tint in sprites:
        h, w = image.shape[:2]
        roots = np.nonzero(image[int(h*.94):, :, 3] > .16)[1]
        if not len(roots):
            raise ValueError("Unrooted cutout")
        # A quad spans ~twice its height. Compensate for that aspect
        # while rotating around the foot of the leaf in world space.
        t = np.deg2rad(angle)
        c, s = np.cos(t), np.sin(t)
        rot = np.array([[.5*c*width, -.5*s], [s*width, c]]) * (height / h)
        m = np.column_stack((rot, np.array([256 + x, 504]) - rot @ [np.median(roots), h-1]))
        layer = cv2.warpAffine(image, m, (512, 512), flags=cv2.INTER_LINEAR)
        layer[:, :, :3] *= tint
        tile = layer + tile * (1.-layer[:, :, 3:])
    if crown:
        # A photograph can contain a row of unrelated roots. Gather
        # them into one crown before the mip chain is built. Keep the
        # sprite plane affine to avoid a crease along its triangle seam.
        y, x = np.indices(tile.shape[:2], dtype="f")
        t = np.clip((.945 - y/512.) * 1.53, 0., 1.)
        w = t*t*(3.-2.*t)
        x = 255.5 + (x-255.5)/(.11+1.07*w)
        tile = cv2.remap(tile, x, y, cv2.INTER_LINEAR)
        tile[:, :, :3] *= (.23 + 1.15*w[:, :, None])
    tile[:5] = tile[-5:] = tile[:, :5] = tile[:, -5:] = 0.
    a = tile[:, :, 3:]
    tile[:, :, :3] = np.maximum(0, tile[:, :, :3] / np.maximum(a, .0001)) ** (1/2.2)
    return np.rint(255*tile).clip(0, 255).astype("u1")


def meadow_billboards(tall, clumps, flowers, ground):
    """Pack the rbEla, rbdoo and qmBrl billboards for the meadow material.

    The archives share generic filenames. Keep each colour and opacity
    pair in its own directory, separate from the near-mesh UV textures.
    """
    def cutouts(folder, bounds):
        color = cv2.imread(str(folder / "Billboard_4K_Albedo.jpg"))
        alpha = cv2.imread(str(folder / "Billboard_4K_Opacity.jpg"), cv2.IMREAD_GRAYSCALE)
        if (color is None or alpha is None or alpha.shape != (4096, 4096)
                or color.shape[:2] != alpha.shape):
            raise ValueError(f"Expected matching 4K grass billboard maps in {folder}")
        for x0, y0, x1, y1 in bounds:
            cut = alpha[y0:y1, x0:x1]
            y, x = np.nonzero(cut >= 64)
            if not len(x):
                raise ValueError(f"Empty grass billboard in {folder}")
            region = np.s_[y0 + y.min():y0 + y.max()+1, x0 + x.min():x0 + x.max()+1]
            a = alpha[region].astype("f") / 255.
            rgb = (color[region].astype("f") / 255.)**2.2 * a[..., None]
            data = np.dstack((rgb, a))
            # Prefilter the fine stems before the final rotation.
            scale = min(1., 600. / len(a))
            yield cv2.resize(data, None, fx=scale, fy=scale, interpolation=cv2.INTER_AREA)

    stems = list(cutouts(tall, [(0, 0, 2400, 1460), (0, 2770, 2320, 4096),
                                (2460, 0, 4096, 1460), (2600, 2770, 4096, 4096)]))
    grass = list(cutouts(clumps, [(0, 930, 2330, 1690), (0, 3280, 2330, 4096)]))
    cards = []
    for i, lean in enumerate((1, -1)):
        cards.append(compose([
            (stems[i], 2*lean, 464, -3*lean, .88, (.86, 1., 1.14)),
            (stems[i+2], 19*lean, 391, 13*lean, 1.12, (1., 1.06, 1.25)),
            (grass[1-i], -13*lean, 263, 0, .47, (1., 1.21, 1.31)),
            (grass[i], 4*lean, 176, 0, .69, (.92, 1.10, 1.02))], crown=True))
    short, = cutouts(clumps, [(0, 0, 1230, 919)])
    flower, = cutouts(flowers, [(1080, 1365, 3040, 2280)])
    low = compose([(short, 2, 420, 1, 1.24, (1.1, 1.39, 1.35)),
                   (short[:, ::-1], -16, 377, -4, 1.13, (1., 1.35, 1.5)),
                   (grass[1], 21, 245, 1, .53, (.89, 1.2, 1.14)),
                   (grass[0], -3, 210, 0, .64, (.82, 1., .94))], crown=True)
    bloom = compose([(grass[1], 0, 169, 0, .72, (.74, .83, .77)),
                     (flower, 0, 470, 0, .69, (1., 1., 1.))], crown=True)
    dest = ground / "pasture_scans.png"
    if not cv2.imwrite(str(dest), np.vstack((np.hstack((cards[0], low)),
                                             np.hstack((bloom, cards[1]))))):
        raise OSError(dest)


def author(source, ground):
    # The recipes target individual atlas layouts, not collections of
    # interchangeable loose files. Reject missing pairs before writing.
    counts = dict(olcfP=2, pjvez=3, pjAfU=2, olzlK=2, qk1khda=4, qk1knya=4,
                  qcihF=1, qcihU=2, kinis=2, okqoB=2, qhetk=1, qidhP=1,
                  pgfgz=3, pgimD=2)
    library = {name: parts(source, name, n) for name, n in counts.items()}

    def plant(name, i, x, h, angle=0, width=1., tint=(1., 1., 1.)):
        return library[name][i], x, h, angle, width, tint

    def save(kind, tiles):
        atlas = np.vstack((np.hstack(tiles[:2]), np.hstack(tiles[2:])))
        path = ground / (kind+".png")
        if not cv2.imwrite(str(path), atlas):
            raise OSError(path)

    ground.mkdir(exist_ok=True, parents=True)
    # Photographed short grasses fill the roots beneath individual
    # seed heads. Leave irregular gaps between side shoots.
    pasture = []
    for i in range(4):
        group = [plant("qhetk", 0, (i-2)*18, 395+i*21, (i-1)*11, 1.26,
                       (1.24, 1.67, 1.84)),
                 plant("olcfP", i%2, -48, 225, -13, .92),
                 plant("olcfP", (i+1)%2, 63, 180+i*12, 21, .85)]
        if i % 2:
            group.append(plant("okqoB", i//2, -3, 464, -6, 1.42))
        pasture.append(compose(group))
    save("pasture", pasture)

    fern = []
    for i in range(4):
        dry = (.46, .54, 1.16) if i == 2 else (.82, .76, .74)
        group = []
        if i != 3:
            for j, angle in enumerate((-59, 49, -19, 34, -42)):
                key = ["pjvez", "pjAfU", "olzlK"][(i+j) % 3]
                h = (381, 398, 437, 334, 300)[j]
                turn = (angle + i*8) * (1 if i != 1 else -1)
                group.append(plant(key, j % counts[key], turn*.17, h, turn, .90, dry))
        for j in range(7):
            key = "qk1khda" if j % 2 else "qk1knya"
            scale = 1.35 if i == 3 else .85
            group.append(plant(key, (j+i)%4, (j-3)*29, scale*(116+37*((j+i)%4)),
                               (j-3)*12, .95, (.66, .72, .67)))
        fern.append(compose(group))
    save("forest", fern)

    verge, reeds = [], []
    for i in range(4):
        group = [plant("okqoB", i%2, -74, 339+i*32, -14),
                 plant("okqoB", 1-i%2, 67, 315+i*22, 23)]
        if i == 3:
            group += [plant("pgfgz", 1, -28, 357, -12), plant("pgimD", 1, 26, 420, 5)]
        elif i == 1:
            group.append(plant("qidhP", 0, 5, 394, -6, .84))
        group.append(plant("qhetk", 0, 0, 177+i*22, -9, 1.35, (1., 1.13, 1.45)))
        verge.append(compose(group))
        key = ("qcihU", "kinis", "qcihF", "kinis")[i]
        reeds.append(compose([plant(key, 0, 0, 467, i*5-6, 1.35),
                              plant("qcihU", 1, -57, 275, -24),
                              plant("kinis", 1, 65, 328, 18)]))
    save("verge", verge)
    save("wetland", reeds)
    (ground / "plants_credits.txt").write_text(
        "Local Quixel Megascans plant atlas pairs, albedo and opacity\n" +
        ", ".join(sorted(library)) + "\n", encoding="utf-8")


def author_mesh_materials(source, target, *, directx_normals=True, atlases=None):
    """Match the original LOD0 UVs to the corresponding cutout/PBR maps."""
    if atlases is None:
        atlases = {"BlackOxalis": "BlackOxalis", "ForestFern": "ForestFern"}
    for atlas, prefix in atlases.items():
        folder = target / atlas
        folder.mkdir(parents=True, exist_ok=True)

        def fetch(kind, mode):
            path = source / f"{prefix}_4K_{kind}.jpg"
            image = cv2.imread(str(path), mode)
            if image is None or image.shape[:2] != (4096, 4096):
                raise ValueError(f"Unmatched mesh atlas at {path}")
            return image

        # Preserve transparent colour in the gutters to avoid black rims.
        # The engine's texture cooker builds the full mip chain.
        for slot, kind, mode in (("Diffuse", "Albedo", cv2.IMREAD_COLOR),
                                 ("Alpha", "Opacity", cv2.IMREAD_GRAYSCALE),
                                 ("nor_gl", "Normal", cv2.IMREAD_COLOR),
                                 ("Rough", "Roughness", cv2.IMREAD_GRAYSCALE)):
            img = fetch(kind, mode)
            if slot == "nor_gl" and directx_normals:
                img[:, :, 1] = 255 - img[:, :, 1]
            tile = cv2.resize(img, (2048, 2048), interpolation=cv2.INTER_AREA)
            if not cv2.imwrite(str(folder / (slot + ".png")), tile):
                raise OSError(folder)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("ground", type=Path)
    parser.add_argument("--mesh-scans", type=Path, help="Paired source maps for LOD0 plants")
    parser.add_argument("--gl-normals", action="store_true", help="Source normal maps are Y-up")
    parser.add_argument("--meadow-billboards", type=Path, nargs=3, metavar=("TALL", "CLUMPS", "FLOWERS"),
                        help="Billboard directories for rbEla, rbdoo and qmBrl")
    args = parser.parse_args()
    author(args.source, args.ground)
    if args.meadow_billboards:
        meadow_billboards(*args.meadow_billboards, args.ground)
    if args.mesh_scans:
        author_mesh_materials(args.mesh_scans, args.ground.parent / "sources",
                              directx_normals=not args.gl_normals)
