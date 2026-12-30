# Third-party notices

This project aggregates third-party components.
It does not relicense, override or replace any of their terms.
Each component below keeps its own licence, and those terms govern that component.

The project's own code is MIT, Copyright (c) 2026 Just a nerd. See [LICENSE](LICENSE).
That is the Soloist ALSA shim in [`shim/`](shim/) and the `libpulse.so.0` in every release.

---

## Redistributed in this repository

### PulseAudio public headers

- Upstream: https://www.freedesktop.org/wiki/Software/PulseAudio/
- Licence: LGPL-2.1-or-later
- Copyright 2004-2006 Lennart Poettering; Copyright 2006 Pierre Ossman for Cendio AB
- Where: [`shim/include/pulse/`](shim/include/pulse/), used at build time only

The shim is an independent implementation of the PulseAudio client symbols
Soloist looks up. No PulseAudio library code is redistributed. The released
`libpulse.so.0` is this project's MIT code.

---

## Not redistributed

### Spotify Soloist

- Documentation: https://developer.spotify.com/documentation/soloist
- Downloads: https://developer.spotify.com/documentation/soloist/reference/downloads-and-updates

The Soloist binary is **not** contained in this repository and **not** contained
in any release. Whoever runs the library fetches Soloist from Spotify.
Spotify's documentation states that Soloist archives and binaries must not be
redistributed, and that users should be linked to the official downloads page
instead.

Soloist is proprietary Spotify software, governed by the
[Spotify Terms and Conditions of Use](https://www.spotify.com/legal/end-user-agreement/)
and by Spotify's developer terms.

Each user must generate their own Soloist API key.
Keys must not be shared or redistributed.

---

## Trademarks

None of the marks below are owned by this project.
They are used descriptively, to identify the software this library works with.
No affiliation, endorsement or sponsorship is claimed or implied.

| Mark | Owner |
|---|---|
| Spotify, Spotify Connect, Spotify Soloist | Spotify AB |
| Volumio | Volumio SRL |
| Raspberry Pi | Raspberry Pi Ltd |
| Debian | Software in the Public Interest, Inc. |
| Linux | Linus Torvalds |

This project is unofficial and community-built.
It is not affiliated with, endorsed by or sponsored by Spotify AB.
