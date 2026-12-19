# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
"""Build a local SnowIsland demo from a 40 km Cinder Sound terrain directory."""

import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess

import numpy as np
from PIL import Image


def grade(source, target, descent=False):
    """Cut the run in a copy of the heightfield, with raised banks over the patch rim."""
    if source.resolve() == target.resolve():
        raise ValueError("the snow variant needs a separate output directory")
    meta = dict(line.split("=", 1) for line in (source / "terrain.meta").read_text().splitlines())
    if (meta["packing"] != "rg16" or int(meta["worldSize"]) != 40000 or
            int(meta["hTileSize"]) != 10000 or int(meta["hRes"]) != 1024 or
            int(meta["originX"]) != -20000 or int(meta["originZ"]) != -20000):
        raise ValueError("expected Cinder Sound terrain")
    base, span = float(meta["baseY"]), float(meta["range"])
    if not base < 3200 < 3300 < base + span:
        raise ValueError("height range cannot represent the snow run")
    target.mkdir(parents=True, exist_ok=True)
    for path in [source / "terrain.meta", *source.glob("[hm]_??_??.png")]:
        shutil.copyfile(path, target / path.name)
    if descent:
        return grade_descent(target)
    # Centre and grade match app/src/SnowIsland.h. The run lies inside
    # height tile (1, 1). Samples are at texel centres, including at the seam.
    tile = target / "h_01_01.png"
    with Image.open(tile) as image:
        rgba = np.array(image)
    axis = -10000 + (np.arange(1024) + .5) * (10000 / 1024)
    dx, dz = axis + 875, axis[:, None] + 125
    r = np.hypot(dx, dz)
    original = base + (rgba[..., 0].astype(float) * 256 + rgba[..., 1]) * (span / 65535)

    def smooth(x):
        t = np.clip(x, 0, 1)
        return t * t * (3 - 2 * t)

    bed = 3260 + .32 * dz - .75 + 2.8 * smooth((r - 16) / 13)
    height = bed + (original - bed) * smooth((r - 52) / 65)
    q = np.rint((height - base) * (65535 / span)).astype(np.uint16)
    rgba[..., 0], rgba[..., 1] = q >> 8, q & 255
    Image.fromarray(rgba).save(tile)


def shoreline_offset(x):
    """Signed offshore distance in metres along the beach, relative to the run."""
    # Unequal headlands frame a shallow cove. Warp the smaller scallops so
    # their spacing varies along the contour. Keep them resolvable at 9.77 m.
    a = x + 8*np.sin(x/31) + 12*np.cos(x/73)
    return (36*np.exp(-((x+122)/58)**2) + 28*np.exp(-((x-85)/44)**2)
            - 16*np.exp(-((x+21)/31)**2) - 30*np.exp(-((x-173)/61)**2)
            + 8*np.sin(a/15) + 3.8*np.sin(a/8 + .7) - 2.4*np.cos(x/6.4))


def grade_descent(target):
    """Sculpt a downhill corridor from the northern summit to open sea."""
    meta = dict(line.split("=", 1) for line in (target / "terrain.meta").read_text().splitlines())
    base, span = float(meta["baseY"]), float(meta["range"])
    x0, y0, z0 = -366., 4167., -4829.
    length, grade, side, count = 9350., .98, 192, 13
    end = count * side
    if base + span < y0 + 80:
        raise ValueError("the summit needs at least 4247 m of height range")

    def ease(t):
        t = np.clip(t, 0, 1)
        return t*t*(3-2*t)

    # The course bends around the summit then crosses ridges and a beach.
    def route(s):
        return (x0 + 29*np.sin(s/205)*ease(s/250) +
                ease((s-end)/730)*(139*np.sin(s/470) + 52*np.sin(s/215)))

    tail = length-end
    decay = 810 * (1-np.exp(-tail/810))
    m = (y0 - end*grade - 29 - grade*decay) / (tail-decay)

    def profile(s):
        u = np.maximum(0, s-end)
        lower = y0 - end*grade - m*u - (grade-m)*810*(1-np.exp(-u/810))
        lower += 8*np.sin(u/138)*np.sin(u/310)*ease((tail-u)/540)
        for crest in (3600, 4450, 5500, 7010, 8510):
            lower += 8*np.exp(-((s-crest)/48)**2)
        return np.where(s < end, y0 - grade*s, lower)

    # Coordinate grids stay local to each H tile, including the seam at -10 km.
    for tz in (0, 1):
        for tx in (1, 2):
            file = target / f"h_{tx:02}_{tz:02}.png"
            with Image.open(file) as im:
                rgba = np.array(im)
            coords = (np.arange(1024) + .5) * (10000 / 1024) - 20000
            s = z0 - (coords[:, None] + tz*10000)
            x = coords + tx*10000
            lateral = np.abs(x - route(s))
            original = base + (rgba[..., 0].astype(float)*256 + rgba[..., 1]) * (span/65535)
            # Round off the ridge behind the start, then feather the run
            # into the mountain. Break up both shoulders outside the lanes.
            back = np.minimum(s, 0)
            cap = 18 * (1 - np.exp(back/18)) - .003 * back**2
            ridge = profile(s) + cap + grade*back
            ripple = np.sin(s/53 + x/41) + .36*np.sin(s/21 - x/15)
            # Cross-slope ribs and long swells in the actual 16-bit heights.
            # Fade them out before the shore so all lanes enter open water.
            ribs = (4.8*np.sin(s/49 + x/73) + 2.3*np.sin(s/24 - x/31)
                    + 1.1*np.cos(s/12 + x/17) + .62*np.sin(s/8 - x/11))
            intensity = 1 - .78*ease((s-end)/540)
            bed = ridge + ribs*intensity*ease((length-s)/600)
            dunes = ease((s-7660)/320) * ease((length-s)/310)
            bed += dunes * (3.4*np.sin(s/33+x/62) + 1.7*np.sin(s/17-x/39))
            rim = ease((lateral - 20 - 6*ripple)/82)
            bed += (12 + 6*ripple)*rim*ease((length-s)/300)
            bed -= ease((lateral-88)/150)*(42 + 15*ripple)*ease((end-s)/300)
            # Shift the beach grade along Z. Anchor in world X so both tiles
            # and the probe bake see the same irregular land/water boundary.
            beach = ease((310 - np.abs(s-length))/220)
            bed += beach * m * shoreline_offset(x - route(length))
            w = ease((s+290)/260) * ease((length+550-s)/300) * ease((490-lateral)/369)
            h = original + (bed-original)*w
            q = np.clip(np.rint((h-base)*65535/span),0,65535).astype(np.uint16)
            rgba[..., 0], rgba[..., 1] = q >> 8, q & 255
            Image.fromarray(rgba).save(file)
    # Keep procedurally placed buildings clear of the course.
    for tz in range(5,16):
        for tx in (19,20):
            file = target / f"m_{tx:02}_{tz:02}.png"
            with Image.open(file) as im:
                rgba = np.array(im)
            coords = (np.arange(256)+.5)*(1000/256)-20000
            s = z0 - (coords[:, None] + tz*1000)
            x = coords+tx*1000
            lateral = np.abs(x - route(s))
            rgba[..., 1][lateral < 165] = 0
            # Meadow is the residual weight. Fade into dry dunes below
            # the field, then carry the wet sand down to the waterline.
            field = ease((s-4150)/310) * ease((length+210-s)/145)
            field = field * ease((355-lateral + 36*np.sin(s/92 + x/170))/184)
            sand = ease((s - 7470 + 68*np.sin(x/61) + 28*np.cos(s/44))/372)
            for channel, weight in ((0, sand), (2, 0.)):
                rgba[..., channel] = np.rint((1-field)*rgba[...,channel] + field*255*weight)
            Image.fromarray(rgba).save(file)
    return dict(origin=[x0,y0,z0], length=length, side=side, count=count, sandStart=7168.,
                spacing=25, lateral=route(np.arange(0,length+501,25)).round(4).tolist())


def camera_settings(out):
    """Editable shot parameters and the same graph format as the editor."""
    graph = """statemachine 1
entry Reveal
state Reveal
state Chase
state Track
state Overhead
state Low
state Reverse
state Flight
state Coast
state Splash
param age float 0
param speed float 0
param airHeight float 0
param remaining float 100000
param arrived trigger
transition * Splash arrived fired
transition Reveal Chase speed > 8
transition Chase Coast remaining < 620
transition Track Coast remaining < 620
transition Overhead Coast remaining < 620
transition Low Coast remaining < 620
transition Reverse Coast remaining < 620
transition Flight Coast remaining < 620
transition Chase Flight airHeight > 1.2
transition Track Flight airHeight > 1.2
transition Chase Track age > 6.5
transition Track Overhead age > 4
transition Overhead Low age > 4.5
transition Low Reverse age > 5
transition Reverse Chase age > 3.5
transition Flight Overhead age > 3.8
"""
    (out / "Descent.statemachine").write_text(graph, encoding="utf-8")

    # Rig-wide pullback and independently eased start/end booms. Metres
    # are in the travel frame (right, up, behind), positive Z follows.
    def shot(start, end, seconds, fov, lead=0, hold=1.6):
        return dict(offset=start, endOffset=end, moveSeconds=seconds, fovY=fov,
                    lead=lead, speedPullback=.04, minHold=hold)

    shots = dict(
        Reveal=shot([-154, 18, 45], [-48, 27, 105], 7, 51, 10, 3.8),
        Chase=shot([14, 14, 62], [-9, 10, 50], 6.5, 52, 7, 3.5),
        Track=shot([87, 25, 55], [72, 26, -27], 4, 42, 8, 2.5),
        Overhead=shot([-55, 134, 53], [-24, 98, 21], 4.5, 49, 12),
        Low=shot([-25, 6, 43], [18, 8, 57], 5, 54, 6),
        Reverse=shot([-22, 16, -61], [27, 24, -77], 3.5, 45),
        Flight=shot([-81, 26, 74], [-61, 43, 35], 3.8, 47, 9),
        Coast=shot([42, 54, 113], [-23, 8, 66], 9, 52, 9),
        Splash=shot([46, 22, 53], [-22, 11, 51], 4.5, 49))
    # Each boom stays on its side of the run so the open third leads the
    # action. Slower heading response lets the terrain carry the wide shots.
    left, right = 1/3, 2/3

    def vista(start, end, seconds, fov, x, y=2/3, hold=1.6):
        result = shot(start, end, seconds, fov, hold=hold)
        result.update(response=1.35, screenFollow=dict(anchor=[x, y], padding=.08))
        return result

    panoramic = dict(
        Reveal=vista([-546, 153, 326], [-247, 110, 388], 7, 54, right, hold=3.8),
        Chase=vista([181, 116, 333], [67, 68, 261], 6.5, 55, left, hold=3.5),
        Track=vista([395, 96, 182], [342, 108, -111], 4, 48, left, hold=2.5),
        Overhead=vista([-290, 493, 199], [-205, 379, 71], 4.5, 50, right, 1/3),
        Low=vista([-185, 42, 223], [-59, 47, 272], 5, 57, right),
        Reverse=vista([123, 123, -271], [234, 93, -355], 3.5, 51, left),
        Flight=vista([-361, 107, 281], [-285, 172, 117], 3.8, 50, right),
        Coast=vista([263, 163, 369], [109, 84, 265], 9, 53, left),
        Splash=vista([201, 88, 209], [122, 64, 183], 4.5, 51, left))
    return dict(graph="Descent.statemachine", clearance=1.8, distanceScale=1.,
                shots=shots, panoramic=panoramic)


# Base colour, perceptual roughness, impact restitution, snow penetration.
# Steel uses maps for the metal, oxide, polished scratches and pits.
FINISHES = {
    "SnowBall": ([.76, .83, .94], .88, .18, .24),
    "WornSteel": ([1., 1., 1.], 1., .07, .28),
    "Rubber": ([.032, .046, .069], .82, .41, .18),
    "Enamel": ([.02, .28, .68], .23, .14, .24),
    "Resin": ([.94, .64, .045], .37, .30, .20),
    "Clay": ([.46, .065, .035], .91, .04, .26),
    "Jade": ([.025, .48, .33], .30, .19, .23),
    "Chrome": ([.78, .81, .84], .085, .035, .28),
    "Ember": ([1., .17, .018], .32, .16, .21),
    "Violet": ([.46, .018, 1.], .23, .13, .22),
    "Skin": ([.66, .286, .178], .32, .22, .21),
    "Cylinder": ([.96, .29, .034], .36, .12, .23),
    "Capsule": ([.46, .14, .87], .29, .24, .24),
}
HALF_LENGTH = {"Cylinder": 1.7, "Capsule": 1.15}  # multiples of radius, before caps


def downhill_balls():
    """Loose, non-overlapping launch pack with a heavy trailing chrome ball."""
    balls = []

    def add(finish, lane, advance, radius):
        _, _, bounce, sink = FINISHES[finish]
        # Relative mass in units of one solid metre-radius steel sphere.
        density = 1. if finish in ("Chrome", "WornSteel") else .68
        half = HALF_LENGTH.get(finish, 0)
        volume = radius**3 * (1.5*half + (0 if finish == "Cylinder" else 1))
        balls.append(dict(finish=finish, lane=lane, advance=advance, mass=density*volume,
                          halfLength=half*radius, shape=finish if half else "Sphere",
                          radius=radius, bounce=bounce, sink=sink))

    add("SnowBall", -4.7, 6.1, .72)
    add("WornSteel", 0, 0, 1.55)
    add("SnowBall", 3.6, 3.7, 1.18)
    rng = np.random.default_rng(815)
    finishes = ["Rubber", "Enamel", "Resin", "Clay", "Jade"]
    # Reserve room for the heavy ball and the full length of the rollers.
    reserved = [("Chrome", 7.8, -11.2, 5*balls[1]["radius"]),
                ("Cylinder", -16.3, -9.1, 1.53), ("Cylinder", 16.4, 12.5, .82),
                ("Capsule", -12.9, 13.4, 1.34), ("Capsule", 19.6, -4.6, 1.02)]
    occupied = [(b["lane"], b["advance"], b["radius"]) for b in balls]
    occupied.extend((x, z, r*(1+HALF_LENGTH.get(f, 0))) for f,x,z,r in reserved)
    for i, radius in enumerate((3.86, 3.12, 2.67, 2.34, 2.17, 1.92, 1.84, 1.72, 1.49, 1.27,
                                1.14, 1.03, .94, .82, .76, .68, .59, .48, .42, .34)):
        for _ in range(500):
            lane, advance = rng.uniform((-19,-17),(20,19)).round(3)
            if all(np.hypot(lane-x, advance-z) > radius + r + .9 for x,z,r in occupied):
                add(finishes[i % len(finishes)], float(lane), float(advance), radius)
                occupied.append((lane, advance, radius))
                break
        else:
            raise ValueError("insufficient room to release the pack")
    for args in reserved:
        add(*args)
    # Keep both luminous spheres out of the randomized starting slots.
    add("Ember", -4.7, -19.2, 2.55)
    add("Violet", 6.7, .7, 2.25)
    add("Skin", 10., 11., 3.2)
    for b in balls:
        b["drift"] = round(-.19*b["lane"] + rng.uniform(-.85,.85), 3)
        b["pace"] = round(3.9 if b["finish"] == "Chrome" else rng.uniform(-2.2,2.4), 3)
    return balls


def worn_steel(folder):
    """Sample a 3D field on a sphere to avoid a longitude seam at the UV wrap."""
    y, x = np.mgrid[0:256, 0:512]
    a, b = (x + .5) * np.pi/256, (y + .5) * np.pi/256
    p = np.array([np.sin(b)*np.cos(a), np.cos(b), np.sin(b)*np.sin(a)])
    rng = np.random.default_rng(7404)
    grime = np.zeros_like(a)
    for freq in (5, 12, 24, 61, 127, 249):
        for _ in range(4):
            direction = rng.normal(size=3)
            wave = (p * direction[:, None, None]).sum(axis=0)
            grime += np.sin(wave * freq + rng.uniform(0, 6.28)) / freq**.36
    oxide = np.clip((grime - .31) * 4, 0, 1)
    pit = np.clip((-grime - .46) * 3, 0, 1)
    # A scuffed diagonal wear band and lathe marks catch the moving highlight.
    axis = .86*p[1] + .51*p[2]
    band = np.clip((.14 - np.abs(axis - .22 + .023*grime))*70, 0, 1)
    scratches = np.maximum(0, np.cos(370*axis + 2.6*grime))**14
    polish = np.maximum(band*.8, scratches*.7)
    oxide *= 1 - polish
    steel = np.array([182, 191, 199]) + (38*polish - 78*pit)[..., None]
    color = steel + (np.array([121, 55, 21]) - steel)*oxide[..., None]
    rough = np.clip(.34 + .5*oxide + .36*pit - .2*polish, .13, .96)
    orm = np.stack((1 - .38*pit, rough, .97 - .93*oxide), axis=-1)
    for name, pixels in (("Steel", color), ("SteelORM", 255*orm)):
        Image.fromarray(pixels.clip(0, 255).astype(np.uint8)).save(folder / (name + ".png"))


def rolling_mesh(folder):
    """Revolve profiles around local Y. The solver aligns Y with the axle."""
    name = folder.name
    base, roughness, _, _ = FINISHES[name]
    folder.mkdir(parents=True, exist_ok=True)
    n = 64
    half = HALF_LENGTH.get(name, 0)
    if name == "Cylinder":
        # Flat end caps with rounded rims. Profile rows carry radius,
        # height, radial normal and axial normal.
        upper = [(0, half, 0, 1)]
        for t in np.linspace(0, np.pi/2, 7):
            c, s = np.cos(t), np.sin(t)
            upper.append((.88 + .12*s, half - .12 + .12*c, s, c))
    else:
        upper = [(np.sin(t), half+np.cos(t), np.sin(t), np.cos(t))
                 for t in np.linspace(0, np.pi/2, n//2+1)]
    lower = [(r, -y, nr, -ny) for r, y, nr, ny in reversed(upper)]
    profile = np.array(upper + (lower if half else lower[1:]))
    j, i = np.mgrid[0:len(profile), 0:2*n+1]
    r, y, nr, ny = profile[j.ravel()].T
    phi = i.ravel() * (np.pi/n)
    def revolve(radial, axial):
        return np.stack((radial*np.cos(phi), axial, radial*np.sin(phi)), axis=1).astype("<f4")
    v, normals = revolve(r, y), revolve(nr, ny)
    uv = np.stack((phi / (2*np.pi), j.ravel()/(len(profile)-1)), axis=1).astype("<f4")
    color = np.tile(np.array([1., .14, .025, 1.], dtype="<f4"), (len(v), 1))
    color[np.abs(v[:, 1]) < .29] = [.024, .085, .20, 1.]
    color[np.abs(np.abs(v[:, 1]) - .29) < .055] = [1., .92, .68, 1.]
    if name != "SnowBall":
        color[:] = 1.
        if half:
            color[(np.cos(phi) > .84) | (np.abs(y) > half-.07), :3] = [.09, .11, .16]
        elif name not in ("WornSteel", "Chrome"):
            color[np.abs(v[:, 1] + .23) < .09, :3] = .14
    a = (j * (2*n+1) + i)[:-1, :-1]
    b = a + 2*n+1
    indices = np.concatenate((np.stack((a, a+1, b), -1)[1:],
                              np.stack((a+1, b+1, b), -1)[:-1])).astype("<u2").ravel()
    views, accessors, data = [], [], bytearray()
    for k, (array, kind) in enumerate([(v, "VEC3"), (normals, "VEC3"), (uv, "VEC2"),
                                       (color, "VEC4"), (indices, "SCALAR")]):
        views.append(dict(buffer=0, byteOffset=len(data), byteLength=array.nbytes))
        accessors.append(dict(bufferView=k, componentType=5123 if kind == "SCALAR" else 5126,
                              count=len(array), type=kind))
        data.extend(array.tobytes())
    accessors[0].update(min=v.min(axis=0).tolist(), max=v.max(axis=0).tolist())
    pbr = dict(baseColorFactor=[*base, 1.], metallicFactor=int(name == "Chrome"),
               roughnessFactor=roughness)
    material = dict(name="Powder" if name == "SnowBall" else name, pbrMetallicRoughness=pbr)
    primitive = dict(attributes=dict(POSITION=0, NORMAL=1, TEXCOORD_0=2, COLOR_0=3),
                     indices=4, material=0)
    gltf = dict(asset=dict(version="2.0"), scene=0, scenes=[dict(nodes=[0])],
                nodes=[dict(name="Ball", mesh=0)], meshes=[dict(primitives=[primitive])],
                materials=[material], buffers=[dict(uri=name + ".bin", byteLength=len(data))],
                bufferViews=views, accessors=accessors)
    if name == "Skin":
        extension = "SMVK_materials_skinDualLobe"
        material["extensions"] = {extension: dict(enabled=True)}
        gltf["extensionsUsed"] = [extension]
    if name in ("Ember", "Violet"):
        # The glTF factors are linear. Keep radiance in the same HDR range
        # as the sunlit snow and give only Violet a direct light source.
        material.update(emissiveFactor=base, extensions={
            "KHR_materials_emissive_strength": dict(emissiveStrength=32000 if name == "Ember" else 15500)})
        gltf["extensionsUsed"] = ["KHR_materials_emissive_strength"]
    if name == "Violet":
        light = dict(name="Violet", type="point", color=base, intensity=28000000, range=36.)
        gltf["extensionsUsed"].append("KHR_lights_punctual")
        gltf["extensions"] = {"KHR_lights_punctual": dict(lights=[light])}
        gltf["nodes"][0]["extensions"] = {"KHR_lights_punctual": dict(light=0)}
    if name == "WornSteel":
        worn_steel(folder)
        pbr.update(metallicFactor=1, baseColorTexture=dict(index=0),
                   metallicRoughnessTexture=dict(index=1))
        material["occlusionTexture"] = dict(index=1)
        gltf.update(textures=[dict(source=0), dict(source=1)],
                    images=[dict(uri="Steel.png"), dict(uri="SteelORM.png")])
    (folder / (name + ".bin")).write_bytes(data)
    (folder / (name + ".gltf")).write_text(json.dumps(gltf), encoding="utf-8")


# Stable source identities from the template project. Moving a preset
# together with its sidecar leaves both new and existing maps intact.
ROLLING_WAKE = "c01a822c6f4040bf981d825cc5e85f4b"
ISLAND_SURFACE = "1c3907fed613479394ec4bb679e070f8"
BEACH_STONES = "7528f53a347f4e2f856d90d299c56cfd"
ALPINE = "2f97f795ad0444cfaed093c4f3c38f89"
CLIFF_STREAMERS = "551c32985f59471abc6678e84e065edd"


def snow_map():
    zones = dict(version=2, basalt=True, daylight={})
    # Keep the summit above the marine haze. Optical scale affects light
    # paths only, so the 4 km drop and the solver stay in world metres.
    zones["atmosphereScale"] = dict(referenceY=29, cameraAltitude=1, heightScale=1.1,
                                   distanceScale=1.45, aerialPerspective=1.7, rayleigh=1.12,
                                   mie=1.15, anisotropy=.73, mieHeightKm=1.35)
    zones["daylight"].update(sunAzimuth=129, sunElevation=19, sunIntensity=53500,
                             sunColor=[1., .805, .595], skyColor=[.37, .60, 1.],
                             skyIntensity=2050, manualExposure=.000062, autoExposure=True,
                             exposureEvBias=.45, exposureMin=.000045, exposureMax=.000108,
                             bloomEnabled=True, bloomThreshold=675, bloomIntensity=.09,
                             fogColor=[.54, .69, .94], fogDensity=.00014,
                             heightBase=40, heightFalloff=.00049, density=.00019,
                             scattering=1, sunScattering=.55, anisotropy=.5)
    # 5 km between samples. Breaks over the ride, denser banks extending
    # east over the drop and offshore. Row zero faces the open ocean.
    zones["clouds"] = dict(lowerY=2400, upperY=5300, windX=13, windZ=-5, coverage=[
        [115, 135, 173, 195, 164, 145, 128, 132, 145],
        [131, 146, 174, 182, 135, 131, 164, 198, 155],
        [148, 166, 162, 116, 144, 182, 202, 181, 139],
        [154, 127, 147, 155, 101, 178, 160, 148, 134],
        [130, 102, 120, 139, 154, 163, 180, 130, 112],
        [114, 139, 176, 173, 135, 110, 150, 128, 165],
        [137, 167, 162, 111, 121, 165, 133, 154, 175],
        [158, 148, 128, 155, 158, 158, 121, 146, 164],
        [123, 122, 128, 155, 173, 145, 109, 113, 127]])
    # Heading towards +Z from +X, speed in m/s. Sheltered meadow below
    # a windy summit, with a stronger crosswind over the open beach.
    zones["wind"] = dict(resolution="full", gust=.35, grid=[
        [[-42, 8], [-32, 9], [-18, 8], [-10, 7], [5, 6]],
        [[-28, 4], [-16, 3], [8, 2], [12, 4], [20, 5]],
        [[-18, 5], [-28, 6], [-34, 6], [-29, 5], [-16, 4]],
        [[10, 6], [2, 5], [-5, 3], [-12, 3], [-22, 4]],
        [[23, 8], [12, 7], [8, 6], [-3, 5], [-16, 5]]])
    # The scene resolves palettes and compiles placement rules once. Snow
    # follows the alpine band even when a free camera leaves the course.
    zones["procedurals"] = [ROLLING_WAKE, ISLAND_SURFACE, BEACH_STONES]
    zones["assetPalettes"] = dict(
        powder=dict(snowLine=1650, procedurals=[ALPINE, CLIFF_STREAMERS]),
        pasture=dict(materials=dict(ground="779744,0.93", grass="92b641,1.08",
                                    simulation="0.44,0.83,0.68,0.51")),
        strand=dict(materials=dict(ground="d8ae73,0.68", grass="b79b58,0.22",
                                   simulation="0.16,0.12,0.32,0.85")),
        tidal=dict(materials=dict(ground="485938,0.76", grass="5d8550,0.52")))
    zones["ecotopes"] = dict(
        cliff=dict(mask="snow", assets="powder", placementDensity=0),
        field=dict(mask="meadow", assets="pasture", placementDensity=1),
        dune=dict(mask="heath", assets="strand", placementDensity=.32),
        coast=dict(mask="wetland", assets="tidal", placementDensity=0))
    zones["atmospheres"] = dict(
        cliff=dict(density=.00086, heightBase=2360, heightFalloff=.0028,
                   fogColor=[.67, .79, 1.]),
        field=dict(density=.00046, heightBase=515, heightFalloff=.004,
                    fogColor=[.76, .83, .91]),
        coast=dict(density=.00076, heightBase=35, heightFalloff=.013,
                     fogColor=[.76, .83, 1.]))

    def mist(name, profile, center, half, feather, yaw):
        return dict(name=name, ecotope=profile, center=center, halfExtent=half,
                    feather=feather, priority=20, yaw=yaw)

    zones["zones"] = [
        mist("Cliff mist", "cliff", [-420, 2380, -6900], [2400, 105, 480], 210, 14),
        mist("Leeward shelf", "cliff", [750, 1730, -7710], [950, 65, 690], 170, -18),
        mist("Meadow haze", "field", [-510, 555, -11080], [1740, 110, 710], 280, -12),
        mist("Sea spray", "coast", [-310, 52, -14430], [2960, 40, 940], 160, 9)]
    return zones


def probe_face(image, side):
    """Convert a 4x supersampled right-handed camera to Vulkan cube UVs."""
    # A right-handed lookAt points screen-right opposite to Vulkan cube U.
    # Average in radiance space before GGX, preserving linear highlights.
    image = image.reshape(side*4, side*4, 4)[:, ::-1]
    pixels = image.reshape(side, 4, side, 4, 4).mean(axis=(1, 3))
    if not np.isfinite(pixels).all() or pixels[:, :, :3].max() <= 0:
        raise ValueError("invalid rendered probe face")
    return pixels.astype("<f4")


def write_probe_stream(root, poses, side, keys):
    """Match Cook's RCF2 order and publish only after all faces validate."""
    import struct

    with (root / "capture").open("wb") as stream:
        stream.write(struct.pack("<4sIII", b"RCF2", side, len(poses), keys))
        for i, pose in enumerate(poses):
            stream.write(struct.pack("<4f", *pose, 650.))
            for key in range(keys):
                for face in range(6):
                    index = (i*keys + key)*6 + face
                    image = np.fromfile(root / f"{index}.rgba32f", dtype="<f4")
                    stream.write(probe_face(image, side).tobytes())


def capture_probes(out, bins, terrain, zones, run, static_scene):
    """Render the static map, including GPU placement, before cooking moving actors."""
    import tempfile
    import uuid

    content = out / "content"
    descent = zones["descent"]
    env_tour = out / "SnowEnvironment.tour"
    env_tour.write_text("\n".join(static_scene) + "\n", encoding="utf-8")
    n = 128
    stations = [32, 365, 705, 1050, 1400, 1750, 2100, 2450, 2840, 3250, 3650,
                4120, 4600, 5090, 5590, 6090, 6590, 7090, 7590, 8040, 8490, 8940, 9320]
    meta = dict(line.split("=", 1) for line in (terrain / "terrain.meta").read_text().splitlines())
    poses, tiles = [], {}
    for s in stations:
        x = float(np.interp(s/descent["spacing"], np.arange(len(descent["lateral"])),
                            descent["lateral"]))
        z = descent["origin"][2] - s
        u, v = (x+20000)*.0001, (z+20000)*.0001
        tile = terrain / f"h_{int(u):02}_{int(v):02}.png"
        if tile not in tiles:
            with Image.open(tile) as im:
                tiles[tile] = np.asarray(im)
        hi, lo = tiles[tile][int(v%1*1024), int(u%1*1024), :2]
        y = float(meta["baseY"]) + (int(hi)*256 + int(lo))*float(meta["range"])/65535
        poses.append([x, max(29, y) + 10., z])
    with tempfile.TemporaryDirectory(dir=out) as folder:
        root = Path(folder)
        pak = root / "SnowEnvironment.pak"
        run("Cook", content, "--tour", env_tour, "--lods", "off", "--lightmap", "off")
        run("Pak", content, "--tour", env_tour, "--terrain", terrain, "--out-pak", pak)
        plan = root / "sweep.json"
        # The host validates this count and supplies the shared adaptive BakeSun keys.
        keys = 10
        plan.write_text(json.dumps(dict(positions=poses, keyCount=keys,
                                        bumpsCm=zones["snowBumpsCm"])), encoding="utf-8")
        env = {k:v for k,v in os.environ.items() if not k.startswith("TOURMALINE_")}
        settings = dict(PROBE_SWEEP=plan, BISTRO_TERRAIN=1, BISTRO_TERRAIN_ZONES=out/"zones.json",
                        TERRAIN_WATER=29, TERRAIN_HFSHADOW="full", DDGI=0, AA="off",
                        BENCH_OUTPUT=f"{4*n}x{4*n}", RENDER_SCALE=1, RNG_SEED=42)
        env.update({"TOURMALINE_"+key: str(value) for key,value in settings.items()})
        exe = bins.resolve() / ("Benchmark.exe" if os.name == "nt" else "Benchmark")
        # ProbeSweep holds the first view for 48 ticks, then 12 per remaining face.
        frames = len(poses) * (48 + (6*keys-1)*12) + 32
        subprocess.run([exe, "--pak", pak, "--bench", str(frames), "--disable_control",
                        "--present", "immediate", "--without", "motion,ssr,dof"],
                       cwd=bins, env=env, check=True)
        identity = out / "capture-id"
        if not identity.exists():
            identity.write_text(uuid.uuid4().hex, encoding="ascii")
        base = uuid.UUID(identity.read_text(encoding="ascii")).hex
        manifest = f"gi/cubemaps/{base}.cubemanifest"
        asset = content / (manifest + ".radiance")
        asset.parent.mkdir(exist_ok=True, parents=True)
        write_probe_stream(root, poses, n, keys)
        (root/"capture").replace(asset)
        return manifest


def procedural_sources(root):
    """Match the project registry's persistent, lowercase GUID sidecars."""
    sources = {}
    for meta in root.rglob("*.procedural.meta"):
        asset = meta.with_suffix("")
        if not asset.is_file() or not asset.resolve().is_relative_to(root.resolve()):
            continue
        rows = meta.read_text(encoding="utf-8").splitlines()
        guid = next((row[5:] for row in rows if row.startswith("guid=")), "")
        if len(guid) != 32 or any(ch not in "0123456789abcdef" for ch in guid):
            raise ValueError(f"invalid procedural GUID in {meta}")
        if guid in sources:
            raise ValueError(f"duplicate procedural GUID {guid}")
        sources[guid] = asset
    return sources


def stage_procedurals(zones, out, source=None):
    """Resolve source IDs once. Preserve default-regeneration edits across moves."""
    directory = source.parent if source else Path(__file__).with_name("procedurals")
    sources = procedural_sources(directory)
    existing = procedural_sources(out)
    for owner in [zones, *zones["assetPalettes"].values()]:
        for guid in owner.get("procedurals", []):
            if not isinstance(guid, str) or guid not in sources:
                raise ValueError(f"unresolved procedural GUID {guid!r}")
            if guid in existing and not source:
                continue
            origin = sources[guid]
            target = existing.get(guid, out / origin.name)
            meta = Path(str(target) + ".meta")
            if origin.resolve() == target.resolve():
                continue
            if guid not in existing and (meta.exists() or target.exists()):
                raise ValueError(f"refusing to overwrite an unrelated project asset {target}")
            shutil.copyfile(origin, target)
            if guid not in existing:
                shutil.copyfile(str(origin) + ".meta", meta)
            existing[guid] = target


def build(args):
    out = args.out.resolve()
    content = out / "content"
    shell = content / "models/BistroShell"
    descent = grade(args.terrain, out / "terrain", args.descent)
    shell.mkdir(parents=True, exist_ok=True)
    for path in args.shell.glob("BistroShell.*"):
        shutil.copyfile(path, shell / path.name)
    zones = json.loads(args.zones.read_text(encoding="utf-8")) if args.zones else snow_map()
    if zones.get("version") != 2 or not zones.get("assetPalettes") or not zones.get("ecotopes"):
        raise ValueError("--zones requires a v2 ecotope map. Omit it to create a fresh map.")
    stage_procedurals(zones, out, args.zones)
    zones.pop("descent", None)
    zones["snowBumpsCm"] = 48 if descent else 18
    if descent:
        descent["camera"] = camera_settings(out)
        descent["balls"] = downhill_balls()
        descent["halfRateDistance"] = 85.
        zones["descent"] = descent
    elif not args.zones:
        zones["daylight"].update(sunAzimuth=72, sunElevation=32)
    (out / "zones.json").write_text(json.dumps(zones, indent=2), encoding="utf-8")
    tour = out / "SnowIsland.tour"
    lines = ['reference -root -n 0 -source "models/BistroShell/BistroShell.geometry" '
             '-name "SnowIsland";']

    def run(name, *params):
        executable = name + (".exe" if os.name == "nt" else "")
        subprocess.run([args.bin.resolve() / executable, *params], cwd=args.bin, check=True)

    capture_flags = []
    if descent:
        manifest = capture_probes(out, args.bin, out / "terrain", zones, run, lines)
        lines.append(f'giAsset -kind captures -source "{manifest}";')
        capture_flags = ["--cubemap", "on", "--cubemap-size", "128", "--cubemap-png", "off",
                         "--cubemap-solar", "on"]

    # Add the moving cast only after all stationary geometry has been rendered.
    balls = descent["balls"] if descent else [dict(finish="SnowBall")] * 3
    for name in dict.fromkeys(b["finish"] for b in balls):
        folder = content / "models" / name
        rolling_mesh(folder)
        run("Import", folder / (name + ".gltf"))
    for i, ball in enumerate(balls):
        x = -879 + 4*i
        name = ball["finish"]
        lines.append(f'source -n 0 -p "models/{name}/{name}.geometry" '
                     f'-name "Roll{i}" -resident -t {x} 3265 -113 0 0 0;')
    tour.write_text("\n".join(lines) + "\n", encoding="utf-8")
    run("Cook", content, "--tour", tour, "--lods", "off", "--lightmap", "off", *capture_flags)
    run("Pak", content, "--tour", tour, "--terrain", out / "terrain",
        "--out-pak", out / "SnowIsland.pak")


def play(args):
    out = args.out.resolve()
    app = args.bin.resolve() / ("App.exe" if os.name == "nt" else "App")
    env = {k: v for k, v in os.environ.items() if not k.startswith("TOURMALINE_")}
    env.update(TOURMALINE_SNOW_ISLAND="1", TOURMALINE_BISTRO_TERRAIN_ZONES=str(out / "zones.json"),
               TOURMALINE_TERRAIN_WATER="29", TOURMALINE_TERRAIN_HFSHADOW="full",
               TOURMALINE_DDGI="1", TOURMALINE_SSR="1", TOURMALINE_AA="off",
               TOURMALINE_BENCH_OUTPUT="3840x2160", TOURMALINE_RENDER_SCALE="0.75",
               TOURMALINE_CAM_POS="-874,3270,-106", TOURMALINE_CAM_FWD="-.06,-.45,-.89")
    zones = json.loads((out / "zones.json").read_text(encoding="utf-8"))
    if "descent" in zones:
        env.update(TOURMALINE_TIME_OF_DAY="5.95", TOURMALINE_DAY_SECONDS="280")
        x, y, z = zones["descent"]["origin"]
        env["TOURMALINE_CAM_POS"] = f"{x},{y+10},{z+10}"
    subprocess.run([app, "--pak", out / "SnowIsland.pak", "--lean"], cwd=app.parent,
                   env=env, check=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--play", action="store_true", help="play an existing local build")
    parser.add_argument("--descent", action="store_true", help="generate the cinematic summit-to-sea run")
    parser.add_argument("--terrain", type=Path)
    parser.add_argument("--zones", type=Path, help="override the generated v2 ecotope map")
    parser.add_argument("--shell", type=Path)
    parser.add_argument("--bin", type=Path, default=Path("out/build/x64-Release"))
    options = parser.parse_args()
    if options.play:
        play(options)
    elif options.terrain and options.shell:
        build(options)
    else:
        parser.error("building requires --terrain and --shell")
