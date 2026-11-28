# The Last of Us Remastered — PC port, made into a UWP app (Xbox Developer Mode)

A copy of [ravencaio/tlou-remastered-pc](https://github.com/ravencaio/tlou-remastered-pc) (GPL-2.0),
the native PC port of the PS4 *The Last of Us Remastered* (CUSA00552), with its Windows pieces
(launcher, game start, runtime) rebuilt to run as a UWP app on an Xbox in Developer Mode.

**[Help! — video setup guide](https://njb3300-art.github.io/tlou/help/)** (narrated, with captions) · [HELP.md](HELP.md)

**No game files are in this repository.** You need your own dump of the game and its update 1.11.
Not affiliated with Sony Interactive Entertainment, Naughty Dog or Microsoft.

- **UWP / Xbox:** [`uwp-app/README.md`](uwp-app/README.md): what changed, getting your dump onto
  the console, the **preparation in C++ inside the app** (`prep/`), installing with Device Portal,
  known limits.
- **The original PC port** (still builds and runs as before): [`README-PC.md`](README-PC.md).

## Get a build

Every push to `main` runs **Build TLOU UWP (Xbox Dev Mode)** under Actions. Its artifacts are
`tlou-uwp-package` (the app package, its VCLibs dependency and the signing certificate) and
`stage-kit` (the PC staging tools). To publish a Release, run the workflow from the Actions tab
with a tag such as `tlou-v0.1.0`, or push such a tag.

## Layout

- `gow3_pc/`, `tools/`, `launcher/` - the port, as upstream, plus the UWP build (`GOW3_UWP`):
  `gow3_pc/uwp/` (the runtime as `gow3-runtime.dll`, an SDL3 stand-in, app-container memory calls)
- `uwp-app/` - the UWP app (C++/WinRT): launcher, the game's preparation and host of the runtime
- `prep/` - the game preparation in C++ (a tested port of the Python scripts; also `tlou-prep.exe`)
- `Setup-TLOU-Xbox.cmd` - finds your dump on a PC and sends it to the console (Wi-Fi or USB)
- `Stage-TLOU-Xbox.cmd` - optional: prepares your dump on a PC with Python (`tools/probe_tlou.py --stage`)
- `.github/workflows/build-tlou-uwp.yml` - builds the runtime (MSYS2 CLANG64) and the app (MSVC)
