cmake_minimum_required(VERSION 3.20)
project(vsl_c_consumer LANGUAGES C CXX)

find_package(verySL REQUIRED)

# 1. Static C ABI consumer
add_executable(vsl_c_consumer main.c)
target_link_libraries(vsl_c_consumer PRIVATE verySL::vsl_c)
set_target_properties(vsl_c_consumer PROPERTIES LINKER_LANGUAGE CXX)

# 2. Shared C ABI consumer (pure C link against libvsl_c_shared)
add_executable(vsl_c_consumer_shared main.c)
target_link_libraries(vsl_c_consumer_shared PRIVATE verySL::vsl_c_shared)
set_target_properties(vsl_c_consumer_shared PROPERTIES
    BUILD_RPATH "$<TARGET_FILE_DIR:verySL::vsl_c_shared>;${CMAKE_BUILD_RPATH}"
)

# 3. Full Host C ABI integration demo (Profile + C Backend + Traversal + VSLD Patch)
add_executable(vsl_host_c_abi_demo ../../examples/host_c_abi_demo/main.c)
target_link_libraries(vsl_host_c_abi_demo PRIVATE verySL::vsl_c_shared)
set_target_properties(vsl_host_c_abi_demo PROPERTIES
    BUILD_RPATH "$<TARGET_FILE_DIR:verySL::vsl_c_shared>;${CMAKE_BUILD_RPATH}"
)
