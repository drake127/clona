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
