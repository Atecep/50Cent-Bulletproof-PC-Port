#!/usr/bin/env bash
set -euo pipefail

root=$(cd -- "$(dirname -- "$0")/../.." && pwd)
work=$1
deps=$2
mkdir -p "$work"
printf '[xbe]\nxdk = 5849\n' > "$work/test-only.toml"
cmake --preset linux-debug -S "$root" -B "$work/build" \
    -DBULLETPROOF_PORTABLE_ONLY=ON -DBUILD_TESTING=ON -DXBE_SHADER_BACKEND=glslang \
    -DBULLETPROOF_PORTABLE_CONFIG="$work/test-only.toml" \
    -DFETCHCONTENT_SOURCE_DIR_ZYDIS="$deps/zydis-src" \
    -DFETCHCONTENT_SOURCE_DIR_TOMLPLUSPLUS="$deps/tomlplusplus-src" \
    -DFETCHCONTENT_SOURCE_DIR_IMGUI="$deps/imgui-src" \
    -DFETCHCONTENT_SOURCE_DIR_SDL3="$deps/sdl3-src"
cmake --build "$work/build" --parallel "${BUILD_JOBS:-4}" --target \
    native_menu_state_test crash_log_test stair_contact_test framerate_timing_test desktop_input_test \
    l3_crouch_test video_frame_snapshot_test linux_disc_smoke apu_mmio_test \
    worker_sync_test vblank_wait_test spirv_bindings_test savegame_portable_test \
    input_movie_test push_buffer_test xbe_recomp xbe_symbols d3d_depth_state texture_y16 \
    visibility_timeline vulkan_frame_fence vulkan_pipeline_key vulkan_visibility_points \
    guest_memory kernel_dispatch dvd_scsi dsound_spatial dsound_packets xapi_pad \
    portable_abi png_decode dsound_phase4
ctest --test-dir "$work/build" --show-only=json-v1 | python3 -c '
import json, sys
tests = json.load(sys.stdin)["tests"]
required = {"video_frame_order", "crash_log", "apu_mmio", "portable_insn_hooks", "portable_abi",
            "png_decode", "vulkan_phase5_paths", "dsound_phase4", "dsound_spatial", "xdk_symbols"}
missing = required.difference(test["name"] for test in tests)
if missing:
    sys.exit(f"Missing asset-free tests {sorted(missing)}")
'
# Jammy's system Python predates the standard library TOML reader.
filters=()
if ! python3 -c 'import tomllib' 2>/dev/null; then
    echo "Python 3.11 required for the TOML-based compiler tests"
    filters=(-E '^(synthetic_xbe|xdk_symbols|guest_diagnostics|recompile_state)$')
fi
ctest --test-dir "$work/build" --output-on-failure "${filters[@]}"
