# meshoptimizer (vendored subset)

| Component | Licence | Licence file |
|---|---|---|
| meshoptimizer v1.3 by Arseny Kapoulkine, <https://github.com/zeux/meshoptimizer>, tag `v1.3`, commit `9e1f07b159d3cb777f1c67ed31fc11fd117986f4` | MIT, Copyright (c) 2016-2026 Arseny Kapoulkine | `LICENSE.md` (verbatim from upstream) |

The files under `src/` are copied verbatim, without modification, from the
upstream release archive
<https://github.com/zeux/meshoptimizer/archive/refs/tags/v1.3.tar.gz>
(SHA-256 `ca4f47d451201593904b9e3067fa54b65db94bc34ab5173864950862b748a145`).
Only the translation units the Vulkan mesh converter needs are kept:

- `meshoptimizer.h`
- `allocator.cpp`
- `vcacheoptimizer.cpp` (`meshopt_optimizeVertexCache`)
- `overdrawoptimizer.cpp` (`meshopt_optimizeOverdraw`)
- `vfetchoptimizer.cpp` (`meshopt_optimizeVertexFetch`)
- `indexanalyzer.cpp` (`meshopt_analyzeVertexCache`, unit tests and diagnostics)

The sources are vendored so offline, AppImage and makepkg builds need no
network access. To update, replace these files from a new release and bump
`MeshCacheFormatVersion` in `components/renderassets/meshcache.hpp`, since the
optimiser output (and therefore every cached mesh) may change.
