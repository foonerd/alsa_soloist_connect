# Changelog

All notable changes to Spotify Soloist Connect are recorded here. The format follows Keep a Changelog; versions follow Semantic Versioning. From 0.9.3 each version is also assembled as a best effort Volumio 3 (buster) build, carrying the same version and the same changes; see `buster/README.md`.

## [0.9.11] - 2026-11-19

- **Next keeps a Volumio playlist in queue mode.** The Next button stops the current service before core plays the following row, and that stop was forgetting the row. The pause Soloist then reports for it arrived after the next row was armed and was taken as another session, so queue mode ended and the following Next sent `skip_next` and paused. The stopped row is now remembered, the same way a row that plays to the end already is. Smoke tested and submitted to the store on 2026-11-24. Store listing is armhf.

## [0.9.10] - 2026-11-18

- **A Volumio playlist keeps advancing after the first Spotify row.** The paused state Soloist sends for a row that has already ended was compared with the next row and taken as another session taking over, so queue mode ended and Spotify's own queue owned every row after the first. That tail is now the remainder of the finished row and is ignored. A play of a different item still leaves queue mode.

## [0.9.9] - 2026-11-05

- **A card whose delay figure stepped up is still playing.** The Soloist ALSA shim moves to 0.2.13, release `shim-v0.2.13`. The delay a card reports is a pointer estimate and can rise by a frame or two while the card is consuming; 0.2.12 read any figure that had not fallen as a stuck software plugin and could report the card dry early. Only a figure exactly where it was is stuck now. Found in review of 0.2.12 before anyone heard it. Smoke tested with 0.9.11 and taken to the store on 2026-11-24.

## [0.9.8] - 2026-11-05

- **The dry-spell check no longer cuts a card that is still playing.** The Soloist ALSA shim moves to 0.2.12, release `shim-v0.2.12`. 0.2.11 decided at a fixed moment and could report the card dry while it still held audio, and waited a whole buffer before looking at a card that had said it was empty. The shim now waits for what the card says it still holds, looks again while that figure shrinks, and reports only when the card has stopped, is empty, or its figure has stopped moving. Found in review of 0.2.11 before any confirmation on the reporters' hardware. Pre-release until the mid-track case has been heard on that hardware and a non-gapless track end on Volumio.

## [0.9.7] - 2026-11-05

- **The daemon is told when the card runs dry.** The Soloist ALSA shim moves to 0.2.11, release `shim-v0.2.11`. When the daemon stops writing for long enough that the card runs out, the shim now reports an underflow to it, once, the way a PulseAudio server would; before, the daemon was told its audio had all played and never told it had run out, and could wait forever with the card stopped. A card underrun is recovered and logged where it used to be absorbed in silence. Reported on piCorePlayer by ludoo in issue 1 after 0.2.10; the notification is the second half of the patch he posted there. Confirmed on the bench on a hardware PCM at the end of a queue; not yet confirmed mid-track on the reporter's hardware, and superseded by 0.9.8 before that confirmation. The shim's own README now documents its use on any ALSA system.

## [0.9.6] - 2026-11-04

- **A track's end is reported exactly, so the next track starts on its own.** The Soloist ALSA shim moves to 0.2.10, release `shim-v0.2.10`. Played, frozen and held positions are kept in client bytes instead of passing through microseconds and back, which left the read index one frame short of the write index at the end of every stream; the daemon now sees its end-of-stream played out. Active underrun recovery takes its snapshot of played bytes before preparing the PCM and freezing the clock, so it no longer holds a stale position. With Soloist started by hand outside Volumio, a track could sit at its end forever and never advance; reported with a patch by ludoo on piCorePlayer and confirmed on moOde by felipec84 in issue 1. The shim's regression tests run in CI on every push and before every shim release.

## [0.9.5] - 2026-11-04

- **The Soloist ALSA shim ships from its own release line.** The library in `alsa-lib/` is release `shim-v0.2.9` of this repository, built by GitHub Actions from the same source and byte for byte the library shipped since 0.8.4. `alsa-lib/RELEASE` names the release and carries its digests, and every package is checked against it before it is published. Nothing changes on the player.

## [0.9.4] - 2026-11-04

- **An update brings the plugin back on its own.** Volumio stops a plugin before updating it and never starts it again; a toggle from the UI ran the previous version from memory, and a manual update left the daemon down. The installer now schedules a restart of the Volumio backend eight seconds after an update of an enabled plugin, so the new version starts and Spotify Connect returns without a toggle or a reboot. A first install is unchanged.
- **The sample rate with FusionDSP is the stream's own.** FusionDSP's ALSA hook publishes the parameters of the stream entering CamillaDSP; the plugin reads them while they are fresh instead of the `hw_params` below CamillaDSP, which showed CamillaDSP's output rate. Without FusionDSP, or with it disabled, nothing changes.

## [0.9.3] - 2026-11-04

- **The API key leaves the daemon's command line at start.** The launcher preloads the audio shim, so the shim's two-second scrub runs when Soloist starts, whether or not anything has played. Before, the shim loaded only at the first sound, and a daemon that had not played yet still showed the key to `ps` and to a log upload. Reported, with the fix, by chrisp429.
- **A Volumio 3 build.** The release workflow now assembles `soloist_connect-<version>-buster.zip` from the same source, with its own package metadata and install scripts, for Volumio 3 players. Best effort, community tested, not in the plugin store. The Volumio 4 plugin is unchanged by it.
- The plugin README no longer describes the Spotify Queue page as refreshing itself while open; that stopped in 0.9.2.

## [0.9.2] - 2026-10-26

- The Spotify Queue page is no longer pushed to every connected client after it is opened. It is a plain read, complete when opened; a change shows on the next open. A REST browse of `soloist_connect` has no side effects.

## [0.9.1] - 2026-09-25

- A Connect handover is claimed when `playing` arrives before `is_active`, within two seconds of `device_changed`. Submitted to the store on 2026-10-25.

## [0.9.0] - 2026-09-18

- Promoted to stable. The store listing carries armhf only.

## [0.8.9] - 2026-09-15

- Optional daily refresh of the Soloist binary before it expires.

## [0.8.8] - 2026-09-14

- Sound switch for Spotify's crossfade preferences.

## [0.8.7] - 2026-09-14

- Sound switch for Spotify's loudness normalization preferences.

## [0.8.6] - 2026-09-11

- Volumio is not claimed when Connect is playing elsewhere.

## [0.8.5] - 2026-09-02

- Named settings backups on the device.

## [0.8.4] - 2026-08-30

- Spotify is not paused after Connect leaves this speaker.

## [0.8.3] - 2026-08-30

- The quality tier is held while the cache file is still growing.

## [0.8.2] - 2026-08-28

- `soloist.service` is owned by the plugin only.

## [0.8.1] - 2026-08-27

- Software mixer whose `pcm.volumio` slave is already `softvolume` opens `softvolume`. The start line names the plugin, the shim, and `SOURCE_REVISION`.

## [0.8.0] - 2026-08-25

- First beta, with a safe Soloist binary update.

## [0.7.6] - 2026-08-25

- The API key is overwritten on the daemon's command line two seconds after the shim loads.

## [0.7.5] - 2026-08-25

- Stock Spotify playlists are converted to Soloist rows.

## [0.7.4] - 2026-08-25

- Volumio's volume is aligned when Connect becomes active.

## [0.7.3] - 2026-08-25

- The open Spotify Queue tile followed Spotify's events. Superseded in 0.9.2.

## [0.7.2] - 2026-08-24

- The Spotify Queue tile is hidden when queue playback is off.

## [0.7.1] - 2026-08-24

- Spotify's Connect queue on a Browse tile.

## [0.7.0] - 2026-08-24

- Spotify tracks play from a Volumio mixed list.

## [0.6.19] - 2026-08-23

- A busy card waits instead of failing the first open. A corked connect does not open the PCM. Tidal Connect is asked to release a card it holds. Shim 0.2.8.

## [0.6.18] - 2026-08-23

- Peppy metering restarts only when the running device does not match `plug:spotify` or `plug:volumio`.

## [0.6.17] - 2026-08-23

- Skip no longer keeps the previous track's quality label. Quality retry wait and retry count are settings.

## [0.6.16] - 2026-08-23

- Flush drops the Pulse ring only. A healthy PCM is not re-prepared. Seek coalesce and inactive hold are settings.

## [0.6.15] - 2026-08-23

- A prepare that left the switcher handle dead reopens on flush. A healthy graph is still dropped and prepared. Changed in 0.6.16.

## [0.6.14] - 2026-08-22

- The ring is `tlength` plus 64 KiB so a 32 KiB Soloist write is not truncated.

## [0.6.13] - 2026-08-22

- The shim writes FLOAT32 at the client rate into `plug:volumio`. Exact rate or fail. I/O is capped at two periods.

## [0.6.12] - 2026-08-22

- `--api-key` and `API_KEY` are removed from `ps` and logsubmit.

## [0.6.11] - 2026-08-22

- A 32 KiB preroll write that does not fit the ring is no longer rejected whole.

## [0.6.10] - 2026-08-22

- The shim converts FLOAT32 to S16 before `writei`. Superseded by 0.6.13.

## [0.6.9] - 2026-08-22

- 0.6.4 through 0.6.8 are reverted. The audio path is 0.6.3 again.

## [0.6.8] - 2026-08-22

- Pace measurement ignored the first ALSA buffer. Superseded by 0.6.9.

## [0.6.7] - 2026-08-22

- Consumer rate measured from frames versus wall time. Superseded by 0.6.9.

## [0.6.6] - 2026-08-22

- Convert when the measured write pace is not the track rate. A leftover yield file is cleared. Superseded by 0.6.9.

## [0.6.5] - 2026-08-22

- ALSA resample turned back on after 44.1 lossless played fast. Superseded by 0.6.9.

## [0.6.4] - 2026-08-22

- FLOAT32 converted to S24 before `writei`. Superseded by 0.6.9.

## [0.6.3] - 2026-08-21

- apulse replaced by the in-tree Soloist ALSA shim. The apulse build path is retired.

## [0.6.2] - 2026-08-21

- Playback cache can live in RAM. Metadata is shown when taking the session. Diagnostics follow Verbose logging.

## [0.6.1] - 2026-08-21

- Verbose logging works. The seek bar does not publish every second. Stale crashpad locks are cleared at start.

## [0.6.0] - 2026-08-20

- PeppyMeter and Spectrum on Bookworm, through the metered PCM when the screensaver asks.

## [0.5.0] - 2026-08-20

- Output Trim, for PeppyMeter needle deflection.

## [0.4.0] - 2026-08-20

- The meter no longer follows master volume. Soloist is released after the Spotify app closes.

## [0.3.0] - 2026-08-18

- Format negotiation and response lag.

## Pre-alpha - 2026-08-17

- First working builds on rPi4, rPi5 and x86.
