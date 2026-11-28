# Replay

An addition to Guild Wars Map Browser, kept in this one folder: reading a recording of a Guild Wars PvE session
(a `.gwrec` file written by GWToolbox++'s replay recorder) so that it can be watched on the map, forward and
backward. Nothing here is drawn yet: this folder holds how a recording is read and what the world's state is at a
time.

The rest of the repository is Jonathan Bjørn Greve's Guild Wars Map Browser
(https://github.com/Jonathan-Greve/GuildWarsMapBrowser), under its `LICENSE.txt`.

## Building with Visual Studio 2022

The project file asks for the v145 toolset (Visual Studio 2026). `build.ps1` builds the whole solution with the
newest toolset that is installed, given to MSBuild on its command line, and changes no file:

    powershell -ExecutionPolicy Bypass -File Replay\build.ps1

It finds MSBuild with `vswhere`, and builds Release for x86 as the main README advises (`-Configuration` and
`-Platform` choose another, `-Log <file>` keeps MSBuild's log). Opening the solution in Visual Studio 2022 works
too: answer no when it offers to retarget the projects, and pick the installed toolset in the project's properties.

## The recording's reader: copied from GWToolbox++

`Toolbox/` is a copy, byte for byte, of the files of GWToolbox++ that define a recording: its layout, read and
written (`ReplayFile`), the names of the server's messages it reads (`ReplayMessages`), and the world model that
folds those messages (`ReplayState`). They stand on the C++ standard library alone.

- Where from: https://github.com/QuarkyUp/GWToolboxpp, branch `pve-replay` (a fork of
  https://github.com/gwdevhub/GWToolboxpp), at the commit `copy-reader.ps1` names.
- **They are never edited here.** A change is made in GWToolbox++, where the recorder writes the format, then
  copied: set the new commit in `copy-reader.ps1` and run

      powershell -ExecutionPolicy Bypass -File Replay\copy-reader.ps1 -Toolbox <path to a GWToolbox++ clone>

  With `-Check` it copies nothing and only says whether each file here is the one of that commit (by git's blob
  id, which is the same whether a checkout wrote LF or CRLF line ends).
- Their licence is GWToolbox++'s, the MIT License, copied as `Toolbox/LICENSE`: "Copyright (c) 2024 Guild Wars
  Dev Hub", with the permission notice that file holds, which goes with every copy of them.
