cmake_minimum_required(VERSION 3.20)
project(vsl_host_c_abi_demo LANGUAGES C)

find_package(verySL REQUIRED)

add_executable(vsl_host_c_abi_demo main.c)
target_link_libraries(vsl_host_c_abi_demo PRIVATE verySL::vsl_c_shared)
