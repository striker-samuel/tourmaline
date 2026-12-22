"""Pack four scanned ground objects into one footprint-preserving RGBA sheet.

Example: python tools/island_ground_cards.py albedo.tga opacity.tga detail/ground_cards.npz
Orient leaves with stems toward the top and the rib roughly vertical.
"""
import argparse
from pathlib import Path

import cv2
import numpy as np


def _find_midrib(solid):
    """Estimate the stem and distal tip in the silhouette, returning x per row."""
    h = solid.shape[0]
    # At our standard 240 px size, opening removes slender stems but
    # retains the blade. Reject wider lobes, notches and serrated edges.
    kernel = cv2.getStructuringElement(cv2.MORPH_ELLIPSE, (17, 17))
    body = cv2.morphologyEx(solid, cv2.MORPH_OPEN, kernel,
                            borderType=cv2.BORDER_CONSTANT, borderValue=0)
    _, labels, stats, _ = cv2.connectedComponentsWithStats(solid-body)
    for k in np.argsort(-stats[1:, 3], kind="stable")+1:
        _, top, dx, dy, _ = stats[k]
        if dy < 34 or top > .25*h or dx > .63*dy or top+dy > .57*h:
            continue
        row, col = np.nonzero(labels == k)
        slope, origin = np.polyfit(row, col, 1)
        if np.ptp(col-slope*row) > 8:
            continue
        joint = int(top+dy-1)
        mid = origin+slope*joint
        # Prefer the farthest lobe, breaking near ties toward the stem axis.
        y, x = np.nonzero(solid)
        tip = np.argmax(y - .11*np.abs(x-(origin+slope*y)))
        if y[tip] < joint+.31*h:
            break
        rib = (x[tip]-mid)/(y[tip]-joint)
        if abs(rib) > .68:
            break
        rows = np.arange(h)-joint
        axis = mid+np.where(rows < 0, slope, rib)*rows
        # A stem narrower than a single mip texel must not alternate sides
        # of the central boundary, or small sections break off at distance.
        count = np.bincount(row, minlength=h)
        sums = np.bincount(row, weights=col, minlength=h)
        axis[count > 0] = sums[count > 0]/count[count > 0]
        return axis, count > 0
    return None


def _align_midrib(card):
    """Align a distinct upper petiole and distal tip to the model's central fold."""
    h = card.shape[0]
    alpha = card[..., 3]
    solid = (np.rint(alpha*255) >= 97).astype("u1")
    fit = _find_midrib(solid)
    if fit is None:
        return card
    axis, stem = fit
    # Keep each wing within the original gutter. Use spare height to
    # retain area before stretching the narrower wing, and avoid extreme
    # deformation in ambiguous cases. Work in premultiplied linear RGB.
    y, x = np.nonzero(alpha > 0)
    delta = x-axis[y]
    extent = np.array([-delta.min(), delta.max()])
    mass = np.bincount((delta >= 0).astype("i"), weights=alpha[y, x], minlength=2)
    if np.min(extent) < 1 or mass.min() < 1:
        return card
    limit = 119.5/extent
    scale = np.minimum(1., limit)
    height = min(240, round(h*mass.sum()/(scale @ mass)))
    deficit = max(0., mass.sum()*h/height-scale @ mass)
    side = np.argmax(limit)
    scale[side] = min(limit[side], scale[side]+deficit/mass[side])
    if scale.min() < .70 or scale.max() > 1.4:
        return card
    u = np.arange(240)-119.5
    v = (np.arange(height)+.5)*h/height-.5
    center = np.interp(v, np.arange(h), axis)
    sx = center[:, None] + u/np.where(u < 0, scale[0], scale[1])
    sy = np.broadcast_to(v[:, None], sx.shape)
    aligned = cv2.remap(card, sx.astype("f"), sy.astype("f"), cv2.INTER_LINEAR)
    # Retain two central stem texels until the first mip. Keep subpixel
    # coverage at the edges and do not invent colour over background.
    thin = stem[np.rint(v).astype(int)]
    strip = aligned[:, 119:121]
    a = strip[..., 3]
    gain = np.maximum(1., .95 / np.maximum(.2, a))
    strip *= np.where(thin[:, None] & (a > .2), gain, 1.)[..., None]
    # Reject cut stems and remove isolated subpixel spikes without
    # stripping the antialiased edge from the connected silhouette.
    opaque = (np.rint(aligned[..., 3]*255) >= 97).astype("u1")
    n, ids, areas, _ = cv2.connectedComponentsWithStats(opaque)
    if n < 2 or abs(int(opaque.sum())-int(solid.sum())) > .035*solid.sum():
        return card
    if n > 2:
        main = (ids == 1+np.argmax(areas[1:, 4])).astype("u1")
        if opaque.sum()-main.sum() > 12:
            return card
        fringe = cv2.dilate(main, np.ones((3, 3), "u1"))
        aligned[(fringe == 0) | (opaque > main)] = 0
    return aligned


def pack(color, mask):
    """Fit the four largest disconnected silhouettes to padded 256 px cells."""
    if (mask.ndim != 2 or color.shape != mask.shape + (3,) or
            color.dtype != np.uint8 or mask.dtype != np.uint8):
        raise ValueError("Expected matched RGB8 and L8 arrays")
    n, labels, stats, _ = cv2.connectedComponentsWithStats((mask >= 64).astype("u1"))
    ids = np.argsort(-stats[1:, 4], kind="stable")[:4]+1
    if n < 5 or stats[ids[-1], 4] < mask.size*.003:
        raise ValueError("Expected four separate silhouettes in the opacity sheet")
    result = np.zeros((512, 512, 4), dtype="u1")
    for j, index in enumerate(ids):
        x, y, w, h = stats[index, :4]
        region = np.s_[y:y+h, x:x+w]
        a = (mask[region].astype("f")/255.) * (labels[region] == index)
        src = np.dstack(((color[region].astype("f")/255.)**2.2 * a[..., None], a))
        # Leave at least eight transparent texels around every cell at mip zero.
        scale = 240./max(w, h)
        dx, dy = max(1, round(w*scale)), max(1, round(h*scale))
        reduced = cv2.resize(src, (dx, dy), interpolation=cv2.INTER_AREA)
        reduced = _align_midrib(reduced)
        dy, dx = reduced.shape[:2]
        s = 256*(j % 2)+(256-dx)//2
        t = 256*(j // 2)+(256-dy)//2
        rgb = reduced[:, :, :3] / np.maximum(1.e-6, reduced[:, :, 3:])
        reduced[:, :, :3] = np.clip(rgb, 0., 1.)**(1./2.2)
        result[t:t+dy, s:s+dx] = np.rint(reduced*255).astype("u1")
    return result


def main():
    from PIL import Image
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("color", type=Path)
    parser.add_argument("mask", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    with Image.open(args.color) as rgb, Image.open(args.mask) as alpha:
        sheet = pack(np.asarray(rgb.convert("RGB")), np.asarray(alpha.convert("L")))
    args.output.parent.mkdir(exist_ok=True, parents=True)
    np.savez_compressed(args.output, rgba=sheet)


if __name__ == "__main__":
    main()
