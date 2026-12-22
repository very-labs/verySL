add_library(vsl_window_cache STATIC src/cache.cpp)
add_library(verySL::vsl_window_cache ALIAS vsl_window_cache)
target_compile_features(vsl_window_cache PUBLIC cxx_std_20)
target_include_directories(vsl_window_cache PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_include_directories(vsl_window_cache PRIVATE ../model/include)
target_link_libraries(vsl_window_cache PUBLIC vsl_window vsl_blob PRIVATE vsl_xxh3 SQLite3::SQLite3)

if(VSL_BUILD_TESTS)
    add_executable(test_window_cache ../../tests/cpp/test_window_cache.cpp)
    target_link_libraries(test_window_cache PRIVATE vsl_window_cache SQLite3::SQLite3)
    add_test(NAME vsl_window_cache COMMAND test_window_cache)
endif()

if(VSL_INSTALL)
    install(TARGETS vsl_window_cache EXPORT verySLTargets ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
    install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
endif()
