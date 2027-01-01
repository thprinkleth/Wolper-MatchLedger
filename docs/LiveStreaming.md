# Live streaming

Match Ledger can stream a match to a Match Ledger Live server while it is played, and follow a match someone else
streams, in game on the Replay page or in the browser viewer. The server is the `wolper-spectate` repository; its
`docs/Protocol.md` is the wire protocol. The server holds every chunk for the stream's delay, checks the viewing
password, and passes the bytes through unchanged.

## What is sent

The recording itself. The recorder (`Storage/MatchLedgerRecorder.cpp`) already writes a Live `.wls` file a chunk a
second; `StreamFile::Writer::SetTap` hands the file header and each chunk, exactly as written, to the uploader
(`Storage/MatchLedgerLiveUpload.*`). So the stream never holds anything the file on disk doesn't, and the server's live
seal can be checked against the file sent later with a report.

A stream is only ever started by hand, during a real match: one whose file the recorder has opened, which it does as
soon as the players are known (`Storage::WorthRecording`), so never the Shooting Range, a replay or the lobby
(`LiveUpload::Begin` to `Finish`). It is first sent what the file holds so far (`Writer::CatchUp`, read back from disk
on the recorder's worker between writes, so nothing is sent twice or missed), so it still starts with the match. A match left within 30 s streams and ends as any other, but keeps no file: it isn't worth saving
(`Storage::WorthSaving`), so the recorder deletes its recording when it ends, and recovery after a crash drops one too.

## Streaming (Windows)

The **Streaming** page, left of History. Every stream goes to `https://wolper-live.shirolabs.dev`
(`LiveUpload::ServerAddress`); there is no server to set. **Your stream** is one row: whether the match streams, and
beside it the button that acts on it. **Start streaming** opens a sheet asking who may watch (Shown to, Viewing
password, Delay), filled in with the last stream's answers; its own Start streaming saves them and streams the match
being played, from its start. Outside a match the button is greyed out, and a match that ends closes the sheet.
**Stop streaming** takes its place while a stream starts or runs: the worker sends `POST /streams/{id}/abort` once,
whatever the answer, and lets the match's queued chunks go; Start can stream the match again from its start. **Wolper Live account** holds the token,
with **Test**, which asks `GET /api/live/v1/streams` with it on a worker: 200 is a working token, 401 or 403 one the
server doesn't take, anything else no answer. Editing the token clears the answer.

| Setting | Saved as (`matchLedgerLive`) | What it does |
| --- | --- | --- |
| Personal token | `token` | `wlp_...` from the server's `/account` page. Kept in `match-ledger.json` as text. |
| Viewing password | `password` | Empty for none. Asked as a stream starts. |
| Delay | `delaySeconds` | 0 to 60 s, 30 by default. Asked as a stream starts. |
| Shown to | `listed` | Listed on the server's front page, or link only. Asked as a stream starts. |

Streaming needs Record matches on. The uploader runs on a worker of its own at the lowest priority:

1. `POST /streams` with the token, once the header is written: the session, start time, map, the recorder's name
   as the title, the delay, the visibility and the password.
2. `PUT /header`, then `PUT /chunks/{n}` in order. A chunk is let go once the server has it.
3. `PATCH` the match's ID once the game gives it.
4. A failed request is tried again after 1, 2, 4 ... up to 30 s, with later chunks queued behind it. A 409 resends
   from `X-Live-Expected`. 401 or 403 (the token), 404 (stopped by an admin) and other 4xx stop the stream. After the
   match ends, the rest is given up on after 5 minutes without getting through.

The section always says whether the match streams, and what keeps it from streaming (recording off, no token) as the
settings are edited. **Retry** tries again at once: a stream waiting
out its backoff stops waiting, and one that stopped during the match being recorded starts over with the current
settings, or picks up where it stopped if the server had created it. Until the match ends, a stopped stream keeps its
recording for this; a changed token replaces a stopped stream's message with a prompt to retry. **Copy link** copies
the last stream's page.

## Watching in game (Windows)

Every watch route needs a signed-in user, so watching needs the personal token too; it is only sent to Wolper Live,
so a link to another server is refused. Streaming, **Live matches** lists the listed matches (`GET /streams`, asked
again every 10 s on a worker while the page is drawn, never while it is read for the menu search; at most 50, titles
cut to 64 bytes). **Watch** follows one. A match with a password (`protected`, which also hides its map) opens a
**Viewing password** row under it first; one reached by **Watch by link** (`https://server/s/{id}`, or with
`#p=password`) asks for it under the link once the server answers that it needs one. A wrong password asks again
with the server's reason.

`Storage/MatchLedgerLiveWatch.*` long-polls `GET /streams/{id}/file?after=&wait=25` and feeds the bytes to
`LiveMatch::Match`, which `Ui::ShowFollowed` shows on Replay as a saved match is shown, replacing it in place as it
grows. A stream with a password gets a read token from `POST /access` first, and again when it runs out.

## How a followed match is built

`StreamFile::Follower` reads the stream's bytes as they come, in pieces cut anywhere. It checks every chunk as the
file reader does, and appends each data chunk's records to streams made with `NewLiveStreams()`, room for a whole
match committed as it fills, as a match being recorded has. So every reader keeps the same `Streams` while it grows,
as the in-game live replay does. Records come before the indexes that point at them.

`LiveMatch::Match` takes the newest Summary chunk (written with each newer snapshot, every 2.5 s) as the match's save and
gives a new `Snapshot` with each second that arrives: the same streams, `seconds` at the newest record, and
`following` set until the End chunk. With `following`, the whole-match window runs 3 s behind the newest record
(`FollowedLeadSeconds`), opens there playing, and greys out what hasn't arrived. The stream is already behind the
match by its delay.

The kill list and fights come from the summary, up to about 3.5 s behind the newest record, so about as late as the
window; what the 3D view and its HUD show comes from the streams, a second at a time.

Sound plays on while the match grows: the banks of sounds that arrive are loaded beside what plays, within those 3 s,
and the ones the match already has stay until it is closed (`SoundPlayer`'s `LoadedBanks`).

## What a followed match is held to

Anyone can stream, so everything followed is a stranger's data, and the server only passes it on. It is held to this
before any page reads it:

- **Chunks.** Uncompressed and at most 8 MiB, as the server takes them (4 MiB). One that says it is compressed, or
  larger, ends the following: its header could otherwise name any size to unpack to. The chunk clock is kept
  finite, never running back, at most six hours.
- **Records.** Every record's time is made finite, within six hours and never earlier than the one before, since
  every reader searches by time. Each stream takes at most `max(256, room / 40)` records for one second of the
  match (`MostASecond`), about four times the busiest second in 149 recorded matches, so the windows the pages walk
  each frame stay bounded. Recordings opened from a file go through the same check in `ToStreams`.
- **Summaries.** `Storage::FromSummary` with its caps on players, kills, ultimates, lives, points and timeline. A
  later summary never takes away a player an earlier one had, and never changes the match's session
  (`LiveMatch::Match::KeepsWhatIsShown`): the pages keep ids from one frame to the next.
- **Pages.** A player the pages look up by an id from the streams may be in no summary; `KnownPlayer` gives someone
  on no team instead of throwing. The follow workers (`LiveWatch`, the browser's `Following`) catch whatever
  reading throws, and the following ends with a message.
- **Reports.** A followed match can't be reported from (`Snapshot::followed`): its numbers and who counts as the
  reporter are its streamer's word.

## Tested

A test program wrote a recording with the real writer, checked that the tap's bytes equal
the file, and fed them to `LiveMatch` in pieces of 1 to 9,000 bytes: every stream had the same records as the file
reader makes of the file. The same file streamed through the server came back byte for byte. Not yet seen in game.

The limits above: a test program opened 149 real recordings and followed each one
re-sent a second at a time, in pieces cut anywhere; every stream came through with the same records, byte for byte.
A hostile recording (100,000 hits in one second, times that are NaN, infinite or running back, a 9 MiB chunk) and
forged chunk headers (compressed with 256 MiB to unpack, infinite and NaN clocks) came out bounded or refused, also
under AddressSanitizer. The pages' own guards were built, not run.
