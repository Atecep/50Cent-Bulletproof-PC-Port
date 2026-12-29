set(_shader_dir "${CMAKE_CURRENT_LIST_DIR}/../runtime/gpu")
if(NOT CMAKE_SCRIPT_MODE_FILE)
    set(SHADER_HEADER_DIR "${CMAKE_CURRENT_BINARY_DIR}")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${_shader_dir}/smaa/SMAA.hlsl"
        "${_shader_dir}/cas/ffx_a.h"
        "${_shader_dir}/cas/ffx_cas.h")
elseif(NOT SHADER_HEADER_DIR)
    message(FATAL_ERROR "Specify -DSHADER_HEADER_DIR for standalone generation")
endif()

file(READ "${_shader_dir}/smaa/SMAA.hlsl" _SMAA_HEX HEX)
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," _SMAA_BYTES "${_SMAA_HEX}")
file(WRITE "${SHADER_HEADER_DIR}/smaa_hlsl.h"
    "#pragma once\ninline constexpr unsigned char kSmaaReferenceHlslBytes[] = {${_SMAA_BYTES}0x00};\n")
file(READ "${_shader_dir}/cas/ffx_a.h" _CAS_A_HEX HEX)
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," _CAS_A_BYTES "${_CAS_A_HEX}")
file(READ "${_shader_dir}/cas/ffx_cas.h" _CAS_HEX HEX)
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," _CAS_BYTES "${_CAS_HEX}")
file(WRITE "${SHADER_HEADER_DIR}/cas_hlsl.h"
    "#pragma once\ninline constexpr unsigned char kFfxAHlslBytes[] = {${_CAS_A_BYTES}0x00};\ninline constexpr unsigned char kFfxCasHlslBytes[] = {${_CAS_BYTES}0x00};\n")
