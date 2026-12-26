"""Transfer erosion detail from a 16-bit World Machine build to Snow Island."""
from pathlib import Path

import cv2
import numpy as np


def _ease(value):
    t = np.clip(value, 0., 1.)
    return t*t*(3.-2.*t)


def _codes(height):
    return np.rint((height+512.)*(65535./5120.)).clip(0, 65535).astype("u2")


def export_seed(path, height):
    """One linear 16-bit raster in the same orientation as the island height tiles."""
    if Path(path).suffix.lower() != ".png" or not cv2.imwrite(str(path), _codes(height)):
        raise ValueError("Choose a writable .png for the erosion seed")


def _read(path, shape):
    image = cv2.imread(str(path), cv2.IMREAD_UNCHANGED)
    if image is None or image.shape != shape or image.dtype != np.uint16:
        raise ValueError(f"{path} must be a {shape[1]} by {shape[0]} 16-bit grayscale heightfield")
    return image


def transfer(height, seed, output, protected, route, sea, *, region=None, span=40000.):
    """Transfer local cuts and alluvium without the export's basin-wide shift.

    The seed includes river cuts and graded roads. Reject stale or misregistered
    input before writing anything. Distances and filter widths are in metres.
    A region is one (X, Z, radius) circle or a sequence of circles. Merge
    overlapping selections before feathering so a gully crosses them once.
    """
    from island_population import route_clearance

    if not np.array_equal(_read(seed, height.shape), _codes(height)):
        raise ValueError("Erosion seed differs from the graded ground. Export a fresh seed")
    target = _read(output, height.shape).astype("f")*(5120./65535.)-512.
    # Catch inverted rows and wrong extents. A normal erosion export retains
    # the main divides, even when it displaces substantial amounts of rock.
    if not np.corrcoef(height[::8, ::8].ravel(), target[::8, ::8].ravel())[0, 1] > .94:
        raise ValueError("Erosion does not match the island. Check row order, extent and scale")
    pitch = span/len(height)
    axis = (np.arange(len(height), dtype="f")+.5)*pitch-span*.5
    free = height > sea+12.
    if protected is not None:
        free &= protected < .01
    if region is not None:
        circles = np.atleast_2d(np.asarray(region, dtype=float))
        if (circles.ndim != 2 or circles.shape[1] != 3 or len(circles) == 0
                or not np.isfinite(circles).all() or np.any(circles[:, 2] <= 0.)):
            raise ValueError("Each erosion region needs a finite centre and positive radius")
        selected = np.zeros_like(free)
        for x, z, radius in circles:
            left, right = np.searchsorted(axis, [x-radius, x+radius])
            top, bottom = np.searchsorted(axis, [z-radius, z+radius])
            selected[top:bottom, left:right] |= (
                (axis[left:right]-x)**2 + (axis[top:bottom, None]-z)**2 < radius**2)
        free &= selected
    j, i = np.nonzero(free)
    free[j, i] &= route_clearance(axis[i], axis[j], route) > 135.
    # Keep two extra grid cells for interpolation at roads and water edges.
    clearance = cv2.distanceTransform(free.astype("u1"), cv2.DIST_L2, 5)*pitch
    weight = _ease((clearance-2.*pitch)/130.) * _ease((height-sea-12.)/75.)
    # Broad cuts define the drainage direction but must not move the shoreline
    # or flatten ridges. Retain more of the shorter gullies and fan edges.
    change = target-height
    local = cv2.GaussianBlur(change, (0, 0), 52./pitch)
    basin = cv2.GaussianBlur(change, (0, 0), 192./pitch)
    relief = .51*(change-local) + .16*(local-basin)
    delta = weight*14.*np.tanh(relief/14.)
    height += delta
    return delta


if __name__ == "__main__":
    import argparse
    from tempfile import TemporaryDirectory
    from forest_descent import graded_ground, read
    from island_roads import Roads

    parser = argparse.ArgumentParser(description="Export a graded island seed for erosion")
    parser.add_argument("--base", required=True, type=Path, help="Snow Island source directory")
    parser.add_argument("--out", required=True, type=Path, help="New grayscale PNG")
    parser.add_argument("--roads", type=Path, help="Match the routes used by forest_descent.py")
    parser.add_argument("--dry-valleys", action="store_true")
    args = parser.parse_args()
    if args.out.exists():
        parser.error("Choose a new seed destination")
    if args.dry_valleys and args.roads:
        parser.error("Roads require river valleys")
    roads = Roads.load(args.roads) if args.roads else None
    route = read(args.base/"zones.json")["descent"]
    terrain = args.base/"terrain"
    sea = read(terrain/"world.effects").get("waterLevel", 29.)
    # Carving writes its water ribbons. Keep the input project untouched.
    with TemporaryDirectory() as work:
        height, *_ = graded_ground(terrain, route, waterways=not args.dry_valleys, roads=roads,
                                   sea=sea, water_out=Path(work))
        export_seed(args.out, height)
