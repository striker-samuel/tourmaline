"""Author Snow Island roads once, sharing the spline between earthworks,
woodland exclusions, prop clearance and the packed ground-cover atlas.
The installed game only needs the graded terrain and its surface maps.
"""
import json

import numpy as np
from scipy.spatial import cKDTree


# Must agree with terrain_surfaces.h and terrain_road.hlsli. First three
# rows of pages are the 625 x 625 little-endian page table. Each resident
# page covers 64 m and includes a one-texel guard band on all sides.
WORLD = 40000
PAGE = 64
GRID = WORLD // PAGE
COLUMNS = 32
HEADER = 3 * COLUMNS
MAX_ROWS = 128


def sample_road(points, step=.5):
    """Uniform open Catmull-Rom, as in Engine/Asset/spline.h, then sample
    at regular horizontal distances. Grade is specified in world metres.
    """
    p = np.asarray(points, dtype=float)
    if p.ndim != 2 or p.shape[1] != 3 or len(p) < 2 or not np.isfinite(p).all():
        raise ValueError("A road needs at least two finite XYZ points")
    if np.max(abs(p[:, ::2])) > WORLD / 2 or p[:, 1].min() < -512 or p[:, 1].max() > 4608:
        raise ValueError("Road controls exceed terrain bounds")
    lengths = np.linalg.norm(np.diff(p[:, ::2], axis=0), axis=1)
    if np.any(lengths < .25) or step <= 0:
        raise ValueError("Degenerate road interval")
    padded = np.pad(p, ((1, 1), (0, 0)), mode="edge")
    chunks = []
    for i, length in enumerate(lengths):
        a, b, c, d = padded[i:i+4]
        u = np.linspace(0, 1, max(8, int(np.ceil(length))), endpoint=False)[:, None]
        chunks.append(b + .5*u*(c-a + u*(2*a-5*b+4*c-d + u*(3*(b-c)+d-a))))
    path = np.vstack([*chunks, p[-1]])
    arc = np.r_[0., np.linalg.norm(np.diff(path[:, ::2], axis=0), axis=1).cumsum()]
    if np.any(np.diff(arc) < 1.e-7) or np.any(abs(path[:, ::2]) > WORLD / 2):
        raise ValueError("Road reverses in place or leaves the island")
    t = np.linspace(0., arc[-1], int(np.ceil(arc[-1]/step))+1)
    return np.column_stack([np.interp(t, arc, axis) for axis in path.T])


def smooth(t):
    t = np.clip(t, 0., 1.)
    return t*t*(3.-2.*t)


def road_frames(xz, arc, stations):
    """Sample the centre, right and yaw at horizontal distances along a road."""
    def at(k):
        return np.stack([np.interp(k, arc, c) for c in xz.T], axis=-1)

    along = at(stations+.5)-at(stations-.5)
    right = along[:, ::-1]*[-1., 1.] / np.maximum(1.e-6, np.linalg.norm(along, axis=1)[:, None])
    return at(stations), right, np.arctan2(-along[:, 1], along[:, 0])


class Roads:
    """Routes may meet or overlap. Width is the full travelled width.
    Circular pads flatten and clear a site without painting concentric ruts.
    """

    @classmethod
    def load(cls, path):
        data = json.loads(path.read_text(encoding="utf-8"))
        return cls(data["routes"], data.get("pads", []))

    def __init__(self, routes, pads=()):
        if not routes:
            raise ValueError("An empty network has no road surface")
        self.paths = []
        self.relief = []
        self.earthworks = []
        self.dressing = []
        self.prototypes = {}
        self.outcrops = {}
        anchors = set()
        self.pads = []
        self.camps = []
        self.rests = []
        self._camp_angles = {}
        self.outlooks = []
        self.groves = []
        self.copses = []
        sites = []
        for record in routes:
            path = sample_road(record["points"])
            width = float(record["width"])
            tracks = float(record.get("wheelTracks", 1.))
            if not (2 <= width <= 12 and 0 <= tracks <= 1):
                raise ValueError("Bad road width or wheel track weight")
            strength = float(record.get("bankRelief", 0.))
            if not 0 <= strength <= 2.:
                raise ValueError("Bad bank relief strength")
            self.relief.append(strength)
            arc = np.r_[0., np.linalg.norm(np.diff(path[:, ::2], axis=0), axis=1).cumsum()]
            length = arc[-1]
            for station, side, along, across, lift, angle in record.get("earthworks", []):
                if (not np.isfinite([station, side, along, across, lift, angle]).all() or
                        not 0 <= station <= length or min(along, across) < 12. or
                        max(along, across)+abs(side) > 112. or abs(lift) > min(along, across)*.4):
                    raise ValueError("Invalid roadside earthwork")
                center, right, yaw = road_frames(path[:, ::2], arc, np.array([station]))
                theta = yaw[0]+angle
                c, s = np.cos(theta), np.sin(theta)
                axes = np.array([[c, s], [-s, c]]) / [along, across]
                self.earthworks.append(((center+side*right)[0], axes, lift))
            sections = record.get("verges", [])
            for start, end, reach in sections:
                if not 0 <= start < end <= length or not 1 <= reach <= 64:
                    raise ValueError("Invalid verge section")
            landmarks = []
            for kind, at, side, scale, stretch, turn, *variant in record.get("landmarks", []):
                if (kind not in ("roadrock", "roadlog", "roadheath", "roadwall", "roadtuft", "brushwood", "crag") or
                    not np.isfinite([at, side, scale, stretch, turn]).all() or
                    not 0 <= at <= length or not width*.4 <= abs(side) <= 96 or
                    not .15 <= scale <= 25. or not .1 <= stretch <= 2.):
                    raise ValueError("Invalid wayside landmark")
                # A cut face uses a tiling material instead of a scan mesh.
                # Require a single library key, never a relative file path.
                profile = None
                if kind == "crag" and len(variant) == 2:
                    profile = variant.pop()
                    from island_spall import PROFILE_NAMES
                    if profile not in PROFILE_NAMES:
                        raise ValueError("Unknown crag fracture profile")
                if kind == "crag" and (len(variant) != 1 or not isinstance(variant[0], str)
                        or not variant[0].replace("_", "").replace("-", "").isalnum()):
                    raise ValueError("A crag landmark requires a tiling material key")
                anchor, right, yaw = road_frames(path[:, ::2], arc, np.array([at]))
                x, z = map(float, (anchor + side*right)[0])
                # This tuple also keys the persistent placement identity.
                # An unnamed duplicate would silently inherit the named scan.
                if (kind, x, z) in anchors:
                    raise ValueError("Duplicate wayside landmark")
                anchors.add((kind, x, z))
                heading = float(yaw[0]+turn)
                landmarks.append((kind, x, z, heading, scale, stretch))
                if profile is not None:
                    self.outcrops[kind, x, z] = (heading, scale, stretch, profile)
                if variant:
                    if (len(variant) != 1 or not isinstance(variant[0], str) or
                            not variant[0].strip()):
                        raise ValueError("Invalid landmark prototype")
                    self.prototypes[kind, x, z] = variant[0]
            self.dressing.append((sections, landmarks))
            self.paths.append((path, width/2, tracks, cKDTree(path[:, ::2])))
            sites.append(path[:, ::2])
            for x, z, radius in record.get("groves", []):
                if (not np.isfinite([x, z, radius]).all() or not 1 <= radius <= 80 or
                        max(abs(x), abs(z))+radius > WORLD/2):
                    raise ValueError("Invalid grove footprint")
                self.groves.append((np.array([x, z]), radius))
            for x, z, radius, density in record.get("copses", []):
                if (not np.isfinite([x, z, radius, density]).all() or
                        not 8 <= radius <= 256 or not 0 <= density <= 1 or
                        max(abs(x), abs(z))+radius > WORLD/2):
                    raise ValueError("Invalid copse footprint or density")
                self.copses.append((x, z, radius, density))
        for record in pads:
            center = np.asarray(record["center"], dtype=float)
            radius = float(record["radius"])
            if (center.shape != (3,) or not np.isfinite(center).all() or
                    np.any(abs(center[::2]) > WORLD/2) or not -512 <= center[1] <= 4608 or
                    not 2 <= radius <= 30):
                raise ValueError("Bad road clearing")
            rest = record.get("restStop", False)
            if not isinstance(rest, bool) or (rest and (
                    "view" not in record or radius < 3.8 or "campYawDeg" in record)):
                raise ValueError("A rest stop needs a view and a separate pad of radius 3.8 m or more")
            if "campYawDeg" in record:
                yaw = float(record["campYawDeg"])
                if not np.isfinite(yaw) or radius < 9.5:
                    raise ValueError("A trail camp needs a finite heading and a pad of radius 9.5 m or more")
                self._camp_angles[len(self.pads)] = np.deg2rad(yaw)
                self.camps.append((center, np.deg2rad(yaw)))
            self.pads.append((center, radius))
            sites.append(center[None, ::2])
            if "view" in record:
                # The sightline changes canopy only. The ground falls
                # naturally beyond the edge of the pad.
                view = np.asarray(record["view"], dtype=float)
                if view.shape != (2,) or not np.isfinite(view).all() or not 1 <= np.linalg.norm(view) <= 180:
                    raise ValueError("View must be a horizontal vector 1 to 180 metres long")
                self.outlooks.append((center[::2], view))
                if rest:
                    self.rests.append((center, np.arctan2(*view)))
        self.sites = np.vstack(sites)

    def verify_clearance(self, descent):
        from island_population import route_clearance
        if np.any(route_clearance(*self.sites.T, descent) < 135.):
            raise ValueError("Road would disturb the protected snow course")

    def query(self, xz, margin):
        """Return signed verge distance, height and both paint channels.
        Compare normalised distances for overlapping wheel paths. Track
        grade and clearance are independent of the painter's order.
        """
        xz = np.asarray(xz, dtype=float)
        gap = np.full(len(xz), np.inf)
        level = np.zeros(len(xz))
        paint = np.zeros((len(xz), 2))
        paint[:, 0] = 1.
        for path, half, tracks, index in self.paths:
            dist, ids = index.query(xz, distance_upper_bound=half+margin)
            hit = np.flatnonzero(dist-half < gap)
            gap[hit] = dist[hit]-half
            level[hit] = path[ids[hit], 1]
            closeness = dist / (2.*half)
            paint[:, 1] = np.where(closeness < paint[:, 0], tracks, paint[:, 1])
            paint[:, 0] = np.minimum(closeness, paint[:, 0])
        for pad_index, (center, radius) in enumerate(self.pads):
            dist = np.linalg.norm(xz-center[::2], axis=1)
            w = smooth((radius+9.-dist)/9.)
            level = np.where(np.isfinite(gap), level+(center[1]-level)*w, center[1])
            gap = np.minimum(gap, dist-radius)
            worn = dist-radius
            if pad_index in self._camp_angles:
                # The grade and clearance stay round. Keep the compacted
                # soil under the tent and by the fire, with turf between.
                active = dist < radius+4.
                yaw = self._camp_angles[pad_index]
                c, s = np.cos(yaw), np.sin(yaw)
                x, z = ((xz[active]-center[::2])@np.array([[c, s], [-s, c]])).T
                edge = np.minimum(np.hypot((x+4.4)*.86, z+.35)-3.14,
                                  np.hypot((x-4.52)*.79, z-.78)-2.51)
                lane = np.hypot(.95*x, .45*z)-3.04
                ragged = .68*np.sin(1.47*x+.89*z)+.63*np.cos(1.62*z-.53*x)
                ragged += .35*np.cos(3.12*x-1.6*z)
                worn[active] = np.maximum(worn[active], np.minimum(lane, edge)+ragged)
            paint[:, 0] = np.minimum(paint[:, 0], np.clip(.32+worn*.19, .16, 1.))
            paint[:, 1] *= smooth((dist-radius+3.)/5.)
        return gap, level, paint

    def gravel_offset(self, xz):
        """Seat static gravel in the wheel ruts even as the near mesh refines."""
        _, _, paint = self.query(xz, 1.)
        # Match the broad groove in TerrainDisplacement (terrain_grid.hlsli).
        # Leave clods and the raised crown out. Lifting a whole patch onto a
        # local high point would suspend its small stones at coarser LODs.
        rut = 1. - smooth((np.abs(paint[:, 0] - .19) - .045) / (.137 - .045))
        return -.068 * paint[:, 1] * rut

    def _tiles(self, size, border):
        keys = np.unique(np.floor((self.sites+WORLD/2)/size).astype(int), axis=0)
        r = int(np.ceil(border/size))
        shift = np.mgrid[-r:r+1, -r:r+1].reshape(2, -1).T
        grid = np.unique((keys[:, None, :]+shift).reshape(-1, 2), axis=0)
        return grid[np.all((grid >= 0) & (grid < WORLD/size), axis=1)]

    def grade(self, height, protected=None, *, sea=29.):
        """Cut and fill before deriving slope masks. Match the shoulder out
        to adjacent height samples so a narrow trail survives triangulation.
        """
        spacing = WORLD / len(height)
        n = 32
        xz = np.indices((n, n))[::-1].reshape(2, -1).T
        wide = any(self.relief) or bool(self.earthworks)
        for key in self._tiles(n*spacing, 112. if wide else 62.):
            indices = key*n + xz
            indices = indices[np.all(indices < len(height), axis=1)]
            points = (indices+.5)*spacing-WORLD/2
            gap, level, _ = self.query(points, 112. if wide else 31.)
            blend = smooth((28.-gap)/19.)
            x, z = indices.T
            if any(self.relief):
                # Dissect the broad cut with angled ridges and lateral gullies.
                # Preserve the grade, wet beds, pads and a band for interpolation.
                amplitude = np.zeros(len(x))
                for (_, half, _, tree), strength in zip(self.paths, self.relief):
                    if strength:
                        dist, _ = tree.query(points, distance_upper_bound=half+111.)
                        amplitude = np.maximum(amplitude, strength*smooth((111.+half-dist)/60.))
                px, pz = points.T
                fold = .067*px + .091*pz + 1.7*np.sin(.037*pz-.024*px)
                ledge = .162*px - .058*pz + np.cos(.057*pz)
                bank = 3.2 + 5.3*np.sin(fold) + 2.8*np.sin(ledge) - 4.7*np.abs(np.sin(.95*fold+.36*ledge))
                bank += 1.34*np.cos(.24*px+.081*pz)
                if protected is not None:
                    amplitude *= 1.-np.clip(protected[z, x], 0, 1)
                amplitude *= smooth((height[z, x]-33.)/18.)
                # A fixed-width blend turns a tall cut into a cliff. Give
                # bigger cuts a longer runout. The soft limit is monotone
                # in height, so higher ground stays above lower ground.
                # Fade back into the natural slope before leaving the graded
                # area. Keep the existing drainage and shore exclusions.
                earth = height[z, x]
                across = .032*px - .049*pz + .9*np.sin(.018*pz+.021*px)
                rise = earth-level
                run = np.clip(gap-7., 0., 80.)
                limit = run * (.38 + .08*np.sin(across))
                ramp = rise*limit / np.maximum(.001, np.hypot(limit, rise))
                ease = smooth((run-18.)/54.)
                ramp += (rise-ramp)*ease
                # Roll uneven shelves into the bank. Channels cut across
                # the contour instead of following the road on both sides.
                apron = .47 + .26*np.sin(across) + .17*np.cos(ledge)
                apron *= smooth(run/13.) * smooth((62.-gap)/37.)
                relief = bank * smooth(run/27.) * (.36 + .64*ease)
                ordinary = earth + (level-earth)*blend
                strength = np.minimum(amplitude, 1.)
                formed = level + ramp*smooth(run/11.)
                height[z, x] = (ordinary + strength*(formed-ordinary)
                                + amplitude*(apron+relief))
                if protected is not None:
                    blend = np.maximum(blend, strength*(1.-ease))
            else:
                height[z, x] += (level-height[z, x])*blend
            if self.earthworks:
                # Broad elliptical fills and cuts, sampled before terrain
                # quantisation. Feather out onto the original bank and leave
                # seven metres for interpolation around every track or pad.
                bank = np.zeros(len(x))
                for center, axes, lift in self.earthworks:
                    local = (points-center) @ axes
                    w = smooth(1. - np.sum(local*local, axis=1))
                    bank += lift*w*smooth((gap-7.)/max(12., 3.8*abs(lift)))
                bank *= smooth((height[z, x]-sea-4.)/np.maximum(18., -1.5*bank))
                if protected is not None:
                    bank *= 1.-np.clip(protected[z, x], 0., 1.)
                height[z, x] += bank
                blend = np.maximum(blend, smooth(abs(bank)/.25))
            if protected is not None:
                protected[z, x] = np.maximum(protected[z, x], blend)

    def clear_trees(self, x, z, density):
        """Dilate for bilinear mask filtering and canopy radii."""
        x0, x1 = x.min()-42, x.max()+42
        z0, z1 = z.min()-42, z.max()+42
        for start, direction in self.outlooks:
            if (max(start[0], start[0]+direction[0]) < x0 or min(start[0], start[0]+direction[0]) > x1 or
                    max(start[1], start[1]+direction[1]) < z0 or min(start[1], start[1]+direction[1]) > z1):
                continue
            length = np.linalg.norm(direction)
            u, v = direction/length
            dx, dz = x - start[0], z - start[1]
            along = dx*u + dz*v
            side = abs(dx*v - dz*u)
            opening = np.clip(8.+along*.48, 0., 34.)
            wedge = smooth((opening+7.-side)/7.) * smooth((length-along)/10.) * smooth((along+8.)/8.)
            density[:] = np.rint(density*(1.-wedge))
        if not np.any((self.sites[:, 0] >= x0) & (self.sites[:, 0] <= x1) &
                      (self.sites[:, 1] >= z0) & (self.sites[:, 1] <= z1)):
            return
        coords = np.stack(np.broadcast_arrays(x, z), axis=-1)
        gap, _, _ = self.query(coords.reshape(-1, 2), 14.)
        density[:] = np.rint(density*smooth((gap.reshape(density.shape)-6.)/8.))

    def clear_props(self, sites):
        rows = list(sites)
        if not rows:
            return []
        gap, _, _ = self.query([(s[1], s[3]) for s in rows], 96.)
        return [s for s, d in zip(rows, gap) if d > 1. + s[5]*.72]

    def atlas(self):
        # The same world coordinates in adjacent guard bands evaluate the
        # same curve. Never smear or wrap the end of one page into another.
        r = (np.arange(PAGE)-.5) / (PAGE-2)
        uv = np.stack(np.meshgrid(r, r), axis=-1).reshape(-1, 2)
        pages = []
        for x, z in self._tiles(PAGE, 40.):
            _, _, paint = self.query((uv+[x, z])*PAGE-WORLD/2, 12.)
            if np.min(paint[:, 0]) < 1.:
                pages.append((x, z, np.rint(255*paint).astype("u1")))
        rows = (HEADER + len(pages) + COLUMNS-1)//COLUMNS
        if not pages or rows > MAX_ROWS:
            raise ValueError("Road page atlas empty or over capacity")
        atlas = np.zeros((rows*PAGE, COLUMNS*PAGE, 2), dtype="u1")
        table = atlas.reshape(-1, 2)
        for slot, (x, z, paint) in enumerate(pages, HEADER):
            table[z*GRID+x] = slot & 255, slot >> 8
            i, j = (slot % COLUMNS)*PAGE, (slot // COLUMNS)*PAGE
            atlas[j:j+PAGE, i:i+PAGE] = paint.reshape(PAGE, PAGE, 2)
        print(f"Roads: {len(pages)} occupied pages, {atlas.nbytes/1048576:.2f} MiB")
        return atlas
