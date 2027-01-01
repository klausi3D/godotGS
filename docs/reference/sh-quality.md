# Spherical harmonics quality

`rendering/gaussian_splatting/rendering/sh_bands` accepts 0–4. The registered
value `-1` selects the named quality tier recommendation, or SH4 when no tier
supplies one. Existing explicit values 0–3 remain intentional quality reductions.
The effective configuration snapshot reports the selected degree and its source.
Degree-four assets require SH4 for all view-dependent terms. Lower-degree assets
use their available terms; raising the maximum does not invent missing data.

Selecting fewer degrees reduces evaluated SH work. GPU record allocation remains
176 bytes unquantized or 160 bytes quantized. The legacy logical coefficient ratio
relative to SH3 is not a measurement of allocated VRAM or frame time.

The renderer evaluates SH4 and compensates assets trained with antialiasing. SPZ v4
rendering is not yet qualified with real scans.
