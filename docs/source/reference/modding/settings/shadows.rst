Shadows Settings
################

.. omw-setting::
   :title: enable shadows
   :type: boolean
   :range: true, false
   :default: false
   :location: :bdg-info:`In Game > Settings > Options > Video > Shadows`

   Enable or disable shadow rendering using shadow mapping.
   More realistic but may reduce performance.

.. omw-setting::
   :title: number of shadow maps
   :type: int
   :range: 1 to 8
   :default: 3

   Number of shadow maps used.
   More maps improve shadow quality but may reduce performance or cause texture conflicts.

.. omw-setting::
   :title: maximum shadow map distance
   :type: float32
   :range: full 32-bit float range
   :default: 8192
   :location: :bdg-info:`In Game > Settings > Options > Video > Shadows`

   Maximum distance shadows cover from the camera.
   Set ≤ 0 to disable distance limit.

.. omw-setting::
   :title: shadow fade start
   :type: float32
   :range: [0, 1]
   :default: 0.9

   Fraction of maximum shadow distance at which shadows start fading.
   No effect if distance limit disabled.

.. omw-setting::
   :title: enable debug hud
   :type: boolean
   :range: true, false
   :default: false

   Show debug HUD visualizing shadow map contents.
   Recommended for developers or advanced users.

.. omw-setting::
   :title: enable debug overlay
   :type: boolean
   :range: true, false
   :default: false

   Show debug overlay showing shadow map coverage areas.
   Recommended for advanced debugging.

.. omw-setting::
   :title: compute scene bounds
   :type: string
   :range: primitives | bounds | none
   :default: bounds
   :location: :bdg-info:`In Game > Settings > Options > Video > Shadows`

   Method to compute shadow map coverage:
   - `primitives`: better shadows, higher CPU cost
   - `bounds`: better performance, lower quality
   - `none`: disables computation

.. omw-setting::
   :title: shadow map resolution
   :type: int
   :range: dependent on GPU/driver
   :default: 1024
   :location: :bdg-info:`In Game > Settings > Options > Video > Shadows`

   Size of shadow maps.
   Higher values improve quality but increase GPU load.
   Powers of two may perform better on some hardware.

.. omw-setting::
   :title: actor shadows
   :type: boolean
   :range: true, false
   :default: false
   :location: :bdg-info:`In Game > Settings > Options > Video > Shadows`

   Enable shadows cast by NPCs and creatures.
   May reduce performance.

.. omw-setting::
   :title: player shadows
   :type: boolean
   :range: true, false
   :default: false
   :location: :bdg-info:`In Game > Settings > Options > Video > Shadows`

   Enable shadows cast by the player character.
   May reduce performance.

.. omw-setting::
   :title: terrain shadows
   :type: boolean
   :range: true, false
   :default: false
   :location: :bdg-info:`In Game > Settings > Options > Video > Shadows`

   Enable shadows cast by terrain.
   May reduce performance.

.. omw-setting::
   :title: object shadows
   :type: boolean
   :range: true, false
   :default: false
   :location: :bdg-info:`In Game > Settings > Options > Video > Shadows`

   Enable shadows cast by static objects.
   May reduce performance.

.. omw-setting::
   :title: enable indoor shadows
   :type: boolean
   :range: true, false
   :default: false
   :location: :bdg-info:`In Game > Settings > Options > Video > Shadows`

   Enable shadows indoors.
   Only actors cast shadows indoors without full ceiling shadows.
   Can cause shadows appearing through objects.

.. omw-setting::
   :title: polygon offset factor
   :type: float32
   :range: full 32-bit float range, sensibly >1.0
   :default: 1.1

   Polygon offset factor for shadow map rendering.
   Reduces shadow flicker but may increase Peter Panning.

.. omw-setting::
   :title: polygon offset units
   :type: float32
   :range: full 32-bit float range, sensibly 1 to 10
   :default: 4.0

   Polygon offset units for shadow map rendering.
   Works with offset factor to reduce artifacts.

.. omw-setting::
   :title: normal offset distance
   :type: float32
   :range: full 32-bit float range, sensibly 0 to 2
   :default: 1.0

   Distance along surface normal to project shadow coordinates.
   Reduces flicker with less Peter Panning than polygon offset.

.. omw-setting::
   :title: use front face culling
   :type: boolean
   :range: true, false
   :default: false

   Exclude front faces from shadow maps for performance.
   May increase Peter Panning artifacts.

.. omw-setting::
   :title: split point uniform logarithmic ratio
   :type: float32
   :range: [0, 1]
   :default: 0.5

   Controls balance between logarithmic and uniform split points for shadow splits.
   Adjust when using large view distances or distant terrain.

.. omw-setting::
   :title: split point bias
   :type: float32
   :range: full C++ float range
   :default: 0.0

   Bias parameter used in shadow split computation.
   Non-zero values can cause unusual behavior.

.. omw-setting::
   :title: minimum lispsm near far ratio
   :type: float32
   :range: > 0
   :default: 0.25

   Minimum near/far ratio for Light Space Perspective Shadow Map.
   Controls distribution of shadow detail near and far from the camera.

.. omw-setting::
   :title: shadow caster extrusion limit
   :type: float
   :range: 0 or greater
   :default: 8192

   Caps how far towards the sun the shadow volume extends to catch casters
   outside the view. Lower values draw fewer casters; 0 removes the cap.

.. omw-setting::
   :title: shadow distribution fitting
   :type: boolean
   :range: true, false
   :default: true

   Vulkan only. Spreads the shadow cascades over the depth range the visible
   scene actually occupies, measured from the previous frame's depth, instead of
   the full maximum shadow map distance. Shadows get sharper when the view is
   blocked by nearby geometry. The range grows immediately and shrinks over
   about a second. Has no effect with OpenGL or when GPU depth is unavailable.

.. omw-setting::
   :title: shadow small caster pixels
   :type: float
   :range: 0 to 8
   :default: 1.5

   Vulkan only. Casters covering fewer shadow-map texels than this are not
   drawn into the shadow map. 0 draws every caster.

.. omw-setting::
   :title: shadow small caster screen pixels
   :type: float
   :range: 0 to 16
   :default: 3

   Objects smaller than this many pixels (bounding radius) in the player's view
   cast no sun shadow. Their shadows would be a few pixels wide; skipping them
   saves cull, preparation and shadow-map drawing for distant clutter.
   0 draws every caster.

.. omw-setting::
   :title: fade sun shadows at night
   :type: boolean
   :range: true, false
   :default: true

   Sun shadows fade out over the last game hour before the sun reaches the
   horizon, stay off through the night (Masser and Secunda are broad, dim
   light and cast no sharp shadows) and fade back in over the hour after
   sunrise. Without `night shadows` no sun shadow maps are rendered at night. The gradual fade
   is Vulkan only; OpenGL switches shadows off when the fade reaches zero.

.. omw-setting::
   :title: night shadows
   :type: boolean
   :range: true, false
   :default: true

   Vulkan renderer only. Very soft shadows in the light of the moons, so that ground
   behind hills and under trees does not seem to glow at night. Costs as much as
   the shadows of the day.

.. omw-setting::
   :title: far shadow cascade interval
   :type: int
   :range: 1 to 4
   :default: 2

   The farthest sun-shadow cascade is drawn only every this many frames. In
   between, the last map is reused as long as it still covers the view (it is
   drawn with a small margin for that) and the sun has not moved, so a moving
   camera simply draws it more often. Shadows of distant moving objects may lag
   by a frame. 1 draws it every frame.

.. omw-setting::
   :title: weather shadow diffusion
   :type: boolean
   :range: true, false
   :default: true

   Vulkan only. Overcast, foggy and stormy weather softens and lightens sun
   shadows, blending smoothly through weather transitions.

.. omw-setting::
   :title: point light shadows interior
   :type: boolean
   :range: true, false
   :default: true

   Vulkan only. The nearest local lights cast shadows in interiors. While this
   is on, the directional indoor shadows of ``enable indoor shadows`` are not
   used: they come from a fixed fake direction and pass through ceilings.

.. omw-setting::
   :title: point light shadows exterior
   :type: boolean
   :range: true, false
   :default: true

   Vulkan only. The nearest local lights cast shadows in exteriors.

.. omw-setting::
   :title: point light shadow count
   :type: int
   :range: 1 to 16
   :default: 8

   Maximum number of point lights casting shadows at once, chosen by
   brightness, size and distance. With ``point light shadow caching``, a light
   costs almost nothing while nothing in its range moves. A light whose range
   contains changing geometry updates on a short staggered cadence instead of
   every frame; every face whose casters changed is redrawn in that updating
   frame. The shadow atlas needs 6 x 4 bytes per face texel per light (about
   6 MB per light at a resolution of 512).

.. omw-setting::
   :title: point light shadow resolution
   :type: int
   :range: 128 to 1024
   :default: 512

   Size in texels of each point-light shadow face.

.. omw-setting::
   :title: shadow filtering
   :type: string
   :range: pcss, pcf, hard
   :default: pcss

   Vulkan only. How sun shadows are sampled. ``pcss`` (percentage-closer soft
   shadows) sizes the blur from the sun's real angular size and the distance
   between caster and receiver. Shadows stay crisp where objects meet the
   ground and soften further away, which also removes the stair-stepped edges
   of the shadow map. Overcast weather enlarges the effective light (see
   ``weather shadow diffusion``). ``pcf`` uses a fixed soft filter, and
   ``hard`` the single bilinear lookup of the classic renderer, which still
   softens when ``soft shadows`` is enabled or under cloud.

.. omw-setting::
   :title: point light shadow caching
   :type: boolean
   :range: true, false
   :default: true

   Vulkan only. Keeps a light's six shadow faces from earlier frames while the
   light and every shadow caster in its range are unchanged, and redraws them
   only when a caster's transform or skeleton pose changes, or something
   appears. A torch in a still room then costs almost nothing after its first
   frame; lights whose range contains animating actors update at a throttled,
   staggered cadence rather than re-rendering every frame. When a light updates,
   every changed face is redrawn in that frame rather than reusing an older
   tile. A moving light keeps its cached faces while it stays within half a
   shadow-map texel and refreshes all faces once it drifts farther.
