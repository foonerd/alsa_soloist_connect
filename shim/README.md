# Soloist ALSA shim 0.2.17

One `libpulse.so.0` that lets Spotify Soloist play through ALSA, with no
PulseAudio and no PipeWire on the system.

- [How it works](#how-it-works)
- [Quick start](#quick-start)
- [Running it as a service](#running-it-as-a-service)
- [Choosing the device](#choosing-the-device)
- [Volume](#volume)
- [Sharing the card with another player](#sharing-the-card-with-another-player)
- [Buffering and latency](#buffering-and-latency)
- [Diagnostics](#diagnostics)
- [Environment reference](#environment-reference)
- [What the library guarantees on every device](#what-the-library-guarantees-on-every-device)
- [What this library is not](#what-this-library-is-not)
- [Versions, archives and pinning](#versions-archives-and-pinning)
- [Troubleshooting](#troubleshooting)
- [Reporting a problem](#reporting-a-problem)
- [Building from source](#building-from-source)
- [Tests](#tests)
- [Notes from deployments](#notes-from-deployments)
- [Licence](#licence)

## How it works

Spotify's Soloist daemon has no ALSA output. It plays through the
PulseAudio client library: at startup it `dlopen`s `libpulse.so.0` and
looks up 48 `pa_*` functions by name, the list in [ABI.txt](ABI.txt). This
library is a `libpulse.so.0` that implements exactly those functions on
top of ALSA. Soloist writes its decoded audio into a Pulse stream as it
always does; the library puts that audio into the ALSA device you name,
reports playback position and underruns back the way a Pulse server
would, and nothing else runs.

It is loaded into one process, Soloist, through `LD_PRELOAD` or
`LD_LIBRARY_PATH`, from a directory of your choosing. It is never
installed as the system `libpulse.so.0`: any real PulseAudio client on
the machine keeps its own library, and the two never meet. Set the
variable for Soloist alone, on its command line or in its unit: an
environment shared with other programs hands this library to every
PulseAudio client started from it.

The library is not a Pulse server, not apulse and not a general
PulseAudio replacement. `libpulse-simple` and `libpulse-mainloop-glib` are
not built; Soloist does not use them. A context is made on the threaded
loop of this library and on no other: for a loop of the client's own
`pa_context_new` returns NULL. Runtime link is `libasound` and libc only. The licence is MIT. Soloist itself is not part of it; you
fetch Soloist from Spotify as you do now.

The list in `ABI.txt` was taken from Soloist 1.3.7 and is the same in
2.1.1: the builds for x86_64, arm64 and arm32 look up those 48 names,
none added and none removed. The builds the library has played under
are listed in [Versions, archives and pinning](#versions-archives-and-pinning).
A later Soloist that looks up a name not in the list fails at startup,
and that name is the only reason the list ever grows.

Soloist tries PipeWire first and turns to PulseAudio, and with it to
this library, only when it cannot initialise PipeWire. On a system
without PipeWire that is every time. Where PipeWire is within Soloist's
reach, Soloist plays through it and this library is never asked.

## Quick start

Pick the archive that matches the Soloist binary, not the kernel: a
64-bit kernel often runs a 32-bit userspace.

```sh
file "$(command -v soloist)"
# ... ARM aarch64 ...         -> arm64
# ... ARM, EABI5 ...          -> armhf
# ... x86-64 ...              -> amd64
```

Download, verify, unpack:

```sh
cd ~
curl -LO https://github.com/foonerd/alsa_soloist_connect/releases/download/shim-v0.2.17/soloist-shim-0.2.17-arm64.tar.gz
curl -LO https://github.com/foonerd/alsa_soloist_connect/releases/download/shim-v0.2.17/SHA256SUMS
sha256sum -c --ignore-missing SHA256SUMS
mkdir -p ~/soloist-shim && tar -C ~/soloist-shim -xzf soloist-shim-0.2.17-arm64.tar.gz
ls ~/soloist-shim
# LICENSE  SOURCE_REVISION  libpulse.so.0
```

Find your card and start Soloist with the library preloaded:

```sh
aplay -L | grep -A1 '^plughw'
LD_PRELOAD=~/soloist-shim/libpulse.so.0 \
APULSE_PLAYBACK_DEVICE=plughw:CARD=sndallodigione,DEV=0 \
soloist --device-name "Living room" --api-key "$SPOTIFY_API_KEY" \
        --data-dir ~/soloist/data --cache-dir ~/soloist/cache
```

Play to the device from any Spotify app. Then confirm what Soloist
actually loaded:

```sh
pid=$(pidof soloist | tr ' ' '\n' | head -1)
grep libpulse /proc/$pid/maps | head -1       # must name your directory
cat ~/soloist-shim/SOURCE_REVISION            # the commit this build came from
tr '\0' ' ' < /proc/$pid/cmdline | grep -o -- '--api-key [^ ]*'
# --api-key nice-try-logsubmit               (the real key is gone from argv)
```

`LD_PRELOAD` is the better of the two loading methods: the library is then
there from the start and removes the API key from the command line two
seconds later, whether or not anything plays. With
`LD_LIBRARY_PATH` alone, Soloist loads the library only when it first
plays, and an idle daemon shows the key in `ps` until then.

## Running it as a service

Soloist 1.4.0 and later can hold the API key itself: `soloist
setup-api-key` saves it once in Soloist's data directory, and a saved
key is used whenever `--api-key` is absent. Run that way the key is
never on a command line and the library has nothing to remove; keep the
data directory private.

Where the key is passed with `--api-key`, as in the wrapper below, keep
it out of the unit file and out of the environment of the running
process: put it in a root-readable environment file, and use a small
wrapper that passes it as an argument and removes it from the
environment before the exec. The library overwrites the argument two
seconds after load, in every form Soloist takes it (`--api-key KEY`,
`--api-key=KEY`, `-k KEY`, `-kKEY`), and the value of a variable `API_KEY`
that was left in the environment. Under any other name a variable stays
readable in `/proc`.

`/etc/soloist/soloist.env` (mode 0600):

```sh
API_KEY=your-key-from-developer.spotify.com
DEVICE_NAME=Living room
PLAYBACK_DEVICE=plughw:CARD=sndallodigione,DEV=0
```

`/usr/local/bin/soloist-run`:

```sh
#!/bin/sh
set -a; . /etc/soloist/soloist.env; set +a
SHIM=/opt/soloist-shim
exec env -u API_KEY \
  LD_PRELOAD="$SHIM/libpulse.so.0" \
  APULSE_PLAYBACK_DEVICE="$PLAYBACK_DEVICE" \
  /usr/local/bin/soloist \
    --device-name "$DEVICE_NAME" --api-key "$API_KEY" \
    --data-dir /var/lib/soloist/data --cache-dir /var/lib/soloist/cache \
    --ws 127.0.0.1:9878 --initial-volume 50 --cache-size 1024
```

`/etc/systemd/system/soloist.service`:

```ini
[Unit]
Description=Spotify Soloist (ALSA)
After=network-online.target sound.target
Wants=network-online.target

[Service]
Type=simple
User=soloist
Group=audio
ExecStart=/usr/local/bin/soloist-run
Restart=on-failure
RestartSec=5

[Install]
WantedBy=multi-user.target
```

To turn diagnostics on for one run without editing anything, a drop-in
is enough:

```sh
sudo systemctl edit soloist.service
# [Service]
# Environment=APULSE_DIAG=1
sudo systemctl restart soloist.service
journalctl -u soloist.service -f
```

The library's lines arrive on stderr prefixed `soloist-shim:`, interleaved
with Soloist's own, so one journal holds both sides.

## Choosing the device

`APULSE_PLAYBACK_DEVICE` is the ALSA device string, exactly what you would
give `aplay -D`. The library opens it with the format and rate Soloist
delivers, 32-bit float at the track's rate, and does not negotiate
anything else: if the device refuses that format or that exact rate, the
open fails and the diagnostics say which. That is deliberate, and it
means one thing for the device string: put a `plug` in front of the
hardware, so ALSA converts the format and resamples when the card needs
it.

| Device string | When |
|---|---|
| `plughw:CARD=sndallodigione,DEV=0` | a card by name, the usual choice; `aplay -L` lists the names |
| `plughw:1,0` | the same card by number; numbers can change across boots, names do not |
| `plug:dmix:sndrpihifiberry` | the card shared with other ALSA players through `dmix`; the library's stream is mixed with theirs; the card's name or number comes straight after `dmix:`, see below |
| `_audioout` | a named PCM from your own `asound.conf` chain (moOde's output chain), when that chain already converts |
| `default` | whatever ALSA's default resolves to on the host; fine on a desktop, rarely what you want on a player |
| `hw:CARD=X,DEV=0` | only if the card itself takes float at every Spotify rate; most do not, and the open then fails with `pcm open ... failed` |

Four facts behind the table:

- Spotify material is 44.1 kHz, and some podcasts and some tracks are
  48 kHz. A card fixed at 48 kHz refuses 44.1 kHz without `plug`; the
  diagnostic line is `pcm rate 44100 refused (near=48000)`. With
  `plughw` the same card plays everything.
- The library never picks S16 or S32 for you. On a chain that includes
  software plugins, choosing a narrower format at this point can become
  the format the hardware opens, and the stream then runs at the wrong
  speed. `plug` picks the card's native format and converts.
- `dmix` runs the card at one fixed rate, 48 kHz unless your ALSA
  configuration sets another (`defaults.pcm.dmix.rate`). Through
  `plug:dmix` every 44.1 kHz track is therefore resampled, by ALSA's
  `speexrate` converter where that plugin is installed and by linear
  interpolation where it is not. Set the rate of the `dmix` to 44100 if
  most of what you play is Spotify, or use `plughw` and the hand-over
  file to keep the stream at its own rate.
- A device named inside `plug:` cannot carry `NAME=value` arguments
  as it stands. ALSA reads `plug:dmix:CARD=sndrpihifiberry` as an
  argument of `plug` called `dmix:CARD` and refuses the string; the
  diagnostic is `pcm open ... failed: No such file or directory (ALSA:
  Unknown parameter dmix:CARD)`. Give the card straight
  after `dmix:`, as in the table, or put the inner device in quotes:
  `plug:'dmix:CARD=sndrpihifiberry,DEV=1'`, which is how a device other
  than the card's first is named. The quotes are part of the string and
  have to reach the library. A shell removes them unless the whole value
  is inside double quotes, as in
  `APULSE_PLAYBACK_DEVICE="plug:'dmix:CARD=sndrpihifiberry,DEV=1'"`;
  the `pcm open` line of the diagnostics shows the string as the library
  received it.

If the card is in use by another program, the library waits and retries
rather than failing; see [Sharing the card](#sharing-the-card-with-another-player).

## Volume

Soloist receives the volume set in the Spotify app and tells the library
through the Pulse API. What happens next is your choice.

**The library scales the samples (default).** Leave
`APULSE_EXTERNAL_VOLUME` unset. The Spotify volume slider works; the
card's mixer is untouched. This is software volume applied in float
before conversion, so it costs nothing in quality at normal listening
levels. `--initial-volume` on Soloist's command line sets where the
slider starts.

**Your mixer owns the fader.** Set `APULSE_EXTERNAL_VOLUME=1`. The
library passes the samples at full scale and ignores the Spotify volume.
Use this when the DAC or your system has a hardware or software mixer
you prefer, and drive that mixer from Soloist's volume events (Soloist
publishes them on its WebSocket API, the `--ws` address). If nothing
drives the mixer, the Spotify slider does nothing: that is the expected
consequence, not a fault.

**A fixed offset.** `APULSE_OUTPUT_TRIM_DB=-6` applies a constant gain
before the write, between -12 and +12 dB, independent of the volume
model above. Use it to level-match Spotify to your other sources. Values
above 0 can clip loud material; the library does not limit.

## Sharing the card with another player

Two players cannot open one ALSA card at the same time. There are two
ways to live with that.

**Mix.** Point the library at `plug:dmix:<card>` and let every player
do the same. ALSA mixes, nobody waits, and the card is never handed
over. This is the simplest answer when all players on the box can use
`dmix`. [Choosing the device](#choosing-the-device) has the form of the
name.

**Hand the card over on request.** This is what `APULSE_YIELD_PATH` is
for. It names a file. When that file exists, the library closes the
card; when the file is gone and Soloist next asks to play, the library
opens the card again. Your other player, or the script that starts it,
owns the file:

```sh
# before starting the other player
touch /run/soloist/release-card
sleep 0.3                      # the library starts the close within 50 ms
squeezelite -o hw:CARD=sndrpihifiberry ...

# when the other player has finished
rm -f /run/soloist/release-card
```

What happens, in order:

1. The library sees the file within 50 ms and closes the card: it looks
   every time the device wakes it, and every 50 ms on its own for as long
   as it holds the card, so the hand-over does not wait for Soloist to
   call. The close runs on a thread of its own: the diagnostic `pcm
   close handed off keep=1` is written when it is started, and the card
   is free for the other player when ALSA's close has returned. Audio
   already queued inside the library at that moment is dropped, whether
   Soloist plays or is paused, and is not played later; the position
   Soloist sees is held where playback stopped. For a stream that plays
   the card is asked once more what it still holds before it is closed;
   a card that no longer says leaves the position it last told. A card
   that fails in that same moment is given up in the same way.
2. While the file exists, every attempt by Soloist to play is deferred.
   The library checks for the file every 50 ms and does not touch the
   card. The diagnostic is `pcm wait DEV: the hand-over file PATH is
   there`, once for each wait. For as long as the file keeps a stream
   off the card, Soloist is told 0 for that stream's write position and
   0 for its read position, whatever it has written; what it writes is
   kept and counted all the same. Told the count of what it has written
   with no card to play it, Soloist stays at `buffering` for as long as
   the file is there, and a player that removes the file when Soloist
   reports `playing`, as the Volumio plugin does, depends on that
   report.
3. Once the file is gone Soloist is told the positions as they are
   counted, and the card is opened again. A stream that waits
   to play has a timer for that and is given the card within 50 ms. A
   stream that was playing when the card was taken, and to which Soloist
   has written nothing since, is given it at Soloist's next write, and a
   paused one when Soloist next resumes it. If the other player still
   holds the card, the library retries with a back-off of 50, 100, 200,
   400 and then 800 ms, for as long as Soloist wants to play. What
   Soloist writes in that time is kept. Neither a write nor a repeated
   call to play is a retry of its own; a resume after a pause is one, at
   once. The diagnostics name the process that holds the card: `pcm wait
   plughw:... holder=squeezelite` once, and after seven waits `pcm open
   ... failed: Device or resource busy holder=...` once. It keeps
   retrying.

**A card that is held while the file is not there.** Naming a hand-over
file says that the card is shared by hand-over: whoever has it gives it
back when Soloist plays. The file need not be there every time another
player has the card. A player that writes the file when it takes the card
from Soloist has not written it after its own start, or after a start of
Soloist, while its other source plays. With a hand-over file named, the
library therefore treats a card it finds held by another program as a
card that was handed over:

- A stream that Soloist connects paused, as it does at every start, tries
  the card at the connect, once, when the file is not there. Soloist
  fills the stream before it tells it to play, and it goes by the
  positions it is told while it fills it, so whether the card is held has
  to be known by then. A card that is free is opened and kept, not
  started and given nothing, until Soloist tells the stream to play; it
  is given up as in step 1 if the file appears. A card that is held
  stays with its holder, and nothing is tried again until Soloist tells
  the stream to play.
- A stream that Soloist keeps is tried again, once, each time Soloist
  flushes it while it is paused and has no card: that is how Soloist
  begins the next track, and the last try can be as old as the stream.
  The try ends as the one at the connect does. A stream that waits to
  play is not tried by a flush. A card that is dead at such a flush is
  closed there and tried in the same flush, whether or not a hand-over
  file is named: the library waits for that close, for 50 ms at most,
  and does not leave the try to a timer that would come due after
  Soloist has begun to fill the stream.
- For as long as the last try found the card held, Soloist is told 0 for
  both positions, as in step 2, from before it fills the stream, and what
  it writes is kept and counted. Once Soloist has told the stream to
  play, the library retries as in step 3 and opens the card when the
  other program lets go; from then on Soloist is told the positions as
  they are counted.

As in step 2, Soloist reports `playing` while it waits for the card, and
nothing sounds until the other program has let go.

The library never creates or removes the file. With the variable unset
there is no hand-over: the card stays open from the first sound until
Soloist disconnects, which is the right setting for a box where Soloist
is the only player or where `dmix` does the sharing. Nothing is tried
before Soloist tells a stream to play, and a card that another program
holds then is retried as in step 3 with Soloist told the count of what it
has written: nobody has said that the card comes back, and Soloist stays
at `buffering` until it is free.

## Buffering and latency

Soloist asks the Pulse side for a target buffer length, `tlength`, and
the library sizes its own ring and the ALSA buffer from that. A larger
buffer rides out hiccups; a smaller one makes pause, seek and the volume
slider react sooner. The diagnostic line printed when Soloist opens its
stream shows the figure in bytes:

```text
soloist-shim: connect corked=1 yield=0 tlength=705600 minreq=35280 rate=44100
```

At 44.1 kHz stereo float, 352800 bytes is one second, so that request is
two seconds. `APULSE_MAX_TLENGTH_MS=500` caps it at half a second;
Soloist's request stands when the variable is unset. A cap is worth
setting on a chain whose own latency already adds to the total, and on a
box where a two-second pause before the slider takes effect is a
complaint. Below about 200 ms the buffer no longer absorbs a busy CPU.
The least is 20; `0` is no cap, and a cap longer than the request changes
nothing.

The ALSA period is chosen near Soloist's `minreq`, and while the card is
running the library writes at most two periods per wakeup whatever the
card reports free, so a chain that advertises a large free space is not
filled in one go.

## Diagnostics

`APULSE_DIAG=1` turns on the library's diagnostic lines on stderr, each
prefixed `soloist-shim:`. Unset, the library prints nothing at all. The
variable is read once at load.

A healthy start, annotated:

```text
soloist-shim: cmdline --api-key scrubbed (37 bytes)      key removed from argv, two seconds after load
soloist-shim: pa_context_new                              Soloist's Pulse calls, by name
soloist-shim: context ready
soloist-shim: pa_stream_new_with_proplist
soloist-shim: connect corked=1 yield=0 tlength=705600 minreq=35280 rate=44100
                                                          the stream and the buffer Soloist asked for
soloist-shim: cork 0 pcm=0                                Soloist started playback (cork 0 = play, 1 = pause)
soloist-shim: pcm open plughw:CARD=sndallodigione,DEV=0 period=4410 buffer=88200 rate=44100 client_fmt=5 alsa=FLOAT_LE
                                                          the card opened: period and buffer in frames, the format written
soloist-shim: write 32768 -> 32768 queued=32768 paused=0 pcm=1
                                                          the first eight writes are logged, then one line says they stop
soloist-shim: pa_stream_write (further calls not logged)
```

With a hand-over file named, and not there, the card is tried when the
stream is connected: `pcm open`, or `pcm wait DEV holder=NAME` for a card
that is held, follows `connect` at once, and with the card open the line
after it reads `cork 0 pcm=1`. The same line follows `flush ring pcm=0`
of a paused stream.

Every line the library can print:

| Line | Meaning |
|---|---|
| `cmdline --api-key scrubbed (N bytes)` | the API key was overwritten on Soloist's command line |
| `environment API_KEY scrubbed (N bytes)` | the value of `API_KEY` was overwritten in Soloist's environment |
| `context ready` | Soloist connected its Pulse context |
| `connect corked=C yield=Y tlength=T minreq=M rate=R` | Soloist opened its stream; `T` and `M` in bytes after any cap; `Y` is 1 when a hand-over file is present at that moment |
| `pcm open DEV period=P buffer=B rate=R client_fmt=F alsa=FMT` | the card opened; `P` and `B` in frames; `FMT` the format written |
| `pcm wait DEV holder=NAME` | the card is busy; retrying; `NAME` is the process holding it, which is Soloist itself when another stream of it, or a close that has not returned, has the card. With a hand-over file named it is also written when Soloist connects a paused stream and the card is found held: that try is the only one until Soloist tells the stream to play |
| `pcm wait DEV: the hand-over file PATH is there` | Soloist wants to play and the hand-over file keeps the card closed; written once for each wait; the library looks for the file every 50 ms |
| `pcm wait DEV: an earlier close of the device has not returned, the device is opened without it` | the library closed the device (a hand-over, a device that died, a disconnect) and that close has not come back within three seconds; it is waited for no more, and the device is opened beside it; written once for each such close |
| `pcm close: no thread for it (ERR), closed in place` | the system refused the thread a device is closed on; the device was closed all the same, by the call that gave it up |
| `pcm open DEV takes long, the client is not kept waiting for it` | the open has not come back after half a second and goes on by itself; Soloist's calls are answered meanwhile, and the stream is given the device when it comes: `pcm open`, or one of the lines below, then follows |
| `pcm open DEV given up, the card is asked back` | the hand-over file appeared before such an open had come back; the device is closed as it comes, and opened again when the file is gone and Soloist plays |
| `pcm open DEV given up, no memory to wait for it` | the system had no memory for the timer that looks after such an open; the device is closed as it comes, and opened again at the next try |
| `pcm open DEV failed: Device or resource busy holder=NAME` | still busy after seven retries; retrying every 800 ms |
| `pcm open DEV failed: ERR (ALSA: TEXT)` | ALSA did not open the device string; `ERR` is its error and `TEXT` the first thing ALSA said about it, when it said anything; written once for as long as the error is the same; the library keeps retrying |
| `stream refused: it cannot be carried (rate=R channels=C client_fmt=F)` | the program asked for a stream in a sample format, or with a rate or a channel count, that the library does not carry; it gets no stream. Soloist's own is never refused |
| `pcm open DEV failed: WHAT (rate=R channels=C client_fmt=F)` | the device was opened and refused what Soloist plays, which is in the brackets; `WHAT` is the part refused: `the sample format is refused`, `the rate is refused`, `the channels are refused`, `no period is accepted`, `no buffer is accepted`, `the parameters are refused`, `the device is not prepared`, `the device offers nothing`, `interleaved samples are refused`, `it has no descriptor to wait for`, or `out of memory`; written once until the device has been open again; the library keeps retrying |
| `pcm open DEV: the device keeps its own wake-up: ERR` | the device did not take how much room it is to have before it says so; it plays, and is written to as often as it asks by itself |
| `mainloop poll of N failed: ERR` | the system could not say which of `N` descriptors are ready; the library asks again every 25 ms, and its timers go on; written once until it succeeds |
| `pcm rate R refused (near=N)` | the card does not do rate `R`; use `plughw` or `plug`; written once, as the line above |
| `cork 1 pcm=1` / `cork 0 pcm=1` | pause / play; `pcm=1` means the card is open |
| `flush ring pcm=1 drop_unsafe=0 avail=N` | a seek or a track change discarded the queued audio; `drop_unsafe=1` says that a `prepare` left the device dead earlier on this stream, and that this flush closes the device and opens it again. A negative `avail` is the device answering the flush with an error; but for -11 and -77 that device is closed and opened again too |
| `volume V of 65536` | Soloist set its volume to `V`, and the library scales the samples to it; `65535` and `65536` are both full, and leave them as they are. With `left to the mixer` behind it `APULSE_EXTERNAL_VOLUME` is set and the library does not touch them. Written when the volume changes |
| `write N -> M queued=Q paused=P pcm=C` | one of the first eight writes; `M < N` is a write of which only a part was kept, because the library holds 4 MiB, or the stream's `maxlength`, already |
| `write N refused: WHY` | the write was not whole frames, or the stream is not connected; nothing of it was kept |
| `write N asks for another place (offset=O seek=S), appended` | the program asked to write at another place of the stream than its end, which the library does not do; the audio follows what was written before |
| `ring dry, pcm STATE delay=D wait=Wms` | Soloist stopped supplying audio; the card still holds `D` frames (`-1`: it would not say); the library looks again in `W` ms |
| `underflow after N ms, pcm STATE delay=D` | the dry spell was real; Soloist has been told, once, `N` ms after the ring ran dry |
| `poll descriptors ERROR` | the device was asked what its descriptors report and answered with an error, as the plug-in of a sound service does whose service has gone; it is treated as a poll error |
| `poll error, pcm XRUN` | the card ran empty and its descriptor reported it; recovered with one prepare, position held. The line that follows says why it ran empty |
| `pcm ran empty: the stream was paused and flushed, the device was given nothing more` | by design, and nothing is lost. After a pause with a flush (playback moved to another player, a seek, a track change) the library gives the card nothing more; the card plays out what it holds and stops. Written when the card is found empty, which may be only when the stream is told to play again. A stream that is told to play while the card still plays is fed again in time, and a card that runs empty after that is an underrun |
| `pcm ran empty: the client had written nothing more for it` | Soloist gave nothing more to play, and the card played out the last of what the library held: the end of a playlist, a stall on Soloist's side, a flush of a stream that plays. Also written when Soloist writes again only after the card has run empty, though the card is found empty later |
| `pcm underrun: the device ran empty while the library was feeding it (ring=N bytes, paused=P)` | an underrun. The library held `N` bytes for the card, or with `paused=1` was giving it the silence of a paused stream, and the card ran empty all the same: the library's thread did not get to write in time. Of the three this is the one that tells of a player that does not keep up |
| `avail ERR` / `writei ERR, avail=N` | an ALSA error on the I/O path; recovered with one prepare. `avail Broken pipe` is the card found run dry, and nothing is wrong: it is written at the end of a playlist, with the `underflow` line, and when a stream that was emptied (a seek, a track change) stayed paused for longer than the card holds audio and is then told to play. The card is prepared and the next audio plays. The line that follows says why the card ran empty |
| `pcm prepared, its descriptor still in error` | the prepare succeeded and the card's descriptor reports an error all the same: the far end of the device has gone. The handle is dead; `pcm dead, reopen scheduled` follows |
| `pcm stopped N times in a row without playing what it was given` | the card was recovered each time without an error and failed again at once: it answered the next write with an error, or took audio and stopped before it could have played a third of it. The handle is taken for dead; `pcm dead, reopen scheduled` follows. A card that runs empty because the audio came late is never counted |
| `pcm prepare failed` / `pcm dead, reopen scheduled` | the handle is dead; closed and reopened away from the I/O thread. Under a stream that plays the stream's timer opens the card again, 50 ms later; a device that died within 800 ms of its open is waited for longer each time, 100, 200, 400 and then 800 ms, until one has stayed whole for 800 ms; a paused stream that is flushed opens it in that flush, once the close has returned. If the hand-over file is there at that moment, `pcm close handed off keep=1` stands in the place of `pcm dead, reopen scheduled`: the dead handle is given up as at any hand-over, see [Sharing the card](#sharing-the-card-with-another-player) |
| `pcm close handed off keep=1` | the card was released on request, position held; `keep=0` on disconnect |
| `stream disconnect` | Soloist closed the stream |
| `pa_NAME` | a Pulse call Soloist made; the frequent ones log eight times, then `(further calls not logged)` |
| `mainloop stop` | shutdown |
| `mainloop stop: the loop has not ended after 2 s, waiting for it` | Soloist ends its audio while another of its threads keeps the library's lock or a callback of its own does not return; the stop returns when that is over |

Soloist's own lines worth knowing, with `-v`: `eof at` and `written eos
to driver` at the end of a track, `is buffering` and `Starting playback`
around a stop and a start, `tryStartPlayback failed` while it waits to
have enough audio to start.

In a list of Soloist's threads, as `top -H` gives it, the library's own are
`shim-loop`, which feeds the card, `shim-open` and `shim-close`, which are
there while a device is opened or closed, and `shim-key`, which is gone two
seconds after the load.

A dry spell that recovered, which is what a brief stall on the Soloist
side looks like now:

```text
soloist-shim: ring dry, pcm RUNNING delay=3300 wait=94ms
soloist-shim: poll error, pcm XRUN
soloist-shim: pcm ran empty: the client had written nothing more for it
soloist-shim: underflow after 94 ms, pcm PREPARED delay=0
soloist-shim: pa_stream_cork
soloist-shim: cork 1 pcm=1
...
soloist-shim: cork 0 pcm=1
```

## Environment reference

| Variable | Meaning | Unset means | Example |
|---|---|---|---|
| `APULSE_PLAYBACK_DEVICE` | the ALSA device string | `plug:volumio`; set it on any other host | `plughw:CARD=sndallodigione,DEV=0` |
| `APULSE_YIELD_PATH` | hand-over file: the card is closed while the file exists, and a card found held by another program is treated as handed over | no hand-over; the card stays open until Soloist disconnects | `/run/soloist/release-card` |
| `APULSE_MAX_TLENGTH_MS` | cap on the buffer length Soloist asks for, in milliseconds, 20 at the least | Soloist's request stands | `500` |
| `APULSE_EXTERNAL_VOLUME` | `1`: pass samples at full scale, your mixer owns the fader | the library scales the samples to the Spotify volume | `1` |
| `APULSE_OUTPUT_TRIM_DB` | fixed gain in dB, -12 to +12, applied before the write | 0 dB | `-6` |
| `APULSE_DIAG` | diagnostic lines on stderr | quiet | `1` |

The names are historical and stay as they are. Set them before Soloist
starts.

A number is digits, with a sign and a decimal point where it needs them. One
with something after it (`-6dB`) or beyond its limits is used as far as it
goes, a value that is no number is not used, and with `APULSE_DIAG=1` the
library says so once: `APULSE_OUTPUT_TRIM_DB=-6dB is taken as -6`.

## What the library guarantees on every device

Soloist sees one Pulse stream and does not know whether the descriptor
underneath is a kernel PCM or a software plugin. The behaviour it can
rely on is the same for both.

- The open format is the client format at the client rate. Exact rate or
  the open fails. A `plug` in the device string is the converter; this
  library does not pick S16 or S32 and does not `set_rate_near`.
- The open of a card does not pay for a hook of ALSA's configuration
  that cannot run in Soloist's process. ALSA runs the hooks at the first
  lookup a process makes in its configuration and takes them out, run or
  failed. Where PulseAudio's ALSA plug-ins are installed, their hook
  loads a module that asks `libpulse` for names this library does not
  have, and fails. The library looks the device up before it opens it:
  the hook fails that lookup, the open succeeds, and the diagnostics say
  once what ALSA said. The lookup searches a configuration it holds, so
  that an update made meanwhile by another thread cannot free it:
  alsa-lib 1.1.2 and later hand the configuration out held. The two
  calls for it are optional to the library. With an older alsa-lib it
  loads all the same, and the lookup updates the configuration and goes
  by the global one.
- A device is waited on through every descriptor it gives, and is asked
  what they report as ALSA has a caller ask: with all of them at once, in
  the device's order, each with what the device asked it to be polled
  for. A kernel card, `dmix` and `plug` over them give one descriptor; a
  plug-in may give more, and it is read the same way.
- A device that has not started is not waited for. After an open, and
  after a recovery that prepared the device, what the library holds is
  written on the loop's next turn, whether or not the device's descriptor
  says there is room; once the device runs, the library writes when the
  descriptor says so. A device is free to say so only once it runs, and
  it runs once it has been written to. This is the order of ALSA's own
  example of a player that polls: write first, poll once it runs.
- The played position is in client bytes: `write_index` minus the ring
  minus `snd_pcm_delay` on the PCM this library opened. A finished frame,
  including the last frame of a stream, is reported exactly. The read
  index never goes backwards. A paused stream is told the position at
  which it was paused: the card is read once more at the pause, so the
  figure does not depend on when Soloist last asked. What the card still
  held at the pause is played out under the pause and is counted once
  the stream plays again. A card that had run dry by the pause holds
  nothing, and all it was given counts as played, also when it is the
  question of the pause that finds it dry: a card can read as running
  until it is asked, as one behind `dmix` does, and the library goes by
  what the card is after the question. One that does not say what it
  holds and has not run dry leaves the position it last told. The same
  holds at a hand-over. While the stream is paused the card is not
  asked. When Soloist asks about a card that is gone or suspended, which
  does not say what it holds, the position it last told stands as well:
  the card has not played what it held. Any other card that does not
  say, and has not run dry, is taken to hold nothing when Soloist asks,
  so that a card which plays and cannot say keeps its position moving.
  While the hand-over file keeps a stream
  off the card, and with a hand-over file named while the stream's last
  try found the card held by another program, Soloist is told 0 for both
  positions ([Sharing the card](#sharing-the-card-with-another-player));
  the count underneath stands, and it is what Soloist is told again
  afterwards.
- One underflow per dry spell, when the ring is empty and the device
  holds nothing, including a dry spell the poll descriptor never reports.
  The library waits for what the device says it still holds, plus 20 ms,
  then looks: a device that has stopped or reports nothing left is dry; a
  device still running whose delay has moved since the last look, down as
  it consumes or up by a frame as a pointer estimate steps back, is
  playing, so the new figure is waited out and the look repeated; one
  whose delay is exactly where it was is a software plugin with a stuck
  figure, and it is dry. A device that will not say gets the whole buffer.
  After twice the buffer the spell is over whatever the device says,
  unless its figure has gone down as the time went by: then it really
  holds that much, and it is waited for. The next write that queues data
  ends the spell, as do a flush and a hand-over of the card: a ring that
  is still dry when the card is back is a new spell, and Soloist is told
  again. A poll error on the descriptor goes through the same recovery
  as any underrun: position sampled, clock frozen, one prepare, a line
  in the diag. The next unpaused write restarts a `PREPARED` device.
  The recovery says why the device ran empty, because ALSA reports an
  underrun for all of it: the stream was paused and flushed and the
  device was given nothing more, the client had written nothing more,
  or the device ran empty while the library was feeding it. The reason
  is the last thing the library did before the device was found empty,
  and it stands until the device takes frames again. It also ends when
  the client writes again, or tells the stream to play, while the device
  still plays what it holds: the feeding has begun again in time, and a
  device that runs empty after that is an underrun.
  After the prepare the descriptor is asked once more. One that reports
  an error all the same is not the descriptor of a device that ran and
  stopped: the device is dead, closed, and opened again by the stream's
  timer, and the loop is not woken by it at every turn.
- The timer that opens a dead device again is set for 50 ms. A device
  that dies within 800 ms of its open was not whole, and the wait for the
  next goes on where the last stood: 50, 100, 200, 400 and then 800 ms,
  the waits of a device that is not opened, with a refused open in
  between as one more step. A card that opens and dies for as long as
  something is wrong with it is so opened no more than once in 800 ms
  after the first four tries, and is tried within 800 ms of being whole
  again. A device that has stayed whole for 800 ms ends this, and its
  death is waited for 50 ms. A device that is replaced without having
  failed, as at every flush of a stream on which a `prepare` once left a
  device dead, has not died at once: its replacement is waited for 50 ms.
- `pa_stream_write` keeps what it is given, also beyond the room that
  `pa_stream_writable_size` tells: the library's buffer is made longer, up
  to the 4 MiB a PulseAudio server keeps, or the stream's `maxlength` if
  that is less. Beyond that the whole frames that fit are kept and counted,
  and the call succeeds all the same: Soloist will not uncork if it fails.
  A write that is not whole frames, or to a stream that is not connected,
  is refused.
- Cork keeps the PCM and feeds silence while it runs. A device that has
  stopped is not started with silence and not polled; it waits for
  Soloist to play. Flush drops the ring and keeps the handle; the one
  exception is in [Notes from deployments](#notes-from-deployments). The
  PCM is closed only on hand-over or disconnect, never from the I/O
  callback.
- While running, one wakeup writes at most two periods.
- A cork, a flush, a timing update and the calls on the context run on
  the loop's next turn, and each holds its stream or context until then:
  Soloist may disconnect and release either straight after the call. An
  operation the loop never ran is cancelled when the loop is freed, and
  lets go then. A stream that is no longer connected opens no card.
  What such a call turns off is off in the turn it runs in: the loop
  tells an event of readiness only for what the event still asks for,
  so a stream that is paused and flushed gives its device nothing more,
  also when the poll of that turn had found the device ready. An error
  is told whatever the event asks for.
- `--api-key` on Soloist's command line is overwritten two seconds after
  load, and on the first `pa_*` call, so `ps` and log uploads do not show
  the secret. So is the value of `API_KEY` in its environment.

## What this library is not

A request for exclusive `hw:`, no float, no plug, no resampling, DSD, or
a second client is not another function and not another host. Soloist
hands this library a Pulse stream; the library writes that stream's
format at that stream's rate, and `plug` converts to what the card
opens. A DAC showing 44100 Hz `S24_LE` under a float stream is `plughw`
converting. Bit-perfect from Spotify is not available on this path. The
controls that do belong to you are the device string and
`APULSE_EXTERNAL_VOLUME`. A request that needs a Pulse server or a
bit-perfect hop is a different product.

## Versions, archives and pinning

A release is a tag `shim-v<version>` on this repository, built by CI
from that commit in Debian 12 containers, the ARM ones under QEMU. The
artefact is `soloist-shim-<version>-<arch>.tar.gz`, one per userspace:
`amd64` (x86_64), `arm64` (aarch64), `armhf` (armv7l). Each archive holds
`libpulse.so.0`, `SOURCE_REVISION` and `LICENSE`; `SHA256SUMS` on the
release page carries the digests.

From 0.2.13 on, each release also carries the library on its own,
`libpulse-<arch>.so.0`, the same bytes as the `libpulse.so.0` in the
archive of that architecture. It is for a build system that takes one
file by address and digest and does not unpack archives. Save it as
`libpulse.so.0`: that is the name Soloist loads. On release 0.2.13 the
digests of the three are in `SHA256SUMS-libpulse`, added beside the
release's original `SHA256SUMS`; from the next release on they are in
`SHA256SUMS` itself.

What you pin is the tag and the `SOURCE_REVISION` inside the archive;
they identify the bytes. The soname is `libpulse.so.0` and does not
change. `SOVERSION` is 0. The version of any product that bundles this
library is not this library's version.

The built library needs glibc 2.34 or later. Every system that runs the
official Soloist binary natively already has a newer one, so this is
never the constraint.

Soloist builds the library has been checked against:

| Soloist | Names it looks up | Played through the library on |
|---|---|---|
| 2.1.1.29 | the 48 of `ABI.txt`, on x86_64 and arm32 | Volumio 4, x86_64 and 32-bit ARM, `plug:volumio`, library 0.2.17 |
| 2.1.1.29 | the 48 of `ABI.txt`, on arm32 | Volumio 4, 32-bit ARM, Raspberry Pi Zero 2 W with a USB DAC, `plug:volumio`, library 0.2.16 |
| 2.1.1.27 | the 48 of `ABI.txt`, on arm64 | Debian 13 (trixie), 64-bit ARM, the system's glibc 2.41 and alsa-lib 1.2.14, `plughw` on the card, no PipeWire or PulseAudio installed, library 0.2.15 |
| 2.1.1 | the 48 of `ABI.txt`, on x86_64, arm64 and arm32 | Volumio 4, 32-bit ARM, `plug:volumio`, library 0.2.13 |
| 1.4.0 | not compared; none was missing at startup | Volumio 4, 32-bit ARM, `plug:volumio`, library 0.2.13 |
| 1.3.7 to 1.3.10 | the 48; the list was taken from 1.3.7 | Volumio, piCorePlayer and moOde |

A Soloist build stops starting 90 days after it was built, so the older
rows age out on their own.

A release is published as a pre-release and promoted by hand. What has
been played, and with which library, is in the table above. Changes are
in [CHANGELOG.md](CHANGELOG.md).

To check a running Soloist against a release:

```sh
pid=$(pidof soloist | tr ' ' '\n' | head -1)
lib=$(grep -m1 -o '/[^ ]*libpulse.so.0' /proc/$pid/maps)
sha256sum "$lib"; cat "$(dirname "$lib")/SOURCE_REVISION"
```

and compare with the archive you unpacked.

## Troubleshooting

| Symptom | Likely cause | What to do |
|---|---|---|
| Spotify shows the device, playing shows no sound, diag says `pcm open ... failed: No such file or directory` | the device string names nothing | `aplay -L`; use the `plughw:CARD=...` form |
| `pcm rate 44100 refused (near=48000)` | the card is fixed at another rate and there is no `plug` | `plughw:` instead of `hw:` |
| `pcm open ... failed: the sample format is refused` or `the channels are refused` | the card does not take float, or the channel count, and there is no `plug` | `plughw:` instead of `hw:` |
| `pcm open ... failed: Invalid argument (ALSA: ...)` | ALSA does not accept the device string, or a device behind it did not open | the text after `ALSA:` is what ALSA objects to; `aplay -D` with the same string prints all of it |
| `pcm wait ... holder=NAME` then `Device or resource busy` | another player holds the card | `dmix`, or the hand-over file around the other player. With a hand-over file named Soloist reports `playing` while it waits, and whoever shares the card by hand-over is expected to let go of it then |
| `pcm open ...: a lookup in alsa's configuration failed before it: No such file or directory (ALSA: Cannot open shared library libasound_module_conf_pulse.so ...)`, once after a start | PulseAudio's ALSA plug-ins are installed, and their configuration hook cannot run in Soloist's process | nothing: the card is open and plays. The line says what ALSA said |
| Sound at the wrong speed, pitched | a chain in front of the card opened a different rate or format | give the library the `plughw` of the card, not a chain that renegotiates |
| The Spotify slider does nothing | `APULSE_EXTERNAL_VOLUME=1` with nothing driving the mixer | unset it, or drive the mixer from Soloist's volume events |
| Too loud or too quiet against other sources | levels differ by design | `APULSE_OUTPUT_TRIM_DB` |
| A track plays to the end and never advances; Soloist logs `Starting playback` every 5 s | a library older than 0.2.10 | update |
| Audio stops mid-track, Soloist logs `tryStartPlayback failed` every 200 ms, the card reads `PREPARED` | a library older than 0.2.11 | update; if it recurs on 0.2.13, report with the `ring dry` and `underflow` lines |
| `ps` shows the real API key | the library was not loaded at exec | use `LD_PRELOAD`, check the path; the diag's first line confirms the scrub. Or save the key with `soloist setup-api-key` and drop `--api-key` |
| `LD_PRELOAD` or `LD_LIBRARY_PATH` is set and the library is never loaded | the dynamic loader ignores both for a set-user-ID or set-group-ID program and for one that gains file capabilities | start Soloist as its own user from the service manager, not through a set-ID wrapper, and give the binary no capabilities |
| Soloist plays, the device is silent and the diagnostics never show `pcm open` | Soloist reached PipeWire and did not ask for PulseAudio | run Soloist where PipeWire is not within its reach; see [How it works](#how-it-works) |
| `symbol lookup error` or `undefined symbol: pa_...` at startup | a Soloist newer than the ABI list | report the name; see [How it works](#how-it-works) |
| Silence after another player used the card; diag says `pcm wait ... the hand-over file PATH is there` | the hand-over file is still present | remove it; the library opens the card within 50 ms if Soloist is playing, otherwise on its next play |
| Silence after a hand-over or a device fault; diag says `pcm wait ... an earlier close of the device has not returned` | the device, or an ALSA plugin in front of it, does not return from its close | the card is opened as soon as it can be had; if `Device or resource busy` with Soloist's own name follows and stays, restart Soloist, and report the device and its ALSA configuration |

## Reporting a problem

Open an issue on this repository with:

- the platform, the board, the DAC, and the Soloist version from
  `soloist --version`;
- the two confirmation lines from [Quick start](#quick-start), so the
  report is tied to a build;
- `APULSE_PLAYBACK_DEVICE` and the relevant part of your `asound.conf`
  if the device is a named chain;
- the diagnostics: Soloist started with `-v` and `APULSE_DIAG=1`, the
  thirty seconds before the event through the event itself, Soloist's
  lines and the `soloist-shim:` lines together. Redact nothing else;
  the key is already gone from them.

## Building from source

Plain CMake 3.13 or later with `libasound2-dev`:

```sh
cmake -S shim -B build && cmake --build build
ls build/libpulse.so.0*
```

It is compiled with `-O2` unless you ask for something else, by
`CMAKE_BUILD_TYPE` or `CMAKE_C_FLAGS`, and another CMake project can take it
in with `add_subdirectory(shim)`.

A warning of your compiler does not stop the build. The project's own
builds add `-DSHIM_WERROR=ON`, with which it does.

The library is compiled with the protections that distributions compile
theirs with: the stack protector, checked calls of libc, and tables that
are read-only once it is loaded. Every ALSA function it needs is looked up
as it is loaded, so a `libasound` that lacks one is named in the error of
the load; the two it can do without, which came with alsa-lib 1.1.2, stay
optional. The project's own builds fail if one of these is missing.

The Docker matrix builds the three architectures the releases ship, in
the same images CI uses:

```sh
./build-matrix.sh                 # all three
./docker/run-docker-shim.sh amd64 # one
```

Output lands in `out/<arch>/` and nowhere else. `scripts/shim-release.sh
archive <arch>` turns an `out/<arch>/` built from a clean checkout into
the release archive and the bare library, in `dist/`.

## Tests

Regression tests are opt-in (`BUILD_TESTING=ON`) and build no part of
the library. To run them without changing anything:

```sh
docker run --rm --network none -v "$PWD:/src:ro" soloist-shim-builder:amd64 \
  bash /src/scripts/check-shim.sh
```

Fifty-four tests. Thirty-three use controlled ALSA responses without opening
an audio device:

- exact completion across formats, rates and channel counts;
- the stream lifecycle (cork, flush, hand-over, reclaim, recovery; the
  position held at a hand-over is where playback stopped, read from the
  device once more when the library's own look or the client's question
  finds the file, also when the client never asked and when the device
  has run dry, whether it was marked so before or is found dry by that
  very question; a device that does not say what it holds leaves the
  position it last told, and a paused one is not asked; the position a
  paused stream is told is where it stood at the pause, read from the
  device once at the pause, also when the client never asked, and not
  again while the stream is paused or when it is paused once more; a
  device that had run dry by the pause counts as played out, marked so
  before or found dry by the question of the pause, and one that does
  not say leaves the position it last told; a client's question about a
  device that is gone or suspended leaves the position it last told, for
  the question and for a pause or a hand-over after it, while one found
  dry by the question holds nothing and a running one that does not say
  is taken to hold nothing);
- timing precision;
- the formats a stream is made in, and the ones it is refused in;
- the channels a stream and a volume may have;
- the volume and the trim in each format a stream is made in;
- a full buffer that nothing is taken out of;
- writes: refused, kept whole beyond the room the client was told of, and
  cut to whole frames where the library's buffer ends;
- drain and recovery (a device that ran dry and is then paused has all
  it was given counted, as when it is recovered first; a recovery under
  a pause adds nothing);
- the system's clock set back and ahead while the library and the program
  wait;
- a poll that fails, which the loop rests after;
- the values of the settings that are numbers, sensible and not, and what
  is said of them;
- the dry spell (one underflow per spell, on a stopped device, on a
  running device that reports nothing left, on a running device past the
  bound, on one that says it holds more than it does and on one that
  really does, re-arm on write and flush, nothing while corked or without
  a PCM, the poll-error recovery);
- the idle loop (no wake-up for a device that has nothing to play);
- a device that dies (closed, and opened again by the stream's timer
  with what the library held kept; given up as at every hand-over when
  the hand-over file is there, also when the file goes in that moment,
  for a paused stream, and when the card was handed over first; after
  such a hand-over the call that was to take the dead device away sets
  no timer, opens no card for a paused stream and leaves alone a device
  the stream was given since, unless that one has died as well; closed
  with the loop when the loop is freed before it took the device away;
  under a paused stream that is flushed, taken away in that flush and
  the card tried there, once, with no timer left: a device that answers
  the flush with an error, one the I/O path found dead and that was
  still to be taken away, one taken away with its timer not yet due,
  and one whose close is still on its way, which is waited for; a close
  that stays away for 50 ms leaves one more try to the timer that is
  set, and after it the card is tried when the stream is told to play;
  with the
  hand-over file there the device is given up and nothing is tried; a
  flush that runs after the disconnect waits for no close;
  under a stream that plays the loop's next turn and the timer do it; a
  device that is replaced at a flush without having failed is waited for
  from the first wait of the row, and one that is in error at that flush
  goes on with the row);
- operations that still wait when their stream or context goes (a cork,
  a flush, a timing update and the calls on the context each hold what
  they run on; a stream that is no longer connected opens no card; an
  operation the loop never ran lets go when the loop is freed);
- a pause (silence for a running device and nothing else; a stopped
  device left alone and not polled until the stream is told to play);
- the wait for a device (the timer tries after 50, 100, 200, 400 and
  then every 800 ms; what Soloist writes meanwhile is kept and is no
  try, and neither is a repeated call to play, with the card held by
  another program, after a device died and at a hand-over; with no timer
  set the write is the try, and so is the resume after a pause; a pause
  before the timer of a device that died ends that wait, whichever of
  the pause and the death came first, and the resume after it is the
  try, as is a flush when a hand-over file is named and as none is
  without one);
- the loop's sleep (it waits until its next timer is due and does not
  turn without a pause while the timer is still ahead);
- the first write (a device that has not started is written to on the
  loop's next turn, once for each turn, until it runs, and a device that
  runs is waited for; a recovery asks for that turn itself, with no call
  of the client; a stream flushed or paused before that turn is left
  alone; one told to play with nothing to give is found dry; a card
  that ran dry under a stream that was emptied and left paused is
  prepared once when the stream is told to play, kept, and written to on
  the loop's next turn, with no underflow told; a stream the client has
  let go of is not written for, and a write the loop never made lets go
  when the loop is freed);
- the positions the client is told (the layout a client built with a
  64-bit time reads; 0 for the write and the read position while the
  hand-over file keeps the stream off the device, corked or told to
  play, with the count, what was written and the playing field as they
  are and no open of the device tried; the positions as they are counted
  without the file, with a device and without one, and after a
  hand-over; with a hand-over file named and not there, the one try of
  the card at a corked connect, and 0 for both positions from before the
  fill for a stream whose last try found the card held, through a pause
  and while the file is there, until a try finds the card no longer held
  or the stream has a device; with no hand-over file named, no try at
  the connect and the count for a card that is held; for a paused
  stream whose device is dead when it is flushed, 0 for both positions
  from the first piece of the fill when the try in that flush found the
  card held, and the count when it did not);
- why a device ran empty (paused and flushed, found by the poll, or only
  when the stream plays again and holds audio; nothing more written by
  the client, also when it writes again before the device is found, and
  after a flush of a stream that plays; an underrun with audio held, and
  one of a paused stream that was fed silence; the reason gone once the
  device has taken frames, and once the client has written again or
  told the stream to play while the device still played; nothing said
  of a device in another error);
- what the loop tells an event that was turned off after the poll, with
  the loop running as it runs under Soloist (a stream that is paused and
  flushed by calls made while the loop was in the poll that found its
  device ready gives the device nothing more, and when the device then
  stops the stream is told, with the pause as the reason; a stream
  that plays and is flushed in the same way has no wait for an
  underflow set; the event of a plain descriptor that is turned off in
  the same way is told nothing, and is told once it is asked for
  again);
- the lookup before an open: each search is made on a configuration
  that was handed out held, and it is let go on every way out, the
  device found or not; where none is handed out the error is told and
  nothing is searched;
- a call to the device that a signal interrupts (the write, the question
  for the room and for the position, the prepare): it is made again, the
  device is neither prepared nor given up and is given everything once; a
  device that answers so every time is asked a few times and given up;
- a stream that the client gives up while the loop tells it of an error:
  the event of its device is told nothing after that, nor is one that the
  client made in the same call;
- an operation that two threads let go of at once: each time is counted;
- a loop that the library did not make, for which there is no context;
- a loop that has no memory for a call of the library, or for a timer: the
  first write to a device is made, a dead device is taken away, and a device
  that is waited for is tried again, with the same waits, all the same;
- a client that lets go of its stream, or of the context, in a call the
  library makes to it: what the library still works on is there until it
  is done.

Three of the thirty-three are a second build of the same program without
the two calls of alsa-lib 1.1.2, which is how the library finds an older
alsa-lib: the lookup updates the configuration and goes by the global
one, and the tests of a card that is waited for and of a device that
died pass as in the first build.

One test runs against ALSA itself, on a test device with no sound
card behind it (`test/pcm_fixed.c`): the open at the device's own rate
and at another; what is written about a device that is not opened, and
how often; the waits between the tries; a device that opens and dies at
once, which is waited for as one that is not opened, with a refused open
in between as one more step, and from the first wait again once a device
has stayed whole for 800 ms; a stream whose every flush replaces its
device, flushed five times in a row, with each replacement waited for
50 ms while it plays and made inside the flush while it is paused; a
device that dies in the moment
of a hand-over; a paused stream that is flushed with a dead device, which
has the card open again, not started, when the flush returns, and plays
what is then filled; a close that does not return; the positions the client is told while
the hand-over file is there and once the device is open; a start as
Soloist makes it with a hand-over file named, on a card that another
program holds until it lets go, on a free card that is opened at the
connect and kept unstarted until the stream is told to play, on a stream
that gave the card up and is flushed and filled again, and with no
hand-over file named; and, with the
loop running
as it runs under Soloist, the hand-over of a card that is idle, a pause
on a device that has stopped, and the first write to a device that does
not say it is ready before it has started: after the open, by the
client's call and by the stream's timer, after a recovery with no
further call of the client, and after a hand-over; and a device whose
descriptor hangs up while its prepare succeeds, before it has started
and while it runs, and which says so or answers the question with an
error: the loop does not turn on it, the device is not
prepared at every turn, the devices that are opened in that time and die
at once are opened less and less often, and the stream has a device that
plays once the far end is back; and a device with two descriptors that
refuses to say what they report unless it is asked with both, in its
order, each with what it asked for: it plays, polled for room and again
after it was polled for nothing, and when its second descriptor hangs up
it is found dead and opened again as the device with one is.

Another is a process of its own, because it is about the first
lookup a process makes in ALSA's configuration. The configuration has a
hook whose module cannot be loaded, as PulseAudio's cannot in Soloist's
process where its ALSA plug-ins are installed. The first open of the
process succeeds, what ALSA said of the hook is written once, and the
next open says nothing of it.

Another, a process of its own as well, opens a device that answers when
the test says so, with the loop running. An open that takes 200 ms is over
when the connect returns. One that takes a second and a half keeps no call
of the client waiting longer than the library's half second: at a connect,
when the stream is told to play, and when the loop is stopped. The stream
has the device when it comes, and plays what was written; a stream paused
meanwhile has it, not started; the device of a stream that was disconnected
is closed as it comes, and the next stream's open waits for that; so is the
device of a stream whose card was asked back, which has it again when the
file is gone; a card that is found held at the end of such an open is waited
for as any other; and without a thread to be had the open is made in the
call.

Another, also with the loop running, plays on a device that fails again
right after every recovery: it answers every write with an error, or takes
what it is given and stops as soon as it starts. The loop does not turn on
it, the log is not filled, no more audio is used up than the time is long,
the device is closed and opened again less and less often, and the audio
goes on once the fault is over. A device that runs empty twelve times in a
row because the client is late is kept, and so is one that is done with the
audio in half the time it lasts.

Thirteen use the built library and only the calls a client makes, each in a
process of its own. In six the threaded loop is stopped while another
thread has the lock, which the stop waits for, also for longer than 2 s;
while another thread waits for a signal, which goes on when it is
signalled; and by the thread that has the lock itself, twice, which has it
twice after the stop; a thread that does not have the lock gives it back,
which changes nothing; and one signal is given while two threads wait, and
both go on. Each time the lock can be had by another thread afterwards. In
the seventh the program is sent a signal of the system right after its
start, one it blocks and waits for, and it is the program that gets it. In
the eighth four threads make calls that the diagnostics write: every line
is whole, and a call that comes often is counted for all threads together.
In the ninth the client uses the loop's timers itself: one fires once for
each time it is given, one without a time does not fire, and timers that
are always due leave the lock to others. In the tenth a program that the
client starts inherits no file of the loop, and a copy of the client that
has not become another program is refused when it connects. In the
eleventh the library's threads have their names, and in the twelfth every
error has a text of its own. In the thirteenth the client is copied again and
again while its other threads are in the middle of calls, with the diagnostics
on, and each copy can ask what went wrong.

One plays on ALSA's null device again and again, and each time another of
the library's allocations fails, first alone and then with all that follow
it. The library may refuse the client; it does not end it or keep it
waiting, and where one allocation failed the audio is played.

One loads the built library, lets go of it at once and goes on for three
seconds, in which the library's own thread does its work.

One loads the built library as Soloist does and asks it for each of the
names Soloist looks up.

One starts itself with the API key written in each of the ways Soloist
takes it, on the command line and in the environment, and reads in `/proc`
what others can read of it: the key nowhere, and every other argument and
variable as it was. It is skipped where the system does not say where the
command line is, as under QEMU's emulation of another processor.

The four tests against ALSA itself make their lookups as the system's
alsa-lib has them made: on a held configuration with alsa-lib 1.1.2 or
later, which the container has.

CI runs them for each architecture at every change, in the container the
library is built in, and once more under the address sanitizer, which
stops a test at the first use of memory that was freed. The release
workflow runs them for each architecture again before it archives the
library. To run them under the sanitizer yourself, add `-DCMAKE_C_FLAGS=-fsanitize=address` to the command above.

GNU AddressSanitizer builds use non-PIE linking for the test
executables; the shared library remains position-independent.

Related: [issue #1: tracks never end outside Volumio](https://github.com/foonerd/alsa_soloist_connect/issues/1).

## Notes from deployments

Why the guarantees above are shaped as they are. The devices named are
where each rule was learned; the rule holds everywhere.

- writei the client spec (FLOAT32 at the client rate). Do not pick S16
  or S32: on volumioswitch that becomes the USB/AML open and rushes.
  The `plug:` in `plug:volumio` is the converter. Exact rate or fail;
  never `set_rate_near` onto 48 k / 88.2 k. I/O is capped at two
  periods so switcher `avail` is not treated as the DAC. Packed
  S24_3LE is never the client format. Bit-perfect is not possible.
- A stream is carried in 32-bit float and in 16-, 24-in-32- and 32-bit
  integers, little endian, and in 16-bit integers and 32-bit float, big
  endian. `pa_stream_new` refuses every other format: opened as
  something else it would play as noise. Soloist asks for 32-bit float,
  little endian.
- Played time is `write_index` minus ring fill minus `snd_pcm_delay` on
  the PCM we opened. `/proc/asound` is not scanned for some other card.
- Played, frozen and held positions are counted in client bytes. Timing
  indices do not round-trip through microseconds; a completely played
  frame is reported exactly, including the final frame of a stream
  (0.2.10, issue 1: the microsecond round trip left the read index one
  frame short at 440 of every 441 positions at 44.1 kHz, and Soloist
  waited for that frame forever).
- `pa_timing_info` begins with a time stamp, and Soloist reads the
  structure by its layout. Soloist for 32-bit ARM is built with a 64-bit
  time, so the library is built with one on every architecture, and the
  build stops when the time stamp is not sixteen bytes. Up to 0.2.13 the
  library for 32-bit ARM was built with a 32-bit time: every field
  behind the time stamp reached Soloist eight bytes off, and it read the
  write position as 0 and the count of what it had written as the
  playing field.
- Active XRUN recovery snapshots played bytes before preparing the PCM
  and freezing the clock. Ring-buffered data remains outstanding; paused
  streams and other recovery states retain their held positions. A pause
  snapshots played bytes too, before it freezes the clock.
- A dry ring is reported as one underflow once ALSA has played out
  (0.2.11, issue 1). Before, the ring running dry only parked the output,
  the mainloop prepared the underrun it then saw on the descriptor without
  a word, and a Soloist that had been told the stream was drained but
  never told underflow stopped feeding and never came back. 0.2.11 decided
  on a fixed bound, which called a device still playing at the bound dry
  and waited a whole buffer on a device that had said it was empty; 0.2.12
  waits out a delay that is shrinking and calls only an unmoved delay
  stuck, zero delay is the margin alone, and twice the buffer is the cap;
  0.2.13 treats a delay that rose by a frame, a pointer estimate stepping
  back on a card still playing, as moving too.
- `pa_stream_write` succeeds also where it can keep a part only. Soloist
  always writes 32 KiB and will not uncork if that call fails, so
  rejecting a write for want of room deadlocks preroll (0.2.1).
  The ring is `tlength` plus 64 KiB so a default 500 ms cap does not
  drop the tail of that write (0.2.4 on Rivo/Integro).
- Two seconds after load, and on the first `pa_*` call, `--api-key` on
  argv is overwritten with `nice-try-logsubmit` so `ps` and logsubmit do
  not publish the secret. The constructor must not scrub: it runs before
  `main()` parses argv. Soloist reads its options with `getopt_long`, and
  the library finds the key by the same rules, a shortened `--api` and a
  `-k` behind options without a value (`-vk KEY`) included. The value of
  `API_KEY` is overwritten where the kernel reads it for
  `/proc/<pid>/environ`; `unsetenv` alone leaves it there.
- Pulse `tlength` / `minreq` pace Soloist. The ALSA period is chosen with
  `snd_pcm_hw_params_set_period_size_near`.
- Cork keeps the PCM. Close only when the hand-over file appears or the
  stream disconnects. `snd_pcm_close` is never run from the I/O callback.
- A corked connect opens nothing when no hand-over file is named: the
  first play does. With a hand-over file named and not there it tries the
  card once, because Soloist decides between `buffering` and `playing`
  by the positions it is told while it fills the stream, before it tells
  it to play: told 0 for both only after that, it stays at `buffering`.
- Flush discards the Pulse ring and resets the write/read indices. It
  does not `snd_pcm_drop` or `prepare`. Drop on a healthy Motivo
  MultiRoom handle killed `volumioOutput` on the second seek. Committed
  ALSA audio plays out to the output-buffer bound. A handle that answers
  the flush with a hard `avail` error is closed and opened again. So is
  the handle of a stream on which a `prepare` once left the device dead,
  as it did on that switcher (`drop_unsafe=1` in the diagnostics): from
  then on every flush of that stream closes the device and opens it
  again. Under a stream that plays, the loop's next turn closes the
  device and the stream's timer opens the card, 50 ms later. Under a
  paused stream both are done within the flush, before the client fills
  the stream: the close is waited for, for 50 ms at most, and then the
  card is tried.
- `pa_context_connect` sets CONNECTING then READY in the same call.
- The ring is sized in time at the client's frame size.
  `pa_stream_writable_size` is the room left against `tlength`.
- An xrun is `snd_pcm_prepare` with the playhead held, not a close.
  `prepare` plus a still-dead `avail` is a dead switcher target: reopen,
  deferred off the I/O callback.

## Licence

MIT, see [LICENSE](../LICENSE), which also travels inside every release
archive. The PulseAudio headers under [include/pulse/](include/pulse/)
are LGPL 2.1 or later and are used at build time only; the attribution
is in [THIRD-PARTY-NOTICES.md](../THIRD-PARTY-NOTICES.md).
