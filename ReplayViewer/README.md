# Replay viewer

An addition to Guild Wars Map Browser, kept in this one folder: reading a recording of a Guild Wars PvE session
(a `.gwrec` file written by GWToolbox++'s replay recorder) so that it can be watched on the map, forward and
backward. Nothing here is drawn yet: this folder holds how a recording is read and what the world's state is at a
time.

The rest of the repository is Jonathan Bjørn Greve's Guild Wars Map Browser
(https://github.com/Jonathan-Greve/GuildWarsMapBrowser), under its `LICENSE.txt`.

## Building with Visual Studio 2022

The project file asks for the v145 toolset (Visual Studio 2026). `build.ps1` builds the whole solution with the
newest toolset that is installed, given to MSBuild on its command line, and changes no file:

    powershell -ExecutionPolicy Bypass -File ReplayViewer\build.ps1

It finds MSBuild with `vswhere`, and builds Release for x86 as the main README advises (`-Configuration` and
`-Platform` choose another, `-Log <file>` keeps MSBuild's log). In Visual Studio 2022's own window the solution
only builds once it is retargeted to the installed toolset, which rewrites `GuildWarsMapBrowser.vcxproj`: build
with the script, or keep that change out of a commit.

## The recording's reader: copied from GWToolbox++

`Toolbox/` is a copy, byte for byte, of the files of GWToolbox++ that define a recording: its layout, read and
written (`ReplayFile`), the names of the server's messages it reads (`ReplayMessages`), and the world model that
folds those messages (`ReplayState`). They stand on the C++ standard library alone.

- Where from: https://github.com/QuarkyUp/GWToolboxpp, branch `pve-replay` (a fork of
  https://github.com/gwdevhub/GWToolboxpp), at the commit `copy-reader.ps1` names.
- **They are never edited here.** A change is made in GWToolbox++, where the recorder writes the format, then
  copied: set the new commit in `copy-reader.ps1` and run

      powershell -ExecutionPolicy Bypass -File ReplayViewer\copy-reader.ps1 -Toolbox <path to a GWToolbox++ clone>

  With `-Check` it copies nothing and only says whether each file here is the one of that commit (by git's blob
  id, which is the same whether a checkout wrote LF or CRLF line ends).
- Their licence is GWToolbox++'s, the MIT License, copied as `Toolbox/LICENSE`: "Copyright (c) 2024 Guild Wars
  Dev Hub", with the permission notice that file holds, which goes with every copy of them.

## The tracks: the world's state at a time

`Tracks.h` and `Tracks.cpp` (plain C++ on the standard library and the reader; no window, no renderer, no Gw.dat).
`ReplayTracks::Recording::Open` reads a recording once and sorts what it holds into tracks, a chapter (a map) at a
time. After that:

- `Chapters()`: each map's file id, its row, the times it spans, when its load ended;
- `At(time)`: the state at that time: the chapter, each agent present (what it is, its place, height, facing,
  clip and phase, health, energy, cast, effects), the props' and gadgets' states, the recorder's camera;
- `Events(from, to)`: the moments that leave no state (notices, effects played, numbers, projectiles).

`At` is a function of the file and the time and of nothing else: no cursor, nothing applied by a query, the same
answer whatever was asked before. Going backward costs what going forward costs.

Between two samples a value follows the game client's own rule where one is known (a walk along its legs on the
agents' clock, a clip's phase from its recorded start and scale, an effect's end on the agents' clock) and a
stopgap where none is yet: the agents' clock between two ticks runs at the recording's rate up to the next tick;
a height between two samples is their straight line; a facing, the camera and the effects shown on a body are held
from their latest sample (the camera before a chapter's first sample is that sample's).

## The check

`TracksCheck.vcxproj` is a console program in the solution, built with the rest. It needs no window and no Gw.dat,
and exits with 1 on any mismatch.

    Release\TracksCheck.exe --self-test <folder>
    Release\TracksCheck.exe <recording.gwrec>

The self-test writes a recording with the reader's own writer and checks every track against values worked out by
hand, forward and backward. On a recording it prints the reader's totals by entry kind (the same lines as
GWToolbox++'s `replay_check --sizes`), finds each sampled entry again in the tracks at its own time, compares the
state with GWToolbox++'s world model at sampled times, asks the same times shuffled and backward for byte-identical
answers, and times a backward sweep at 60 states a second.
