add_library(vsl_ext_ue_asset STATIC
    src/write/atomic_write.cpp
    src/write/apply_plan.cpp
    src/write/baseline.cpp
    src/write/offline_apply.cpp
    src/write/offline_graph.cpp
    src/write/offline_material.cpp
    src/write/offline_native.cpp
    src/write/offline_objects.cpp
    src/write/offline_property.cpp
    src/write/asset_edit.cpp
    src/write/layout_edit.cpp
    src/write/package_edit.cpp
    src/package/custom_versions.cpp
    src/write/dirty_manifest.cpp
    src/package/payload_index.cpp
    src/package/package.cpp
    src/package/reference_import.cpp
    src/package/local_export.cpp
    src/package/animation_notify.cpp
    src/package/niagara_emitter.cpp
    src/package/mvvm_conversion.cpp
    src/package/empty_reference.cpp
    src/package/preview_arrow.cpp
    src/package/destruction_body.cpp
    src/package/texture_node.cpp
    src/package/asset_view.cpp
    src/package/asset_domains.cpp
    src/package/asset_imports.cpp
    src/package/asset_inheritance.cpp
    src/package/asset_links.cpp
    src/package/asset_motion.cpp
    src/package/asset_rows.cpp
    src/package/asset_values.cpp
    src/graph/asset_index.cpp
    src/graph/asset_kind.cpp
    src/package/extract_versions.cpp
    src/codec/codec_runtime.cpp
    src/codec/native_tail.cpp
    src/codec/world_codec.cpp
    src/codec/effect_codec.cpp
    src/codec/texture_graph_codec.cpp
    src/codec/texture_codec.cpp
    src/codec/function_codec.cpp
    src/codec/actor_codec.cpp
    src/codec/table_codec.cpp
    src/codec/generated_class_codec.cpp
    src/codec/import_codec.cpp
    src/codec/landscape_codec.cpp
    src/codec/material_codec.cpp
    src/codec/mesh_codec.cpp
    src/codec/pcg_data_codec.cpp
    src/codec/physics_codec.cpp
    src/codec/sound_codec.cpp
    src/package/data_block.cpp
    src/package/special_export.cpp
    src/bootstrap/export_text.cpp
    src/package/tagged_props.cpp
    src/package/field_codec.cpp
    src/package/instanced_struct.cpp
    src/package/instance_edit.cpp
    src/package/material_input.cpp
    src/package/material_connections.cpp
    src/package/movie_channel.cpp
    src/package/movie_event.cpp
    src/package/pcg_selector.cpp
    src/codec/ue_extension.cpp
    src/bootstrap/bootstrap_registry.cpp
    src/bootstrap/bootstrap_files.cpp
    src/package/native_layout.cpp
    src/graph/graph_pin_codec.cpp
    src/graph/blueprint_graph.cpp
    src/graph/blueprint_analysis.cpp
    src/graph/graph_node_registry.cpp
    src/graph/event_graph.cpp
    src/graph/domain_views.cpp
)
target_include_directories(vsl_ext_ue_asset PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)
target_include_directories(vsl_ext_ue_asset PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/../Source/VerySLEditor/Private"
)
target_link_libraries(vsl_ext_ue_asset PUBLIC
    vsl_host vsl_rules vsl_sema vsl_profile vsl_text vsl_wire vsl_model vsl_json
)

add_subdirectory(../../../third_party/blake3 blake3)
target_link_libraries(vsl_ext_ue_asset PRIVATE vsl_blake3)

add_subdirectory(../tools tools)

if(VSL_BUILD_TESTS)
add_executable(test_offline_corpus EXCLUDE_FROM_ALL tests/test_offline_corpus.cpp)
target_link_libraries(test_offline_corpus PRIVATE vsl_ext_ue_asset)
target_compile_definitions(test_offline_corpus PRIVATE VSL_UE_EXT_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
find_package(Python3 QUIET COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
    add_test(NAME vsl_ext_ue_asset_offline_evidence COMMAND Python3::Interpreter -B "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_offline_evidence.py")
endif()
add_executable(test_ue_asset tests/test_ue_asset.cpp)
target_link_libraries(test_ue_asset PRIVATE vsl_ext_ue_asset vsl_lsp)
target_compile_definitions(test_ue_asset PRIVATE
    VSL_UE_EXT_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
)
add_test(NAME vsl_ext_ue_asset_track_a COMMAND test_ue_asset)
foreach(component IN ITEMS data_block asset_index asset_kind asset_view asset_imports asset_links asset_motion asset_rows asset_values
        bootstrap_registry native_layout graph_pin blueprint_graph
        blueprint_analysis graph_node_registry event_graph native_tail codec_runtime special_export field_codec table_codec domain_views
        world_codec animation_codec effect_codec texture_graph_codec
        texture_codec function_codec actor_codec material_input movie_channel pcg_selector dirty_manifest
        generated_class_codec import_codec landscape_codec material_codec mesh_codec physics_codec sound_codec
        instanced_struct layout_edit pcg_data_codec offline_imports offline_apply verified_bulk)
    add_executable(test_${component} tests/test_${component}.cpp)
    target_link_libraries(test_${component} PRIVATE vsl_ext_ue_asset)
    target_compile_definitions(test_${component} PRIVATE VSL_UE_EXT_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    set(args)
    if(component STREQUAL "graph_node_registry" OR component STREQUAL "event_graph")
        list(APPEND args "${CMAKE_CURRENT_SOURCE_DIR}/profiles/built-in/nodes/blueprint")
    endif()
    add_test(NAME vsl_ext_ue_asset_${component} COMMAND test_${component} ${args})
endforeach()
endif()
