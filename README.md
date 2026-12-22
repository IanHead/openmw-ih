# openmw-ih

A personal fork of [OpenMW](https://openmw.org), the open-source engine for *The Elder Scrolls III: Morrowind*, focused
on Vulkan rendering performance. It makes trade-offs to get there, so it probably won't suit everyone. If you want
something stable and widely tested, use [OpenMW](https://openmw.org) itself.

It builds on [OpenMW Enhanced](https://github.com/acidpointer/openmw-enhanced) by acidpointer, which adds occlusion
culling, packaging and a LuaJIT with better garbage collection to OpenMW 0.53. The Vulkan renderer is experimental and
has to be switched on; the OpenGL renderer is still the default.

> This project is unofficial. Please report problems with this fork here, not to the OpenMW team.
> You need your own copy of Morrowind to play.

![Sunset over Balmora, with rays of sun between the clouds](enhanced/docs/images/sky-sunset.jpg)

| Fair weather | Thunderstorm |
|---|---|
| ![Clouds over the hills at noon](enhanced/docs/images/sky-noon.jpg) | ![Rain under heavy cloud](enhanced/docs/images/sky-storm.jpg) |

## What the Vulkan renderer adds

**Performance**
- Bindless textures, merged draw calls, characters animated on the GPU, and skipping objects whose shadows nobody can see.
- Optimised meshes and compiled shaders, cached on disk.
- AMD FSR 3.1 upscaling and frame generation (optional).

**Sky and weather**
- A physically based atmosphere through the day and night, with stars, Masser and Secunda.
- Clouds made from photographs and lit again by the game's own sun, sky and moons: wispy cirrus, drifting
  fair-weather clouds, broken decks, overcast and storm towers. No ray marching.
- Crepuscular rays between the clouds, and fog that takes the colour of the sky behind it.
- Rain drawn by the renderer: lit streaks, splashes and distant sheets, with nothing falling under roofs. Surfaces
  darken, turn glossy and gather puddles, then dry.

**Light and materials**
- Physically based shading for every lit surface, a port of
  [OpenMW-PBR](https://github.com/wareya/OpenMW-PBR) by wareya, with parallax occlusion mapping.
- Sun shadows that are crisp near what casts them and soften with distance, and shadows from up to 16 lamps and fires.
- Flames that move, and make their light and shadows waver.
- Optional ambient occlusion and clustered lighting.
- Objects that blend into the terrain they stand on.
- Planar, screen-space or hybrid water reflections.

**With either renderer**
- Smoother transitions between animations.

## Trade-offs

- **Narrow testing.** It is developed and played on Linux with a Radeon RX 6700 XT. Other graphics cards and systems
  have had far less testing.
- **Vulkan first.** New graphics features are written for Vulkan only. OpenGL keeps its original sky, rain and lighting.
- **Some shaders overlap.** Don't add a sky or ambient occlusion post-processing shader on top of the built-in ones.
- **Its own look.** The sky, rain and materials are not meant to match the original game's.
- **Things change.** Settings and defaults follow one person's taste. Keep backups of your saves.

## Using it

Turn on the Vulkan renderer in `settings.cfg` (on Linux, `~/.config/openmw/settings.cfg`) and restart:

```ini
[Video]
renderer = vulkan
```

The first start compiles shaders and prepares meshes, so it takes longer. Some options, such as FSR and
physically based materials, are in the in-game settings window. The rest go in `settings.cfg`:
[`files/settings-default.cfg`](files/settings-default.cfg) describes them all, with the sky and rain ones under
`[Shaders]`.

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
- [acidpointer](https://github.com/acidpointer/openmw-enhanced), for OpenMW Enhanced, and
  [sableeyed](https://github.com/sableeyed/openmwocclusion-linux), for the occlusion culling it started from.
- [OwnlyMe](https://github.com/ownlyme/openmw-lua-unleashed), for the LuaJIT Good GC patch
  ([provenance](enhanced/patches/catalog/luajit-good-gc.toml)).
- [wareya](https://github.com/wareya/OpenMW-PBR), for OpenMW-PBR ([details](files/shaders/vulkan/PBR-CREDITS.md)).
- Rafael's Shader Pack, whose VAIO shader the atmosphere, fog, star map and moons are ported from.
- [Poly Haven](https://polyhaven.com) and photographers on Wikimedia Commons, for the clouds
  ([full list](files/data/textures/omw/sky/CREDITS.md)).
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
