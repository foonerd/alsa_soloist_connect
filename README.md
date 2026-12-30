# alsa_soloist_connect

**ALSA output for Spotify Soloist: the Soloist ALSA shim, `libpulse.so.0`.**

> **The Volumio plugin is no longer here.** Until 30 December 2026 this repository also held Spotify Soloist Connect, the Volumio plugin this library was written for. The plugin is maintained by Volumio since 23 December 2026.
>
> - **To install it**, use the plugin store on a Volumio 4 player: **Plugins → Music Services → Spotify Soloist Connect**.
> - **Its source and its problem reports** are Volumio's, in the `soloist_connect` folder of [volumio-plugins-sources-bookworm](https://github.com/volumio/volumio-plugins-sources-bookworm).
> - **Its history, its releases `v0.9.3` to `v0.9.11` and the best effort build for Volumio 3** are in [volumio_soloist_connect](https://github.com/foonerd/volumio_soloist_connect).
>
> A script that downloaded `soloist_connect/alsa-lib/<arch>/libpulse.so.0` from the main branch takes the same file as a release asset, whose address does not change: `https://github.com/foonerd/alsa_soloist_connect/releases/download/shim-v0.2.13/libpulse-<arch>.so.0`.

[Spotify Soloist](https://developer.spotify.com/documentation/soloist) is Spotify's own Connect daemon. It has no ALSA output: it plays through PipeWire, or through the PulseAudio client library. This repository is one `libpulse.so.0`, the Soloist ALSA shim, that implements the PulseAudio client functions Soloist uses on top of ALSA. With it Soloist plays into any ALSA device, with no PulseAudio and no PipeWire on the system. It is the same library on Volumio, moOde, piCorePlayer or a distribution of your own.

```mermaid
flowchart LR
    SpotifyApp["Spotify app"] -->|"Spotify Connect"| Soloist["soloist daemon"]
    Soloist -->|"dlopen libpulse.so.0"| Shim["Soloist ALSA shim"]
    Shim -->|"snd_pcm_writei"| Device["the ALSA device you name"]
    Device --> Dac["DAC"]
```

The library is loaded into the Soloist process only. It is not a PulseAudio server, not [apulse](https://github.com/i-rinat/apulse) and not a replacement for the system's PulseAudio. Its runtime link is `libasound` and libc.

> **Unofficial project.**
> Not affiliated with, endorsed by or sponsored by Spotify AB.
> See [Trademarks](#trademarks) and [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md).

- The guide, from the first download to diagnostics, is [`shim/README.md`](shim/README.md).
- The releases are the `shim-v` tags on the [releases page](https://github.com/foonerd/alsa_soloist_connect/releases).
- The changes are in [`shim/CHANGELOG.md`](shim/CHANGELOG.md).

---

## Where to go

| You want | Go to |
|---|---|
| Soloist on any ALSA system: moOde, piCorePlayer, a distribution of your own | [`shim/README.md`](shim/README.md), from its Quick start |
| To bundle the library in a product or a plugin | [Releases](#releases) below, and "Versions, archives and pinning" in [`shim/README.md`](shim/README.md#versions-archives-and-pinning) |
| Spotify Connect on a Volumio 4 player | The plugin store on the player: **Plugins → Music Services → Spotify Soloist Connect**. The plugin is Volumio's: source and support are in the `soloist_connect` folder of [volumio-plugins-sources-bookworm](https://github.com/volumio/volumio-plugins-sources-bookworm). |
| Spotify Connect on a Volumio 3 player | [volumio_soloist_connect](https://github.com/foonerd/volumio_soloist_connect), the best effort build of that plugin for Volumio 3 |

---

## History

The library was written inside Spotify Soloist Connect, the Volumio plugin, and the two were developed together in this repository.

| Date | What |
|---|---|
| 18 August 2026 | First commit: the plugin and the library. |
| 4 November 2026 | The library gets its own release line, the `shim-v` tags. |
| 5 November 2026 | 0.2.13, the release the plugin has carried since its 0.9.9. |
| 23 December 2026 | Volumio takes over the maintenance of the plugin, from its 0.9.12 on. |
| 25 December 2026 | The plugin's history and its Volumio 3 build move to [volumio_soloist_connect](https://github.com/foonerd/volumio_soloist_connect). |
| 30 December 2026 | 0.2.14. The plugin's files, tags and releases leave this repository. It is the library alone. |

The plugin's releases `v0.9.3` to `v0.9.11` are on the [releases page of volumio_soloist_connect](https://github.com/foonerd/volumio_soloist_connect/releases): the same files under the same tags.

---

## Releases

A release is a tag `shim-v<version>`, built by GitHub Actions from that commit in Debian 12 containers. The [releases page](https://github.com/foonerd/alsa_soloist_connect/releases) carries, for `amd64` (x86_64), `arm64` (aarch64) and `armhf` (armv7l):

| Asset | What |
|---|---|
| `soloist-shim-<version>-<arch>.tar.gz` | `libpulse.so.0`, `SOURCE_REVISION` (the commit it was built from) and `LICENSE` |
| `libpulse-<arch>.so.0` | The same library on its own, from 0.2.13 on. Save it as `libpulse.so.0`. |
| `SHA256SUMS` | The digest of every asset. On 0.2.13 the digests of the bare libraries are in `SHA256SUMS-libpulse`. |

Pick the architecture of the Soloist binary, not of the kernel: a 64-bit kernel often runs a 32-bit userspace.

The tag and `SOURCE_REVISION` identify the bytes. Changes are in [`shim/CHANGELOG.md`](shim/CHANGELOG.md).

---

## Repository layout

| Path | What |
|---|---|
| `shim/` | The source, its tests, [`README.md`](shim/README.md), [`CHANGELOG.md`](shim/CHANGELOG.md) and [`ABI.txt`](shim/ABI.txt). |
| `docker/Dockerfile.shim.{amd64,arm64,armhf}` | The build images: Debian 12 with `libasound2-dev` and a toolchain, nothing else. |
| `docker/run-docker-shim.sh` | Builds one architecture in its container, into `out/<arch>/`. |
| `build-matrix.sh` | Builds all three. |
| `scripts/build-shim.sh` | Runs inside the container: CMake, then the link gate. |
| `scripts/check-shim.sh` | Builds and runs the regression tests. |
| `scripts/shim-release.sh` | `version`, and `archive <arch>`: `out/<arch>/` into the release archive and the bare library, in `dist/`. |
| `.github/workflows/` | `ci.yml` on a push to main and on a pull request, `shim-release.yml` on a `shim-v*` tag. |
| `THIRD-PARTY-NOTICES.md` | Attribution for the PulseAudio headers used at build time. |

`out/` and `dist/` are build output and are not committed. A build writes nowhere else.

---

## Building

Plain CMake 3.13 or later with `libasound2-dev`:

```
cmake -S shim -B build && cmake --build build
```

The releases are built in Docker, on a host with `qemu-user-static` for the ARM targets:

```
./build-matrix.sh                    # amd64, arm64, armhf
./docker/run-docker-shim.sh amd64    # one
```

Each build leaves `out/<arch>/libpulse.so.0` and `out/<arch>/SOURCE_REVISION`, the git commit the library was built from. A missing file fails the build.

The build fails if `libpulse.so.0` links `libpulse`, glib or pcre. Allowed runtime dependencies are the loader, the libc family and `libasound.so.2`. The build images carry `libasound2-dev` and a toolchain, and nothing else, so a new dependency fails at compile time before the gate sees it.

The regression tests run in the same container and open no audio device:

```
docker run --rm --network none -v "$PWD:/src:ro" soloist-shim-builder:amd64 \
  bash /src/scripts/check-shim.sh
```

`ci.yml` builds the amd64 library and runs the tests on every push to main and every pull request. A tag `shim-v<version>` runs `shim-release.yml`: the three architectures are built from that commit, the tests run on each, and the release is published as a pre-release and promoted by hand. The tag must name the `VERSION` in `shim/CMakeLists.txt` and the heading of `shim/README.md`.

---

## Where to report problems

| Symptom | Where it belongs |
|---|---|
| The library: playback, tracks that do not end, underruns, stop hangs, on any system | [Issues](https://github.com/foonerd/alsa_soloist_connect/issues) in this repository. [Reporting a problem](shim/README.md#reporting-a-problem) lists what to attach. |
| The plugin on Volumio 4: behaviour, packaging, install, Volumio integration | Volumio, through the `soloist_connect` folder of [volumio-plugins-sources-bookworm](https://github.com/volumio/volumio-plugins-sources-bookworm) |
| The Volumio 3 build | [volumio_soloist_connect](https://github.com/foonerd/volumio_soloist_connect) says where |
| Soloist client bugs and crashes | [spotify/soloist issues](https://github.com/spotify/soloist/issues) (issue creation is currently restricted) |
| Soloist questions, support, feature requests | the [Spotify Developer Community](https://developer.spotify.com/community) thread linked from the Soloist docs |
| Spotify account, playback rights, Connect behaviour | Spotify support |

**Never post API keys, unredacted logs, crash reports or data directory contents in any public tracker.**
Spotify's documentation states this explicitly for Soloist, and it applies here too.

---

## Licence

MIT, Copyright (c) 2026 Just a nerd. See [LICENSE](LICENSE), which also travels inside every release archive.

| Component | Licence | Redistributed here |
|---|---|---|
| The Soloist ALSA shim | MIT | yes, as source in `shim/` and as `libpulse.so.0` in the releases |
| PulseAudio public headers | LGPL-2.1-or-later | yes, build-time only, in `shim/include/pulse/` |
| Spotify Soloist | proprietary, Spotify AB | **no**. You fetch it from Spotify. |

Full detail and the Soloist redistribution position are in [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md).

---

## Trademarks

None of these marks are owned by this project.
They are used descriptively, to identify the software this library works with.
No affiliation, endorsement or sponsorship is claimed or implied.

| Mark | Owner |
|---|---|
| Spotify, Spotify Connect, Spotify Soloist | Spotify AB |
| Volumio | Volumio SRL |
| Raspberry Pi | Raspberry Pi Ltd |
| Debian | Software in the Public Interest, Inc. |
| Linux | Linus Torvalds |

---

## Credits

- [wheaten](https://github.com/wheaten/) started this work.
- [nerd](https://github.com/foonerd/) took it over and carried it to the Volumio 4 ALSA path.
- Volumio maintains the plugin from 0.9.12 on.
