cmake_minimum_required(VERSION 3.20)
project(clona VERSION 0.2.2 LANGUAGES C CXX)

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
find_package(Threads REQUIRED)

# System libraries:
# - wayland-client / wayland-protocols: binds wp_color_management_v1 on the Qt Wayland surface
# - libplacebo: Vulkan device/swapchain, GPU ICC 3D-LUT (lcms), disk shader cache, EWA/Hermite/Mitchell scaling
# - exiv2: EXIF metadata and orientation parsing
pkg_check_modules(WAYLAND_CLIENT REQUIRED IMPORTED_TARGET wayland-client)
pkg_check_modules(WAYLAND_PROTOCOLS REQUIRED wayland-protocols>=1.41)
pkg_check_modules(PLACEBO REQUIRED IMPORTED_TARGET libplacebo)
pkg_check_modules(EXIV2 REQUIRED IMPORTED_TARGET exiv2)
pkg_check_modules(LCMS2 REQUIRED IMPORTED_TARGET lcms2)
pkg_check_modules(LIBJXL REQUIRED IMPORTED_TARGET libjxl libjxl_threads)
pkg_check_modules(LIBJPEG REQUIRED IMPORTED_TARGET libjpeg)
pkg_check_modules(LIBAVIF REQUIRED IMPORTED_TARGET libavif)
pkg_check_modules(LIBHEIF REQUIRED IMPORTED_TARGET libheif)
pkg_check_modules(LIBPNG REQUIRED IMPORTED_TARGET libpng>=1.6.45)
pkg_check_modules(LIBWEBP REQUIRED IMPORTED_TARGET libwebp libwebpdemux libwebpmux)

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

# Generate C client bindings for the Wayland protocols the app uses: color-management-v1 to describe its frames
# and linux-dmabuf-v1 for the GPU the compositor composes on.
find_program(WAYLAND_SCANNER wayland-scanner REQUIRED)
pkg_get_variable(WL_PROTOCOLS_DIR wayland-protocols pkgdatadir)
set(WL_PROTOCOL_SOURCES)
foreach(protocol staging/color-management/color-management-v1 stable/linux-dmabuf/linux-dmabuf-v1)
    get_filename_component(name "${protocol}" NAME)
    set(xml "${WL_PROTOCOLS_DIR}/${protocol}.xml")
    if(NOT EXISTS "${xml}")
        message(FATAL_ERROR "Wayland ${name} protocol XML not found at: ${xml}")
    endif()
    set(header "${CMAKE_CURRENT_BINARY_DIR}/${name}-client-protocol.h")
    set(code "${CMAKE_CURRENT_BINARY_DIR}/${name}-protocol.c")
    add_custom_command(OUTPUT "${header}" COMMAND "${WAYLAND_SCANNER}" client-header "${xml}" "${header}"
                       DEPENDS "${xml}")
    add_custom_command(OUTPUT "${code}" COMMAND "${WAYLAND_SCANNER}" private-code "${xml}" "${code}"
                       DEPENDS "${xml}")
    list(APPEND WL_PROTOCOL_SOURCES "${header}" "${code}")
endforeach()

# The image model shared by the codecs and the renderer: images, their color and geometry.
add_library(clona_core STATIC
    src/core/clona_error.h
    src/core/image_buffer.cpp
    src/core/image_buffer.h
    src/core/image_geometry.cpp
    src/core/image_geometry.h
    src/core/image_metadata.cpp
    src/core/image_metadata.h
    src/core/thread_pool.cpp
    src/core/thread_pool.h
)
target_include_directories(clona_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src/core")
target_compile_options(clona_core PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -Wpedantic>)
target_link_libraries(clona_core PUBLIC Threads::Threads PRIVATE PkgConfig::EXIV2 PkgConfig::LCMS2)

# Image formats to and from the image model.
add_library(clona_io STATIC
    src/io/codec_error.h
    src/io/image_codec.cpp
    src/io/image_codec.h
    src/io/export_settings.h
    src/io/codecs/codec_base.cpp
    src/io/codecs/codec_base.h
    src/io/codecs/iso_gain_map.cpp
    src/io/codecs/iso_gain_map.h
    src/io/codecs/jxl_codec.cpp
    src/io/codecs/jpeg_codec.cpp
    src/io/codecs/avif_codec.cpp
    src/io/codecs/heif_codec.cpp
    src/io/codecs/png_codec.cpp
    src/io/codecs/webp_codec.cpp
    src/io/codecs/svg_codec.cpp
)
target_include_directories(clona_io PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src/io")
target_compile_options(clona_io PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -Wpedantic>)
target_link_libraries(clona_io
    PUBLIC
        clona_core
    PRIVATE
        Qt6::Gui
        Qt6::Svg
        PkgConfig::EXIV2
        PkgConfig::LCMS2
        PkgConfig::LIBJXL
        PkgConfig::LIBJPEG
        PkgConfig::LIBAVIF
        PkgConfig::LIBHEIF
        PkgConfig::LIBPNG
        PkgConfig::LIBWEBP
)

# Displaying the image model on a Vulkan surface.
add_library(clona_render STATIC
    src/render/device.cpp
    src/render/device.h
    src/render/device_impl.h
    src/render/presenter.cpp
    src/render/presenter.h
    src/render/render_image.cpp
    src/render/render_image.h
    src/render/render_image_impl.h
    src/render/display.h
    src/render/surface.h
    src/render/tile.cpp
    src/render/tile.h
    src/render/types.h
)
target_include_directories(clona_render PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src/render")
target_compile_options(clona_render PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -Wpedantic>)
target_link_libraries(clona_render
    PUBLIC
        clona_core
        Vulkan::Vulkan
    PRIVATE
        PkgConfig::PLACEBO
)

add_executable(clona
    src/app/main.cpp
    src/app/main_window.cpp
    src/app/main_window.h
    src/app/canvas.cpp
    src/app/canvas.h
    src/app/image_loader.cpp
    src/app/image_loader.h
    src/app/exif_reader.cpp
    src/app/exif_reader.h
    src/app/photo_item.h
    src/app/view_layout.cpp
    src/app/view_layout.h
    src/app/wayland_surface.cpp
    src/app/wayland_surface.h
    ${WL_PROTOCOL_SOURCES}
)
target_include_directories(clona PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")

# Embed data/clona.svg into the binary as :/icons/clona.svg (single source of truth for the app icon).
qt_add_resources(clona "clona_icons"
    PREFIX "/icons"
    BASE "data"
    FILES data/clona.svg
)

target_compile_definitions(clona PRIVATE CLONA_VERSION="${PROJECT_VERSION}")
target_compile_options(clona PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -Wpedantic>)
target_link_libraries(clona PRIVATE
    clona_io
    clona_render
    PkgConfig::WAYLAND_CLIENT
    Qt6::GuiPrivate
    Qt6::Svg
    Qt6::Widgets
)

if(BUILD_TESTING)
    find_package(Qt6 REQUIRED COMPONENTS Test)
    add_subdirectory(tests)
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
