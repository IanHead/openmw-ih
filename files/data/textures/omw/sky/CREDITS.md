# Physical sky textures

`starmap.png`, `masser.jpg` and `secunda.jpg` come from VAIO in Rafael's Shader Pack
(Nexus Mods 53667, version 2.3), released under the GNU General Public License v3, the
same license as OpenMW. The Vulkan physical sky (`files/shaders/vulkan/physicalsky.glsl`
and the `sky*.comp` passes) is a port of VAIO's sky rendering.

`horizon_band_a.png` and `horizon_band_b.png` are generated for OpenMW Enhanced by
`enhanced/tools/cloudbake/bake_horizon_gpu.py atlas <dir>` (procedural clouds, no
third-party content; the CPU reference `bake_horizon.py` gives the same result): the
horizon cloud band's baked light, one strip per formation (cumulus, stratocumulus,
cumulonimbus, overcast). See `enhanced/tools/cloudbake/README.md` and the scripts for
the channel layout.
