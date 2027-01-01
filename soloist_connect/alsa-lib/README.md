# This folder goes away on 31 January 2027

These are temporary copies of the Soloist ALSA shim, `libpulse.so.0`, version
0.2.16. They are here so that installers which still use this old address keep
working while they move.

- The folder is removed from the main branch on 31 January 2027. From then on
  every download from this address fails with 404.
- The copies stay at 0.2.16. Later versions are published only as releases.

## Move to the release address

Each release has an address of its own, which does not change:

```
https://github.com/foonerd/alsa_soloist_connect/releases/download/shim-v0.2.16/libpulse-<arch>.so.0
```

`<arch>` is `amd64`, `arm64` or `armhf`. Save the file as `libpulse.so.0`.
For example, for a 64-bit Raspberry Pi system:

```
curl -fL -o libpulse.so.0 https://github.com/foonerd/alsa_soloist_connect/releases/download/shim-v0.2.16/libpulse-arm64.so.0
```

Newer versions are on the
[releases page](https://github.com/foonerd/alsa_soloist_connect/releases).
How to use the library is in [shim/README.md](../../shim/README.md).

## Check what you downloaded

The files here are the same bytes as the release files. SHA-256:

| File | SHA-256 |
| --- | --- |
| `amd64/libpulse.so.0` | `098680c765ba681860b89308373329d5057db5314df0bd413a606bc54c4dc3bd` |
| `arm64/libpulse.so.0` | `dcda8bd8e4a745b17d50afe62fb39df605e217b691af1c475b628281174f07c8` |
| `armhf/libpulse.so.0` | `e9a347bf6dc21b767229c7b950089564c21e916a21547661f34a1067180666ae` |

## If you pass the library on

The shim is free software under the MIT licence. You may use it, change it and
ship it in your own project, including a commercial one. The licence has one
condition: the copyright notice and the permission notice must be included in
all copies or substantial portions of the software. That covers a package, an
image or a repository that contains the library, changed or not.

To meet it, ship the [LICENSE](LICENSE) file of this folder with the library,
for example as `LICENSE.soloist-alsa-shim`, or put its full text in your
third-party notices.

These are requests, not conditions of the licence:

- Name the source: https://github.com/foonerd/alsa_soloist_connect
- Say which version you ship, and say so if you changed it.
- Report faults in the
  [issues](https://github.com/foonerd/alsa_soloist_connect/issues), so that
  the fix reaches everyone.

Using the library on your own player needs none of this.
