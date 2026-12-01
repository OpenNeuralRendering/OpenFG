# SPDX-License-Identifier: GPL-3.0-or-later
# gpu_fg: FG Lite (preset C) hand-written chain in GLSL compute (docs/FASE7-GPU-CADEIA.md). Build pattern copied from
# OpenFG gpu/CMakeLists.txt (glslangValidator -> SPIR-V next to the build).
cmake_minimum_required(VERSION 3.24)
project(openfg_gpu_fg LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
find_package(Vulkan REQUIRED)
find_program(GLSLANG glslangValidator HINTS "$ENV{VULKAN_SDK}/Bin" REQUIRED)

set(SPV_DIR ${CMAKE_BINARY_DIR}/shaders)
file(GLOB SHADER_INCLUDES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/shaders/*.glsl)
file(GLOB SHADERS CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/shaders/*.comp)
set(SPVS)
foreach(src ${SHADERS})
    get_filename_component(n ${src} NAME_WE)
    set(o ${SPV_DIR}/${n}.spv)
    add_custom_command(OUTPUT ${o}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${SPV_DIR}
        COMMAND ${GLSLANG} -V --target-env vulkan1.3 -I${CMAKE_CURRENT_SOURCE_DIR}/shaders -o ${o} ${src}
        DEPENDS ${src} ${SHADER_INCLUDES} VERBATIM)
    list(APPEND SPVS ${o})
endforeach()
add_custom_target(shaders ALL DEPENDS ${SPVS})

add_executable(ofg_fgrun src/main.cpp src/vk.cpp)
target_link_libraries(ofg_fgrun PRIVATE Vulkan::Vulkan)
add_dependencies(ofg_fgrun shaders)
# DL1Net / DL2Net (src/net.hpp, copied from gpu/): convf.comp variants compiled on first use, as in gpu/
target_compile_definitions(ofg_fgrun PRIVATE OFG_SPV_DIR="${SPV_DIR}/net" OFG_GLSLANG="${GLSLANG}"
                           OFG_SHADER_SRC="${CMAKE_CURRENT_SOURCE_DIR}/shaders/net")
if(MSVC)
    target_compile_definitions(ofg_fgrun PRIVATE _CRT_SECURE_NO_WARNINGS)
    target_compile_options(ofg_fgrun PRIVATE /W4 /permissive-)
endif()
