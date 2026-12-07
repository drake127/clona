# Changelog

Notable changes to Clona, for users and packagers. The format is based on
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and versions follow
[Semantic Versioning](https://semver.org/). Each version links to its release, which shows the
release date.

## [0.2.2](https://github.com/drake127/clona/releases/tag/v0.2.2)

### Added
- Shown images are reloaded when another program changes them on disk, including programs that
  save through a new file.
- Previews in the browser show HDR gain maps too, weighted for the display like the full view.
- When the compositor rejects the output description for a display, Clona keeps encoding frames
  for the last description it accepted and says so in the status bar.

### Changed
- On systems with several GPUs, Clona renders on the one the compositor composes on, so frames
  are not copied between GPUs. This uses the `linux-dmabuf-v1` protocol from wayland-protocols.
- Vulkan and the shader cache are initialized in the background at startup, and images are
  decoded and uploaded to the GPU off the GUI thread, so the window no longer stalls on them.
  Decoding a file you have moved away from stops early.
- Files are recognized by their signature only (except SVG): a `.avif` file that is not AVIF is
  reported as an unknown format, not as a damaged AVIF.
- The gamut overlay covers only the images, not the background and the highlight around them.
- The status bar, the EXIF panel and the 1:1 zoom use the cropped and oriented size of the image
  in the file, also while a reduced preview is shown. Replacing the preview by the full image no
  longer moves the view.
- Internally Clona is split into three static libraries (image model, formats, renderer). The
  installed files are unchanged.

### Fixed
- Interlaced PNG images are read without a libpng warning.
- A missing SVG file is reported as a file error instead of an SVG error.
- Gain maps and metadata that cannot be read are reported in the log instead of being dropped
  silently.

## [0.2.1](https://github.com/drake127/clona/releases/tag/v0.2.1)

### Added
- AVIF and HEIF images without an ICC profile are shown with all the CICP color descriptions
  libplacebo supports: the HDR transfer functions PQ and HLG, BT.709, BT.601, gamma 2.2 and 2.8,
  and the BT.601, BT.470 M, DCI-P3, and EBU 3213 primaries. Other descriptions are still shown as
  sRGB and reported in the log.
- The peak luminance of HDR images is taken from their metadata (the content light level of AVIF
  and HEIF, the mastering display of HEIF, the intensity target of PQ JPEG XL images), so they are
  tone-mapped to the display's range. Where Clona has to guess it, and for the assumed parameters
  of Apple HDR gain maps, it logs an error. libplacebo older than 7.387 ignores the content light
  level, so with it an image that has no mastering display is tone-mapped as 10000 nits.

### Changed
- Clona describes its output for the display the compositor prefers for its window: BT.2020 with
  Gamma 2.2 on SDR displays, BT.2100 PQ on HDR displays. It replaces the Display P3 output, which
  current Mesa drivers selected and which showed HDR images as SDR (and too dark with HDR enabled
  in the compositor), and the scRGB output they never selected. The compositor now needs the
  `bt2020` primaries and the `st2084_pq` transfer function instead of `display_p3`.
- HDR images are tone-mapped only when they are brighter than the display, each on its own.
- Images with transparency blend with the background in linear light instead of in Gamma 2.2.

### Fixed
- Gain map HDR images (Ultra HDR, JPEG XL, AVIF, HEIF) are shown with the gain map weighted by the
  display's headroom, as ISO 21496-1 specifies: an SDR display shows the SDR image, and a display
  with less headroom than the image shows the rendition for its headroom. Before, the full HDR
  rendition was tone-mapped down to the display.
- JPEG XL images are shown by their encoded color description instead of the ICC profile libjxl
  derives from it, which tone-mapped PQ and HLG images to SDR and clipped linear HDR images. A
  description that only an ICC profile can express is still shown as SDR, and Clona reports it in
  its log.

## [0.2.0](https://github.com/drake127/clona/releases/tag/v0.2.0)

### Added
- Native decoders for JPEG (libjpeg-turbo), PNG (libpng), WebP (libwebp), JPEG XL (libjxl),
  AVIF (libavif), and HEIC/HEIF (libheif), replacing Qt image plugins. They decode 10/12/16-bit and
  HDR images at full precision, and images without an ICC profile use the color description in the
  file (CICP for AVIF and HEIF, the JPEG XL color encoding). AVIF and HEIF are shown correctly so far
  with sRGB, Display P3, or BT.2020 primaries and the sRGB or linear transfer function. Other color
  descriptions, such as the HDR transfer functions PQ and HLG, and the PNG `cICP`, `gAMA`, and `cHRM`
  chunks are shown as sRGB until a later release, and Clona reports them in its log.
- Gain map HDR for JPEG XL (`jhgm`), AVIF (`tmap`), and HEIF (Apple HDR gain maps, with fixed
  parameters for now), in addition to Ultra HDR JPEG.
- Clona shows an error dialog and exits when it cannot present color-managed output: outside a
  Wayland session, when the Vulkan driver cannot leave color management to Clona, or when the
  compositor lacks a `wp_color_management_v1` capability Clona needs. The dialog names the cause.
- Test suite (`ctest`). Tests that render need a Vulkan device (Mesa's lavapipe is enough) and fail without one.

### Changed
- Gain maps are applied on the GPU. Toggling HDR with `H` is instant and no longer decodes the
  image again.
- Gamut conversion of ICC-profiled images is colorimetric (clipping), without perceptual
  desaturation.
- Packaging depends on libjpeg-turbo, libpng (1.6.45 or newer), libwebp, libjxl, libavif, libheif, and
  lcms2, and no longer recommends KImageFormats or Qt image format plugins.
- Orientation and crop are applied on the GPU while rendering instead of by rotating the decoded
  pixels on the CPU.
- The desktop entry registers Clona only for the image types it can open.
- The Gentoo ebuilds have a `test` USE flag and no longer build the tests otherwise.

### Removed
- Formats that were only available through Qt image plugins, such as TIFF, EXR, and BMP.
- CMYK JPEG images, which Qt's JPEG plugin opened, fail to load with an error until a later release.

### Fixed
- GNOME Mutter no longer kills Clona with a Wayland protocol error. Mutter is not supported yet
  (it lacks the relative colorimetric intent), so Clona now reports this in a dialog.
- Crafted or damaged files can no longer cause out-of-bounds reads in the JPEG MPF and EXIF
  parsers, misparse JPEG XL gain maps, overflow buffer sizes of very large images, or leak memory
  and skip cleanup when a JPEG or PNG is truncated.
- AVIF images with a rotation, mirror, or crop (`irot`, `imir`, `clap`) and PNG and WebP images
  with an EXIF orientation are shown upright.
- Images too large to fit in memory fail to load with an error instead of crashing Clona.
- Reading XMP metadata from several images at once no longer races inside Exiv2.
- Quitting Clona while the EXIF panel is still reading a file can no longer crash it.
- Quitting Clona releases the Vulkan swapchain and color management before Qt destroys the window's Wayland
  surface, instead of after it.
- Setting up color management no longer handles Qt's pending window events in the middle of drawing the
  first frame, which could redraw recursively and hang when the window's scale or screen changed at that moment.
- Clona starts on systems whose only Vulkan driver is a software one, such as Mesa's lavapipe,
  instead of failing to create a Vulkan device.
- The live Gentoo ebuild (`clona-9999`) lists the native codec libraries it needs.

## [0.1.0](https://github.com/drake127/clona/releases/tag/v0.1.0)

Initial release.

### Added
- Photo browser and viewer for Wayland that renders with Vulkan and libplacebo and tags its
  surface via `wp_color_management_v1`, preferring a half-float linear scRGB swapchain with a
  Display P3 (Gamma 2.2) fallback.
- Single Photo, Filmstrip (3-up), and Browse Grid view modes with keyboard navigation, zoom to
  cursor, and adjustable thumbnail size.
- Asynchronous decoding with an LRU image cache, neighbor prefetching, and directory watching.
- Folders tree, EXIF Info panel, and Move to Trash / Delete Permanently.
- Images decoded through Qt image plugins (including KImageFormats), with embedded ICC profiles
  converted on the GPU by libplacebo.
- Ultra HDR JPEG gain maps (XMP `hdrgm`, MPF), reconstructed on the CPU and toggled with `H`.
- Exact 1:1 physical pixels under fractional HiDPI scaling, `ewa_lanczossharp` / `nearest`
  upscaling, and `hermite` / `mitchell` downscaling in linear light.
- Gamut and HDR overlay (`G`) marking colors outside sRGB and values above SDR white.
- Packages for Arch Linux, Fedora, and Ubuntu, and a Gentoo ebuild, built by the release workflow.
