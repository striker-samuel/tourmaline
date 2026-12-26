"""Blender background authoring of meadow and beach grass sprites and two ground scatter meshes.
Run with --background --factory-startup --python tools/island_ground_assets.py -- <library>.
"""
import argparse
import json
import math
from pathlib import Path
import random
import sys

import bpy
import bmesh


def stones(rng, clump):
    # A knocked-down, asymmetric icosahedron plus a smaller satellite chip.
    points, corners = [], []
    for x, z, width, tall, sub in clump:
        bm = bmesh.new()
        if sub:
            bmesh.ops.create_icosphere(bm, subdivisions=1, radius=1)
        else:
            # A water-worn chip with the same twelve triangles as a cube.
            # Tilt the waist and offset the crown to break the silhouette.
            rim = [bm.verts.new((math.cos(a), math.sin(a), .18*math.sin(2*a)))
                   for a in (i*math.pi/3 for i in range(6))]
            top = bm.verts.new((-.21, .08, .74))
            bottom = bm.verts.new((.16, -.09, -.64))
            for i, v in enumerate(rim):
                bm.faces.new([rim[i-1], v, top])
                bm.faces.new([v, rim[i-1], bottom])
        bm.verts.index_update()
        start = len(points)
        for v in bm.verts:
            a, b, c = v.co
            p = rng.uniform(.76, 1.15)
            points.append([round(x + (a + .21*c)*width*p, 4), round(c*tall*p, 4),
                           round(z - b*width*p*.76, 4)])
        for f in bm.faces:
            corners.extend(start + v.index for v in f.verts)
        bm.free()
    return dict(positions=points, indices=corners, terrainMaterial=3)


def scanned_chip(path):
    """Fit the first granite scan to the existing 32-triangle procedural draw."""
    import numpy as np
    with np.load(path) as scan:
        positions = np.unique(scan["vertices"][scan["indices"].ravel(), :3], axis=0)
    # Ground scans often have no underside. At a rut or a change of slope
    # the cut edge becomes visible. Close the small chip before decimation
    # so the underside shares the original vertex and triangle budget.
    hull = bmesh.new()
    try:
        verts = [hull.verts.new(p) for p in positions]
        bmesh.ops.convex_hull(hull, input=verts, use_existing_faces=False)
        bmesh.ops.delete(hull, geom=[v for v in verts if not v.link_faces], context='VERTS')
        bmesh.ops.triangulate(hull, faces=list(hull.faces), quad_method='BEAUTY', ngon_method='BEAUTY')
        hull.verts.index_update()
        positions = [tuple(v.co) for v in hull.verts]
        triangles = [tuple(v.index for v in f.verts) for f in hull.faces]
    finally:
        hull.free()
    mesh = bpy.data.meshes.new("Chip")
    mesh.from_pydata(positions, [], triangles)
    mesh.update()
    obj = bpy.data.objects.new("Chip", mesh)
    bpy.context.scene.collection.objects.link(obj)
    try:
        # Keep the scan library intact. Only the small inline mesh is
        # simplified here. Full scene meshes still use the import pipeline.
        mod = obj.modifiers.new("Scatter", "DECIMATE")
        mod.use_collapse_triangulate = True
        mod.ratio = min(1., 28. / len(triangles))
        bpy.context.view_layer.update()
        result = obj.evaluated_get(bpy.context.evaluated_depsgraph_get())
        reduced = result.data
        reduced.calc_loop_triangles()
        points = np.array([v.co[:] for v in reduced.vertices])
        faces = np.array([tri.vertices[:] for tri in reduced.loop_triangles])
        if not 4 <= len(faces) <= 32 or not np.isfinite(points).all():
            raise ValueError(f"Bad scatter mesh from {path}")
        edges = np.concatenate((faces[:, :2], faces[:, 1:], faces[:, [2, 0]]))
        if np.any(np.unique(np.sort(edges, axis=1), axis=0, return_counts=True)[1] != 2):
            raise ValueError(f"Open scatter mesh from {path}")
        # Redistribute short edges, then project each relaxed vertex
        # back onto the scan hull to avoid shrinking the silhouette.
        from mathutils.bvhtree import BVHTree
        surface = BVHTree.FromPolygons(positions, triangles, all_triangles=True)
        for _ in range(3):
            edges = np.vstack((faces[:, :2], faces[:, 1:], faces[:, [2, 0]]))
            center = np.zeros_like(points)
            np.add.at(center, edges[:, 0], points[edges[:, 1]])
            center /= np.bincount(edges[:, 0])[:, None]
            points = np.array([surface.find_nearest(p)[0][:] for p in points*.64 + center*.36])
        # Keep the floor inside the stone, even after the reduction shifts
        # the lowest point. A slightly sunken base hides the cut underside.
        points -= (points.max(0) + points.min(0))*.5
        points /= np.ptp(points, axis=0).max()
        points[:, 1] -= .06 * np.ptp(points[:, 1])
        # A wide flake can balance on a crest with its entire dark
        # underside visible. Seat the rim below the tangent plane,
        # leaving the scan's central ridge and plan silhouette intact.
        radius = np.linalg.norm(points[:, ::2], axis=1)
        points[:, 1] -= .18 * np.clip((radius-.21)/.29, 0., 1.)
        points = points.round(5)
        a, b, c = points[faces].transpose(1,0,2)
        if np.min(np.linalg.norm(np.cross(b-a,c-a),axis=1)) < 1.e-6:
            raise ValueError(f"Degenerate triangles after reducing {path}")
        return dict(positions=points.tolist(), indices=faces.ravel().tolist(), terrainMaterial=3)
    finally:
        bpy.data.objects.remove(obj, do_unlink=True)
        bpy.data.meshes.remove(mesh)


def meadow_grass(strip, rng):
    for family in range(4):
        offset = family % 2 + .5
        base = 1 - family // 2 + .024
        for blade in range([58,36,49,32][family]):
            x = rng.uniform(-.135,.135)
            drape = rng.uniform(-.29,.29)
            length = rng.uniform(.32,.865) * (1.-.86*abs(drape))
            w = rng.uniform(.004,.012)
            lean = -.046 if family % 2 else .043
            shade = rng.randrange(5)
            t = [i/8 for i in range(9)]
            xs = [offset+x+drape*s**1.58+lean*s for s in t]
            zs = [base+length*(s + abs(drape)*(s-1.6*s*s)) for s in t]
            strip(xs,zs,[w*(1.-s**1.3)+.0003 for s in t],shade,blade*.002)
        # Fine, bent stems with irregular seed panicles. Vary height,
        # spacing and droop so the silhouette survives a crossed card.
        for i in range([4, 0, 2, 6][family]):
            x = offset + rng.uniform(-.135, .135)
            lean = rng.uniform(-.26, .26)
            height = rng.uniform(.59, .89)
            bend = rng.uniform(-.045, .045)
            def stem(t):
                return x+lean*t**1.7+bend*t, base+height*t
            samples = [stem(j/8) for j in range(9)]
            strip(*zip(*samples), [.0036-.0021*j/8 for j in range(9)], 3, -.01)
            for k in range(rng.randint(10, 20)):
                t = rng.uniform(.795, 1.)
                u, v = stem(t)
                reach = rng.uniform(.006, .021) * rng.choice([-1, 1])
                lift = rng.uniform(.013, .036)
                strip([u, u+reach*.75, u+reach+lean*lift],
                      [v, v+lift*.62, v+lift], [.001, rng.uniform(.0018,.004), .00025],
                      rng.choice([3,4,5]), -.012)


def beach_grass(strip):
    """Two clumps of marram for the dry cells in the verge atlas."""
    rng = random.Random(26148)
    for family in range(2):
        center = family + .5
        # The outer leaves fold down under their own weight. New growth
        # stays upright in the middle, leaving gaps between the panicles.
        for j in range((99, 78)[family]):
            spread = rng.uniform(-1., 1.)
            root = center + .071*spread + rng.uniform(-.024, .024)
            angle = .84*spread + rng.uniform(-.35, .35)
            bend = rng.uniform(.68, 1.94)*angle
            length = rng.uniform(.39, .87) - .22*abs(spread)
            width = rng.uniform(.0034, .0071)
            xs, zs, widths = [root], [.018], [width]
            for k in range(1, 13):
                t = k/12
                direction = angle*(.43+.15*t) + t**1.67*bend + family*.21*t
                x = xs[-1] + math.sin(direction)*length/12
                # Shorten a wayward tip before reaching its neighbour.
                if abs(x-center) > .477:
                    break
                xs.append(x)
                zs.append(zs[-1]+math.cos(direction)*length/12)
                widths.append(max(.0004, width*(1.-t**1.5)))
            widths[-1] = .00035
            # New blades stay green in the shelter of the older growth.
            shade = rng.choice([1, 2, 2, 3, 4, 5] if family else [0, 1, 2, 3, 4])
            if abs(spread) < .35:
                shade = max(0, shade-1)
            strip(xs, zs, widths, shade, .001*j)
        # Old leaves buckle over the growing crown and trail across
        # the sand. Keep a little open space under each hooked tip.
        litter = random.Random(6811 + family)
        for j in range((42, 33)[family]):
            sign = 1. if j % 2 else -1.
            root = center + sign*litter.uniform(.032, .115)
            run = sign*litter.uniform(.11, .326)
            arch = litter.uniform(.06, .235)
            end = litter.uniform(-.041, .081)
            wave = litter.uniform(.008, .033)
            phi = litter.uniform(-math.pi, math.pi)
            width = litter.uniform(.0015, .0037)
            xs, zs, widths = [], [], []
            for k in range(23):
                t = k/22.
                x = root + run*t
                bend = math.sin((3.4+1.5*abs(phi))*math.pi*t+phi)
                z = (.015 + (end-.015)*t + 4.*arch*t*(1.-t)**2
                     + wave*t*math.sin(math.pi*t)*bend)
                if z < .009:
                    break
                xs.append(x)
                zs.append(z)
                widths.append(width*(1.-.94*t*t))
            strip(xs, zs, widths, litter.choice([1, 2, 3, 3, 4, 5]), -.025-.001*j, follow=True)
        for j in range((5, 11)[family]):
            root = center+rng.uniform(-.048, .048)
            lean = rng.uniform(-.29, .26)+.082*family
            height = rng.uniform(.56, .91)
            def stem(t):
                return root+lean*t**1.6, .018+height*t
            strip(*zip(*(stem(k/10) for k in range(11))), [.0038-.00013*k for k in range(11)], 3, -.01)
            for k in range(16):
                u, v = stem(.86+.008*k)
                reach = rng.uniform(.004, .011)*(1 if k%2 else -1)
                lift = rng.uniform(.017, .036)
                strip([u, u+reach*.75, u+reach+lean*lift],
                      [v, v+lift*.55, v+lift], [.001, .0036, .0003], rng.choice([4,5]), -.012)


def author(library, *, scree_only=False, marram_only=False):
    rng = random.Random(5581)
    target = library / "ground"
    target.mkdir(parents=True, exist_ok=True)
    if marram_only:
        render_tufts(rng, target / "marram.png", beach=True)
        return
    nodes, links = [], []
    for i, (colour, scale, density, shape) in enumerate((
        ((.87, .92, .91), .53, .005, [(0,0,.37,.27,1), (.48,-.19,.151,.093,0)]),
        ((1.24,1.14,1.03), .29, .017, [(0,0,.27,.15,0), (-.36,.2,.17,.13,1)]),
    )):
        n = i*2+1
        nodes.append(dict(id=n, type="TerrainScatter", xy=[0,i*320],
                          values=dict(density=density, meadow=.86, heath=.5, wetland=1, alpine=0)))
        nodes.append(dict(id=n+1, type="GpuMeshInstances", xy=[270,i*320],
                          values=dict(scale=scale, siteSeed=(10938810, 705203)[i],
                                      ceiling=1310, red=colour[0], green=colour[1],
                                      blue=colour[2], riverBankBoost=3.5 if i == 0 else 2.4,
                                      shapeVariation=.95 if i == 0 else .43,
                                      # Only loose chips wash into the wheel tracks.
                                      # Full slabs remain on the bank and outcrops.
                                      roadDeposit=0. if i == 0 else 1.,
                                      meadowPockets=0. if i == 0 else 1.), mesh=stones(rng,shape)))
        links.append([i+1,n,n+1,"source"])
    scans = sorted((target / "turf/stones").glob("Aset_rock_granite_*.npz"))
    if scans:
        nodes[1]["mesh"] = scanned_chip(scans[0])
        nodes[1]["values"].update(red=.80, green=.83, blue=.79)
    # Raise the fine chips to the peaks. The larger scan follows the
    # lower snow belt only, sharing the existing candidate budget.
    prototypes = library / "prototypes"
    if (any(prototypes.glob("Alpine_Aset_rock_*.npz")) and
            all(any(prototypes.glob(f"cornice/Alpine_Aset_rock_{kind}_*.npz"))
                for kind in ("granite", "volcanic"))):
        if scans:
            nodes[0]["values"].update(alpine=.82)
            nodes[1]["values"].update(ceiling=2270)
        nodes[2]["values"].update(alpine=.23)
        nodes[3]["values"].update(ceiling=4600)
    (target/"scree.procedural").write_text(json.dumps(dict(version=1,nodes=nodes,links=links),indent=2))
    (target/"scree.procedural.meta").write_text(
        "guid=83f75f9e14d0484da83ce17ac856ee2b\nimporter=procedural\nversion=1\n")
    if scree_only:
        return

    render_tufts(rng, target / "tufts.png")
    render_tufts(rng, target / "marram.png", beach=True)


def render_tufts(rng, path, *, beach=False):
    bpy.ops.wm.read_factory_settings(use_empty=True)
    scene = bpy.context.scene
    points, faces, shades = [], [], []
    def strip(xs, zs, widths, shade, depth, *, follow=False):
        j = len(points)
        for i, (x,z,w) in enumerate(zip(xs,zs,widths)):
            dx, dz = w, 0.
            if follow:
                # The dry ribbons run nearly horizontal near the root.
                # Offset across the local tangent so they retain width.
                lo, hi = max(0, i-1), min(len(xs)-1, i+1)
                tx, tz = xs[hi]-xs[lo], zs[hi]-zs[lo]
                scale = w / max(math.hypot(tx, tz), 1.e-7)
                dx, dz = tz*scale, -tx*scale
            points.extend([(x-dx,depth,z-dz),(x+dx,depth,z+dz)])
            if i:
                k = j+2*i
                faces.append((k-2,k-1,k+1,k))
                shades.append(shade)
    if beach:
        beach_grass(strip)
    else:
        meadow_grass(strip, rng)
    mesh = bpy.data.meshes.new("Alpine Tufts")
    mesh.from_pydata(points,[],faces)
    scene.collection.objects.link(bpy.data.objects.new(mesh.name,mesh))
    # Linear base colours. The engine adds direct and transmitted light.
    # Preserve the lighter ears without baking sunlight into the sprite.
    straw = ((.042,.083,.013), (.081,.145,.032), (.178,.206,.055),
             (.267,.207,.071), (.401,.28,.107), (.55,.407,.155))
    for index, value in enumerate((.18,.31,.48,.67,.85,1.)):
        mat = bpy.data.materials.new(str(value))
        mat.use_nodes = True
        tree = mat.node_tree
        light = tree.nodes.new("ShaderNodeEmission")
        if beach:
            light.inputs[0].default_value = (*straw[index], 1)
        else:
            light.inputs[0].default_value = (value,min(1.,value*(1.07 if value<.7 else .96)),value*.76,1)
        tree.links.new(light.outputs[0], tree.nodes.get("Material Output").inputs[0])
        mesh.materials.append(mat)
    for f, m in zip(mesh.polygons,shades):
        f.material_index=m
    bpy.ops.object.camera_add(location=(1,-4,.5 if beach else 1), rotation=(math.pi/2,0,0))
    scene.camera=bpy.context.object
    scene.camera.data.type='ORTHO'
    scene.camera.data.ortho_scale=2
    scene.render.engine='CYCLES'
    scene.cycles.samples=6
    scene.cycles.use_denoising=False
    scene.render.film_transparent=True
    scene.view_settings.view_transform='Standard'
    scene.render.resolution_x=1024
    scene.render.resolution_y=512 if beach else 1024
    scene.render.resolution_percentage=100
    scene.render.image_settings.file_format='PNG'
    scene.render.image_settings.color_mode='RGBA'
    scene.render.filepath=str(path)
    bpy.ops.render.render(write_still=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("library", type=Path)
    outputs = parser.add_mutually_exclusive_group()
    outputs.add_argument("--scree-only", action="store_true", help="Only update the scatter graph")
    outputs.add_argument("--marram-only", action="store_true", help="Only render the beach grass sheet")
    args = parser.parse_args(sys.argv[sys.argv.index("--")+1:])
    author(args.library.resolve(), scree_only=args.scree_only, marram_only=args.marram_only)
