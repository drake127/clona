![Clona](data/clona.svg)

# Clona

[![CI Build](https://github.com/drake127/clona/actions/workflows/ci.yml/badge.svg)](https://github.com/drake127/clona/actions/workflows/ci.yml)
[![Latest Release](https://img.shields.io/github/v/release/drake127/clona?label=release)](https://github.com/drake127/clona/releases)
[![License: Artistic-2.0](https://img.shields.io/badge/license-Artistic--2.0-blue.svg)](LICENSE)

A fast, color-accurate C++23 photo browser and viewer for **Wayland**, rendering on the GPU with Vulkan and `libplacebo` and presenting color-managed output through `wp_color_management_v1`.

## Why Clona?

Modern displays routinely cover Display P3 or AdobeRGB, support HDR headroom, and run at fractional HiDPI scales (125%–200%) on Wayland. Most Linux image viewers still fall short in at least one of these areas:

- **8-bit sRGB clipping** — images are converted to 8-bit sRGB on the CPU, discarding wide-gamut colors and HDR highlights before they ever reach the display.
- **Missing Wayland color management** — surfaces are left untagged instead of describing their colors to the compositor through `wp_color_management_v1`.
- **Blurry fractional HiDPI scaling** — rendering photos into logical-pixel buffers causes the compositor to rescale the image a second time, making true 1:1 pixel inspection impossible.
- **Sluggish browsing** — synchronous decoding and CPU-side ICC transforms stall navigation in large photo folders.

## Project Goal

Clona aims to be a **fast, faithful photo browser and viewer** for Linux/Wayland desktops:

- **Fast** enough for effortless daily browsing of large directories, with asynchronous decoding, LRU caching, and neighbor prefetching.
- **Faithful** enough for color-critical photography work, preserving full bit depth, embedded ICC profiles, wide gamuts, HDR gain maps, and exact 1:1 physical panel pixels from disk to display.

---

## Features

### Browsing & Everyday Viewing
- **Three view modes:**
  - **Single Photo (`Alt+1`)** — full-resolution viewing with zoom and pan.
  - **Filmstrip (`Alt+2`)** — 3-up centered comparison for culling shots side by side.
  - **Browse Grid (`Alt+3` / `B` / `Tab`)** — scrollable thumbnail grid with continuous tile-size adjustment (`Ctrl+Wheel` or status-bar slider).
- **Asynchronous loading:** background decoding on a thread pool, an LRU image cache, neighbor prefetching, and live directory watching.
- **Panels & file management:** Folders tree (`F9`), EXIF Info panel (`I`, including gain map detection), and Move to Trash / Delete Permanently.

### Supported Formats
Clona decodes images with native libraries instead of Qt image plugins:

| Format | Library | Notes |
|---|---|---|
| **JPEG** | libjpeg-turbo | Ultra HDR / ISO 21496-1 gain maps (XMP `hdrgm`, MPF secondary image) |
| **JPEG XL** | libjxl | HDR (PQ, HLG, linear) and wide gamut from the encoded color description; `jhgm` gain maps |
| **AVIF** | libavif | 8/10/12-bit, CICP (including PQ and HLG) or ICC colorimetry, `clli`; `tmap` gain maps |
| **HEIC / HEIF** | libheif | 8/10/12-bit, CICP (including PQ and HLG) or ICC colorimetry, `clli` and `mdcv`; Apple HDR gain maps (approximate, see below) |
| **PNG** | libpng | 8/16-bit, ICC (`cICP`, `gAMA`, `cHRM` not yet, see below) |
| **WebP** | libwebp | |
| **SVG / SVGZ** | Qt SVG | Small SVGs are rasterized at 256 px or more |

Embedded ICC profiles are honored, and so are orientation and crop: the EXIF Orientation (JPEG, PNG, WebP), the JPEG XL codestream orientation, and HEIF/AVIF `irot`, `imir`, and `clap`. Other formats (TIFF, EXR, BMP, …) are not supported.

### Pixel-Exact Rendering & HiDPI
- **Separate UI and image scaling:** the Qt window (menus, docks, status bar) follows fractional HiDPI scaling, while the image canvas is a separate Wayland surface rendered at the **physical panel resolution**. `1:1` zoom (`1`) maps one image pixel to one physical display pixel.
- **Orientation and crop on the GPU:** decoders keep the stored pixels and describe how to present them; `libplacebo` rotates, mirrors, and crops while rendering, for gain maps too.
- **Linear-light GPU scaling with `libplacebo`:** **`ewa_lanczossharp`** upscaling (or **`nearest`** with `N` for pixel inspection) and switchable **`hermite` / `mitchell`** downscaling. Video-oriented processing (debanding, sigmoid upscaling, peak detection, frame mixing) is disabled for photographic fidelity.

### Color Pipeline
- **GPU color management:** 8-bit, 16-bit, half-float, and float images (with alpha) are uploaded to the GPU as-is. Embedded ICC v2/v4 profiles are handed to `libplacebo`, which converts them through a 3D LUT built with `lcms2` and cached at `~/.cache/clona/placebo.cache`. Images without an ICC profile are described by their CICP code points or JPEG XL color encoding instead. Gamut conversion is colorimetric (clipping), never perceptually compressed.
- **Display-independent composition:** images are composed, and blended in linear light, into a half-float scene that keeps all their colors and luminances. Only a last step adapts it to the display: gain maps get their weight there, and HDR images are tone-mapped.
- **HDR images** (PQ, HLG, linear) brighter than the display are tone-mapped by `libplacebo`, each on its own, from the peak luminance in their metadata (content light level, mastering display, JPEG XL intensity target) to the display's. Where Clona has to guess a value the file does not give, it logs an error.
- **Color-managed output:** Clona encodes the result for the display the compositor prefers for its window and tags the surface with `wp_color_management_v1` (`Relative Colorimetric` intent), so the compositor has nothing to clip or tone-map:
  - **SDR display:** BT.2020 primaries with Gamma 2.2. The status bar shows `16-bit Vulkan BT.2020 Gamma 2.2 (SDR)`.
  - **HDR display:** BT.2100 PQ with SDR white at 203 nits and the display's peak as MaxCLL. The status bar shows `16-bit Vulkan BT.2100 PQ (HDR X.X×)`.
- **Gain map HDR on the GPU:** ISO 21496-1 gain maps from JPEG, JPEG XL, AVIF, and HEIF are applied on the GPU, weighted by the display's HDR headroom as ISO 21496-1 specifies: an SDR display shows the SDR image, an HDR display the rendition for its headroom, up to the image's own. `H` toggles it instantly, without decoding the image again.
- **Live compositor feedback:** Clona follows `preferred_changed` events to pick up the display's luminance and HDR headroom when HDR is toggled, SDR brightness changes, or the window moves to another monitor.
- **Gamut & HDR overlay (`G`):** dims in-sRGB pixels to grayscale and highlights colors outside sRGB in **magenta** and HDR values above `1.0` in **amber**.

### Known Limitations
- **Several monitors:** the image is adapted to the display the compositor prefers for the window. Where the window also covers a monitor with less HDR headroom, the compositor clips what does not fit there.
- **Gain maps:** HEIF gain maps use fixed parameters because Apple's headroom metadata is not read yet, and the color space the gain map metadata names for applying it is not used; for ICC-profiled images its primaries are estimated. Clona logs both as errors.
- **HDR without peak luminance metadata:** PQ images are tone-mapped as if they reached 10000 nits, and linear floating-point images (JPEG XL) are clipped at the display's peak. Clona logs an error. A JPEG XL HDR color description that only an ICC profile can express (custom primaries) is shown as SDR and reported.
- **Not yet handled:** PNG `cICP`/`gAMA`/`cHRM` chunks (shown as sRGB and reported), pixel aspect ratios other than 1:1 (`pasp`), CMYK JPEGs, and Adobe RGB JPEGs from cameras that mark it only in EXIF (`InteropIndex` `R03`) without an ICC profile, which are shown as sRGB without a report.
- **Export** writes only the cropped region, since most formats cannot store a crop; the orientation is kept as metadata.

---

## Keyboard Shortcuts

- **Files:** `Ctrl+O` (open file), `Ctrl+Shift+O` (open directory), `Delete` (move to trash), `Shift+Delete` (delete permanently), `Q` / `Ctrl+Q` (quit)
- **View modes:** `Alt+1` (Single), `Alt+2` (Filmstrip 3-up), `Alt+3` / `B` / `Tab` (Browse Grid), `Enter` (open in Single), double-click (open in Single / toggle Fit and 1:1), `Esc` (back to Browse / exit fullscreen)
- **Panels & analysis:** `F9` (Folders tree), `I` (EXIF Info panel), `G` (Gamut & HDR overlay), `H` (toggle gain map HDR), `F1` (in-app manual)
- **Zoom & view:** mouse wheel (zoom toward cursor / scroll grid), `Ctrl+Wheel` or status-bar slider (Browse tile size), drag (pan), `0` (Fit), `1` (1:1 physical pixels), `N` (toggle `nearest` upscaling), `Ctrl++` / `=` (zoom in), `Ctrl+-` (zoom out), `F` / `F11` (fullscreen)
- **Navigation:** `→` / `Space` / `J` (next photo), `←` / `Backspace` / `K` (previous photo), `↑` / `↓` (previous/next row), `PageUp` / `PageDown`, `Home` / `End`

---

## Requirements

- **Native Wayland session.** Clona renders through `VK_KHR_wayland_surface` and does not support X11 / XWayland; outside Wayland it shows an error and exits.
- **Vulkan driver** whose Wayland surfaces offer `VK_COLOR_SPACE_PASS_THROUGH_EXT` (`VK_EXT_swapchain_colorspace`), as Mesa's drivers do. Clona prefers a hardware GPU; a software driver such as lavapipe works too, only slower. The log names the device in use.
- **Compositor with `wp_color_management_v1`** that advertises the `parametric` feature, `bt2020` primaries, the `gamma22` and `st2084_pq` transfer functions, and the `relative` rendering intent. If any of these is missing, Clona reports which one and exits instead of presenting uncorrected colors.
  - **KDE Plasma / KWin** — supported (tested with KWin 6.8).
  - **GNOME / Mutter** — not supported yet: Mutter 50 offers only the `perceptual` intent.
  - **Other compositors** — untested.
- **Display & calibration:** works on any monitor, but is designed for wide-gamut and HDR displays. For accurate colors, set up your display's ICC profile or colorimetry in the compositor; Clona describes its output to the compositor, which applies the monitor calibration.

## Building & Packaging

### Build from Source

Dependencies: CMake 3.20+, a C++23 compiler, Qt 6 (Core, Gui, Svg, Widgets), Vulkan, wayland-client, wayland-protocols 1.41+, libplacebo, Exiv2, lcms2, libjpeg-turbo, libpng, libwebp, libjxl, libavif, and libheif. Distribution package names are listed in [`packaging/`](packaging/) and [`.github/workflows/build.yml`](.github/workflows/build.yml).

```bash
# Release build
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/usr
cmake --build build -j$(nproc)
./build/clona [file_or_directory...]
```

Or use the Clang development preset (`-O3 -g`):

```bash
cmake --preset clang
cmake --build --preset clang -j$(nproc)
```

### Tests

The tests need a Vulkan device and fail without one; Mesa's software driver (lavapipe) is enough. CI runs them on a Clang build with AddressSanitizer, LeakSanitizer, and UBSan, which the `clang-asan` preset reproduces locally:

```bash
cmake --preset clang-asan
cmake --build --preset clang-asan -j$(nproc)
ctest --preset clang-asan                                 # default Vulkan device
VK_LOADER_DRIVERS_SELECT='*lvp*' ctest --preset clang-asan  # force lavapipe
```

### Distribution Packaging & Releases

The project version is maintained in a single place (`project(clona VERSION ...)` in `CMakeLists.txt`). CMake generates the manpage and versioned packaging files into `build/packaging/`:

- **Gentoo:** `packaging/gentoo/media-gfx/clona/clona.ebuild.in` and `clona-9999.ebuild`
- **Arch Linux:** `packaging/arch/PKGBUILD.in`
- **Fedora:** `packaging/fedora/clona.spec.in`
- **Ubuntu / Debian:** `packaging/debian/`

Pushing a version tag (`git tag v0.2.0 && git push origin v0.2.0`) triggers `.github/workflows/release.yml`, which verifies that the tag matches `CMakeLists.txt`, builds native packages for Arch, Fedora, and Ubuntu alongside the versioned Gentoo ebuild, and attaches them to the GitHub Release.

Notable changes between releases are listed in [CHANGELOG.md](CHANGELOG.md).

---

## License

Clona is licensed under the **Artistic License 2.0** (`Artistic-2.0`). See [LICENSE](LICENSE) for the full license text.
