# Copyright 2026 Gentoo Authors
# Distributed under the terms of the GNU General Public License v2

EAPI=8

inherit cmake git-r3 xdg

DESCRIPTION="Color-managed wide-gamut photo viewer for Wayland"
HOMEPAGE="https://github.com/drake127/clona"
EGIT_REPO_URI="https://github.com/drake127/clona.git"

LICENSE="Artistic-2"
SLOT="0"
IUSE="test"
RESTRICT="!test? ( test )"

# Requires a C++23 compiler (<expected>, <print>, std::ranges) — e.g. >=sys-devel/gcc-14 or Clang.
COMMON_DEPEND="
	dev-libs/wayland
	>=dev-qt/qtbase-6.10:6[gui,wayland,widgets]
	>=dev-qt/qtsvg-6.10:6
	media-gfx/exiv2:=
	media-libs/lcms:2
	media-libs/libavif:=
	media-libs/libheif:=
	media-libs/libjpeg-turbo:=
	media-libs/libjxl:=
	media-libs/libplacebo:=[lcms,vulkan]
	>=media-libs/libpng-1.6.45:=
	media-libs/libwebp:=
	media-libs/vulkan-loader
"

DEPEND="
	${COMMON_DEPEND}
	>=dev-libs/wayland-protocols-1.41
	dev-util/vulkan-headers
	test? ( media-libs/mesa[video_cards_lavapipe] )
"

RDEPEND="${COMMON_DEPEND}"

BDEPEND="
	dev-libs/wayland
	virtual/pkgconfig
"

DOCS=( CHANGELOG.md README.md )

src_configure() {
	local mycmakeargs=(
		-DBUILD_TESTING=$(usex test)
	)
	cmake_src_configure
}
