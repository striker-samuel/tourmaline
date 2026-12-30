"""Emit transform components for the sample maps. See benchmarks/maps.nodeschema."""
import math
import shlex


def numbers(values):
    if not all(math.isfinite(x) and abs(x) <= 3.4028234e38 for x in values):
        raise ValueError("invalid map scalar")
    return " ".join(format(float(x), ".9g") for x in values)


def quote(value):
    if any(c in value for c in "\r\n"):
        raise ValueError("expected single-line text")
    return '"' + value.replace('\\', '\\\\').replace('"', '\\"') + '"'


def transform_count(lines):
    return sum(line.lstrip().startswith(("createTransform ", "createNode -at transform "))
               for line in lines)


def append_descent(lines, data, base):
    ref = transform_count(lines)

    def attach(name, schema, values, text=None):
        nonlocal ref
        lines.append(f'createTransform -root -name {quote(name)} -t 0 0 0 0 0 0 -s 1 1 1;')
        string = "" if text is None else " -v " + quote(text)
        lines.append(f'setSchema -ref {ref} -at {schema}{string} -t {numbers(values)};')
        ref += 1

    balls = data["balls"]
    lateral = data["lateral"]
    if not 3 <= len(balls) <= 32 or not 1 <= len(lateral) <= 65536:
        raise ValueError("invalid course size")
    attach("Course", 46101, [*data["origin"], data["length"], data["side"], data["spacing"],
                             data.get("sandStart", data["length"]), data.get("halfRateDistance", 85),
                             data.get("panoramic", False), len(lateral), len(balls)])
    for i in range(0, len(lateral), 32):
        chunk = lateral[i:i+32]
        attach(f"CourseSamples{i}", 46102, [i, *chunk, *([0] * (32 - len(chunk)))])
    camera = data["camera"]
    graph = (base / camera["graph"]).read_text(encoding="utf-8")
    # Keep one physical command line. Escape the escape character first.
    graph = graph.replace("%", "%25").replace("\n", "%0A").replace(";", "%3B")
    attach("DescentCamera", 46103, [camera.get("clearance", 1.5),
                                     camera.get("distanceScale", 1)], graph)
    for bank, key in enumerate(("shots", "panoramic")):
        for i, (state, row) in enumerate(camera[key].items()):
            follow = row.get("screenFollow")
            end = row["endOffset"] if row.get("moveSeconds", 0) > 0 else [0]*3
            attach(f"Shot{bank}_{i}", 46104, [
                bank, *row["offset"], row.get("fovY", 45), row.get("lead", 2),
                row.get("response", 5), *end, row.get("moveSeconds", 0),
                row.get("speedPullback", .04), row.get("minHold", 1), follow is not None,
                *(follow["anchor"] if follow else [0, 0]),
                follow.get("padding", .08) if follow else 0], state)
    for i, row in enumerate(balls):
        radius = row["radius"]
        shape = ("Sphere", "Cylinder", "Capsule").index(row.get("shape", "Sphere"))
        attach(f"RollSettings{i}", 46105, [
            i, row["lane"], row["advance"], radius, row["bounce"], row["sink"], shape,
            row.get("halfLength", 0), row.get("mass", radius**3), row.get("drift", 0),
            row.get("pace", 0), row.get("finish") == "Chrome"])


def read_valley(path):
    """Read the terrain-paint subset of the checked-in valley scene by transform ref."""
    nodes, sites = [], []
    for line in path.read_text(encoding="utf-8").splitlines():
        if line.lstrip().startswith("//"):
            continue
        t = shlex.split(line.strip().removesuffix(";"))
        if not t or t[0] in ("reference", "editorSet", "fileInfo", "uuid", "source", "setExportAttr"):
            continue
        if t[:3] == ["createNode", "-at", "exportSettings"]:
            continue
        if t[0] == "createTransform":
            pos = t.index("-t")
            scale = t.index("-s")
            pose = list(map(float, t[pos+1:pos+7]))
            nodes.append(dict(name=t[t.index("-name")+1], center=pose[:3], yaw=pose[4],
                              halfExtent=list(map(float, t[scale+1:scale+4]))))
        elif t[0] in ("setSchema", "setEnvVolume"):
            ref = int(t[t.index("-ref")+1])
            if not 0 <= ref < len(nodes):
                raise ValueError("dangling transform ref")
            z = nodes[ref]
            values = t[t.index("-t")+1:]
            if t[0] == "setEnvVolume":
                z["priority"], z["feather"], z["density"] = map(float, values[:3])
            elif t[t.index("-at")+1] == "46108":
                sites.append(dict(position=z["center"], yaw=z["yaw"],
                                  ecotope={"0": "wetland", "1": "meadow", "2": "heath"}[values[0]]))
            elif t[t.index("-at")+1] == "46106":
                z["ecotope"] = {"0": "wetland", "1": "meadow", "2": "heath"}[values[0]]
        else:
            raise ValueError(f"unsupported terrain command {t[0]}")
    return {"bistros": sites, "zones": [z for z in nodes if "priority" in z]}
