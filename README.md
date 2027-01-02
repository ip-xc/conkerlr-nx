# conkerlr-nx

<p align="center"><img src="hero.png" alt="Conker NX" width="600"></p>

<p align="center">
  <a href="https://github.com/ip-xc/conkerlr-nx/raw/main/images/preview.mp4"><img src="images/preview.gif" alt="Ending sequence running on a Switch" width="640"></a><br>
  <sub>Ending sequence (spoiler), recorded on a Switch at 960p and 30 fps. Click to download the full clip with sound (30 s, 9 MB).</sub>
</p>

An unofficial port of the original Xbox game **Conker: Live & Reloaded** to the Nintendo Switch, as a homebrew
application (`.nro`). It is not an emulator: the game's x86 code is translated to C++ ahead of time and compiled for
the Switch, and the Xbox kernel, Direct3D 8 and DirectSound are replaced by native code.

> [!IMPORTANT]
> This repository contains **no game files, no code generated from the game and no ready-made NRO**. You need your own
> legally acquired copy of the game, and you build the NRO yourself.

## Status

Work in progress. The single player game starts and is playable in its first area.

| Area | State |
|---|---|
| Intro, main menu, "New Game", prologue | works |
| First area (garden, up to and past the scarecrow) | works |
| Ending sequence, from a late save | plays; about 3 minutes were watched |
| Saving and loading, pause menu | works |
| "Switch Settings" inside the game's own menus | works |
| 480p, 720p, 960p; 30 fps or unlocked | works |
| Frame Generation (30 to 60) | works in the garden |
| Depth of field and glow around lights and lettering | works since v0.2 |
| Uncensored text and voices (separate patch) | text works, voices not checked yet; see [Uncensored](#uncensored-text-and-voices-optional) |
| Everything in between, long sessions | not tested yet |
| Multiplayer | not tested |
| Xbox Live | does not work |
| Reverb, filters, LFO and envelopes of the sound chip | not implemented |

Tested on a real Switch only, no emulator.

## How it works

```
default.xbe ──> xbe_recomp ──> C++ (game/generated) ──┐
                    ▲                                 ├──> devkitA64 ──> conkerlnr.nro
        game/config/game.toml      sdk/ + switch/ ────┘
```

- **Recompilation:** `xbe_recomp` finds the functions in the XBE and writes each one as C++. The game keeps its 32-bit
  addresses inside a reserved 4 GB address space. `game/config/game.toml` tells it where the library functions are and
  where to hook in; it holds names and addresses only.
- **Xbox kernel:** threads, memory, files and synchronisation are reimplemented on top of Horizon (`sdk/runtime/kernel`).
- **Graphics:** Direct3D 8 calls and the push buffers the game writes by itself are translated and drawn with deko3d by a
  render thread of its own. Shaders are built from the game's register combiners and vertex programs when they first
  appear, then kept in `shadercache/` on the SD card.
- **Sound:** DirectSound voices and streams are mixed in software.

## Performance

Measured on a Switch with GPU Boost on, one run each. Whether the console was docked was not recorded.

| Place | Resolution | 30 | Unlocked | Frame Generation |
|---|---|---|---|---|
| Garden | 720p | 30 fps | 59.5 to 60 fps | 30 rendered, 60 shown |
| Garden | 960p | 30 fps | 50 to 58 fps | 30 rendered, 60 shown |
| Ending sequence | 960p | 29.8 fps on average | not measured | not measured |

- The first time an effect appears, its shader is compiled and the picture can stutter. In the ending sequence the first
  run built 51 shaders (5.0 s in total), the second run 7 (0.4 s).
- The heaviest place seen so far is the throne room in the ending: briefly 19 fps.
- A generated frame costs 4.2 to 4.8 ms of GPU time.

What is done for speed: work spread over the three cores available to games, a render thread, a GPU copy of geometry that
does not change, only changed states and constants sent on, compressed render targets, and higher clocks within the
official limits. Each option is explained in [`switch/conkerlnr-settings.toml`](switch/conkerlnr-settings.toml).

## Building

The steps are for Windows and PowerShell, in the root of the repository.

### 1. Tools

- **Visual Studio Build Tools** (2022 or later) with "Desktop development with C++" and "C++ Clang tools for Windows", for
  the recompiler.
- **devkitPro** in MSYS2 (`C:\msys64` or `C:\devkitPro\msys2`) with `switch-dev deko3d uam switch-zlib switch-libzstd
  switch-libexpat`, and MSYS2's own `cmake ninja bison flex` (not the `ucrt64` ones).
- **Python 3**.

All other libraries are in `third_party/`; there are no submodules.

### 2. The game

Put the contents of your own disc into `game/assets/`, with `default.xbe` directly inside. A junction to a folder elsewhere
works too. The configuration belongs to the executable with title ID `4D530051` and XDK 5849; other versions have other
addresses. Never commit these files.

### 3. Recompiler and recompile

```powershell
& $env:ComSpec /c tools\build_tools.cmd
```

```powershell
.\recompile.ps1
```

This writes the C++ to `game/generated/`, which is not to be committed either. Do not run `xbe_symbols` over
`game/config/game.toml`: it would remove the entries marked `# by hand`.

### 4. The NRO

```powershell
.\bauen.ps1
```

The result is `build-switch/conkerlnr.nro`. `-NurHost` compiles only the runtime and the Switch layer as a quick check,
`-Jobs 6` lowers the number of parallel jobs if the compiler runs out of memory, `-Verbose_Log` logs everything.

## Installing

For a Switch with Atmosphère. Folders on the SD card:

```
sdmc:/switch/conkerlnr/
├── conkerlnr.nro
├── conkerlnr-settings.toml     optional, from switch/
├── game/
│   ├── default.xbe
│   └── ...                     all other files and folders of the disc
└── lsfg/
    └── Lossless.dll            optional, for Frame Generation
```

- Start the Homebrew Menu in place of an installed game (hold **R** while starting it). The applet mode of the album does
  not have enough memory.
- Saves are in `hdd/`, logs in `logs/`, compiled shaders in `shadercache/`, all beside the NRO.
- An update replaces only `conkerlnr.nro`.
- **Frame Generation** needs `Lossless.dll` from your own copy of Lossless Scaling (tested with 3.2.2). The first time it
  is switched on, its shaders take about 9 s to build. Neither the DLL nor anything made from it is part of this
  repository, and it must not be added.

## Uncensored text and voices (optional)

The Xbox version hides swear words behind symbols and a bleep. The
[Decensor patch](https://github.com/nastys/conker-live-and-reloaded-decensor) by nastys restores many of them, and it works with
this port without a new NRO, because it only replaces data files. It is made from files of the game, so it is **not part of this
repository or its releases**: get it from nastys' [releases](https://github.com/nastys/conker-live-and-reloaded-decensor/releases)
(tested with 0.37).

1. Close the game and keep a copy of the original files: `dvddata/aid/text/` and, from `dvddata/Audio/`, `cut_general.xwb`,
   `cut_spooky.xwb`, `cut_ugabuga.xwb`, `cut_windy.xwb` and `m_sloprano_lp.xwb`.
2. Copy the patch's `dvddata` folder over `sdmc:/switch/conkerlnr/game/dvddata` and replace the files.
3. The game keeps copies of some sounds. If `sdmc:/switch/conkerlnr/hdd/Z/Audio/m_sloprano_lp.xwb` exists, replace it with the
   patch's file of the same name. This stands in for the patch's note about the Xbox's `X:` partition, which stayed empty here.

To undo it, put the original files back in all of these places.

| What | State with 0.37 |
|---|---|
| Text in English, French, Italian and Spanish | uncensored; seen in the game in English. German is not included |
| Voices in Windy, Spooky, Uga Buga and `cut_general` | replaced by the patch, no bleep left in the files; not yet checked by ear in this port |
| The Great Mighty Poo song | replaced by the patch; not yet checked in this port |
| First area, Barn Boys, Bats Tower, Heist, It's War, some short lines | **still bleeped**: the patch has no voices for them yet |

So a line can be uncensored on screen and still bleep, like the gargoyle's in the first area.

## Controls

By position, as on an Xbox controller:

| Xbox | Switch |
|---|---|
| A / B / X / Y | B / A / Y / X |
| Left / right trigger | L / R |
| White / black button | ZL / ZR |
| Start / Back | + / − |
| Sticks, D-pad | the same |

Button Layout "Nintendo" assigns A, B, X and Y by letter instead. Hold **+** and **−** for 3 seconds to show or hide the
FPS counter.

## Settings

### In the game

Main menu or pause menu, Options, **Switch Settings**:

| Page | Setting | Values |
|---|---|---|
| Display | Aspect Ratio | 4:3, Stretched |
| Display | Frame Rate | 30, Unlocked (60 at most) |
| Display | Frame Generation | Off, 2x (the game itself then runs at 30 fps at most) |
| Performance | Resolution | 480p, 720p, 960p |
| Performance | GPU Boost | Off, On (460 instead of 307 MHz in handheld mode) |
| Performance | Fast Vertex Copy, Reuse Constants | Off, On |
| Performance | Geometry Cache, State Tracking, Partial Constants | Off, On (after a restart) |
| Performance | Reset | back to the defaults |
| Controls | Button Layout | Xbox, Nintendo |

### Settings file

`conkerlnr-settings.toml` has a comment for every key. The most important ones, as shipped:

| Key | Value | Meaning |
|---|---|---|
| `render_scale` | `2` | 1 = 480p, 1.5 = 720p, 2 = 960p |
| `aspect_ratio` | `"4:3"` | or `"stretched"` |
| `fps_cap` | `30` | 0 = none |
| `xbox_720p` | `false` | true: the game believes the TV is a 720p set |
| `cpu_mhz` | `1785` | 0 = leave the clock alone, needed with sys-clk or Horizon OC |
| `gpu_boost` | `true` | see above |
| `frame_generation` | `false` | see above |
| `fps_counter` | `true` | counter at the top of the picture |

## Known issues

- Stutter when an effect is seen for the first time (shader compilation).
- "Stretched" shows the 4:3 picture over the whole screen, so everything looks wider.
- The round wipe that opens a level has a white area around it instead of a black one.
- The strength of glow and depth of field has not been compared with an Xbox. At the edges of blurred pictures the port deliberately
  repeats the outermost pixels instead of using the border colour the game leaves set.

## Debugging

- `logs/conkerlnr.log`: a `perf:` line every 10 s with frame times, GPU time and draw calls.
- `logs/hang.txt`: the state of all threads if no picture appears for 8 s.
- Empty files beside the NRO switch on extra log output: `gpudiag` (most expensive draws), `uvdiag` (texture coordinates),
  `randdiag` (texture borders, draws that read the depth buffer). Delete them afterwards.

## Repository layout

| Folder | Contents |
|---|---|
| `game/config` | the recompiler's input: addresses, calling conventions, hooks |
| `game/src` | hooks and the "Switch Settings" menu |
| `sdk` | XboxXBE-Recomp: recompiler and runtime (kernel, Direct3D 8, DirectSound), with changes for this game |
| `switch` | the Switch layer: deko3d renderer, sound, input, clocks, Frame Generation |
| `third_party` | libraries, each with its own licence |
| `tools` | build scripts, save signing, git hooks |

`git config core.hooksPath tools/git-hooks` switches on hooks that refuse game files, generated code, executables and
`Lossless.dll` in commits and pushes.

## Credits

- [XboxXBE-Recomp](https://github.com/TGP482/XboxXBE-Recomp) by TGP482: recompiler and runtime.
- [mvp-nx](https://github.com/xsaja/mvp-nx) by xsaja: the Switch layer and deko3d renderer underneath. It in turn
  names ChanseyIsTheBest, maddog847, gerisson1996, RanggaCasper, StevensND, R-drg and others.
- [fable-nx](https://github.com/ip-xc/fable-nx): the state of the framework this port was set up from, and the model for this
  README. Comments marked `FABLE` and references to `GRAPHICSMODS.md` in the code come from there.
- Frame Generation: `lsfg-deko3d` by PalindromicBreadLoaf (Dolphin-NX), and the GPU side from
  [NetherSX2_nx](https://github.com/NaGaa95/NetherSX2_nx).
- [deko3d](https://github.com/devkitPro/deko3d) and [uam](https://github.com/devkitPro/uam) by fincs,
  [libnx](https://github.com/switchbrew/libnx), [devkitPro](https://devkitpro.org/).
- glslang, SPIRV-Cross and Vulkan-Headers (Khronos Group), Zydis, toml++, Dear ImGui, SDL, zstd, expat, zlib.
- [Decensor patch](https://github.com/nastys/conker-live-and-reloaded-decensor) by nastys: uncensored text and voices, not included
  here.

## License

GPL-3.0, see [LICENSE](LICENSE), inherited from mvp-nx. `sdk/` is based on MIT-licensed code (`sdk/LICENSE`), and third party
parts keep their own licences ([THIRD_PARTY.txt](THIRD_PARTY.txt) and the folders in `third_party/`).

<sub>Conker: Live & Reloaded, its characters and its content belong to their respective owners. This is an unofficial fan project,
not affiliated with or endorsed by Microsoft, Rare or Nintendo. An NRO you build contains code translated from your copy of the
game: do not distribute it.</sub>
