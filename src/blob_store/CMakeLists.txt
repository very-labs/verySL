add_library(vsl_blob_store STATIC src/store.cpp src/file.cpp src/immutable.cpp)
add_library(verySL::vsl_blob_store ALIAS vsl_blob_store)
target_compile_features(vsl_blob_store PUBLIC cxx_std_20)
target_include_directories(vsl_blob_store PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(vsl_blob_store PUBLIC vsl_blob PRIVATE vsl_runtime)

if(VSL_BUILD_TESTS)
    add_executable(test_blob_store ../../tests/cpp/test_blob_store.cpp)
    target_link_libraries(test_blob_store PRIVATE vsl_blob_store)
    add_test(NAME vsl_blob_store COMMAND test_blob_store)
endif()

if(VSL_INSTALL)
    install(TARGETS vsl_blob_store EXPORT verySLTargets ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
    install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
endif()
