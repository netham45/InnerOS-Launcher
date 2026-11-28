# PS5 tile artwork

`source/` preserves the original images. `ps5/` contains the embedded `icon0.png` renditions: 512×512, 8-bit RGB, non-interlaced PNGs. The artwork identifies the installed distribution, not a sponsor or endorser of InnerOS.

| Source | Attribution and terms |
|---|---|
| `inneros.png` | InnerOS profile image supplied by the project owner. |
| [`debian.svg`](https://www.debian.org/logos/openlogo-nd.svg) | Debian Open Use Logo by Raul Silva, © 1999 Software in the Public Interest, Inc.; [LGPL-3.0-or-later or CC BY-SA 3.0](https://www.debian.org/logos/). Debian is a registered trademark of SPI. |
| [`ubuntu.svg`](https://assets.ubuntu.com/v1/82818827-CoF_white.svg) | Canonical’s white Circle of Friends. Ubuntu and the logo are Canonical trademarks; see [Canonical’s intellectual property policy](https://canonical.com/legal/intellectual-property-policy). |
| [`kubuntu.svg`](https://github.com/kubuntu-team/kubuntu-branding/blob/main/Assets/Logo/Square%20-%20Full%20-%20Text.svg) | Kubuntu Team’s square full-colour logo, from its [CC0-1.0 branding repository](https://github.com/kubuntu-team/kubuntu-branding); Kubuntu is a Canonical trademark. |
| [`fedora.svg`](https://gitlab.com/fedora/design/team/logos/fedora-project-logos/-/blob/main/brand-book-assets/logo-svgs/fedora_default-vertical.svg) | Fedora Design’s vertical logo, from its [CC BY-SA 4.0 artwork repository, subject to its trademark exception](https://gitlab.com/fedora/design/team/logos/fedora-project-logos/-/blob/main/LICENSE). Fedora® and the Fedora logo are registered trademarks of Red Hat, Inc. or its subsidiaries in the United States and other countries. See the [Fedora trademark guidelines](https://docs.fedoraproject.org/en-US/legal/trademarks/). |
| [`bazzite.svg`](https://github.com/ublue-os/bazzite/blob/main/press_kit/Bazzite_Color.svg) | Bazzite Project colour logo, from the [Apache-2.0 project repository](https://github.com/ublue-os/bazzite/blob/main/LICENSE); see the [press kit’s brand guidance](https://github.com/ublue-os/bazzite/blob/main/press_kit/README.md). |

To regenerate a tile, rasterize its SVG at 1536 px wide (for Ubuntu, set an explicit aspect-preserving size from its viewBox first), trim transparent outer pixels, and resize with Lanczos to fit a 384×384 box without stretching. Centre it on a 512×512 RGB canvas: white for Debian, Kubuntu and Fedora, `#e95420` for Ubuntu, and `#161d2a` for Bazzite. Resize the original InnerOS PNG directly to 512×512. Packaging includes the prepared PNGs without requiring image tools, and continues to generate the terminal fallback for unrecognized profiles.

Installation cards use the same PNGs as faded background art, with a terminal illustration for unknown profiles. For a standalone host checkout, copy `assets/tiles/ps5/*.png` to `assets/` under the manager’s `--root` to render the artwork.
