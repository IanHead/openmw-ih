# Cloud textures of the physical sky

The Vulkan physical sky's clouds (`files/shaders/vulkan/skyclouds.glsl`) are photographs,
separated offline into how opaque each cloud is and how bright it is within itself, and lit
again in the game by its own sun, sky and moons. Both tools work on the GPU and refuse to run
in software.

```
python3 -m venv .build/cloudbake-venv
.build/cloudbake-venv/bin/pip install wgpu numpy scipy pillow
.build/cloudbake-venv/bin/python enhanced/tools/cloudbake/bake_photo_sky.py <hdrs> <photographs> files/data/textures/omw/sky
.build/cloudbake-venv/bin/python enhanced/tools/cloudbake/preview_sky.py files/data/textures/omw/sky <pictures>
```

- `bake_photo_sky.py` makes the textures (about 30 seconds). Name layers at the end
  (`cumulus,broken` or `storms`) to make only those again. `<hdrs>` holds the 8K Radiance files
  from Poly Haven, `<photographs>` the storm photographs as `<number>.img`; both are listed in
  `files/data/textures/omw/sky/CREDITS.md`.
- `preview_sky.py` draws every sky at four times of day with the game's own cloud shader (about
  8 seconds; needs `glslangValidator`). The clear sky behind the clouds is a stand-in.
- `gpu.py`: the kernels and blurs they share.
