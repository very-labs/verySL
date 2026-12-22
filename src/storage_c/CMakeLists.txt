add_library(vsl_storage_c STATIC src/vsl_storage_c.cpp)
add_library(verySL::vsl_storage_c ALIAS vsl_storage_c)
target_include_directories(vsl_storage_c
    PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
           $<INSTALL_INTERFACE:include>
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../live_c/src)
target_link_libraries(vsl_storage_c PUBLIC vsl_live_c PRIVATE vsl_storage)

if(VSL_BUILD_TESTS)
    add_executable(test_storage_c ../../tests/c/test_storage_c.c)
    set_target_properties(test_storage_c PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED YES C_EXTENSIONS NO)
    target_link_libraries(test_storage_c PRIVATE verySL::vsl_storage_c verySL::vsl_c)
    add_test(NAME vsl_storage_c COMMAND test_storage_c)
endif()

if(VSL_INSTALL)
    include(GNUInstallDirs)
    install(TARGETS vsl_storage_c EXPORT verySLTargets ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
    install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
endif()
