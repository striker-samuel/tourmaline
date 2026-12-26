"""Terrain-conforming jointed rock faces for large, exposed valley walls."""

import math

import numpy as np

from island_noise import noise, periodic_cubic


# One texel is 1.56 cm on a 2K sheet. The scan repeats at its measured
# metre inside the sheet. Slab-scale joints survive the coarser mips.
JOINT_PERIOD = 32


def jointed_surface(color, normal, roughness, ao):
    """Add bedding fractures in metres to a tiling one-metre scan.

    Arrays are float32 in OpenCV BGR order. The normal is signed and Y-up.
    Periodic coordinates also keep the derived normal continuous at the UV wrap.
    """
    import cv2

    n = len(ao)
    if n < JOINT_PERIOD*2 or n % JOINT_PERIOD or ao.shape != (n, n):
        raise ValueError("Rock sheet needs a square multiple of the joint period")
    cell = n // JOINT_PERIOD

    def repeat(a):
        chip = cv2.resize(a, (cell, cell), interpolation=cv2.INTER_AREA)
        return np.tile(chip, (JOINT_PERIOD, JOINT_PERIOD) + (1,)*(chip.ndim-2))

    # Cut long steep joints with shorter, dipping cross fractures.
    # Wrap the sheared control rows before differentiating the relief.
    rng = np.random.default_rng(94231)

    def grain(nx, ny, strike=0):
        points = rng.uniform(-1., 1., (ny, nx)).astype("f")
        return periodic_cubic(points, n, strike)

    coarse = grain(6, 8, 2)
    patina = grain(22, 23, -8)
    fine = grain(183, 142, -47)
    chips = grain(55, 62, 18)
    edge = .073*chips + .042*fine
    vertical = np.abs(grain(13, 4, 3) + .18*patina + edge)
    beds = np.abs(grain(6, 15, -3) + .19*patina + edge)
    weak = np.clip(.45 + .84*coarse, 0., 1.)
    joint = np.maximum(np.clip(1.-6.7*vertical, 0., 1.),
                       np.clip(1.-6.2*beds, 0., 1.) * weak)
    steps = np.minimum(.51, vertical)*.34 + np.minimum(.35, beds)*.28
    vein = np.clip(1.-12.*np.abs(grain(8, 10, 4) + .16*chips), 0., 1.) * (1.-weak)
    # Narrow cooling joints run down the basalt, crossing the shorter
    # beds. Their vertical correlation survives at a distance while
    # the irregular chip edges interrupt the split up close.
    rib = grain(34, 4, 2)
    mineral = np.abs(rib + .11*chips + .046*fine + .14*patina)
    seam = np.clip(1.-6.4*mineral, 0., 1.)
    joint = np.maximum(joint, seam*.87)
    relief = steps - .079*joint + .051*patina + .026*chips + .011*fine
    relief += .047*np.minimum(.61, mineral)
    # A centred gradient with the actual step length. Add slopes in
    # tangent space before renormalising the scan's small-scale normals.
    def slope(axis):
        return (np.roll(relief, -1, axis) - np.roll(relief, 1, axis)) * (.5*cell)

    detail = repeat(normal)
    detail[:, :, 2] -= slope(1)
    detail[:, :, 1] += slope(0)
    detail /= np.maximum(1.e-6, np.linalg.norm(detail, axis=2, keepdims=True))
    cavity = 1.-.73*joint
    albedo = repeat(color)
    fade = 1. + .17*coarse + .22*patina + .18*chips + .16*fine + .32*vein
    fade += .21*rib + .047 - .045*seam
    albedo *= (np.maximum(.3, fade) * (.39+.61*cavity))[:, :, None]
    # The uneven ledges retain fine pale debris. Damp joints stay darker.
    albedo[:, :, 2] *= 1. + .10*patina
    rough = np.clip(repeat(roughness) + .07*patina - .13*joint, .35, .97)
    return albedo, detail, rough, repeat(ao)*cavity


def spur(origin, yaw, width, stretch, sample):
    """Build a rooted apron, a broken vertical face and a recessed crest.

    Positions are local metres. The horizontal lattice remains a heightfield,
    so no fold can overhang the ground or detach from a neighbouring cell.
    """
    x, y, z = origin
    # Local +Z points into the slope.
    n = max(21, min(137, math.ceil(width/1.15)))
    axis = np.linspace(-.5, .5, n)
    u, v = np.meshgrid(axis, .89*axis)
    u, v = u.ravel(), v.ravel()
    local = width*np.column_stack((u, v))
    c, s = math.cos(yaw), math.sin(yaw)
    world = local @ np.array([[c, -s], [s, c]]) + [x, z]
    ground = sample(world)-y

    # The upper and lower joints dip across the wall. A different strike
    # per outcrop avoids a row of parallel pillars. Keep the samples on
    # their original horizontal grid so the mesh cannot turn inside out.
    sx, sz = x/17., z/23.
    strike = .59*noise(sx, sz)
    lean = width*(u + strike*v) + 2.3*noise(sx+u*5, sz+v*4)
    cross = width*(v - .32*strike*u)
    rib = noise(sx+lean/15., sz+cross/42.)
    shear = noise(sz+cross/22., sx+lean/31.)
    gash = noise(sx+lean/7.6, sz+cross/29.)
    chip = noise(sz+(cross+.53*lean)/6.7, sx+lean/6.1)
    shelf = noise(sz+(cross-.22*lean)/9., sx+lean/18.)
    seam = np.clip(1.-6.*abs(gash), 0., 1.)
    # An offset wedge, broad at its foot. Transverse fractures break
    # the long face into several tilted steps. Taper into the hillside
    # on the flanks, instead of ending at the same height on all sides.
    # Fracture direction follows the rib. Joints run down the face,
    # offset by the crossing bands of less resistant rock. Use angular
    # profiles so grazing sunlight catches one side of the break.
    fault = noise(sz + cross/32., sx + lean/7.7) + .09*chip
    gap = np.maximum(0., 1.-3.2*abs(fault))
    step = np.minimum(.66, np.abs(noise(sx+lean/15., sz+cross/5.6) + .13*shelf))
    patina = noise(sx+lean/3.2, sz+cross/3.9)
    wall = v + .26 + .23*strike*u + .094*rib + .06*shear
    rise = np.clip(wall/.29, 0., 1.)
    fall = np.clip((.38-v+.04*shear)/.35, 0., 1.)
    flank = np.clip((.47-abs(u+.063*shear+.095*v))/.31, 0., 1.)
    mask = rise*fall*flank
    split = np.minimum(.06, .105*abs(shelf)) - .032
    relief = (.215 + .058*rib + .064*gash + .028*shear - .032*seam + .029*chip + split) * mask
    # The margins fold under the bed and never form a visible vertical
    # edge, including at the most oblique local strike.
    border = np.maximum(abs(u)/.5, abs(v)/.445)
    margin = np.clip((1.-border)/.24, 0., 1.)
    ledges = np.minimum(width*.06, 6.) * (.57*step - .49*gap + .17*patina)
    height = ground + width*(stretch*relief*margin - .039 - .035*(1.-margin)) - 1.35
    height += mask*margin*ledges
    pos = np.column_stack((local[:, 0], height, local[:, 1]))
    normals, tri, area = _triangulate(pos, n)

    # Preserve the measured metre of the cliff scan on each vertical
    # rib. Blend the travel to ease the shear between adjacent ribs.
    steps = np.linalg.norm(np.diff(pos.reshape(n,n,3), axis=0), axis=2)
    travel = np.vstack((np.zeros(n), np.cumsum(steps, axis=0)))
    travel = .41*travel + .59*travel.mean(axis=1, keepdims=True)
    uv = np.column_stack((local[:,0], -travel.ravel()))
    # Scatter the phase of the mineral bands across adjacent spurs.
    uv += np.array([x, z]) % JOINT_PERIOD
    uv += np.column_stack((1.33*rib+.36*chip, 1.87*shear+.71*shelf))
    tint = np.ones((len(u),4), dtype="f")
    dark = (.165 + .115*rib + .075*chip - .12*seam + .077*shelf +
            .072*patina - .079*gap + .085*step)
    # Sheltered rock at the foot and in fractures retains less sky.
    contact = np.clip((height-ground)/(.12*width), 0., 1.)
    tint[:, :3] = (np.maximum(.032, dark)*(.37+.63*contact))[:,None]*[.90,.92,.99]
    moss = np.clip((normals[:,1]-.59)*3.,0.,1.) * np.clip(.64+.7*shear,0.,1.)
    tint[:, :3] *= 1.+moss[:,None]*[.48,.65,-.48]
    return _split_edges(pos, normals, uv, tri, tint, area)


def headland(origin, yaw, width, stretch, sample, *, sea=0.):
    """Cut an exposed bed of lava into a steep coast, in local metres.

    The long axis follows the contour. A steep joint set splits the
    outcrop into projecting ribs. Shorter cross joints and broken beds
    form steps, including on the steeper parts of the underlying cliff.
    """
    x, y, z = origin
    n = max(25, min(153, math.ceil(width / .8)))
    axis = np.linspace(-.5, .5, n)
    u, v = (q.ravel() for q in np.meshgrid(axis, axis))
    local = width*np.column_stack((1.84*u, 1.04*v))
    c, s = math.cos(yaw), math.sin(yaw)
    world = local @ np.array([[c, -s], [s, c]]) + [x, z]
    ground = sample(world)-y
    # In the upper walls a metre of ground run can climb several
    # metres. Follow the actual distance up the rock in the UV chart.
    def travel(h):
        dy = np.diff(h.reshape(n, n), axis=0)
        run = np.sqrt(dy*dy + (1.04*width/(n-1))**2)
        return np.vstack((np.zeros(n), np.cumsum(run, axis=0)))

    along = local[:, 0]
    rise = travel(ground).ravel()
    phase = x/17. + z/23.
    tilt = .14*math.sin(phase)
    line = along + tilt*rise
    seam = noise(phase + line/21., rise/67.)
    crack = noise(line/7.6, phase + rise/37.)
    chip = noise(phase + along/4.2, rise/5.5)
    beds = noise(phase + line/26., (rise-.17*along)/10.4)
    joint = np.minimum(.51, abs(crack+.11*chip))
    split = np.maximum(0., 1.-4.8*abs(seam+.16*crack))
    # A broad shoulder and abrupt, offset steps. The small ribs below
    # the main bed are lower and rougher where wave attack has taken
    # away the foot of the wall.
    shoulder = np.minimum(np.clip((v+.4+.095*seam-.072*beds)/.24, 0., 1.),
                          np.clip((.46-v-.051*seam+.055*crack)/.26, 0., 1.))
    flank = np.clip((.47-abs(u+.047*seam+.045*beds))/.18, 0., 1.)
    apron = np.clip((.5-np.maximum(abs(u),abs(v)))/.13, 0., 1.)
    rock = (.116 + .062*seam + .047*beds + .077*joint - .041*split)
    rise_m = width*stretch*rock*shoulder*flank
    # Tilt the bed slightly across the face. Wide benches flank the
    # abrupt contact between flows. Vary their phase and strike with
    # depth so adjacent ribs do not become one continuous staircase.
    pitch = min(6.4, .144*width)
    # Short eroded stretches interrupt otherwise continuous shelves.
    # Neighbouring ribs can keep very different amounts of the ledge.
    joint_set = noise(phase + line/13.7, rise/28.)
    cut = noise(phase + (line-.29*rise)/21.3, rise/17.)
    drift = .057*along + .034*rise + pitch*(.21*beds + .32*seam + .21*joint_set)
    offset = .31*chip + .58*joint - .34*split
    level = (rise_m + ground + y - sea - drift)/pitch
    bed = level-np.floor(level)-.5
    step = np.clip(3.85*bed, -.5, .5) - bed
    bench = np.clip((rise_m-.009*width)/(.09*width), 0., 1.)
    # The steepest clefts already climb a whole bench in one cell.
    # Fade the steps on these walls to avoid thin triangles.
    dz, dx = np.gradient((ground+rise_m).reshape(n,n))
    strength = np.clip(1.31 - 1.24*np.hypot(dx,dz).ravel()/pitch, 0., 1.)
    intact = np.clip(.54 + 1.65*joint_set - .94*cut, 0., 1.)
    # Isolated ledges on a predominantly vertical fracture set. Vary
    # their depth between adjacent ribs. Keep some broad shelves near
    # the water, where the sea can undercut weaker beds.
    upper = np.clip((rise_m + ground + y - sea - 7.) / 21., 0., 1.)
    ledge = (.11 + .73*bench) * (.12 + .88*intact) * (1.-.61*upper)
    ledges = pitch*ledge*strength*step
    rise_m += ledges - .062*pitch + offset
    # A joint can run for several storeys across the local flow units.
    # Split the ribs into cooler narrow flutes using distances along the
    # bed. Bound the notch by the grid pitch to avoid thin triangles.
    grooves = noise(phase + (line + .51*chip)/3.83, rise/25. + .11*beds)
    cutline = abs(grooves + .13*crack + .077*chip)
    notch = np.maximum(0., 1.-3.2*cutline)
    exposed = bench*(.31+.69*upper)*np.minimum(1.,width/42.)
    depth = min(1.38,1.58*width/(n-1))
    flute = depth*exposed*(1.21*np.minimum(cutline,.55) - 1.03*notch - .24 + .38*chip)
    height = ground + apron*(rise_m+flute-.018*width) - (1.-apron)*(.053*width+1.) - .83

    # Above the eroded foot, upright basalt columns outlast the flow
    # units. Keep the surf zone and buried edges on the old bed.
    wall = np.clip((height + y - sea - 4.)/9., 0., 1.)
    wall *= np.clip((height-ground)/3., 0., 1.) * np.clip((width-18.)/22., 0., 1.)
    # Slow lateral drift carries a joint across several beds. Each
    # column has two angular sides and a broken cap. Size the pitch
    # from vertex spacing so the narrow flank still gets samples.
    spacing = 1.84*width/(n-1)
    warp = noise(phase + along/14., rise/39.)
    plane = (along + .21*tilt*rise + 2.3*warp + .19*chip)/max(6.6, 4.2*spacing) + phase
    facet = plane-np.floor(plane)
    bevel = np.minimum(np.minimum(3.55*facet, 2.12*(1.-facet)), 1.)
    lip = np.clip(1.-6.6*abs(facet-.29), 0., 1.)
    cell = noise(np.floor(plane)+.17*phase, rise/28.)
    relief = min(1.43, .83*spacing)*(1.84*bevel - 1.11 + .16*lip + .29*cell*bevel)
    # Replace rounded cross-joints on the upper wall. Limit the shift below
    # the contact fade distance so no buried rock pokes back through.
    height += wall*np.clip(relief - .8*flute - .86*ledges, -2.1, 2.1)
    pos = np.column_stack((along, height, local[:, 1]))
    normals, tri, area = _triangulate(pos, n)
    distance = travel(height)
    mean = distance.mean(axis=1, keepdims=True)
    along_bed = mean + .18*(distance-mean) + 1.21*np.tanh((distance-mean)*.32)
    if width >= 68.:
        from scipy.ndimage import gaussian_filter1d
        # A long wall can have a near-vertical rib alongside a flat
        # bench. Fit travel to a local strip, fading in on steep slopes.
        h = height.reshape(n, n)
        grade = np.median(np.diff(h, axis=0)) / (1.04*width/(n-1))
        weight = np.clip(8.*(grade-1.), 0., .80)
        if weight > 0.:
            strip, base = gaussian_filter1d(np.stack((distance, h)), 8./spacing, axis=2)
            # Blend local and row travel to keep adjacent ribs aligned.
            # Morph back towards the actual height of individual joints.
            projected = (2.*strip + mean)/3.
            projected += .44*(h-.5*(base + base.mean(axis=1, keepdims=True)))
            # Retain uphill progress even across recessed joints.
            projected = .5*strip + np.maximum.accumulate(projected - .5*strip, axis=0)
            along_bed += weight*(projected-along_bed)
    uv = np.column_stack((along*1.09, -1.04*along_bed.ravel()))
    uv += np.array([x, z]) % JOINT_PERIOD
    uv += np.column_stack((.28*seam+.09*chip, .32*crack+.22*beds))
    contact = np.clip((height-ground)/(.056*width), 0., 1.)
    shade = .139 + .037*seam + .044*chip + .026*beds - .055*split + .082*joint
    tint = np.ones((len(u), 4), dtype="f")
    tint[:, :3] = (np.maximum(.05,shade)*(.48+.52*contact))[:,None]*[.78,.92,1.08]
    # The fresh interior of a split is darker and less iron-stained.
    tint[:, :3] *= (1. - exposed[:,None]*[.32,.19,.09])*(1.-.59*notch*exposed)[:,None]
    # Freshly split seams retain damp, dark rock. Thin exposed edges
    # pick up the sun without changing the shared one-metre scan.
    mineral = .53*(bevel-.58) + .36*lip + .22*cell*bevel
    tint[:, :3] *= (1. + wall*mineral)[:, None]
    # Restrict lichen to ledge tops, leaving the stone below cool.
    cap = np.clip((normals[:,1]-.65)*4.,0.,1.) * np.clip(.46+.61*beds+.57*chip,0.,1.) * (1.-.68*exposed)
    tint[:, :3] *= 1.+cap[:,None]*[1.18,.54,-.54]
    return _split_edges(pos, normals, uv, tri, tint, area)


class HeadlandCover:
    """Upper surface of overlapping outcrops during the placement cook."""

    def __init__(self):
        self.beds = []
        self.lo = np.full(2, np.inf)
        self.hi = -self.lo

    def add(self, origin, yaw, pos, triangles):
        # The first n*n vertices are the original grid. Splitting hard
        # edges appends duplicates and leaves the heights unchanged.
        n = math.isqrt(len(triangles)//2) + 1
        x, y, z = origin
        c, s = math.cos(yaw), math.sin(yaw)
        axes = np.array([[c, s], [-s, c]])
        spacing = np.array([pos[n-1, 0]-pos[0, 0], pos[n*(n-1), 2]-pos[0, 2]])/(n-1)
        extent = abs(axes) @ spacing * ((n-1)*.5)
        center = np.array([x, z])
        self.lo = np.minimum(self.lo, center-extent)
        self.hi = np.maximum(self.hi, center+extent)
        height = pos[:n*n, 1].reshape(n, n).astype(float) + y
        self.beds.append((center, extent, axes/spacing, height))

    def cells(self, pitch, padding):
        """Unique global grid coordinates in reach of any wall."""
        cells = []
        for center, extent, _, _ in self.beds:
            lo = np.floor((center-extent-padding)/pitch).astype(int)
            hi = np.ceil((center+extent+padding)/pitch).astype(int)
            cells.append(np.mgrid[lo[0]:hi[0], lo[1]:hi[1]].reshape(2, -1).T)
        return np.unique(np.concatenate(cells), axis=0) if cells else np.empty((0, 2), dtype=int)

    def height_at(self, xz, beds=None):
        """Interpolate the actual diagonal on each quad, including flipped cuts."""
        result = np.full(len(xz), -np.inf)
        for center, _, inverse, h in self.beds if beds is None else beds:
            end = len(h)-1
            q = (xz-center) @ inverse + .5*end
            ids = np.flatnonzero(np.all((q >= 0.) & (q <= end), axis=1))
            if not len(ids):
                continue
            ij = np.minimum(q[ids].astype(int), end-1)
            i, j = ij.T
            u, v = (q[ids]-ij).T
            a, b = h[j, i], h[j, i+1]
            d, e = h[j+1, i], h[j+1, i+1]
            # Use the same short diagonal as _triangulate. Only the
            # weight of the fourth corner changes between the two cuts.
            w = np.where(abs(a-e) < abs(b-d), np.minimum(u, v), np.maximum(0., u+v-1.))
            top = a + u*(b-a) + v*(d-a) + w*(a+e-b-d)
            result[ids] = np.maximum(result[ids], top)
        return result

    def buried(self, vertices, origin, scale, rotation, *, bed_sample=None):
        """Check the final crest against overlapping cliffs and optional soil."""
        from scipy.spatial.transform import Rotation
        xz = np.asarray(origin)[::2]
        radius = 2.*max(scale)
        outside = np.any(xz < self.lo-radius) or np.any(xz > self.hi+radius)
        nearby = [] if outside else [bed for bed in self.beds
                                     if np.all(abs(xz-bed[0]) <= bed[1]+radius)]
        if not nearby and bed_sample is None:
            return False
        points = Rotation.from_quat(rotation).apply(vertices*scale) + origin
        # A coarser rock LOD may expose some of the crest. Only cull a
        # prop once it lies under the cliff by a margin. Loose blocks also
        # need to clear the full 14 cm of positive terrain displacement.
        cover = self.height_at(points[:, ::2], nearby) - .14
        if bed_sample is not None:
            cover = np.maximum(cover, bed_sample(points[:, ::2]) + .14)
        return np.all(points[:, 1] < cover)


def river_shelf(origin, yaw, width, sample, water):
    """Expose the underlying rock between the large boulders of a rapid.

    A broad inclined intrusion breaks into overlapping shallow steps.
    It follows the carved ground, but fades below it at joints, around
    every outside edge and before it can dam the low channel.
    """
    x, y, z = origin
    n = max(31, min(97, 2 * math.ceil(width / .92) + 1))
    u, v = np.meshgrid(np.linspace(-.5, .5, n), np.linspace(-.36, .36, n))
    u, v = u.ravel(), v.ravel()
    local = width * np.column_stack((u, v))
    c, s = math.cos(yaw), math.sin(yaw)
    world = local @ np.array([[c, -s], [s, c]]) + [x, z]
    ground = sample(world) - y
    above = ground - (water(world) - y)
    # Anchor fracture spacing in metres, independent of the mesh extent.
    along, across = local.T + np.array([[x % 41.], [z % 59.]])
    grain = noise(along/.93, across/1.26)
    chip = noise(along/.52, across/.37)
    slip = noise(along/6.1, across/3.5)
    groups = noise(along/9.3, across/6.7)
    line = across + along*.22 + .74*slip + .096*grain
    joint = noise((along - .49*across)/3.3, line/9.2) + .108*grain
    cleft = np.clip(1.-6.4*abs(joint), 0., 1.)
    # Smooth a tilted sawtooth just at its return so the lip has a
    # narrow bevel and the upper shelf retains a broad, worn plane.
    # A joint can end one bed while the next block still runs on.
    offset = np.clip(joint*2.7, -.5, .5)
    step = (line/3.66 + .24*groups + .28*offset) % 1.
    bevel = np.minimum(step/.83, (1.-step)/.17)
    split = np.clip((.19 - bevel)*5., 0., 1.)
    edge = (1.-(u/.48)**4 - (v/.335)**4) + .15*slip + .072*grain
    border = np.minimum(.5-abs(u), .36-abs(v))
    mask = np.clip(edge*2.7, 0., 1.) * np.clip(border*14., 0., 1.)
    mask *= np.clip((above-.24)/1.4, 0., 1.)
    intact = .65 + .35*np.clip(2.4*slip + groups, -1., 1.)
    lift = (1.58 + (.76*bevel - .35*split)*intact + .27*slip + .29*groups
            + .105*grain + .057*chip - .57*cleft)
    rise = lift*mask - .68
    height = ground + rise
    pos = np.column_stack((local[:, 0], height, local[:, 1]))
    normals, tri, area = _triangulate(pos, n)
    # Measure distance over the lips. A top-down projection stretches
    # the material into pale vertical bands on the steep, broken faces.
    steps = np.linalg.norm(np.diff(pos.reshape(n, n, 3), axis=0), axis=2)
    travel = np.vstack((np.zeros(n), np.cumsum(steps, axis=0)))
    travel = .54*travel + .46*travel.mean(axis=1, keepdims=True)
    uv = np.column_stack((local[:, 0]*1.13, -travel.ravel()))
    uv += [x % JOINT_PERIOD, z % JOINT_PERIOD]
    tint = np.ones((len(u), 4), dtype="f")
    # Dark weathered volcanic rock, with pale veins along intersecting
    # joints. Retain the lighter dry faces on the tops of the blocks.
    vein = np.clip(1.-7.*abs(groups+.17*chip-.31*joint), 0., 1.)
    dark = np.clip(.067 + .048*groups + .026*grain + .028*chip + .057*vein
                   + .046*bevel, .027, .25)
    light = np.clip(.46+rise, .28, 1.) * (1.-.64*cleft) * (1.-.47*split)
    wet = np.clip(1.-(above+rise)/3.5, 0., 1.)
    tint[:, :3] = (dark*light*(1.-.45*wet))[:, None] * [.92, .91, .94]
    # Moss occupies shallow, sheltered ledges above the spray line.
    moss = np.clip((normals[:, 1]-.66)*4., 0., 1.) * np.clip(slip+grain*.51, 0., 1.)
    moss *= np.clip((above-2.6)/1.9, 0., 1.)
    tint[:, :3] *= 1.+moss[:, None]*[1.13, 1.28, -.41]
    return _split_edges(pos, normals, uv, tri, tint, area)


def _triangulate(pos, n):
    height = pos[:, 1]
    a = np.arange(n*n).reshape(n,n)[:-1,:-1].ravel()
    b, d, e = a+1, a+n, a+n+1
    tri = np.column_stack((a,d,b,b,d,e)).reshape(-1,3)
    # Choose the shorter diagonal across a split so a crack doesn't grow
    # a bright, needle-shaped face.
    flip = np.abs(height[a]-height[e]) < np.abs(height[b]-height[d])
    tri.reshape(-1,6)[flip] = np.column_stack((a,d,e,e,b,a))[flip]
    p, q, r = pos[tri].transpose(1,0,2)
    normals = np.zeros_like(pos)
    area = np.cross(q-p, r-p)
    for indices in tri.T:
        np.add.at(normals, indices, area)
    normals /= np.linalg.norm(normals, axis=1, keepdims=True)
    return normals, tri, area


def _split_edges(pos, normals, uv, tri, tint, area):
    # Split the normals at hard breaks only. No positions move, and
    # the shared edge and the contact skirt retain the same topology.
    unit = area / np.linalg.norm(area, axis=1, keepdims=True)
    faces, corners = np.where(np.einsum("ni,nji->nj", unit, normals[tri]) < .66)
    if len(faces):
        original = tri[faces, corners]
        tri[faces, corners] = len(pos) + np.arange(len(faces))
        pos = np.concatenate((pos, pos[original]))
        normals = np.concatenate((normals, unit[faces]))
        uv = np.concatenate((uv, uv[original]))
        tint = np.concatenate((tint, tint[original]))
    return pos, normals, uv, tri, tint
