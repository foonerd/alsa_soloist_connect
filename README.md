# alsa_soloist_connect

**ALSA output for Spotify Soloist: the Soloist ALSA shim, `libpulse.so.0`.**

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

The Volumio plugin, Spotify Soloist Connect, has moved to [volumio_soloist_connect](https://github.com/foonerd/volumio_soloist_connect).

---

## Where to go

| You want | Go to |
|---|---|
| Soloist on any ALSA system: moOde, piCorePlayer, a distribution of your own | [`shim/README.md`](shim/README.md), from its Quick start |
| To bundle the library in a product or a plugin | [Releases](#releases) below, and "Versions, archives and pinning" in [`shim/README.md`](shim/README.md#versions-archives-and-pinning) |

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

### Verifying a release

`sha256sum -c SHA256SUMS --ignore-missing` says that a download is whole. From 0.2.17 on each file is also attested: a signed statement, kept apart from the release, says which commit of this repository it was built from and by which workflow run. The [GitHub CLI](https://cli.github.com/), 2.49 or newer, checks it:

```
gh attestation verify libpulse-arm64.so.0 --repo foonerd/alsa_soloist_connect
```

You can also build it yourself. Check out the tag, run `./docker/run-docker-shim.sh <arch>` and compare `out/<arch>/libpulse.so.0` with the release. From 0.2.17 on the bytes are the same whenever you do it: the build image and its compiler are Debian's of one day.

---

## Repository layout

| Path | What |
|---|---|
| `shim/` | The source, its tests, [`README.md`](shim/README.md), [`CHANGELOG.md`](shim/CHANGELOG.md) and [`ABI.txt`](shim/ABI.txt). |
| `docker/Dockerfile.shim.{amd64,arm64,armhf}` | The build images: Debian 12 with `libasound2-dev` and a toolchain, nothing else, as Debian had them on one day. |
| `docker/run-docker-shim.sh` | Builds one architecture in its container, into `out/<arch>/`. |
| `build-matrix.sh` | Builds all three. |
| `scripts/build-shim.sh` | Runs inside the container: CMake, then the gates on what the library links, what it exports and what protects it. |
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

It fails if the names the library exports are not those of [`ABI.txt`](shim/ABI.txt), which Soloist looks up, and if it needs a newer glibc than the guide says.

It fails as well if the library lacks one of the protections it is compiled with: tables that are read-only once it is loaded, every name looked up at load, a stack that is not executable, the stack protector and the checked calls of libc.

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
| The Volumio plugin | [volumio_soloist_connect](https://github.com/foonerd/volumio_soloist_connect) |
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
