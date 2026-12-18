# PBR shading credits

The `wareya` lighting model in `pbrwareya.glsl` (and its use from `pbr.glsl`)
ports the lighting, parallax occlusion mapping and parallax self-shadowing of
**OpenMW-PBR** by Alexander Nadeau (wareya) to the Vulkan renderer:

- Source: https://github.com/wareya/OpenMW-PBR
- Reference revision: `f202012d32d3bb04de6ebaf621a582ccc87e5a35`
- License: GNU General Public License v3.0, the same as OpenMW.

Principal source files adapted:

- `shaders/lib/light/lighting_pbr.glsl`: diffuse/specular terms, ambient and
  sun handling.
- `shaders/lib/material/parallax.glsl`: parallax occlusion and self-shadowing.
- `shaders/lib/core/lighting_fragment_impl.glsl`: per-light accumulation.

Changes for this renderer: GLSL 4.50 / SPIR-V, the Vulkan renderer's push
constants and instance/light storage buffers, its cascade and point-light
shadow inputs, and the terrain-blending path. Any errors introduced by the port
are ours, not the original author's.
