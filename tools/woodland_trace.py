"""Optional per-tile source diagnostics for Forest Descent."""
import json


class WoodlandTrace:
    def __init__(self, directory, tile, output):
        self.x, self.z = tile
        if not (0 <= self.x < 40 and 0 <= self.z < 40):
            raise ValueError("Woodland trace tile must be in [0,39] on each axis")
        self.directory = directory.resolve()
        if self.directory.is_relative_to(output.resolve()):
            raise ValueError("Choose a trace directory outside the build output")
        self.directory.mkdir(parents=True, exist_ok=False)
        self.previous = None
        self.stages = []

    def record(self, name, density, enabled=True):
        stage = {"name": name, "enabled": enabled}
        if enabled:
            import cv2
            import numpy as np
            data = density.copy()
            path = self.directory / f"{name}.png"
            if not cv2.imwrite(str(path), data):
                raise OSError(f"Cannot write {path}")
            stage.update(file=path.name, total=int(data.sum(dtype=np.int64)))
            if self.previous is not None:
                delta = data.astype(np.int16) - self.previous
                stage.update(increased=int((delta > 0).sum()), decreased=int((delta < 0).sum()),
                             newly_zero=int(((delta < 0) & (data == 0)).sum()),
                             newly_nonzero=int(((delta > 0) & (self.previous == 0)).sum()),
                             change=int(delta.sum(dtype=np.int64)))
            self.previous = data
        self.stages.append(stage)

    def finish(self, terrain, populated):
        # Population can change the persisted PNG without mutating its input.
        if populated:
            import cv2
            path = terrain / f"m_{self.x:02}_{self.z:02}.png"
            image = cv2.imread(str(path), cv2.IMREAD_UNCHANGED)
            if image is None:
                raise OSError(f"Cannot read {path}")
            self.record("after_population", image[:, :, 1])
        else:
            self.record("after_population", None, False)
        x, z = (self.x - 20) * 1000, (self.z - 20) * 1000
        report = dict(version=1, tile=[self.x, self.z], bounds_xz=[x, z, x+1000, z+1000],
                      axes="columns +X, rows +Z", units="source green bytes", stages=self.stages)
        (self.directory / "manifest.json").write_text(json.dumps(report, indent=2), encoding="utf-8")
