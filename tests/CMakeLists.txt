# Generate test bindings without requiring the guest executable.
set(runtime "${SDK}/linux/runtime")
set(test_bindings "${CMAKE_CURRENT_BINARY_DIR}/test_bindings")
add_custom_command(OUTPUT "${test_bindings}/image_symbols.h"
    COMMAND xbe_recomp "${BULLETPROOF_PORTABLE_CONFIG}" --xdk "${SDK}/xdk" --image-symbols-only "${test_bindings}"
    DEPENDS xbe_recomp "${BULLETPROOF_PORTABLE_CONFIG}"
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
runtime_test(dsound_packets "${runtime}/xdk/dsp_image.cpp" "${test_bindings}/image_symbols.h")
runtime_test(xapi_pad "${test_bindings}/image_symbols.h")

add_test(NAME synthetic_xbe COMMAND "${Python3_EXECUTABLE}" -B
    "${CMAKE_CURRENT_SOURCE_DIR}/synthetic_xbe.py" "$<TARGET_FILE:xbe_recomp>"
    "$<TARGET_FILE:xbe_symbols>" "${SDK}/xdk" "${SDK}/linux/tools/inspect_xbe.py"
    "${CMAKE_CURRENT_BINARY_DIR}")
set(portable_abi_dir "${CMAKE_CURRENT_BINARY_DIR}/portable-abi")
file(MAKE_DIRECTORY "${portable_abi_dir}")
file(WRITE "${portable_abi_dir}/guest_hook_list.inc" "XBE_GUEST_HOOK(sub_00011000)\n")
file(WRITE "${portable_abi_dir}/insn_hooks.inc"
    "#ifndef XBE_INSN_HOOK_HASH\n"
    "#define XBE_INSN_HOOK_HASH 0x123456789abcdef0ULL\n"
    "#endif\n"
    "#ifndef XBE_INSN_HOOK_VOID\n#define XBE_INSN_HOOK_VOID(name)\n#endif\n"
    "#ifndef XBE_INSN_HOOK_BOOL\n#define XBE_INSN_HOOK_BOOL(name)\n#endif\n"
    "XBE_INSN_HOOK_VOID(TestInsnVoid)\n"
    "XBE_INSN_HOOK_BOOL(TestInsnBool)\n")
add_executable(portable_abi portable_abi.cpp)
target_include_directories(portable_abi PRIVATE "${runtime}")
target_include_directories(portable_abi PRIVATE "${portable_abi_dir}")
target_compile_options(portable_abi PRIVATE -UNDEBUG)
add_test(NAME portable_abi COMMAND portable_abi "${XBE_SDK_DIR}")
add_executable(png_decode png_decode.cpp "${runtime}/app/image_decode.cpp" "${runtime}/core/log.cpp")
target_include_directories(png_decode PRIVATE "${runtime}")
if(WIN32)
    target_link_libraries(png_decode PRIVATE ole32 windowscodecs)
else()
    target_link_libraries(png_decode PRIVATE ZLIB::ZLIB)
endif()
target_compile_options(png_decode PRIVATE -UNDEBUG)
add_test(NAME png_decode COMMAND png_decode "${CMAKE_CURRENT_BINARY_DIR}/png-decode")
add_test(NAME vulkan_phase5_paths COMMAND vulkan_visibility_points
         "${CMAKE_CURRENT_BINARY_DIR}/phase5-vulkan-cache" phase5-paths)
set_tests_properties(vulkan_phase5_paths PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)
runtime_test(dsound_phase4 "${runtime}/xdk/dsp_image.cpp" "${test_bindings}/image_symbols.h")
target_compile_options(dsound_phase4 PRIVATE -UNDEBUG)
find_program(XBER_LLD_TEST ld.lld REQUIRED)
add_test(NAME portable_insn_hooks COMMAND "${Python3_EXECUTABLE}" -B
    "${CMAKE_CURRENT_SOURCE_DIR}/portable_insn_hooks.py" "$<TARGET_FILE:xbe_recomp>"
    "${CMAKE_CXX_COMPILER}" "${XBER_LLD_TEST}" "${SDK}/linux" "${CMAKE_CURRENT_BINARY_DIR}")
add_test(NAME xdk_symbols COMMAND "${Python3_EXECUTABLE}" -B
    "${CMAKE_CURRENT_SOURCE_DIR}/xdk_symbols.py" "$<TARGET_FILE:xbe_symbols>"
    "${SDK}/linux/tools/inspect_xbe.py" "${SDK}/xdk" "${CMAKE_CURRENT_BINARY_DIR}")
