# README image sources

The README shows the application icon straight from `packaging/linux/putgd.svg`, so it
always matches the app. Everything else it shows is in `shots/`.

## Screenshots

`shots/` holds six screenshots copied unchanged from the put.gd website
([put.gd-site PR #69](https://github.com/putgd/put.gd-site/pull/69),
[site commit `7707d0329`](https://github.com/putgd/put.gd-site/tree/7707d0329bcee021e50eecee1ea0fe489639c232/public/_site/shots)).
They show put.gd 27.101.13331 (desktop commit `8d5cb4bf6742b4644ba65253d99169e339f80384`)
in a Fedora Linux 44 container running GNOME 50.6 on Wayland at 3840 × 2160
and 200% scale. The lab used the Fedora 44 x86-64 RPM from the published stable release
(SHA-256 `005e4be96b81755d3e21fb7cc782a3a9bc0c09f8c8849554ea34f62bf35c414c`).
The site's `tools/shots/` workflow records the build and dimensions in `shots.json`.
Each screenshot comes in a dark and a light
version, and the README picks one with `<picture>` and `prefers-color-scheme`, as GitHub's
theme does. Uploads in them went to `demo.put.gd`, the site's demo destination.

| README file | Site file | What it shows |
| --- | --- | --- |
| `desktop-dark.webp`, `desktop-light.webp` | `desktop-*@2x.webp` (3840 × 2160) | History on the Fedora GNOME desktop |
| `edit-dark.webp`, `edit-light.webp` | `edit-*@2x.webp` (3218 × 2040) | The editor with a box, steps, an arrow, a label, a magnifier, a highlight and a redaction on the Apollo 11 plaque |
| `record-bar-dark.webp`, `record-bar-light.webp` | `record-bar-*@2x.webp` (2556 × 1494) | A region over a video and the recording bar |

To refresh them, copy the same files from a newer put.gd-site commit and update the version
and commit above and the credit line at the end of the README.

Demo media, credited at the end of the README as on the website:
[Sintel](https://commons.wikimedia.org/wiki/File:Sintel_trailer-1080p.ogv) © copyright
Blender Foundation | durian.blender.org, [CC BY 3.0](https://creativecommons.org/licenses/by/3.0/)
(the recording bar); NASA photos, public domain (the Apollo 11 lunar plaque `S69-38749` in the
editor, and the History thumbnails).

## Image checksums

- `desktop-dark.webp`: `876bbcb4540a46d3951c2fc646845d83e6862aab26eda98aa1146d780fe5d667`
- `desktop-light.webp`: `b30ae1aa839f17d88e080c9bed16b38d4cb0715ba6282b98fd0e997ec373a974`
- `edit-dark.webp`: `65ca8f5871de7c4f807816fd9caa2461eff42a16a3813e4df3c021b17a0e36cb`
- `edit-light.webp`: `1e85941e6027ff16ac014587db5308022306e44a2abf148729955c02a6a07c56`
- `record-bar-dark.webp`: `e48634fcea1b60eba091533cdf242f8a71df4be47f69362fccfb4916aecc9ea3`
- `record-bar-light.webp`: `80ab769038a94e5005f1d2897f155b56a5823ccc2b602c5705c24f91584ccd28`

Everything under `docs/readme/` exists only for the repository README. Nothing here is
packaged, exported in the curated source archive or used by a test. The README claims no
acceptance result from these images; acceptance evidence lives in
[put.gd-evidence](https://github.com/putgd/put.gd-evidence) and is recorded in
[verification](https://github.com/putgd/test-harness/blob/trunk/docs/testing/verification.md).
