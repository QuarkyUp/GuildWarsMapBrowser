# Replay viewer

An addition to Guild Wars Map Browser, kept in this one folder: watching a recording of a Guild Wars PvE session
(a `.gwrec` file written by GWToolbox++'s replay recorder) on its map, forward and backward. It reads the
watcher's own `Gw.dat` and the recording, nothing else.

The rest of the repository is Jonathan Bjørn Greve's Guild Wars Map Browser
(https://github.com/Jonathan-Greve/GuildWarsMapBrowser), under its `LICENSE.txt`.

## Watching a recording

    Release\GuildWarsMapBrowser.exe --replay <path to Gw.dat> <recording.gwrec>

Started so, the program is the replay viewer: it loads the map the recording names (found by its file id in the
archive's own table: the archive is not scanned), draws each NPC's, gadget's and item's own body and a marker
for every other agent, and shows a time bar instead of the browser's panels. Started without `--replay` it is the
map browser, unchanged. The game may run beside it: the archive is opened shared, and the picture is drawn whether or not the
window is in front.

- The time bar: play and pause (Space), the speed (x 0.25 to x 4, and the same backward; Up and Down step
  through them), the time, a bar to scrub on which each chapter's start is a white line and its load a yellow
  span, Left and Right for 5 s back and forth.
- One replay clock gives every frame: the tracks' time and the map's own (water, shore, sky). Paused, nothing of
  the replay moves; backward, all of it runs in reverse. Both ends of the recording hold the clock, and it waits
  while a map loads.
- The camera is the map browser's free one (W A S D Q E, the right mouse button held to look; the keys act only
  while the window is in front), first placed where the recorder's camera was. "Recorder's camera" follows the
  camera the recording holds (its position and its target; the recorded field of view is not applied yet).
- An NPC, a gadget (a signpost, a chest, a shrine) and an item on the ground each stand as their own body: the
  model file the agent's row in the recording names (for an NPC the files of message 87 when its row's model is a
  composite, the row's model file else; for a gadget its class's model file; for an item its row's), found by its
  file id, read by the map browser's own parsers and drawn as stored, with no clip yet: at the agent's place, at
  its recorded height (else on the map's ground), turned to its facing, at the row's scale (an NPC's and a
  gadget's are percents; an item is drawn at its stored size). A chapter's bodies load with its map, and the
  clock waits meanwhile. "Bodies" on the time bar switches back to a box for every agent.
- A marker is a box by kind: an NPC orange, a player blue, a gadget green, an item yellow, anything else
  magenta, with a white bar on the side it faces when the recording knows its facing. It stands at the recorded
  height when the state holds one, else on the map's ground. Players and agents of no known kind are boxes, and
  so is an NPC, a gadget or an item whose body file the archive lacks, the parser refuses or holds no geometry.
- Stopgaps, until the game client's own rules are read: a body's origin stands at its agent's place and its
  local +z axis is turned onto the facing, as the map places a prop; the files of a composite are each drawn so;
  an item lies as its model is stored; the row's texture file and its colour adjustment, an item's dyes and a
  gadget's state, launch and colour are not applied. A body is lit, shadowed and fogged as the map's props are
  and mirrored in the water with them; it casts no shadow.
- A file the map names that the archive lacks is counted and said on the time bar; a missing terrain texture or
  prop leaves its slot empty and the others stay as they are.

Not drawn yet: clips (a body stands in its stored pose and slides as it walks; a gadget does not open, launch
or change colour), weapons, players' bodies, a body's shadow, effects, projectiles, names, sound.

## Drawing frames with no window

    Release\GuildWarsMapBrowser.exe --replay <Gw.dat> <recording.gwrec> --frames <command file> <output folder>

The same frame code with the window created and never shown, a 1280 x 720 picture, no key read. The command file
holds one command a line (`#` starts a comment) and the program leaves at its end; its log is
`<output folder>\<command file's name>.log`, each line stamped with the seconds since the process began.

- `time <ms>`, `play <speed>`, `pause`, `steps <count> <wall seconds>` (frames driven by the clock's own code),
  `clock` (logs the time it shows);
- `key space|left|right|up|down` and `mouse <x> <y> down|up`: a key press or a mouse button given to the time
  bar through DearImGui's own event queue, no key or mouse of the desktop read;
- `camera free <x> <y> <z> <yaw> <pitch>` (the map's space, degrees), `camera recorder`, `markers on|off`,
  `bodies on|off`, `mirror on|off` (bodies in the water's mirror pass), `props on|off`, `water on|off` (the
  map's water and its mirror pass, within one map), `only <agent>` (no other agent is drawn; 0 for all again);
- `hide <file id>`, `hidemod <modulus> <remainder>`, `keeponly <file id>`: file ids taken out of the index before
  a load, which to the loader is an archive without them;
- `shot <png>` (the scene's own render target, before the time bar is drawn), `places <txt>` (each marker's
  place and where it lands in the picture), `heights <txt>` (each recorded height with the ground's under it),
  `standing <txt>` (each body standing, of an NPC, a gadget or an item: its place, its stored box after its
  matrix, and how many pixels of the picking target inside its kind's box's projection and inside its stored
  box's are its own), `rows <txt>` (each NPC row, gadget class and item row of the recording with what the loader
  made of its body files), `cost` (the time the state, the markers and the bodies take a frame), `memory` (the
  process's).

The camera a command or the recording set is set again before the water's mirror pass and before the scene, so
that a picture does not depend on the passes the map browser ran before it.

## The viewer's sources

`Viewer.h` is all the map browser's files see: the calls its frame makes. `Viewer.cpp` holds the replay clock,
the map's load, the markers, the cameras and the time bar; `Bodies.cpp` the bodies: which files a row names, the
loader, a chapter's bodies and where each stands; `Harness.cpp` the command file and what it writes;
`Internal.h` what those three share. They are compiled by the map browser's project, with its precompiled
header.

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
- `RowUses(chapter)`: each NPC row, gadget class and item row the chapter holds, with the most agents that hold
  it at one time (what a viewer loads with the chapter, and how many of each);
- `Events(from, to)`: the moments that leave no state (notices, effects played, numbers, projectiles).

`At` is a function of the file and the time and of nothing else: no cursor, nothing applied by a query, the same
answer whatever was asked before. Going backward costs what going forward costs.

Between two samples a value follows the game client's own rule where one is known (a walk along its legs on the
agents' clock, a clip's phase from its recorded start and scale, an effect's end on the agents' clock) and a
stopgap where none is yet: the agents' clock between two ticks runs at the recording's rate up to the next tick;
a height between two samples is their straight line; a facing, the camera and the effects shown on a body are held
from their latest sample (the camera before a chapter's first sample is that sample's).

`ReplayTracks.vcxproj` builds the reader and the tracks as a static library, which the program and the check
below both link.

## The check

`TracksCheck.vcxproj` is a console program in the solution, built with the rest. It needs no window and no Gw.dat,
and exits with 1 on any mismatch.

    Release\TracksCheck.exe --self-test <folder>
    Release\TracksCheck.exe <recording.gwrec>

The self-test writes a recording with the reader's own writer and checks every track against values worked out by
hand, forward and backward. On a recording it prints the reader's totals by entry kind (the same lines as
GWToolbox++'s `replay_check --sizes`), finds each sampled entry again in the tracks at its own time, compares the
state with GWToolbox++'s world model at sampled times, counts the agents holding each NPC row, gadget class and
item row whenever that number can grow, asks the same times shuffled and backward for byte-identical answers, and
times a backward sweep at 60 states a second.
