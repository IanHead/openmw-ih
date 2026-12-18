# AGENTS.md

Scope: entire repository.

This repository is the actual OpenMW fork. Upstream OpenMW source lives at the repository root, and fork-specific tooling lives in `enhanced/`.

## Layout

- OpenMW source files live at repository root.
- `enhanced/`: Docker builds, AppImage packaging, project docs, patch catalog.
- `archlinux/`: forked official Arch PKGBUILD, metadata and provenance.
- `.build/`: generated CMake trees, ccache, AppDir staging, and AppImage output. Never commit it.

## I/O Budget

OpenMW builds and AppImage packaging are very I/O heavy. Keep tool usage scoped so long Codex sessions do not hit `IO quota exceeded`.

- Do not recursively inspect `.build/`, AppImage extraction trees, ccache, Docker cache directories, generated CMake trees, or staged AppDirs unless the user explicitly asks or the exact file is already known.
- Do not run broad repository-wide searches when a narrower path is known. Prefer scoped searches in paths such as `apps/`, `components/`, `files/data/shaders/`, and `enhanced/`.
- Exclude generated and cache directories from searches and file listings.
- Read only the relevant slice of large files or logs. Prefer targeted `sed`, `tail`, or exact-pattern searches over dumping full files.
- Do not rebuild the AppImage just to check a small source edit unless the user asked for a build or runtime verification requires it.
- When building, reuse the existing cached build directories and avoid cleaning `.build/`.
- Keep command output short with `max_output_tokens` or equivalent limits, especially for builds and logs.
- If I/O quota errors appear, stop broad inspection, summarize current state, and ask whether to continue in a fresh session.

## Build

- Configure fork remote: `./enhanced/scripts/setup-openmw-fork.sh --fork-url <fork-url>`
- Fetch upstream: `./enhanced/scripts/sync-openmw-upstream.sh`
- Merge upstream into current fork branch: `./enhanced/scripts/sync-openmw-upstream.sh --merge`
- Build the shipping AppImage (Ubuntu 24.04 toolchain, LTO on by default): `./enhanced/scripts/build-appimage-ubuntu.sh`
- Switch Bullet threading: `./enhanced/scripts/build-appimage-ubuntu.sh --bullet-threading off`
- Legacy Arch Linux builds: `./enhanced/scripts/build-appimage.sh` (AppImage) and `./enhanced/scripts/build-archlinux.sh` (package, run as a normal user). Arch builds can fail to load COLLADA (`.dae`) models because of libxml2 2.15, so don't ship them.

Docker builds must keep host-mounted caches under `.build/` so rebuilds stay fast.
The shipping toolchain is Ubuntu 24.04: its caches and output live under `.build/ubuntu2404/` (AppImage at `.build/ubuntu2404/dist/OpenMW-Enhanced-x86_64.AppImage`). The AppImage must run on Ubuntu 24.04 and newer.
Legacy Arch caches live under `.build/archlinux/`; don't delete either cache tree.

## Compatibility Rules

- The AppImage must be a drop-in replacement for a system OpenMW install.
- It must keep using the user's existing `~/.config/openmw` configuration and mod setup.
- Bundled AppImage config/default files should provide install resources/defaults only; do not redirect normal user config or save paths into the AppImage.
- Bullet threading is enabled by default unless explicitly disabled for testing.

## Verification

After packaging, run:

```bash
APPIMAGE_EXTRACT_AND_RUN=1 .build/ubuntu2404/dist/OpenMW-Enhanced-x86_64.AppImage --openmw --version
```

For config regressions, confirm logs show bundled defaults plus user config, for example:

- `.../usr/bin/openmw.cfg`
- `~/.config/openmw/openmw.cfg`
- `.../usr/bin/defaults.bin`
- `~/.config/openmw/settings.cfg`
