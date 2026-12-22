add_library(vsl_live_c STATIC src/live_c.cpp)
add_library(verySL::vsl_live_c ALIAS vsl_live_c)
target_include_directories(vsl_live_c PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
    PRIVATE ../c_api/src)
target_link_libraries(vsl_live_c PRIVATE vsl_live)
if(VSL_INSTALL)
    install(TARGETS vsl_live_c EXPORT verySLTargets ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
    install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
endif()

if(VSL_BUILD_TESTS)
    add_executable(test_live_c ../../tests/c/test_live_c.c)
    set_target_properties(test_live_c PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF LINKER_LANGUAGE CXX)
    target_link_libraries(test_live_c PRIVATE verySL::vsl_live_c verySL::vsl_c)
    add_test(NAME vsl_live_c COMMAND test_live_c)
endif()
