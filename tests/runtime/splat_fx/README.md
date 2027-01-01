# Splat Star

From the repository root, use a GodotGS editor binary with a display and a native RenderingDevice.

```sh
godotgs --path tests/runtime/splat_fx
godotgs --path tests/runtime/splat_fx --fixed-fps 60 --script "$PWD/tests/runtime/test_splat_fx.gd"
```

Space pauses and resumes. The left and right arrows scrub by 0.1 seconds. R restarts.
To reuse the star, copy `star.gd` and `star.tscn` to the root of your project and
instantiate `star.tscn`. The camera and keyboard controls belong to the demo.
The four-second `scatter` animation drives `progress` and `flare`. Pause the
AnimationPlayer to set them from a script. The 32 nodes share a single Gaussian.
Each keeps its identity as it moves out and returns.

The second command checks the loaded scene at five animation times. It samples
the image and the renderer's per-instance counters. Set `GODOTGS_FX_IMAGES` to
a fresh absolute directory to save those views. Append `-- freeze` to hold the
sparks still or `-- lag` to seek one 60 Hz step late. Each control must fail on
the first moving pose. This probe measures neither real-time pacing nor capacity
for a larger emitter.

## Moving force field

```sh
godotgs --path tests/runtime/splat_fx res://field.tscn
godotgs --path tests/runtime/splat_fx --fixed-fps 60 --script "$PWD/tests/runtime/test_splat_force.gd"
```

The gold star rests while a sphere pushes individual tips outwards. The blue
sparks sit outside the sphere's target subtree, even when inside its radius.
Space pauses the orbit, R returns the field to the right tip and F toggles
the force. Pause at that tip to see the difference.

The probe checks the tip positions, vacated spots and blue controls with wind
disabled. A hidden sphere still acts. Disabling it must restore the star.
Append `-- hide` to omit that last switch (failure at `returned`), or
`-- world` to remove the scope restriction (failure at `east`).
