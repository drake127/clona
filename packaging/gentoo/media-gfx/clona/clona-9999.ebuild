# Copyright 2026 Gentoo Authors
# Distributed under the terms of the GNU General Public License v2

EAPI=8

inherit cmake git-r3 optfeature xdg

DESCRIPTION="Wayland Vulkan/libplacebo FP16 linear scRGB wide-gamut image viewer"
HOMEPAGE="https://github.com/drake127/clona"
EGIT_REPO_URI="https://github.com/drake127/clona.git"

LICENSE="Artistic-2"
SLOT="0"
IUSE="+kimageformats"

# Requires a C++23 compiler (<expected>, <print>, std::ranges) — e.g. >=sys-devel/gcc-14 or Clang.
COMMON_DEPEND="
	dev-libs/wayland
	>=dev-qt/qtbase-6.10:6[gui,wayland,widgets]
	>=dev-qt/qtsvg-6.10:6
	media-gfx/exiv2:=
	media-libs/libplacebo:=[lcms,vulkan]
	media-libs/vulkan-loader
"

DEPEND="
	${COMMON_DEPEND}
	>=dev-libs/wayland-protocols-1.41
	dev-util/vulkan-headers
"

RDEPEND="
	${COMMON_DEPEND}
	kimageformats? ( kde-frameworks/kimageformats:6 )
"

BDEPEND="
	dev-libs/wayland
	virtual/pkgconfig
"

DOCS=( README.md )

pkg_postinst() {
	xdg_pkg_postinst
	optfeature "additional image formats (TIFF, WebP, ...)" dev-qt/qtimageformats:6
	optfeature "JPEG XL, AVIF, and HEIF support" "kde-frameworks/kimageformats:6[avif,heif,jpegxl]"
}
