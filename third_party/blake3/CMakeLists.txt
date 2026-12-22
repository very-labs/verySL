# Portable C sources from https://github.com/BLAKE3-team/BLAKE3/tree/1.8.2/c (CC0).
add_library(vsl_blake3 STATIC blake3.c blake3_dispatch.c blake3_portable.c)
target_include_directories(vsl_blake3 SYSTEM PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_definitions(vsl_blake3 PRIVATE BLAKE3_NO_SSE2 BLAKE3_NO_SSE41
    BLAKE3_NO_AVX2 BLAKE3_NO_AVX512 BLAKE3_USE_NEON=0)
if(MSVC)
    target_compile_options(vsl_blake3 PRIVATE /W0)
else()
    target_compile_options(vsl_blake3 PRIVATE -w)
endif()
set_target_properties(vsl_blake3 PROPERTIES C_STANDARD 11 POSITION_INDEPENDENT_CODE ON)
