include(GNUInstallDirs)

add_library(vsl_prediction_c STATIC src/prediction_c.cpp)
add_library(verySL::vsl_prediction_c ALIAS vsl_prediction_c)
target_link_libraries(vsl_prediction_c PUBLIC vsl_live_c PRIVATE vsl_prediction)
target_include_directories(vsl_prediction_c
    PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
           $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
    PRIVATE ../live_c/src)

if(VSL_BUILD_TESTS)
    add_executable(test_prediction_c ../../tests/c/test_prediction_c.c)
    set_target_properties(test_prediction_c PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED YES C_EXTENSIONS NO LINKER_LANGUAGE CXX)
    target_link_libraries(test_prediction_c PRIVATE verySL::vsl_prediction_c verySL::vsl_c)
    if(TARGET verySL::vsl_storage_c)
        target_link_libraries(test_prediction_c PRIVATE verySL::vsl_storage_c)
        target_compile_definitions(test_prediction_c PRIVATE VSL_TEST_STORAGE_PREDICTIONS=1)
    endif()
    add_test(NAME vsl_prediction_c COMMAND test_prediction_c)
endif()

if(VSL_INSTALL)
    install(TARGETS vsl_prediction_c EXPORT verySLTargets ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
    install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
endif()
