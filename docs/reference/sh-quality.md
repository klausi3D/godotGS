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

Full SPZ-v4 rendering additionally requires antialias compensation and qualified
GPU/real-scan evidence. SH4 availability alone does not complete that qualification.
