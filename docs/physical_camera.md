# Physical camera

Select a perspective camera in the editor and enable **Physical camera**
in its inspector. Look through that camera in a Lit viewport to judge
focus and exposure. Choose it under **World Settings > Default camera**,
save the scene and cook the project to start the viewer with this lens.

In the viewer, **Quality > Post Processing > Physical camera** adjusts
the current shot for the session. Use the editor to save changes.
Orthographic cameras ignore the lens. With physical mode off the camera
uses its original field of view and the usual post-processing controls.

| Control | Default | Effect |
| --- | --- | --- |
| Focal length | 50 mm | A longer lens narrows the view. |
| Sensor height | 24 mm | Sets the vertical film gate. The viewport aspect determines horizontal coverage. |
| Aperture | f/4 | A lower f-number increases light and softens out-of-focus detail. |
| Focus distance | 8 m | Sets the sharp plane along the camera axis. The near limit is 1 mm beyond the focal length. |
| Shutter speed | 1/60 s | A longer exposure brightens the image and increases blur when motion blur is enabled. |
| ISO | 100 | Doubling ISO brightens the image by one stop. |
| Compensation | 0 EV | Adds or removes stops without changing blur. |

To compare depth of field at equal exposure, start at f/4 and 1/60 s.
Open to f/2 and shorten the exposure to 1/240 s. Keep the focus distance
and ISO fixed. The subject stays sharp while the background softens.

The renderer uses manual EV100 exposure while the lens is active.
It computes a thin-lens blur radius per depth sample in both the low
and HQ bokeh passes. The selected pass's pixel radius cap still applies.
Disabling the pass with `--without dof` skips the effect. Motion blur
uses at most one frame of velocity even for longer shutter times.

## Scene commands

For the first camera created in a `.tour`, these commands set the second
shot above and make it the default. Shutter speed is the denominator of
the exposure time in seconds.

```text
setCamAttr -ref 0 -at physical -v 1;
setCamAttr -ref 0 -at aperture -v 2;
setCamAttr -ref 0 -at shutterSpeed -v 240;
editorSet -k "camera.default" -v "ref 0";
```

The other numeric attributes are `focalLengthMm`, `sensorHeightMm`,
`focusDistance`, `iso` and `exposureCompensation`. Physical perspective
cameras carry the lens values in their cooked camera record. Use a
matching viewer to load these packages. Existing perspective and
orthographic records keep their previous layout.
