# User Manual: Lighting Behavior

This page describes what lighting usually looks like on splats and which controls give the safest, fastest results.

## What You Should Expect Visually

- Splats react to direct lights, but shading is not identical to mesh materials.
- Shadowed areas should read clearly, with strength controlled by project lighting settings.
- Scene readability depends on both direct lighting and indirect/environment contribution.
- Lighting changes should be visible after adjusting light intensity, direction, or shadow strength.
- Lights add to splats as they add to meshes: twice the energy is twice the added light, two lamps give the sum of both, and a
  lamp falls off in the same way. With the default settings a splat keeps its captured colour and gets the light that a
  mesh gets on top. If that makes a scan too bright, lower `direct_light_scale`.
- In a project where every splat is an object that your lights should light like a mesh, leave `direct_light_scale` at 1
  and set `indirect_sh_scale` to 0. Both are project settings and act on **all** splats: a scan in the same project loses its captured
  colour, and splats that no light reaches turn black. Set a flat ambient colour in the environment for the shaded sides;
  ambient light from the sky does not reach splats yet ([#1061](https://github.com/klausi3D/godotGS/issues/1061)).
- The renderer takes the captured colour for the colour of the material. Where the scan was in shade, a new light adds less.
- Splats get no brighter than white. A mesh in strong light can go beyond that, which you see with glow or with a tonemapper
  other than Linear. [Details](../../architecture/lighting-system.md#light-in-linear-space).
- A scan already contains the light of its capture. A shadow takes that captured colour away as far as the light that casts it
  is bright: all of it for a white sun with energy 0.5 or more, half at energy 0.25, nothing for a light that is off. So a lamp
  can be dimmed to 0 without leaving a dark spot. A light colour with no channel at full brightness lowers the effect like a
  lower energy: a sun with energy 0.5 and a light grey (0.8) removes about 60 %.
  [How it is calculated](../../architecture/lighting-system.md#shadows-on-the-captured-colour).

## Common Confusion Points

- "Everything looks flat": usually too little direct light or no meaningful light direction.
- "Shadows are too harsh": shadow strength is likely too high for the scene style.
- "Shadows seem missing": the light may not cast shadows, its energy may be low or its colour dark, or receiver settings are too weak.
- "One level looks correct, another does not": each scene can have different environment and post-processing setup.

## Which Setting Knobs Are Safe to Tweak First

1. `direct_light_scale` (first control for stronger/weaker light response)
2. `indirect_sh_scale` (ambient fill amount)
3. `shadow_strength` (how heavy shadows read)
4. Keep bias controls for later fine-tuning

Reference:
- [Project settings reference](../../reference/project-settings.md)

## When to Use Troubleshooting Docs

Use troubleshooting docs when lighting remains broken after initial adjustments:

- persistent incorrect shadow behavior
- severe flicker or unstable lighting from frame to frame
- startup/runtime shader errors affecting light or shadow output

Start here:
- [Recurring issues](../../troubleshooting/recurring-issues.md)

## Deeper Architecture (Engineers)

For shader/path internals and constraints:
- [Lighting system architecture](../../architecture/lighting-system.md)
- [Render pipeline architecture](../../architecture/render-pipeline.md)
