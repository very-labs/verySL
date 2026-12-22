add_library(vsl_ext_detail_schema STATIC
    src/detail_projector.cpp
)
target_include_directories(vsl_ext_detail_schema PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)
target_link_libraries(vsl_ext_detail_schema PUBLIC
    vsl_text vsl_model
)

if(VSL_BUILD_TESTS)
add_executable(test_detail_schema tests/test_detail_schema.cpp)
target_link_libraries(test_detail_schema PRIVATE vsl_ext_detail_schema)
target_compile_definitions(test_detail_schema PRIVATE
    VSL_DETAIL_EXT_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
)
add_test(NAME vsl_ext_detail_schema COMMAND test_detail_schema)
endif()
