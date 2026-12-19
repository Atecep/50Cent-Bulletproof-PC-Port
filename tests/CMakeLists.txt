# Generate test bindings without requiring the guest executable.
set(runtime "${SDK}/linux/runtime")
set(test_bindings "${CMAKE_CURRENT_BINARY_DIR}/test_bindings")
add_custom_command(OUTPUT "${test_bindings}/image_symbols.h"
    COMMAND xbe_recomp "${PROJECT_SOURCE_DIR}/config/game.toml" --xdk "${SDK}/xdk" --image-symbols-only "${test_bindings}"
    DEPENDS xbe_recomp "${PROJECT_SOURCE_DIR}/config/game.toml"
    VERBATIM)

function(runtime_test name)
    add_executable(${name} ${name}.cpp ${ARGN})
    target_include_directories(${name} PRIVATE "${runtime}" "${test_bindings}")
    target_compile_options(${name} PRIVATE -ffunction-sections -fdata-sections)
    target_link_options(${name} PRIVATE -Wl,--gc-sections)
    target_link_libraries(${name} PRIVATE pthread)
    add_test(NAME ${name} COMMAND ${name})
endfunction()

runtime_test(d3d_depth_state "${test_bindings}/image_symbols.h")
runtime_test(texture_y16 "${runtime}/gpu/texture.cpp" "${runtime}/kernel/memory.cpp" "${runtime}/core/log.cpp")
runtime_test(visibility_timeline)
runtime_test(vulkan_frame_fence)
target_link_libraries(vulkan_frame_fence PRIVATE Vulkan::Vulkan)
runtime_test(vulkan_pipeline_key "${runtime}/gpu/shaders.cpp")
target_link_libraries(vulkan_pipeline_key PRIVATE Vulkan::Headers)

add_test(NAME vulkan_visibility_points COMMAND vulkan_visibility_points "${CMAKE_CURRENT_BINARY_DIR}/phase2-vulkan-cache")
add_test(NAME vulkan_visibility_native_mode COMMAND vulkan_visibility_points
         "${CMAKE_CURRENT_BINARY_DIR}/phase3-native-vulkan-cache" native)
set_tests_properties(vulkan_visibility_native_mode PROPERTIES
    ENVIRONMENT "XBE_NATIVE_VISIBILITY=1" SKIP_RETURN_CODE 77 TIMEOUT 30)
add_test(NAME vulkan_shader_semantics COMMAND vulkan_visibility_points
         "${CMAKE_CURRENT_BINARY_DIR}/phase4-vulkan-cache" shaders)
set_tests_properties(vulkan_shader_semantics PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)
add_test(NAME vulkan_guest_antialiasing COMMAND vulkan_visibility_points
         "${CMAKE_CURRENT_BINARY_DIR}/phase5-vulkan-cache" antialiasing)
set_tests_properties(vulkan_guest_antialiasing PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)
add_test(NAME vulkan_depth_audit COMMAND vulkan_visibility_points
         "${CMAKE_CURRENT_BINARY_DIR}/depth-audit-vulkan-cache" depth-audit)
set_tests_properties(vulkan_depth_audit PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)
add_test(NAME vulkan_submit_failure COMMAND vulkan_visibility_points
         "${CMAKE_CURRENT_BINARY_DIR}/phase6-submit-vulkan-cache" submit-failure)
set_tests_properties(vulkan_submit_failure PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)
set_tests_properties(vulkan_visibility_points PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)
add_test(NAME vulkan_surface_versions COMMAND vulkan_visibility_points
         "${CMAKE_CURRENT_BINARY_DIR}/surface-vulkan-cache" surface-versions)
set_tests_properties(vulkan_surface_versions PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)

find_package(Python3 REQUIRED COMPONENTS Interpreter)
foreach(test IN ITEMS recompile_state guest_diagnostics)
    add_test(NAME ${test} COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/${test}.py" "$<TARGET_FILE:xbe_recomp>"
        "${CMAKE_CXX_COMPILER}" "${SDK}/linux" "${CMAKE_CURRENT_BINARY_DIR}")
endforeach()

runtime_test(guest_memory "${runtime}/kernel/memory.cpp" "${runtime}/core/log.cpp")
runtime_test(kernel_dispatch "${runtime}/kernel/objects.cpp")
runtime_test(dvd_scsi)
runtime_test(dsound_spatial)
target_compile_options(dsound_spatial PRIVATE -UNDEBUG)
runtime_test(dsound_packets "${test_bindings}/image_symbols.h")
runtime_test(xapi_pad "${test_bindings}/image_symbols.h")

add_test(NAME synthetic_xbe COMMAND "${Python3_EXECUTABLE}" -B
    "${CMAKE_CURRENT_SOURCE_DIR}/synthetic_xbe.py" "$<TARGET_FILE:xbe_recomp>"
    "$<TARGET_FILE:xbe_symbols>" "${SDK}/xdk" "${SDK}/linux/tools/inspect_xbe.py"
    "${CMAKE_CURRENT_BINARY_DIR}")
