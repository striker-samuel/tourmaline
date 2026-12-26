"""Prepare alpine rock prototypes with settled snow in their own UV atlases.

Run after island_prototypes.py. Each Alpine_*.npz is a single open scan
with authored, non-overlapping UVs. Geometry retains its source UVs for
the normal/roughness bake and Tourmaline builds the LODs and meshlets.
"""
from pathlib import Path
import argparse

import cv2
import numpy as np
from scipy.ndimage import distance_transform_edt
from scipy.spatial import cKDTree


def unit(v):
    return v / np.maximum(np.linalg.norm(v, axis=-1, keepdims=True), 1.e-10)


def smooth(lo, hi, x):
    t = np.clip((x-lo)/(hi-lo), 0., 1.)
    return t*t*(3.-2.*t)


def frost_weight(position, normal, grain):
    """Catch snow on upward facets, interrupted by rough, exposed edges."""
    x, y, z = position.T
    wind = .081*np.sin(21*x + 7*z + 12*y) + .065*np.cos(41*y - 14*z)
    return smooth(.23, .62, normal[:, 1]+wind+.48*grain)


def backing(vertices, indices, *, rooted=False, taper=False):
    """Thicken an open face inward, tapering to a narrow lip at the edge.

    The two sides share a UV atlas. Mirroring across a vertical face keeps
    the direction of gravity, so snow remains on the ledges on both sides.
    Scans open only on the underside stay open and are buried at placement.
    """
    t = indices.reshape(-1, 3)
    v = vertices.copy()
    point, to_point = np.unique(v[:, :3], return_inverse=True, axis=0)
    to_point = to_point.ravel()
    faces = to_point[t]
    area = np.cross(point[faces[:, 1]]-point[faces[:, 0]], point[faces[:, 2]]-point[faces[:, 0]])
    direction = unit(area.sum(axis=0))
    if abs(direction[1]) > .8:
        return v, indices
    edges = np.vstack([t[:, [a, b]] for a, b in ((0, 1), (1, 2), (2, 0))])
    undirected = np.sort(to_point[edges], axis=1)
    _, first, n = np.unique(undirected, return_index=True, return_counts=True, axis=0)
    boundary = edges[first[n == 1]]
    rim = np.unique(to_point[boundary])
    if not len(rim):
        return v, indices
    inward = unit(direction * np.array([1., 0., 1.]))
    if np.linalg.norm(inward) < .9:
        return v, indices
    reach = cKDTree(point[rim]).query(point)[0]
    # A finite return avoids collapsing triangles with three rim vertices.
    thickness = .008 + .29 * (1.-np.exp(-reach*12.))
    back = point-thickness[:, None]*inward
    doubled = np.vstack([v, v])
    doubled[len(v):, :3] = back[to_point]
    doubled[:, :3] -= (doubled[:, :3].max(axis=0)+doubled[:, :3].min(axis=0))*.5
    doubled[:, 1] -= doubled[:, 1].min()
    if rooted:
        # Stand an inclined cliff slightly more upright. Flare along
        # and across the bedding plane below the exposed shoulder. The
        # crest stays narrow, without mirroring the profile at the ends.
        p = doubled[:, :3]
        high = max(p[:, 1].max(), 1.e-6)
        level = p[:, 1:2]/high
        lean = np.clip(direction[1]/np.linalg.norm(direction[::2]), -.94, .94)
        p += (p[:, 1:2]-.5*high) * (.48*lean) * inward
        depth = (p @ inward)[:, None]
        p += depth * (.88-1.28*level)*inward
        p += (.54-level)*(.14*high)*inward
        strike = np.array([inward[2], 0., -inward[0]])
        p += (p @ strike)[:, None] * (.76*(.43-level))*strike
        if taper:
            # On isolated ribs the cut ends of a wall scan can project
            # over the ground like wings. Drop both faces together before
            # rebuilding normals. The crest and centre of the rib stay put.
            across = np.abs(p @ strike)
            edge = np.clip((across / max(across.max(), 1.e-6) - .40) / .60, 0., 1.)
            p[:, 1] *= np.exp(-.84 * edge*edge * (3.-2.*edge))
    left, right = boundary.T
    tt = np.vstack([t, t[:, ::-1]+len(v),
                    np.column_stack([right, left, left+len(v)]),
                    np.column_stack([left+len(v), right+len(v), right])])
    a, b, c = doubled[tt][:, :, :3].transpose(1, 0, 2)
    face_normal = np.cross(b-a, c-a)
    # Share smoothed normals across atlas seams, with a crease along the rim.
    mapping = np.r_[to_point, to_point+len(point)]
    summed = np.zeros((2*len(point), 3), "f")
    for k in range(3):
        np.add.at(summed, mapping[tt[:, k]], face_normal)
    normals = unit(summed[mapping])
    valid = np.linalg.norm(normals, axis=1) > .5
    doubled[valid, 3:6] = normals[valid]
    return doubled, tt.ravel()


def fit_rock_tile(points, faces, uv, repeats=18.):
    """Fit a repeating tile to the stretched reverse side of a cliff scan.

    Preserve the original islands and their orientation. The local step
    chooses a rotation per triangle. The global step reconciles the three
    corners with their neighbours using an area-weighted least squares fit.
    Return any remaining foldovers or long smears for a separate edge chart.
    """
    from scipy.sparse import coo_matrix, eye
    from scipy.sparse.linalg import splu

    a, b, c = points.astype(float)[faces].transpose(1, 0, 2)
    u, w = b-a, c-a
    length = np.linalg.norm(u, axis=1)
    area = np.linalg.norm(np.cross(u, w), axis=1)
    use = (length > 1.e-10) & (area > 1.e-14)
    if not use.any():
        return uv.copy(), np.zeros(len(faces), bool)
    length, area = length[use], area[use]
    x = (w[use]*u[use]).sum(axis=1)/length
    # The local triangle has vertices (0,0), (length,0), (x,area/length).
    # Two sparse rows differentiate a vertex attribute along its axes.
    dx = np.stack((-1/length, 1/length, np.zeros_like(x)), axis=1)
    dy = np.stack((x-length, -x, length), axis=1)/area[:, None]
    row = np.arange(2*len(area)).repeat(3)
    col = np.repeat(faces[use], 2, axis=0).ravel()
    grad = coo_matrix((np.stack((dx, dy), axis=1).ravel(), (row, col)),
                      shape=(2*len(area), len(uv))).tocsr()
    adjoint = grad.multiply(area.repeat(2)[:, None]).T.tocsc()
    # A weak pin to the old UVs removes each island's free translation.
    pin = 5.e-5
    solve = splu((adjoint @ grad + pin*eye(len(uv), format="csc")).tocsc()).solve
    result = uv.astype(float)
    jacobian = grad @ result
    sign = np.where(np.linalg.det(jacobian.reshape(-1, 2, 2)) < 0., -1., 1.)
    for _ in range(8):
        x = jacobian[::2, 0]+sign*jacobian[1::2, 1]
        y = jacobian[::2, 1]-sign*jacobian[1::2, 0]
        scale = repeats/np.maximum(np.hypot(x, y), 1.e-10)
        target = np.stack((x, y, -sign*y, sign*x), axis=1)*scale[:, None]
        result = solve(adjoint @ target.reshape(-1, 2) + pin*uv)
        jacobian = grad @ result
    # For singular values s >= t, (s*s+t*t)/(s*t) exceeds 4.25 at s/t > 4.
    det = sign*np.linalg.det(jacobian.reshape(-1, 2, 2))
    split = np.zeros(len(faces), bool)
    split[use] = (jacobian.reshape(-1, 4)**2).sum(axis=1) > 4.25*det
    return result, split


def rasterize(vertices, indices, size):
    """Interpolate surface position, normal, UV tangent and handedness."""
    coverage = np.zeros((size, size), bool)
    records = np.zeros((size, size, 10), "f")
    for v0, v1, v2 in vertices[indices.reshape(-1, 3)]:
        u, v = v1-v0, v2-v0
        det = u[6]*v[7]-u[7]*v[6]
        if abs(det) < 1.e-10:
            continue
        uv = np.array([v0[6:], v1[6:], v2[6:]])*size-.5
        x0, y0 = np.maximum(0, np.ceil(uv.min(axis=0)).astype(int))
        x1, y1 = np.minimum(size, np.floor(uv.max(axis=0)).astype(int)+1)
        if x1 <= x0 or y1 <= y0:
            continue
        y, x = np.ogrid[y0:y1, x0:x1]
        a = (x-uv[0, 0]) / (size*det)
        b = (y-uv[0, 1]) / (size*det)
        s, t = a*v[7]-b*v[6], b*u[6]-a*u[7]
        keep = (s >= 0) & (t >= 0) & (s+t <= 1.)
        ij = np.nonzero(keep)
        dst = (ij[0]+y0, ij[1]+x0)
        coverage[dst] = True
        records[dst[0], dst[1], :6] = v0[:6]+s[ij][:, None]*u[:6]+t[ij][:, None]*v[:6]
        records[dst[0], dst[1], 6:9] = unit((u[:3]*v[7]-v[:3]*u[7])/det)
        records[dst[0], dst[1], 9] = np.sign(det)
    if coverage.mean() < .08:
        raise ValueError("Alpine scan needs unwrapped UVs in [0,1]")
    return records[coverage], coverage


def samples(base, p, normal, frequency):
    """Project tileable source maps in object space and reorient detail normals."""
    def read(name, option):
        path = base/(name+".png")
        src = cv2.imread(str(path), option)
        if src is None:
            raise ValueError(f"Missing material map {path}")
        return src.astype("f")/255.

    color = read("Diffuse", cv2.IMREAD_COLOR)
    bump = read("nor_gl", cv2.IMREAD_COLOR)
    rough = read("Rough", cv2.IMREAD_GRAYSCALE)
    height = read("Displacement", cv2.IMREAD_GRAYSCALE)
    weights = np.abs(normal)**4
    weights /= np.maximum(weights.sum(axis=1, keepdims=True), 1.e-6)
    packed = np.zeros((len(p), 8), "f")
    for axis, (a, b) in enumerate(((2, 1), (0, 2), (0, 1))):
        uv = p[:, [a, b]] * np.array([frequency, -frequency], "f")
        def fetch(im):
            # OpenCV limits either remap dimension to signed 16-bit sizes.
            coords = uv * np.array(im.shape[1::-1], "f")
            return np.concatenate([cv2.remap(im, part[:, None, :], None, cv2.INTER_LINEAR,
                                             borderMode=cv2.BORDER_WRAP)[:, 0]
                                   for part in np.array_split(coords, 1+len(p)//30000)])

        w = weights[:, axis]
        packed[:, :3] += w[:, None]*fetch(color)
        packed[:, 3] += w*fetch(rough)
        packed[:, 4] += w*fetch(height)
        slope = fetch(bump)*2.-1.
        packed[:, 5+a] += w*slope[:, 2]
        packed[:, 5+b] += w*slope[:, 1]
    return packed


def bake(directory, name, vertices, indices, size=1024):
    records, covered = rasterize(vertices, indices, size)
    p = records[:, :3]
    normal = unit(records[:, 3:6])
    tangent = records[:, 6:9]
    tangent = unit(tangent-(tangent*normal).sum(axis=1, keepdims=True)*normal)
    bitangent = np.cross(normal, tangent)*records[:, 9:10]
    rock = samples(directory/'cliff_side', p, normal, 2.85)
    snow = samples(directory/'snow_02', p, normal, 4.55)
    grain = rock[:, 4]-np.mean(rock[:, 4])
    cap = frost_weight(p, normal, grain+.49*(snow[:, 4]-np.mean(snow[:, 4])))[:, None]
    mineral = rock[:, :3]
    mineral = .32*mineral+.68*mineral.mean(axis=1, keepdims=True)
    mineral *= np.array([1.13, .99, .84], "f")
    powder = np.clip(snow[:, :3]*[1.46, 1.39, 1.33], .5, .99)
    base = mineral + (powder-mineral)*cap
    rough = rock[:, 3:4]*(1.-cap)+(.3+.70*snow[:, 3:4])*cap
    detail = rock[:, 5:]*(1.-cap)*1.5+snow[:, 5:]*cap*.43
    # GL normal maps use positive green toward decreasing image V.
    ts = unit(np.column_stack([np.sum(detail*tangent, axis=1),
                                -np.sum(detail*bitangent, axis=1), np.ones(len(p))]))
    pull = distance_transform_edt(~covered, return_distances=False, return_indices=True)
    target = directory/name
    target.mkdir(exist_ok=True)
    for label, src in (("Diffuse", base), ("Rough", rough), ("nor_gl", .5+.5*ts[:, ::-1])):
        image = np.zeros((size, size, src.shape[1]), "u1")
        image[covered] = np.clip(np.rint(src*255), 0, 255).astype("u1")
        if not cv2.imwrite(str(target/(label+".png")), image[tuple(pull)]):
            raise OSError(target)
    return covered.mean(), cap.mean()


def build(library):
    prototypes = library/"prototypes"
    for path in sorted((*prototypes.glob("Alpine_*.npz"), *prototypes.glob("cornice/Alpine_*.npz"))):
        with np.load(path, allow_pickle=False) as data:
            coverage, cap = bake(library/"sources", path.stem, data["vertices"], data["indices"])
            print(path.stem, "coverage", round(coverage, 3), "snow", round(cap, 3), flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("library", type=Path)
    build(parser.parse_args().library)
