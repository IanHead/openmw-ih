# Cloud baker

Offline baker for the Vulkan physical sky's horizon cloud band
(`files/shaders/vulkan/skyclouds.glsl`). It renders a 360 degree panorama of
distant clouds with six-way column-frame lighting into
`files/data/textures/omw/sky/horizon_band_{a,b}.png` (one 2048x256 strip per
formation: cumulus, stratocumulus, cumulonimbus, overcast).

- `bake_horizon.py`: the reference, NumPy on the CPU. Slow (about 15 minutes
  per formation at full size) but simple to read. Holds the formations, the
  model and the output format.
- `bake_horizon_gpu.py`: the same model as WGSL compute shaders through wgpu
  (Vulkan). About 1 second per formation; matches the reference to PNG
  rounding. Anvils are not implemented here.

## Setup (GPU baker)

```bash
python3 -m venv .build/cloudbake-venv
.build/cloudbake-venv/bin/pip install wgpu numpy pillow
```

## Bake

```bash
# Quick look at one formation (90 degrees at the final angular resolution):
.build/cloudbake-venv/bin/python -I enhanced/tools/cloudbake/bake_horizon_gpu.py cumulus /tmp/bake \
    --width 512 --sector 90 --preview
# The shipped atlas:
.build/cloudbake-venv/bin/python -I enhanced/tools/cloudbake/bake_horizon_gpu.py atlas /tmp/bake --preview
cp /tmp/bake/horizon_band_{a,b}.png files/data/textures/omw/sky/
```

Previews show the strip under a low sun (top) and a high sun (bottom) the way
the run time lights it, without the phase function. Keep previews at the final
angular resolution (512 columns per 90 degrees): finer previews hide aliasing.
