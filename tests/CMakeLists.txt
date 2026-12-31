# Copyright (c) 2026 Samuel Martin

# SPDX-License-Identifier: MIT

project(AssetTests)

# Several suites use assert() both to invoke operations and to check
# their results. Keep those checks active in Release CI as well.
if(MSVC)
    add_compile_options(/UNDEBUG)
else()
    add_compile_options(-UNDEBUG)
endif()

find_package(Threads REQUIRED)
add_executable(GameContractTests test_game_contract.cpp ../samples/04_project_game/game/Game.cpp)
target_link_libraries(GameContractTests PRIVATE sample_game_contract)
add_test(NAME game_contract_tests COMMAND GameContractTests)
if(TOURMALINE_HOT_RELOAD)
    add_executable(GameModuleTests test_game_module.cpp)
    target_link_libraries(GameModuleTests PRIVATE tourmaline_game_reload ${CMAKE_DL_LIBS})
    set_target_properties(GameModuleTests PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
    set(_fixtures)
    foreach(_i RANGE 0 10)
        add_library(GameFixture${_i} MODULE game_module_fixture.c)
        target_include_directories(GameFixture${_i} PRIVATE ../app/src)
        target_compile_definitions(GameFixture${_i} PRIVATE GAME_FIXTURE=${_i})
        add_dependencies(GameModuleTests GameFixture${_i})
        list(APPEND _fixtures "$<TARGET_FILE:GameFixture${_i}>")
    endforeach()
    add_test(NAME game_module_tests COMMAND GameModuleTests ${_fixtures})
    add_test(NAME game_publication_tests COMMAND "${CMAKE_COMMAND}"
        "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}"
        "-DFIXTURE=$<TARGET_FILE:GameFixture0>"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/game_publication.cmake")
endif()

add_executable(EditorPoseJournalTests test_editor_pose_journal.cpp)
target_compile_features(EditorPoseJournalTests PRIVATE cxx_std_20)
target_include_directories(EditorPoseJournalTests PRIVATE ../editor/src)
add_test(NAME editor_pose_journal COMMAND EditorPoseJournalTests)

add_executable(EditorTcpTests test_editor_tcp.cpp
    ../editor/src/editor_tcp.cpp ../editor/src/editor_tcp_protocol.cpp)
target_compile_features(EditorTcpTests PRIVATE cxx_std_20)
target_include_directories(EditorTcpTests PRIVATE ../editor/src ../engine/include)
target_link_libraries(EditorTcpTests PRIVATE Threads::Threads)
if(WIN32)
    target_link_libraries(EditorTcpTests PRIVATE ws2_32)
endif()
add_test(NAME editor_tcp_tests COMMAND EditorTcpTests)

add_executable(WorldNotesTests test_world_notes.cpp ../editor/src/editor_tcp_protocol.cpp)
target_compile_features(WorldNotesTests PRIVATE cxx_std_20)
target_include_directories(WorldNotesTests PRIVATE ../editor/src ../tools/pak_cooker
    ../engine/include ../external/glm)
target_link_libraries(WorldNotesTests PRIVATE imgui_core Threads::Threads)
add_test(NAME world_notes_tests COMMAND WorldNotesTests)

add_executable(SettingsRegistryTests test_settings_registry.cpp)
target_compile_features(SettingsRegistryTests PRIVATE cxx_std_20)
target_include_directories(SettingsRegistryTests PRIVATE "${TOURMALINE_SOURCE_DIR}/engine/include")
add_test(NAME settings_registry_tests COMMAND SettingsRegistryTests
    "${TOURMALINE_SOURCE_DIR}/config/settings.ini")

# The same tests can also build standalone from tests/simd.
add_executable(SimdTests simd/test_simd.cpp simd/test_shader_masks.cpp simd/test_shared_rules.cpp simd/test_algorithms.cpp
    simd/test_algorithm_profile.cpp)
target_link_libraries(SimdTests PRIVATE engine)
target_include_directories(SimdTests PRIVATE "${TOURMALINE_SOURCE_DIR}/engine/src/Utils/simd")
add_test(NAME simd_tests COMMAND SimdTests)

# GPU-free count/data enumeration regressions.
add_executable(VulkanLoaderEnumerationTests test_vulkan_loader_enumeration.cpp)
target_include_directories(VulkanLoaderEnumerationTests PRIVATE
    ${CMAKE_SOURCE_DIR}/engine/src/Vulkan/detail)
target_link_libraries(VulkanLoaderEnumerationTests PRIVATE volk)
add_test(NAME vulkan_loader_enumeration_tests COMMAND VulkanLoaderEnumerationTests)

# Exercise device ownership and failed probes without initializing Vulkan.
add_executable(VulkanDeviceStateTests test_vulkan_device_state.cpp)
target_include_directories(VulkanDeviceStateTests PRIVATE
    ${CMAKE_SOURCE_DIR}/engine/src/Vulkan/detail)
target_link_libraries(VulkanDeviceStateTests PRIVATE engine)
add_test(NAME vulkan_device_state_tests COMMAND VulkanDeviceStateTests)

# Engine-only Catmull-Rom spline asset and runtime sampler.
add_executable(SplineTests test_spline.cpp)
target_include_directories(SplineTests PRIVATE
    ${CMAKE_SOURCE_DIR}/engine/include
    ${CMAKE_SOURCE_DIR}/external/glm)
add_test(NAME spline_tests COMMAND SplineTests)


# GPUScene pipeline registry and variable-size per-pipeline pak registration (CPU only).
add_executable(GpuScenePipelineRegistryTests test_gpu_scene_pipeline_registry.cpp)
target_include_directories(GpuScenePipelineRegistryTests PRIVATE
    ${CMAKE_SOURCE_DIR}/engine/include)
set_target_properties(GpuScenePipelineRegistryTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME gpu_scene_pipeline_registry_tests COMMAND GpuScenePipelineRegistryTests)


# Pak-time draw precount and per-flight linear PSO bin packing (CPU-only).
add_executable(PakLinearPsoBinsTests test_pak_linear_pso_bins.cpp)
target_include_directories(PakLinearPsoBinsTests PRIVATE
    ${CMAKE_SOURCE_DIR}/engine/include
    ${CMAKE_SOURCE_DIR}/external/glm)
set_target_properties(PakLinearPsoBinsTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME pak_linear_pso_bins_tests COMMAND PakLinearPsoBinsTests)


# Cooked terrain + placed-object maximum-height hierarchy (GPU-free).
add_executable(TerrainOcclusionTests test_terrain_occlusion.cpp)
target_include_directories(TerrainOcclusionTests PRIVATE
    ${CMAKE_SOURCE_DIR}/engine/include
    ${CMAKE_SOURCE_DIR}/external/glm)
set_target_properties(TerrainOcclusionTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME terrain_occlusion_tests COMMAND TerrainOcclusionTests)

# Header-only brush sampling core: no renderer/device needed.
add_executable(BrushPrimitivesTests test_brush_primitives.cpp)
target_include_directories(BrushPrimitivesTests PRIVATE
    ${CMAKE_SOURCE_DIR}/engine/include
    ${CMAKE_SOURCE_DIR}/external/glm)
add_test(NAME brush_primitives_tests COMMAND BrushPrimitivesTests)

# CPU-only day/night solar model smoke test (the editor preview core).
add_executable(EditorDayNightTests test_editor_day_night.cpp)
set_target_properties(EditorDayNightTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME editor_day_night_tests COMMAND EditorDayNightTests)


# CPU-only regression for inspector numeric inputs and singular TRS reads.
add_executable(EditorNumericTests test_editor_numeric.cpp)
target_include_directories(EditorNumericTests PRIVATE
    ${CMAKE_SOURCE_DIR}/editor/src
    ${CMAKE_SOURCE_DIR}/external/glm
)
set_target_properties(EditorNumericTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME editor_numeric_tests COMMAND EditorNumericTests)

# CPU-only, graphics-free immediate-mode debug primitive regression.
add_executable(DebugDrawTests test_debug_draw.cpp)
target_include_directories(DebugDrawTests PRIVATE
    ${CMAKE_SOURCE_DIR}/engine/include
    ${CMAKE_SOURCE_DIR}/external/glm
)
set_target_properties(DebugDrawTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME debug_draw_tests COMMAND DebugDrawTests)

# Headless authored-node plug registry, typed value adapters and
# acyclic source->destination connection evaluation.
add_executable(NodePlugsTests test_node_plugs.cpp)
target_link_libraries(NodePlugsTests PRIVATE engine)
set_target_properties(NodePlugsTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME node_plugs_tests COMMAND NodePlugsTests)

# Planar reflection camera math (CPU only; no Vulkan device required).
add_executable(PlanarReflectionTests test_planar_reflection.cpp)
target_link_libraries(PlanarReflectionTests PRIVATE engine)
set_target_properties(PlanarReflectionTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME planar_reflection_tests COMMAND PlanarReflectionTests)


add_executable(ImpostorTests test_impostor.cpp)
target_link_libraries(ImpostorTests PRIVATE engine)
set_target_properties(ImpostorTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME impostor_tests COMMAND ImpostorTests)


add_executable(ImpostorAssetTests test_impostor_asset.cpp)
target_link_libraries(ImpostorAssetTests PRIVATE engine source_import)
set_target_properties(ImpostorAssetTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME impostor_asset_tests COMMAND ImpostorAssetTests)


add_executable(EditorGameSessionTests test_editor_game_session.cpp
    ${CMAKE_SOURCE_DIR}/editor/src/editor_play_v1.cpp)
target_include_directories(EditorGameSessionTests PRIVATE ${CMAKE_SOURCE_DIR}/editor/src)
target_link_libraries(EditorGameSessionTests PRIVATE tourmaline::editor_entry)
set_target_properties(EditorGameSessionTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME editor_game_session_tests COMMAND EditorGameSessionTests)

# Two independent game implementations, one C11 and one C++20. No engine link.
add_executable(EditorPlayAbiTests test_play_abi.cpp play_v1/game.c play_v1/game.cpp)
target_link_libraries(EditorPlayAbiTests PRIVATE tourmaline::editor_entry)
set_target_properties(EditorPlayAbiTests PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED YES)
add_test(NAME editor_play_abi_tests COMMAND EditorPlayAbiTests)

# The public C runtime header really compiles as C11 and links to
# Tourmaline's existing C++ project session / catalog gate.
add_executable(RuntimeCTests test_runtime_c.c)
set_target_properties(RuntimeCTests PROPERTIES
    LINKER_LANGUAGE CXX
    C_STANDARD 11
    C_STANDARD_REQUIRED YES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
target_link_libraries(RuntimeCTests PRIVATE tourmaline_apphost)
add_test(NAME runtime_c_tests COMMAND RuntimeCTests)

# Headless editor bake progress parser and live-file tee regression.
add_executable(EditorBakeFeedbackTests test_editor_bake_feedback.cpp)
set_target_properties(EditorBakeFeedbackTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)
add_test(NAME editor_bake_feedback_tests COMMAND EditorBakeFeedbackTests)

add_executable(AssetTests test_assets.cpp)

target_link_libraries(AssetTests
    PRIVATE
        tourmaline_manifest
        engine
)

set_target_properties(AssetTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME asset_tests COMMAND AssetTests)

# The compile-time asset-query engine (Engine/Asset/asset_query.h -
# MatchAssets' regex core over a synthetic generated-catalog shape;
# compile-time pins via static_assert + the runtime pattern matrix).
add_executable(AssetQueryTests test_asset_query.cpp)

target_include_directories(AssetQueryTests
    PRIVATE
        ${CMAKE_SOURCE_DIR}/engine/include
)

set_target_properties(AssetQueryTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME asset_query_tests COMMAND AssetQueryTests)

# The content registry (Engine/Asset/content_registry.h — the
# consolidated content architecture): the CONVERGENCE CONTRACT (the
# id form + the path form resolve the same effective provider),
# override precedence + toggling, both byte lanes (pager + adopted
# backend), the corrupt-owner diagnostics and the kind gates.
# No GPU, no window: hand-built paks + a hand-written .tapp.
add_executable(ContentRegistryTests test_content_registry.cpp)

target_link_libraries(ContentRegistryTests
    PRIVATE
        engine
)

set_target_properties(ContentRegistryTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME content_registry_tests COMMAND ContentRegistryTests)

# .tourAnim loader/sampler + the Cluster pose driver (headless).
add_executable(TourAnimTests test_touranim.cpp)

target_link_libraries(TourAnimTests
    PRIVATE
        engine
)

set_target_properties(TourAnimTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME touranim_tests COMMAND TourAnimTests)

# Real graph hit testing without a display, renderer or loaded scene.
add_executable(EditorAnimationTests
    test_editor_animation.cpp
    ../editor/src/editor_animation.cpp
    ../editor/src/editor_motion_graph.cpp
    ../editor/src/editor_state_machine.cpp
)
target_include_directories(EditorAnimationTests PRIVATE ../editor/src)
target_link_libraries(EditorAnimationTests PRIVATE engine artifact_cache)
set_target_properties(EditorAnimationTests PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME editor_animation_tests COMMAND EditorAnimationTests)

add_executable(EditorParticleTests
    test_editor_particles.cpp
    ../editor/src/editor_particle_lab.cpp
    ../editor/src/editor_particle_asset.cpp)
target_include_directories(EditorParticleTests PRIVATE ../editor/src)
target_link_libraries(EditorParticleTests PRIVATE engine)
set_target_properties(EditorParticleTests PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME editor_particle_tests COMMAND EditorParticleTests)

# Routing policy is testable without an audio device, engine or GPU.
add_executable(AudioEventTests test_audio_events.cpp ../engine/src/Asset/audiograph.cpp)
target_include_directories(AudioEventTests PRIVATE ../app/src ../engine/include)
target_compile_features(AudioEventTests PRIVATE cxx_std_20)
add_test(NAME audio_event_tests COMMAND AudioEventTests)

# The .audiograph authored-format parser + the miniaudio instance
# engine (deviceless, deterministic offline rendering — no device, no
# thread, no wall clock).
add_executable(AudioGraphTests test_audiograph.cpp)
target_include_directories(AudioGraphTests PRIVATE ../app/src)

target_link_libraries(AudioGraphTests
    PRIVATE
        engine
)

# The world-bus raw-isolation diagnostics include miniaudio directly
# (the same configuration wrapper the engine TUs use).
target_include_directories(AudioGraphTests
    PRIVATE
        ${CMAKE_SOURCE_DIR}/engine/src/Audio
        ${CMAKE_SOURCE_DIR}/external/miniaudio
)

set_target_properties(AudioGraphTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME audiograph_tests COMMAND AudioGraphTests)

# Knight walk-clip end-to-end on the REAL derived assets (guarded: SKIPs
# when F:/content/demo/knight_only is absent): .geometry rebuild + clip
# attach + the follow diagnostic (the hip chain must ride the pelvis).
add_executable(KnightAnimTests test_knight_anim.cpp)

target_link_libraries(KnightAnimTests
    PRIVATE
        engine
        source_import
)

set_target_properties(KnightAnimTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME knight_anim_tests COMMAND KnightAnimTests)
# The content under F:/content/demo/knight_only lives on the author's
# scratch disk (derived from the knight glTF, too large to carry in
# git) — the test exits 77 WITHOUT it so ctest reports "Skipped", never
# a green pass. A green run on CI means the content WAS present.
set_tests_properties(knight_anim_tests PROPERTIES SKIP_RETURN_CODE 77)

# Placement editor model (engine-only TU: no ImGui, no EditorApp).
add_executable(PlacementEditorTests test_placement_editor.cpp
    ../editor/src/editor_dg.cpp
    ../editor/src/editor_placement.cpp
    ../editor/src/editor_placement_dg.cpp
)

target_include_directories(PlacementEditorTests
    PRIVATE
        ${CMAKE_SOURCE_DIR}/editor/src
)

target_link_libraries(PlacementEditorTests
    PRIVATE
        engine
)

set_target_properties(PlacementEditorTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME placement_editor_tests COMMAND PlacementEditorTests)

# Maya-style DG core + the placement schemas on top of it (editor-only
# TUs: schema registry, plug semantics, dirty propagation, named-attr
# serialization).
add_executable(DgTests test_dg.cpp
    ../editor/src/editor_dg.cpp
    ../editor/src/editor_placement.cpp
    ../editor/src/editor_placement_dg.cpp
)

target_include_directories(DgTests
    PRIVATE
        ${CMAKE_SOURCE_DIR}/editor/src
)

target_link_libraries(DgTests
    PRIVATE
        engine
)

set_target_properties(DgTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME dg_tests COMMAND DgTests)

add_executable(ShaderBindingTests test_shader_bindings.cpp)
target_link_libraries(ShaderBindingTests PRIVATE engine)
add_test(NAME shader_binding_policy COMMAND ShaderBindingTests)
if(TARGET EngineScene_shaders)
    add_dependencies(ShaderBindingTests EngineScene_shaders)
    add_test(NAME engine_shader_bindings COMMAND ShaderBindingTests
        --list "${CMAKE_BINARY_DIR}/engine-shaders.list")
endif()

add_executable(SpirvReflectionTests test_spirv_reflection.cpp)

target_link_libraries(SpirvReflectionTests
    PRIVATE
        engine
)

set_target_properties(SpirvReflectionTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME spirv_reflection_tests COMMAND SpirvReflectionTests)

add_executable(ExposureTests test_exposure.cpp)

target_link_libraries(ExposureTests
    PRIVATE
        engine
)

set_target_properties(ExposureTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME exposure_tests COMMAND ExposureTests)

add_executable(LightTests test_light.cpp)

target_link_libraries(LightTests
    PRIVATE
        engine
)

set_target_properties(LightTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME light_tests COMMAND LightTests)

# CPU-only light-linking channel overlap contract (no Vulkan context).
add_executable(LightLayersTests test_light_layers.cpp)
target_include_directories(LightLayersTests PRIVATE ${CMAKE_SOURCE_DIR}/engine/include)
set_target_properties(LightLayersTests PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME light_layers_tests COMMAND LightLayersTests)

add_executable(CameraTests test_camera.cpp)

target_link_libraries(CameraTests
    PRIVATE
        engine
)

set_target_properties(CameraTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME camera_tests COMMAND CameraTests)

add_executable(CameraSequenceTests test_camera_sequence.cpp)
target_compile_features(CameraSequenceTests PRIVATE cxx_std_20)
target_include_directories(CameraSequenceTests PRIVATE ../engine/include ../external/glm)
add_test(NAME camera_sequence_tests COMMAND CameraSequenceTests)

add_executable(SmaaJitterTests test_smaajitter.cpp)

target_link_libraries(SmaaJitterTests
    PRIVATE
        engine
)

set_target_properties(SmaaJitterTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME smaajitter_tests COMMAND SmaaJitterTests)

add_executable(SsrTaaTests test_ssrtaa.cpp)

target_link_libraries(SsrTaaTests
    PRIVATE
        engine
)

set_target_properties(SsrTaaTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME ssrtaa_tests COMMAND SsrTaaTests)

add_executable(GiTests test_gi.cpp)

target_link_libraries(GiTests
    PRIVATE
        engine
)

set_target_properties(GiTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME gi_tests COMMAND GiTests)

add_executable(CookAtlasCheck check_cook_atlas.cpp)
target_link_libraries(CookAtlasCheck PRIVATE CookLib engine source_import)
set_target_properties(CookAtlasCheck PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
tourmaline_stage_sdl3(CookAtlasCheck)
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
    add_test(NAME project_review_cli COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/test_project_review.py" "$<TARGET_FILE:Project>" "$<TARGET_FILE:Import>"
        "$<TARGET_FILE:Cook>" "$<TARGET_FILE:Pak>")
    add_test(NAME import_shape_cli COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/test_import_shape.py" "$<TARGET_FILE:Import>")
    add_test(NAME seam_baker_cli COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/test_seam_baker.py" "$<TARGET_FILE:SeamBaker>" "$<TARGET_FILE:Import>")
    add_test(NAME terrain_resample_cli COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/test_terrain_resample.py" "$<TARGET_FILE:TerrainResample>")
    add_test(NAME gi_layout_cli COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/test_gi_layout_cli.py" "$<TARGET_FILE:Import>" "$<TARGET_FILE:GiBaker>")
    if(TARGET ClipCues)
        add_test(NAME clip_cues_cli COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/test_clip_cues_cli.py" "$<TARGET_FILE:ClipCues>")
    endif()
    add_test(NAME cook_lighting_cli COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/test_cook_lighting.py"
        "$<TARGET_FILE:Import>" "$<TARGET_FILE:Cook>" "$<TARGET_FILE:CookAtlasCheck>")
    set_tests_properties(cook_lighting_cli PROPERTIES SKIP_RETURN_CODE 77)
endif()

add_executable(ReferenceSceneTests test_reference_scene.cpp)
target_link_libraries(ReferenceSceneTests PRIVATE engine)
set_target_properties(ReferenceSceneTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME reference_scene_tests COMMAND ReferenceSceneTests)

add_executable(TextureTilesetTests test_texture_tileset.cpp)
target_link_libraries(TextureTilesetTests PRIVATE engine KTX::ktx)
set_target_properties(TextureTilesetTests PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME texture_tileset_tests COMMAND TextureTilesetTests)

add_executable(StreamingTests test_streaming.cpp)

target_link_libraries(StreamingTests
    PRIVATE
        engine
        KTX::ktx
)

set_target_properties(StreamingTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME streaming_tests COMMAND StreamingTests)

add_executable(ProfilerTests test_profile.cpp)

target_link_libraries(ProfilerTests
    PRIVATE
        engine
)

set_target_properties(ProfilerTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME profile_tests COMMAND ProfilerTests)

add_executable(BakeAssetTests test_bake_assets.cpp)

target_link_libraries(BakeAssetTests
    PRIVATE
        engine
)

set_target_properties(BakeAssetTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME bake_asset_tests COMMAND BakeAssetTests)

# Directional cascade bias calibration (CPU-only; no Vulkan required).
add_executable(CascadeShadowBiasTests test_cascade_shadow_bias.cpp)
target_link_libraries(CascadeShadowBiasTests PRIVATE engine)
set_target_properties(CascadeShadowBiasTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME cascade_shadow_bias_tests COMMAND CascadeShadowBiasTests)

# CSM indirect work batch scheduling (no device or assets).
add_executable(ShadowWorkBatchTests test_shadow_work_batches.cpp)
target_include_directories(ShadowWorkBatchTests PRIVATE ${CMAKE_SOURCE_DIR}/engine/include)
add_test(NAME shadow_work_batch_tests COMMAND ShadowWorkBatchTests)

add_executable(DeferredShadowTests test_deferredshadow.cpp)
if(MSVC)
    # VS 2022's stable_sort temporary buffer must respect alignas(16) on
    # ForwardPlusLight in the reference implementation.
    target_compile_definitions(DeferredShadowTests PRIVATE _ENABLE_EXTENDED_ALIGNED_STORAGE)
endif()

target_link_libraries(DeferredShadowTests
    PRIVATE
        engine
)

set_target_properties(DeferredShadowTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME deferredshadow_tests COMMAND DeferredShadowTests)

# Forward+ hierarchical culling (FFXVI tiled/zBin phase-1 artifacts on the
# DEFAULT forward+ path): the no-missing-contributor contract — the zBin
# windows are conservative supersets of the cull's exact depth cuts, and no
# light that reaches any point a shaded surface / march sample can occupy
# may lack its coarse-mask bit (the paper's invariant: no missing lights,
# false positives acceptable). Pure CPU.
add_executable(ForwardPlusMaskTests test_forwardplus_masks.cpp)

target_link_libraries(ForwardPlusMaskTests
    PRIVATE
        engine
)

set_target_properties(ForwardPlusMaskTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME forwardplus_mask_tests COMMAND ForwardPlusMaskTests)

add_executable(CubemapTests test_cubemap.cpp)

target_link_libraries(CubemapTests
    PRIVATE
        engine
)

set_target_properties(CubemapTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME cubemap_tests COMMAND CubemapTests)

add_executable(ParticlesTests test_particles.cpp)

target_link_libraries(ParticlesTests
    PRIVATE
        engine
)

set_target_properties(ParticlesTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME particles_tests COMMAND ParticlesTests)

add_executable(ParticleMotionTests test_particle_motion.cpp)
target_link_libraries(ParticleMotionTests PRIVATE engine)
set_target_properties(ParticleMotionTests PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME particle_motion_tests COMMAND ParticleMotionTests)

add_executable(MotionBlurTests test_motionblur.cpp)

target_link_libraries(MotionBlurTests
    PRIVATE
        engine
)

set_target_properties(MotionBlurTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME motionblur_tests COMMAND MotionBlurTests)

# The multi-format MESH-IMPORT lane (LoadModelFromSourceFile +
# ImportMeshSource): the format gate (.gltf/.glb/.obj), the GLB binary
# load (the old ASCII-only parse failed every .glb), EMBEDDED-texture
# extraction (GLB bufferView images + glTF data: URIs -> sidecar files
# the material/digest/staging machinery addresses like authored ones),
# and the OBJ adapter end-to-end (geometry, MTL map refs, .mtl digest
# dependency, missing-library refusal). CPU-only (offline-mode
# derivations into temp dirs).
add_executable(SourceImportTests test_source_import.cpp)

target_include_directories(SourceImportTests
    PRIVATE
        ${CMAKE_SOURCE_DIR}/external/stb
)

target_link_libraries(SourceImportTests
    PRIVATE
        source_import
        engine
)

set_target_properties(SourceImportTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

# The USD adapter is a separate library; link it here (and in the Import
# tool) so the runtime/cookers never pull OpenUSD. The test's USD fixtures
# are gated on this define.
if(TOURMALINE_WITH_USD)
    target_link_libraries(SourceImportTests PRIVATE usd_import)
    target_compile_definitions(SourceImportTests PRIVATE TOURMALINE_WITH_USD=1)
endif()

add_test(NAME source_import_tests COMMAND SourceImportTests)

project(TourTests)

add_executable(TourTests test_tour.cpp)

target_link_libraries(TourTests
    PRIVATE
        engine
        source_import
)

set_target_properties(TourTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME tour_tests COMMAND TourTests)

if(TARGET EditorGui)
    # Exercise both real entry points in the default Linux and Windows CI
    # builds. Share EditorGui and link only main.cpp twice. No GPU at test time.
    add_library(EditorProofC STATIC play_v1/game.c)
    target_link_libraries(EditorProofC PRIVATE tourmaline::editor_entry)
    set_target_properties(EditorProofC PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED YES)
    add_library(EditorProofCpp STATIC play_v1/linked.cpp)
    target_link_libraries(EditorProofCpp PRIVATE tourmaline::editor_entry engine)
    foreach(host EditorPlayLinkCheck EditorCppLinkCheck)
        add_executable(${host} "${CMAKE_SOURCE_DIR}/editor/src/main.cpp")
        target_link_libraries(${host} PRIVATE EditorGui)
        if(WIN32)
            target_link_libraries(${host} PRIVATE Dbghelp)
        endif()
    endforeach()
    _tourmaline_editor_link(EditorPlayLinkCheck EditorProofC TOURMALINE_EDITOR_PLAY_V1_LINKED)
    _tourmaline_editor_link(EditorCppLinkCheck EditorProofCpp TOURMALINE_EDITOR_GAME_LINKED)
    foreach(first IN ITEMS ON OFF)
        set(fixture "editor_entry_conflict_play_first_${first}")
        add_test(NAME ${fixture} COMMAND "${CMAKE_COMMAND}"
            -S "${CMAKE_CURRENT_SOURCE_DIR}/editor_entry_conflict"
            -B "${CMAKE_CURRENT_BINARY_DIR}/${fixture}" -G "${CMAKE_GENERATOR}"
            "-DCMAKE_MAKE_PROGRAM=${CMAKE_MAKE_PROGRAM}" "-DPLAY_FIRST=${first}")
        set_tests_properties(${fixture} PROPERTIES PASS_REGULAR_EXPRESSION
            "Editor already has a game entry .OFF.")
    endforeach()

    add_executable(EditorPersistenceTests test_editor_persistence.cpp)
    target_link_libraries(EditorPersistenceTests PRIVATE EditorGui)
    set_target_properties(EditorPersistenceTests PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
    tourmaline_stage_sdl3(EditorPersistenceTests)
    add_test(NAME editor_persistence_tests COMMAND EditorPersistenceTests)
    if(TARGET EditorHeadless AND TARGET Project AND TARGET Import AND TARGET Cook)
        find_package(Python3 COMPONENTS Interpreter QUIET)
        if(Python3_Interpreter_FOUND)
            add_test(NAME editor_headless_tests
                COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/test_editor_headless.py"
                    "$<TARGET_FILE:EditorHeadless>" "$<TARGET_FILE:Project>"
                    "$<TARGET_FILE:Import>" "$<TARGET_FILE:Cook>")
        endif()
    endif()
endif()

add_executable(CookieResolveTests test_cookie_resolve.cpp)
target_link_libraries(CookieResolveTests PRIVATE engine)
add_test(NAME cookie_resolve_tests COMMAND CookieResolveTests)

# Fixture light-cookie baking (spot capture and EVSM resolve -> .texture
# asset -> cluster pool -> cookie-uri resolution). Links source_import for the
# shared smvk::assets texture library the bake writes through.
project(LightCookieTests)

add_executable(LightCookieTests test_light_cookie.cpp)

target_link_libraries(LightCookieTests
    PRIVATE
        engine
        source_import
)

set_target_properties(LightCookieTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME light_cookie_tests COMMAND LightCookieTests)

# Asset-browser ops (editor-only TU, ImGui-free: delete planning rules).
project(AssetOpsTests)

add_executable(AssetOpsTests test_asset_ops.cpp
    ../editor/src/editor_asset_ops.cpp
    ../editor/src/editor_asset_dcc.cpp
)

target_include_directories(AssetOpsTests
    PRIVATE
        ${CMAKE_SOURCE_DIR}/editor/src
)

target_link_libraries(AssetOpsTests
    PRIVATE
        engine
        source_import
)

set_target_properties(AssetOpsTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME asset_ops_tests COMMAND AssetOpsTests)

project(CacheTests)

add_executable(CacheTests test_cache.cpp)

target_link_libraries(CacheTests
    PRIVATE
        artifact_cache
        engine
        source_import
)

set_target_properties(CacheTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME cache_tests COMMAND CacheTests)

# Direct World-owned hierarchy instances and Cluster-free asset leases.
add_executable(WorldSceneInstanceTests test_world_scene_instances.cpp)
target_link_libraries(WorldSceneInstanceTests PRIVATE engine)
set_target_properties(WorldSceneInstanceTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME world_scene_instance_tests COMMAND WorldSceneInstanceTests)

# World-wide authored Map hierarchy (independent from local Scene graphs).
add_executable(WorldMapTests test_world_map.cpp)
target_link_libraries(WorldMapTests PRIVATE engine)
set_target_properties(WorldMapTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME world_map_tests COMMAND WorldMapTests)

add_executable(EcotopeBrushTests test_ecotope_brush.cpp
    ../editor/src/editor_ecotope.cpp ../editor/src/editor_ecotope_panel.cpp)
target_include_directories(EcotopeBrushTests PRIVATE ../editor/src ../external/stb)
target_link_libraries(EcotopeBrushTests PRIVATE engine terrain_grid)
set_target_properties(EcotopeBrushTests PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME ecotope_brush_tests COMMAND EcotopeBrushTests)

# Shared runtime/editor world map. ImGui core only, no window or GPU.
add_executable(WorldMapCanvasTests test_world_map_canvas.cpp)
target_link_libraries(WorldMapCanvasTests PRIVATE engine)
set_target_properties(WorldMapCanvasTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME world_map_canvas_tests COMMAND WorldMapCanvasTests)

# Software virtual texture residency and the matching shader consumer.
add_executable(VirtualTextureTests test_virtual_texture.cpp)
target_include_directories(VirtualTextureTests PRIVATE "${CMAKE_SOURCE_DIR}/engine/include")
target_compile_features(VirtualTextureTests PRIVATE cxx_std_20)
add_test(NAME virtual_texture_tests COMMAND VirtualTextureTests)
if(DXC)
    add_test(NAME virtual_texture_shader_tests COMMAND "${DXC}"
        -T cs_6_6 -E main -spirv -fspv-target-env=vulkan1.3
        -I "${CMAKE_SOURCE_DIR}/engine/shaders"
        "${CMAKE_CURRENT_SOURCE_DIR}/shaders/virtual_texture.cs.hlsl"
        -Fo "${CMAKE_CURRENT_BINARY_DIR}/virtual_texture.spv")
endif()

# Level authoring page address contract: standalone, no Vulkan/engine link.
add_executable(LevelPageAddressTests test_level_page_address.cpp)
target_include_directories(LevelPageAddressTests PRIVATE "${CMAKE_SOURCE_DIR}/engine/include")
target_compile_features(LevelPageAddressTests PRIVATE cxx_std_20)
add_test(NAME level_page_address_tests COMMAND LevelPageAddressTests)

if(TARGET world_repository)
    add_executable(WorldRepositoryTests test_world_repository.cpp)
    target_link_libraries(WorldRepositoryTests PRIVATE world_repository SQLiteCpp)
    if(TARGET Editor)
        add_executable(EditorLevelPreviewTests test_editor_level_preview.cpp)
        target_link_libraries(EditorLevelPreviewTests PRIVATE world_repository SQLiteCpp nlohmann_json::nlohmann_json)
        add_test(NAME editor_level_preview_tests COMMAND EditorLevelPreviewTests)
    endif()
    add_test(NAME world_repository_tests COMMAND WorldRepositoryTests)
    add_executable(LevelSnapshotTests test_level_snapshot.cpp)
    target_link_libraries(LevelSnapshotTests PRIVATE level_snapshot SQLiteCpp engine)
    set_target_properties(LevelSnapshotTests PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
    add_test(NAME level_snapshot_tests COMMAND LevelSnapshotTests)
endif()

# Scene tile provider CPU-only residency contract.
add_executable(SceneTileProviderTests test_scene_tile_provider.cpp)
target_link_libraries(SceneTileProviderTests PRIVATE engine)
set_target_properties(SceneTileProviderTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME scene_tile_provider_tests COMMAND SceneTileProviderTests)

# Cluster unload + dynamic-cluster contracts (GPU-less value worlds).
add_executable(WorldEntityTests test_world_entities.cpp)

target_link_libraries(WorldEntityTests
    PRIVATE
        engine
)

set_target_properties(WorldEntityTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME world_entity_tests COMMAND WorldEntityTests)

# Jolt physics smoke test (scene-tables migration Epoch 2): the vendored
# library simulating STANDALONE — links ONLY Jolt, no engine/renderer/
# editor/pak/Scene dependency (the acceptance gate). Stays as the
# permanent headless physics regression when the integration lands.
add_executable(PhysicsJoltTests test_physics_jolt.cpp)

# The directory-wide -UNDEBUG keeps test assertions live. Jolt's headers
# also use NDEBUG to select their ABI, so match the Release library's
# configuration without disabling assertions in the test runner.
target_compile_definitions(PhysicsJoltTests PRIVATE
    $<$<CONFIG:Release,RelWithDebInfo,MinSizeRel>:JPH_NO_DEBUG>)

target_link_libraries(PhysicsJoltTests
    PRIVATE
        Jolt
)

set_target_properties(PhysicsJoltTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME physics_jolt_tests COMMAND PhysicsJoltTests)

# Typed scene-table maintenance contract (scene-tables migration
# Epoch 3): insertion/lookup/replacement/removal/swap-and-pop repair/
# rebuild compaction — GPU-less, pure value scenes.
add_executable(SceneTableTests test_scene_tables.cpp)

# The namespace/RHI BOUNDARY SCANNER (todo item 8, section 8c - the
# regex early-warning v1+): walks the engine's public headers, GPU-free
# and source-tree-only, failing on NEW boundary violations (Vulkan
# includes, private-impl includes, typed Vk handles in public code) -
# and, since the boundary-ownership gate landed, the audit's confirmed
# findings are no longer invisible: the broad `using namespace
# ::smvk` imports (R6), the smvk::->tour:: compat re-export blocks
# (R7) and the RHI implementation-state exposure shapes (R8:
# App's RHI getters/members, ElementFrame's Framebuffer*, the raw
# RHI pointer types in renderer headers) are all BASELINE-GATED with
# exact, shrink-only exception lists: growth or a new site fails,
# and retirement fails until the baseline row is deleted in the same
# commit. The AST/signature-walking scanner remains the follow-up
# (detecting engine types declared DIRECTLY inside namespace smvk
# still needs it). Runs everywhere CI does (no GPU, no window).
add_executable(ArchitectureTests test_architecture.cpp)
target_compile_definitions(ArchitectureTests PRIVATE
    TOURMALINE_SOURCE_ROOT="${CMAKE_SOURCE_DIR}")

target_link_libraries(SceneTableTests
    PRIVATE
        engine
)

set_target_properties(SceneTableTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME scene_table_tests COMMAND SceneTableTests)

# The boundary scanner: a CI architecture check (todo 8.8c) - GPU-free,
# so it runs on every matrix runner the suite does. The shrink-only
# baselines (R6/R7/R8) are part of the contract: retiring compat surface
# REQUIRES deleting its baseline row in the same commit.
add_test(NAME architecture_tests COMMAND ArchitectureTests)

# ---------------------------------------------------------------------------
# THE HEADER SMOKE TEST (todo item 8, section 8a): every PUBLIC engine
# header must compile STANDALONE - one generated TU per header, no PCH,
# nothing else included. Catches include-what-you-use breaks (a header
# relying on transitive includes - the camera.h/core.h finding's class)
# at build time instead of at the consumer that trips on it.
#
# GPU-free, compile-only: an OBJECT library of per-header TUs (an
# executable would need a main; the object lib still type-checks every
# header). It is NOT part of the default 'all' target (EXCLUDE_FROM_ALL
# - 100+ TUs would slow every incremental build); CI and the dedicated
# target build it explicitly:
#   cmake --build <build> --target HeaderSmoke
# and ctest runs the (trivial) marker so the suite reports it.
# ---------------------------------------------------------------------------
set(HEADER_SMOKE_DIR "${CMAKE_CURRENT_BINARY_DIR}/header_smoke")
file(REMOVE_RECURSE "${HEADER_SMOKE_DIR}")
file(MAKE_DIRECTORY "${HEADER_SMOKE_DIR}")

file(GLOB_RECURSE _smoke_headers
    "${CMAKE_SOURCE_DIR}/engine/include/Engine/*.h")
set(_smoke_srcs "")
foreach(_hdr ${_smoke_headers})
    # Skip the impl-adjacent + generated headers: vulkan_opaque.h etc.
    # are included from implementation contexts only; engine_limits is
    # the CPU/HLSL contract consumed via Limits.h.
    get_filename_component(_name "${_hdr}" NAME)
    if(_name STREQUAL "engine_limits.hlsli.h")
        continue()
    endif()
    file(RELATIVE_PATH _rel "${CMAKE_SOURCE_DIR}/engine/include" "${_hdr}")
    string(REGEX REPLACE "[^A-Za-z0-9_]" "_" _tu "${_rel}")
    set(_src "${HEADER_SMOKE_DIR}/${_tu}.cpp")
    file(WRITE "${_src}" "#include <${_rel}>\n// (generated header smoke TU - see tests/CMakeLists.txt)\nint ${_tu}_marker() { return 0; }\n")
    list(APPEND _smoke_srcs "${_src}")
endforeach()

add_library(HeaderSmoke OBJECT ${_smoke_srcs})
# The engine target's INTERFACE include paths (glm, SDL3, spirv-reflect,
# ...) - the headers legitimately use these third-party deps; the pure
# "no RHI include dirs" form of the smoke test lands with the tour/smvk
# directory split (todo 8.7). Vulkan stays PRIVATE on the engine (stage
# 2), so nothing RHI-only propagates here.
target_link_libraries(HeaderSmoke PRIVATE engine)
# No PCH, no extra defines: the headers must stand on their own.
target_compile_features(HeaderSmoke PRIVATE cxx_std_20)
# In the DEFAULT build (not EXCLUDE_FROM_ALL): the ctest entry would
# otherwise spawn a compiler at TEST time - from a test runner without
# the MSVC environment (plain ctest vs a vcvars shell) the STL includes
# are missing and the entry flakes. In the default build the objects
# exist before ctest in EVERY workflow, and the TUs only rebuild when
# the headers change - which is exactly when the check should run.

add_custom_target(HeaderSmokeCheck
    COMMAND ${CMAKE_COMMAND} --build "${CMAKE_BINARY_DIR}" --target HeaderSmoke --config $<CONFIG>
    COMMAND echo "header smoke: all public headers compiled standalone"
)
add_test(NAME header_smoke
    COMMAND ${CMAKE_COMMAND} --build "${CMAKE_BINARY_DIR}" --target HeaderSmoke --config $<CONFIG>)

add_executable(PlacementFieldPlanTests test_placement_field_plan.cpp)
target_include_directories(PlacementFieldPlanTests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../engine/include)
target_compile_features(PlacementFieldPlanTests PRIVATE cxx_std_20)
add_test(NAME placement_field_plan_tests COMMAND PlacementFieldPlanTests)

# Exercise the real CPU scatter sources without the renderer, loader or SDL.
add_executable(PlacementReplayTests test_placement_replay.cpp
    ../engine/src/Placement/placement_ids.cpp
    ../engine/src/Placement/placement_domain.cpp
    ../engine/src/Placement/placement_prototype.cpp
    ../engine/src/Placement/placement_eval.cpp
    ../engine/src/Placement/placement_tile.cpp)
target_include_directories(PlacementReplayTests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../engine/include
    ${CMAKE_CURRENT_SOURCE_DIR}/../external/glm)
target_compile_features(PlacementReplayTests PRIVATE cxx_std_20)
if(MSVC)
    target_compile_options(PlacementReplayTests PRIVATE /fp:strict)
else()
    target_compile_options(PlacementReplayTests PRIVATE -fno-fast-math -ffp-contract=off)
endif()
add_test(NAME placement_replay_tests COMMAND PlacementReplayTests)

add_executable(PlacementTests test_placement.cpp)

target_link_libraries(PlacementTests
    PRIVATE
        engine
)

set_target_properties(PlacementTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME placement_tests COMMAND PlacementTests)

# PlacementGpuTests: the DEVICE half of the placement system's Phase-0
# safety baseline — real (hidden-window) Vulkan context driving the
# actual scatter kernels through the rendergraph (swapchain frame), with
# blocking readbacks proving CPU-oracle multiset parity for grid/mesh/
# heightfield, the capacity-guard/overflow contract, and the constraint
# trio's survivor parity. Mirrors the world-fields GPU test's bootstrap
# (volk + hidden window + RM), plus a Swapchain for compute execution
# (the 03_fuzz precedent). CI-excluded like world_fields_gpu_tests
# (hosted runners lack a display/ICD); plain local ctest runs it on a
# real GPU.
add_executable(PlacementGpuTests test_placement_gpu.cpp particle_motion_gpu.cpp scene_task_groups_gpu.cpp)

target_link_libraries(PlacementGpuTests
    PRIVATE
        engine
        volk
)

set_target_properties(PlacementGpuTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

# A targeted test build must refresh the exact modules it dispatches.
add_dependencies(PlacementGpuTests EngineScene_shaders)
add_test(NAME placement_gpu_tests COMMAND PlacementGpuTests)
set_tests_properties(placement_gpu_tests PROPERTIES WORKING_DIRECTORY "${CMAKE_BINARY_DIR}")

# ProbePremixGpuTests: the DEVICE half of the probe pre-mix module's
# frame discipline - the rendergraph pool-discipline regression
# (AppendPasses must never mint logical handles per frame; the
# pre-fix leak exhausted the 8192-entry buffer pool in ~2 minutes at
# 60fps), the Ensure/Destroy reconfigure discipline, and an execute
# smoke with a live probe entry + selection readback. Mirrors the
# placement GPU test's bootstrap (hidden window + RM + swapchain +
# graph; the shaders load from content/shaders relative to the build
# root). CI-excluded like the other GPU tests (hosted runners lack a
# display/ICD).
add_executable(ProbePremixGpuTests test_probepremix_gpu.cpp)

target_link_libraries(ProbePremixGpuTests
    PRIVATE
        engine
        volk
)

if(TARGET EngineScene_shaders)
    # Ensure() loads content/shaders/probepremix_*.cs.hlsl.spv from the
    # working directory (the build root): never build the test before
    # the shaders exist.
    add_dependencies(ProbePremixGpuTests EngineScene_shaders)
endif()

set_target_properties(ProbePremixGpuTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME probepremix_gpu_tests COMMAND ProbePremixGpuTests)

# RhiUploadBarrierGpuTests: the DEVICE-level regression for the
# split-writer upload hazard (todo.txt's stranded-upload-write class,
# retired from production placement by PR1 and reproduced here
# INTENTIONALLY at the RHI level - independent of the placement
# renderer): a BufferType_Indirect command whose static halves come
# from UploadDataToBuffer and whose dynamic halves a same-frame compute
# pass rewrites, feeding an immediate DrawIndexedIndirect. First-frame
# command + pixel readbacks; the tiny include-free test shaders live in
# engine/shaders (rhitest_*). Mirrors the placement GPU test's
# bootstrap. CI-excluded like the other GPU tests (no display/ICD).
add_executable(RhiUploadBarrierGpuTests test_rhi_upload_barriers_gpu.cpp)

target_link_libraries(RhiUploadBarrierGpuTests
    PRIVATE
        engine
        volk
)

if(TARGET EngineScene_shaders)
    add_dependencies(RhiUploadBarrierGpuTests EngineScene_shaders)
endif()

set_target_properties(RhiUploadBarrierGpuTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME rhi_upload_barriers_gpu_tests COMMAND RhiUploadBarrierGpuTests)

# CPU-only VMA budget-pressure/spill warning state-machine regression.
add_executable(GpuMemorySpillTests test_gpu_memory_spill.cpp)
target_include_directories(GpuMemorySpillTests PRIVATE
    ${CMAKE_SOURCE_DIR}/engine/include)
set_target_properties(GpuMemorySpillTests PROPERTIES
    CXX_STANDARD 20
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME gpu_memory_spill_tests COMMAND GpuMemorySpillTests)

add_executable(MemoryTests test_memory.cpp)

target_link_libraries(MemoryTests
    PRIVATE
        engine
)

set_target_properties(MemoryTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME memory_tests COMMAND MemoryTests)

# Push-constant mirror contract (C++ Renderer.h <-> HLSL push_constants.hlsli).
# Compile-time static_asserts catch C++ drift; this pins every offset at
# runtime too. CI additionally runs tools/push_constants_idl/codegen.py --check.
add_executable(PushConstantLayoutTests test_push_constants.cpp)

target_link_libraries(PushConstantLayoutTests
    PRIVATE
        engine
)

set_target_properties(PushConstantLayoutTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME push_constant_tests COMMAND PushConstantLayoutTests)

# CPU-only deterministic gameplay RNG contract (no Vulkan/window setup).
add_executable(RandomTests test_random.cpp)
target_link_libraries(RandomTests PRIVATE engine)
set_target_properties(RandomTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)
add_test(NAME random_tests COMMAND RandomTests)

# Central run-config contract (TOURMALINE_* parse/log/warn).
add_executable(RunConfigTests test_runconfig.cpp)

target_link_libraries(RunConfigTests
    PRIVATE
        engine
)

set_target_properties(RunConfigTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME runconfig_tests COMMAND RunConfigTests)

add_executable(RayHullTests ray_hulls_cpu.cpp)
target_compile_features(RayHullTests PRIVATE cxx_std_20)
target_include_directories(RayHullTests PRIVATE ../engine/include)
add_test(NAME ray_hull_tests COMMAND RayHullTests)

add_executable(PakHullCheck check_pak_hulls.cpp)
target_link_libraries(PakHullCheck PRIVATE engine source_import)
set_target_properties(PakHullCheck PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
tourmaline_stage_sdl3(PakHullCheck)
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
    add_test(NAME pak_saved_hulls COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/test_pak_hulls.py" "$<TARGET_FILE:Import>"
        "$<TARGET_FILE:Cook>" "$<TARGET_FILE:Pak>" "$<TARGET_FILE:PakHullCheck>")
endif()

# Frame-renderer contracts (overlay-scratch discipline, mesh eligibility,
# GPU-driven defaults). GPU-less; headless goldens via tools/golden_capture.py.
add_executable(RendergraphContractTests test_rendergraph_contract.cpp)

target_link_libraries(RendergraphContractTests
    PRIVATE
        engine
)

set_target_properties(RendergraphContractTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME rendergraph_contract_tests COMMAND RendergraphContractTests)

# Tiled-terrain RG16 packing contract (GPU-less, header-only).
add_executable(TerrainPackTests test_terrain_pack.cpp)

target_link_libraries(TerrainPackTests
    PRIVATE
        engine
)

set_target_properties(TerrainPackTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME terrain_pack_tests COMMAND TerrainPackTests)

# Tiled-terrain CPU height-field (sampling + meta JSON contract).
add_executable(TerrainHFieldTests test_terrain_hfield.cpp)

target_link_libraries(TerrainHFieldTests
    PRIVATE
        engine
)

set_target_properties(TerrainHFieldTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME terrain_hfield_tests COMMAND TerrainHFieldTests)

# CPU-only terrain/mesh seam ribbon bake primitive.
add_executable(TerrainSeamRibbonTests test_terrain_seam_ribbon.cpp)
target_link_libraries(TerrainSeamRibbonTests PRIVATE engine)
set_target_properties(TerrainSeamRibbonTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)
add_test(NAME terrain_seam_ribbon_tests COMMAND TerrainSeamRibbonTests)

# G-block bake contract (counts, winding, skirts, AABB, mask color).
add_executable(TerrainBlocksTests test_terrain_blocks.cpp)

target_link_libraries(TerrainBlocksTests
    PRIVATE
        engine
)

set_target_properties(TerrainBlocksTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME terrain_blocks_tests COMMAND TerrainBlocksTests)

# Level blob contract (PakAssetKind::Level composite: build/parse/pak carry).
add_executable(LevelTests test_level.cpp)

target_link_libraries(LevelTests
    PRIVATE
        engine
)

set_target_properties(LevelTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME level_tests COMMAND LevelTests)

# World voxel fields (Engine/WorldFields): virtual addressing, atlas slot
# math, decode packings, pool bookkeeping, residency churn under forced
# eviction, and the paged-atlas == dense-reference seam proof (the
# milestone 1+2 acceptance suite; GPU-side publish path is smoke-tested by
# WorldFieldsGpuTests).
add_executable(WorldFieldsTests test_world_fields.cpp)

target_link_libraries(WorldFieldsTests
    PRIVATE
        engine
)

set_target_properties(WorldFieldsTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME world_fields_tests COMMAND WorldFieldsTests)

# The shared spatial-streaming core (Engine/WorldPartition): world-cell
# addressing, interest flow, the provider frame sequence (synthetic
# cells, no terrain — docs/world_partition.md milestone 1).
add_executable(WorldPartitionTests test_world_partition.cpp)

target_link_libraries(WorldPartitionTests
    PRIVATE
        engine
)

set_target_properties(WorldPartitionTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME world_partition_tests COMMAND WorldPartitionTests)

# WorldChannels: independent heightfield/biome data and world-scoped registry.
add_executable(WorldChannelsTests test_world_channels.cpp)
target_link_libraries(WorldChannelsTests PRIVATE engine)
set_target_properties(WorldChannelsTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME world_channels_tests COMMAND WorldChannelsTests)

# Shared representation metadata and multi-reader scene change contracts.
add_executable(SceneRepresentationTests test_scene_representation.cpp)
target_link_libraries(SceneRepresentationTests PRIVATE engine)
set_target_properties(SceneRepresentationTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME scene_representation_tests COMMAND SceneRepresentationTests)

# The cooked-brick asset form (milestone 4): BC4 codec error bounds, the
# .wfb builder/reader roundtrip, sqrt-density fidelity vs a dense
# reference, and the CookedBrickSource through the paging system.
add_executable(WorldFieldAssetTests test_world_field_assets.cpp)

target_link_libraries(WorldFieldAssetTests
    PRIVATE
        engine
)

set_target_properties(WorldFieldAssetTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME world_field_asset_tests COMMAND WorldFieldAssetTests)

# WorldFieldsGpuTests: the DEVICE half — real (hidden-window) Vulkan
# context, batched region uploads through the streamer, blocking
# readbacks proving atlas bytes/table roundtrip/page-slot semantics
# (milestone 2's GPU acceptance). Mirrors the retirement fuzzer's
# bootstrap needs (volk linked directly, PRIVATE on engine), INCLUDING
# the CI exclusion: hosted runners lack a display (Linux) / a Vulkan ICD
# (Windows), so ci.yml's ctest skips it via -E (see the header there).
# Plain local ctest runs it wherever a real window + GPU exist.
add_executable(WorldFieldsGpuTests test_world_fields_gpu.cpp)

target_link_libraries(WorldFieldsGpuTests
    PRIVATE
        engine
        volk
)

set_target_properties(WorldFieldsGpuTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME world_fields_gpu_tests COMMAND WorldFieldsGpuTests)

# Unreal-style env volumes (coverage, priority, tour replay).
add_executable(EnvVolumeTests test_env_volumes.cpp)

target_link_libraries(EnvVolumeTests
    PRIVATE
        engine
)

set_target_properties(EnvVolumeTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME env_volume_tests COMMAND EnvVolumeTests)

# Randomized soak for the deferred-destruction retirement system (mesh heap
# ranges, bindless slots, the deferred-task drain) on a REAL headless Vulkan
# context - the fuzzer plays the swapchain's role in the retirement contract
# with its own timeline semaphore (see the file header). Needs engine/src +
# VMA includes for the impl detail header, volk + KTX (PRIVATE on engine).
add_executable(RetirementFuzzTests test_retirement_fuzz.cpp)

target_include_directories(RetirementFuzzTests
	PRIVATE
		${CMAKE_SOURCE_DIR}/engine/src
		${CMAKE_SOURCE_DIR}/external/VulkanMemoryAllocator
)

target_link_libraries(RetirementFuzzTests
	PRIVATE
		engine
		volk
		KTX::ktx
)

set_target_properties(RetirementFuzzTests PROPERTIES
	RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME retirement_fuzz_tests COMMAND RetirementFuzzTests)

# Pak-viewer HOST regressions (finding #19: the CLI/pak-resolution/
# corruption surface had no direct coverage): CPU-only, headless — the
# app-host TUs (PakAppArgs.cpp + PakPreload.cpp + PakWorldLoader.cpp,
# whose ApplyCookedStaticFlags seam is driven on hand-built value
# worlds) compile straight into the test against the engine lib.
add_executable(PakHostTests test_pak_host.cpp
	../app/src/PakAppArgs.cpp
	../app/src/PakPreload.cpp
	../app/src/PakWorldLoader.cpp
	../app/src/ProjectRuntime.cpp
	../app/src/ProjectScenes.cpp
	../app/src/AssetStore.cpp
	../app/src/AssetManager.cpp
	../app/src/DeployCheck.cpp
	# Runtime.cpp's Context lazily builds the audio-graph service
	# (AudioGraphs) — the ctor/dtor live here, not the apphost lib.
	../app/src/AudioGraphs.cpp
	../app/src/AudioRuntime.cpp
	../app/src/Runtime.cpp
)

target_include_directories(PakHostTests
	PRIVATE
		${CMAKE_SOURCE_DIR}/app/src
)

target_link_libraries(PakHostTests
	PRIVATE
		engine
		# DeployCheck's content-address digest (the pak name hash).
		artifact_cache
)

set_target_properties(PakHostTests PROPERTIES
	RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME pak_host_tests COMMAND PakHostTests)

# The Bistro demo-content release regression gate (CPU-only, skip-if-absent):
# opens the fetched bistro_static pak and proves its material -> texture
# references stay self-consistent (the bakery/wicker-basket cross-wiring
# regression). Requires the `demo_content` target to have populated
# content/paks; skips (passes) when the pak is absent, so offline/hosted CI
# stays green.
add_executable(BistroReleaseTests test_bistro_release.cpp)

target_link_libraries(BistroReleaseTests
	PRIVATE
		engine
)

set_target_properties(BistroReleaseTests PROPERTIES
	RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME bistro_release_tests COMMAND BistroReleaseTests)

tourmaline_stage_sdl3(BistroReleaseTests)

# The canonical PROJECT IMPORT pipeline (project_pipeline): copy-in +
# derive + validate + publish, the import fingerprint (settings/
# revision invalidation), idempotent + source-change reimport, failure
# retention, relocation. CPU-only.
add_executable(ProjectPipelineTests test_project_pipeline.cpp)

target_link_libraries(ProjectPipelineTests
	PRIVATE
		project_pipeline
		source_import
		engine
		# The EDT-01 parity leg: the IN-PROCESS stage adapter (the linked
		# Cook/GiBaker/Pak Runs — exactly what the editor drives) builds
		# the same plan the subprocess adapter does; the paks must be
		# byte-identical.
		CookLib
		GiBakerLib
		PakLib
)

# The stage libs' headers (cook_tool.h/gi_baker.h/pak_tool.h ride their
# PRIVATE include dirs) + the stb headers the test's impl TU needs.
target_include_directories(ProjectPipelineTests
	PRIVATE
		${CMAKE_SOURCE_DIR}/tools/cook/src
		${CMAKE_SOURCE_DIR}/tools/gi_baker
		${CMAKE_SOURCE_DIR}/tools/pak_cooker
		${CMAKE_SOURCE_DIR}/tools/common
		${CMAKE_SOURCE_DIR}/external/stb
)

set_target_properties(ProjectPipelineTests PROPERTIES
	RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME project_pipeline_tests COMMAND ProjectPipelineTests)

# The project-scoped native filesystem watcher (Engine/Utils/
# file_watcher): the ignore policy (generated artifacts invisible
# wherever they sit), debounce/settle, add/remove/modify, atomic-save
# renames, reconcile recovery, single-file roots. CPU-only (threads +
# the OS event APIs; no GPU, no window).
add_executable(FileWatcherTests test_file_watcher.cpp)

target_link_libraries(FileWatcherTests
	PRIVATE
		engine
)

set_target_properties(FileWatcherTests PROPERTIES
	RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME file_watcher_tests COMMAND FileWatcherTests)

# Compiled shaders as first-class pak/VFS assets (PakAssetKind::Shader)
# + the unified VFS-backed shader reader (Engine/Utils/
# shader_library.h): the pak round trip (write -> PakBackend serve ->
# validated read), bytecode detection (SPIR-V vs DXBC vs garbage),
# validation failures, dev-override precedence, named diagnostics.
# CPU-only.
add_executable(ShaderLibraryTests test_shader_library.cpp)

target_link_libraries(ShaderLibraryTests
	PRIVATE
		engine
)

set_target_properties(ShaderLibraryTests PROPERTIES
	RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME shader_library_tests COMMAND ShaderLibraryTests)

# The editor's project-scoped content server: watcher lifecycle,
# event classification, coalescing, and source hot-reload delivery.
# Pure CPU test (no GPU or EditorApp dependencies).
add_executable(EditorContentServerTests test_editor_content_server.cpp)
target_include_directories(EditorContentServerTests PRIVATE
    ${CMAKE_SOURCE_DIR}/editor/src)
target_link_libraries(EditorContentServerTests PRIVATE engine source_import artifact_cache)
set_target_properties(EditorContentServerTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME editor_content_server_tests COMMAND EditorContentServerTests)

# The watched shader hot-reload service (Engine/Utils/
# shader_hot_reload.h): the in-process DXC recompile (includes +
# variant twins), SPIR-V validation, the byte-identical no-op, the
# LAST-KNOWN-GOOD contract, the .hlsli coarse invalidation + the
# watcher-driven flow. CPU-only (bytes landing — no GPU).
add_executable(ShaderHotReloadTests test_shader_hot_reload.cpp)

target_link_libraries(ShaderHotReloadTests
	PRIVATE
		engine
)

set_target_properties(ShaderHotReloadTests PROPERTIES
	RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME shader_hot_reload_tests COMMAND ShaderHotReloadTests)

# The executor's parity leg shells out to the stage exes beside this
# exe (the shared build root): legacy BuildProject vs ExecuteBuildPlan
# through the subprocess adapter, byte-compared. They are build
# prerequisites of the test, not runtime finds.
add_dependencies(ProjectPipelineTests Cook GiBaker Pak Project)

# The BUNDLED-PROJECT END-TO-END ACCEPTANCE GATE (CPU-only): the
# checked-in samples/04_project_game content driven through the
# CONTRIBUTOR flow — Project.exe build (the real CLI + the real
# subprocess stage adapter: Cook/GiBaker/Pak spawn exactly as on a
# contributor's machine) cooks + publishes the content-addressed paks
# + the game.tapp manifest; then the deployment halves run headless
# IN-PROCESS: DeployCheck (pak VerifyAll + content-addressed digest)
# over every published pak, pre-cook identities checked against the
# runtime registry, every VFS-servable row reading its bytes, and a scene
# load through the public clusterLoader seam. The GameProject EXE
# itself compiles in every top-level configure (CI build verification
# covers that leg); its GPU launch stays dev-side (golden_capture).
add_executable(ProjectE2eTests test_project_e2e.cpp
	../app/src/ProjectRuntime.cpp
	../app/src/ProjectScenes.cpp
	# PakWorldLoader.cpp owns PostLoadTail (the post-load tail every
	# scene load runs — anim attach, static flags, the resolve fold).
	../app/src/PakWorldLoader.cpp
	../app/src/PakPreload.cpp
	../app/src/DeployCheck.cpp
)

target_include_directories(ProjectE2eTests
	PRIVATE
		${CMAKE_SOURCE_DIR}/app/src
)

target_link_libraries(ProjectE2eTests
	PRIVATE
		project_pipeline
		engine
		artifact_cache
)

set_target_properties(ProjectE2eTests PROPERTIES
	RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_test(NAME project_e2e_tests COMMAND ProjectE2eTests)

# Project.exe (the CLI under test) + the stage tools it spawns are
# build prerequisites, not runtime finds.
add_dependencies(ProjectE2eTests Project Cook GiBaker Pak EngineScene_shaderpak)

# Build a second, independent consumer against actual generated headers.
include(project_catalog_fixture.cmake)

# SDL3 is linked PUBLIC via engine: stage the DLL next to each test exe.
tourmaline_stage_sdl3(AssetTests)
tourmaline_stage_sdl3(ProjectE2eTests)
tourmaline_stage_sdl3(SpirvReflectionTests)
tourmaline_stage_sdl3(ExposureTests)
tourmaline_stage_sdl3(LightTests)
tourmaline_stage_sdl3(CameraTests)
tourmaline_stage_sdl3(SmaaJitterTests)
tourmaline_stage_sdl3(SsrTaaTests)
tourmaline_stage_sdl3(GiTests)
tourmaline_stage_sdl3(StreamingTests)
tourmaline_stage_sdl3(DeferredShadowTests)
tourmaline_stage_sdl3(ForwardPlusMaskTests)
tourmaline_stage_sdl3(CubemapTests)
tourmaline_stage_sdl3(ParticlesTests)
tourmaline_stage_sdl3(ParticleMotionTests)
tourmaline_stage_sdl3(MotionBlurTests)
tourmaline_stage_sdl3(TourTests)
tourmaline_stage_sdl3(LightCookieTests)
tourmaline_stage_sdl3(AudioGraphTests)
tourmaline_stage_sdl3(SourceImportTests)
tourmaline_stage_sdl3(KnightAnimTests)
tourmaline_stage_sdl3(EditorAnimationTests)
tourmaline_stage_sdl3(EditorParticleTests)
tourmaline_stage_sdl3(AssetOpsTests)
tourmaline_stage_sdl3(WorldEntityTests)
tourmaline_stage_sdl3(PlacementTests)
tourmaline_stage_sdl3(PlacementGpuTests)
tourmaline_stage_sdl3(PlacementEditorTests)
tourmaline_stage_sdl3(MemoryTests)
tourmaline_stage_sdl3(PushConstantLayoutTests)
tourmaline_stage_sdl3(RunConfigTests)
tourmaline_stage_sdl3(RendergraphContractTests)
tourmaline_stage_sdl3(TerrainPackTests)
tourmaline_stage_sdl3(TerrainHFieldTests)
tourmaline_stage_sdl3(TerrainBlocksTests)
tourmaline_stage_sdl3(LevelTests)
tourmaline_stage_sdl3(WorldFieldsTests)
tourmaline_stage_sdl3(WorldFieldsGpuTests)
tourmaline_stage_sdl3(EcotopeBrushTests)
tourmaline_stage_sdl3(WorldPartitionTests)
tourmaline_stage_sdl3(WorldFieldAssetTests)
tourmaline_stage_sdl3(EnvVolumeTests)
tourmaline_stage_sdl3(RetirementFuzzTests)
tourmaline_stage_sdl3(PakHostTests)
tourmaline_stage_sdl3(ContentRegistryTests)
tourmaline_stage_sdl3(ProjectPipelineTests)
tourmaline_stage_sdl3(ProbePremixGpuTests)
tourmaline_stage_sdl3(RhiUploadBarrierGpuTests)

# Vulkan headers opt-in (the namespace/RHI boundary audit): this target
# includes <volk.h> / Vulkan headers directly - link the Linux
# full-header iface EXPLICITLY instead of relying on the engine's (now
# PRIVATE) propagation. Windows: the SDK headers via find_package.
if(TARGET vulkan_headers_iface)
    target_link_libraries(PlacementGpuTests PRIVATE vulkan_headers_iface)
endif()
# Vulkan headers opt-in (the namespace/RHI boundary audit): this target
# includes <volk.h> / Vulkan headers directly - link the Linux
# full-header iface EXPLICITLY instead of relying on the engine's (now
# PRIVATE) propagation. Windows: the SDK headers via find_package.
if(TARGET vulkan_headers_iface)
    target_link_libraries(ProbePremixGpuTests PRIVATE vulkan_headers_iface)
endif()
# Vulkan headers opt-in (the namespace/RHI boundary audit): this target
# includes <volk.h> / Vulkan headers directly - link the Linux
# full-header iface EXPLICITLY instead of relying on the engine's (now
# PRIVATE) propagation. Windows: the SDK headers via find_package.
if(TARGET vulkan_headers_iface)
    target_link_libraries(RhiUploadBarrierGpuTests PRIVATE vulkan_headers_iface)
endif()
# Vulkan headers opt-in (the namespace/RHI boundary audit): this target
# includes <volk.h> / Vulkan headers directly - link the Linux
# full-header iface EXPLICITLY instead of relying on the engine's (now
# PRIVATE) propagation. Windows: the SDK headers via find_package.
if(TARGET vulkan_headers_iface)
    target_link_libraries(WorldFieldsGpuTests PRIVATE vulkan_headers_iface)
endif()

# GPU-scene high/low position transport and precision-safe rebasing.
# Headless: no renderer or Vulkan device required at runtime.
add_executable(DoubleFloatTests test_doublefloat.cpp)
target_link_libraries(DoubleFloatTests PRIVATE engine)
set_target_properties(DoubleFloatTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME doublefloat_tests COMMAND DoubleFloatTests)

# GPU-less contracts for opt-in vertex pulling; no renderer or RHI required.
add_executable(VertexPullTests test_vertex_pull.cpp)
target_include_directories(VertexPullTests PRIVATE ${CMAKE_SOURCE_DIR}/engine/include)
set_target_properties(VertexPullTests PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME vertex_pull_tests COMMAND VertexPullTests)

# GPUIR-style persistent GPU scene tables: pure CPU record/journal
# tests with byte-for-byte fake GPU mirrors (no Vulkan device).
add_executable(GpuSceneDatabaseTests test_gpu_scene.cpp)
target_link_libraries(GpuSceneDatabaseTests PRIVATE engine)
set_target_properties(GpuSceneDatabaseTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME gpu_scene_database_tests COMMAND GpuSceneDatabaseTests)

# Shared spatial volume trigger semantics (headless).
add_executable(TriggerVolumeTests test_trigger_volume.cpp)
target_link_libraries(TriggerVolumeTests PRIVATE engine)
set_target_properties(TriggerVolumeTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME trigger_volume_tests COMMAND TriggerVolumeTests)

# GPUIR GPU Scene v2: stable World identity / transform-change bridge.
add_executable(GpuSceneWorldTests test_gpu_scene_world.cpp)
target_link_libraries(GpuSceneWorldTests PRIVATE engine)
set_target_properties(GpuSceneWorldTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME gpu_scene_world_tests COMMAND GpuSceneWorldTests)

# Agent tooling unit tests (tools/perf_harness.py's stdlib-only suite).
# Registered through ctest so a broken harness (e.g. the literal-\n syntax
# error PR #24 shipped) fails CI like any C++ test would. The harness tests
# locate their target by __file__, so the working directory is irrelevant;
# discovery just needs explicit -s/-t roots. Skipped with a status note when
# no Python3 interpreter exists (the C++ suite never depends on it).
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_FOUND)
    if(TARGET project_sql AND TARGET WorldPages)
        add_test(NAME project_sql_tests COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/test_project_sql.py"
            "$<TARGET_FILE:project_sql>" "$<TARGET_FILE:WorldPages>")
    endif()
    if(TARGET pak_sql)
        add_test(NAME pak_sql_tests COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/test_pak_sql.py" "$<TARGET_FILE:pak_sql>")
    endif()
    if(TARGET WorldPages)
        add_test(NAME world_pages_cli_tests COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/test_world_pages_cli.py" "$<TARGET_FILE:WorldPages>")
        if(TOURMALINE_WORLD_SERVICE)
            add_test(NAME world_service_tests COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/test_world_service.py" "$<TARGET_FILE:WorldPages>")
            set_tests_properties(world_service_tests PROPERTIES TIMEOUT 90)
        endif()
    endif()
    add_test(NAME editor_tcp_loopback_tests COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/editor_tcp_loopback.py" "$<TARGET_FILE:EditorTcpTests>")
    set_tests_properties(editor_tcp_loopback_tests PROPERTIES TIMEOUT 30)
    add_test(NAME editor_cli_tests COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/test_editor_cli.py")
    set_tests_properties(editor_cli_tests PROPERTIES TIMEOUT 60)
    if(TARGET EditorValidate)
        set_tests_properties(editor_cli_tests PROPERTIES
            ENVIRONMENT "EDITOR_VALIDATE_TEST=$<TARGET_FILE:EditorValidate>")
    endif()
    add_test(NAME editor_tcp_cli_tests COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/test_editor_tcp_cli.py")
    add_test(NAME shader_variant_manifest_tests
        COMMAND ${Python3_EXECUTABLE} tools/tests/test_shader_variant_manifest.py)
    set_tests_properties(shader_variant_manifest_tests PROPERTIES
        WORKING_DIRECTORY "${TOURMALINE_SOURCE_DIR}")
    foreach(contract IN ITEMS ddgi_contract gpu_scene_temporal_bins editor_ui_structure)
        add_test(NAME ${contract}_tests
            COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/test_${contract}.py")
    endforeach()
    add_test(NAME perf_harness_tests
        COMMAND ${Python3_EXECUTABLE} -m unittest discover
            -s ${CMAKE_SOURCE_DIR}/tools/tests
            -t ${CMAKE_SOURCE_DIR}/tools/tests)
    # The SMP8/.tapp pak browser's stdlib-only suite (same registration
    # rationale as perf_harness_tests; PR #26 shipped it discover-only).
    add_test(NAME pak_browser_tests
        COMMAND ${Python3_EXECUTABLE} -m unittest discover
            -s ${CMAKE_SOURCE_DIR}/tests
            -t ${CMAKE_SOURCE_DIR}/tests
            -p test_pak_browser.py)
    # The agent CLI tooling suite (PR #60): tourinfo/pixel_compare/
    # input_emulator, stdlib-only, GPU-free.
    add_test(NAME tourinfo_tests
        COMMAND ${Python3_EXECUTABLE} -m unittest discover
            -s ${CMAKE_SOURCE_DIR}/tests -t ${CMAKE_SOURCE_DIR}/tests
            -p test_tourinfo.py)
    # The release-diff and capture CLIs (PR #65): GPU-free regression
    # suites over synthetic packages / a mocked renderer.
    add_test(NAME tourdiff_tests
        COMMAND ${Python3_EXECUTABLE} -m unittest discover
            -s ${CMAKE_SOURCE_DIR}/tests -t ${CMAKE_SOURCE_DIR}/tests
            -p test_tourdiff.py)
    # The configure-time vendored-dependency gate (cmake/DependencyStamps.cmake)
    # driven in cmake -P mode over throwaway repos: stale pins, the POSIX
    # pin-table format, and the mainline-ImGui probe. TOURMALINE_CMAKE hands
    # the suite ctest's own cmake (the Windows build machines keep CMake
    # inside Visual Studio, off PATH).
    add_test(NAME dependency_stamp_tests
        COMMAND ${Python3_EXECUTABLE} "${CMAKE_SOURCE_DIR}/tests/test_dependency_stamps.py")
    set_tests_properties(dependency_stamp_tests PROPERTIES
        ENVIRONMENT "TOURMALINE_CMAKE=${CMAKE_COMMAND}")
    # Project-init scaffolding checks (PR #65): CPU-only, the Project
    # process is mocked; the separate agent-CLI workflow runs the same
    # entry, ctest keeps the local gate honest.
    add_test(NAME project_init_tests
        COMMAND ${Python3_EXECUTABLE} -m unittest discover
            -s ${CMAKE_SOURCE_DIR}/tests -t ${CMAKE_SOURCE_DIR}/tests
            -p test_project_init.py)
    add_test(NAME tourcapture_tests
        COMMAND ${Python3_EXECUTABLE} -m unittest discover
            -s ${CMAKE_SOURCE_DIR}/tests -t ${CMAKE_SOURCE_DIR}/tests
            -p test_tourcapture.py)
    add_test(NAME pixel_compare_tests
        COMMAND ${Python3_EXECUTABLE} -m unittest discover
            -s ${CMAKE_SOURCE_DIR}/tests -t ${CMAKE_SOURCE_DIR}/tests
            -p test_pixel_compare.py)
    add_test(NAME input_emulator_tests
        COMMAND ${Python3_EXECUTABLE} -m unittest discover
            -s ${CMAKE_SOURCE_DIR}/tests -t ${CMAKE_SOURCE_DIR}/tests
            -p test_input_emulator.py)
else()
    message(STATUS "Python3 not found: perf_harness_tests not registered")
endif()

# GPU-free validation of the 2D atlas and stable Z/atlas batching.
add_executable(World2DTests test_world2d.cpp)
target_link_libraries(World2DTests PRIVATE engine)
set_target_properties(World2DTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME world2d_tests COMMAND World2DTests)

# GPU-free prefab live preview propagation/override/undo semantics.
add_executable(PrefabLiveSyncTests test_prefab_live_sync.cpp)
target_link_libraries(PrefabLiveSyncTests PRIVATE engine source_import)
set_target_properties(PrefabLiveSyncTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME prefab_live_sync_tests COMMAND PrefabLiveSyncTests)

# CPU-only authored sprite-set parsing, bounds, grid and animation validation.
add_executable(SpriteSetTests test_spriteset.cpp)
target_link_libraries(SpriteSetTests PRIVATE engine)
set_target_properties(SpriteSetTests PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME spriteset_tests COMMAND SpriteSetTests)

# CPU-only state machines, navmesh queries and shared graph topology.
add_executable(GameplayAssetTests test_gameplay_assets.cpp)
target_link_libraries(GameplayAssetTests PRIVATE engine)
set_target_properties(GameplayAssetTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME gameplay_asset_tests COMMAND GameplayAssetTests)

# GPU-free layout, clipping and painter-order regression checks for game UI.
add_executable(GameUiTests test_game_ui.cpp)
target_link_libraries(GameUiTests PRIVATE engine)
set_target_properties(GameUiTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME game_ui_tests COMMAND GameUiTests)

# GPU-scene mesh/LOD/submesh metadata: streaming and contiguous-span contracts.
add_executable(GpuSceneLodTests test_gpu_scene_lod.cpp)
target_link_libraries(GpuSceneLodTests PRIVATE engine)
set_target_properties(GpuSceneLodTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME gpu_scene_lod_tests COMMAND GpuSceneLodTests)

# GPUIR-style persistent spatial leaf IDs, membership and safe bounds.
add_executable(GpuSceneLeafTests test_gpu_scene_leaves.cpp)
target_link_libraries(GpuSceneLeafTests PRIVATE engine)
set_target_properties(GpuSceneLeafTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME gpu_scene_leaf_tests COMMAND GpuSceneLeafTests)

# CPU-only GPUIR coarse leaf selection and reference instance culling.
add_executable(GpuSceneCandidatesTests test_gpu_scene_candidates.cpp)
target_link_libraries(GpuSceneCandidatesTests PRIVATE engine)
set_target_properties(GpuSceneCandidatesTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME gpu_scene_candidates_tests COMMAND GpuSceneCandidatesTests)

# CPU-only P1 flat multi-view leaf classifier parity (no GPU dispatch).
add_executable(GpuSceneLeafClassifyTests test_gpu_scene_leaf_classify.cpp)
target_link_libraries(GpuSceneLeafClassifyTests PRIVATE engine)
set_target_properties(GpuSceneLeafClassifyTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME gpu_scene_leaf_classify_tests COMMAND GpuSceneLeafClassifyTests)

# Opt-in GPU scene instance-culling view + reference verdict parity.
add_executable(GpuSceneValidationTests test_gpu_scene_validation.cpp)
target_link_libraries(GpuSceneValidationTests PRIVATE engine)
set_target_properties(GpuSceneValidationTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME gpu_scene_validation_tests COMMAND GpuSceneValidationTests)

# Native agent-facing tooling library: no renderer/device required.
add_executable(ToolingApiTests test_tooling_api.cpp)
target_link_libraries(ToolingApiTests PRIVATE tourmaline::tooling)
set_target_properties(ToolingApiTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)
add_test(NAME tooling_api_tests COMMAND ToolingApiTests)


# GPU-free normalized input serialization and deterministic replay.
add_executable(InputTapeTests test_input_tape.cpp)
# CMAKE_SOURCE_DIR, NOT PROJECT_SOURCE_DIR: tests/CMakeLists.txt
# declares project(AssetTests) above, which repoints PROJECT_SOURCE_DIR
# at tests/ (the same trap the engine-include siblings avoid).
target_include_directories(InputTapeTests PRIVATE ${CMAKE_SOURCE_DIR}/engine/include)
target_compile_features(InputTapeTests PRIVATE cxx_std_20)
set_target_properties(InputTapeTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME input_tape_tests COMMAND InputTapeTests)

# Platform-neutral PNG checkpoint/delta codec (no GPU required).
add_executable(SnapshotSequenceTests test_snapshot_sequence.cpp)
target_link_libraries(SnapshotSequenceTests PRIVATE engine)
set_target_properties(SnapshotSequenceTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME snapshot_sequence_tests COMMAND SnapshotSequenceTests)

# CPU-only cross-language PNG metadata reconstruction and corruption tests.
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
    add_test(NAME snapshot_sequence_python_tests
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tests/test_snapshot_sequence.py")
endif()

# CPU-only frame pacing math: absolute deadlines, missed-frame recovery,
# runtime cap changes and uncapped/reset behavior (no SDL/Vulkan required).
add_executable(FramePacerTests test_frame_pacer.cpp)
target_include_directories(FramePacerTests PRIVATE ${CMAKE_SOURCE_DIR}/engine/include)
target_compile_features(FramePacerTests PRIVATE cxx_std_20)
set_target_properties(FramePacerTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME frame_pacer_tests COMMAND FramePacerTests)

# Pure point-array graph compiler/evaluator (no GPU required).
add_executable(PointArrayGraphTests test_point_array_graph.cpp)
target_include_directories(PointArrayGraphTests PRIVATE
    ${CMAKE_SOURCE_DIR}/engine/include
    ${CMAKE_SOURCE_DIR}/external/glm)
add_test(NAME point_array_graph_tests COMMAND PointArrayGraphTests)

# CPU-only authored spline/point cloud/primitive regression tests.
# shape_asset.h's spline sampling shares the Catmull-Rom kernel with
# spline.h (which uses glm), so the glm include dir is required.
add_executable(ShapeAssetTests test_shape_asset.cpp)
target_include_directories(ShapeAssetTests PRIVATE
    ${CMAKE_SOURCE_DIR}/engine/include
    ${CMAKE_SOURCE_DIR}/external/glm)
add_test(NAME shape_asset_tests COMMAND ShapeAssetTests)

# Renderer-owned persistent line/point shape instances (CPU-only).
add_executable(ShapeSceneTests test_shape_scene.cpp)
target_include_directories(ShapeSceneTests PRIVATE
    ${CMAKE_SOURCE_DIR}/engine/include
    ${CMAKE_SOURCE_DIR}/external/glm)
add_test(NAME shape_scene_tests COMMAND ShapeSceneTests)

add_executable(EditorStrokeTests test_editor_stroke.cpp)
target_include_directories(EditorStrokeTests PRIVATE
    ${CMAKE_SOURCE_DIR}/engine/include
    ${CMAKE_SOURCE_DIR}/editor/src
)
add_test(NAME editor_stroke_tests COMMAND EditorStrokeTests)

# Reusable terrain / scatter brush asset serialization, no GPU dependency.
add_executable(BrushPresetTests test_brush_presets.cpp)
target_include_directories(BrushPresetTests PRIVATE
    ${CMAKE_SOURCE_DIR}/external/glm
    ${CMAKE_SOURCE_DIR}/engine/include
    ${CMAKE_SOURCE_DIR}/editor/src
)
set_target_properties(BrushPresetTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)
add_test(NAME brush_preset_tests COMMAND BrushPresetTests)


# Bump-arena flat-array core, no GPU context needed.
add_executable(ArenaFlatArrayTests test_arena_flat_array.cpp)
target_link_libraries(ArenaFlatArrayTests PRIVATE engine)
set_target_properties(ArenaFlatArrayTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME arena_flat_array_tests COMMAND ArenaFlatArrayTests)

# Semantic Scene CPU-memory views and external-backing contracts.
add_executable(SceneMemoryBindingsTests test_scene_memory_bindings.cpp)
target_link_libraries(SceneMemoryBindingsTests PRIVATE engine)
set_target_properties(SceneMemoryBindingsTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME scene_memory_bindings_tests COMMAND SceneMemoryBindingsTests)

# CPU-only ABI contract: compare annotated C++ POD layouts to DXC SPIR-V.
find_package(Python3 COMPONENTS Interpreter QUIET)
find_program(TOURMALINE_SPIRV_DIS NAMES spirv-dis spirv-dis.exe
    HINTS "$ENV{VULKAN_SDK}/Bin" "$ENV{VULKAN_SDK}/bin")
if(Python3_Interpreter_FOUND AND DXC AND TOURMALINE_SPIRV_DIS)
    add_test(NAME gpu_struct_layout_tests
        COMMAND "${Python3_EXECUTABLE}" "${TOURMALINE_SOURCE_DIR}/tools/check_gpu_struct_layout.py"
            --cxx "${CMAKE_CXX_COMPILER}"
            --dxc "${DXC}"
            --spirv-dis "${TOURMALINE_SPIRV_DIS}")
else()
    message(WARNING "GPU struct layout tests disabled: Python3, DXC and spirv-dis are required")
endif()

# Headless HLSL template tests use SPIRV-Tools to fold constant predicates.
find_program(TOURMALINE_SPIRV_OPT NAMES spirv-opt spirv-opt.exe
    HINTS "$ENV{VULKAN_SDK}/Bin" "$ENV{VULKAN_SDK}/bin")
find_program(TOURMALINE_SPIRV_VAL NAMES spirv-val spirv-val.exe
    HINTS "$ENV{VULKAN_SDK}/Bin" "$ENV{VULKAN_SDK}/bin")
if(Python3_Interpreter_FOUND AND DXC AND TOURMALINE_SPIRV_DIS
        AND TOURMALINE_SPIRV_OPT AND TOURMALINE_SPIRV_VAL)
    add_test(NAME hlsl_gpu_table_tests
        COMMAND "${Python3_EXECUTABLE}" "${TOURMALINE_SOURCE_DIR}/tools/check_hlsl_gpu_tables.py"
            --dxc "${DXC}"
            --spirv-dis "${TOURMALINE_SPIRV_DIS}"
            --spirv-opt "${TOURMALINE_SPIRV_OPT}"
            --spirv-val "${TOURMALINE_SPIRV_VAL}")
endif()

# Verify the standard and opt-in debug empty-command ABI in independent builds.
foreach(_suffix IN ITEMS normal sentinel)
    add_executable(GpuSceneEmptySentinel_${_suffix} test_gpu_scene_empty_sentinel.cpp)
    target_link_libraries(GpuSceneEmptySentinel_${_suffix} PRIVATE engine)
    if(_suffix STREQUAL "sentinel")
        target_compile_definitions(GpuSceneEmptySentinel_${_suffix} PRIVATE
            GS_RASTER_DEBUG_EMPTY_COMMAND_SENTINEL=1)
    endif()
    set_target_properties(GpuSceneEmptySentinel_${_suffix} PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
    add_test(NAME gpu_scene_empty_sentinel_${_suffix}
        COMMAND GpuSceneEmptySentinel_${_suffix})
endforeach()

# CPU oracle: atomics-free 4-class GPU PSO count/prefix/scatter contract.
add_executable(GpuScenePsoPrefixTests test_gpu_scene_pso_prefix.cpp)
target_link_libraries(GpuScenePsoPrefixTests PRIVATE engine)
set_target_properties(GpuScenePsoPrefixTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME gpu_scene_pso_prefix_tests COMMAND GpuScenePsoPrefixTests)

# CPU oracle: dense meshlet expansion -> #301 PSO compaction transactional plan.
add_executable(GpuSceneMeshletPrefixTests test_gpu_scene_meshlet_prefix.cpp)
target_link_libraries(GpuSceneMeshletPrefixTests PRIVATE engine)
set_target_properties(GpuSceneMeshletPrefixTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME gpu_scene_meshlet_prefix_tests COMMAND GpuSceneMeshletPrefixTests)


# CPU oracle: GPU Scene task-stage meshlet ranges and indexed fallback ownership.
add_executable(GpuSceneTaskMeshTests test_gpu_scene_task_mesh.cpp)
target_link_libraries(GpuSceneTaskMeshTests PRIVATE engine)
set_target_properties(GpuSceneTaskMeshTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME gpu_scene_task_mesh_tests COMMAND GpuSceneTaskMeshTests)

# GPUScene HLOD: device-free reference selector and topology contracts.
add_executable(GpuSceneHlodTests test_gpu_scene_hlod.cpp)
target_include_directories(GpuSceneHlodTests PRIVATE ${CMAKE_SOURCE_DIR}/engine/include)
set_target_properties(GpuSceneHlodTests PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME gpu_scene_hlod_tests COMMAND GpuSceneHlodTests)

# GPUScene hierarchical scene instancing: device-free prototype oracle
# (world = instance * local composition + validation + visible-mesh expansion).
add_executable(GpuSceneScenePrototypeTests test_gpu_scene_scene_prototype.cpp)
target_link_libraries(GpuSceneScenePrototypeTests PRIVATE engine)
set_target_properties(GpuSceneScenePrototypeTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME gpu_scene_scene_prototype_tests COMMAND GpuSceneScenePrototypeTests)

# Native source scene validation: no GPU or importer execution required.
add_executable(SourceSceneTests test_source_scene.cpp)
target_link_libraries(SourceSceneTests PRIVATE source_import)
set_target_properties(SourceSceneTests PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME source_scene_tests COMMAND SourceSceneTests)

# Typed wire records, publication retries and fixed flight slices (CPU-only).
add_executable(GpuDataTableTests test_gpu_data_table.cpp)
target_link_libraries(GpuDataTableTests PRIVATE engine)
set_target_properties(GpuDataTableTests PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
tourmaline_stage_sdl3(GpuDataTableTests)
add_test(NAME gpu_data_table_tests COMMAND GpuDataTableTests)

# smvk raw-payload tables: 8-byte and 16-byte ABIs, all-flight publication.
add_executable(SmvkRawTableTests test_smvk_raw_table.cpp)
target_include_directories(SmvkRawTableTests PRIVATE
    ${CMAKE_SOURCE_DIR}/engine/include
    ${CMAKE_SOURCE_DIR}/core/include
    ${CMAKE_SOURCE_DIR}/external/glm)
target_link_libraries(SmvkRawTableTests PRIVATE engine)
add_test(NAME smvk_raw_table_tests COMMAND SmvkRawTableTests)

# Experimental descriptor-storage table publisher: CPU-only byte mirrors.
add_executable(SmvkDescriptorTableTests test_smvk_descriptor_table.cpp)
target_include_directories(SmvkDescriptorTableTests PRIVATE
    ${CMAKE_SOURCE_DIR}/engine/include
    ${CMAKE_SOURCE_DIR}/core/include
    ${CMAKE_SOURCE_DIR}/external/glm)
target_link_libraries(SmvkDescriptorTableTests PRIVATE engine)
add_test(NAME smvk_descriptor_table_tests COMMAND SmvkDescriptorTableTests)

# Material world-slot indexed GPU table: all-flight dirty publication.
add_executable(SmvkIndexedRawTableTests test_smvk_indexed_raw_table.cpp)
target_include_directories(SmvkIndexedRawTableTests PRIVATE
    ${CMAKE_SOURCE_DIR}/engine/include
    ${CMAKE_SOURCE_DIR}/core/include
    ${CMAKE_SOURCE_DIR}/external/glm)
target_link_libraries(SmvkIndexedRawTableTests PRIVATE engine)
add_test(NAME smvk_indexed_raw_table_tests COMMAND SmvkIndexedRawTableTests)

# Backend-independent upload request sequence and batch ticket semantics.
add_executable(SmvkUploadTicketTests test_smvk_upload_ticket.cpp)
target_include_directories(SmvkUploadTicketTests PRIVATE ${CMAKE_SOURCE_DIR}/engine/include)
add_test(NAME smvk_upload_ticket_tests COMMAND SmvkUploadTicketTests)

# Device-free contract for proposed interchangeable world geometry backends.
add_executable(GeometryBackendContractTests test_geometry_backend_contract.cpp)
target_include_directories(GeometryBackendContractTests PRIVATE
    ${CMAKE_SOURCE_DIR}/engine/include)
set_target_properties(GeometryBackendContractTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME geometry_backend_contract_tests COMMAND GeometryBackendContractTests)


# Backend registry + concrete backend construction (links the engine for the
# backend impl TUs; CPU-only — no Vulkan device at runtime).
add_executable(GeometryBackendTests test_geometry_backend.cpp)
target_link_libraries(GeometryBackendTests PRIVATE engine)
set_target_properties(GeometryBackendTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME geometry_backend_tests COMMAND GeometryBackendTests)

# CPU-only static render graph compiler contract tests.
add_executable(StaticRenderGraphCompilerTests test_static_rendergraph_compiler.cpp)
target_include_directories(StaticRenderGraphCompilerTests PRIVATE ${CMAKE_CURRENT_LIST_DIR}/../engine/include)
target_compile_features(StaticRenderGraphCompilerTests PRIVATE cxx_std_17)
add_test(NAME static_rendergraph_compiler_tests COMMAND StaticRenderGraphCompilerTests)

# Interactive DDGI baking: renderer-independent dirty-page scheduling queue
# (BakePageQueue) smoke test. Header-only, no GPU/device required — proves
# register/acquire/complete, revision invalidation, and the focus-distance
# iteration ordering contract that the editor bake service drives.
add_executable(DdgiBakePagesTests ddgi_bake_pages_smoke.cpp)
target_include_directories(DdgiBakePagesTests PRIVATE
    ${CMAKE_SOURCE_DIR}/engine/include)
target_compile_features(DdgiBakePagesTests PRIVATE cxx_std_20)
set_target_properties(DdgiBakePagesTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME ddgi_bake_pages_tests COMMAND DdgiBakePagesTests)

# DDGI baked-page payload (ddgi_bake_page.h): immutable world-space page
# serialization round-trip + validation. Header-only, no GPU/device.
add_executable(DdgiBakePageTests ddgi_bake_page_tests.cpp)
target_include_directories(DdgiBakePageTests PRIVATE
    ${CMAKE_SOURCE_DIR}/engine/include)
target_compile_features(DdgiBakePageTests PRIVATE cxx_std_20)
set_target_properties(DdgiBakePageTests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME ddgi_bake_page_tests COMMAND DdgiBakePageTests)

# Dynamic cubemap GI quality and immutable history scheduling (CPU-only).
add_executable(DynamicCubemapPolicyTests test_dynamic_cubemap_policy.cpp)
target_include_directories(DynamicCubemapPolicyTests PRIVATE ${CMAKE_SOURCE_DIR}/engine/include)
target_compile_features(DynamicCubemapPolicyTests PRIVATE cxx_std_20)
set_target_properties(DynamicCubemapPolicyTests PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME dynamic_cubemap_policy_tests COMMAND DynamicCubemapPolicyTests)

# CPU-only first slice of the game-facing custom render-target selection contract.
add_executable(RenderTargetSelectionTests test_render_target_selection.cpp)
target_include_directories(RenderTargetSelectionTests PRIVATE ${CMAKE_SOURCE_DIR}/engine/include)
add_test(NAME render_target_selection_tests COMMAND RenderTargetSelectionTests)

# Device-free GPU Scene producer/batch publication contracts.
add_executable(ProceduralBatchRegistryTests test_gpu_scene_procedural_batches.cpp)
target_include_directories(ProceduralBatchRegistryTests PRIVATE ${CMAKE_SOURCE_DIR}/engine/include)
set_target_properties(ProceduralBatchRegistryTests PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME procedural_batch_registry_tests COMMAND ProceduralBatchRegistryTests)

# Offline adaptive spatial leaf bake and conservative PVS proof contract.
add_executable(GpuSceneLeafBakeTests test_gpu_scene_leaf_bake.cpp)
target_include_directories(GpuSceneLeafBakeTests PRIVATE ${CMAKE_SOURCE_DIR}/engine/include)
target_compile_features(GpuSceneLeafBakeTests PRIVATE cxx_std_20)
set_target_properties(GpuSceneLeafBakeTests PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
add_test(NAME gpu_scene_leaf_bake_tests COMMAND GpuSceneLeafBakeTests)

add_executable(EditorLightTileTests test_editor_light_tiles.cpp)
target_include_directories(EditorLightTileTests PRIVATE ${CMAKE_SOURCE_DIR}/editor/src)
add_test(NAME editor_light_tile_tests COMMAND EditorLightTileTests)

# Declarative editor layout is CPU-only, including nested component tests.
add_executable(EditorLayoutTests test_editor_layout.cpp
    ${CMAKE_SOURCE_DIR}/editor/src/ui/layout.cpp)
target_include_directories(EditorLayoutTests PRIVATE
    ${CMAKE_SOURCE_DIR}/editor/src ${CMAKE_SOURCE_DIR}/external/clay)
add_test(NAME editor_layout_tests COMMAND EditorLayoutTests)

# Editor texture demand and invalidation on a live CPU world.
add_executable(EditorTextureDemandTests test_editor_texture_demand.cpp)
target_include_directories(EditorTextureDemandTests PRIVATE ${CMAKE_SOURCE_DIR}/editor/src)
target_link_libraries(EditorTextureDemandTests PRIVATE engine)
set_target_properties(EditorTextureDemandTests PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
tourmaline_stage_sdl3(EditorTextureDemandTests)
add_test(NAME editor_texture_demand_tests COMMAND EditorTextureDemandTests)
