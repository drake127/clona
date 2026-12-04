# Adds the test executable test_<name>, built from test_<name>.cpp and linked to the libraries after the name.
function(clona_add_test name)
    add_executable(test_${name} test_${name}.cpp)
    target_compile_options(test_${name} PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -Wpedantic>)
    target_link_libraries(test_${name} PRIVATE clona_core Qt6::Test ${ARGN})
    add_test(NAME ${name} COMMAND test_${name})
endfunction()

clona_add_test(image_buffer PkgConfig::LCMS2)
clona_add_test(iso_gain_map)
clona_add_test(scrgb_pipeline PkgConfig::LCMS2 PkgConfig::LIBJXL PkgConfig::LIBJPEG PkgConfig::LIBPNG)
clona_add_test(display_viewing
    PkgConfig::LCMS2 PkgConfig::LIBJPEG PkgConfig::LIBPNG PkgConfig::LIBAVIF PkgConfig::LIBWEBP)
clona_add_test(display_fidelity
    PkgConfig::LCMS2 PkgConfig::LIBJXL PkgConfig::LIBJPEG PkgConfig::LIBPNG PkgConfig::LIBAVIF)
clona_add_test(ultrahdr_display PkgConfig::LCMS2 PkgConfig::LIBJXL PkgConfig::LIBJPEG PkgConfig::LIBAVIF)
clona_add_test(codec_roundtrip PkgConfig::LCMS2 PkgConfig::LIBAVIF PkgConfig::LIBHEIF)
