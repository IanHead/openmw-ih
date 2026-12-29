# openmw-ih

A personal fork of [OpenMW](https://openmw.org), the open-source engine for *The Elder Scrolls III: Morrowind*, focused
on Vulkan rendering performance. It makes trade-offs to get there, so it probably won't suit everyone. If you want
something stable and widely tested, use [OpenMW](https://openmw.org) itself.

It builds on [OpenMW Enhanced](https://github.com/acidpointer/openmw-enhanced) by acidpointer, who wrote the original
Vulkan renderer, the occlusion culling and the packaging. This fork takes the Vulkan renderer further and
uses it by default. The game falls back to OpenGL where Vulkan isn't available.

> This project is unofficial. Please report problems with this fork here, not to the OpenMW team.
> You need your own copy of Morrowind to play.

![Sunset over Balmora, with rays of sun between the clouds](enhanced/docs/images/sky-sunset.jpg)

Contents: [How it differs from OpenMW](#how-it-differs-from-openmw) · [Trade-offs](#trade-offs) ·
[Using it](#using-it) · [Building on Linux](#building-on-linux) · [Credits](#credits) · [Licence](#licence)

## How it differs from OpenMW

The base is OpenMW 0.53 development code, merged up to
[`b8285cc95d`](https://gitlab.com/OpenMW/openmw/-/commit/b8285cc95d) (8 November 2026), with the fixes from the 0.52.0 release on top.

**What stays the same.** Saves and content files use the same formats as that version of OpenMW, and there are no
additions to the Lua API. Game rules are not meant to change. OpenGL is still there for anything Vulkan gets wrong.

| Area | From OpenMW Enhanced | Added in this fork |
|---|---|---|
| Vulkan | First renderer, basic PBR, height fog, parallel mesh and texture preparation | Most of what follows |
| Processor work | Occlusion culling | GPU-depth occlusion, threaded frame preparation, shadow caster culling, animation on several cores |
| Picture | | wareya's PBR, soft and point-light shadows, water, sky, rain, fire, spells, bloom, terrain blending, FSR |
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

Frames per second at noon / dusk / night in two of Tamriel Rebuilt's cities, compared with stock OpenMW 0.51:

| View | Stock OpenMW (OpenGL) | This fork, extra effects off | This fork, everything on |
|---|---|---|---|
| Old Ebonheart, street | 33 / 23 / 25 | 86 / 58 / 94 | 82 / 55 / 87 |
| Old Ebonheart, docks | 34 / 27 / 25 | 80 / 54 / 92 | 76 / 52 / 86 |
| Old Ebonheart, from above | 58 / 47 / 38 | 75 / 69 / 85 | 63 / 59 / 66 |
| Narsis, street | 34 / 32 / 28 | 87 / 73 / 85 | 84 / 66 / 80 |
| Narsis, Council Quarter | 29 / 17 / 20 | 63 / 40 / 56 | 59 / 37 / 54 |
| Narsis, from above | 44 / 43 / 39 | 74 / 74 / 85 | 62 / 61 / 66 |

At street level that is about 2 to 3.5 times stock's frame rate with every effect on. From above, where the graphics card
has more to do, it is 1.1 to 1.7 times. This fork's OpenGL renderer gained from the processor work too: 1.4 to 2.6 times
stock. From above it is still faster than Vulkan with every effect on.

Measured on 23 December 2026 with a Ryzen 5 1600 and a Radeon RX 6700 XT at 3440x1440, without upscaling: a new game in
clear weather, the same mods and viewpoints, sun shadows and distant land on, averaged over two runs. Most figures
repeated within a few per cent, the worst within 19%. "Extra effects off" comes close to stock's picture but doesn't match it exactly. Stock also draws shadows from
the moons, which this fork left out at the time, so the night figures flatter it. Soft night shadows have been added
since; switch off *Soft Night Shadows* to compare.

Where the speed comes from:

- **Threads.** One thread simulates the world and finds what is visible while another prepares and submits the frame
  before it. Characters' skeletons move on several cores, if the processor has them to spare.
- **Fewer, cheaper draws.** Textures sit in one large array, so compatible objects can be drawn in one call. Characters
  are animated on the graphics card, once for all views.
- **Less that can't be seen.** Objects are tested against the previous frame's depth, and shadows that can't reach
  anything visible are skipped. Shadows were about 90% of all draws in a Balmora street.
- **Less work far away.** Distant characters move and run their scripts less often, far shadows are drawn every second
  frame, and effects out of view stand still. Characters who are fighting always run their scripts in full.
- **Work kept on disk.** Models are optimised once and saved, and shaders compile at the start instead of during play.
- **FSR 3.1** upscaling and frame generation, both optional and off by default.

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

- **Physically based shading** for every lit surface, ported from [wareya](https://github.com/wareya)'s
  [OpenMW-PBR](https://github.com/wareya/OpenMW-PBR), with parallax mapping. It estimates how rough a surface is, so it
  works with ordinary textures too.
- **Sun shadows** that are crisp near what casts them, soften with distance and fade under cloud. At night they are
  fainter and very soft.
- **Shadows from lamps and fires**, up to 16 at once and 8 by default. They are redrawn only when something moves.
- **Glow and lens flare** in the scene itself, so leaves and cloth cover them properly.
- **Terrain blending** fades rocks and buildings into the ground.
- **Ambient occlusion** for about 0.4 ms outdoors.
- **Darker interiors** from a slider, *Maximum Interior Brightness* under Video > Lights. It lowers the background light
  of bright rooms and keeps its colour, with either renderer. If all you want is darker interiors, that is enough, with
  no plugin to generate again when your mods change. To change the lamps themselves, such as their colour or reach, use
  [S3LightFixes](https://github.com/DreamWeave-MP/S3LightFixes).

### Fire and magic

![A campfire, off and on](enhanced/docs/images/fires.gif)

![Chimney smoke, off and on](enhanced/docs/images/smoke.gif)

![Spells, off and on](enhanced/docs/images/spells.gif)

![Enchanted items, off and on](enhanced/docs/images/enchantments.gif)

![Daedric censers, off and on](enhanced/docs/images/censer.gif)

Shaders draw these in place of the original pictures and models. Mods that replace fire, smoke or spell effects may
not show; switch the matching option off to see them.

- **Flames** burn upright, even on a torch you run with, and throw embers.
- **Smoke** has depth from every side, takes the colour of the fire below it, and leans with the wind outdoors. Candles
  give off thin wisps.
- **Daedric censers** pour out glowing vapour.
- **Spells** are new designs with volume: volcanic fire, branching lightning, murky poison. They light their
  surroundings and cast shadows.
- **Enchantments** are worked into the item's own surface, such as glowing cracks for fire, instead of a sheen over it.
- **Bloom** comes only from things that give off light, so bright skies and white walls stay sharp.

Each has its own setting: *Bloom*, *Improved Flames*, *Improved Smoke and Steam* and *Improved Spell Effects*, which
also covers enchantments and censers.

### Sky and weather

![Sky, off and on](enhanced/docs/images/sky.gif)

![Ash cloud over Red Mountain, off and on](enhanced/docs/images/ash-cloud.gif)

![Shafts of light and shade in fog, off and on](enhanced/docs/images/fog-shafts.gif)

![Rain and wet ground, off and on](enhanced/docs/images/rain.gif)

![Flags in the wind, off and on](enhanced/docs/images/flags.gif)

The atmosphere, fog, stars and moons are ported from VAIO, in [Rafael's Shader Pack](https://www.nexusmods.com/morrowind/mods/53667). Its atmosphere model
is by Fernando García Liñán. The clouds are cut from photographs by [Poly Haven](https://polyhaven.com) and Wikimedia
Commons contributors ([all of them](files/data/textures/omw/sky/CREDITS.md)).

The wet ground is based on [Wetness Effects](https://www.nexusmods.com/skyrimspecialedition/mods/112739)
from Skyrim's Community Shaders, by riverwood, doodlez and profjack.

- **One sky** colours the fog, the water and the light on the ground.
- **Clouds** come from photographs, lit by the game's own sun and moons. They form and waste away as the weather changes.
- **Sun rays** break through the gaps between clouds. In fog, rain and snow, trees and walls cast shafts of light and shade.
- **An ash cloud** rises from Red Mountain and drifts away on the wind, visible across the island and glowing at night.
- **Rain** stops at roofs. Surfaces outdoors darken, gather puddles and dry out again.
- **Mist** drifts through valleys and over water, and clouds gather around mountains.
- **Flags and banners** move as cloth does: they hang in calm air, flutter in a breeze and stream in a storm.

![Mist indoors, off and on](enhanced/docs/images/indoor-mist.gif)

**Mist indoors** lies on the floors of caves, tombs, sewers and ruins, lit by nearby lamps. Those places are recognised by
the pieces they are built from, so it works in mods too, though it can guess wrong.

### Distant land

![Distant land, off and on](enhanced/docs/images/distant-land.gif)

Hills beyond the reach of the shadow maps get shade and shadows from a map of the world drawn from above, and relief from
a simulated eroded landscape. The relief is believable rather than true to the land's real shape.

### Water

![Water, off and on](enhanced/docs/images/water.gif)

The waves, foam and water colours are ported from [Rafael's Shader Pack](https://www.nexusmods.com/morrowind/mods/53667). The idea
for the caustics came from there too. The ripples follow OpenMW's own simulation.

- **Waves and foam**: rolling waves, lapping shores, and water coloured by region.
- **Clear shallows** that turn blue-green with depth, with caustics on the bed and on swimmers.
- **Ripples, wakes and splashes** from whoever wades, swims or falls in.
- **Water on the lens** when you come up for air, and a blurred, swaying view under the surface.
- **Reflections** combine what is on screen with a cheaper second drawing of the scene.

### Spoken dialogue

The text in the dialogue window can be read aloud, by voices made on your own computer while you play. It is **off by
default**: turn on *Spoken Dialogue* under Audio. It works with either renderer and without a connection, only speaks
English, and needs a processor with AVX2. **All of this speech is machine made.** None of the voices belongs to an actor
of the game.

- One voice for each race and sex, and others for gods, daedra and some characters. Races and main characters that mods
  add are found by themselves.
- The *Voices* window says who speaks with which voice, and changes its pitch, formants and vocal fry.
- The *Pronunciation* window holds the names the voices would get wrong. Change them or add your own.
- With *Emotional Speech*, a line sounds friendly, angry, sad or afraid, by its words and by how much the speaker likes
  you. It is a simple guess.
  *Speech Expressiveness* sets how strongly it is heard. A voice can also have recordings of its own for each mood.
- *Also Recorded Lines* uses the made voices for lines that have a recording too. Otherwise recordings are left alone.
- *Add Recording* makes a voice from 10 to 30 seconds of somebody speaking, on your own computer. It needs one more file,
  which you get from Kyutai after accepting their terms; the window says how. Only use the voice of somebody who has
  agreed to it.

### Feel

These work with either renderer, apart from motion blur. All but the travelling can be switched off in the settings.

- Steps and ledges are eased instead of snapping the camera. Collision and positions are unchanged.
- The view bobs with your steps in first person, and the player takes a moment to get up to speed, stop and turn.
- A light motion blur as the view turns (Vulkan only).
- Rooms echo by their size and by what their walls are made of.
- People work up from a walk to a run, with a mix of both animations in between. Changing pace carries on in step.
- Long hair, robes, skirts and wide sleeves swing as people nearby move (Vulkan only).
- Animations blend into each other, and weapon wind-ups glide to their stop. Attack timing and strength are unchanged.
- Outdoors, the next cells are prepared before you reach them, and people arrive over several frames, so walking and
  riding stutter much less.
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
- **Saves don't go back.** Stock OpenMW 0.51 can't open them, because the 0.53 development code uses a newer format.
- **Behind OpenMW.** Upstream changes arrive only when they are merged by hand.
- **Things change.** Settings and defaults follow one person's taste. Keep backups of your saves.

## Using it

Downloads are on the [releases page](https://github.com/IanHead/openmw-ih/releases):

- **Linux:** an AppImage, for systems with glibc 2.43 or newer (`ldd --version` shows yours). Make it executable and run it.
- **Windows 10 or 11, 64-bit:** a zip to unpack anywhere, then run `openmw-launcher.exe`. It needs Microsoft's
  [Visual C++ runtime](https://aka.ms/vs/17/release/vc_redist.x64.exe). It was built on Linux and **has never been run on
  Windows**, so please report how it goes.

The Vulkan renderer and its features are on by default. To use OpenGL instead, pick it as the renderer in the launcher's
display settings, or put this in `settings.cfg` (on Linux, `~/.config/openmw/settings.cfg`) and restart:

```ini
[Video]
renderer = opengl
```

The sun's shadows are still off by default, as in OpenMW; turn them on under Video > Shadows in the settings window.
The shafts of light in fog and the soft night shadows need them too.

The first start compiles shaders and prepares meshes, so it takes longer. Most options are in
the in-game settings window under Video, with sky, weather and light on the Effects tab.
[`files/settings-default.cfg`](files/settings-default.cfg) describes them all.

## Building on Linux

```sh
./enhanced/scripts/build-host-deps.sh       # once: OpenSceneGraph, Bullet, Recast, linuxdeploy
./enhanced/scripts/build-appimage-host.sh   # .build/native/dist/OpenMW-Enhanced-x86_64.AppImage
```

The spoken dialogue also needs [Rust](https://rustup.rs) and downloads about 100 MB while building. Without Rust it is left
out, as with `-DOPENMW_SPEECH=OFF`.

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
  puddles are based on. The grass lighting follows ideas from its Grass Lighting, without its code.
- The mods in the pictures: [Beautiful Cities of Morrowind](https://www.nexusmods.com/morrowind/mods/49231) by RandomPal
  and the Morrowind Modding Community, [Vurt's Morrowind Visual
  Resurgence](https://www.nexusmods.com/morrowind/mods/56037) with
  [LiamMello's PBR maps](https://www.nexusmods.com/morrowind/mods/57592),
  [West Gash trees](https://www.nexusmods.com/morrowind/mods/44173) by Melchior Dahrk, and
  [grass](https://www.nexusmods.com/morrowind/mods/46377) by Aesthesia. None of them come with this fork.
- Jorge Jimenez, whose published work on Call of Duty's post-processing the bloom follows.
- [Kyutai](https://github.com/kyutai-labs/pocket-tts), for Pocket TTS, the model behind the spoken dialogue, and for its
  collection of voices: speakers of the VCTK corpus, people who gave theirs to the Unmute project, and LibriVox readers.
  The Dark Elf men speak with IanHead's voice. [Dwemer Dynamics](https://github.com/Dwemer-Dynamics/LORKHAN), for part of
  the pronunciations and the voice effects of LORKHAN ([full list](extern/speech/CREDITS.md)).
- AMD, for [FidelityFX](extern/fidelityfx/PATCHES.md), and Arseny Kapoulkine, for meshoptimizer.

Much of this fork's code was written with Claude, an AI assistant.

## Licence

GPLv3, like OpenMW; see [LICENSE](LICENSE). Some files carry their own compatible licences:

- `extern/speech/`: MIT, apart from the lists; its model and voices are CC BY 4.0 and CC0
  ([credits](extern/speech/CREDITS.md)).
- `extern/fidelityfx/` and `extern/meshoptimizer/`: MIT.
- `files/data/textures/omw/sky/cloud_sprites.png`: CC BY-SA 4.0
  ([credits](files/data/textures/omw/sky/CREDITS.md)).
- Fonts: [DejaVu](files/data/fonts/DejaVuFontLicense.txt),
  [Demonic Letters](files/data/fonts/DemonicLettersFontLicense.txt) and
  [Mystic Cards](files/data/fonts/MysticCardsFontLicense.txt).
