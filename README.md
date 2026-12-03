![Clona](data/clona.svg)

# Clona

[![CI Build](https://github.com/drake127/clona/actions/workflows/ci.yml/badge.svg)](https://github.com/drake127/clona/actions/workflows/ci.yml)
[![Latest Release](https://img.shields.io/github/v/release/drake127/clona?label=release)](https://github.com/drake127/clona/releases)
[![License: Artistic-2.0](https://img.shields.io/badge/license-Artistic--2.0-blue.svg)](LICENSE)

A fast, color-accurate C++23 photo browser and viewer for **Wayland** with a native **FP16 linear scRGB** GPU pipeline built on Vulkan, `libplacebo`, and `wp_color_management_v1`.

## Why Clona?

Modern displays routinely cover Display P3 or AdobeRGB, support HDR headroom, and run at fractional HiDPI scales (125%–200%) on Wayland. Most Linux image viewers still fall short in at least one of these areas:

- **8-bit sRGB clipping** — images are converted to 8-bit sRGB on the CPU, discarding wide-gamut colors and HDR highlights before they ever reach the display.
- **Missing Wayland color management** — surfaces are left untagged instead of negotiating wide-gamut or HDR presentation through `wp_color_management_v1`.
- **Blurry fractional HiDPI scaling** — rendering photos into logical-pixel buffers causes the compositor to rescale the image a second time, making true 1:1 pixel inspection impossible.
- **Sluggish browsing** — synchronous decoding and CPU-side ICC transforms stall navigation in large photo folders.

## Project Goal

Clona aims to be a **fast, faithful photo browser and viewer** for Linux/Wayland desktops (KDE Plasma / KWin, GNOME Mutter, wlroots):

- **Fast** enough for effortless daily browsing of large directories, with asynchronous decoding, LRU caching, and neighbor prefetching.
- **Faithful** enough for color-critical photography work, preserving full bit depth, embedded ICC profiles, wide gamuts, HDR gain maps, and exact 1:1 physical panel pixels from disk to display.

---

## Features: From Basics to Advanced

### 1. Fast Browsing & Everyday Viewing
- **Three view modes:**
  - **Single Photo (`Alt+1`)** — distraction-free full-resolution viewing with smooth zoom and pan.
  - **Filmstrip (`Alt+2`)** — 3-up centered comparison for culling and comparing shots side by side.
  - **Browse Grid (`Alt+3` / `B` / `Tab`)** — smoothly scrollable thumbnail grid with continuous tile-size adjustment (`Ctrl+Wheel` or status-bar slider).
- **Asynchronous I/O pipeline (`src/image_loader.*`):** background decoding on `QThreadPool`, LRU texture/image cache, automatic neighbor prefetching, and live directory watching.
- **Panels & file management (`src/main_window.*`, `src/exif_reader.*`):** toggleable Folders tree (`F9`), asynchronous EXIF Info panel (`I`, including Ultra HDR Gain Map detection), and safe Trash / Permanent Delete actions.
- **Broad format support:** reads every format supported by installed Qt 6 / KImageFormats plugins — JPEG, PNG, WebP, TIFF, JPEG XL, AVIF, HEIF, SVG/SVGZ, EXR, and more.

### 2. Pixel-Exact Rendering & HiDPI Separation
- **Decoupled UI and image scaling (`src/main_window.*`, `src/canvas.*`):** the Qt `QMainWindow` (menus, docks, status bar) scales cleanly with fractional HiDPI settings, while the embedded `Canvas` (`QWindow` with `VulkanSurface`) owns a dedicated Wayland subsurface rendered at exact **physical panel resolution**. `1:1` zoom (`1`) always maps 1 image pixel to 1 physical display pixel.
- **High-quality linear-light GPU scaling (`src/vulkan_renderer.*`):** powered by `libplacebo` with **`ewa_lanczossharp`** upscaling (or **`nearest`** via `N` for raw pixel inspection) and switchable **`hermite` / `mitchell`** downscaling in linear light — with video-oriented debanding, grain, and sigmoid clipping disabled for photographic fidelity.

### 3. Wide-Gamut & HDR Color Pipeline
- **Unbounded FP16 linear scRGB output (`src/wayland_cm.*`, `src/vulkan_renderer.*`):** allocates a `VK_FORMAT_R16G16B16A16_SFLOAT` Vulkan swapchain and tags it via `wp_color_management_v1` as **scRGB** (`sRGB primaries + ext_linear`, `Relative Colorimetric`). Unbounded float values carry sRGB, Display P3, AdobeRGB, ProPhoto RGB, and HDR (`> 1.0`) without gamut clipping, with automatic fallback to 10-bit / 8-bit **Display P3 (Gamma 2.2)** when FP16 swapchains are unavailable.
- **Zero-copy GPU upload & ICC 3D-LUT:** uploads 8-bit, 16-bit integer, FP16, and FP32 textures (including alpha) directly to the GPU and passes raw embedded ICC v2/v4 profiles straight to `libplacebo` (`pl_frame.profile`) for sub-millisecond GPU 3D-LUT conversion (`lcms2`), cached on disk at `~/.cache/clona/placebo.cache`.
- **ISO 21496-1 / Ultra HDR Gain Maps (`src/ultrahdr_parser.*`):** parses XMP gain-map metadata (`hdrgm:*` / `GainMapMax`) and MPF secondary gain-map JPEGs (e.g. Google Pixel HDR+ photos) to reconstruct full-resolution linear **FP16 HDR** (`> 1.0`, toggleable with `H`).
- **Live compositor feedback & deterministic tone-mapping (`src/display_color_backend.h`):** listens to `preferred_changed` / `preferred_changed2` events to adapt immediately when toggling HDR, changing SDR brightness, or moving across monitors. When HDR content exceeds current display headroom (or is viewed on an SDR monitor), `libplacebo` applies deterministic static spline tone-mapping based on image and display `hdr.max_luma`.
- **GPU Gamut & HDR Overlay (`G`):** an output-space-independent `libplacebo` shader (`PL_HOOK_PRE_OUTPUT`) that dims in-gamut sRGB pixels to grayscale, highlights out-of-sRGB wide-gamut colors in **magenta**, and highlights HDR peaks `> 1.0` in **amber**.

### Input & Output Summary

| Input color space / format | Pipeline behavior |
|---|---|
| **sRGB** (tagged, untagged `sRGB (assumed)`, **SVG/SVGZ**) | Zero-copy GPU upload and linearization via `libplacebo`. Small SVGs rasterize to at least 256 px. |
| **Display P3** (ICC or native `QColorSpace::DisplayP3`) | GPU 3D ICC LUT (`lcms2`) or exact 3×3 matrix into unbounded FP16 scRGB without gamut compression. |
| **Embedded ICC v2 / v4** (AdobeRGB, ProPhoto, Rec.2020, custom) | Raw ICC profile passed to `libplacebo` (`pl_frame.profile`) with persistent disk cache. |
| **Ultra HDR / ISO 21496-1 Gain Map** | Full-resolution linear FP16 HDR reconstruction (`> 1.0`), toggleable with `H`. |
| **Pixel formats (zero-copy)** | 8-bit (`RGB32`/`RGBA8888`), 16-bit int (`RGBA64`), **FP16** (`RGBA16FPx4`), **FP32** (`RGBA32FPx4`) + alpha. |

| Output mode | Status bar & behavior |
|---|---|
| **Wayland SDR (`wp_color_management_v1`)** | `16-bit FP Vulkan scRGB (SDR)` — BT.2020 target gamut metadata, lossless Display P3 / AdobeRGB delivery. |
| **Wayland HDR (`wp_color_management_v1`)** | `16-bit FP Vulkan scRGB (HDR X.X×)` — uses live `max_nits / reference_nits` headroom from compositor feedback. |
| **Integer swapchain fallback** | Automatic fallback to 10-bit / 8-bit **Vulkan Display P3 (Gamma 2.2)**. |

---

## Keyboard Shortcuts

- **Files:** `Ctrl+O` (open file), `Ctrl+Shift+O` (open directory), `Delete` (move to trash), `Shift+Delete` (delete permanently), `Q` / `Ctrl+Q` (quit)
- **View modes:** `Alt+1` (Single), `Alt+2` (Filmstrip 3-up), `Alt+3` / `B` / `Tab` (Browse Grid), `Enter` / double-click (open in Single / toggle Fit & 1:1), `Esc` (back to Browse / exit fullscreen)
- **Panels & analysis:** `F9` (Folders tree), `I` (EXIF Info panel), `G` (GPU Gamut & HDR Overlay), `H` (toggle Ultra HDR Gain Map), `F1` (in-app manual)
- **Zoom & view:** Mouse wheel (zoom toward cursor / scroll grid), `Ctrl+wheel` or status-bar slider (Browse tile size), drag (pan), `0` (Fit), `1` (1:1 physical pixels), `N` (toggle `Nearest` pixelized upscaling), `+` / `-`, `F` / `F11` (fullscreen)
- **Navigation:** `←` / `→`, `Space` / `Backspace`, `J` / `K` (previous/next photo), `↑` / `↓` (previous/next row), `PageUp` / `PageDown`, `Home` / `End`

---

## Requirements

- **Native Wayland session** — Clona targets Wayland directly (`VK_KHR_wayland_surface`) and does not support X11 / XWayland.
- **Vulkan-capable GPU & drivers** — supports `VK_FORMAT_R16G16B16A16_SFLOAT` for FP16 linear scRGB output (with automatic fallback to 10-bit / 8-bit Vulkan swapchains).
- **Color-managed Wayland compositor (`wp_color_management_v1`):**
  - **KDE Plasma / KWin (6.3+)** — primary tested compositor; full FP16 scRGB wide-gamut & HDR support with live brightness/headroom feedback.
  - **GNOME / Mutter (48+)** — supports `wp_color_management_v1` wide-gamut and HDR presentation.
  - **wlroots / Hyprland / Sway** — supported where `wp_color_management_v1` is enabled (otherwise falls back to standard Vulkan presentation).
- **Display & calibration** — works on any monitor, but is designed for wide-gamut (Display P3 / AdobeRGB) and HDR displays. For accurate colors, configure a calibrated display ICC profile or factory-calibrated EDID/colorimetry in your compositor — Clona hands off color-managed linear scRGB frames so the compositor applies the monitor's calibration cleanly.

## Building & Packaging

### Build from Source

Build and runtime library dependencies are declared in [`CMakeLists.txt`](CMakeLists.txt) and [`packaging/`](packaging/).

```bash
# Standard Release build
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/usr
cmake --build build -j$(nproc)
./build/clona [file_or_directory...]
```

Or use the bundled Clang development preset (`-O3 -g`):

```bash
cmake --preset clang
cmake --build --preset clang -j$(nproc)
```

### Distribution Packaging & Releases

The project version is maintained in a single place (`project(clona VERSION ...)` in `CMakeLists.txt`). CMake generates the manpage and versioned packaging files into `build/packaging/`:

- **Gentoo:** `packaging/gentoo/media-gfx/clona/clona.ebuild.in` and `clona-9999.ebuild`
- **Arch Linux:** `packaging/arch/PKGBUILD.in`
- **Fedora:** `packaging/fedora/clona.spec.in`
- **Ubuntu / Debian:** `packaging/debian/`

Pushing a version tag (`git tag v0.1.0 && git push origin v0.1.0`) triggers `.github/workflows/release.yml`, which verifies that the tag matches `CMakeLists.txt`, builds native packages for Arch, Fedora, and Ubuntu alongside the versioned Gentoo ebuild, and attaches them to the GitHub Release.

---

## License

Clona is licensed under the **Artistic License 2.0** (`Artistic-2.0`). See [LICENSE](LICENSE) for the full license text.
