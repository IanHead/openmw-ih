# openmw-ih

A personal fork of [OpenMW](https://openmw.org), the open-source engine for *The Elder Scrolls III: Morrowind*, focused
on Vulkan rendering performance. It makes trade-offs to get there, so it probably won't suit everyone. If you want
something stable and widely tested, use [OpenMW](https://openmw.org) itself.

It builds on [OpenMW Enhanced](https://github.com/acidpointer/openmw-enhanced) by acidpointer, who wrote the original
experimental Vulkan renderer, the occlusion culling and the packaging. This fork takes the Vulkan renderer further and
uses it by default. It is still experimental; the game falls back to OpenGL where Vulkan isn't available.

> This project is unofficial. Please report problems with this fork here, not to the OpenMW team.
> You need your own copy of Morrowind to play.

![Sunset over Balmora, with rays of sun between the clouds](enhanced/docs/images/sky-sunset.jpg)

Contents: [How it differs from OpenMW](#how-it-differs-from-openmw) · [Trade-offs](#trade-offs) ·
[Using it](#using-it) · [Building on Linux](#building-on-linux) · [Credits](#credits) · [Licence](#licence)

## How it differs from OpenMW

The base is OpenMW 0.53 development code, merged up to
[`b8285cc95d`](https://gitlab.com/OpenMW/openmw/-/commit/b8285cc95d) (8 November 2026).

**What stays the same.** The formats of saves and content files are untouched, and there are no additions to the Lua
API. Game rules are not meant to change. OpenGL is still there for anything Vulkan gets wrong.

| Area | From OpenMW Enhanced | Added in this fork |
|---|---|---|
| Vulkan | First renderer, basic PBR, height fog, parallel mesh and texture preparation | Most of what follows |
| CPU work | Occlusion culling | GPU-depth occlusion, threaded frame preparation, shadow caster culling, animation on several cores |
| Picture | | wareya's PBR, soft and point-light shadows, water, sky, rain, terrain blending, FSR |
| Feel | | Eased steps, animations and cell changes |
| Packaging | AppImage and Arch packages, LuaJIT with Good GC | Building an AppImage without Docker |

### Why a Vulkan renderer

OpenMW draws through OpenSceneGraph and OpenGL. In busy outdoor scenes, much of a frame goes on the processor walking
the scene and issuing thousands of draws, many of them for shadows. Vulkan allows draws to be merged, work to be spread
over threads, and results from the graphics card to be reused in ways that are hard to add to the existing path.

The simulation and the scene graph are still OpenMW's. Each frame, the engine culls the scene as usual, and the Vulkan
renderer turns the result into draws. That keeps mods, animation and scripts working, but it also sets a limit: culling
and preparing individual objects still costs processor time.

### Performance

| Change | Why |
|---|---|
| **Threaded frame preparation.** The main thread simulates and culls; a second prepares and submits the previous frame. | Preparing draws took about a third of the main thread's time. |
| **Bindless textures and merged draws.** Textures sit in one indexed array, and compatible draws become one indirect call. | Changing state for every object was a large part of the cost per draw. |
| **Depth pre-pass and terrain occluders.** Solid surfaces are laid down depth-only first. | Physically based shading is expensive; each pixel should be shaded about once. |
| **Occlusion against the graphics card's own depth.** Objects are tested against the last frame's depth. | It is more exact than simplified occluders drawn on the processor. |
| **Shadow caster culling.** Objects are skipped if their shadow can't reach anything visible, or is only a few pixels wide. | Shadow draws were about 90% of all draws in a Balmora street. |
| **Far shadows every second frame**, and none at night. | Distant shadows barely change, and the moons cast no sharp ones. |
| **Skinning on the graphics card.** Characters are animated once per frame and reused by every view. | The processor otherwise repeats it for shadows and reflections. |
| **Mesh cache and shader precompilation.** Models are optimised once and kept on disk; shaders compile at startup. | It moves stutter out of play and into the first start. |
| **Native ambient occlusion** (optional). | It cost about 0.4 ms outdoors, against 2 to 3 ms for the HBAO post-processing shader it replaced. |
| **FSR 3.1** upscaling and frame generation (optional). | For high resolutions and weaker graphics cards. |
| **Fewer pathfinding rebuilds.** Swaying trees no longer trigger them. | Their moving collision kept one thread rebuilding for ever. |
| **Skeletons move on several cores**, if the processor has them to spare. | In a crowded city, animation was one of the largest costs on the main thread. |
| **Distant characters** move and run their scripts less often. | It starts 30 metres away and grows to at most a twentieth of a second at 60, for scripts a tenth. Fighters' scripts always run. |
| **Effects out of view stand still**, and rays skip whole cells they can't hit. | City mods place hundreds of flames and lights around the player. |

Some ideas were measured and dropped. Full deferred shading would still need the current path for foliage, water and
particles, and the depth pre-pass already gives most of its benefit. Replaying captured objects instead of walking them
each frame made no measurable difference.

**Measurements.** Ryzen 5 1600, Radeon RX 6700 XT, 3440x1440, no upscaling, one outdoor scene near Dagon Fel, on
19 December 2026. The OpenGL figure is this fork's own OpenGL renderer; stock OpenMW was not measured.

| Configuration | Frames per second |
|---|---|
| OpenGL | 92 |
| Vulkan, features matched to OpenGL | 109 |
| Vulkan, full PBR, parallax and soft shadows | 78 |
| The same, with native ambient occlusion and glow instead of the post-processing versions | 94 |

So Vulkan is faster for the same picture, and spends that lead when the heavier features are on. Processor-side work
since then has made it faster outdoors. The physical sky and rain came later still, and cost more again; see
[Sky and weather](#sky-and-weather).

### Why effects are built in

Several effects here began as other people's shaders. They work well as mods in OpenMW, and the links below lead to the
originals. They were brought into the renderer for two reasons.

- **Speed.** Post-processing shaders each run over the whole screen, after everything is drawn. The set used while this
  fork was developed took 5 to 6 ms a frame at 3440x1440. Inside the renderer, effects can share their work, skip what
  is hidden, and do some of it once per frame instead of once per pixel.
- **Fewer glitches.** A post-processing shader sees only the finished picture and one depth per pixel, so fog left dark
  rectangles around leaves and glass. It also can't tell the water, lamps or distant land what the sky looks like. Built
  in, they all use the same sky and fog.

Mods that replace OpenMW's own shader files, as water mods do, are written for OpenGL. The Vulkan renderer has its own
shaders and can't load them.

### Lighting and materials

![Lamp shadows and glow, off and on](enhanced/docs/images/lamps.gif)

- **Physically based shading** for every lit surface, ported from wareya's
  [OpenMW-PBR](https://github.com/wareya/OpenMW-PBR), with parallax occlusion mapping. Most Morrowind textures have no
  PBR data, so a model that estimates roughness sensibly mattered more than one that needs new assets. A second
  lighting model was written and then removed, so that there is only one to maintain.
- **Sun shadows** that are crisp near what casts them, widen with distance, and soften under cloud. One fixed blur looks
  wrong either near or far. The cascades fit themselves to the depth of the visible scene, which puts the detail where
  you are looking.
- **Shadows from lamps and fires**, up to 16 at once and 8 by default. Interiors are lit almost entirely by them. They
  are cached and redrawn only when something moves, and are off outdoors by default because of their cost.
- **Calmer flames.** Flicker is quicker but shallower than the original, and open flames move slightly, so their
  shadows waver.
- **Light glow and lens flare** are drawn in the scene, not as a post-processing pass. That way the glow shows behind
  leaves and cloth, and whatever blocks a lamp's light also cuts into its glow. A pixel only works through the lamps
  that can reach it. Dithering hides the colour bands.
- **Terrain blending** fades rocks and building bases into the ground, to hide hard seams.

### Sky and weather

![Sky, off and on](enhanced/docs/images/sky.gif)

![Rain and wet ground, off and on](enhanced/docs/images/rain.gif)

The atmosphere, fog, stars and moons are ported from VAIO, in [Rafael's Shader Pack](https://www.nexusmods.com/morrowind/mods/53667). Its atmosphere model
is by Fernando García Liñán. The clouds are cut from photographs by [Poly Haven](https://polyhaven.com) and Wikimedia
Commons contributors ([all of them](files/data/textures/omw/sky/CREDITS.md)).

The wet ground is based on [Wetness Effects](https://www.nexusmods.com/skyrimspecialedition/mods/112739)
from Skyrim's Community Shaders, by riverwood, doodlez and profjack.

- **Atmosphere.** One sky colours the fog, the water and the light on the ground.
- **Clouds from photographs.** Procedural and ray-marched clouds were tried first, and looked like flat layers or cost
  too much. The photographs are split beforehand into how opaque and how bright each cloud is, then lit by the game's
  own sun, sky and moons. Clouds near the horizon fade into the same colour as distant land.
- **Sun rays** between the clouds, worked out once per frame in a small table. Gaps are compared with the cloud around
  them, so single shafts stand out.
- **Rain** drawn by the renderer in place of the original particles, which fell through roofs. A map of the world from
  above keeps sheltered places dry. Outdoor surfaces darken, gather puddles and dry out again.

- **Mist** drifts through valleys and over water in the distance, and clouds gather around mountains. It hides how simple
  distant land is and adds depth. Soft sprites rather than ray marching, placed by a map of the world from above.
  Mountains are found by how far they rise above the land around them, so small and large ones both work.

![Mist indoors, off and on](enhanced/docs/images/indoor-mist.gif)

- **Mist indoors** lies on the floors of caves, tombs, sewers and ruins, lit by nearby lamps. The fork tells these places
  from homes and shops by the pieces they are built of, so it works with new places from mods too, but it can guess wrong.

### Distant land

![Distant land, off and on](enhanced/docs/images/distant-land.gif)

Past the reach of the shadow maps, Morrowind's hills look like smooth clay, most of all at dawn and dusk.

- **Shade and shadows** come from a map of the world drawn from above. It is updated a little each frame, so it costs one
  lookup per pixel and stays still when the camera turns, unlike screen-space shadows.
- **Relief** from a simulated eroded landscape is laid over distant ground and rocks at two sizes. It isn't the true
  shape of the land, only a believable one. Beaches are left smooth, and it fades out close by.

Whole-frame times for the sky, on the same machine and resolution as above, on 22 December 2026. "Original" is Vulkan
with the game's own sky:

| Scene | Original sky | Physical sky |
|---|---|---|
| Over land, clear noon | 6.3 ms | 6.8 ms |
| Over land, thunderstorm at noon | 9.9 ms | 11.4 ms |
| Facing the sun, cloudy dusk | 8.9 ms | 9.2 ms |
| Facing the sun, thunderstorm at dusk | 11.5 ms | 13.5 ms |

Wet ground costs more as well: about 2 ms over land at dusk after rain. `vulkan physical sky = false` and
`vulkan wet surfaces = false` under `[Shaders]` turn these off.

### Water

![Water, off and on](enhanced/docs/images/water.gif)

The waves, foam and water colours are ported from [Rafael's Shader Pack](https://www.nexusmods.com/morrowind/mods/53667). The ripples
follow OpenMW's own simulation.

Reflections can be planar (the scene drawn twice), screen-space, or a mix of the two, which is the default. A mix avoids
most of the cost of the second drawing while still reflecting what is off screen.

- **Caustics** are part of the sunlight instead of an effect on the surface. They keep out of shadows, fall on swimmers
  as well as the bed, and show from above and below. The pattern was baked from light refracted through waves. The idea
  came from Rafael's Shader Pack; the method and the texture are this fork's own.
- **Clearer water** absorbs red light first, so shallows show their bed and turn blue-green with depth.
- **Waves and foam**, with the pack's normal map: rolling waves, finer ripples, lapping shores,
  light shining through crests, and water coloured by region. The original steps along each view ray to find the waves;
  here one evaluation gives their height and slope together. The surface itself stays flat, so waves have no silhouette.
- **Ripples and wakes** spread from whoever wades or swims, and pass through each other. They are simulated on the
  graphics card in a square around the player. Fish leave the surface alone until they break it.
- **Splashes** where something falls in, climbs out, wades or swims, or where a projectile hits the water. Items you drop
  make none, because the game doesn't let them fall.
- **Water on the lens** after a splash close by and on coming up for air. Going under washes it off. It is the rain's
  own effect, reused. The drops are out of focus, as they would be on a real lens.
- **Blur under water** that grows with distance, so what is close stays clear.

### Feel

These work with either renderer, and each can be switched off in the settings.

- Steps and ledges are eased instead of snapping the camera. Collision and positions are unchanged.
- Animations blend into each other, and weapon wind-ups glide to their stop. Attack timing and strength are unchanged.
- Cell changes fade to black and wait for loading and scripts to settle, to hide the hitch of arriving.

## Trade-offs

- **Narrow testing.** It is developed and played on Linux with a Radeon RX 6700 XT. Other graphics cards and systems
  have had far less testing.
- **Vulkan first.** Most new graphics features are for Vulkan only. OpenGL keeps its original sky, rain and lighting.
- **Quality given up for speed.** Shadows of very small or distant things are skipped, and far shadows can lag a
  moving object by a frame. Post-processing uses 8-bit images by default, as OpenGL does, even for HDR shaders.
- **Script timing.** With smooth cell transitions on, the player's teleports wait for the fade. A script that moves the
  player and reads their position straight afterwards still sees the old one. Set `smooth cell transitions = false`
  under `[Game]` if a mod relies on that.
- **Some shaders overlap.** Don't add a sky or ambient occlusion post-processing shader on top of the built-in ones.
- **Its own look.** The sky, rain and materials are not meant to match the original game's.
- **Slower first start, more disk space.** The mesh cache can grow to 4 GB by default.
- **Behind OpenMW.** Upstream changes arrive only when they are merged by hand.
- **Things change.** Settings and defaults follow one person's taste. Keep backups of your saves.

## Using it

The Vulkan renderer and its features are on by default. To go back to OpenGL, put this in `settings.cfg` (on Linux,
`~/.config/openmw/settings.cfg`) and restart:

```ini
[Video]
renderer = opengl
```

The sun's shadows are still off by default, as in OpenMW; turn them on under Video > Shadows in the settings window.

The first start compiles shaders and prepares meshes, so it takes longer. Most options are in
the in-game settings window under Video, with sky, weather and light on the Effects tab.
[`files/settings-default.cfg`](files/settings-default.cfg) describes them all.

## Building on Linux

```sh
./enhanced/scripts/build-host-deps.sh       # once: OpenSceneGraph, Bullet, Recast, linuxdeploy
./enhanced/scripts/build-appimage-host.sh   # .build/native/dist/OpenMW-Enhanced-x86_64.AppImage
```

This AppImage needs the glibc of the machine it was built on, or newer.
[`enhanced/README.md`](enhanced/README.md) covers portable and Arch Linux builds.

Where things are:

| Path | Contents |
|---|---|
| `apps/openmw/mwrender/vulkan/` | the Vulkan backend and frame driver |
| `components/render/` | the interface between the engine and a renderer |
| `files/shaders/vulkan/` | its shaders |
| `enhanced/tools/cloudbake/` | tools that turn photographs into the sky's cloud textures |
| `enhanced/` | build and packaging scripts, patches |

## Credits

- The [OpenMW team](AUTHORS.md), for the engine.
- [acidpointer](https://github.com/acidpointer/openmw-enhanced), for OpenMW Enhanced and its Vulkan renderer, and
  [sableeyed](https://github.com/sableeyed/openmwocclusion-linux), for the occlusion culling it started from.
- [OwnlyMe](https://github.com/ownlyme/openmw-lua-unleashed), for the LuaJIT Good GC patch
  ([provenance](enhanced/patches/catalog/luajit-good-gc.toml)).
- [wareya](https://github.com/wareya/OpenMW-PBR), for OpenMW-PBR ([details](files/shaders/vulkan/PBR-CREDITS.md)).
- [Rafael's Shader Pack](https://www.nexusmods.com/morrowind/mods/53667), whose VAIO shader the atmosphere, fog, star map and
  moons are ported from, and whose water shader and normal map the waves and foam come from (GPLv3). VAIO's atmosphere
  model is by Fernando García Liñán (MIT), after Sébastien Hillaire's 2020 paper.
- [Poly Haven](https://polyhaven.com) and photographers on Wikimedia Commons, for the clouds
  ([full list](files/data/textures/omw/sky/CREDITS.md)).
- riverwood, doodlez and profjack, for [Wetness Effects](https://www.nexusmods.com/skyrimspecialedition/mods/112739) in
  [Community Shaders](https://github.com/community-shaders/skyrim-community-shaders) for Skyrim, which the wet ground and
  puddles are based on.
- The mods in the pictures: [Beautiful Cities of Morrowind](https://www.nexusmods.com/morrowind/mods/49231) by RandomPal
  and the Morrowind Modding Community, [Vurt's Morrowind Visual
  Resurgence](https://www.nexusmods.com/morrowind/mods/56037) with
  [LiamMello's PBR maps](https://www.nexusmods.com/morrowind/mods/57592),
  [West Gash trees](https://www.nexusmods.com/morrowind/mods/44173) by Melchior Dahrk, and
  [grass](https://www.nexusmods.com/morrowind/mods/46377) by Aesthesia. None of them come with this fork.
- AMD, for [FidelityFX](extern/fidelityfx/PATCHES.md), and Arseny Kapoulkine, for meshoptimizer.

Much of this fork's code was written with Claude, an AI assistant.

## Licence

GPLv3, like OpenMW; see [LICENSE](LICENSE). Some files carry their own compatible licences:

- `extern/fidelityfx/` and `extern/meshoptimizer/`: MIT.
- `files/data/textures/omw/sky/cloud_sprites.png`: CC BY-SA 4.0
  ([credits](files/data/textures/omw/sky/CREDITS.md)).
- Fonts: [DejaVu](files/data/fonts/DejaVuFontLicense.txt),
  [Demonic Letters](files/data/fonts/DemonicLettersFontLicense.txt) and
  [Mystic Cards](files/data/fonts/MysticCardsFontLicense.txt).
