add_library(vsl_ext_ue_asset STATIC
    src/write/atomic_write.cpp
    src/package/custom_versions.cpp
    src/write/dirty_manifest.cpp
    src/package/payload_index.cpp
    src/package/package.cpp
    src/graph/asset_index.cpp
    src/package/extract_versions.cpp
    src/codec/codec_runtime.cpp
    src/package/data_block.cpp
    src/bootstrap/export_text.cpp
    src/package/tagged_props.cpp
    src/codec/ue_extension.cpp
    src/bootstrap/bootstrap_registry.cpp
    src/bootstrap/bootstrap_files.cpp
    src/package/native_layout.cpp
    src/graph/graph_pin_codec.cpp
    src/graph/blueprint_graph.cpp
    src/graph/blueprint_analysis.cpp
    src/graph/graph_node_registry.cpp
    src/graph/event_graph.cpp
)
target_include_directories(vsl_ext_ue_asset PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)
target_include_directories(vsl_ext_ue_asset PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
)
target_link_libraries(vsl_ext_ue_asset PUBLIC
    vsl_host vsl_rules vsl_sema vsl_profile vsl_text vsl_wire vsl_model vsl_json
)

add_subdirectory(../../../third_party/blake3 blake3)
target_link_libraries(vsl_ext_ue_asset PRIVATE vsl_blake3)

add_subdirectory(../tools tools)

if(VSL_BUILD_TESTS)
add_executable(test_ue_asset tests/test_ue_asset.cpp)
target_link_libraries(test_ue_asset PRIVATE vsl_ext_ue_asset vsl_lsp)
target_compile_definitions(test_ue_asset PRIVATE
    VSL_UE_EXT_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
)
add_test(NAME vsl_ext_ue_asset_track_a COMMAND test_ue_asset)
foreach(component IN ITEMS data_block asset_index bootstrap_registry native_layout graph_pin blueprint_graph blueprint_analysis graph_node_registry event_graph)
    add_executable(test_${component} tests/test_${component}.cpp)
    target_link_libraries(test_${component} PRIVATE vsl_ext_ue_asset)
    set(args)
    if(component STREQUAL "graph_node_registry" OR component STREQUAL "event_graph")
        list(APPEND args "${CMAKE_CURRENT_SOURCE_DIR}/profiles/built-in/nodes/blueprint")
    endif()
    add_test(NAME vsl_ext_ue_asset_${component} COMMAND test_${component} ${args})
endforeach()
endif()
