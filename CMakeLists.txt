cmake_minimum_required(VERSION 3.20)
project(clona VERSION 0.1.0 LANGUAGES C CXX)

include(CheckSymbolExists)
include(CMakePushCheckState)
include(CTest)
include(GNUInstallDirs)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_AUTOMOC ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Qt6: GuiPrivate provides QPlatformNativeInterface (wl_display / wl_surface); Svg renders embedded clona.svg.
set(QT_NO_PRIVATE_MODULE_WARNING ON)
find_package(Qt6 REQUIRED COMPONENTS Core Gui GuiPrivate Svg Widgets)
find_package(Vulkan REQUIRED)
find_package(PkgConfig REQUIRED)

# System libraries:
# - wayland-client / wayland-protocols: binds wp_color_management_v1 on the Qt Wayland surface
# - libplacebo: Vulkan device/swapchain, GPU ICC 3D-LUT (lcms), disk shader cache, EWA/Hermite/Mitchell scaling
# - exiv2: EXIF metadata and orientation parsing
pkg_check_modules(WAYLAND_CLIENT REQUIRED IMPORTED_TARGET wayland-client)
pkg_check_modules(WAYLAND_PROTOCOLS REQUIRED wayland-protocols>=1.41)
pkg_check_modules(PLACEBO REQUIRED IMPORTED_TARGET libplacebo)
pkg_check_modules(EXIV2 REQUIRED IMPORTED_TARGET exiv2)

# Verify libplacebo was compiled with Vulkan and lcms2 support.
cmake_push_check_state(RESET)
set(CMAKE_REQUIRED_INCLUDES ${PLACEBO_INCLUDE_DIRS})
check_symbol_exists(PL_HAVE_VULKAN "libplacebo/config.h" HAVE_PLACEBO_VULKAN)
check_symbol_exists(PL_HAVE_LCMS "libplacebo/config.h" HAVE_PLACEBO_LCMS)
cmake_pop_check_state()
if(NOT HAVE_PLACEBO_VULKAN)
    message(FATAL_ERROR "libplacebo must be built with Vulkan support (PL_HAVE_VULKAN)")
endif()
if(NOT HAVE_PLACEBO_LCMS)
    message(FATAL_ERROR "libplacebo must be built with lcms2 support (PL_HAVE_LCMS)")
endif()

# Generate C client bindings for Wayland's staging color-management-v1 protocol.
find_program(WAYLAND_SCANNER wayland-scanner REQUIRED)
pkg_get_variable(WL_PROTOCOLS_DIR wayland-protocols pkgdatadir)
set(CM_XML "${WL_PROTOCOLS_DIR}/staging/color-management/color-management-v1.xml")
if(NOT EXISTS "${CM_XML}")
    message(FATAL_ERROR "Wayland color-management-v1 protocol XML not found at: ${CM_XML}")
endif()
set(CM_HDR "${CMAKE_CURRENT_BINARY_DIR}/color-management-v1-client-protocol.h")
set(CM_SRC "${CMAKE_CURRENT_BINARY_DIR}/color-management-v1-protocol.c")

add_custom_command(
    OUTPUT "${CM_HDR}"
    COMMAND "${WAYLAND_SCANNER}" client-header "${CM_XML}" "${CM_HDR}"
    DEPENDS "${CM_XML}"
)
add_custom_command(
    OUTPUT "${CM_SRC}"
    COMMAND "${WAYLAND_SCANNER}" private-code "${CM_XML}" "${CM_SRC}"
    DEPENDS "${CM_XML}"
)

add_executable(clona
    src/main.cpp
    src/main_window.cpp
    src/main_window.h
    src/canvas.cpp
    src/canvas.h
    src/view_layout.cpp
    src/view_layout.h
    src/vulkan_renderer.cpp
    src/vulkan_renderer.h
    src/image_loader.cpp
    src/image_loader.h
    src/ultrahdr_parser.cpp
    src/ultrahdr_parser.h
    src/exif_reader.cpp
    src/exif_reader.h
    src/wayland_cm.cpp
    src/wayland_cm.h
    src/display_color_backend.h
    src/photo_item.h
    src/types.h
    "${CM_HDR}"
    "${CM_SRC}"
)

# Embed data/clona.svg into the binary as :/icons/clona.svg (single source of truth for the app icon).
qt_add_resources(clona "clona_icons"
    PREFIX "/icons"
    BASE "data"
    FILES data/clona.svg
)

target_include_directories(clona PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_compile_definitions(clona PRIVATE CLONA_VERSION="${PROJECT_VERSION}")
target_compile_options(clona PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -Wpedantic>)
target_link_libraries(clona PRIVATE
    Qt6::Core
    Qt6::Gui
    Qt6::GuiPrivate
    Qt6::Svg
    Qt6::Widgets
    Vulkan::Vulkan
    PkgConfig::WAYLAND_CLIENT
    PkgConfig::PLACEBO
    PkgConfig::EXIV2
)

if(BUILD_TESTING)
    # Unit tests will be registered here (e.g. via add_subdirectory(tests)).
endif()

configure_file(data/clona.1.in "${CMAKE_CURRENT_BINARY_DIR}/clona.1" @ONLY)

# Generate versioned distribution packaging metadata into the build directory (single version source of truth).
configure_file(packaging/arch/PKGBUILD.in "${CMAKE_CURRENT_BINARY_DIR}/packaging/arch/PKGBUILD" @ONLY)
configure_file(packaging/fedora/clona.spec.in "${CMAKE_CURRENT_BINARY_DIR}/packaging/fedora/clona.spec" @ONLY)
configure_file(packaging/debian/changelog.in "${CMAKE_CURRENT_BINARY_DIR}/packaging/debian/changelog" @ONLY)
configure_file(
    packaging/gentoo/media-gfx/clona/clona.ebuild.in
    "${CMAKE_CURRENT_BINARY_DIR}/packaging/gentoo/media-gfx/clona/clona-${PROJECT_VERSION}.ebuild"
    @ONLY
)

install(TARGETS clona RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
install(FILES data/clona.desktop DESTINATION "${CMAKE_INSTALL_DATADIR}/applications")
install(FILES data/clona.svg DESTINATION "${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps")
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/clona.1" DESTINATION "${CMAKE_INSTALL_MANDIR}/man1")
