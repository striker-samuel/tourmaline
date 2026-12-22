# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
"""Sculpt the 4 m powder patch in Blender and sample its evaluated surface.

Use a square, greyscale height study. The input need not be periodic.
The export contains displacements in metres, with positive row pointing
down the reference. It is an intermediate asset for island_materials.
"""
import argparse
from pathlib import Path
import sys

import numpy as np


SIDE = 512
PERIOD = 4.


def fold_height(source, u, v):
    """Blend overlapping copies with matching values and slopes at the seam."""
    size = len(source)
    if source.shape != (size, size) or size < SIDE or not np.isfinite(source).all():
        raise ValueError(f"Expected a square, finite height field of at least {SIDE} samples")
    overlap = .19
    def coords(st):
        d = np.mod(st, 1.)
        w = np.minimum(1., d/overlap)
        w *= w*(3.-2.*w)
        return d, w

    def sample(x, z):
        x, z = [np.clip(q, 0., 1.+overlap)*((size-1)/(1.+overlap)) for q in (x, z)]
        i = np.minimum(x.astype(int), size-2)
        j = np.minimum(z.astype(int), size-2)
        a = source[j, i] + (source[j, i+1]-source[j, i])*(x-i)
        b = source[j+1, i] + (source[j+1, i+1]-source[j+1, i])*(x-i)
        return a + (b-a)*(z-j)

    x, wx = coords(u)
    z, wz = coords(v)
    upper = sample(x,z)*wx + sample(x+1.,z)*(1.-wx)
    lower = sample(x,z+1.)*wx + sample(x+1.,z+1.)*(1.-wx)
    return upper*wz + lower*(1.-wz)


def drift(source):
    z, x = np.indices((SIDE, SIDE), dtype=np.float32)/SIDE
    # Warp the shell with periodic terms, leaving no repeated straight seam.
    tau = 2*np.pi
    raw = fold_height(source, x+.011*np.sin(tau*(z+2*x)),
                      z+.009*np.sin(tau*(2*x-3*z)))
    raw -= raw.mean()
    spread = raw.std()
    if spread < 1.e-5:
        raise ValueError("Snow reference has no relief")
    raw /= spread
    # Wind shoulders supply the long shapes. Keep ledges in the reference
    # at centimetre scales. All frequencies below are cycles per four metres.
    fx = np.fft.rfftfreq(SIDE)*SIDE
    fz = np.fft.fftfreq(SIDE)*SIDE
    k2 = fx[None,:]**2 + fz[:,None]**2
    def band(field, lo, hi):
        response = (1.-np.exp(-k2/lo**2))*np.exp(-k2/hi**2)
        h = np.fft.irfft2(np.fft.rfft2(field)*response)
        return h/max(h.std(), 1.e-6)
    rng = np.random.default_rng(12843)
    puffs = band(rng.normal(size=raw.shape), 4., 13.)
    relief = .012*band(raw, 1.5, 11.) + .004*band(raw, 8., 46.)
    relief += .007*puffs + .003*np.maximum(puffs, 0.)**2
    return .071*np.tanh((relief-relief.mean())/.071)


def powder_maps(field, maps):
    """Combine the 4 m sculpture with millimetre-scale scanned structure.

    The output pair packs sRGB colour and linear roughness, then tangent
    XY (+V down), normalized displacement and linear sky visibility.
    """
    import cv2
    from island_noise import periodic_cubic
    if field.shape != (SIDE, SIDE) or not np.isfinite(field).all() or np.max(np.abs(field)) > .08:
        raise ValueError("Invalid 4 m snow displacement")
    size = 2048
    bed = periodic_cubic(field.astype('f'), size)
    phase = np.arange(size,dtype="f")*(2*np.pi/size)
    # Shear two metres of scanned snow across each half of the patch.
    # All source maps follow the same warp, including the snow grains.
    u = np.arange(size, dtype='f')[None,:] + 47*np.sin(phase[:,None]) + 27*np.cos(phase[None,:]*2)
    v = np.arange(size, dtype='f')[:,None] + 31*np.cos(phase[None,:]) + 28*np.sin(phase[:,None]*2)

    def scan(name, rgb=False):
        src = maps(name, rgb)
        if src is None or src.shape != ((1024,1024,3) if rgb else (1024,1024)) or src.dtype != np.uint8:
            raise ValueError(f"Expected 1024 square scan of {name}")
        return cv2.remap(src, u, v, cv2.INTER_LINEAR, borderMode=cv2.BORDER_WRAP).astype('f') / 255.

    def blurred(h, r):
        padded = np.pad(h, r, mode="wrap")
        return cv2.GaussianBlur(padded, (r*2+1,)*2, r*.4)[r:-r,r:-r]

    def channel(x):
        return np.rint(x*255).clip(0,255).astype('u1')

    crystals = scan("Displacement")
    surface = bed+.006*(crystals-blurred(crystals,10))
    # Derive long slopes in metres. Avoid differentiating the resampled
    # micro-height twice by using the scan normal for the short scales.
    detail = scan("nor_gl", True)[:,:,:2]*2-1
    nx, ny = detail[:,:,0]*.63, -detail[:,:,1]*.63
    # Transform the micro-slopes through the same UV Jacobian.
    dx = nx*(1.-54*(2*np.pi/size)*np.sin(2*phase[None,:])) - ny*(31*2*np.pi/size)*np.sin(phase[None,:])
    dy = ny*(1.+56*(2*np.pi/size)*np.cos(2*phase[:,None])) + nx*(47*2*np.pi/size)*np.cos(phase[:,None])
    dx += (np.roll(bed,1,1)-np.roll(bed,-1,1))*(size/(2*PERIOD))
    dy += (np.roll(bed,1,0)-np.roll(bed,-1,0))*(size/(2*PERIOD))
    scale = .5 / np.sqrt(1.+dx*dx+dy*dy)
    bowl = np.clip((blurred(bed,36)-bed)*110.,0.,1.)
    cavity = (.54 + .46*scan("AO")) * (1.-.46*bowl)
    relief = np.stack([channel(.5+dx*scale),channel(.5+dy*scale),
                       channel(.5+surface/.16),channel(cavity)],axis=-1)
    color = scan("Diffuse",True)
    color *= np.array([1.32,1.37,1.40],dtype="f")
    color *= 1.-bowl[:,:,None]*np.array([.21,.14,.057],dtype='f')
    roughness = np.clip(.51+.47*scan("Rough")-.07*bowl,.52,.97)
    return np.dstack((channel(np.minimum(.98,color)), channel(roughness))), relief


def pack(study, sources, target):
    import cv2
    def load(name, rgb):
        path = sources / "snow_02" / (name+".png")
        src = cv2.imread(str(path), cv2.IMREAD_COLOR if rgb else cv2.IMREAD_GRAYSCALE)
        if src is None:
            raise ValueError(f"Missing snow scan at {path}")
        return cv2.cvtColor(src, cv2.COLOR_BGR2RGB) if rgb else src
    with np.load(study, allow_pickle=False) as sculpted:
        if float(sculpted["period"]) != PERIOD:
            raise ValueError("The terrain shader uses 4 m powder patches")
        color, relief = powder_maps(sculpted["height"], load)
    target.mkdir(parents=True, exist_ok=True)
    np.savez(target / "snow_02.npz", color=color, relief=relief)


def sculpt(image, target, save=None):
    import bpy
    bpy.ops.wm.read_factory_settings(use_empty=True)
    ref = bpy.data.images.load(str(image.resolve()))
    ref.colorspace_settings.name = 'Non-Color'
    values = np.empty(len(ref.pixels), np.float32)
    ref.pixels.foreach_get(values)
    w, h = ref.size
    field = drift(values.reshape(h, w, -1)[::-1, :, 0])
    # Surround the final mesh with periodic neighbours. The smooth
    # modifier only sees real neighbouring geometry at the output edge.
    margin = 4
    cells = SIDE + 2*margin
    bpy.ops.mesh.primitive_grid_add(x_subdivisions=cells, y_subdivisions=cells, size=PERIOD*cells/SIDE)
    obj = bpy.context.active_object
    obj.name = "Wind crust"
    verts = obj.data.vertices
    xyz = np.empty(3*len(verts), np.float32)
    verts.foreach_get("co", xyz)
    xy = xyz.reshape(-1,3)
    ix, iz = np.rint(xy[:, :2].T*(SIDE/PERIOD)).astype(int)
    ix, iz = ix + SIDE//2, SIDE//2 - iz
    if len(verts) != (cells+1)**2:
        raise RuntimeError("Unexpected grid topology")
    xy[:, 2] = field[iz % SIDE, ix % SIDE]
    verts.foreach_set("co", xyz)
    obj.data.update()
    smooth = obj.modifiers.new("Slump steep edges", 'SMOOTH')
    smooth.factor = .61
    smooth.iterations = 3
    smooth.use_x, smooth.use_y, smooth.use_z = False, False, True
    depsgraph = bpy.context.evaluated_depsgraph_get()
    mesh = obj.evaluated_get(depsgraph).data
    mesh.vertices.foreach_get("co", xyz)
    out = np.empty((cells+1,cells+1), 'f')
    out[iz+margin, ix+margin] = xy[:,2]
    grid = out[margin:-margin, margin:-margin]
    if not (np.allclose(grid[0],grid[-1],atol=1.e-6) and np.allclose(grid[:,0],grid[:,-1],atol=1.e-6)):
        raise ValueError("Discontinuous edges after evaluating the drift")
    target.parent.mkdir(parents=True, exist_ok=True)
    with target.open('wb') as stream:
        np.savez(stream, height=grid[:-1,:-1], period=PERIOD)
    print(f"Wind crust {len(mesh.polygons)} quads. Height range {grid.min():.4f} to {grid.max():.4f} m")
    if save:
        bpy.data.images.remove(ref)
        bpy.ops.wm.save_as_mainfile(filepath=str(save.resolve()), compress=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--height", type=Path, help="Blender input height reference")
    mode.add_argument("--pack", type=Path, help="Assemble a 2K snow tile from the sculpted NPZ")
    parser.add_argument("--sources", type=Path, help="Directory containing snow_02 scans")
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--blend", type=Path)
    args = parser.parse_args(sys.argv[sys.argv.index("--")+1:] if "--" in sys.argv else None)
    if args.pack:
        if args.sources is None or args.blend:
            parser.error("--pack requires --sources and does not take --blend")
        pack(args.pack, args.sources, args.out)
    else:
        sculpt(args.height, args.out, args.blend)
