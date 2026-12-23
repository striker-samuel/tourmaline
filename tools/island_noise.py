"""Shared deterministic world noise for island masks and landforms."""
import numpy as np

# A single lattice for the entire island. The shortest repeat (1024 *
# 45 metres) is wider than the map. Sample in world space so neighbouring
# tiles and partial repaints agree, even across negative coordinates.
_LATTICE = np.random.default_rng(4137).uniform(-1, 1, (1024, 1024)).astype("f")


def noise(u, v):
    u, v = np.asarray(u), np.asarray(v)
    i, j = np.floor(u).astype("i"), np.floor(v).astype("i")
    x, z = (u - i).astype("f"), (v - j).astype("f")
    x = x*(x*(3 - 2*x))
    z = z*(z*(3 - 2*z))
    a, b = i & 1023, (i + 1) & 1023
    c, d = j & 1023, (j + 1) & 1023
    return ((_LATTICE[c, a] * (1-x) + _LATTICE[c, b] * x) * (1-z)
            + (_LATTICE[d, a] * (1-x) + _LATTICE[d, b] * x) * z)


def periodic_cubic(points, size, strike=0):
    """Expand a small lattice into a periodic sheet with an integer shear.

    Compute cubic weights at the actual sample position. The 1/32-cell
    steps in cv2.remap show up as regular lines when a broad height band
    is differentiated for a normal map. Keep the same cubic kernel so
    the existing fractures stay in place.
    """
    def blend(t, left, a, b, right):
        # Hermite form of the cubic kernel with coefficient -0.75.
        start = .75 * (b-left)
        end = .75 * (right-a)
        delta = b-a
        return a + t*(start + t*(3.*delta - 2.*start - end + t*(start + end - 2.*delta)))

    ny, nx = points.shape
    axis = np.arange(size, dtype='f') / size
    v = ny*axis
    j = np.floor(v).astype('i')
    # Crossing the top of a sheared sheet advances u by 'strike'
    # lattice cells. Undo that shift on the wrapped control rows.
    def row(k):
        turn, iy = np.divmod(j+k, ny)
        ix = np.arange(nx) - strike*turn[:, None]
        return points[iy[:, None], ix % nx]

    rows = blend((v-j)[:, None].astype('f'), *(row(k) for k in (-1, 0, 1, 2)))
    result = np.empty((size, size), dtype='f')
    # The shear couples the row to the horizontal phase. Work in strips
    # to bound the integer index and spline scratch for large sheets.
    for y in range(0, size, 128):
        r = slice(y, y+128)
        u = nx*axis + strike*axis[r, None]
        i = np.floor(u).astype('i')
        result[r] = blend((u-i).astype('f'), *(np.take_along_axis(rows[r], (i+k) % nx, axis=1)
                                               for k in (-1, 0, 1, 2)))
    return result
