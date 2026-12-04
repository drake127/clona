add_executable(test_image_buffer
    test_image_buffer.cpp
)
target_compile_options(test_image_buffer PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -Wpedantic>)
target_link_libraries(test_image_buffer PRIVATE
    clona_core
    Qt6::Test
    PkgConfig::LCMS2
)
add_test(NAME image_buffer COMMAND test_image_buffer)

add_executable(test_iso_gain_map
    test_iso_gain_map.cpp
)
target_compile_options(test_iso_gain_map PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -Wpedantic>)
target_link_libraries(test_iso_gain_map PRIVATE
    clona_core
    Qt6::Test
)
add_test(NAME iso_gain_map COMMAND test_iso_gain_map)

add_executable(test_scrgb_pipeline
    test_scrgb_pipeline.cpp
)
target_compile_options(test_scrgb_pipeline PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -Wpedantic>)
target_link_libraries(test_scrgb_pipeline PRIVATE
    clona_core
    Qt6::Test
    PkgConfig::LCMS2
    PkgConfig::LIBJXL
    PkgConfig::LIBJPEG
    PkgConfig::LIBPNG
)
add_test(NAME scrgb_pipeline COMMAND test_scrgb_pipeline)

add_executable(test_display_viewing
    test_display_viewing.cpp
)
target_compile_options(test_display_viewing PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -Wpedantic>)
target_link_libraries(test_display_viewing PRIVATE
    clona_core
    Qt6::Test
    PkgConfig::LCMS2
    PkgConfig::LIBJPEG
    PkgConfig::LIBPNG
    PkgConfig::LIBAVIF
    PkgConfig::LIBWEBP
)
add_test(NAME display_viewing COMMAND test_display_viewing)

add_executable(test_display_fidelity
    test_display_fidelity.cpp
)
target_compile_options(test_display_fidelity PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -Wpedantic>)
target_link_libraries(test_display_fidelity PRIVATE
    clona_core
    Qt6::Test
    PkgConfig::LCMS2
    PkgConfig::LIBJXL
    PkgConfig::LIBJPEG
    PkgConfig::LIBPNG
    PkgConfig::LIBAVIF
)
add_test(NAME display_fidelity COMMAND test_display_fidelity)

add_executable(test_ultrahdr_display
    test_ultrahdr_display.cpp
)
target_compile_options(test_ultrahdr_display PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -Wpedantic>)
target_link_libraries(test_ultrahdr_display PRIVATE
    clona_core
    Qt6::Test
    PkgConfig::LCMS2
    PkgConfig::LIBJXL
    PkgConfig::LIBJPEG
    PkgConfig::LIBAVIF
)
add_test(NAME ultrahdr_display COMMAND test_ultrahdr_display)

add_executable(test_codec_roundtrip
    test_codec_roundtrip.cpp
)
target_compile_options(test_codec_roundtrip PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -Wpedantic>)
target_link_libraries(test_codec_roundtrip PRIVATE
    clona_core
    Qt6::Test
    PkgConfig::LCMS2
    PkgConfig::LIBAVIF
    PkgConfig::LIBHEIF
)
add_test(NAME codec_roundtrip COMMAND test_codec_roundtrip)
