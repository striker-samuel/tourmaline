"""Broken rock seams along the western estuary, in island metres."""
import numpy as np


# Station along the cut, bank offset near the wet edge, direction into
# the bedrock, width and relative elevation of the leading block.
# Positive offsets run to the northwest. The first two shelves border
# the dry side of a smaller hanging rapid above the main river.
_BARS = (
    (49., 116., 1., 6.90, 1.12),
    (60., 113., -1., 7.65, 1.13),
    (66., 5., -1., 4.65, 1.14),
    (79., 62., 1., 8.62, 1.12),
    (92., -2., -1., 2.85, 1.01),
    (107., -5., -1., 7.35, 1.16),
    (108., 49., 1., 4.32, .94),
    (134., 48., 1., 2.84, 1.05),
    (141., -15., -1., 1.08, .95),
    (149., -17., -1., 2.68, .93),
    (157., 41., 1., 4.64, 1.10),
    (169., -23., -1., 7.58, 1.13),
    (184., 37., 1., 8.88, 1.04),
    (201., -23., -1., 4.04, 1.09),
    (205., 41., 1., 2.57, .96),
)


def outlet_stones(height, ribbons, scans, bumps, sea):
    """Fit broken fingers of rock to both banks of the western cut.

    Return site rows and scan choices for the existing wet strand path.
    Skip a seam if its source was removed or the channel moved away.
    """
    from island_population import near_ground, surface_grade
    from island_waters import water_at

    stones, _, ribs = scans
    stock = [s for s in stones if s[1].startswith("Aset_rock_volcanic_")] + ribs
    if not stock:
        return [], {}
    start = np.array([-10308., -1873.])
    along = np.array([-214., 114.])
    along /= np.linalg.norm(along)
    side = along[::-1]*[-1., 1.]
    # Skip worlds without an open channel across the old saddle.
    throat = start + np.array([[105.], [125.], [145.]])*along + 20.*side
    if np.any(near_ground(height, throat, bumps, sea)+2. >= water_at(ribbons, throat, sea)):
        return [], {}

    # Follow the same triangulated bed and water ribbon used for contact.
    station, edge, sign, width, stretch = np.asarray(_BARS).T
    offsets = np.linspace(-5., 5., 41)
    probe = (start + station[:, None, None]*along +
             (edge[:, None] + sign[:, None]*offsets)[:, :, None]*side)
    xy = probe.reshape(-1, 2)
    delta = (near_ground(height, xy, bumps, sea)-water_at(ribbons, xy, sea)).reshape(probe.shape[:2])
    candidates = []
    for i, row in enumerate(delta):
        cross = np.flatnonzero((row[:-1] <= 0.) & (row[1:] > 0.))
        if not len(cross):
            continue
        j = min(cross, key=lambda a: abs(offsets[a]))
        contact = probe[i, j] + (probe[i, j+1]-probe[i, j])*(-row[j])/(row[j+1]-row[j])
        candidates.append((contact, width[i], stretch[i], int(station[i])))
    if not candidates:
        return [], {}
    # On a falling reach, the bank follows the slope relative to the
    # moving water surface. The terrain gradient alone points upstream.
    contacts = np.array([c[0] for c in candidates])
    gradients = surface_grade(height, contacts, bumps, sea)
    offsets = contacts[:, None, :] + np.array([[2., 0.], [0., 2.], [-2., 0.], [0., -2.]])
    surfaces = water_at(ribbons, offsets, sea).reshape(-1, 4)
    gradients -= .25*(surfaces[:, :2]-surfaces[:, 2:])
    sites = []
    for (q, span, lift, seed), g in zip(candidates, gradients):
        grade = np.linalg.norm(g)
        if not .09 < grade < 1.45:
            continue
        normal = g/grade
        tangent = normal[::-1]*[1., -1.]
        rng = np.random.default_rng(8709+seed)
        turn = rng.uniform(-.45, .45)

        def add(offset, retreat, size, stretch, yaw):
            p = q + offset*tangent + retreat*normal
            choices = [item for item in stock if .82*item[2] <= size <= 1.21*item[2]]
            if size < 1.5:
                # Prefer rounded blocks over thin plates in the choppy margins.
                choices = [item for item in choices if item[2] <= 1.3] or choices
            if not choices:
                return
            source = choices[rng.integers(len(choices))]
            sites.append((p, size, stretch, np.arctan2(-tangent[1], tangent[0])+yaw, source))

        add(0., .20*span, span, lift, turn)
        # Thinner, more disjoint wash stones lie nearer to the tide.
        flank = rng.choice([-1., 1.])
        for hand, count in ((flank, 3), (-flank, 1)):
            edge = .48*span
            for j in range(count):
                size = (rng.choice([1.22, 2.65]) if j == 0 and span > 3. else
                        rng.choice([.83, 1.09, 1.26]))*rng.uniform(.92, 1.11)
                gap = rng.uniform(.02, .38)
                add(hand*(edge+gap+.49*size), rng.uniform(.12, .43)*size,
                    size, rng.uniform(.87, 1.05), turn+rng.uniform(-1.22, 1.22))
                edge += gap+size
    if not sites:
        return [], {}
    xy = np.array([s[0] for s in sites])
    bed = near_ground(height, xy, bumps, sea)
    level = water_at(ribbons, xy, sea)
    rows, variants = [], {}
    for (p, size, scale, yaw, (path, key, extent)), y, water in zip(sites, bed, level):
        if not .02*size <= y-water <= .37*size:
            continue
        if any((x-p[0])**2 + (z-p[1])**2 < (.43*(size+w))**2 for _, x, _, z, _, w, _ in rows):
            continue
        x, z = map(float, p)
        group = "strandrib" if (path, key, extent) in ribs else "tidestone"
        rows.append(("beachblock", x, float(y), z, float(yaw), float(size), float(scale)))
        variants["beachblock", x, z] = (group, path, key), float(size)
    return rows, variants
