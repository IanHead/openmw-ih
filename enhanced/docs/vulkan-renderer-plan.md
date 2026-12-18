# OpenMW Vulkan renderer implementation plan

Implement a second game renderer with Vulkan and retain the existing OpenGL
renderer. Share gameplay, content, mods, configuration, and saves. Renderer
selection will apply at the next game launch.

Implementation proceeds directly on the renderer. Efficiency comes from
persistent GPU resources, suballocation, instancing, batched uploads, cached
state, conservative visibility, and precise synchronization. No benchmark
framework or benchmark prerequisite is part of this work.

## Current implementation

The implementation contains a native Vulkan module in
`apps/openmw/mwrender/vulkan/`, API-independent contracts and module ownership
in `components/render/`, and an OpenGL frame lifecycle adapter in
`apps/openmw/mwrender/opengl/` used by the engine.

The Vulkan module implements device and presentation setup, indexed textured
rasterization, instanced batches, depth testing, alpha testing, alpha/additive
blending, face culling, mipmap generation, memory suballocation, resident mesh
and texture handles, asynchronous uploads, descriptor reuse, and deferred
resource destruction. The native material pipeline consumes normals, all six
vertex-color material modes, ambient/diffuse/emissive/specular properties,
shininess, the sun, and the CPU-selected point lights. Vertex lighting preserves
classic/radius attenuation and negative lights while avoiding a per-fragment
light loop on low-end hardware. Material controllers remain live through their
uniforms; texture color is combined with specular contributions separately.

The backend-independent `openmw-render-core` target now prepares persistent
model instances, shares uploaded meshes and image/sampler resources, applies
changed transforms without reuploading meshes, culls bounds separately for
each view, groups opaque draws, and sorts transparency by camera depth. Resource
ownership unwinds partial uploads and rejects stale instance handles.

`ResourceSystem::getRenderModelManager()` loads CPU models before GL shader
rewriting. Its image manager bypasses GL capability checks. The static importer
preserves hierarchy transforms, primary UV transforms, sampler state, vertex
colors and floating-point alpha, authored DDS mip chains, and material alpha
comparisons. Vulkan accepts BC1 through BC5 data where supported; DXT fallback
decoding occurs only when a device cannot use the source compression. The
importer rejects animated/view-dependent nodes, additional texture stages,
and other unsupported material operations explicitly. These remain part of
the subsequent animation and material work.

The launcher now persists `[Video] renderer = opengl|vulkan` in the existing
user settings. Vulkan selection creates a native SDL Vulkan game window and
installs `VulkanFrameDriver`. The adapter consumes the existing CPU cull result
and submits cached visible geometry directly to Vulkan. Skinning, morphing,
terrain selection, and gameplay transforms still run through existing CPU OSG
services. Unchanged geometry remains resident; changed vertices update resident
buffers without reuploading unchanged indices. Live inherited bindings are
borrowed from the cull graph, and material parameters are decoded once per
state graph per prepared frame. UV animation stays in instance data.

Scene preparation folds bounded native uniforms, attributes, modes and texture
unit counts once per state node, retaining live OSG values and override/protected
semantics. Resident static mesh imports skip the asset-only normal sidecar and
bounds pass. A per-mesh channel reader accesses known contiguous float/byte
arrays directly, caches shared overall/per-set colors and normalized normals,
and reuses diffuse coordinates for an identical mask channel. Common index
widths and draw ranges avoid per-index virtual calls; uncommon arrays and
primitives keep the general reader. These changes target synchronous first-use
conversion and recurring state work without changing visibility or draw order.
Scene capture now records ordered draw requests and prepares changed meshes in
a synchronous parallel batch after culling. Static meshes shared by hierarchy
clones get one conversion job, and animated streams keep their packed storage.
The render thread participates alongside at most three persistent workers,
scaled down for small CPUs. Large meshes start first to reduce the final worker
tail. Job lists and draw plans retain capacity; no futures, source-array clones,
or per-job callable allocations are introduced. Standard immutable OSG inputs
can run concurrently; custom array and primitive accessors keep the owner-thread
path. Small batches and systems unable to create workers use the caller.

All CPU jobs finish before GPU uploads and draw assembly. Source geometry stays
referenced through preparation, worker errors return to the existing owner-thread
diagnostic path, and no Vulkan operations run on workers. Draw ranges map skipped
requests onto the first surviving first-person draw, preserving depth clears,
clipping, projection selection, distortion output and scene ordering. The existing
GPU-resource path remains on the rendering thread. Remaining builtin immutable
byte-image conversions use the same bounded pool after the mesh batch. Per-frame
image plans deduplicate shared sources across materials, sampler variants and
views; converted pixels are released once all required mip variants are uploaded.
Parallel image results have a 64 MiB limit; oversized or overflow work uses the
existing on-demand owner path, avoiding transient mod-pack expansion. Streams,
dynamic and custom image subclasses keep the owner-thread path.
Compiler-evaluated cases cover skipped/nested depth-clear ranges; worker reuse,
exception draining and custom-input fallback have regression fixture sources.
Builds, concurrency tests and visual/FPS verification remain user-operated.

Texture sampler variants now share one immutable GPU image generation instead
of allocating, converting and uploading the same OSG image for every wrapping
or filtering combination. A full mip chain also serves base-level-only sampler
views. Source revisions invalidate the image registry, while already recorded
views retain the old allocation through their GPU frame. Pending uploads remain
valid when a source handle is released while sampler views survive. The private
backend ABI is 21. Rebuild the engine and renderer module together.

The latest playtest log captured warm frames with 12.5, 17.4 and 17.9 ms in
texture creation/staging, plus a 91.4 ms CPU effects-preparation spike. A cold
area upload took 237.9 ms of texture work. These are selected slow-frame CPU
samples, not average frame times or GPU measurements. Completed frame leases
now release in `ready()` before preparation requests writable geometry and
staging slices. The upload idle budget scales from 36 to 132 MiB, enough for
two preferred texture pages alongside the ordinary 4 MiB page, with bounded
idle retention. Previously a preferred 64 MiB page exceeded the fixed 32 MiB
budget and was discarded immediately even during the retention grace period.

Common material pipelines for supported scene target formats warm during native
startup, rather than during the first effect-target allocation. Shadow-only
targets warm their caster pipeline instead of unused water/sky/surface variants.
Shadow receiving variants also warm early. The Vulkan 1.1 baked-raster fallback
retains demand compilation to avoid creating its much larger variant space.
Resident image bindings have a weak per-texture cache guarded by source image
identity, dirty count and sampler state; it bypasses repeated image-map lookups
and format validation while preserving residency touches and eviction. Changing
a texture into a framebuffer target invalidates this fast path.

Slow-frame diagnostics now report staged bytes, maximum single-texture creation
time and dimensions, and resident binding hits. Completed GPU region timings
are logged separately when the existing F3 GPU diagnostics are enabled; they
are delayed measurements, not timings for the current CPU frame. Regression
fixtures cover upload-budget reuse and image-binding invalidation/weak ownership.
Only static checks have been performed; runtime results remain unverified.

The following playtest (20:04–20:06) still records 10–15 ms scene preparation
and 7–12 ms culling on many warm slow frames, despite essentially zero texture
conversion/upload work on those frames. Delayed GPU samples put the main scene
around 3–5 ms and the enabled effects around 4–5 ms combined. These selected
samples identify substantial CPU overhead; they are not whole-run averages.
New high-resolution uploads still produce 12–13 ms single-texture CPU stalls.

Native state now caches texture semantic labels through unit 31. Previously,
missing material samplers scanned higher reserved texture units by walking the
state hierarchy again for each query, because only units 0–7 were memoized.
Material texture-unit selection is shared by image planning, mesh UV selection
and draw preparation for the current frame. Rebinding resets the selection;
uniform and attribute binding inheritance retains OSG OVERRIDE/PROTECTED rules.
Frame-cache hashes now mix aligned addresses before applying their power-of-two
mask, avoiding long probe runs for texture pointers and aligned effect slices.
Compile-time regression checks bound comparisons for deliberately aligned hashes;
state fixtures cover high texture slots, overrides, rebinds and borrowed ownership.

Slow-frame CPU diagnostics separate planning, state resolution, geometry planning,
assembly, materials and transforms (nested timings, not additive phases),
alongside the existing per-texture upload dimensions/bytes/maximum duration.
These changes have static validation only; the remaining CPU/GPU costs and actual
frame-time improvement must be measured in a rebuilt playtest.

Vulkan uses PBR by default for lit objects and terrain with material maps or
authored PBR properties. Sunlight and local lights use the same GGX response.
Legacy materials with only albedo use the existing vertex-lit pipeline.
PBR decodes authored material and light colors to linear RGB before shading.
The object light list, falloff and signed contributions carry over from the
native scene bridge. Environment shading uses analytical roughness filtering of
the weather hemisphere outdoors and cell ambient inside. Output follows the
existing scene color interface to reflections and OMWFX.

Environment reflections use an analytic fit to the integrated GGX response.
This preserves diffuse color on rough surfaces at grazing angles and retains
stronger reflection on smooth materials. Legacy specular weights apply to both
Fresnel endpoints. The integration reuses the existing pass and texture
bindings. The regression fixture includes the production scalar GLSL and
covers rough stone, smooth surfaces, and zero or partial masks.

Optional normal, legacy specular, packed material and emissive textures use
cached descriptor combinations. Base textures and handles use the existing
residency manager. Map UVs can follow the base transform or share the spare
UV0 stream when a blend mask is absent. Materials requiring more UV streams
or transforms use the available maps and scalar shading. Distant terrain
bakes data for chunks that need it. Its two optional half-size composites use
the same layer weights as the color bake and are mipmapped on first sampling.
The frame retains the descriptors and source images until GPU completion.
Material bakes appear separately in GPU timings.

Compare PBR on and off for sunlit and torchlit surfaces, skinned actors,
cutout foliage, first-person equipment, terrain LOD transitions, water
reflections, and OMWFX. Measure the same dense Balmora, indoor and long view
routes with the same effects and resolution. The target is up to 0.24 ms
added frame time at 65 FPS. Static validation covers shader interfaces and C++
syntax. The package, visual quality, and frame time require a playtest.

Outdoor hemisphere ambient lighting and analytical height fog share a 48-byte
environment block pushed once per world view. Together with the existing 32-byte
fog state this stays within Vulkan's guaranteed 128-byte push-constant budget.
No new render passes, descriptor sets, texture samples or asset processing are
introduced. Hemisphere modulation runs per vertex, uses the weather sky tint,
and preserves the mean authored ambient independently in each RGB channel.
Height fog scales the existing weather fog's optical depth with integrated
exponential height density, retaining its start and fully fogged end boundaries.
The near-horizontal limit uses a stable polynomial.
High-altitude clearing fades back to weather fog near the far endpoint to keep
the geometric clipping edge hidden. Planar reflections integrate
the folded physical ray at the water surface. Additive emitters attenuate without
adding fog color; additive terrain layers retain their weighted fog contributions.
Premultiplied surfaces scale the fog contribution by alpha coverage.

Main world and explicitly identified water-reflection views opt in. Interiors,
underwater views, inventory, maps, composite baking, shadows and GUI use disabled
environment data. Exterior-like interiors follow the existing exterior flag.
The four native settings are documented under Shaders and Fog. The scalar GLSL
is shared with regression fixtures comparing it against numerical quadrature;
additional fixtures cover ambient energy, camera orientation, disabled features,
extreme heights and far-distance closure. Validation is static only; visual
quality, FPS and executed regression results still require user verification.

Native startup keeps Vulkan descriptor capacities separate from the scene's
OSG texture-unit namespace. The loading-freeze log reserved shadow units
1048572..1048575 after a hardware descriptor limit of 1048576 was passed to
ShaderManager. OSG indexes dense StateSet arrays with those units, causing
large allocations and state traversals. The scene bridge now uses at most 32
logical units (or the smaller hardware limit), while postprocessing descriptor
validation continues to use the actual Vulkan limits. Compile-time checks cover
large and small device limits; a regression fixture reserves the actual scene
slots and checks that OSG arrays remain bounded. Native startup also runs the
CPU-only color-format selection that was previously supplied by GL realization,
so RTT nodes no longer inherit zero format metadata. These changes have only
been checked statically; save loading still needs a rebuilt-game playtest.

Tightly packed byte textures retain their original RGBA, BGRA, RGB, BGR, red,
red/green, luminance, luminance/alpha or alpha storage through preparation. Vulkan
image-view swizzles reproduce legacy channel semantics without expanding pixels
on the CPU. Device format, filtering, image-size and mip-generation capabilities
are cached at initialization; unsupported combinations retain RGBA conversion.
Luminance/alpha sRGB data always converts so that alpha remains linear. Each mip
upload is aligned independently (including odd single-channel and three-byte RGB
levels), while authored mip offsets and live-image row orientation stay intact.
Sampler sharing checks the actual storage format before choosing a compatible
image generation. GPU staging still performs the required transfer copy; borrowed
CPU spans eliminate the separate conversion/repacking allocation.

An earlier loading log contained a 300.33 ms preparation frame:
243.31 ms was texture work and 45.09 ms was mesh work. It did not capture warm
20–30 ms drops under the previous logging threshold. Slow-frame logging now
captures renderer frames above 20 ms or preparation above 16 ms, still at most
once every five seconds, with separate texture CPU and creation/staging timings.
Importer cache cleanup now examines at most 16 entries per saturated insertion
instead of scanning the entire 4096-entry table under its shared mutex.
No runtime improvement is claimed from static verification alone.

Saved-game capture now converts the native top-down RGBA readback to tightly
packed, bottom-up RGB before JPEG encoding, preserving the existing centered crop
and thumbnail dimensions. The prior path supplied RGBA, which the OSG JPEG writer
rejects, leaving no saved thumbnail. It also refreshes viewer event/update state
before the capture, matching the existing screenshot traversal contract.

OMWFX color targets now support declared mip chains, including separate base-level
framebuffer and full-chain sampler views. A pass requests generation explicitly;
GPU blits and per-level dependencies complete before subsequent sampling, without
CPU readback or queue-idle waits. Declared target dimensions, sampling and clear
colors stay intact. Standard separate RGB/alpha blending factors, add/subtract,
reverse-subtract, min/max and blend constants now participate in the effect
pipeline key. Mip generation stays independent of the declared minification filter.
Blended output loads its destination and uses a final resolve;
replacement passes retain the overwrite/direct-presentation fast path.

Shader reflection follows reachable functions and pointer references from the
entry point. Unused API declarations cannot request normal, depth, distortion or
exposure attachments, and literal operand values are not mistaken for resource
IDs. Incomplete/library metadata keeps conservative reflection. Within a frame,
matching engine uniform blocks share camera-corrected storage and one GPU staging
upload. Matching includes the reflected member layout. Color-only HDR targets no
longer warm unrelated world pipelines, and unused scratch inputs are resolved
lazily. Color-only chains can discard the scene depth attachment at pass end;
water and depth-snapshot consumers retain stores. Effects that read depth keep
the full stored attachment. The OMWFX sampler parser now keeps source format
independent of internal storage format. Regression fixture sources and strict syntax checks cover these
changes; runtime, shader SPIR-V generation, visual and FPS validation remain
user-operated.

The subsequent post-processing crash log ended with an unsupported pixel
conversion. Static inspection found that texture import inserted a null cache
slot before conversion and retirement unconditionally dereferenced it. Uploads
now publish only completed storage; retirement also rejects empty entries.
Floating-point and normalized scalar images have a checked conversion path, with
RGBA32F preserving HDR and signed samples. Packed RGBA float images borrow their
original bytes. A failed technique rolls back its passes and temporary input
references while retaining previously assembled techniques.

Scene-only save capture reads the window image before GUI passes and then renders
those overlays normally in the same submission. It no longer presents a GUI-less
frame that exposes the unfaded scene. A transfer-to-color dependency protects
readback from subsequent overlay writes. Native loading screens use the existing
black GUI texture rather than an unexecuted GL framebuffer-copy callback. The main
black fader uses a smoothstep curve with the original duration/delay; other faders
retain their existing timing.

A warm-frame log reported 25.03 ms of texture creation/staging for four uploads,
with negligible conversion time. Image allocation blocks now scale from 16 to
64 MiB with local heap size, amortizing allocation calls for large compressed
textures. Required dedicated allocations remain honored. Large uploads may share
similarly bounded staging pages; allocation pressure retries the requested size,
and page metadata records the capacity actually allocated. Small uploads retain
the original page size. BC6H and BC7 sources now retain native compression and
color space through GPU upload. Resolution, authored mip chains and material
visibility are not reduced. Static assertions and regression fixture sources cover
capture boundaries, fade endpoints, heap-size limits, float samples, compressed
storage and staging fallback. Runtime and FPS verification remain user-operated.

Native post-processing now retains completed shader content across OSG wrapper
rebuilds, with bounded LRU retirement of unused programs. Prepared pass recipes
cache output routing, coverage, blending and target lifetimes; current uniforms,
textures, camera state and exposure history are updated independently. Source
changes (including in-place shader edits) invalidate the corresponding recipe.
Effect source rewriting by name or fingerprint has been removed. The parser
uses authored sources unchanged. Renderer failures are exposed in the effect's
HUD description without changing its authored passes. The native translator handles shared GLSL
language differences (including explicit scalar condition conversions). Sampler
binding discovery uses tokens, ignoring comments and retaining precision
qualifiers. The public FOV/near/far fields retain the engine API values; camera
matrix corrections no longer replace the vertical FOV with a horizontal value.
The inverse projection is computed once per preparation. Diagnostic labels own
their technique name instead of viewing a temporary returned string.

GPU shader modules/layouts and output-specific effect pipelines are prepared on a single worker with a private
Vulkan pipeline cache, seeded from the persistent cache. Ready techniques keep
running while missing variants prepare. Publication never waits on compilation;
swapchain format changes drain the worker before destroying render passes.
Shutdown cancels queued work, joins the active call and merges its cache before
device teardown. Shader/layout and pipeline ownership survive discarded jobs.
Per-frame-slot mapped uniform pages and persistent descriptors are reused only
after that slot's fence completes. Uniform contents update each frame; unchanged
resource bindings do not issue descriptor updates. Inactive bindings release
retained images and shader layouts.

Reflected descriptor stage usage drives image-specific visibility and reuse
barriers. Custom vertex texture reads no longer require an ALL_COMMANDS barrier.
Mip generation is deferred until a mipmapped sampler consumes dirty target
levels. A base-only write first completes any requested prior pyramid, retaining
its lower levels; such preserved-history levels exclude transient aliasing.
Depth that has no consumer avoids its shader-read transition as well as
its attachment store. Compatible named intermediates share storage only after
a full first write, before any reads, and with disjoint pass lifetimes; temporal,
blended and partial-coverage targets keep their contents and dedicated storage.
Existing scene/scratch routing continues to render the world once.

F3 level two and above enables completed-frame GPU timestamp queries for scene,
effects, exposure, depth conversion and mip generation, alongside cumulative
shader compilation, pipeline miss, target and descriptor counters. Query reads
never request WAIT or introduce submissions. Devices without timestamp support
show unavailable timing; CPU submission time is not reported as GPU duration.
Static assertions cover feedback/history exclusion and aliasing boundaries;
regression fixtures cover retained plan storage, requirement invalidation and
shader stage metadata, authored pass preservation and generic legacy GLSL
conditions. Sampler enumeration moved off the rendering owner, and Linux compiler
launch uses posix_spawn with file actions instead of copying the live game's page
tables with fork. The unused-code LRU budget no longer counts pinned active
programs. Queue logs include a source identity: multiple passes of a technique
must not be mistaken for recompilation of the same source. Builds, GPU validation,
visual correctness and FPS improvements remain user-operated. In particular,
SSAO visual parity is not established by source checks.

Mesh and image residency budgets include the union of assets seen over the last
256 prepared frames, with the existing device ceiling and warm-cache allowance.
Intrusive bucket links update once per touched resource without per-frame node
allocations; only the expiring bucket is visited at frame start. This avoids
budgeting for just one camera direction and repeatedly evicting the neighboring
views of a modded city. Sampler views share the image's residency charge, and
weak image-registry entries, obsolete image generations and old sampler bindings
are swept incrementally.
Cache accounting has compiler-evaluated regression cases. GPU behavior and
the resulting frame-time changes still require playtesting.

Actor skinning now retains bone-matrix scratch storage, considers only bones
that influence the part, and reuses a pose only when its actual bone matrices,
skin transform, and source arrays are unchanged.
Animated part bounds reject offscreen parts before skinning. Resident geometry
updates select reusable buffer versions leased until the last reading GPU frame
fence completes; partial updates preserve untouched tails with device copies.
Uploads no longer require a global wait on previous vertex/index reads. Version
storage and frame resource vectors retain capacity after warmup. These changes
have source-level regression coverage; crowd FPS and GPU behavior still require
playtesting, and CPU skinning remains part of the renderer.

MyGUI emits its existing clipped and ordered CPU batches to the native renderer.
The viewer's rendering entry point is preserved, so loading screens, videos and
modal loops use the same Vulkan path. Font/video row order is preserved and
ordinary RGBA uploads copy rows directly. The game window title identifies
Vulkan; startup logs report the actual Vulkan device. The existing launcher GPU
selection is matched by PCI address when requested. Resize, high-DPI input and
VSync changes route to the selected backend.

This is an experimental integration, not feature parity. Vulkan startup now
creates one Vulkan SDL window and a CPU OSG window/state adapter; it does not
create or realize an OpenGL context. The adapter never claims a current GL
context and dispatches native presentation only. GL realization, extension
queries, GL draw callbacks and GL deletion flushing are bypassed on that window.
Post-processing capabilities and texture-unit limits come from the Vulkan device;
legacy shader/ripple/shadow capability readers tolerate the absent GL registry.
The source follows OSG's lifecycle in
[GraphicsContext](https://github.com/openscenegraph/OpenSceneGraph/blob/OpenSceneGraph-3.6.5/src/osg/GraphicsContext.cpp).
Native
offscreen color cameras now submit pre-render and post-render stages in dependency
order. Inventory portraits and local maps use persistent native target images;
target contents survive camera inactivity until their source texture expires.
Target rows preserve GL texture sampling orientation while the displayed window
uses a negative-height viewport. Clear/load passes preserve incremental target
contents, and sampled-target transitions and deferred ownership cover multiple
frames in flight. MSAA resolve semantics, full shadowing/material and OMWFX
parity, and stereo remain incomplete.

Terrain uses diffuse layers with independent mask/tiling UV transforms, authored blend
weights and equal-depth tests. Distant chunks retain the terrain composite cache:
the native driver bakes the authored albedo/weight quads into a Vulkan target
before any dependent scene camera, then reuses one terrain layer per chunk.
Composite readiness is committed only after successful frame submission; CPU
bake drawables are released afterward. The GL composite compile queue is bypassed
for native chunks. Nearby terrain still uses its authored material layers.
GL layer batching remains disabled for Vulkan. Animated water interprets its normal texture as a normal
field and samples its native reflection target with projected coordinates, wave distortion and Fresnel
weighting. Reflection clipping consumes the positioned source clip plane without
requiring optional hardware clip-distance features. Opaque color/depth snapshots,
full refraction and ripple simulation remain outstanding. OMWFX underwater
pixel effects now have native depth and 3D water-normal inputs.
Linear distance fog is handled natively. Source GL programs and custom GL draw
callbacks are not executed by the Vulkan adapter. Unsupported non-triangle diagnostic geometry is reported
once and omitted. These limitations must remain explicit while the remaining
work packages are implemented.

Native screenshot readback serves saved-game thumbnails and the screenshot key.
It avoids waiting for GL-only draw-completion callbacks. GPU frame fences and
image acquisition use bounded waits; an acquired image is retained across a
retry so its binary semaphore is never reused while signalled. Culling/import
is skipped while the next GPU frame is busy. Loaded mesh/image assets remain
cached within device-scaled residency budgets; dead sources and cold assets
under memory pressure retire incrementally. Temporary UI/state caches retain
their short interval. Empty allocation blocks are trimmed after completed frames.
GL receiving shaders and clustered passes remain disabled in the native bridge;
OpenMW's shadow cameras now submit native caster passes. Native color-target
reflection cameras participate in frame preparation and submit Vulkan passes.
The Vulkan front-face choice follows its signed polygon-area rule for each
viewport orientation. The subsequent playtest exposed a separate depth-ordering
error: OpenMW intentionally keeps a standard CPU culling projection and supplies
the actual shader projection through the effective `projectionMatrix` uniform.
The native bridge had incorrectly treated the culling projection as reversed
zero-to-one depth whenever reverse Z was enabled, making distant surfaces win a
forward less-depth test. Native drawing now uses the effective shader projection
and converts it to forward zero-to-one depth; the culling-only fallback always
uses the standard minus-one-to-one conversion. Regression fixtures cover depth
ordering across the near/far interval, matching normal/reversed projections,
and orthographic map views. Visual acceptance and FPS remain user-verified.

Repeated references to a source render stage submit that camera only once per
native frame, matching OSG's stage-drawn guard. This preserves independent
cameras and legitimate terrain material passes; it does not deduplicate models
that occur at different placements or replace the existing visible-scene cull.

Native particle submission consumes the CPU particle state and retains the
existing NIF freeze-when-culled frame bookkeeping. Each view gets its own billboard
orientation, material/atlas colors and alpha, and requested depth sorting.
Mesh capacity and index topology are retained as the live particle count changes.
Configured alignment axes, scale reference frames, LOD and visibility distance
are retained. Line and point particles use triangle-based approximations; weather-specific
custom drawables and groundcover instancing remain separate follow-up work.

The user confirmed the initial module build and normal OpenGL gameplay. The
asset/scene and visible integration slices have C++ frontend checks and fixture sources
for shared uploads, failure cleanup, independent camera visibility,
transparency order, texture/mip validation, static import, image decoding,
Vulkan signed-area facing, depth ordering/projection selection, degenerate
normals, material color modes and particles.
Stage sorting and dependency ordering were checked against the upstream
[OSG RenderBin](https://github.com/openscenegraph/OpenSceneGraph/blob/OpenSceneGraph-3.6.5/src/osgUtil/RenderBin.cpp)
and [RenderStage](https://github.com/openscenegraph/OpenSceneGraph/blob/OpenSceneGraph-3.6.5/src/osgUtil/RenderStage.cpp)
implementations. Particle sizing, UVs, alignment and timing were checked against
[OSG ParticleSystem](https://github.com/openscenegraph/OpenSceneGraph/blob/OpenSceneGraph-3.6.5/src/osgParticle/ParticleSystem.cpp).
Shader interfaces and GPU resource transitions have received static review;
shader compilation, fixture execution and visual acceptance remain unverified.
Build and fixture execution for this slice remain user-operated under
`AGENTS.md`.

The native upload path now packs meshes, indices and texture mip chains into
persistently mapped upload pages. Each slice is aligned for the supported copy
formats, and pending uploads and in-flight frame ownership prevent page reuse
while the GPU can still read it. Completed work retains each page once per frame;
idle oversized pages are released. Changed meshes promote to a CPU stream that
retains source-vertex/primitive-set mappings and index topology, so pose changes
update vertex data without rebuilding triangle lists or hash maps. Static meshes
do not retain the extra stream data. Frame descriptor sets are rewritten only
when storage buffers grow, and light-buffer capacity grows geometrically.

Swapchain framebuffer/image recreation preserves compatible graphics pipelines
and render passes. Window pipelines are invalidated only when their attachment
format changes; offscreen pipelines remain independent. A `VK_SUBOPTIMAL_KHR`
result schedules a throttled surface-capability/format refresh instead of forcing
recreation every frame. Out-of-date images, changed extents/transforms and explicit
presentation changes still recreate the swapchain. This follows the distinction
between usable suboptimal presentation and invalid presentation in the
[Khronos swapchain documentation](https://docs.vulkan.org/refpages/latest/refpages/source/VK_KHR_swapchain.html).
Small buffers/images remain suballocated when dedicated memory is merely
preferred. Required dedicated allocations are always honored, and preferred
allocations are used for resources at least as large as their normal pool block,
consistent with the optional preference described by
[Khronos dedicated requirements](https://docs.vulkan.org/refpages/latest/refpages/source/VkMemoryDedicatedRequirements.html).

The ordinary game log reports `Vulkan slow frame:` at most once every five seconds
when a native frame or the interval outside native rendering exceeds 250 ms, or
submissions stop progressing while the window is not minimized. It records
readiness, culling, preparation, submission, retirement, upload counts and the
previous submitted draw count. These are CPU phase timings and progress warnings;
they do not measure GPU execution time. The latest playtest log established that
retirement consumes 1.7–3.4 seconds during repeated hangs, while culling takes
2–4 ms and submission takes about 1 ms. Source inspection identified real OSG
StateSet snapshots registering thousands of parents on shared uniforms and
attributes, making their removal quadratic. Native snapshots now retain the
bindings directly without registering OSG parents; mutable uniform values remain
live and override/protected rules are preserved. Retirement rotates through one
cache per frame with a 1 ms budget and a stable key cursor. Slow-frame warnings
also identify the cache and number of retired entries. A single resource
destructor can still exceed the budget; the user must confirm the improvement.

The active PingPongCanvas now supplies its parsed OMWFX dispatch chain to the
native driver. Supported pixel passes redirect scene color to an offscreen
target, execute in the existing scratch-routing order, and resolve to the window
before MyGUI. Technique environment flags, live settings/Lua uniforms, named
target dimensions, clear colors and history are retained. Native inputs include
color, reverse depth with normalized OMWFX helpers, view-space normals,
distortion, custom 2D/3D textures and floating-point HDR targets. Engine projection
uniforms match the sampled native reverse, zero-to-one depth; builtin helpers
reconstruct positions directly from raw depth to preserve distance precision. HDR exposure uses a small
GPU log-luminance reduction and two persistent exposure targets with the
configured adaptation speed. This samples a 64-by-64 grid rather than reproducing
the GL full-resolution mip reduction exactly. Effects use the rendering
projection captured before model/view transforms, including authored overrides.

Generated OMWFX API headers are translated to Vulkan GLSL, linked to SPIR-V with
the bundled glslangValidator, and reflected for descriptor/uniform offsets.
Compilation is cached by source and runs outside the rendering thread; a single
compiler process at a time avoids a CPU surge. Pending effects wait without
blocking scene rendering. Native descriptors and small uniform uploads reuse
per-frame pools/pages. Feedback against an active attachment is rejected, and
GPU ownership lasts through frame fences. Shader compilation errors and
unsupported features are logged once instead of being silently ignored.

This is partial OMWFX compatibility: compute/geometry passes, 1D/array/cube samplers,
multiview and a Windows compiler launcher remain outstanding. Such techniques
are skipped with explicit diagnostics. Packaged Linux builds carry the compiler
and its dependencies. Runtime compilation and effect output require user
verification; agents have not run shaders, builds, tests or the game.

Upload-page fixtures cover lifetime, cancellation,
alignment, retirement and overflow; animated-stream fixtures cover stable topology,
pose/color changes and independent mask UVs. New fixtures cover parentless state
snapshots, incremental cache sweep resumption, generated GLSL translation, and
SPIR-V matrix/array/volume descriptor layouts. Fixtures have received frontend
checks only under the repository's build restriction.

The subsequent playtest confirmed that camera control improved after the
parentless-state fix, with remaining hitches concentrated on rotation. Source
inspection found that the native mesh/texture caches still evicted loaded assets
after only 16 unseen frames. These caches now retain assets while under soft
residency budgets, scaled to the largest local-memory heap or the lower reported
VK_EXT_memory_budget allowance: geometry uses 1/16 (32–512 MiB), textures use
1/8 (64–2048 MiB). Dead sources are reclaimed
regardless of budget. Under pressure, only assets unseen for more than 32 frames
are eligible, preserving the active working set. Visible/in-flight resources
and render targets are not hard-capped by these cache limits. Payload bytes
include generated texture mip levels, and charges follow resource lifetime.
Repeated uses of a mesh or texture binding now share one revision/sampler lookup
per prepared frame, while material transforms and per-instance data stay live.

When VK_EXT_extended_dynamic_state is available and its feature is supported,
face/culling and depth test/write/compare state are dynamic. This reduces basic
material variants from 480 to five per attachment format without changing
blend modes, draw order, or depth/facing semantics. Adjacent draws are instanced
only when their complete raster state also matches. Older devices retain the
static Vulkan 1.1 path. This uses the capability described by
[Khronos extended dynamic state](https://docs.vulkan.org/refpages/latest/refpages/source/VK_EXT_extended_dynamic_state.html).
Pipeline caches now persist under the normal user cache directory, with header,
vendor/device and driver cache-UUID validation, bounded reads and atomic writes.
Cache errors fall back to an empty cache; writes happen during teardown.

The latest ordinary game log also showed every effect compiler invocation
printing usage instead of compiling. glslang's variadic descriptor-mapping
option consumed the trailing shader filenames. Inputs now precede those
options, matching the parser in the
[glslang implementation](https://github.com/KhronosGroup/glslang/blob/14.0.0/StandAlone/StandAlone.cpp).
The next playtest exposed an uninitialized clip matrix in the final fullscreen
resolve: once an asynchronous effect became ready, the world was redirected
offscreen and its presentation triangle disappeared. Draws now default to an
identity clip transform, and the resolve assigns it explicitly. Scene redirection
and the corresponding window resolve are published together. Shader samplers
and the engine block now carry explicit GLSL set/binding layouts instead of
using CLI resource-name overrides; generated global blocks retain a separate
reserved binding. This prevents anonymous block names from producing conflicts
between stages. Legacy HDR `varying` and fragment-output spellings are translated
without editing effect files. Fixtures cover the default fullscreen transform,
legacy shader compatibility and matching descriptor layouts across stages.
Fixtures cover this argument boundary, residency pressure/accounting, dynamic
pipeline key reduction and foreign/truncated pipeline cache rejection. All new
fixtures receive static frontend checks only. The optimizations and effect
compilation/output still require ordinary user playtesting; no runtime
verification or benchmark framework has been introduced.

The next rotation-stutter pass shares native mesh storage across OSG hierarchy
clones with identical vertex/index sources and revisions. Instance transforms
remain separate, and adjacent matching draws can now use the same instanced
batch. Modified geometry detaches from canonical storage before uploading;
animated streams then update their own buffers. Source observers and revision
checks prevent dead objects or reused addresses from matching old meshes.
Canonical GPU storage stays cached within its residency allowance even when the
last scene clone disappears; keeping only a weak storage reference used to lose
these uploads before a later clone could reuse them. Stale source revisions
retire incrementally, and memory pressure can retire unused canonical storage.
Residency charges follow shared storage, and records retire within the existing
incremental cache sweep. These changes remove duplicate imports/uploads from
camera-dependent discovery; their effect on frame pacing is not yet measured.

F3 now selects a native MyGUI/Vulkan overlay instead of asking the OSG stats
handler to create an invisible GL slave camera. Its five states show off, FPS,
submission-interval history and CPU rendering phases, cache residency, and
engine phases. The history tracks successful submissions, including elapsed
time across skipped fence polls; it is not GPU timing or display scanout timing.
The graph keeps fixed topology and uploads only changed vertices. The subsequent
playtest found unreadable text and chart/text overlap. The overlay now has an
opaque background, wrapped read-only labels, and separate measured header,
chart and detail areas in the same GUI coordinate space. Chart width follows
the panel, with fixed sample count. Overlay widgets are destroyed before
WindowManager teardown.

The native OMWFX scene target now adds an encoded view-normal attachment only
when a compiled active pass samples normals. Sky normals are neutral. When a
depth-consuming effect is active in first person, the renderer saves world
depth before clearing depth for the weapon, resumes with color/normals retained,
and combines the two depth images for subsequent effects. First-person samples
are remapped into the world projection so reconstruction uses a consistent
depth convention; world-depth consumers retain the separate saved image. In
third person the existing scene depth is used directly without the extra copy
or composition pass.

Distortion-bin geometry is captured separately from scene color. A native field
pass uses scene depth for occlusion, preserves authored blending and strength,
and supplies the existing internal distortion effect. Premultiplied-alpha and
weighted-replace blend selection are independent again. Unlit, sky, water and
distortion draws no longer upload unused point-light sets. The same-build
backend ABI is now version 10 for normal/world-depth access, color-only effect
targets, optional device memory-budget information and retained-topology vertex-prefix updates.
These paths have static frontend checks only; shader compilation,
visual output and frame-pacing improvements await the user's normal build and
playtest. Remaining material normal-map detail and advanced effect features
still require implementation.

The user subsequently reported approximately 30–34 FPS, functioning depth of
field, remaining camera-rotation hitches, incomplete sunshaft output, and an exit
freeze. Shutdown now releases the frame driver before world/GUI/resource
destruction, so its cull snapshots cannot outlive those services. Effect workers
use stop tokens: shutdown cancels queued jobs and kills/reaps an active compiler
instead of joining a serial queue of compiler timeouts. Waiting compiler jobs
sleep on a cancellable condition variable rather than polling the compile lock.
This fixes concrete teardown lifetime/wait hazards; normal exit still needs
playtest confirmation.

Fullscreen effect intermediates now use color-only framebuffers, avoiding
unused full-resolution depth allocations and per-pass depth clears. Scene,
inventory and map targets retain depth. Scratch images initialize to the same
neutral gray/opaque value as PingPongCanvas, preserving authored assumptions in
partial/discard passes such as the installed godray chain. Current view, inverse
view, eye position/direction and resolution are supplied explicitly to native
effect uniforms in both scalar and UBO layouts. Previous-view data advances
after successful submission. Sunshaft visibility remains unverified; these
changes do not imply complete optical/effect compatibility.

Mesh import uses a dense source-index remap instead of one hash node per packed
vertex, with independent remaps for per-primitive-set channels. MultiDrawArrays
ranges now restart topology correctly and validate each range. Shader-driven
primitive instancing remains unsupported. Live material state is decoded once
per StateGraph per prepared frame, while geometry-specific transforms remain
per draw. Residency ceilings now scale further on larger adapters without
increasing the cache fractions or the allowance on small adapters. These are
steps toward long viewing distances; visibility/LOD, asynchronous asset
preparation, draw submission scaling, far-depth precision and non-rendering
update/loading stalls remain further work. The last ordinary log contained
both a 226 ms prepare interval with hundreds of uploads and a separate 705 ms
interval outside the renderer, so these must not be treated as one proven GPU
bottleneck. New fixtures and affected integration units have static frontend
checks only; agents have not built, compiled shaders, run tests, or launched the
game.

The subsequent playtest did not confirm a performance or exit improvement.
Its screenshots show 86–176 mesh updates and approximately 22 ms of CPU
preparation for roughly 2000 draw items. The next changes target the remaining
work directly: native scene/effect state now borrows the live cull-state chain
instead of comparing/copying inherited maps. Override/protected rules resolve
from the root down, and uniform lookup strings are interned once for OSG's
non-heterogeneous map. The borrowed chain is consumed synchronously before
the next cull; workers and GPU submissions do not retain it. Owned snapshots
remain available for immutable/import operations and fixtures.

Effect work records, uniform byte arrays, descriptor-write arrays and pass
metadata retain their allocations across frames. Pass publication reserves
before mutation and then inserts only non-throwing metadata. Backend flattening
borrows pointers to Draw objects instead of copying complete draw records and
their shared light owners. Animated float pose streams update positions/normals
directly in persistent packed storage; unchanged UVs, colors, masks and topology
are retained. Non-float or changed-channel data uses the checked general path.
The redundant second RenderStage sort is removed; the source
[SceneView cull implementation](https://github.com/openscenegraph/OpenSceneGraph/blob/OpenSceneGraph-3.6.5/src/osgUtil/SceneView.cpp)
already sorts the graph. This removes identified CPU
allocations/copies; GPU uploads of changed animation data remain necessary and
the whole engine is not claimed to be allocation-free or zero-copy.

The blinking sun had a concrete native-path defect: color-write masks were
ignored, allowing colorless OpenGL occlusion-query geometry in a separate bin
to render after the world as textured quads. Such invisible proxies are now
omitted based on effective color state, independently of the sky-bin flag.
The water material was still an approximation with a fixed blue color and
large fixed alpha. It now derives wave UVs from world position, blends three
animated normal-map scales, computes the view-space basis only in the water
fragment branch, samples the reflected camera image, and uses Fresnel alpha to
mix reflection with the undistorted scene behind water. It also handles the
huge water grid's far-depth limit, retains HDR reflection formats, and prevents
an inherited terrain blend sampler from replacing the reflection input.
Depth-dependent absorption, displaced scene refraction, ripple simulation and
full water-material parity remain outstanding; this does not imply those work.

Shutdown now accepts Exit immediately after input processing and skips the
remaining world/cull/upload work. It stops the renderer and cancels compilers
as soon as the main loop ends. Once GPU submissions finish, descriptor pools
and suballocation blocks use bulk teardown, avoiding individual descriptor
frees and repeated free-range coalescing. Normal shutdown phase logs distinguish
Lua joining/saving, renderer release, world/GUI services, and viewer/resource
cleanup. The latest playtest confirms the exit freeze and sun blinking are
fixed. Its log shows native resource release taking about 95 ms, followed by
about 1.88 seconds releasing game/GUI services and another 1.25 seconds in
world/background cleanup. Exit now hides the stopped game window immediately;
saving and ordered service destruction still finish normally. This improves
visible close response without claiming process teardown is instantaneous.

The latest screenshots still show 28.6–32.9 FPS, 14–20 ms CPU preparation,
roughly 5–6 ms culling, and up to 130 ms submission-interval spikes. The target
is at least 65 FPS at maximum configured draw distance, a total frame budget of
about 15.4 ms. Similar mid/max-distance rates suggest substantial fixed work;
they do not establish unlimited GPU or visibility capacity. The following
additional changes have static checks only and require the normal user build
and playtest before their FPS impact can be assessed:

- Borrowed state views memoize native uniform, attribute, texture and mode
  bindings at shared ancestors. Rebinding each frame invalidates addresses;
  uniform values remain live. Both missing bindings and OVERRIDE/PROTECTED
  results are cached, with no inherited-state clones, ownership registration,
  per-query allocation or mod-dependent cache growth. A repeated state-map
  lookup per draw is also removed.
- CPU state, light and texture-binding records survive brief changes in camera
  direction within bounded cache thresholds. Idle upload pages have a 32 MiB
  reuse allowance and expire after eight idle maintenance sweeps, instead of
  being destroyed at the first sweep and recreated during the next turn.
  In-flight page ownership still prevents premature reuse or eviction.
- Decoded point-light sets reuse their buffers between submissions, and unlit,
  water and sky draws avoid decoding them. Native light-offset deduplication
  uses retained flat storage instead of allocating hash nodes each frame.
- A valid OMWFX engine UBO is copied as a block with native camera corrections;
  its members no longer trigger redundant ancestor searches for scalar values.
  Scalar-only effects keep the existing member packing path.
- Vulkan specialization constants separate world surfaces, water, sky,
  distortion and window overlays within the existing shader pair. This lets
  the driver remove unrelated branches and varyings without reducing effect
  quality or draw distance. Common variants are warmed when a compatible
  target appears on devices with extended dynamic raster state, and reuse the
  persistent pipeline cache. First target creation can incur compilation work;
  the Vulkan 1.1 fallback retains lazy pipeline creation. See the
  [Khronos specialization example](https://docs.vulkan.org/samples/latest/samples/performance/specialization_constants/README.html).

State-cache invalidation, borrowed values and bounded upload-page reuse have
regression fixture sources. No builds, shader compilation, test execution or
game launch has been performed by the agent. Post-processing GPU cost, remaining
rotation spikes and attainment of the 65 FPS target are not yet verified.

The following playtest reported preparation varying from about 10 ms to
70–80 ms or more. Preparation still contained cold asset work: per-mesh Vulkan
buffer creation, CPU texture copies, the first animated mesh's static-to-stream
conversion, and synchronous render-target/pipeline creation. Those are concrete
burst-cost paths; phase-level timings alone do not prove which dominates each
reported spike. The latest ordinary log also records a loading frame with 1,970
mesh uploads, 1,285 image uploads and 38 composite maps, demonstrating that
preparation can receive large batches of work at once.

Mesh vertex/index data now suballocates reusable Vulkan buffer objects, rather
than creating two buffer objects for each mesh. A move-only range owner stays
alive with the mesh through its final in-flight frame. Upload copies, ordinary
vertex/index bindings and fullscreen effect bindings all use the range's
buffer-relative offset. Pools keep bounded idle capacity; shutdown skips
unnecessary range coalescing after draining the GPU. Range allocation prefers
the unused tail for streaming and caches failed-fit size bounds, avoiding
repeated scans of full blocks and movement of live metadata during append.
This uses Vulkan's existing buffer-offset model, not a new GPU requirement;
see [Khronos resource creation](https://docs.vulkan.org/spec/latest/chapters/resources.html)
and [descriptor/buffer management](https://docs.vulkan.org/samples/latest/samples/performance/descriptor_management/README.html).

Tightly packed live RGBA8 and supported BC mip data now borrow the source OSG
image bytes directly through the synchronous upload call. Only the required
copy into GPU staging remains. Row order, authored mip levels, sRGB encoding
and source bounds checks are preserved. Padded rows, channel conversions and
unsupported device compression retain the checked conversion fallback.
Device format capabilities are cached at initialization instead of repeatedly
querying the driver for each texture decision and upload.

Rig/morph arrays marked with dynamic/streaming VBO usage enter the retained
native mesh stream on their first import. They no longer first populate the
canonical static cache and then reimport/fork on animation. Stream imports
also skip discarded CPU asset normal/bounds sidecars, reserve index capacity
before emission, and compute the normalization reciprocal once per vertex.
Every visible draw is still prepared; no visibility or quality reduction and
no arbitrary asset omission is used to hide preparation work.

F3 now retains the worst preparation attempt between text refreshes, including
attempts that could not yet present. Its scene/effects/overlay totals and nested
mesh/texture/target costs describe the same peak attempt, with build/update
counts. Normal slow-frame logging includes those subdivisions for preparation
above 32 ms, rate-limited to once per five seconds. These are existing renderer
diagnostics, not a separate benchmark harness. Buffer ownership, range reuse,
failed-fit invalidation and borrowed texture layouts have regression fixture
sources. C++ frontend checks are allowed; builds, test execution and runtime
verification remain user-operated. Remaining cold image/target creation and
shader compilation can still cost time; eliminating all spikes is unverified.

The residency policy also had a mismatch: its documented cache allowance was
compared against total asset bytes, including currently visible resources. A
large visible scene could keep both caches permanently over their thresholds,
evicting otherwise reusable assets behind the camera after 32 unseen frames.
Charges now mark visible bytes once per preparation attempt, including shared
meshes, multiple cameras and GUI resources. The warm allowance applies above
the current/recent visible working set, with a 256-attempt high-watermark grace
so briefly looking up or at a wall does not collapse it. Combined logical
geometry and texture allowances remain capped at device-scaled ceilings (up to
one quarter and one half of the initial local-memory budget respectively),
leaving room for render targets, staging and driver allocations. Visible assets
are not evicted to enforce those soft cache ceilings. Existing warm fractions
are retained; this corrects their accounting instead of simply raising every
fixed cache limit. Source expiry, multiple touches, active-size changes,
working-set decay and ceiling precedence have regression fixture coverage.

The next playtest still reports 10–20 ms average preparation and occasional
90 ms or longer spikes. Ordinary logs separate two cases: a preparation frame
at 93.85 ms with only 0.53 ms of mesh work and no texture uploads, and another
at 90.35 ms with 25.37 ms of mesh work and 50.09 ms of texture work. Effects
preparation is usually well below 2 ms in those frames; that is CPU time, not
proof of cheap GPU effects. Cold asset bursts and resident-scene overhead
therefore need separate treatment.

Native uniform lookups now use typed slots. Each state graph propagates a
fixed borrowed pointer table once per frame and applies its local bindings in
one visit, retaining OVERRIDE/PROTECTED behavior and live uniform values.
This removes per-draw string searches and repeated walks through parent maps;
it does not clone StateSets or register inherited OSG parents. Arbitrary effect
uniform names keep the general resolver. The uniform cache stores exactly the
43 native slots, reducing each retained state record's footprint.

Hot state, geometry, texture-binding, GUI and light lookups use hash tables.
Their incremental cleanup retains keys rather than iterators and handles
rehashing or external removal safely. Model/view/projection products and normal
matrices are shared within a frame using a flat, epoch-based cache. Its storage
is reused on reset and grows only with the largest simultaneously visible set,
independent of source pointer churn between frames. Cache references are used
only until the next leaf can insert/grow the table. Camera-specific projection
and source matrix identities remain part of the key, and every new frame
recomputes the mutable matrix values.

Particle conversion caches transformed centers, preserves source-index ordering
for equal depths, sorts without stable-sort scratch allocations, avoids zero-
angle quaternion work, packs colors once per particle and exits immediately
when OSG reports an entirely dead pool. Retained GPU capacity and index topology
remain unchanged, but subsequent uploads copy only the live vertex prefix.
Pending updates reuse unsubmitted staging bytes in place, preserving a longer
pending tail when a later update changes only its prefix. A larger replacement
updates both staging ownership and byte count. ABI 10 prevents an older module, which requires full-size
updates, from accepting that new host contract. Float vertex channels also use
one checked bulk read, and byte colors avoid conversion to floats and back.

F3 and normal slow-frame logs include particle conversion/lock-wait time and
native binding/unique-transform counts for the same peak preparation attempt.
Regression fixture sources cover native slot/name equivalence, mutable values,
override rules, frame-cache growth/reset/collisions, hash cleanup cursor
invalidation, byte color/alpha preservation and stable particle ordering.
C++ frontend and source checks are permitted; fixture execution, builds and
runtime performance verification remain user-operated. These changes do not
prove the remaining spikes are eliminated or the 65 FPS target is met.

The next GPU-focused pass addresses effect attachment traffic and scene shading.
The latest user-operated log included 38 effect composites across the enabled
post-processing techniques. That establishes a large
pass count, not individual GPU durations. Color-only effect outputs previously
always used LOAD, including passes replacing the entire viewport. The source
pass now records whether its vertex stage is the generated fullscreen stage;
compiled fragment SPIR-V is checked for kill, termination, demotion and sample
mask operations. Only proven fullscreen replacements use a compatible
DONT_CARE-load render pass. Custom vertex stages and discarding effects retain
LOAD, preserving partial-region padding, persistent named targets and scratch
history. Builtin depth merging and exposure passes use the same overwrite path.
Attachment stores and read/write synchronization remain intact. ABI 11 rejects
modules built before the new pass contract. This follows Khronos guidance on
[avoiding unnecessary attachment loads](https://docs.vulkan.org/samples/latest/samples/performance/render_passes/README.html).

Surfaces without alpha testing or a clip plane select a dedicated shader
specialization with every discard path eliminated. This allows early depth
rejection of hidden opaque fragments without changing source draw order,
terrain blending, depth comparisons or reflection clipping. Pipeline keys also
specialize normal output to the actual target attachments: color-only targets
and the window no longer compute fragment normals for an unused output. Water
still computes its Fresnel normal, and effects requesting scene normals retain
the existing precision and MRT behavior. Vertex lighting skips specular work
when the material or light has no specular contribution; finite-radius lights
are rejected before square-root and shading-data work. Classic attenuation
retains its unlimited range. Draw distance, effect resolution, sample counts,
formats and user settings are unchanged.

Regression fixture sources cover discard/demotion/termination/sample masking,
malformed coverage metadata, and generated versus custom vertex stages. Static
C++ frontend checks and source review are permitted; shader compilation, builds,
fixture execution and GPU performance verification remain user-operated. These
changes do not establish that post-processing overhead is halved or that the
maximum-distance 65 FPS target is achieved.

The following GPU pass removes the final scratch-image store/read and fullscreen
resolve when the last effect uses the generated vertex stage, covers the viewport,
and does not observe framebuffer coordinates, front-facing state or signed Y
derivatives. Such effects render directly into the window. Other effects retain
their offscreen resolve so changing viewport orientation cannot change their
behavior. Final scratch allocation and initialization are skipped on the direct
path. ABI 13 includes native shadow receivers, retained projection coefficients,
and per-pass depth direction in addition to the effect-stage metadata.

Ordinary target writes now synchronize with fragment consumers rather than also
stalling vertices. Reflected vertex texture reads use a conservative dependency at
the consumer, including when they read persistent history from a previous frame.
Color-only passes avoid a duplicate global external dependency, and color/depth
dependencies are separated so unrelated color stores do not stall early depth
tests. An outgoing producer-subpass dependency also replaces the separate color
and normals barrier commands after every offscreen pass. This follows the Khronos
[pipeline-barrier guidance](https://docs.vulkan.org/samples/latest/samples/performance/pipeline_barriers/README.html).
The normal attachment uses RGBA16F, with a checked RGBA32F fallback. The former
RGB10A2 optimization could clamp additive terrain intermediates and has been
removed. Devices lacking a blendable/filterable floating normal format skip
effects requiring that input with a diagnostic instead of corrupting their
normals. Effect resolutions, sample counts, ordering and saved settings are
preserved.
The custom screen-space shadow effect and its launcher controls have been
removed. Its shader asset is no longer installed, and old saved-chain entries
are migrated out while preserving the user's other effects.

Native water previously blended only its Fresnel reflection, leaving transmission
unchanged at every depth. It now snapshots depth on the GPU once before the first
water draw in a view and reconstructs optical thickness along the viewing ray.
Continuous Beer-Lambert absorption is calibrated to `Water_World_Alpha` at a
128-unit optical depth (roughly an actor's height). Its default `.75` produces
25% transmission at that depth and 6.25% at twice that depth, before reflection.
The former 1250-unit attenuation distance left the same column about 90% clear.
The opacity-to-extinction logarithm runs in the vertex stage, keeping the
fragment cost unchanged. Ambient-lit body color increases with depth; shallow
shores remain clear and reflection distortion fades near the shore. Straight-alpha
composition combines absorption and reflection with the existing scene color,
avoiding a color snapshot or another scene traversal. Water resumes with LOAD for
both depth and color; weapon-depth preservation retains its separate clear-depth
semantics. Views without water allocate no snapshot and window passes without
water retain their discard-depth store policy. Frontend checks and regression
fixture sources cover presentation-sensitive SPIR-V and long-distance depth
reconstruction. Shader builds, fixture execution and GPU performance/visual
verification remain user-operated; these source changes do not establish a
particular FPS or prove that all post-processing overhead has been removed.

Wider-FOV work now resolves texture bindings, UV transforms, face conventions,
and decoded light-set selection once per state graph per frame, alongside the
existing material cache. Mesh transforms and per-view clipping stay per leaf;
animated uniforms and textures are still refreshed each frame. No frustum or
draw-distance reduction is applied. Meshes with at most 65536 vertices use
16-bit GPU indices, packed directly into mapped staging ranges with four-byte
copy padding. Larger meshes keep 32-bit indices; updates preserve the chosen
width. Vertex slices align to the full vertex stride so page bindings can be
reused through base-vertex/first-index offsets, and unchanged fog constants are
not pushed again. Submission order, coplanar passes and transparency ordering
are preserved. Unlit vertex paths omit unused view/normal work when normal
output is disabled. Static frontend and shader syntax checks cover these
changes; source regression fixtures cover index boundaries, padding and arena
stride alignment. FOV-specific frame-time improvements require user playtesting.

Scene and reflection passes now retain reverse-Z through matrix composition,
depth clears, ordered comparisons, sky/water limits, distortion and OMWFX input
reconstruction. Authored reverse matrices bypass the forward-depth conversion
entirely. Shadow caster passes keep their original forward-depth convention.
First-person depth merging uses retained projection coefficients rather than
recovering a projection from rounded model/view products. This addresses a
depth-precision problem that can amplify distant SSAO reconstruction artifacts;
the source change does not establish visual parity for every AO implementation.
Native UV-based linear-depth and position helpers read raw reverse depth
directly, avoiding a lossy `1 - depth` round trip in the compatibility API.
The public normalized-depth helpers keep their established return convention.
The bundled linear bloom shader no longer names variables `sample`, a reserved
word in native GLSL. Explicit `(add, one, zero)` effect passes are accepted as
replacement, including temporal AO passes; other attachment blend equations,
compute passes still require implementation.

The launcher Enhanced tab exposes the original `[Shadows]` settings: enable,
actor/player/object/terrain casters, indoor shadows, soft filtering, resolution,
cascade count and distance. They persist in normal `settings.cfg`, independently
of the removed screen-space effect. OpenGL keeps its existing implementation.
Vulkan now consumes OpenMW's existing cascade cameras, source caster masks,
view-to-shadow/valid-region matrices, fade distances, normal offset and raster
bias. It samples native depth attachments with PCF, including an optional spiral
filter. First-four-cascade coordinates are computed per vertex, and receivers
wholly beyond shadow distance use an unshadowed shader variant. Frame descriptor
and CPU shadow-state caches reuse storage. The OSG shadow debug HUD remains an
OpenGL-only feature because it substitutes color images for depth maps. Native
shadowing has not yet received a GPU playtest; exact soft-filter parity and
debug overlays remain unfinished. Static checks include the installed clouds,
XE SSAO and Zesterer SSAO sources, shader-stage interfaces, and source regression
fixtures for replacement blending and reverse-depth precision.

### Lighting, shadow, upscaling and culling additions (backend ABI 24)

- **wareya PBR** (`pbrwareya.glsl`, credits in `PBR-CREDITS.md`): with
  `[Shaders] pbr lighting model = wareya` every lit surface goes through the
  PBR shader. Parallax occlusion and self-shadowing apply to normal-height maps
  (instance flag `PbrFlagParallax`, scene feature `ParallaxOcclusion`). Push
  constants are exactly 128 bytes; `SceneEnvironment` carries `mViewUp`,
  `mFeatures` and `mDepthProjection`.
- **Terrain blending** (screen-space): the frame driver orders the window view
  as terrain base, terrain layer bins, blend-eligible statics, then everything
  else. The backend snapshots colour and depth (data set bindings 13–14) before
  the first blended draw. The shader blends by height above the terrain along
  world up.
- **Point-light shadows**: one box cull per shadowed light (camera
  `PointShadowCamera`), six face lists into a 6×4-face atlas (binding 11, UBO
  binding 12). Slots are stable, with a 0.3 s fade, a view-frustum candidate
  filter and 1.5× hysteresis.
- **Directional shadows**: a caster extrusion cap plane in
  `MWShadowTechnique`, small-caster culling in the frame driver, and
  weather-driven penumbra/strength (`ShadowSet::mPenumbra/mStrength`). The
  earlier temporal shadow reuse was removed.
- **FSR 3.1** (`extern/fidelityfx`, `OPENMW_VULKAN_FSR`): the scene renders
  into the bottom-left render-size region with clip-space jitter.
  `fsrprepare.comp` writes top-down depth and camera-only motion vectors; FFX
  upscales into the swapchain before interface passes. Frame generation
  interpolates the finished frame, including the UI, into a second acquired
  swapchain image that is presented first.
- **GPU occlusion culling**: the software masked occlusion rasterizer is no
  longer used with Vulkan. The window scene pass has `Pass::mOcclusionTag`;
  `occlusiondepth.comp` reduces its depth to roughly 240 columns of
  farthest-view-distance tiles in host-visible memory. These are read back
  after the frame fence (`Backend::takeOcclusionDepth`) and published through
  `SceneUtil::GpuOcclusionFeed`. `OcclusionCuller` in GPU mode tests occludee
  bounds against the published tiles in the view that produced them. Its margin
  grows with camera movement since that frame, and anything off-screen in that
  view stays visible. Interiors are tested as well.

## Backend architecture

Use the native Vulkan implementation behind API-independent rendering
contracts. Keep Vulkan types and calls inside its dynamically loaded module;
the game executable must remain able to start OpenGL without a Vulkan loader.
Creation and destruction use paired, versioned, same-build module entry points.
Shared game and MyGUI singletons remain owned by the executable and its shared
services rather than duplicated inside renderer modules.

VSG and the existing vsgopenmw fork remain references for specific algorithms
or reusable code. They are not required dependencies of the native module.
Review licenses and compatibility before reusing external implementations.

```text
Gameplay and Lua
       |
Shared world, animation, camera, asset, and effect services
       |
Persistent resources and batched scene updates
       |
       +-- OSG OpenGL renderer
       |
       +-- Native Vulkan renderer
```

The CPU owns authoritative game transforms, animation state, root motion,
text-key events, and collision inputs. Workers publish immutable asset/pose
results. Rendering consumes stable frame data and retains resources through
GPU completion. Backend handles never enter saves.

OSG math types can remain in game code during migration. OSG graphics objects,
GL names, and Vulkan handles must not cross the final shared rendering API.
Avoid rebuilding or converting the complete OSG scene into Vulkan each frame.

## Work packages

Each package includes source changes and functional acceptance. Small vertical
slices preserve working OpenGL behavior while Vulkan integration progresses.

| Package | Changes and principal locations | Completion condition |
| --- | --- | --- |
| P01 Renderer integration inventory | Audit dependencies in engine, world, animation, GUI, maps, Lua, assets, and tools; track the concrete migration callers | Every operational graphics dependency has an owner and migration path |
| P02 Shared contracts and module loading | `components/render/`, root/component/app CMake; typed handles, resource ownership, device capabilities, versioned module loading | OpenGL-only builds require no Vulkan SDK or loader; expired handles cannot name reused assets |
| P03 OpenGL adaptation | `engine.*`, `mwrender/opengl/`, `renderingmanager.*`, world services | Route frame lifecycle through the interface with existing simulation, Lua, focus-query, rendering, and shutdown order preserved |
| P04 Vulkan initialization and presentation | `mwrender/vulkan/`, SDL window/input services | Select the intended device; create/present/recreate the surface; handle high DPI, minimization, failure, and shutdown |
| P05 Shared assets and collision | `components/nif/`, `nifosg/`, `resource/`, `nifbullet/`, new shared asset descriptions | Preserve geometry, materials, controllers, bounds, image formats, and NIF/non-NIF collision without requiring GL rendering |
| P06 GPU resources and streaming | Vulkan memory, upload, residency, and frame services | Persistent resources, batched uploads, cancellation, bounded queues, and safe release under cell streaming |
| P07 Shaders and material pipelines | `files/shaders/vulkan/`, shared shader libraries and Vulkan pipeline services | Explicit resource layouts and supported material pipelines preserve existing material contributions and projection conventions |
| P08 World objects and cameras | `mwworld/refdata.*`, `worldimp.*`, `scene.*`, `cellpreloader.*`, `mwbase/world.hpp`, mwrender objects/cameras | Stable render handles preserve activation, move/rotate/scale, enable/delete, cell transfer, picking, and camera behavior |
| P09 Actors animation and particles | mwrender animation/actor/NPC/creature/weapon/ESM4 code; shared controllers/skeleton/rig/morph code | Correct pose, blending, root motion, text keys, equipment attachments, particles, and conservative animated bounds |
| P10 Terrain paging and visibility | `components/terrain/`, land/terrain storage, object paging, groundcover, occlusion services | Persistent terrain and instance data preserve LOD, seams, layer blending, density, and conservative per-view visibility |
| P11 Lighting shadows and atmosphere | shared light/shadow helpers, sky/fog/weather code and shaders | Preserve light selection/attenuation, negative lights, configured shadows, sky/weather, fog, and interior rules |
| P12 GUI video and offscreen views | `components/myguiplatform/`, `mwgui/`, `extern/osg-ffmpeg-videoplayer/`, maps/previews/screenshots | Working menus, text, loading screens, inventory, previews, video, maps, fog of war, save images, and screenshots |
| P13 Transparency and water | water/ripples/transparent passes/distortion/opaque-copy code and shaders | Correct blend ordering, water-separated geometry, reflection/refraction, depth/color snapshots, underwater effects, and distortion |
| P14 OMWFX and Lua compatibility | `components/fx/`, postprocessor/canvas/luminance/scratch code, OMWFX sources and Lua bindings | Preserve effect order, data conventions, uniforms, flags, history, HDR/exposure, controls, and error behavior |
| P15 Stereo and debug rendering | `components/stereo/`, debug drawers, reports and statistics | Independent per-eye visibility and effects; functional debug geometry, modes, and existing diagnostic services |
| P16 Format and service closure | Remaining OSG callers in world, classes, mechanics, GUI, Lua, resource adapters and tools | Preserve supported formats and public behavior; retain OpenCS and existing tools with their current backend |
| P17 Launcher settings and GPU routing | video settings/defaults, options/main, launcher graphics page, GPU selection helpers | Persist renderer choice, support a CLI override, select the actual GPU, report failures, and offer an explicit OpenGL retry |
| P18 Low end code optimization | Scene preparation, batching, memory, lighting, visibility, animation and synchronization | Reuse persistent state, avoid redundant work and bandwidth, and keep optional hardware features optional |
| P19 Dependencies and packaging | CMake, Dockerfiles, cached build scripts, package script, AppRun | Ship the module and shaders with host-driver discovery while preserving normal user config, mods, saves, and OpenGL startup |
| P20 Functional verification | Component/game fixtures, shader validation, image scenarios, CI and package checks | Verify material/scene/UI behavior, synchronization, failure cleanup, streaming, save/load, and shutdown |
| P21 Platform rollout and documentation | Platform dependency/install files, CI, settings/postprocessing/Lua docs, enhanced docs | Linux/AppImage first; advertise other Vulkan platforms only after their functional acceptance |

## Renderer implementation rules

- Keep meshes, textures, materials, and pipeline objects persistent. Apply
  changed instance data in batches rather than allocating objects per draw.
- Use generation-tagged handles and frame-owned references. An unloaded object
  or a canceled background request must not mutate a later resource in its slot.
- Suballocate GPU memory with correct alignment. Separate optimal images from
  linear buffers, honor dedicated allocation requirements, and reclaim ranges
  only after their GPU use has completed.
- Reuse command pools, staging space, descriptor pages, and instance buffers.
  Batch compatible adjacent draws and preserve required transparency order.
- Keep ordinary uploads inside frame submissions. Avoid per-resource queue
  waits and steady-state device-wide idle waits or synchronous GPU readbacks.
- Keep acquisition and frame synchronization separate from presentation
  synchronization. Presentation semaphores belong to swapchain images. See
  [Khronos semaphore lifetime guidance](https://docs.vulkan.org/guide/latest/swapchain_semaphore_reuse.html).
- Begin with compact forward rendering. Allocate normals, scene copies, shadow
  targets, and postprocessing intermediates only when a consumer needs them.
- Preserve conservative visibility and separate main, reflection, shadow,
  stereo, map, and preview view state. Reduce work before deformation and
  submission without suppressing required animation events or attachments.
- Pack and reuse light data. Any clustered-light capacity overflow must have
  defined behavior that preserves illumination and memory safety.
- Compile/cache bounded shader variants and cache material descriptors. Do not
  create pipelines or rewrite identical descriptors on the normal draw path.
- Keep a Vulkan 1.1 baseline. Descriptor indexing, ray tracing, mesh shaders,
  timeline semaphores, synchronization2, dynamic rendering, 16-bit arithmetic,
  and dedicated transfer queues remain optional paths.
- Keep quality and backend selection separate. Preserve materials, view
  distance, effects, resolution, and the user's graphics settings during the
  API migration.

## Compatibility details

Retain VFS precedence, mip levels and compressed textures, color-space and
orientation behavior, UV channels and animation, inherited NIF state,
alpha/culling flags, later-game material support, and supported non-NIF readers.
Existing CPU image decoders may remain import adapters; they must not require
an active OpenGL context for Vulkan resource creation.

Separate animation playback and pose evaluation from drawing. GPU skinning and
morphs must preserve bind poses, normal transforms, equipment replacement,
root motion, attack/cast timing, bone queries, and CPU visual picking semantics.
Do not depend on reading posed geometry back from the GPU for ordinary gameplay.

Preserve Lua camera projections and the documented OMWFX depth, normal, light,
scene-color, per-eye, and temporal inputs. Convert clip depth, viewport
orientation, winding, and image conventions at explicit backend boundaries.
Arbitrary OpenGL shader replacements require a supported translation path or
clear incompatibility diagnostics; filenames do not justify guessed rewrites.

Build an explicit pass planner for effect requirements, attachment lifetimes,
clears, load/store operations, image layouts, barriers, resolves, and history.
Keep effect order and required snapshots. Reuse scratch images only when
lifetimes do not overlap. Retain existing empty-chain and unused-target fixes.

Map and screenshot readbacks are asynchronous. Keep pending resources alive,
and flush map results needed by save serialization without a per-frame wait.
Preserve video decoding and audio scheduling while separating decoded-frame
access from the existing player's OSG texture output.

GPU selection uses stable device identity rather than enumeration position.
Keep Automatic's inherited routing, map the existing PCI choice where Vulkan
properties permit, and use UUIDs where appropriate. A failed explicit Vulkan
selection reports its error and offers a one-run OpenGL retry without silently
rewriting the saved choice.

## Delivery order

The active sequence is P02/P03/P04/P06/P07, followed by P05/P08/P09/P10/P12 to
connect the game world and interface. Complete lighting, water/transparency,
effects, stereo, and format/service compatibility before claiming parity.
P17 exposes Vulkan only when it can run the game. Packaging and functional
fixtures accompany the implementation throughout.

The native module, OpenGL frame adapter, resource contracts, raster pipelines,
resource ownership, static model loading, persistent render scene, module
loading, and packaging source changes are present. Remaining immediate work includes advanced multi-texture materials, groundcover
instancing/wind/stomping, weather-specific drawables, shadows, complete water and
depth-target paths, remaining OMWFX inputs/pass types, stereo/debug/service compatibility, and
remaining native service compatibility. The hidden GL capability context has been
removed from the startup source path. The current color-target, lighting,
sky and particle paths are implemented source changes, not verified parity.
The user confirmed the corrected image in playtesting; the persistent performance
collapse is now traced to cache retirement in the supplied game log. Source
changes remove OSG parent registration from native snapshots, spread retirement
across frames, and remove repeated driver allocations, pipeline rebuilds and CPU
topology conversion; acceptance still requires user playtesting. The visible adapter is transitional; it
must not become a second full-scene conversion or GL framebuffer-copy path.

## Build and runtime handoff

Follow `AGENTS.md`: agents perform static source checks and do not run builds,
Docker builds, packaging, test executables, or runtime checks. The user runs the
existing cached scripts and reports results. Keep `.build/` caches intact.

The development and AppImage scripts enable the experimental module; standalone
CMake builds can use `OPENMW_BUILD_VULKAN_RENDERER=ON`. The module requires
Vulkan development headers/libraries and glslangValidator. OpenGL-only CMake
builds leave the option off and do not require either dependency.

```bash
./enhanced/scripts/build-appimage.sh
APPIMAGE_EXTRACT_AND_RUN=1 .build/dist/OpenMW-Enhanced-x86_64.AppImage --openmw --version
```

The packaged module is `usr/bin/openmw-renderer-vulkan.so` on Linux. Its compiled
basic shaders are installed under `resources/shaders/vulkan/`. Module creation
uses `Render::BackendModule` with an SDL Vulkan window.

For the first visible check, select **Graphics → Renderer → Vulkan
(experimental)** in the launcher, save the settings, and launch the game. The
window title should identify Vulkan. Check the main menu, readable fonts,
loading screen, and a loaded save with camera movement and visible world
geometry. `openmw.log` should contain `Vulkan Renderer: <device name>`.
Appearance will differ while the material and lighting pipelines are incomplete.
Select OpenGL in the launcher to return to the existing renderer. Renderer
changes take effect at the next launch; user mod/configuration/save paths are
unchanged.

For configuration regressions, verify bundled `usr/bin/openmw.cfg` and
`usr/bin/defaults.bin` plus the user's `~/.config/openmw/openmw.cfg` and
`~/.config/openmw/settings.cfg` in startup logs. Keep Bullet threading enabled
by default. A successful version check establishes packaging startup only.
