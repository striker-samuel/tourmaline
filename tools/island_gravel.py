"""Cook batches of angular chips and rounded cobbles into a rocky bank.

Inputs are world XZ in metres. The caller supplies both terrain elevations
under the deposit, so every retained stone will straddle the ground both
when the relief mesh is present and when only the coarse grid is drawn.
Output follows island_blade's local-space mesh and metric UV contract.
"""
import numpy as np

from island_blade import _surface, _unit
from island_spall import _quality


def _chip(span, seed):
    """Make two rings with a closed sole and an inclined, broken lip."""
    if not np.isfinite(span) or span <= 0.:
        raise ValueError("Gravel diameters must be positive and finite")
    rng = np.random.default_rng(seed)
    rounded = span > .13
    n = 8 if rounded else 5
    i = np.arange(n)
    theta = (i + rng.uniform(-.074, .074, n)) * (2*np.pi/n)
    aspect = rng.uniform(.68, .92)
    rim = np.column_stack((np.cos(theta), aspect*np.sin(theta)))
    rim *= rng.uniform(.88, 1.08, (n, 1))
    rim *= span/np.linalg.norm(rim[:, None] - rim[None, :], axis=2).max()
    lip = rim * (rng.uniform(.62, .75) if rounded else rng.uniform(.53, .71))
    lip += rng.uniform(-.046, .046, 2)*span
    plan = np.vstack((rim, lip, [[0., 0.]], lip.mean(axis=0)))
    yaw = rng.uniform(0., 2*np.pi)
    c, s = np.cos(yaw), np.sin(yaw)
    plan = plan @ np.array([[c, -s], [s, c]])
    peak = rng.uniform(.26, .41)*span
    h = np.r_[rng.uniform(-.115, .032, n)*span,
              .68*peak + lip @ rng.uniform(-.23, .23, 2), -.46*span, peak]
    k = (i+1) % n
    sole = 2*n

    def strip(a, b):
        return np.vstack([np.c_[i+a, i+b, k+a], np.c_[k+a, i+b, k+b]])

    if rounded:
        # A third ring rounds the shoulders on the larger cobbles only.
        shoulder = 1.067*(.74*plan[:n] + .26*plan[n:sole])
        start = len(plan)
        plan = np.vstack((plan, shoulder))
        h = np.r_[h, .50*h[n:sole]]
        sides = np.vstack((strip(0, start), strip(start, n)))
    else:
        sides = strip(0, n)
    tri = np.vstack((sides, np.c_[i, k, 0*i+sole], np.c_[i+n, 0*i+sole+1, k+n]))
    # Dark basalt, iron staining and a few pale chips.
    phase = rng.random()
    color = ([.88, .84, .72] if phase > .83 and not rounded else
             [.52, .34, .19] if phase > .65 else [.34, .38, .43])
    return plan, h, tri, np.array(color)*rng.uniform(.67, 1.12), sole


def deposit(origin, yaw, stones, ground, *, period_metres):
    """Return a single mesh and retained (x, z, diameter, seed) records.

    ground(xz) returns two arrays of heights (refined, coarse). Avoid
    stretching a fragment across a step larger than the chip can bridge.
    Filter low-quality triangles by rejecting the whole stone so that
    accepted stones always have closed surfaces.
    """
    if not np.isfinite(period_metres) or period_metres <= 0.:
        raise ValueError("Expected a positive texture period in metres")
    stones = list(stones)
    if not stones:
        return None, []
    shapes = [_chip(w, seed) for x, z, w, seed in stones]
    plan = np.vstack([part[0] + rec[:2] for part, rec in zip(shapes, stones)])
    raised, flat = (np.asarray(v, float) for v in ground(plan))
    if any(v.shape != (len(plan),) or not np.isfinite(v).all() for v in (raised, flat)):
        raise ValueError("Expected two finite terrain heights per gravel vertex")
    c, s = np.cos(yaw), np.sin(yaw)
    local = (plan - np.asarray(origin)[::2]) @ np.array([[c, s], [-s, c]])
    pos = np.column_stack([local[:, 0], raised-origin[1], local[:, 1]])
    tint = np.ones((len(plan), 4))
    indices, kept = [], []
    at = 0
    for (_, h, k, base, sole), stone in zip(shapes, stones):
        span = stone[2]
        sl = slice(at, at+len(h))
        at = sl.stop
        delta = flat[sl]-raised[sl]
        h[sole] = min(h[sole], delta[sole]-.27*span)
        h[sole+1] = max(h[sole+1], delta[sole+1]+.13*span)
        if np.ptp(delta) > .23*span or h[sole+1] - min(0., delta[sole+1]) > .61*span:
            continue
        pos[sl, 1] += h
        if _quality(pos[sl][k]).min() > .27:
            tint[sl, :3] = np.outer(.23+.77*np.clip(h/(.25*span), 0., 1.), base)
            indices.append(k+sl.start)
            kept.append(stone)
    if not indices:
        return None, []
    tri = np.vstack(indices)
    a, b, c = pos[tri].transpose(1, 0, 2)
    area = np.cross(b-a, c-a)
    normals = np.zeros_like(pos)
    for corners in tri.T:
        np.add.at(normals, corners, area)
    phase = np.mod(np.asarray(origin)[::2]/period_metres, 1.)
    return _surface(pos, tri, tint, _unit(normals), _unit(area), period_metres, phase), kept
