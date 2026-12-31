# Browser replay viewer

Match Ledger's replay, played in a web browser: the same 3D picture, the game's own HUD, sound and camera as the
in-game replay, built from the same C++ with emscripten. A site that keeps players' matches can show one through any
player's eyes, on a page of its own or in a frame on one of its pages.

Nothing the game owns is hosted. The browser reads the viewer's own Paladins install from the local disk; the
server sends only the viewer program and the match's two files.

Status, 2026-12-31: working end to end on desktop Chrome and Firefox on Windows, on its own page and in a frame.

## Contents

- [What the page shows](#what-the-page-shows)
- [How it fits together](#how-it-fits-together)
- [Serving it](#serving-it)
- [Client side](#client-side)
- [Measured performance](#measured-performance)
- [Limits and known gaps](#limits-and-known-gaps)
- [Security and privacy](#security-and-privacy)
- [Building and changing it](#building-and-changing-it)
- [Troubleshooting](#troubleshooting)

## What the page shows

The replay fills the page, with the game's HUD over the picture (team portraits, score, health, abilities, kill
feed, crosshair) and one bar along the foot:

| Control | What it does |
| --- | --- |
| Play / pause button, **Space** | Plays or pauses. |
| Clock and seek bar | Shows `0:25 / 1:45`; click or drag to jump, and the time under the pointer shows while it is over the bar. The bar is the in-game replay's: each kill is a cross on its team's side of the line, larger for the watched player's kills and ringed where they died, with the rounds, pushes and points along it. |
| Speed slider | 0.25x, 0.5x, 1x, 2x or 4x; the mouse wheel over it steps it too. |
| Volume slider | Kept in the page's settings for the next visit; the mouse wheel over it works too. |
| **1** to **0** | Watch players 1 to 10 through their eyes (the numbers on the portraits). |
| **F**, **W A S D**, **Q E**, mouse drag | Leave the eyes and fly a free camera. |
| **-** / **=** (or the keypad's **-** / **+**) | Slower or faster. |
| **Left** / **Right** | Jump back or ahead to the previous or next fight. |

The match opens through the eyes of the player the link names (`?watch=<player id>`), else the recorder's.

A match reaches the page in one of two ways:

- **A link**: `?recording=<url of a .wls>`. The site's page builds it, with `&stats=<url of stats.json>` as its reports
  keep a match's stats apart from the recording.
- **A dropped file**: a match's `.wls`, or a `replay.zip`. A match saved by Match Ledger 5.6.0 or older is a save
  (`.json`) and a recording (`.wls`), dropped together.
- **A live stream**: `?live=<a stream's API address>`, as Match Ledger Live's match page builds it
  (`/api/live/v1/streams/{id}`). The page long-polls its `/file` and queues the bytes; the viewer builds the match
  from them on a worker (`LiveMatch`, see [LiveStreaming.md](LiveStreaming.md)) and opens it at the newest moment,
  playing, a few seconds behind. Reloading starts again from the match's first chunk.

A link's or dropped files are kept in the browser's own storage while they are watched, and go a day later; a live
stream's are not kept.

## How it fits together

| Part | File | Runs on | Job |
| --- | --- | --- | --- |
| Page | `index.html`, `game-folder-page.js` | Browser main thread | Checks WebGPU and isolation, finds the game folder, downloads or takes the match, starts the viewer. |
| Viewer | `matchledger.js`, `matchledger.wasm` | Main thread plus a pool of 16 worker threads | Match Ledger itself: the replay page, the 3D view, the HUD, playback, sound. Draws with WebGPU. |
| Reader | `wolper-reader.js`, `wolper-reader.wasm` | A worker of its own, with its own memory, answering two to four calls side by side: one for every four logical processors | Tempest's game-file reader: package index, meshes, animations, textures, materials, particles, sounds. |
| Broker | `reader-host.js` | A worker | Carries each call from the viewer's memory to the reader's and the answer back. |
| Keeper | `game-folder-keeper.js` | A worker for each module that reads the game folder | Writes the game-file blocks a module keeps (see [Getting the game's files](#getting-the-games-files)). |
| Holder | `game-folder-hold.js` | A shared worker, for every page of the site that loads it: the viewer's own and the one around its frame | Keeps the chosen folder while any of those pages lives, and in Chrome through a reload, so the next replay doesn't ask for it again. |
| Copier | `game-folder-copy.js` | A worker, only when the viewer asked for a copy | Copies the whole game into the browser's storage. |

Why the reader is a separate module: reading a whole match's assets peaks near 2 GB, and WebAssembly memory never
shrinks. In a worker of its own, the reader's memory is freed by ending the worker once it has been idle for 30 s, in
which the last of what it read is kept, and the viewer's own memory never carries it.

Where things live in the browser:

| Path | Backed by | Holds |
| --- | --- | --- |
| `/game` | The picked folder, read-only, or what of it is kept | `ChaosGame/CookedPCConsole` (and its language folders) and the three files read outside it (`DefaultGame.ini`, `MctsInterface.dll`, `Paladins.exe`): 1,654 files. |
| `game-files/` (OPFS, beside the rest) | OPFS | The folder's last listing (`files.txt`), the files' marks (`marks.json`) and every block read from it (`blocks/`), so later visits need no folder; or every file whole (`whole/`, listed in `copied.json`) for a viewer who asked for a copy. |
| `/cache/match-ledger/matches` | Origin private file system (OPFS) | The matches the page was given in the last day, 1 to 4 MB each. Older ones go when a page opens. |
| `/cache/tempest-studio` | OPFS | The reader's own package index, 29 MB. |
| `/cache/settings` | OPFS | Settings, such as the volume. |

What a load makes of the game's files is not kept: it came to 0.8 GB a match and saved about 3 s of a later visit
(until 2026-12-31, in `/cache/match-ledger/tool-cache`, which the viewer now deletes where it finds it).

The 3D view is the in-game Direct3D 11 renderer unchanged, running on a Direct3D 11 layer over WebGPU
(`runtime/src/Web/D3D11`, see its `README.md`). The game's own pixel shaders are translated from DXBC to WGSL in the
browser; the renderer's own HLSL is compiled ahead, at build time. Sound is a small Wwise engine
(`src/Audio/MatchLedgerSoundEngine.*`) that plays the game's sound packages behind the same calls the in-game replay
makes of the game's Wwise, through a mixer of its own on the browser's audio thread (see [Sound](#sound)).

## Serving it

The viewer is static files. `.\build-web.ps1` builds them (needs emsdk and a Rust nightly; see
[Building](#building-and-changing-it)) and stages them in `output\web\matchledger`, with `.br` copies beside them. A
site serves that folder and links its page to a match's file, and to its stats where they are kept apart from it:

```
<viewer>/?recording=<url of recording.wls>&watch=<player id>
<viewer>/?stats=<url of stats.json>&recording=<url of recording.wls>&watch=<player id>
```

The viewer's threads need its page to be cross-origin isolated, and a frame is only isolated when the page around it
is too, so a site that holds the viewer in a frame sends that page isolated as well (`Cross-Origin-Opener-Policy:
same-origin` and `Cross-Origin-Embedder-Policy: require-corp`). `credentialless` is not enough: Safari doesn't know it
and then never isolates the page, so the viewer can't start there. With `require-corp`, another site's image or font
loads only if that site allows it (`Cross-Origin-Resource-Policy: cross-origin`, as GitHub's avatars and Google Fonts
send). The page around the frame may also load the viewer's `game-folder-hold.js` once, so the folder is chosen once for
every replay opened from it, and name the replays likely opened next (see
[Keeping the next replays ahead](#keeping-the-next-replays-ahead)). The picture follows the frame's size
(`WebHost.cpp` polls GLFW each frame, which is when the port applies a size change).

### Headers

Every viewer file goes out with:

| Header | Value | Why |
| --- | --- | --- |
| `Cross-Origin-Opener-Policy` | `same-origin` | With COEP, makes the page cross-origin isolated: `SharedArrayBuffer`, so threads. |
| `Cross-Origin-Embedder-Policy` | `require-corp` | As above. |
| `Cross-Origin-Resource-Policy` | `same-origin` | Lets the isolated page load its own workers and wasm. |
| `Content-Type` | `application/wasm` for `.wasm` | Needed for streaming compilation. |
| `Content-Encoding` | `br` when the browser accepts it and a `.br` copy exists | `build-web.ps1` makes the `.br` copies. |
| `Cache-Control` | Page `no-cache`, other files `private, max-age=3600` | A new build reaches viewers within the hour. |
| `Vary` | `Accept-Encoding` | Compressed and plain copies are cached apart. |

The match's own files need no particular headers. Served from the same origin, isolation doesn't block them.

### What a viewing costs the server

The server does no work beyond serving static files. Nothing is converted, transcoded or rendered on the server.

| Download | Size | How often |
| --- | --- | --- |
| Viewer program | 3.1 MiB brotli-compressed (12.5 MiB plain): `matchledger.wasm` 2.0 MiB, `wolper-reader.wasm` 1.0 MiB, scripts 71 KiB | Once per browser per hour (cache), and again after each new build. |
| `stats.json`, where a link names one | Median 39 KB, largest 680 KB (356 saved matches) | Once per match opened. |
| `recording.wls` | Version 2: average 1.6 MB, largest 3.8 MB (19 matches). Version 1: average 2.2 MB, largest 8.1 MB (100 matches) | Once per match opened. |

Opening twenty matches in an hour downloads the viewer once and about 35 MB of match files. The game's files (31 GB
of packages) never cross the network.

## Client side

### Requirements

| Need | Why | Who has it |
| --- | --- | --- |
| WebGPU | The 3D view. | Chrome and Edge 113+ on Windows and macOS; Chrome on Linux from 144 (Intel) and 147 (NVIDIA), other Linux GPUs (AMD among them) behind `chrome://flags/#enable-unsafe-webgpu` and `#enable-vulkan`. Firefox 141+ on Windows; on macOS and Linux behind `about:config` `dom.webgpu.enabled`. Safari 26. |
| `Atomics.waitAsync` | The game-file reader's broker (`reader-host.js`). | Chrome and Edge 87+, Firefox 145+, Safari 16.4+. |
| BC texture compression (`texture-compression-bc`) | The game's textures are BC-compressed and are uploaded as they are. | Desktop GPUs, Apple silicon included. Phones and most tablets lack it. |
| Cross-origin isolation, `SharedArrayBuffer` | Threads. | Every current desktop browser, given the headers above. |
| Origin private file system | Caches, kept game files and kept matches. | Every current desktop browser. |
| The game's files on the same computer | Every asset comes from them. | On macOS, the Windows game's folder (copied, or in a CrossOver or Whisky bottle). |

The page checks each of these before it starts and says what is missing and how to turn it on for the browser and
system it runs on (`problem()` in `index.html`).

Tested on Windows with desktop Chrome and with Firefox 161 and 162, on its own page and in a frame. Safari is untested:
until 2026-12-30 it couldn't start the viewer in a frame at all (see [Serving it](#serving-it)), and what comes after
that hasn't been seen. The page and viewer have nothing system-specific beyond the folder hints and those checks.

### Getting the game's files

On first visit the page asks for the Paladins folder (the one holding `ChaosGame` and `Binaries`). After that it
rarely needs it: whatever the viewer reads from the folder is kept in the browser's storage, with the folder's
listing, so later visits read it back from there.

- **First visit**: the folder is chosen. Chromium's folder picker refuses folders it counts as "system files": on
  Windows, Program Files, where Steam and the Epic store install the game; on Linux at least drives mounted under
  `/run/media`, where other Steam libraries live; on macOS `~/Library`, which holds CrossOver and Whisky bottles. So
  on Linux and macOS, and in Firefox (which has no folder picker), the page offers only the older file chooser. On
  Windows, Chrome and Edge open their folder picker, with **Choose it another way** (the file chooser) beside it on the
  same card, and again after a refusal. The browser words the file chooser as uploading the files; nothing is sent,
  the page only reads them where they are.
- **Later visits**: the page starts from the kept listing without asking. Every read is served from the kept blocks.
  A match that needs something never read before (another map, champion or skin) shows "This replay needs more of
  your game" over the replay; once the folder is chosen again, what is read is kept too. A folder chosen through
  Chrome's folder picker is also remembered (IndexedDB `wolper-web` / `handles` / `game`): when the browser still lets
  the page read it ("Allow on every visit"), the page uses it without asking, otherwise that card's button only asks
  the browser to let it read the folder again.
- **Another replay on the same page**: a viewer first asks the site's other pages for the folder
  (`fromAnotherPage()`, over the `BroadcastChannel`, waiting 200 ms) and takes it from any that has it: another viewer,
  or the holder, a shared worker that lives while any page that loads it does. In Chrome it lives a moment longer
  (`extendedLifetime`), so a chosen folder also outlasts a reload; Firefox drops it with the last page.
- **Game updates**: a file is known by its path, its size and a mark made of its first and last 4 KB, not by its date:
  Steam's file check and the launcher date files anew without changing them, and until 2026-12-30 each time counted as
  a game update. The kept blocks are keyed by the same three, so a changed file's old blocks are never read. When the
  folder really holds other files than the page started from, the page takes the new listing and begins again by
  itself, without a word and without asking for the folder a second time.
- **A copy of the game**: no browser lets a page come back to a folder under Program Files, so a match that needs files
  never read before has to ask. Each folder card therefore offers to **keep a copy of the game in this browser**
  (30 GB), unless the browser's storage is known to be too small. The copy is made once the replay has loaded, packages
  first and textures last, goes on with the next replay when cut short, and can be stopped. From then on every file is
  read from it, and the kept blocks go. On the development PC the copy took 9 minutes on 2026-12-31, and 20 s of play
  beside it had no frame over 25 ms. If the storage runs out, the newest 3 GB are dropped again to leave room for
  matches and kept blocks, and what was copied stays in use.

Only `ChaosGame/CookedPCConsole` and its language folders and three single files (`DefaultGame.ini`,
`MctsInterface.dll`, `Paladins.exe`) are used, 1,654 files. The page hands the listing, and the file objects when
it has them, to every viewer and reader thread over a `BroadcastChannel`; each thread reads byte ranges with
`FileReaderSync`.

How the kept files work (`GameFolder.js`, `game-folder-page.js`):

- Reads go by 64 KB blocks. A block not kept is read from the folder (a run of neighbours in one read) and queued;
  every 32 MB, or after 2 s without reads, the queue is written as a new segment in OPFS `game-files/blocks`: a `.bin`
  of the blocks with a mark at its end, then an `.idx` naming them. A segment without its `.idx` or its mark was cut
  short, as by a power cut, and is never read. Nothing is flushed: waiting for the disk took up to 13 s for one segment
  on 2026-12-31, with every later one queued behind it.
- A queued block is read back from memory until its segment is there: the reader reads a package it opens more than
  once, often within the two seconds.
- A file read in order, as a package the reader unpacks whole a chunk at a time, is read ahead of the asks: 256 KB
  further at first and twice as far each time the reading goes on, up to 8 MB. A first visit then reads the folder
  4,819 times for 2.4 GB (7,319 times for 2.2 GB without; Celestial Fortress, 10 players, two readers against one).
- Segments are written by a worker of the module's own (`game-folder-keeper.js`), so a read never waits for the disk.
  Written on the thread that serves the reads, as before, a slow or nearly full disk held every read up: with the
  browser's storage on a drive writing about 100 MB a second, a first visit showed its picture after 15 to 21 s and
  was loaded after 35 to 52 s. Up to 256 MB wait in memory to be written; past that a read is only noted, and done again
  from the folder once the rest is written. With a keeper held to 100 MB a second and 40 MB of room, a first visit
  loaded in 8 to 9 s and everything was kept about 20 s after that. A page closed sooner keeps less, and a later replay
  may then ask for the folder.
- Each module (viewer, reader) reads every `.idx` when it mounts the folder; a block's newest copy wins. Segments are
  never changed once written, so any thread reads them without locks.
- Kept blocks are read through a read-only sync access handle per segment, opened at its first read, where the
  browser shares such handles between modules and tabs (Chrome). A browser that doesn't know the read-only mode opens
  every handle exclusively, which a probe file shows at mount; there each read goes through `FileReaderSync` on the
  segment's file, about a millisecond a read, as the folder's own files are read.
- The page asks the browser to keep its storage (`navigator.storage.persist()`; Firefox asks the viewer once). It
  drops the oldest segments past 4 GB or half the browser's quota, and unfinished ones ten minutes old, once a replay
  has loaded. Segments that replay read go last (`used` in `game-folder-page.js`): the oldest hold what every match
  reads. Chrome's quota doesn't count there: it tells every site it has 10 GB left, whatever the disk holds.
- Browsers refuse writes well short of the quota `navigator.storage.estimate()` reports: Firefox counts the site's
  other subdomains against it (a site at 12 GB beside another subdomain's 3 GB was full), and Chrome doesn't show
  a quota it was told to keep to. Before 2026-12-12 the kept blocks then grew until they filled the site's storage,
  and from there every match failed to save, nothing more was kept, and every visit was a first visit. Now a refused
  write (a segment's, which `game-folder-keeper.js` reports as `full`, or the match's own save) makes the page keep
  what the site holds at that moment as its limit for a week (`wolper-storage-limit` in the page's local storage) and drop
  the oldest segments down to half of it, leaving at least a tenth of it, and 1 GB, for everything else. The visit
  keeps nothing more and loads nothing ahead, and a match whose save was refused is saved again once room is made.
  Temporary files a refused or interrupted write left behind are dropped once they are an hour old.
- One match's first visit keeps about 1.1 GB (Celestial Fortress, 10 players); a match sharing its map or champions
  with one seen before keeps far less.

### Loading a replay

What happens between opening the link and the picture, in order:

1. The page checks WebGPU and isolation, then finds the game folder, downloads the match's files and starts the viewer
   and its reader, all at once: both are ready and waiting when a folder that has to be chosen is.
2. The viewer and the reader mount the game folder and their storage.
3. The match is saved in the browser's storage and opened, as History opens one in game.
4. The 3D view loads in a fixed order (`GameFiles::Priority`): the map; what is seen through a player's eyes, as the
   hands, the weapons and the HUD's art; the champions as others see them, with their mounts and deployables; then
   their effects. What a picture needs and doesn't have goes ahead within its turn.
5. The picture shows as soon as the map is built; the loading label in its corner shows what is still coming.
6. The match's sound banks load in the background, and their sounds are fetched last, in the order the recording plays
   them, so they never hold up what the picture waits for. A sound that hasn't been reached yet is fetched first in
   line when it plays, and may start a moment late.

What keeps it quick:

- **Answers kept in memory**: the reader's answers to lookups and small reads, about 80 MB for a match, are held until
  the reader ends (`ReplyCache` in `MatchLedgerGameFiles.cpp`), as a load asks for many of them again.
- **Package index**: the reader's index of the game's 993 packages is kept too, with each file's real modification time,
  so it is not rebuilt on each visit.
- **Kept blocks**: every block read from the game folder is kept in the browser's storage (see
  [Getting the game's files](#getting-the-games-files)), and small reads (under 256 KB) also keep their blocks in
  memory, 128 MB per module, for the next ones. A later visit reads nothing from the folder.
- **Tables read once**: the index of the game's texture files and the shader stores' tables of contents, 10 MB
  together, are read the first time something needs them and shared from then on, in game too. Until 2026-12-30 every
  effect read them again: one later visit read them 229 and 279 times, 2.7 of the 4.1 GB it read of the game's files.
- **Never blocked by sound**: sounds are fetched ahead in four chains of one at a time, so a map or champion load waits
  behind at most one of them for each call the reader answers side by side.
- **Each call works on up to four threads.** Tempest splits some work (chunk decompression, the search index, the
  scripts' classes) over as many threads as the computer has cores, started for each batch. With 32 threads, a first
  visit took twice as long as with one (64 s against 35 s fully loaded), so `upk/web/reader-cores.js` tells the reader
  it has one core for every eight, up to four. Eight made no difference on 2026-12-31.
- **One reader, up to four calls side by side.** The reader's threads each answer a call of their own and share what
  opening the game reads. Until 2026-12-30 a second reader ran beside the first instead, a module with a heap of its
  own that opened the game again for itself, as threads side by side waited on the allocator's one lock; the reader is
  now linked with mimalloc. The same day and match: two readers of one call each 11.9 s and 2.6 GB of reader memory,
  one with one call 14.0 s and 1.5 GB, with two 9.7 s and 1.8 GB, with three 8.9 s and 2.0 GB, with four 8.4 to 9.4 s
  and 2.1 GB. Calls that only convert what a package holds (`mesh.preview`, `anim.preview`, `particle.system`,
  `object.get`, `object.extract`, `texture.preview`, `material.preview`, `wolper.wem`) go to any thread but the first
  while one is free. The lookups in the tables and the search index (`mcts.*`, `workspace.search`), thousands of short
  calls, go to the first and else to any other. Every other call stays with the first, where an open package or a movie
  is. A package's calls go to the thread that has it open, as another would read and unpack the whole file again.
- **Nothing waits for the page's thread or the disk.** Starting a thread in the browser waits for the page's main
  thread, as long as a picture takes there, so the loader's threads stay for a minute after their last job. The only
  thing a load writes is the blocks it read, and a worker of their own does that. Before, a first visit stood still for
  1 to 7 s at a time, several times over.

### Keeping the next replays ahead

A replay opens in 5 to 6 s once its game files are kept, and in 7 to 8 s before. So while one replay is watched, the
page can load the ones likely opened next, only to have those files kept. That is little gained since 2026-12-31, when
the page stopped keeping what a load makes of them. The page does it only when it is given a list, which a site should
give only when the viewer asks for it:

- The page takes a list in its address: `&next=` with a JSON list of `{recording, stats, watch}`, as the page around
  its frame builds it. Once its own replay is fully loaded it opens each in turn, at most three, in a frame nobody sees: its own
  page again with `?warm=1` and that match (`keepNext()` in `index.html`). Five seconds after one has loaded, in which
  the last blocks are written, the frame is removed and the next begins. One that hasn't loaded after four minutes is
  given up.
- A page opened with `?warm` shows no cards and asks for nothing. It takes the folder from the page that opened it;
  without one it ends. It tells the page around it how far it is (`postMessage` of `{wolperReplay: state}`:
  `shown`, `loaded`, `failed`, `no-folder`), and its reader answers one call at a time, to leave the watched replay its
  processors and the computer its memory.
- Nothing is loaded ahead without a chosen folder (a visit served from kept blocks alone has none to lend), on a
  computer with fewer than eight logical processors, or on one the browser reports under 8 GB for, or once the
  browser's storage has refused a write that visit.
- The console says how each went: `Next replay kept ahead: loaded`.

The cost is the watched replay's smoothness while another loads beside it (see
[Measured performance](#measured-performance)), which is why it is off unless asked for, and room under the kept
blocks' 4 GB.

### Keeping frames smooth

The browser's main thread runs the page, ImGui and every WebGPU call, so anything that holds it up shows as a dropped
frame. The rules the viewer follows:

- **Loading never runs on the main thread.** Reading, parsing, baking and building run on the pool's worker threads;
  the main thread only hands finished work to the GPU.
- **Nothing the main thread may wait on reads through a promise.** In Firefox, a worker's promised read of a file
  the page holds (`Blob.arrayBuffer`) is carried out by the page's main thread. If the main thread is waiting on that
  worker, the page hangs. Emscripten reads the page's storage that way in Firefox, so settings and a dropped match
  are read on workers, never on the main thread; the game folder's files are read with `FileReaderSync`.
- **No shared allocator lock.** The viewer links mimalloc (`-sMALLOC=mimalloc`). emscripten's default allocator has one
  lock; with a dozen loading threads allocating, every small allocation on the main thread (strings, ImGui, draw data)
  waited on it, about 9 s over one load.
- **Shader pipelines compile in the background where the picture can wait.** The first sight of an effect or material
  needs a new GPU pipeline, and compiling one can take tens of milliseconds to over a second in the browser's GPU
  process, during which no frame is shown. In passes that draw to the same targets each frame, the D3D11 layer starts
  the compile asynchronously and skips that draw until it is ready: an effect may appear a few frames late instead of
  the picture freezing. At most 3 ms a frame go into translating new shaders. A draw left out so is owed: the layer
  counts when such draws can be made (`D3D11Web::DrawsOwed`), and the 3D view, which draws a still picture only when
  something changes, draws it again then.
- **Passes drawn once are never skipped.** A pass whose targets weren't drawn to in the last 30 frames, as the map's
  light bake or the first frame of a new picture, compiles its pipelines on the spot. Skipping a draw there would
  leave the bake black for good. These are the source of the few hitches left during loading.
- **Outside Chromium, pipelines are kept between visits.** Firefox builds even an asynchronous pipeline on the thread
  that shows the page, 15 to 40 ms each, so every new effect cost frames, and it keeps none. The page therefore keeps
  what each was made from (IndexedDB `wolper-pipelines`, the 2,000 used last) and builds them while the next replay
  loads, one at a time and what the replay asks for first (`runtime/src/Web/KeptPipelines.js`). It builds only those of
  earlier visits that used at least 60% of what this one has asked for so far: with all 750 kept from four matches
  built, a replay lost 79 frames in its first 8 s. Pipelines that are the same under different Direct3D states are
  built once.
- **Sound costs the main thread almost nothing.** Voices are mixed on the browser's audio thread, and the main thread
  only queues what changed (see [Sound](#sound)).
- **No WebGPU objects made and dropped each frame.** A WebGPU object the page releases is freed only when the page's
  garbage collector finds it, and the browser's GPU process then frees everything found at once. Until 2026-12-15 a
  frame made about 38 bind groups (ImGui's WebGPU renderer made one for every image it drew and released them all
  after the frame; the D3D11 layer made one for every structured buffer in its upload ring, whose place in the ring
  was part of the group), a query set and two buffers for the occlusion queries, and the layer let go of anything
  unused for 120 or 1,800 frames, which on a 260 Hz screen is half a second or seven. Every major collection, about
  every 6.6 s, left the GPU process 40 to 90 ms of freeing, and the picture stopped for that long. Now ImGui keeps an
  image's group for 10 s after its last use, holding a reference on the view so its handle can't be reused by another
  texture (a change to `runtime/ext/imgui/web/imgui_impl_wgpu.cpp`); the layer passes a structured buffer's place in
  the ring as a dynamic offset, keeps one query set and resolve buffer and reuses its readback buffers, and keeps bind
  groups for 30 s and pipelines and shaders for 10 minutes after their last use. 10 s of playback made 99,533 bind
  groups, 5,202 buffers and 2,587 query sets before and makes 181, 28 and none now (see [Frame times](#frame-times)).
- **The D3D11 layer sends only what changed and keeps what it worked out.** Until 2026-12-15 every constant buffer a
  frame read, about 700 that never change (the map's materials among them), was copied and sent again in every
  submission, and a dynamic buffer was sent whole however little of it was written (the game-particle vertices, 848 KB,
  every frame). Each draw also worked out its pipeline and bind groups again from scratch. Now a constant buffer keeps
  its place on the GPU and is sent only when it changes, a buffer is sent only as far as the frame's draws read it, and
  a draw reuses the last draw's pipeline and groups until something they depend on changes (see
  [Frame times](#frame-times)).
- **The picture is drawn in few passes, and only when it changes.** A tile-based GPU, as every Apple one, writes the
  whole picture out and reads it back each time a pass is broken. At 3024x1720 a frame of a fight took 18.6 passes with
  1,112 MB written and read, and takes 14.5 with 734 MB since 2026-12-26, with the same draws: the models' shadow tiles
  come before the picture, the fog reads the depth copy, the finish reads the picture without copying it, and the layer
  breaks passes less often (`runtime/src/Web/D3D11/README.md`). The megabytes are added up from the passes' targets, not
  measured on a Mac. While nothing on the page changes, as in a paused replay, the canvas is drawn twice a second rather
  than at every refresh (`DrawFrame` in `WebHost.cpp`).
- **Most of a picture is worked out beside the drawing.** Threads of the pool pose the bodies, place what a picture
  shows and simulate its particles (`Support/MatchLedgerCrew.h`), while the main thread draws the map and models. The
  main thread's work per frame of a fight at 1600x900 went from 4.0 to 2.5 ms in the middle on 2026-12-26 (one run
  each), and took a fifth less again on 2026-12-27.
- **A graphics card that can't keep up draws a smaller picture.** Once a replay has loaded, two stretches of 2 s in a
  row under 45 pictures a second draw the 3D picture at 70% of its width and height, and then at 50%, the HUD and menus
  staying sharp (`Web/MatchLedgerPictureSize.cpp`). A step that doesn't shorten the frames by a tenth, as when the
  processor or the browser holds them back, is taken back and none is tried again. The size found holds for the
  browser tab, so the next replay starts with it.
- **Firefox and memory past 2 GB**: a WebGPU call that takes a list of numbers out of WebAssembly memory gets a view of
  all of it, and Firefox refuses views of more than 2 GB. A loaded replay's memory is past that, and the first such
  call ended the frames for good. The D3D11 layer hands those lists over in a small array of its own
  (`SetBindGroupAt` in `Context.cpp`).
- **The replay's clock steps by the browser's frame times.** ImGui's time between frames was when each frame's work
  began, which a frame running late moves by up to a frame. It is now the time the browser gives the frame
  (`requestAnimationFrame`), which steps by whole refreshes as the picture does, and a live replay's clock follows the
  same time.
- **Every frame the browser asks for gets a new picture.** In game the 3D view draws at most once per refresh of the
  monitor and times that itself, as the game presents more often. The browser already asks for one frame per refresh
  of the screen the page is on, so `FightView::NewPictureDue` is always true here. Timing the frames as well (against
  an assumed 60 Hz) showed the old picture again whenever a frame started late and the next one on time: on a 60 Hz
  screen that was 20 of 1,800 frames with frames arriving almost evenly, and 66 with every 20th frame 3 ms late, each
  a gap of 31 to 38 ms between pictures. On a faster screen the same timer drew about 57 pictures a second, four or
  five frames apart.

### Sound

The Wwise engine (`MatchLedgerSoundEngine.cpp`) runs on the main thread once a frame: it turns the replay's events into
voices, and works out each voice's volume, pitch, filters and place from its sound's containers, buses, game
parameters and distance curves. A voice is then played by one mixer (`MatchLedgerSoundMixer.cpp`) on the browser's
audio thread, an audio worklet that shares the viewer's memory (emscripten's Wasm Audio Worklets, `-sAUDIO_WORKLET`):

- The main thread queues each start, change, stop and end of a loop for the audio thread, and only when something
  changed; the audio thread hands back the voices that ended. Neither ever waits for the other.
- The mixer plays every voice with its gain, its pitch (resampled with Catmull-Rom interpolation), a one-pole
  low-pass and high-pass filter, and WebAudio's equal-power panning against the listener. A changed setting is
  followed over 20 ms, so nothing steps audibly.
- The page's sound runs at 48 kHz, the rate of most of the game's sounds, and the browser resamples it to the
  speakers' rate. Up to 256 voices play at once.
- Sounds arrive as Ogg Vorbis or WAV files, which the page keeps as they came (`MatchLedgerSoundMixer.js`). One is
  decoded the first time it plays, by the browser, at the sample rate the file states, into the viewer's memory.
  Decoded sounds past 192 MB that nothing is playing are dropped, the longest unheard first, and decoded again when
  needed. A voice whose sound is still being decoded starts as far into it as it would be by then.
- Nothing is heard before the page is first clicked or a key pressed (browsers start sound only then); the voices
  started before are dropped.

In the game the same engine and mixer make the sound of a saved clip, both on the thread that writes the file.

Before 2026-12-15 every voice was a chain of WebAudio nodes (a buffer source, a filter worklet, a gain and a panner)
that the main thread steered with about 39,000 `setTargetAtTime` calls a second. Each such call makes the browser
work out that setting for every sample, and on a speaker at 96 kHz Chrome's audio thread fell behind in fights: the
sound crackled and distorted at any volume (see [Measured performance](#sound-1)).

### Memory

| Module | Measured | Notes |
| --- | --- | --- |
| Viewer | About 1.7 GB of WebAssembly memory after a full load and 20 s of play (Serpent Beach, 10 players), plus about 50 MB of page JavaScript | WebAssembly memory grows but never shrinks; the figure is the high point of the load. The limit is 4 GB. |
| Reader | 2.1 GB over a first visit's load with four calls side by side (Celestial Fortress, 10 players), 1.5 GB with one | Freed when the reader has been idle for 30 s, by ending its worker. The limit is 4 GB. |
| Blocks waiting to be written | Up to 256 MB per module | Plain JavaScript memory; a few megabytes unless the disk is slow. |
| Block caches | Up to 128 MB per module | Plain JavaScript memory. |
| Decoded sounds | Up to 192 MB, beyond what is playing | In the viewer's WebAssembly memory, at each sound's own sample rate. The sound files themselves are plain JavaScript memory. |

A computer with 16 GB of memory runs it comfortably; 8 GB is likely to work but untested.

### Threads

The viewer starts a pool of 16 worker threads with the page. The game-file jobs run on a quarter of the computer's
logical processors, at least two and at most six, as in game outside a match. The rest serve the storage and
game-folder back ends, the sound engine's bank loading and the settings writer. The reader has threads of its own in
its worker (see [Loading a replay](#loading-a-replay)). The sound mixer runs on the browser's own audio thread (see
[Sound](#sound)).

## Measured performance

Measured on 2026-12-01 on the development PC in headless Chrome, with the game folder served over HTTP from the same
machine, opening a 1:45 bot match on Serpent Beach (10 players). Headless Chrome doesn't wait for the display, so the
frame tables count the long frames, which are what a viewer sees as drops.

### Load time

The page prints both times to the browser's console on each open: `Replay showing after … s` and
`Replay fully loaded after … s`.

| | Picture showing | Fully loaded (no loading label left) |
| --- | --- | --- |
| First visit (empty browser storage) | 10.8 s | 61.5 s |
| Later visits | 2.6 s | 3.5 s |

Firefox 161 on the same PC, its window shown and the display at 125%: a first visit 14.2 s and 67.2 s with the
folder served over HTTP, 12.8 s and 61.5 s with the folder chosen through the file chooser; a later visit 4.4 s and
5.7 s. Chrome with the folder chosen, at 125%: 10.5 s and 57.6 s.

Measured again on 2026-12-03 with the game files kept (Chrome headless, Firefox shown, the display at 100%):

| | Chrome | Firefox |
| --- | --- | --- |
| First visit, folder chosen, in a frame | 11.4 s / 66.2 s | 13.7 s / 65.2 s |
| Later visit, no folder (all from the kept blocks) | 4.1 s / 5.5 s | 3.7 s / 5.1 s |
| Another match on another map, folder chosen when asked (Celestial Fortress, after Serpent Beach) | 16.6 s / 32.2 s | 17.7 s / 31.6 s |

Measured again on 2026-12-04 with the reader on one thread, a 16:30 match on Serpent Beach (10 players):

| | Chrome | Firefox |
| --- | --- | --- |
| First visit, folder chosen, the viewer's page alone (32 reader threads before) | 8.5 s / 35.3 s (12.3 s / 64.2 s) | |
| First visit, folder chosen, in a frame | 8.8 s / 37.0 s | 10.5 s / 40.4 s |
| Later visit, no folder | 4.3 s / 6.9 s | |

Measured again on 2026-12-07, the same 16:30 match, Chrome headless, the viewer's page alone:

| | Chrome |
| --- | --- |
| First visit, folder chosen | 7.5 to 9.7 s / 28.8 to 32.2 s |
| Later visit, no folder, kept blocks read through sync access handles (through `FileReaderSync` before) | 1.1 to 1.4 s / 3.1 to 3.3 s (3.9 s / 6.4 s) |

Before, one thread of the viewer spent 6.1 s of a later visit's 7 s in `FileReaderSync` reads of kept segments, with
every loading thread waiting on it; now 0.6 s. Firefox was not measured again.

Measured again on 2026-12-08 with a second reader, read-ahead and the keeper worker, a 15:49 match on Celestial
Fortress (10 players), Chrome headless, the viewer's page alone, the folder chosen:

| | Before | Now |
| --- | --- | --- |
| First visit, the browser's storage on a fast drive | 6.9 to 9.2 s / 30.2 to 35.5 s (six runs) | 7.1 to 9.6 s / 23.4 to 28.0 s (eight runs; a ninth 31.8 s) |
| First visit, the browser's storage on a drive writing about 100 MB a second | 15.3 to 20.6 s / 35.4 to 52.1 s | 7.3 to 7.7 s / 24.8 to 25.1 s |
| Later visit, no folder | 1.1 s / 3.1 s | 1.1 s / 3.2 to 3.3 s |

A first visit's picture still waits about 6 s for the first reader to open the folder and build its search index of
the game's 993 packages, which every later visit reads back from its cache.

Measured again on 2026-12-15 on a 7-minute Celestial Fortress match (10 players), folder over HTTP, a fresh profile
each time, picture / fully loaded. The development PC first had memory to spare; later another program left it 12.5 GB
free, where a first visit, which commits 7.5 to 9 GB at its peak, pages and every build took twice as long or more.

| | Memory to spare | Memory short | Peak committed |
| --- | --- | --- | --- |
| Before (two readers, one thread, lookups on the first, one sound chain) | 9.0 to 9.1 s / 28.4 to 28.9 s (two runs) | 12.5 to 17.3 s / 38.0 to 66.2 s (four runs) | 7.4 to 9.2 GB |
| Three readers, four threads, lookups spread, two sound chains | 8.2 to 9.3 s / 19.3 to 19.6 s (two runs) | 8.5 to 21.5 s / 27.7 to 72.0 s (six runs) | 9.0 to 10.1 GB |
| Now: two readers, four threads, lookups spread, two sound chains | not measured | 11.0 s / 31.4 to 43.2 s (two runs) | 7.6 to 8.5 GB |

With memory short the runs spread too far to rank the builds. A later visit, the same match in the same profile, is
unchanged: 1.0 to 1.4 s / 3.2 to 3.3 s.

Measured again on 2026-12-30 on the same match, folder over HTTP, windows shown, picture / fully loaded. The PC was in
use beside it, so runs vary, and part of the first visits' gain is the reader's own:

| | Before | Now |
| --- | --- | --- |
| Chrome, first visit | 12.7 s / 44.9 to 54.6 s | 12.4 to 14.9 s / 25.8 to 38.2 s |
| Chrome, later visit | 1.9 s / 4.1 s | 1.8 to 2.3 s / 3.6 s |
| Zen 1.28 (Firefox), first visit | stopped for good as it loaded | 12.1 to 16.2 s / 29.4 to 32.0 s |
| Zen 1.28, later visit | stopped for good as it loaded | 2.4 to 2.5 s / 4.9 to 5.1 s |

Measured again on 2026-12-31, the same match, after the loader, the reader and the order changed (see
[Loading a replay](#loading-a-replay)). Chrome headless with the folder chosen in the file chooser, Zen in a window
with the folder over HTTP, picture / fully loaded as the page prints them:

| | Before | Now |
| --- | --- | --- |
| Chrome, first visit | 13.7 s / 25.1 s | 3.5 to 4.5 s / 7.0 to 8.1 s (eight runs) |
| Chrome, first visit, Paladins open beside it | 14.1 to 15.4 s / 30.0 to 34.9 s | 3.8 to 8.2 s / 7.3 to 11.9 s (measured with the answers still kept) |
| Chrome, later visit, a new browser session without the folder | 2.8 s / 3.9 s | 1.5 to 1.8 s / 5.0 to 5.5 s |
| Chrome, in a frame on the stats site: first, then opened again | not measured | 3.8 to 4.5 s / 7.3 to 8.3 s, then 1.3 to 1.6 s / 4.9 to 5.4 s |
| Zen 1.28, first visit | 12.1 to 16.2 s / 29.4 to 32.0 s | 3.7 to 4.1 s / 10.2 to 11.1 s (three runs) |
| Zen 1.28, later visit | 2.4 to 2.5 s / 4.9 to 5.1 s | 3.1 s / 7.4 s (one run) |

A later visit took 1.1 to 1.8 s / 2.2 to 3.1 s while the reader's answers were still kept, for 0.8 GB more a match. A
first visit writes about 1.1 GB now. Some sixty of them in two hours, at 1.8 GB each, wore out the drive's fast cache,
and those runs took up to 22 s; they are left out above.

How much of a first visit a later match repeats, on 2026-12-15, with the reader's answers still kept and the folder
served over HTTP: three matches with nothing kept before the first, opened one after the other.

| Match | Opened cold, in turn | Opened after being loaded ahead | Browser storage after |
| --- | --- | --- | --- |
| Celestial Fortress, 10 players | 27.2 s | | 3.1 GB |
| Ascension Peak, 9 champions not seen yet | 19.0 s | 1.6 s / 4.2 s | 5.4 GB |
| Splitstone Quarry, 5 champions not seen yet | 13.9 s | 1.3 s / 3.6 s | 6.8 GB (6.2 GB loaded ahead) |

Loaded ahead, the second match was kept 58 s after the first was opened and the third after 81 s. In a page holding
the viewer in a frame, the folder chosen once for the first replay: the first replay 8.2 s / 30.1 s, the next two kept
after 70 s and 94 s, and then opened in 1.9 s / 4.1 s and 1.3 s / 3.2 s without the folder being asked for.

What loading ahead costs the replay being watched, 50 s of playback from when it was fully loaded:

| | Frames over 25 ms | Over 100 ms | Worst |
| --- | --- | --- | --- |
| Nothing loading beside it | 5 | 0 | |
| Two replays loading beside it, one after the other | 21 | 4 | 758 ms |

The main thread of the watched page was busy for one stretch of 63 ms in that time: the long frames are waits for the
browser's GPU process, which both pages draw through.

### Frame times

| | Frames over 50 ms | Over 100 ms | Worst | Time spent in frames over 25 ms |
| --- | --- | --- | --- | --- |
| Loading, first visit, before the changes above | 30 | 9 | 973 ms | 4.5 s |
| Loading, first visit, now | 5 | 3 | 219 ms | 0.8 s |
| Loading, later visit, now | 2 | 0 | 73 ms | 0.2 s |
| 25 s of playback, before | 11 | 4 | 1,281 ms | 2.6 s |
| 25 s of playback, now | 0 | 0 | 42 ms | 0.1 s |
| 30 s of playback with two seeks, now | 0 | 0 | 23 ms | 0 s |

Measured again on 2026-12-04 with a picture drawn every frame, 25 s of a fight in a 16:30 match on Serpent Beach, on
the development PC (its screen refreshes 259 times a second; the slower screens are the same PC with frames handed out
at that rate):

| Screen | Pictures a second | Frames over 25 ms | Worst | A frame on the main thread |
| --- | --- | --- | --- | --- |
| 60 Hz | 60 | 0 to 1 | 23 to 43 ms | |
| 130 Hz | 130 | 1 | 50 to 58 ms | |
| 259 Hz | 259 | 2 | 52 to 82 ms | 3.3 ms of the 3.9 ms between refreshes |

The frames over 25 ms are waits for the browser's GPU process: the main thread is idle through them. The picture costs
the main thread the same 3.3 ms at 1600x900 and at 2940x1912 (a 13-inch MacBook's screen); what the larger picture
costs a laptop's graphics chip is not measured.

Measured again on 2026-12-15 in a shown Chrome 159 window on the development PC's 260 Hz screen: 60 s of playback of
a 7-minute Celestial Fortress match (10 players) in first person, with a seek back and a change to twice the speed,
each animation frame timed in the page. Before, the long frames came every 6.6 s, each 40 to 90 ms after a major
garbage collection on the page's main thread, while the GPU process freed the WebGPU objects it had found (see
[Keeping frames smooth](#keeping-frames-smooth)).

| | Frames missed | Gaps over 25 ms | Over 50 ms | Worst gap |
| --- | --- | --- | --- | --- |
| Before (six runs) | 2.1 to 3.2% | 3 to 7 | 1 to 4 | 54 to 92 ms |
| Now (four runs) | 1.3 to 2.0% (3.4% with a build running beside it) | 0 | 0 | 11.5 to 12 ms |

The frames still missed are single refreshes (7.7 ms gaps) where a frame's work ran past the 3.85 ms a 260 Hz screen
gives it. The main thread's work per frame: 3.2 ms in the middle, 4.2 to 4.5 ms for 1 frame in 20. With Chrome's
processor slowed four times, as a laptop might be, a frame takes 19 ms (50 a second), and six times, 31 to 35 ms.

Later on 2026-12-15 the D3D11 layer stopped sending what hadn't changed and stopped working out each draw again (see
[Keeping frames smooth](#keeping-frames-smooth)). Measured in headless Chrome 159 over 20 s of the same fight, two
runs each, the main thread's work per frame:

| | In the middle | 1 frame in 20 | Processor slowed four times (average) | Sent to the GPU per frame |
| --- | --- | --- | --- | --- |
| Before | 3.2 to 3.4 ms | 3.8 to 4.2 ms | 16.3 to 17.7 ms | 2.0 to 2.75 MB |
| Now | 2.4 to 2.8 ms | 3.2 to 4.4 ms | 11.1 to 13.6 ms | 0.9 MB |

The D3D11 layer went from 47% of the main thread to 29%. Most of what remains is Match Ledger's own work (effects,
map light, poses) and the WebGPU calls of the frame's 1,400 draws.

Measured on 2026-12-30 in a shown Zen (Firefox) window at 1600x900 on the 260 Hz screen, 20 s of a fight after a seek.
Every gap over 25 ms followed a new pipeline (see [Keeping frames smooth](#keeping-frames-smooth)):

| | Pictures a second | Gaps over 25 ms | Worst gap |
| --- | --- | --- | --- |
| Pipelines not kept (five runs) | 225 to 229 | 29 to 39 | 104 to 112 ms |
| Kept, three matches never opened before, in turn | 232, 241, 248 | 24, 15, 9 | 62, 58, 50 ms |
| Kept, two of the four opened again after the others | 253 | 0 to 1 | 15 to 27 ms |

Chrome, which keeps its own, drew 260 a second with no gap over 8 ms in the same 20 s, as before.

The smaller picture for a card that can't keep up, with a second window loading the card and the picture at 13300x7420:
23 ms a frame at full size, then 13 to 14 ms at 70%, where it stayed.

### Sound

Measured on 2026-12-15 in headless Chrome 159 on the development PC, whose speakers run at 96 kHz: 13 s of a fight in
a 7-minute Celestial Fortress match (10 players), through the recorder's eyes, timed from a Chrome trace of the
audio thread (`RealtimeAudioDestinationHandler::Render`, one call per 128 frames).

| | Before (WebAudio nodes per voice) | Now (one mixer) |
| --- | --- | --- |
| The page's sound rate | 96 kHz (the speakers') | 48 kHz |
| `setTargetAtTime` calls a second | 38,900 | 0 |
| Audio thread busy | 56% | 2.5% |
| Time for 128 frames: median, 1 in 100, worst | 709, 1,848, 2,683 µs | 61, 150, 234 µs |
| Time it has for them | 1,333 µs | 2,667 µs |
| Times it was late in 13 s | 307 | 0 |

Played offline as fast as Chrome can, the old voice chain took 26% of an audio thread for 40 voices at 48 kHz, 50% at
96 kHz, and 103% for 80 voices at 96 kHz: past what a busy fight needs, it could no longer keep up at all. The two
mixes match: -40.5 and -40.4 dB on average over the same fight, with the same share of sound in each octave band, the
new one slightly brighter above 12 kHz as a filter amount of 0 is now no filter. After 60 s at four times the speed,
seeks and pauses, the mixer still played, and a pause was silent.

## Limits and known gaps

- **First visit**: about 8 s until everything of a match is loaded, the picture showing after about 4 s, on a fast
  computer with memory to spare. A game starting beside it doubled that. The build of 2026-12-31 makes everyone's next
  visit a first one, as files are known by their marks from then on. Of the 8 s, about 1 s goes into listing the chosen
  folder and 1.5 s into opening the game, before anything of the match is read.
- **Effects may pop in**: the first time an effect is seen it can appear a few frames late while its pipeline compiles.
  In Firefox that also costs one long frame each time, until the browser has kept most effects from a few replays.
- **Loading hitches**: the first frames of the picture and the light bake still compile their pipelines on the spot;
  up to about 0.2 s on a first visit.
- **Storage may be cleared**: the page asks the browser to keep its storage, but a browser may still drop it (Firefox
  asks the viewer first; Chrome decides by itself). The next visit is then a first visit and asks for the folder.
- **Sound**: events, containers, mix properties, distance curves, 3D panning, the buses' volumes, instance limits and
  ducking, game-parameter curves and blend containers' crossfades play as in Wwise; the Init bank is read for the
  buses and the game parameters' start values. Effects (reverb and the like), auxiliary sends and HDR are left out.
  First-person variants come from the game files' event names. Things to know:
  - A distance curve for volume is stored as the way from full volume (0) to silence (-1), not in dB
    (`WwiseBank::Curve::At` converts it).
  - A game parameter the game never sets for the replay's sounds keeps its start value; the one bound to the distance
    follows it. Weapons blend a near and a far shot by distance, so playing both made every close shot echo.
  - Parameters that a Wwise Meter on a bus drives start at the meter's floor (nothing playing through that bus), not
    at their stored default, which would duck some buses for good. Meters themselves don't run.
  - Filters are one-pole (6 dB an octave), as Wwise's are, with Audiokinetic's table from filter amount to cutoff; an
    amount of 0 is no filter. Two-pole filters made far sounds sound behind a wall.
  - The game's own volume options (VolumeMaster on the master bus) aren't known to the page, which mixes as the game
    does at 100% and plays that 14 dB down (`OutputGain`, 0.2, in the mixer): at the game's 100% it was far too loud,
    so the viewer's 100% is what its 20% used to be. The buses alone put gameplay sounds 15 to 25 dB down; before they
    were applied, a 100 s fight peaked at +11 dBFS and clipped in 13% of the samples (then -2 dBFS before the output
    gain, none).
  - A voice cut short (an instance limit, a seek, a stop without a fade) fades out over 8 ms, as Wwise does; cut at
    once it clicked. A voice that starts more than 20 ms late, as one whose sound was still being decoded, fades in
    over 8 ms from where it would be by then; one that starts sooner plays from its beginning, keeping its attack.
  - The page asks the browser for its `balanced` output latency (40 ms on the development PC).
- **Fast screens**: a picture is drawn for every refresh, so a 240 Hz screen asks four times the work of a 60 Hz one
  and leaves the main thread little room (see the frame times above).
- **No phones or tablets**: no BC texture compression, and the memory needed is beyond them.
- **The folder is asked for again** for any match that needs files never read before in this browser, and after the
  browser's storage was cleared; once per sitting on a page holding the viewer, not once per match. A copy of the game
  in the browser ends it.
- **Loading ahead stutters the replay being watched**: a few long frames, up to 0.8 s measured, while each next
  replay loads, so it is off unless asked for. It covers the next three matches named only, and only once the open
  one has loaded: stepping through matches faster than they load ahead opens them as first visits.
- **Storage**: about 1.1 GB of game files kept for a first match, up to 4 GB or half the browser's quota in all (or
  half the limit a refused write was met at).
- **Closing the browser at once**: what a first visit read last is written about 5 s after it has loaded. Closed
  before that, the next visit may ask for the folder.
- **One match at a time**; the page has no list of matches.
- **Safari**: untested (see [Requirements](#requirements)).
- **Linux**: tried once in Chromium by a tester (2026-12-04), who got past the folder step only by making the folder
  picker fail, which led to the file chooser offered first there now. WebGPU is behind a setting in Firefox on Linux
  and macOS and in Chrome on Linux for most GPUs other than Intel and NVIDIA; the page says which.

## Security and privacy

- **Who can load it** is up to the site serving it.
- **The game's files never leave the computer.** The page reads them in place. Nothing is uploaded, despite the
  older file chooser's wording.
- **The program is readable.** WebAssembly can't be obfuscated the way the cheat check in the game DLLs is. The
  viewer contains Match Ledger's replay and model code, including the card rules and device catalogue the match's
  statistics use. Review that before serving it to everyone.
- **Licence**: the vendored Tempest reader's crates say MIT while its repository's notice says GPLv3. Settle that before
  the program is served to everyone.

## Building and changing it

- **Build**: the `web` preset (`cmake --preset web`, then `cmake --build --preset web`) with emsdk (`EMSDK` set) and a
  Rust nightly toolchain with `rust-src` and the `wasm32-unknown-emscripten` target. `.\build-web.ps1` runs both and
  stages the result in `output\web\matchledger` with `.br` copies.
- **Where the code lives**:
  - The product's page: `runtime/products/matchledger/web/`.
  - Its browser entry point: `src/Web/MatchLedgerWebMain.cpp`.
  - The player page: `Ui::RenderPlayer` and `PlayerPage` (in `Ui/MatchLedgerUiReplay.cpp`).
  - The sound engine: `src/Audio/MatchLedgerSoundEngine.*` and `MatchLedgerWwiseBank.*`; its mixer and the page's
    decoder: `src/Audio/MatchLedgerSoundMixer.*`.
  - Shared browser code: `runtime/src/Web` (host, storage, the D3D11 layer).
  - The reader in the browser: `runtime/src/Game/upk/web` and `runtime/src/Game/UpkToolWeb.cpp`.
- **The same code serves the game and the page.** Windows and browser code stay in the same `.cpp` behind
  `#ifdef _WIN32`; the Windows build must not change by any split. Validate Windows with both release scripts as
  always. The web preset doesn't replace them.
- **`EM_JS` and clang-format**: clang-format rewrites JavaScript inside `EM_JS` (`!==` becomes `!= =`, `=>` becomes
  `= >`), which breaks the link. Keep `EM_JS` bodies to `!=`, `==` and plain functions.
- **Measuring**: the console's two load times above; Chrome's Performance panel for frames; for function names in a
  profile, link the viewer with `--profiling-funcs`.

## Troubleshooting

| What the page shows | Cause | What to do |
| --- | --- | --- |
| "This browser doesn't draw WebGPU yet" / "WebGPU is turned off here" | No WebGPU, or not for this GPU or driver. | Follow the setting the page names (`about:config` in Firefox, `chrome://flags` in Chrome on Linux), or use a current Chrome, Edge or Firefox on Windows or macOS. |
| "This graphics card can't show the game's textures" | No BC texture compression. | Use a desktop or laptop computer. |
| "Update your browser" | No `Atomics.waitAsync` (Firefox before 145). | Update the browser. |
| "Reload the report" | The viewer isn't cross-origin isolated: its headers are missing, or the page around its frame isn't isolated. | Reload the page; check the headers above and the page's own (`Cross-Origin-Opener-Policy`, `Cross-Origin-Embedder-Policy`). |
| The small player shows a cut-off picture | The viewer isn't following its frame's size. | `WebHost.cpp` must call `glfwPollEvents()` each frame: the GLFW port applies size changes only then. |
| The browser won't open the folder because it contains system files. | Chromium's folder picker refuses the place: Program Files on Windows, mounted drives under `/run/media` on Linux, `~/Library` on macOS. | On Windows, close the browser's message and use **Choose it another way** (or **Choose the folder** on the next screen). Linux and macOS get the file chooser from the start. |
| "That folder doesn't hold Paladins." | The folder picked isn't the install's top folder. | Pick the folder holding `ChaosGame` and `Binaries`. |
| "Your Paladins folder could not be read" | The viewer found no game files to mount: the folder or the kept listing is empty. | Reload and choose the folder again. |
| "This replay needs more of your game" | The match needs files this browser hasn't kept yet. | Choose the folder; what's read is kept for next time. |
| "This browser has no room for all of Paladins" | The browser's storage or the disk filled while the game was copied. | None needed: what was copied is used. Free disk space and tick the box again for the rest. |
| "The 3D view stopped" | The browser lost the GPU (driver update or reset, a switch between graphics cards). | Reload. |
| "The match could not be downloaded." | The match's files didn't download (signed out of the site, or the match has no recording). | Reload; sign in again. |
| "That file is not a Match Ledger match." | A dropped file isn't a Match Ledger save. | Drop the match's `.wls` or the `replay.zip`. |
| "This browser's storage for the site is full." | The match's save was refused, and dropping kept game files made no room (the storage holds little else of the viewer's, or is turned off for the site, as in some private windows). | Clear the site's data in the browser's settings, or use a normal window. |
| "This match can't be shown in 3D." | The recording holds no heights for the players, as in very old recordings. | None: the game's Match Ledger can't show it in 3D either. |
| Asks for the folder every time | The browser keeps clearing its storage. | Check the browser's site storage. A match that needs files never read before always asks. |
| No sound | The page hasn't been clicked yet (browsers start sound only after the first click), or the volume slider is at 0. | Click the page once; check the slider. |
