# Adds the test executable test_<name>, built from test_<name>.cpp and linked to the libraries after the name
# besides those test_helpers.h uses.
function(clona_add_test name)
    add_executable(test_${name} test_${name}.cpp)
    target_compile_options(test_${name} PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -Wpedantic>)
    target_link_libraries(test_${name} PRIVATE clona_core Qt6::Test PkgConfig::LCMS2 PkgConfig::LIBAVIF ${ARGN})
    add_test(NAME ${name} COMMAND test_${name})
    # libplacebo only logs failed validation and skips the operation, which a passing test would hide.
    set_tests_properties(${name} PROPERTIES FAIL_REGULAR_EXPRESSION "Validation failed")
endfunction()

clona_add_test(image_buffer)
clona_add_test(iso_gain_map)
clona_add_test(scrgb_pipeline PkgConfig::LIBJXL PkgConfig::LIBJPEG PkgConfig::LIBPNG)
clona_add_test(display_viewing PkgConfig::LIBJPEG PkgConfig::LIBPNG PkgConfig::LIBWEBP)
clona_add_test(display_fidelity PkgConfig::LIBJXL PkgConfig::LIBJPEG PkgConfig::LIBPNG PkgConfig::PLACEBO)
clona_add_test(ultrahdr_display PkgConfig::LIBJXL PkgConfig::LIBJPEG)
clona_add_test(codec_roundtrip PkgConfig::LIBHEIF)

# Application code that needs no window.
clona_add_test(app PkgConfig::EXIV2)
target_sources(test_app PRIVATE "${PROJECT_SOURCE_DIR}/src/app/exif_reader.cpp"
                               "${PROJECT_SOURCE_DIR}/src/app/image_loader.cpp")
target_include_directories(test_app PRIVATE "${PROJECT_SOURCE_DIR}/src/app")
