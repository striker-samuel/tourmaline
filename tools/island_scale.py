"""An opt-in human scale card for island reference captures, in metres."""
import subprocess

import cv2
import numpy as np

from nvforest_scene import Model, png


HEIGHT = 1.78
WIDTH = .89


def silhouette():
    """Rasterise a neutral standing figure, with the soles and crown at the bounds."""
    # Closed half profile in millimetres. Leave daylight under the arms
    # and between the legs so the card reads clearly against the ground.
    half = np.array([
        (0, 0), (39, 4), (67, 24), (83, 54), (87, 94), (83, 119),
        (91, 122), (87, 154), (74, 163), (64, 190), (68, 213), (80, 233),
        (138, 254), (209, 282), (243, 310), (263, 355), (278, 421),
        (294, 493), (301, 551), (310, 571), (307, 602), (314, 664),
        (306, 712), (295, 737), (294, 795), (302, 820), (297, 881),
        (286, 929), (265, 960), (241, 972), (234, 959), (249, 931),
        (254, 895), (241, 916), (231, 912), (239, 860), (253, 828),
        (243, 752), (239, 723), (232, 664), (236, 610), (220, 550),
        (211, 501), (201, 577), (202, 643), (191, 713), (196, 765),
        (190, 786), (204, 820), (207, 899), (219, 968), (222, 1060),
        (218, 1124), (222, 1190), (217, 1253), (223, 1285), (219, 1349),
        (230, 1420), (224, 1520), (213, 1604), (216, 1656), (210, 1696),
        (232, 1737), (233, 1767), (211, 1780), (127, 1780), (111, 1769),
        (112, 1741), (119, 1702), (104, 1661), (103, 1586), (88, 1517),
        (75, 1419), (70, 1326), (75, 1294), (62, 1234), (40, 1128),
        (24, 1026), (10, 982), (0, 977),
    ])
    mask = np.zeros((1024, 512), dtype="u1")
    outline = np.vstack((half, half[-2:0:-1]*[-1, 1]))
    pixels = (outline+[445, 0]) / [890, 1780] * [511, 1023]
    cv2.fillPoly(mask, [np.rint(pixels).astype("i")], 255, lineType=cv2.LINE_AA)
    return mask


def placements(records, surface):
    """Face cameraXZ about Y, standing on the terrain or an explicit floor at footY."""
    if not isinstance(records, list) or not records:
        raise ValueError("Expected a list of scale references")
    poses = []
    for row in records:
        if not isinstance(row, dict):
            raise ValueError("Expected scale reference foot and camera coordinates")
        foot = np.asarray(row.get("footXZ"), dtype=float)
        camera = np.asarray(row.get("cameraXZ"), dtype=float)
        if (foot.shape != (2,) or camera.shape != (2,) or not np.isfinite(camera).all()
                or not (np.abs(foot) < 20000).all() or np.linalg.norm(camera-foot) < .1):
            raise ValueError("Invalid scale reference footXZ or cameraXZ")
        yaw = np.arctan2(*(camera-foot))
        if "footY" in row:
            y = row["footY"]
            if (isinstance(y, bool) or not isinstance(y, (int, float, np.floating, np.integer))
                    or not -np.finfo("f").max <= y <= np.finfo("f").max):
                raise ValueError("Invalid scale reference footY")
            poses.append(([foot[0], float(y), foot[1]], float(yaw)))
            continue
        # Keep the original footprint and vertical scale on a slight
        # cross-slope. Try a small turn towards the contour only if the
        # camera-facing stance fails. Even the last pose keeps over 92%
        # of its projected width. Never pitch the cutout into the hill.
        for offset in (0., -7.5, 7.5, -15., 15., -22.5, 22.5):
            angle = yaw + np.radians(offset)
            soles = foot + np.array([-.164, .164])[:, None]*[np.cos(angle), -np.sin(angle)]
            y = np.asarray(surface(soles))
            if np.isfinite(y).all() and np.ptp(y) <= .06:
                poses.append(([foot[0], float(y.mean()), foot[1]], float(angle)))
                break
        else:
            raise ValueError("Choose flatter ground for the scale reference")
    return poses


def stage(out, tools, records, lines):
    from forest_descent import load_height
    from island_population import near_ground
    from nvforest_scene import read
    # A building-only scale study can use surveyed floors with no heightfield.
    height = None
    def surface(points):
        nonlocal height, bumps, water
        if height is None:
            terrain = out/"terrain"
            effects = read(terrain/"world.effects")
            snow = effects.get("assetPalettes", {}).get("powder", {}).get("altitudeLine", 0.)
            bumps = .01*effects.get("snowBumpsCm", 0.) if snow > 0 else 0.
            water = effects.get("waterLevel", 29.)
            height = load_height(terrain)
        return near_ground(height, points, bumps, water)

    bumps, water = 0., 29.
    poses = placements(records, surface)
    folder = out/"content/models/ScaleReference"
    folder.mkdir(exist_ok=True, parents=True)
    mask = silhouette()
    # A narrow inner keyline keeps a solid black cutout legible in deep
    # shade. Never dilate the alpha mask beyond the crown or soles.
    solid = (mask >= 128).astype("u1")
    edge = cv2.erode(solid, cv2.getStructuringElement(cv2.MORPH_ELLIPSE, (9, 9)),
                     borderType=cv2.BORDER_CONSTANT, borderValue=0)
    rgba = np.empty((*mask.shape, 4), dtype="u1")
    rgba[:, :, :3] = ((solid-edge)*255)[:, :, None]
    rgba[:, :, 3] = mask
    png(folder/"Human.png", rgba)
    model = Model(folder/"ScaleReference.gltf", canopy=False)
    try:
        index = model.material("ScaleReference", "Human.png", False)
        material = model.doc["materials"][index]
        flags = {"KHR_materials_unlit": {},
                 "SMVK_materials_shadows": {"castShadow": False},
                 "SMVK_materials_contactShadows": {"receive": False}}
        model.doc["extensionsUsed"] = list(flags)
        material.update(alphaMode="MASK", alphaCutoff=.5, extensions=flags)
        x = WIDTH/2
        mesh = model.mesh("Human_178cm", index, [[-x, 0, 0], [x, 0, 0], [x, HEIGHT, 0], [-x, HEIGHT, 0]],
                          [[0, 0, 1]]*4, [[0, 1], [1, 1], [1, 0], [0, 0]],
                          np.array([0, 1, 2, 0, 2, 3]), instanced=True)
        for i, (foot, yaw) in enumerate(poses):
            model.instance(mesh, f"ScaleReference_{i}", foot, yaw)
        model.save()
    finally:
        model.blob.close()
    subprocess.run([tools/"Import", model.path, "--lods", "off", "--meshlets", "on",
                    "--impostor", "off", "--force"], cwd=tools, check=True)
    lines.append('source -n 0 -p "models/ScaleReference/ScaleReference.geometry" '
                 '-name "ScaleReference" -resident -t 0 0 0 0 0 0;')
