Shaders Settings
################

.. omw-setting::
   :title: native pbr
   :type: boolean
   :range: true, false
   :default: true

   Select physically based materials for the Vulkan world renderer. Sun and
   local lights shade eligible objects and terrain per pixel. Existing normal,
   specular and emissive maps contribute where their UV bindings are supported.
   The shading model is the port of wareya's OpenMW-PBR lighting (GPL-3.0; see
   ``files/shaders/vulkan/PBR-CREDITS.md``): every lit surface is shaded per
   pixel, with roughness estimated from the albedo where a material has no maps.
   To disable it, set ``native pbr = false`` under ``[Shaders]`` in
   ``settings.cfg`` and restart OpenMW. The existing automatic object and
   terrain map settings control discovery of loose legacy maps.

   Mod authors can add a version 1 sidecar beside the base texture in the VFS.
   For ``textures/armor.dds``, use ``textures/armor.dds.pbr.yaml``.

   .. code-block:: yaml

      version: 1
      roughness: 0.35
      metalness: 0.65
      properties: textures/armor_orm.dds

   The optional texture uses the base UVs and linear channels. Red is ambient
   occlusion, green is perceptual roughness, and blue is metalness. When
   present, those channels supply the values in place of the scalar defaults.
   Authored roughness, nonzero metalness, and packed properties enable PBR
   reflectance. Legacy specular colors, specular maps, and terrain gloss
   retain their authored weights. Materials with only albedo or normal maps
   receive diffuse lighting. Environment lighting uses weather and cell
   ambient data. Roughness is bounded to reduce distant specular shimmer.
   Vulkan uses the lightweight legacy lighting path for materials with only
   albedo. Mapped and authored PBR materials use linear-light shading.

.. omw-setting::
   :title: light flicker speed
   :type: float
   :range: 0.25 to 8
   :default: 4

   Animation speed of flickering lights (torches, candles, fires) relative to
   the original game. Pulsing magical lights are not affected. Also sets how
   fast open flames move (see light flicker movement).

.. omw-setting::
   :title: light flicker strength
   :type: float
   :range: 0 to 1
   :default: 0.25

   How much flickering lights vary in brightness, relative to the original
   game: 1 is vanilla, 0 is steady. The average brightness stays the same.
   Pulsing magical lights are not affected.

.. omw-setting::
   :title: light flicker movement
   :type: float
   :range: 0 to 4
   :default: 1.0

   Vulkan only. Flickering open flames (flickering lights with the "Fire" flag: fires, braziers,
   torches; not lanterns) near the camera move,
   so their light and shadows waver like a real flame: torches and candles by up to 0.25 world
   units, campfires and large braziers by up to 2. This multiplies both. Vertical movement is
   upward only, so a light doesn't sink into its candle. The movement fades out
   between 512 and 768 units from the camera, so distant lights keep their
   cached shadows. 0 turns it off.

.. omw-setting::
   :title: pbr lighting model
   :type: string
   :range: wareya
   :default: wareya

   Obsolete. The Vulkan renderer's physically based materials (``native pbr``)
   always use the lighting model from wareya's OpenMW-PBR shaders. The earlier
   ``native`` model was removed. The key is still accepted so that old
   configurations load; every value means ``wareya``, and a configuration
   that still asks for ``native`` is reported once in the log.

.. omw-setting::
   :title: pbr parallax occlusion
   :type: boolean
   :range: true, false
   :default: true

   Vulkan only; requires ``native pbr``.
   Materials with a normal-height map (``normal height map pattern``, height
   in the alpha channel) get parallax occlusion mapping and parallax
   self-shadowing from the sun. The effect fades out smoothly with distance.

.. omw-setting::
   :title: gpu skinning
   :type: boolean
   :range: true, false
   :default: true

   Vulkan only. Skin animated meshes (NPCs, creatures, first-person arms) in a
   compute pass once per frame instead of on the CPU. The main view, sun and
   point-light shadow maps and water reflections all draw the same skinned
   vertices. Only bone matrices are uploaded each frame; bind-pose vertices
   and weights are uploaded once per mesh. Culling bounds still come from the
   bone bounding spheres, and ray casts against a skinned mesh skin it on the
   CPU on demand. Meshes the GPU path cannot handle keep CPU skinning. The
   OpenGL renderer ignores this setting. Applies immediately.

.. omw-setting::
   :title: vulkan mesh optimization
   :type: boolean
   :range: true, false
   :default: true

   Vulkan only. When a static model mesh (one loaded from a NIF or other model
   file) is converted for the GPU, reorder it with meshoptimizer: triangles for
   the post-transform vertex cache, then for overdraw (allowing at most 5%
   worse cache efficiency), then vertices for fetch locality. The result is
   deterministic. Meshes with blending enabled keep their authored triangle
   order, since their appearance depends on it; only their vertices are
   reordered. Skinned and morphed meshes, particles, terrain, streamed or
   dynamic geometry and generated meshes (such as merged distant statics) are
   never reordered. Applies to meshes converted after the change; restart to
   apply it to everything.

.. omw-setting::
   :title: vulkan mesh cache
   :type: boolean
   :range: true, false
   :default: true

   Vulkan only. Store converted static model meshes in a disk cache, the
   ``vulkan-meshes`` directory next to ``vulkan-pipelines.bin`` in the user
   cache directory, and load them from there on later runs instead of
   converting and optimising again. Entries are keyed by a hash of the source
   geometry, the conversion parameters (including ``vulkan mesh optimization``)
   and a format version, and carry a checksum; corrupted or outdated entries
   are ignored and deleted. Writes happen on a background thread. Every mesh
   loaded from a model file is cached, so it is optimised only once: large
   meshes get one file each, smaller ones are appended to a single pack file
   (``meshes.ompack``) whose index is read at startup, so loading one costs a
   single read from an already open file. The directory may be deleted at any
   time. Takes effect after a restart.

.. omw-setting::
   :title: vulkan mesh cache size
   :type: int
   :range: 16 to 65536
   :default: 4096

   Size limit of the ``vulkan mesh cache`` in MiB. The pack file of small
   meshes may use up to three quarters of it; once full, further small meshes are stored
   as single files, and a pack found larger than that at startup is started
   anew. When single files exceed the remainder, the least recently used ones
   are deleted until they are 10% below it. Takes effect after a restart.

.. omw-setting::
   :title: vulkan mesh prebuild
   :type: boolean
   :range: true, false
   :default: true

   Vulkan only, requires ``vulkan mesh cache``. During startup loading, after
   the content files are read, convert and cache the static meshes of every
   model the loaded content references (statics, activators, containers,
   doors, lights, items, body parts and so on) that is not cached yet. The
   loading screen shows "Optimizing Meshes" while it runs. A small manifest
   (``prebuild.manifest`` in the cache directory) records which models are
   done; when everything is already cached, as on every run after the first,
   the step only reads that manifest and takes a fraction of a second without
   showing a bar. Changing data directories, archives, content files or
   ``vulkan mesh optimization`` makes it check every model once more. Press
   Escape to skip the rest; skipped meshes are converted when first drawn, as
   without this setting.

.. omw-setting::
   :title: native hemisphere lighting strength
   :type: float
   :range: 0.0 to 1.0
   :default: 0.35

   Vulkan outdoor ambient shading. Upward-facing surfaces receive more sky-colored
   ambient light, while downward-facing surfaces receive less. The two hemispheres
   average to the original authored ambient in each color channel. Existing vertex
   normals and weather sky colors are used; additional textures are unnecessary.
   Direct sunlight, point lights and emissive material contributions are preserved.

   Zero disables the modulation. Interiors, underwater views, inventory previews,
   maps and shadow passes retain their existing lighting. Exterior-like interiors
   use outdoor shading. This is an ambient approximation and does not detect roofs
   or other objects blocking the sky. Water reflections use their actual view
   transform so the lighting remains oriented in world space.

   This setting currently has no effect with the OpenGL renderer and is configured
   through ``settings.cfg``.

.. omw-setting::
   :title: force per pixel lighting
   :type: boolean
   :range: true, false
   :default: false
   :location: :bdg-info:`In Game > Settings > Options > Video > Lights`

   Force the use of per-pixel lighting.
   By default, only bump- and normal-mapped objects use per-pixel lighting.
   Enabling per-pixel lighting results in visual differences to the original engine
   as certain lights in Morrowind rely on vertex lighting to look as intended.
   Note that groundcover shaders and particle effects ignore this setting.

.. omw-setting::
   :title: particle point lighting
   :type: boolean
   :range: true, false
   :default: true
   :location: :bdg-info:`In Game > Settings > Options > Video > Lights`

   Allows particle systems to be lit by point lights. When disabled, particle systems will only be lit by the sun.
   This feature is enabled by default in Morrowind, but disabling it can increase performance in particle dense scenes.

.. omw-setting::
   :title: clamp lighting
   :type: boolean
   :range: true, false
   :default: true

   Cap lighting brightness at (1, 1, 1) to replicate Morrowind's rendering.
   Prevents overly bright or shifted colors but can dull lighting.

.. omw-setting::
   :title: auto use object normal maps
   :type: boolean
   :range: true, false
   :default: false
   :location: :bdg-success:`Launcher > Settings > Visuals > Shaders`

   Automatically detect and use object normal maps named with pattern defined by :ref:`normal map pattern`.
   Otherwise normal maps must be explicitly listed in mesh files.

.. omw-setting::
   :title: auto use object specular maps
   :type: boolean
   :range: true, false
   :default: false
   :location: :bdg-success:`Launcher > Settings > Visuals > Shaders`

   Automatically detect and use object specular maps named with pattern defined by :ref:`specular map pattern`.
   Only supported in `.osg` files.

.. omw-setting::
   :title: auto use terrain normal maps
   :type: boolean
   :range: true, false
   :default: false
   :location: :bdg-success:`Launcher > Settings > Visuals > Shaders`

   Same as :ref:`auto use object normal maps`, but applies to terrain.

.. omw-setting::
   :title: auto use terrain specular maps
   :type: boolean
   :range: true, false
   :default: false
   :location: :bdg-success:`Launcher > Settings > Visuals > Shaders`

   Use terrain specular maps if matching :ref:`terrain specular map pattern` texture exists.
   Texture RGB is layer color, alpha is specular multiplier.

.. omw-setting::
   :title: normal map pattern
   :type: string
   :default: _n

   Filename pattern used to detect normal maps automatically.

.. omw-setting::
   :title: normal height map pattern
   :type: string
   :default: _nh

   Alternative pattern for normal maps containing height in alpha channel for parallax effects.

.. omw-setting::
   :title: specular map pattern
   :type: string
   :default: _spec

   Filename pattern to detect object specular maps.

.. omw-setting::
   :title: terrain specular map pattern
   :type: string
   :default: _diffusespec

   Filename pattern to detect terrain specular maps.

.. omw-setting::
   :title: apply lighting to environment maps
   :type: boolean
   :range: true, false
   :default: false
   :location: :bdg-success:`Launcher > Settings > Visuals > Shaders`

   Enable lighting effects on environment map reflections to prevent glowing in dark areas.

.. omw-setting::
   :title: clustered lighting
   :type: boolean
   :range: true, false
   :default: false
   :location: :bdg-info:`In Game > Settings > Options > Video > Lights` :bdg-success:`Launcher > Settings > Visuals > Lighting`

    Divides the screen into regions to assign lights, removing per-object light limits.

    Classic falloff and max light options do not apply in this mode.

    Enables point light specular highlights on the water plane when the water shader is enabled.

   .. note::

      It is highly recommended to use this with per-pixel lighting enabled as vertex lighting can cause light pop at screen edges.

.. omw-setting::
   :title: vulkan ambient occlusion
   :type: string
   :range: off, native
   :default: native

   Vulkan renderer only. ``native`` computes ambient occlusion at half
   resolution and applies it in the surface shaders, to ambient and indirect
   light only: direct sunlight and lamp light are not darkened. Each frame
   first draws the depth of its solid surfaces, traces the occlusion from it
   and then shades the scene with it, so the occlusion belongs to the frame it
   is shown in: it does not trail behind the camera or appear late on newly
   revealed surfaces. Alpha-tested surfaces (foliage, fences), groundcover and
   transparent surfaces cast no occlusion and take none. It costs far less than screen-space
   ambient occlusion post-processing shaders, which it is meant to replace:
   remove those (HBAO and similar) from the post-processing chain when
   enabling it, or surfaces are darkened twice.

.. omw-setting::
   :title: vulkan wet surfaces
   :type: boolean
   :range: true, false
   :default: true

   Vulkan renderer with ``native pbr``. Rain soaks outdoor surfaces: they
   darken and turn glossy, puddles gather on level ground and ripple under the
   drops, and everything dries again once the rain has passed. Surfaces that a
   roof or an overhang shelters stay dry. Enabling it takes a restart.
   Remove wetness post-processing shaders (wetworld and similar) from the
   chain, or surfaces are wetted twice.

.. omw-setting::
   :title: vulkan rain
   :type: boolean
   :range: true, false
   :default: true

   Vulkan renderer. Draws the rain in the renderer instead of the vanilla
   particles: streaks lit by the sky and nearby lights, splashes where they
   land, and sheets of rain in the distance. No rain falls under roofs. Snow,
   ash and blight storms keep their own particles.

.. omw-setting::
   :title: vulkan rain lens drops
   :type: boolean
   :range: true, false
   :default: true

   Vulkan renderer: drops gather and run on the camera lens after a splash
   close by, when the viewer comes up from under water and, with
   ``vulkan rain``, while the viewer stands in the rain. Going under water
   washes them off.

.. omw-setting::
   :title: vulkan physical sky
   :type: boolean
   :range: true, false
   :default: true

   Vulkan renderer only. Outdoors, the sky is a physically based atmosphere,
   ported from VAIO in Rafael's Shader Pack, instead of the vanilla sky
   dome: its colour is scattered for the sun's position and the weather each
   frame, with its own sun disc, star map and moons (Masser and Secunda).
   Distance fog takes the colour of the sky behind it, so the horizon has no
   seam. Vanilla clouds are kept. Takes effect on the next frame. Do not also
   run VAIO's sky in the post-processing chain.

.. omw-setting::
   :title: vulkan water clarity
   :type: float32
   :range: 0 to 1
   :default: 1.0

   Vulkan renderer only. At 0, water dims everything below it alike. At 1, it
   takes out red light first, so that shallows show their bed and turn blue-green
   with depth. Takes effect on the next frame.

.. omw-setting::
   :title: vulkan caustics
   :type: float32
   :range: 0 to 1.5
   :default: 1.0

   Vulkan renderer only. How bright the moving lines of light are that waves cast
   on the bed and on everything else under water. They are part of the sunlight,
   so they follow the sun and keep out of shadows. Zero turns them off. Takes
   effect on the next frame.

.. omw-setting::
   :title: vulkan mist
   :type: float32
   :range: 0 to 2
   :default: 1.0

   Vulkan renderer with native PBR only. How much mist drifts through valleys
   and over water in the distance, and how much cloud gathers around mountains
   that stand well above the land around them. There is more of it early and late
   in the day, in fog and in rain, and none in ash and blight storms. Zero turns
   it off. Takes effect on the next frame.

.. omw-setting::
   :title: vulkan interior mist
   :type: float32
   :range: 0 to 2
   :default: 1.0

   Vulkan renderer with native PBR only. How much mist lies on the floors of
   caves, tombs, sewers and ruins, lit by the lamps around it. Homes, shops and
   other lived-in places have none; which is which is told from the pieces a
   place is built of. Zero turns it off. Takes effect on the next frame.

.. omw-setting::
   :title: vulkan water waves
   :type: float32
   :range: 0 to 1
   :default: 1.0

   Vulkan renderer with native PBR only. Rolling waves, ripples, lapping shores and
   regional water colours, after Rafael's Shader Pack. Zero is OpenMW's own water.

.. omw-setting::
   :title: vulkan water ripples
   :type: boolean
   :range: true, false
   :default: true

   Vulkan renderer only. Ripples spread from whoever moves in the water, by the same
   simulation as OpenGL's, and whoever and whatever breaks the surface throws up drops:
   wading, swimming, jumping in and projectiles. False draws the original game's flat ripples instead.

.. omw-setting::
   :title: vulkan water foam
   :type: float32
   :range: 0 to 1
   :default: 1.0

   Vulkan renderer only. Foam on steep waves and along shores. Needs the waves.

.. omw-setting::
   :title: vulkan underwater blur
   :type: float32
   :range: 0 to 1
   :default: 0.7

   Vulkan renderer only. Blurs the view under water, more with distance.

.. omw-setting::
   :title: vulkan underwater distortion
   :type: float32
   :range: 0 to 1
   :default: 0.7

   Vulkan only. The view sways in slow waves under water, as in the first Quake; 1 is as strong as
   there, 0 turns it off.

.. omw-setting::
   :title: vulkan motion blur
   :type: float32
   :range: 0 to 3
   :default: 1.0

   Vulkan renderer only. Blurs the view as the camera turns; 0 turns it off. It takes the place of
   the shader of the mod "Motion Blur (Dynamic)", which is then skipped.

.. omw-setting::
   :title: vulkan motion blur movement
   :type: float32
   :range: 0 to 1
   :default: 0.1

   Vulkan renderer only. How much moving about adds to the motion blur.

.. omw-setting::
   :title: vulkan light glow
   :type: float32
   :range: 0 to 2
   :default: 0.35

   Vulkan renderer with native PBR and clustered lighting only. Glow of the air around
   lamps, drawn in the scene. It and the lens flare replace the glowflare
   post-processing shader, which is skipped even at zero, except outdoors without the
   physical sky.

.. omw-setting::
   :title: vulkan bloom
   :type: float32
   :range: 0 to 2
   :default: 1.0

   Vulkan renderer only. Light spilling over around what emits it: surfaces with a glow
   map, and particles whose texture's file name tells that they are fire, sparks,
   lightning, a glow or a flare, spells and enchantments. Never the sky, water, smoke or lit surfaces.

.. omw-setting::
   :title: vulkan light rays
   :type: boolean
   :range: true, false
   :default: true

   Vulkan renderer only. In fog, rain and snow, under an overcast sky and on cloudy mornings, shafts
   of sunlight and of shade reach through the air between trees, walls and arches. Needs sun
   shadows and the physical sky.

.. omw-setting::
   :title: vulkan ash plume
   :type: boolean
   :range: true, false
   :default: true

   Vulkan renderer only. A tall column of ash rises from the crater of Red Mountain, at the
   place of the game's own ``blight cloud``, and can be seen from as far as the mountain. It is
   gone once that object is disabled, as at the end of the main quest.

.. omw-setting::
   :title: vulkan flames
   :type: boolean
   :range: true, false
   :default: true

   Vulkan renderer only. Particles whose texture is one of fire are drawn as moving
   flames by a shader, which takes their colour from that texture.

.. omw-setting::
   :title: vulkan smoke
   :type: boolean
   :range: true, false
   :default: true

   Vulkan renderer only. Particles whose texture is one of smoke or steam are drawn as
   curling wisps by a shader, lit by the sun and nearby lamps.

.. omw-setting::
   :title: vulkan magic
   :type: boolean
   :range: true, false
   :default: true

   Vulkan renderer only. The game's own spell effects are drawn anew by shaders, each in
   the manner of its school. They light up what is around them, and up to two at once cast
   shadows if point light shadows are on. Effects from mods keep their models, but
   particles whose texture (``vfx_``) is one of flares, fire, frost, vapour, lightning or
   energy are drawn as moving light in the colours of that texture.

   Enchanted items show their first effect in their own surface, such as hot cracks for
   fire or rime for frost. Without ``native pbr`` a faint pattern is laid over them instead.

.. omw-setting::
   :title: vulkan cloth
   :type: boolean
   :range: true, false
   :default: true

   Vulkan renderer only. Flags and banners whose models swing on a few bones move as cloth:
   they follow the wind of the weather and its gusts, and rest against walls and posts. This
   goes for flags of mods built the same way, if ``flag`` or ``banner`` is in the name of the
   model. Banners that do not move in the game, such as tapestries, stay as they are.

.. omw-setting::
   :title: vulkan swing
   :type: boolean
   :range: true, false
   :default: true

   Vulkan renderer only, with ``gpu skinning``. Long hair, robes, skirts and wide sleeves of the player and of
   people within about 15 metres lag behind and swing as they move. What hangs free is worked out from the shape
   of the model: hair that is a body part on the head, and skinned clothes with ``robe``, ``skirt``, ``dress``,
   ``gown`` or ``cloak`` in the name of the model. Beast races keep their horns and ears still.

.. omw-setting::
   :title: vulkan light glow shadows
   :type: boolean
   :range: true, false
   :default: true

   Lamps that cast shadows cast them through their glow as well.

.. omw-setting::
   :title: vulkan lens flare
   :type: float32
   :range: 0 to 2
   :default: 0.6

   Vulkan renderer with the physical sky only. Reflections of the sun in the lens.

.. omw-setting::
   :title: vulkan sun glare
   :type: float32
   :range: 0 to 2
   :default: 1.0

   Vulkan renderer with the physical sky only. Dazzle around the sun when looking
   straight at it, after the original game's.

.. omw-setting::
   :title: vulkan distant land shade
   :type: boolean
   :range: true, false
   :default: true

   Vulkan renderer with native PBR only. Hills and rocks beyond
   ``maximum shadow map distance`` still throw shadows, and hollows between
   them are darker. Both are read from maps of the world seen from above, which
   are updated a little each frame as the sun moves. Takes effect on the next
   frame.

.. omw-setting::
   :title: vulkan ambient occlusion radius
   :type: float32
   :range: 8 to 512
   :default: 96

   Sampling radius of native ambient occlusion in world units (about 70 to a
   metre).

.. omw-setting::
   :title: vulkan ambient occlusion intensity
   :type: float32
   :range: 0 to 4
   :default: 1.0

   Strength of native ambient occlusion: 1 uses the computed occlusion, lower
   values fade it out, higher values deepen it.

.. omw-setting::
   :title: vulkan clustered lighting
   :type: boolean
   :range: true, false
   :default: true

   Vulkan renderer only. Shades the main view's point lights the way
   ``clustered lighting`` does for OpenGL: every visible point light is
   uploaded once per frame, a compute pass bins the lights into a
   16 x 8 x 24 view-frustum grid (screen tiles times logarithmic depth slices
   up to ``maximum light distance``), and each pixel or vertex shades from its
   cluster's list, up to 512 lights per cluster. The per-object light limit
   (``max lights``) no longer applies to the main view, and the CPU no longer
   builds per-object light lists for it.

   Point lights are bounded by their radius in this mode, so ``classic falloff``
   does not apply to the main view. Lights carried by an actor also light that
   actor. Water reflections, the character preview and other offscreen views
   keep per-object light lists.

   It is separate from ``clustered lighting``, which configures the OpenGL
   renderer and requires OpenGL 4.3. It can be toggled while the game runs.

.. omw-setting::
   :title: light radius multiplier
   :type: float32
   :range: 1.0-100.0
   :default: 1.75
   :location: :bdg-info:`In Game > Settings > Options > Video > Lights`

   Multiplier for point light radius. Larger values will increase the range of lights.

.. omw-setting::
   :title: classic falloff
   :type: boolean
   :range: true, false
   :default: false
   :location: :bdg-info:`In Game > Settings > Options > Video > Lights`

   Use traditional point light attenuation without early fade out.
   Reduces lighting seams but may darken the scene.

   .. note::

      This setting is only applicable when clustered lighting is disabled

.. omw-setting::
   :title: match sunlight to sun
   :type: boolean
   :range: true, false
   :default: false
   :location: :bdg-info:`In Game > Settings > Options > Video > Lights`

   Aligns the sun light source direction with the visible sun position for realism.

.. omw-setting::
   :title: maximum light distance
   :type: float32
   :range: full float range
   :default: 8192
   :location: :bdg-info:`In Game > Settings > Options > Video > Lights`

   Maximum distance at which lights illuminate objects.
   Set to ≤ 0 to disable fading for lights.

.. omw-setting::
   :title: light fade start
   :type: float32
   :range: 0.0-1.0
   :default: 0.85
   :location: :bdg-info:`In Game > Settings > Options > Video > Lights`

   Fraction of max distance where light fading begins.

.. omw-setting::
   :title: max lights
   :type: int
   :range: 2-64
   :default: 16
   :location: :bdg-info:`In Game > Settings > Options > Video > Lights`

   Maximum lights affecting each object.

   .. note::

      This setting is only applicable when clustered lighting is disabled

.. omw-setting::
   :title: minimum interior brightness
   :type: float32
   :range: 0.0-1.0
   :default: 0.08
   :location: :bdg-info:`In Game > Settings > Options > Video > Lights`

   Minimum ambient brightness inside interiors.
   Should be small to avoid unwanted visual changes.

.. omw-setting::
   :title: maximum interior brightness
   :type: float32
   :range: 0.0-1.0
   :default: 1.0
   :location: :bdg-info:`In Game > Settings > Options > Video > Lights`

   Maximum ambient brightness (luminance) inside interiors. Cells whose
   ambient light is brighter have it scaled down to this level, keeping its
   hue, so brightly lit interiors look less washed out. 1 leaves every cell
   as authored. Applies with classic falloff too.

.. omw-setting::
   :title: antialias alpha test
   :type: boolean
   :range: true, false
   :default: false
   :location: :bdg-success:`Launcher > Settings > Visuals > Shaders`

   Converts alpha testing to alpha-to-coverage for smoother edges with MSAA enabled.

.. omw-setting::
   :title: adjust coverage for alpha test
   :type: boolean
   :range: true, false
   :default: true
   :location: :bdg-success:`Launcher > Settings > Visuals > Shaders`

   Mitigates shrinking artifacts on alpha-tested textures without coverage-preserving mipmaps.

.. omw-setting::
   :title: soft particles
   :type: boolean
   :range: true, false
   :default: false
   :location: :bdg-success:`Launcher > Settings > Visuals > Shaders`

   Enables soft particles effect for smoother particle intersections.
   Supported by both the OpenGL and Vulkan renderers.

.. omw-setting::
   :title: weather particle occlusion
   :type: boolean
   :range: true, false
   :default: false
   :location: :bdg-success:`Launcher > Settings > Visuals > Shaders`

   Prevents rain and snow clipping through ceilings by using an extra render pass.

   .. warning::

      Experimental and may cause visual oddities.
