"""An optional wayside camp for a graded island clearing.

Local +Z faces the arriving traveller. The canvas, cordage and timber use
metres throughout. Group primitives by material within a site so the cook
can simplify and cluster them without issuing a draw per peg or seam.
"""
from collections import defaultdict
import subprocess

import cv2
import numpy as np

from island_population import material, near_ground
from nvforest_scene import Model, png, read

UP = np.array([0., 1., 0.])


def axes(yaw):
    c, s = np.cos(yaw), np.sin(yaw)
    return np.array([[c, 0., -s], UP, [s, 0., c]])


def unit(x):
    return x / np.maximum(np.linalg.norm(x, axis=-1, keepdims=True), 1.e-12)


def textiles(folder):
    """Tile a dirty, worn warp and weft. Keep the weave in the normal map."""
    rng = np.random.default_rng(763)
    n = 1024
    y, x = np.indices((n, n), dtype=np.float32) * (2*np.pi/n)

    def dye():
        layer = np.zeros_like(y)
        for freq in (5, 11, 23, 58, 122, 240):
            field = rng.normal(size=(freq, freq)).astype('f')
            layer += cv2.remap(field, x*(freq/(2*np.pi)), y*(freq/(2*np.pi)),
                               cv2.INTER_CUBIC, borderMode=cv2.BORDER_WRAP)
        return layer

    warp = 176*x + .45*np.sin(7*y + .8*np.sin(12*x))
    weft = 164*y + .6*np.sin(17*x + .3*np.sin(19*y))
    cloud = dye()
    weave = np.cos(warp)+np.cos(weft)+.5*np.sin(.5*warp)*np.sin(.5*weft)
    height = .20*weave+.17*dye()+.25*cloud
    dx, dy = [np.roll(height, -1, k)-np.roll(height, 1, k) for k in (1, 0)]
    normal = unit(np.dstack((-dx, dy, np.full_like(x, 2.))))
    color = 165 + 6.1*cloud + 5.2*weave + rng.normal(0., 6., x.shape)
    png(folder/'Linen.png', np.clip(color, 46, 249).astype('u1'))
    png(folder/'LinenNormal.png', np.rint(127.5+127.5*normal[:, :, ::-1]).astype('u1'))
    # Crosscuts have curved growth rings and a few drying checks instead
    # of the plank texture used on the sides of the chest.
    x = x[:512, :512]/np.pi-.5
    y = y[:512, :512]/np.pi-.5
    grain = cloud[:512, :512]
    angle = np.arctan2(y, x)
    r = np.hypot(x, y)
    ring = r*(1.+.048*np.sin(3.*angle)+.038*np.cos(5.*angle))+.0025*grain
    lines = np.maximum(0., np.cos(315.*ring+1.5*np.sin(r*83.)))**3
    gray = 1.-.24*lines+.043*grain+.049*np.sin(angle*73.)*r
    for theta in (1.37, 2.78, -2.05, -.74, -.51):
        gap = np.abs(angle-theta+.049*np.sin(r*35.)+.012*grain)
        gray *= 1.-.67*np.clip(1.-gap/.025, 0., 1.)*np.clip((r-rng.uniform(.06, .26))*12., 0., 1.)
    png(folder/'Heartwood.png', np.clip(gray[:, :, None]*[96, 142, 175], 7, 250).astype("u1"))


def palette(model, sources):
    textiles(model.path.parent)
    ids = {key: material(model, sources, key) for key in ('bark_brown_02', 'lichen_rock')}
    ids["Heartwood"] = model.material("Heartwood", "Heartwood.png", False)
    if (sources/"qklp2op").is_dir():
        ids["Timber"] = material(model, sources, "qklp2op")
        model.doc["materials"][ids["Timber"]]["pbrMetallicRoughness"]["baseColorFactor"] = [.304, .334, .324, 1.]
    else:
        ids["Timber"] = ids["bark_brown_02"]
    # Reuse the same image indices for all the dyed bolts and trims.
    fabric = model.material("Ochre", "Linen.png", False)
    ids["Ochre"] = fabric
    ochre = model.doc["materials"][fabric]
    ochre["normalTexture"] = {"index": model.texture("LinenNormal.png")}
    for label, color, rough, metal in [
            ("Ochre", (.493, .238, .084), .91, 0.),
            ("Blaze", (1., .179, .018), .84, 0.),
            ("Hem", (.23, .102, .042), .77, 0.),
            ("Cord", (.76, .58, .36), .89, 0.),
            ("Tartan", (.34, .064, .034), .97, 0.),
            ("Wool", (.29, .265, .193), .95, 0.),
            ("Leaf", (.61, .26, .07), .93, 0.),
            ("Cinder", (.28, .239, .192), .96, 0.),
            ("Ash", (.033, .023, .017), .97, 0.),
            ("Brass", (.83, .51, .21), .42, .76),
            ("Iron", (.09, .074, .063), .57, .58),
            ("Glass", (.91, .68, .39), .17, .15)]:
        if label != "Ochre":
            ids[label] = len(model.doc["materials"])
            model.doc["materials"].append(dict(ochre, name=label))
        mat = model.doc["materials"][ids[label]]
        mat["pbrMetallicRoughness"] = dict(ochre["pbrMetallicRoughness"],
                                           baseColorFactor=[*color, 1.],
                                           metallicFactor=metal, roughnessFactor=rough)
        if label == "Glass":
            mat["emissiveFactor"] = [1., .46, .10]
    return ids


def ground_sampler(height, center, yaw, bumps, sea):
    # Batch the mesh samples once. The result is a small grid in pad space,
    # including a margin for the outermost stakes.
    offset = np.linspace(-10., 10., 161)
    grid = np.stack(np.meshgrid(offset, offset), axis=-1)
    xz = grid @ axes(yaw)[::2, ::2]+center[::2]
    bed = near_ground(height, xz, bumps, sea).reshape(grid.shape[:2])-center[1]

    def sample(x, z):
        x, z = np.broadcast_arrays((x+10)*8, (z+10)*8)
        ix, iz = np.floor(x).astype(int), np.floor(z).astype(int)
        u, v = x-ix, z-iz
        return ((1.-u)*(1.-v)*bed[iz, ix] + u*(1.-v)*bed[iz, ix+1] +
                (1.-u)*v*bed[iz+1, ix]+u*v*bed[iz+1, ix+1])
    return sample


class Site:
    def __init__(self, ground):
        self.ground = ground
        self.rng = np.random.default_rng(412)
        self.parts = defaultdict(list)

    def add(self, key, pos, norm, uv, triangles):
        self.parts[key].append((np.reshape(pos, (-1, 3)), np.reshape(norm, (-1, 3)),
                                np.reshape(uv, (-1, 2)), np.reshape(triangles, (-1, 3))))

    def batches(self):
        for key, parts in self.parts.items():
            pos, norm, uv, idx = zip(*parts)
            starts = np.cumsum([0]+[len(p) for p in pos[:-1]])
            faces = np.vstack([i+s for i, s in zip(idx, starts)])
            yield key, np.vstack(pos), np.vstack(norm), np.vstack(uv), faces

    def weathering(self, key, pos, norm):
        """Accumulated dirt and occlusion where fabric meets the soil."""
        x, y, z = pos.T
        altitude = y-self.ground(x, z)
        dust = np.clip((altitude+.04)*3.3, 0., 1.)
        accent = .35+.65*dust
        if key == "Ochre":
            u, _, w = ((pos-[-4.72, 0., -.68])@axes(.88).T).T
            panel = np.abs(np.sin((w+1.84)*(5.*np.pi/3.68)))
            wear = .82+.18*np.sin(2.27*x+.6*np.cos(5.1*z))*np.cos(2.43*z-.7*y)
            edge = (.52+.48*np.clip(panel*6., 0., 1.))
            accent *= wear*edge*(.63+.37*np.clip(altitude, 0., 1.))
            accent *= .81+.19*np.clip(np.abs(u), 0., 1.)
            accent *= .75+.25*np.clip(5.*(2.28-altitude), 0., 1.)
        if key == "Leaf":
            accent = .60+.25*np.sin(35*x+12.*z)+.12*np.cos(14*z)
        if key == "Timber":
            accent *= .71+.15*np.sin(z*12.+6.*y)+.14*np.cos(9.*x-11.*y)
        if key == "Heartwood":
            accent *= .40+.12*np.sin(z*12.+6.*y)+.08*np.cos(9.*x-11.*y)
        if key == "lichen_rock":
            accent *= .69+.31*norm[:, 1]
        colors = np.ones((len(pos), 4), dtype="f")
        colors[:, :3] = np.clip(accent[:, None], .07, 1.)
        return colors

    def cloth(self, key, pose, width, length, cols, rows, flip=False):
        u, v = np.meshgrid(np.linspace(0., 1., cols+1), np.linspace(0., 1., rows+1))
        p = pose(u, v)
        dv, du = np.gradient(p, axis=(0, 1))
        n = unit(np.cross(du, dv))
        a = np.arange(u.size).reshape(u.shape)[:-1, :-1].ravel()
        b = a+1
        c = b+cols
        idx = np.vstack((np.stack((a, b, c), 1), np.stack((b, c+1, c), 1)))
        self.add(key, p, -n if flip else n, np.stack((width*u, length*v), axis=-1),
                 idx[:, ::-1] if flip else idx)

    def rod(self, key, a, b, radius, tip=None, sides=10, ends=None):
        """A tapered timber or cord with separate end-grain caps."""
        a, b = np.asarray(a), np.asarray(b)
        tip = radius if tip is None else tip
        axis = b-a
        length = np.linalg.norm(axis)
        along = axis/length
        u = unit(np.cross(along, UP if abs(along[1]) < .99 else [1., 0., 0.]))
        v = np.cross(along, u)
        theta = np.linspace(0., np.pi*2., sides+1)
        ring = np.outer(np.cos(theta), u) + np.outer(np.sin(theta), v)
        edge = np.vstack((a+radius*ring, b+tip*ring))
        n = unit(ring + ((radius-tip)/length)*along)
        uv = np.stack(np.meshgrid(theta*radius, [0., length]), axis=-1)
        i = np.arange(sides)
        j = i+sides+1
        faces = np.vstack((np.stack((i, i+1, j), 1), np.stack((j, i+1, j+1), 1)))
        self.add(key, edge, np.vstack((n, n)), uv, faces)
        if ends:
            for z, h, r, sign in ((a, 0, radius, -1), (b, sides+1, tip, 1)):
                cap = np.vstack((z, edge[h:h+sides]))
                faces = np.stack((i*0, i+1, (i+1)%sides+1), 1)
                self.add(ends, cap, np.tile(along*sign, (len(cap), 1)),
                         np.stack(((cap-z)@u, (cap-z)@v), 1)+.5,
                         faces[:, ::sign])

    def plank(self, key, center, size, basis):
        """Flat-sawn boards with separate UVs on each side."""
        edges = np.asarray(size)[:, None]*basis*.5
        for axis in range(3):
            n, u, v = np.roll(edges, -axis, axis=0)
            for sign in (-1, 1):
                q = center+n*sign
                p = np.stack((q-u-v, q+u-v, q+u+v, q-u+v))
                uv = np.stack(((p-q)@unit(u), (p-q)@unit(v)), 1)
                idx = np.array([[0, 1, 2], [0, 2, 3]])
                self.add(key, p, np.tile(sign*unit(n), (4, 1)), uv, idx[:, ::sign])

    def shelter(self):
        # The ridge runs across the left-hand end of the clearing. Leave
        # the near flap free to tie back around the crossed support poles.
        frame = axes(.88)
        right, _, forward = frame
        center = np.array([-4.72, 0., -.68])
        center[1] = self.ground(*center[::2])
        ridge, span, half = 2.19, 1.53, 1.84

        def local(x, y, z):
            return center+np.stack(np.broadcast_arrays(x, y, z), axis=-1)@frame

        def floor(x, z):
            q = local(x, 0., z)
            return self.ground(q[..., 0], q[..., 2])-center[1]

        for side in (-1, 1):
            def fly(u, v):
                z = half*(2*v-1)
                # Five connected panels supported on a shallow catenary.
                belly = np.sin(np.pi*u)
                panel = np.sin(np.pi*5*v)**2
                arc = np.sin(np.pi*v)
                fold = .021*np.sin(21*u+17*v)+.012*np.cos(62*u-7*v)
                x = (span*(1.-u)+belly*(.11*panel-.091+1.31*fold))*side
                y = (.055+floor(span*side, z))*(1.-u) + u*(ridge-.138*arc)
                y += .022*panel-.043*belly+.014*fold
                return local(x, y, z)

            self.cloth("Ochre", fly, 2.67, 3.68, 34, 60, side < 0)

            def binding(u, v):
                return fly(u*.026, v)+.007*side*right

            self.cloth("Hem", binding, .069, 3.68, 2, 60, side < 0)
            for i in range(6):
                seam = i/5
                width = .013 if i in (0, 5) else .003
                start = np.clip(seam-.5*width, 0., 1.-width)

                def tape(u, v):
                    return fly(u, start+v*width)+.007*side*right

                self.cloth("Hem", tape, 2.67, 3.68*width, 34, 1, side < 0)
                if i not in (0, 2, 5):
                    continue
                z = half*(2*seam-1)
                stake = local(side*1.97, floor(side*1.97, z), z)
                top = stake+.19*UP+.05*right*side
                self.rod("bark_brown_02", stake-.14*UP, top, .026, ends="Timber")
                self.rod("Cord", fly(.29, seam), top-.05*UP, .009, sides=6)

            for end in (-1, 1):
                def curtain(u, v):
                    # Stitch both vertical edges to the same samples as the
                    # fly. Stop just under the pole so the final row has area.
                    lip = fly(.995*v, .5*(end+1.))
                    gathered = .31-.17*np.sin(np.pi*v) if end == 1 else 1.
                    t = 1.-(1.-u)*gathered
                    x = (lip-center)@right
                    base = floor(x, end*half)
                    pleat = (1.-.98*v)*np.sin(np.pi*u)*np.sin(23*u+3*v)
                    rise = (floor(x*t, end*half)-base)*(1.-v)
                    return (lip + ((t-1.)*x)[..., None]*right + rise[..., None]*UP +
                            (.049*pleat*end)[..., None]*forward)

                self.cloth("Ochre", curtain, 1.53, 2.19, 26, 34, side != end)
                if end == -1:
                    # An overlapping waterproof return along the back
                    # seam also closes the strip after LOD simplification.
                    def facing(u, v):
                        return (fly(v*.995, .028*u)+(.12*(1.-u))[..., None]*(-side*right)
                                -.008*UP)

                    self.cloth("Hem", facing, .17, 2.67, 3, 34, side > 0)
                if end == 1:
                    def tie(u, v):
                        return curtain(u, .429+v*.039)+.012*forward
                    self.cloth("Hem", tie, .17, .092, 26, 2, side < 0)
                    knot = tie(.53, .5)
                    self.rod("Hem", knot, knot+.068*forward-.031*UP, .042, .027, ends="Hem")
                    self.rod("Hem", knot+.045*forward, knot+.071*forward-.245*UP,
                             .018, .012, sides=6, ends="Hem")
                a = local(1.37*side, floor(1.37*side, half*end)-.11, 1.92*end)
                b = local(-.175*side, 2.45, 1.92*end)
                self.rod("bark_brown_02", a, b, .053, .036, ends="Timber")

        def crest(z):
            return local(0., 2.203-.128*np.cos(.79*z), z)

        spans = np.linspace(-2.05, 2.05, 11)
        for a, b in zip(spans[:-1], spans[1:]):
            self.rod("bark_brown_02", crest(a), crest(b), .039, ends="Timber")
        for end in (-1, 1):
            for h in np.linspace(2.15, 2.26, 5):
                self.rod("Cord", local(-.106, h, end*1.99), local(.106, h, end*1.99),
                         .012, sides=7, ends="Cord")
        # Groundsheet, a pad and a rolled blanket with two woven bands.
        def groundsheet(u, v):
            x, z = (2*u-1)*1.55, (2*v-1)*1.88
            tuck = .092*np.clip((np.abs(x)-1.36)/.19, 0., 1.)
            return local(x, floor(x, z)+.047+tuck, z)
        self.cloth("Hem", groundsheet, 3.10, 3.76, 24, 22, True)
        base = floor(-.4, .44)+.12
        self.plank("Wool", local(-.38, base, .35), (.89, .14, 2.), axes(.88))
        self.bedroll(local(-.38, base+.175, 1.), right, .96, .14, "Tartan", "Cord")
        hook = local(0., 2.19, 2.029)
        for key, low, high, a, b in [
                ("Iron", 0., .18, .007, .007), ("Brass", .18, .23, .046, .114),
                ("Glass", .23, .39, .075, .085), ("Brass", .39, .44, .101, .112)]:
            self.rod(key, hook-low*UP, hook-high*UP, a, b, sides=16, ends=key)
        for i in range(4):
            q = hook+.082*axes(np.pi*.5*i)[0]
            self.rod("Iron", q-.23*UP, q-.39*UP, .006, sides=5)

    def timber(self, a, b, radius, sides=18, taper=.87):
        """Bowed, irregular firewood with a cut face at either end."""
        along = unit(b-a)
        u = unit(np.cross(along, UP))
        v = np.cross(along, u)
        theta = np.linspace(0., np.pi*2., sides+1)
        phase, angle, grain = self.rng.uniform(0., 2.*np.pi, 3)
        age = self.rng.uniform(.89, 1.07)

        def section(x, z):
            a = 2*np.pi*x
            factor = 1.+.063*np.sin(3*a+phase)+.051*np.cos(5*a+angle)
            factor += .041*np.sin(4*a+11*z+grain)
            factor += .031*np.sin(9*a+2.6*z+grain)
            r = radius*factor*(1.-(1.-taper)*z)*age
            return r*np.cos(a), r*np.sin(a)

        def body(x, z):
            dx, dy = section(x, z)
            bow = .22*radius*np.sin(np.pi*z)
            return (a+z[..., None]*(b-a)+(dx+bow*np.cos(phase))[..., None]*u+
                    (dy+bow*np.sin(phase))[..., None]*v)

        self.cloth("bark_brown_02", body, 2.*np.pi*radius, np.linalg.norm(b-a), sides, 6)
        indices = np.arange(sides)
        for q, z, sign in ((a, 0., -1), (b, 1., 1)):
            dx, dy = section(theta[:-1]/(2.*np.pi), z)
            x, y = np.r_[0., dx], np.r_[0., dy]
            p = q+x[:, None]*u+y[:, None]*v
            uv = np.stack((x, y), 1)/(.64 if radius > .15 else .38)
            uv += self.rng.uniform(.464, .536, 2)
            faces = np.stack((indices*0, indices+1, (indices+1)%sides+1), 1)
            self.add("Heartwood", p, np.tile(along*sign, (len(p), 1)), uv, faces[:, ::sign])

    def bedroll(self, p, right, length, r, cloth, belt):
        """Cinched blanket with visible layers at the ends."""
        front = np.cross(right, UP)

        def roll(u, v, lift=0.):
            angle = 2*np.pi*np.asarray(u)
            gather = np.exp(-((np.abs(v-.5)-.30)/.048)**2)
            rumple = np.sin(7*angle+6*v)+.51*np.sin(11*angle+13*v)
            fold = r*(1.+.034*rumple-.101*gather+.026*np.cos(21*v))+lift
            axial = length*(v-.5)+.013*np.sin(3*angle+5*v)
            return (p+axial[..., None]*right+(np.cos(angle)*fold)[..., None]*UP+
                    (np.sin(angle)*fold)[..., None]*front)

        self.cloth(cloth, roll, r*6.28, length, 38, 28)
        for turn, end in ((-1., 0.), (1., 1.)):
            def coil(u, v):
                outside = roll(u, end)
                a = p+(turn*length*.5)*right
                amount = .06+.94*v
                wrapped = amount[..., None]*(outside-a)
                ridge = .006*np.cos(28*v-2.*np.pi*u)
                return a+wrapped+(turn*ridge)[..., None]*right
            self.cloth(cloth, coil, 1., .32, 38, 14, turn > 0)
            q = p+right*(turn*.48*length)
            self.rod("Hem", q, q+turn*.02*length*right, r*.075, ends="Hem")
        for t in (.20, .80):
            self.cloth(belt, lambda u, v: roll(u, t+(v-.5)*.064, .006), 1.15, .052, 38, 3)
            self.cloth("Hem", lambda u, v: roll(u, t+.039+.014*v, .008), 1.15, .012, 38, 1)
            q = roll(.116, np.array(t), .008)
            self.plank("Brass", q, (.043, .048, .012),
                       np.array([right, (UP-front)*.7071, (front+UP)*.7071]))

    def supplies(self):
        basis = axes(.32)
        right, _, front = basis
        base = np.array([-4.92, self.ground(-4.92, 1.94)-.026, 1.94])
        for i in range(4):
            self.plank("Timber", base+(.061+i*.12)*UP, (.996, .114, .585), basis)
        self.plank("Timber", base+.505*UP, (1.03, .061, .613), basis)
        for side in (-1, 1):
            anchor = base+.355*side*right
            for z in (-.312, .312):
                self.plank("Iron", anchor+.27*UP+z*front, (.051, .536, .018), basis)
                for y in (.07, .442):
                    q = anchor+y*UP+z*front
                    self.rod("Brass", q, q+.036*np.sign(z)*front, .014, ends="Brass")
            self.plank("Iron", anchor+.54*UP, (.051, .017, .63), basis)
        self.plank("Brass", base+.427*UP+.323*front, (.077, .155, .022), basis)
        for row in range(4):
            for i in range(4-row):
                z = 1.32
                x = -6.73+(i+row*.5)*.216
                p = np.array([x, self.ground(x, z)+.083+row*.18, z])
                angle = .18+self.rng.uniform(-.085, .085)
                axis = axes(angle)[2]*self.rng.uniform(.36, .51)
                self.timber(p-axis, p+axis, .111, sides=15, taper=.96)
        base = np.array([-5.36, self.ground(-5.36, 2.71)+.161, 2.71])
        self.bedroll(base, right, .86, .186, "Wool", "Tartan")

    def cobble(self, x, z, width, key="lichen_rock"):
        # A chipped oblate stone. Vary the profile of each ring stone, with
        # shared samples around the seam. Use a single fan at each pole.
        lat = np.arange(1, 8)*np.pi/8.
        lon = np.arange(12)*np.pi/6.
        pos = np.stack((np.outer(np.sin(lat), np.cos(lon)),
                        np.outer(np.cos(lat), np.ones_like(lon)),
                        np.outer(np.sin(lat), np.sin(lon))), axis=-1).reshape(-1, 3)
        pos = np.vstack((pos, UP, -UP))
        extent = width*self.rng.uniform([.82, .64, .77], [1.06, .97, 1.12])
        pos = np.sign(pos)*np.abs(pos)**.78*extent*self.rng.uniform(.85, 1.12, (len(pos), 1))
        i = np.arange(72)
        j = i+(i%12 != 11)*12-11
        s, t = i[:12], j[:12]
        idx = np.vstack((np.stack((i, j, i+12), 1), np.stack((j, j+12, i+12), 1),
                         np.stack((s*0+84, t, s), 1), np.stack((s*0+85, s+72, t+72), 1)))
        tri = pos[idx]
        face = np.cross(tri[:, 1]-tri[:, 0], tri[:, 2]-tri[:, 0])
        n = np.zeros_like(pos)
        for col in idx.T:
            np.add.at(n, col, face)
        origin = np.array([x, self.ground(x, z)+.13*width, z])
        uv = pos[:, ::2]+pos[:, 1:2]*[.27, .33]+self.rng.random(2)
        self.add(key, origin+pos, unit(n), uv, idx)

    def hearth(self):
        x, z = 4.65, .97
        p = np.array([x, self.ground(x, z), z])
        self.rod("Ash", p-.137*UP, p+.04*UP, .7, .525, sides=19, ends="Ash")
        for i in range(13):
            a = i*np.pi*2/13.
            q = p+axes(a)[0]*self.rng.uniform(.642, .72)
            self.cobble(q[0], q[2], self.rng.uniform(.159, .218))
        # Banks of grey ash in the lee of split charred logs.
        for i in range(45):
            angle = self.rng.uniform(0., 2*np.pi)
            spot = p+axes(angle)[0]*self.rng.uniform(.14, .565)
            self.cobble(spot[0], spot[2], self.rng.uniform(.044, .103),
                        "Ash" if i%4 == 0 else "Cinder")
        for i in range(7):
            axis = axes(i*2.35)
            q = p+axis[0]*self.rng.uniform(-.27, .27)+UP*(.073+.016*i)
            self.rod("Ash", q-.296*axis[2], q+.25*axis[2], .064, .052, ends="Ash")
            for _ in range(5):
                s = self.rng.uniform(-.284, .10)
                a = axes(self.rng.uniform(-1.3, 1.3))[0]
                v = a[0]*UP+a[2]*axis[0]
                line = q+.056*v+s*axis[2]
                self.rod("Cinder", line, line+self.rng.uniform(.045,.127)*axis[2],
                         .008, .015, sides=6)
        seat = np.array([6.29, 0., .67])
        v = axes(.77)[2]
        a, b = seat-1.11*v, seat+1.11*v
        a[1] = self.ground(*a[::2])+.178
        b[1] = self.ground(*b[::2])+.199
        self.timber(a, b, .239, sides=30, taper=.93)
        p = np.array([4.95, self.ground(4.95, -2.72), -2.72])
        self.rod("bark_brown_02", p-.22*UP, p+1.64*UP, .097, .073, ends="Timber")
        basis = axes(-.18)
        middle = p+UP*1.41+.101*basis[2]
        self.plank("Timber", middle, (1., .172, .062), basis)
        # Chamfer the tip of a trail marker using two short bevel boards.
        tip = np.pi/4.
        self.plank("Timber", middle+.5*basis[0], (.121, .121, .059),
                   np.array([[np.cos(tip), np.sin(tip), 0.],
                             [-np.sin(tip), np.cos(tip), 0.], [0., 0., 1.]])@basis)
        for h in (-.045, .045):
            self.rod("Iron", middle+h*UP, middle+h*UP+.048*basis[2], .015, ends="Iron")
        # A painted ridgeline and summit blaze. Stand the two chevrons
        # on the surface of the arrow, visible on both approaches.
        for face in (-1, 1):
            o = middle+.033*face*basis[2]

            def stripe(a, b, key):
                d = np.array(b)-a
                size = np.linalg.norm(d)
                u = (d[0]*basis[0]+d[1]*UP)/size
                orient = np.stack((u, np.cross(basis[2], u), basis[2]))
                q = (np.array(b)+a)*.5
                self.plank(key, o+q[0]*basis[0]+q[1]*UP, (size+.009, .021, .004), orient)

            stripe((-.397, -.043), (-.29, .054), "Hem")
            stripe((-.29, .054), (-.19, -.046), "Hem")
            stripe((-.2, -.028), (-.154, .019), "Hem")
            stripe((-.154, .019), (-.087, -.043), "Hem")
            stripe((.13, 0.), (.37, 0.), "Tartan")
            stripe((.314, .043), (.38, 0.), "Tartan")
            stripe((.314, -.043), (.38, 0.), "Tartan")
        for dx, dz in ((-.22, .1), (.15, .12), (.07, -.15)):
            self.cobble(p[0]+dx, p[2]+dz, .15)

    def litter(self):
        # Curl small fallen leaves across the track margins. Direct mesh
        # silhouettes avoid a separate, alpha-tested pile over the soil.
        rng = self.rng
        n = 130
        anchors = np.column_stack((rng.choice([-1., 1.], n)*rng.uniform(2.4, 6.7, n),
                                   rng.uniform(-5.4, 5.8, n)))
        p = anchors.repeat(13, axis=0)+rng.normal(0., [.38, .68], (13*n, 2))
        x, z = p.T
        mask = (np.abs(x) > 2.04) & (np.hypot(x, z) < 8.67)
        mask &= ~((x < -2.72) & (x > -7.52) & (z > -3.2) & (z < 1.57))
        mask &= np.hypot(x-4.65, z-.97) > .84
        self.leaves(p[mask])

    def leaves(self, p):
        rng = self.rng
        count = len(p)
        length = rng.uniform(.066, .137, count)
        angle = rng.uniform(0., np.pi*2, count)
        side = np.column_stack((np.cos(angle), -np.sin(angle)))
        axis = np.column_stack((np.sin(angle), np.cos(angle)))
        du = np.array([-.55, -.17, -.17, .18, .18, .49, -.08])
        dv = np.array([0., .20, -.20, .178, -.178, 0., 0.])
        rise = np.array([.094, .073, .082, .063, .056, .182, 0.])
        x, z = (p[:, None, :] + length[:, None, None] *
                (axis[:, None, :]*du[None, :, None]+side[:, None, :]*dv[None, :, None])).transpose(2, 0, 1)
        y = self.ground(x, z) + rng.uniform(.007, .022, (count, 1))+rise*length[:, None]
        vertices = np.stack((x, y, z), axis=-1).reshape(-1, 3)
        idx = np.array([[0, 1, 6], [0, 6, 2], [6, 1, 3], [6, 4, 2], [6, 3, 5], [6, 5, 4]])
        idx = (idx[None, :, :]+7*np.arange(count)[:, None, None]).reshape(-1, 3)[:, ::-1]
        tri = vertices[idx]
        face = np.cross(tri[:, 1]-tri[:, 0], tri[:, 2]-tri[:, 0])
        normal = np.zeros_like(vertices)
        for col in idx.T:
            np.add.at(normal, col, face)
        self.add("Leaf", vertices, unit(normal), vertices[:, ::2], idx)

    def board(self, center, size, basis):
        """Split plank with worn arrises, a lengthwise grain and crosscut ends."""
        length, height, depth = size
        # The long axis is local X. Each arris gets an uneven chamfer.
        shape = np.array([[-.77,-1.],[.76,-1.],[1.,-.84],[1.,.79],
                          [.77,1.],[-.83,1.],[-1.,.79],[-1.,-.82]])
        radius = .5*np.array([height, depth])
        t = np.linspace(-.5, .5, 17)
        pos = np.empty((len(t), len(shape), 3))
        pos[:, :, 0] = length*t[:, None]
        pos[:, :, 1:] = shape*radius+self.rng.uniform(-.0027, .0027, pos[:, :, 1:].shape)
        pos[:, :, 1] += .0038*np.sin(10.*t[:, None]+center[2])
        for end, sign in ((0, -1), (-1, 1)):
            rim = pos[end]
            p = np.vstack((rim.mean(axis=0), rim))
            i = np.arange(len(shape))
            tri = np.stack((i*0, i+1, (i+1)%len(i)+1), 1)
            self.add("Heartwood", center+p@basis, np.tile(sign*basis[0], (len(p), 1)),
                     .5+p[:, 1:]/.33, tri[:, ::sign])
        offset = self.rng.random(2)
        uv = np.zeros((len(t), 2, 2))
        uv[:, :, 0] = t[:, None]*length*.66
        k = 2*np.arange(len(t)-1)
        idx = np.vstack((np.stack((k, k+1, k+2), 1), np.stack((k+1, k+3, k+2), 1)))
        for i in range(len(shape)):
            p = pos[:, [i, (i+1) % len(shape)]]
            width = p[:, 1]-p[:, 0]
            uv[:, 1, 1] = uv[:, 0, 1]+np.linalg.norm(width, axis=1)*1.44
            n = unit(np.cross(width, np.gradient(p.mean(axis=1), axis=0)))
            self.add("Timber", center+p@basis, (n@basis).repeat(2, axis=0),
                     offset+uv, idx)
            uv[:, 0, 1] = uv[:, 1, 1]

    def slab(self, center, size, yaw, blaze=False):
        """A split stone with level beds, chipped shoulders and planar side UVs."""
        w, h, d = size
        # The first edge faces the track. Preserve a flat face there for paint.
        rim = np.array([[-.65, -1.], [.66, -1.], [1., -.48], [.96, .37],
                        [.53, .89], [-.46, 1.], [-.97, .44], [-1., -.41]])
        rim *= self.rng.uniform(.83, 1.09, rim.shape)*[.5*w, .5*d]
        ring = np.zeros((4, len(rim), 3))
        ring[:, :, ::2] = rim
        ring[0, :, ::2] *= self.rng.uniform(.71, .91, (len(rim), 1))
        ring[3, :, ::2] *= self.rng.uniform(.63, .93, (len(rim), 1))
        ring[1, :, 1] = self.rng.uniform(.08, .28, len(rim))*h
        ring[2, :, 1] = self.rng.uniform(.68, .93, len(rim))*h
        ring[3, :, 1] = h
        offset = self.rng.random(2)
        basis = axes(yaw)
        for i in range(len(rim)):
            j = (i+1) % len(rim)
            triangles = [[np.zeros(3), ring[0, i], ring[0, j]], [h*UP, ring[3, j], ring[3, i]]]
            for a, b in zip(ring, ring[1:]):
                triangles.extend(([a[i], b[i], b[j]], [a[i], b[j], a[j]]))
            tri = np.asarray(triangles)
            normals = unit(np.cross(tri[:, 1]-tri[:, 0], tri[:, 2]-tri[:, 0]))
            # Project on the face plane, including the returns and bevels.
            edge = rim[j]-rim[i]
            right = np.tile(unit([edge[0], 0., edge[1]]), (len(tri), 1))
            right[:2] = [1., 0., 0.]
            uv = np.stack((right, unit(np.cross(normals, right))), 2)
            self.add("lichen_rock", center+tri@basis, (normals@basis).repeat(3, axis=0),
                     offset+tri@uv, np.arange(tri.size//3))
        if blaze:
            a, b = ring[1, :2].copy()
            a[1] = b[1] = .477*h
            n = unit(np.cross(UP, b-a))
            # The ragged ends follow the facet, offset 2 mm to clear the stone.
            u = np.array([.173, .195, .23, .42, .61, .782, .806, .831])
            brush = np.array([[.15, .16], [.04, .32], [.06, .30], [.05, .37],
                              [.08, .35], [.05, .33], [.09, .27], [.15, .27]])
            p = a+(b-a)*u[:, None, None]+(.18-brush[:, :, None])*h*UP+.002*n
            k = 2*np.arange(len(u)-1)
            idx = np.vstack((np.stack((k, k+2, k+1), 1), np.stack((k+1, k+2, k+3), 1)))
            self.add("Blaze", center+p@basis, np.tile(n@basis, (u.size*2, 1)),
                     np.stack((np.broadcast_to(u[:, None], brush.shape), brush), 2), idx)

    def cairn(self, x, z):
        """Stagger the joints above two courses of rubble, then bridge them with slabs."""
        y = self.ground(x, z)-.098
        for i, count in enumerate([8, 6]):
            for j in range(count):
                a = (j+.38*i)*2.*np.pi/count
                r = self.rng.uniform(.408, .466)-.104*i
                pos = [x+r*np.sin(a), y, z+r*np.cos(a)]
                self.slab(pos, (self.rng.uniform(.33, .455), .197, self.rng.uniform(.34, .53)),
                          a+self.rng.uniform(-.19, .19))
            y += .19
        self.slab([x-.02, y, z-.188], (.774, .199, .415), .17, blaze=True)
        self.slab([x+.01, y, z+.178], (.731, .199, .397), -.18)
        self.slab([x-.034, y+.192, z-.013], (.649, .164, .583), -.284)
        self.slab([x+.038, y+.35, z+.039], (.447, .124, .364), .13)
        self.slab([x-.018, y+.47, z+.027], (.318, .088, .24), -.32)

    def rest_stop(self):
        """A low split-log seat and way cairn framing a 2 m clear approach."""
        cx, cz = 2., .36
        base = self.ground(cx, cz)
        # Two flared stumps carry both boards. Posts lean away from the
        # sitter and pass through the back rest, held with forged pins.
        for x in (cx-.61, cx+.61):
            h = self.ground(x, cz)
            self.rod("bark_brown_02", [x, h-.14, cz], [x, base+.38, cz],
                     .265, .184, 18, "Heartwood")
            for t in np.arange(6)*np.pi/3:
                dx, dz = np.cos(t), np.sin(t)
                foot = [x+.35*dx, self.ground(x+.35*dx, cz+.35*dz)-.045, cz+.35*dz]
                self.rod("bark_brown_02", [x+.136*dx, h+.255, cz+.136*dz],
                         foot, .081, .044, 8)
            self.timber(np.array([x, self.ground(x, cz-.21)-.09, cz-.21]),
                        np.array([x, base+.989, cz-.338]), .070, 15)
            self.rod("Iron", [x, base+.795, cz-.396], [x, base+.795, cz-.155], .015)
            self.rod("Iron", [x, base+.795, cz-.401], [x, base+.795, cz-.383], .022, sides=8)
            for z in (cz-.09, cz+.17):
                self.rod("Iron", [x, base+.34, z], [x, base+.461, z], .011)
        for z, length in ((cz-.08, 1.89), (cz+.152, 1.85)):
            self.board(np.array([cx, base+.400, z]), [length, .113, .223], np.eye(3))
        self.timber(np.array([cx-.943, base+.380, cz+.244]),
                    np.array([cx+.923, base+.381, cz+.244]), .063, 17)
        basis = np.array([[1., 0., 0.], [0., np.cos(.13), -np.sin(.13)],
                          [0., np.sin(.13), np.cos(.13)]])
        self.board(np.array([cx, base+.80, cz-.23]), [1.73, .186, .071], basis)
        self.timber(np.array([cx-.864, base+.873, cz-.248]),
                    np.array([cx+.87, base+.898, cz-.248]), .033, 12)

        x, z = -2.29, 1.02
        self.cairn(x, z)
        # Fallen chips and a few leaves in the lee of each object.
        for i in range(110):
            t = self.rng.uniform(0., 2.*np.pi)
            r = self.rng.uniform(.53, 1.19)
            self.cobble(x+r*np.cos(t), z+r*np.sin(t), self.rng.uniform(.015, .068))
        p = self.rng.normal([2., .36], [.84, .71], (280, 2))
        p[140:] += [-4.29, .66]
        self.leaves(p[(np.abs(p[:, 0]) > 1.2) & (np.linalg.norm(p, axis=1) < 3.42)])

    def build(self):
        self.shelter()
        self.supplies()
        self.hearth()
        self.litter()


def stage(out, library, tools, roads, lines):
    if not roads.camps and not roads.rests:
        return
    from forest_descent import load_height
    terrain = out/"terrain"
    height = load_height(terrain)
    effects = read(terrain/"world.effects")
    snow_line = effects.get("assetPalettes", {}).get("powder", {}).get("altitudeLine", 0.)
    bumps = .01*effects.get("snowBumpsCm", 0.) if snow_line > 0 else 0.
    sea = effects.get("waterLevel", 29.)
    folder = out/"content/models/Camp"
    folder.mkdir(exist_ok=True, parents=True)
    model = Model(folder/"Camp.gltf", canopy=False)
    try:
        ids = palette(model, library/"sources")
        sites = [("TrailCamp", Site.build, *c) for c in roads.camps]
        sites.extend(("Lookout", Site.rest_stop, *c) for c in roads.rests)
        for i, (name, make, center, yaw) in enumerate(sites):
            sample = ground_sampler(height, center, yaw, bumps, sea)
            site = Site(sample)
            make(site)
            for key, pos, norm, uv, idx in site.batches():
                label = f"{name}_{i}_{key}"
                mesh = model.mesh(label, ids[key], pos, norm, uv, idx, instanced=True,
                                 colors=site.weathering(key, pos, norm))
                model.instance(mesh, label, center, yaw)
        model.save()
    finally:
        model.blob.close()
    subprocess.run([tools/"Import", model.path, "--lods", "on", "--meshlets", "on",
                    "--impostor", "off", "--force"], cwd=tools, check=True)
    lines.append('source -n 0 -p "models/Camp/Camp.geometry" -name "Camp" -resident -t 0 0 0 0 0 0;')
