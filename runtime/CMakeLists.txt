# SPDX-License-Identifier: GPL-3.0-or-later
# OpenFgRuntime.dll (D3D12, docs/FASE8-RUNTIME.md; Vulkan host, src/vkhost.cpp) + ofg_rt_validate (+ _vk). The kernels are gpu_fg/shaders/*.comp (FASE7)
# and runtime/shaders/*.comp, compiled to <build>/stage/openfg/*.spv beside the DLL; the DL1Net convf variants go to
# openfg/net/ (built by `ofg_rt_validate --init W H ...` with OFG_GLSLANG / OFG_SHADER_SRC set, see tools/fg_rt.py).
cmake_minimum_required(VERSION 3.24)
project(openfg_runtime LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
find_package(Vulkan REQUIRED)
find_program(GLSLANG glslangValidator HINTS "$ENV{VULKAN_SDK}/Bin" REQUIRED)

set(FG_SHADERS ${CMAKE_CURRENT_SOURCE_DIR}/../gpu_fg/shaders)
set(STAGE ${CMAKE_BINARY_DIR}/stage)
set(SPV_DIR ${STAGE}/openfg)
file(GLOB SHADER_INCLUDES CONFIGURE_DEPENDS ${FG_SHADERS}/*.glsl ${CMAKE_CURRENT_SOURCE_DIR}/shaders/*.glsl)
file(GLOB SHADERS CONFIGURE_DEPENDS ${FG_SHADERS}/*.comp ${CMAKE_CURRENT_SOURCE_DIR}/shaders/*.comp)
set(SPVS)
foreach(src ${SHADERS})
    get_filename_component(n ${src} NAME_WE)
    set(o ${SPV_DIR}/${n}.spv)
    add_custom_command(OUTPUT ${o}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${SPV_DIR}
        COMMAND ${GLSLANG} -V --target-env vulkan1.3 -I${FG_SHADERS} -o ${o} ${src}
        DEPENDS ${src} ${SHADER_INCLUDES} VERBATIM)
    list(APPEND SPVS ${o})
endforeach()
# variants, name:source:defines (as asi/build/build_shaders.py). blend_lite_raw: the state's 0x2 / 0xf in the game's 8 bits;
# _8 / _mix: its 0x1 / 0xe in 8 bits too, or one of the two; *_v: the game's textures through views (views.glsl)
foreach(v blend_lite_raw:blend_lite:LOW_RAW blend_lite_v:blend_lite:VIEW_OUT blend_lite_raw_v:blend_lite:LOW_RAW,VIEW_OUT
        blend_lite_8:blend_lite:LOW_RAW,STATE8 blend_lite_8_v:blend_lite:LOW_RAW,STATE8,VIEW_OUT
        blend_lite_mix:blend_lite:LOW_RAW,STATE8,MIX8 blend_lite_mix_v:blend_lite:LOW_RAW,STATE8,MIX8,VIEW_OUT
        pack_a_v:pack_a:VIEW_OUT
        downsample_tex_v:downsample_tex:VIEWS_IN downsample4_tex_v:downsample4_tex:VIEWS_IN downsample_a_tex_v:downsample_a_tex:VIEWS_IN imp_lz_v:imp_lz:VIEWS_IN)
    string(REPLACE ":" ";" v ${v})
    list(GET v 0 n)
    list(GET v 1 src)
    list(GET v 2 defs)
    string(REPLACE "," ";-D" defs "-D${defs}")
    set(src ${FG_SHADERS}/${src}.comp)
    if(NOT EXISTS ${src})
        string(REPLACE ${FG_SHADERS} ${CMAKE_CURRENT_SOURCE_DIR}/shaders src ${src})
    endif()
    add_custom_command(OUTPUT ${SPV_DIR}/${n}.spv
        COMMAND ${GLSLANG} -V --target-env vulkan1.3 ${defs} -I${FG_SHADERS} -o ${SPV_DIR}/${n}.spv ${src}
        DEPENDS ${src} ${SHADER_INCLUDES} VERBATIM)
    list(APPEND SPVS ${SPV_DIR}/${n}.spv)
endforeach()
# what runtime.cpp checks the folder against
add_executable(kernel_ids cmake/kernel_ids.cpp)
set(KERNEL_IDS ${CMAKE_BINARY_DIR}/gen/kernel_ids.inc)
add_custom_command(OUTPUT ${KERNEL_IDS}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_BINARY_DIR}/gen
    COMMAND kernel_ids ${KERNEL_IDS} ${SPVS}
    DEPENDS kernel_ids ${SPVS} VERBATIM)
add_custom_target(rt_shaders ALL DEPENDS ${SPVS} ${KERNEL_IDS})

# Outside Windows only the Vulkan host is built (a Vulkan layer in a Linux game process, NRLive's Linux layer):
# runtime.cpp + vkhost.cpp + weights.cpp, the kernels as above; no D3D12, no DXIL, no OpenFG.asi
if(NOT WIN32)
    add_library(OpenFgRuntime SHARED src/runtime.cpp src/vkhost.cpp src/weights.cpp)
    target_include_directories(OpenFgRuntime PUBLIC include PRIVATE src ${CMAKE_BINARY_DIR}/gen)
    target_link_libraries(OpenFgRuntime PRIVATE Vulkan::Vulkan ${CMAKE_DL_LIBS})
    set_target_properties(OpenFgRuntime PROPERTIES CXX_VISIBILITY_PRESET hidden LIBRARY_OUTPUT_DIRECTORY ${STAGE})
    add_dependencies(OpenFgRuntime rt_shaders)
    return()
endif()

# the DXIL half of every ELF pipeline (src/d3d12.cpp), built into the DLL
find_program(DXC dxc HINTS "$ENV{VULKAN_SDK}/Bin" REQUIRED)
set(NOP_INC ${CMAKE_BINARY_DIR}/gen/nop_cs.inc)
add_custom_command(OUTPUT ${NOP_INC}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_BINARY_DIR}/gen
    COMMAND ${DXC} -T cs_6_0 -E main -Qstrip_reflect -Qstrip_debug -Fo ${CMAKE_BINARY_DIR}/gen/nop_cs.cso ${CMAKE_CURRENT_SOURCE_DIR}/shaders/nop.hlsl
    COMMAND ${CMAKE_COMMAND} -DIN=${CMAKE_BINARY_DIR}/gen/nop_cs.cso -DOUT=${NOP_INC} -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/bin2inc.cmake
    DEPENDS shaders/nop.hlsl cmake/bin2inc.cmake VERBATIM)
add_custom_target(rt_nop DEPENDS ${NOP_INC})

add_library(OpenFgRuntime SHARED src/runtime.cpp src/d3d12.cpp src/vkc.cpp src/vkhost.cpp src/weights.cpp)
target_include_directories(OpenFgRuntime PUBLIC include PRIVATE src ${CMAKE_BINARY_DIR}/gen)
target_link_libraries(OpenFgRuntime PRIVATE Vulkan::Vulkan d3d12 dxgi gdi32 shell32 ole32)
set_target_properties(OpenFgRuntime PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${STAGE} RUNTIME_OUTPUT_DIRECTORY_RELEASE ${STAGE})
add_dependencies(OpenFgRuntime rt_shaders rt_nop)

add_executable(ofg_rt_validate validate/main.cpp)
target_link_libraries(ofg_rt_validate PRIVATE OpenFgRuntime d3d12 dxgi)
set_target_properties(ofg_rt_validate PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${STAGE} RUNTIME_OUTPUT_DIRECTORY_RELEASE ${STAGE})

add_executable(ofg_net_names validate/net_names.cpp src/weights.cpp)
target_include_directories(ofg_net_names PRIVATE src)
set_target_properties(ofg_net_names PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${STAGE} RUNTIME_OUTPUT_DIRECTORY_RELEASE ${STAGE})

add_executable(ofg_rt_validate_vk validate/vk_main.cpp)
target_link_libraries(ofg_rt_validate_vk PRIVATE OpenFgRuntime Vulkan::Vulkan)
set_target_properties(ofg_rt_validate_vk PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${STAGE} RUNTIME_OUTPUT_DIRECTORY_RELEASE ${STAGE})

if(MSVC)
    target_compile_definitions(OpenFgRuntime PRIVATE _CRT_SECURE_NO_WARNINGS NOMINMAX)
    target_compile_definitions(ofg_rt_validate PRIVATE _CRT_SECURE_NO_WARNINGS)
    target_compile_definitions(ofg_rt_validate_vk PRIVATE _CRT_SECURE_NO_WARNINGS)
    target_compile_options(OpenFgRuntime PRIVATE /W4 /permissive- /wd4324)
endif()

# openfg-amd.asi: TheAutomatic's OptiScaler plugin API v3 provider (../asi, built there by asi/build/build_asi.sh with
# MinGW) with the runtime linked in: stage/OptiScaler/plugins/openfg-amd.asi, the kernels and menu texts in
# stage/openfg-amd (shaders, lang), the folder the runtime looks for beside the plugin.
option(OPENFG_ASI "build openfg-amd.asi" ON)
if(OPENFG_ASI)
    set(VASI ${CMAKE_CURRENT_SOURCE_DIR}/../asi)
    add_library(OpenFG_amd_asi SHARED src/runtime.cpp src/d3d12.cpp src/vkc.cpp src/vkhost.cpp src/weights.cpp
        ${VASI}/src/openfg_asi.cpp ${VASI}/src/ofg_opti_plugin.cpp ${VASI}/src/version.rc)
    target_include_directories(OpenFG_amd_asi PRIVATE include src ${VASI}/src ${CMAKE_BINARY_DIR}/gen)
    target_compile_definitions(OpenFG_amd_asi PRIVATE OPENFG_STATIC OPENFG_NO_DLLMAIN _CRT_SECURE_NO_WARNINGS)
    target_link_libraries(OpenFG_amd_asi PRIVATE Vulkan::Vulkan d3d12 dxgi gdi32 shell32 ole32 version delayimp)
    target_link_options(OpenFG_amd_asi PRIVATE /DELAYLOAD:vulkan-1.dll /DELAYLOAD:d3d12.dll /DELAYLOAD:dxgi.dll
        /EXPORT:InitializeASI /EXPORT:OptiPluginInit)
    set_target_properties(OpenFG_amd_asi PROPERTIES OUTPUT_NAME openfg-amd SUFFIX ".asi"
        RUNTIME_OUTPUT_DIRECTORY ${STAGE}/OptiScaler/plugins RUNTIME_OUTPUT_DIRECTORY_RELEASE ${STAGE}/OptiScaler/plugins
        ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib-amd-asi)
    add_dependencies(OpenFG_amd_asi rt_shaders rt_nop)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    add_custom_command(TARGET OpenFG_amd_asi POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory ${STAGE}/openfg-amd/lang/fonts
        COMMAND ${Python3_EXECUTABLE} -I ${VASI}/build/make_lang.py ${STAGE}/openfg-amd/lang/English.txt ${VASI}/src/ofg_opti_plugin.cpp
        COMMAND ${CMAKE_COMMAND} -E copy ${VASI}/lang/zh-CN.txt ${VASI}/lang/ja.txt ${VASI}/lang/ko.txt ${VASI}/lang/pt-BR.txt
                ${STAGE}/openfg-amd/lang
        COMMAND ${CMAKE_COMMAND} -E copy ${VASI}/lang/fonts/README.txt ${VASI}/lang/fonts/Noto-CJK-LICENSE.txt
                ${STAGE}/openfg-amd/lang/fonts
        VERBATIM)
endif()

# OpenFG.asi (legacy hooks mode for OptiScaler 0.9.x): the same runtime built into an OptiScaler plugin
# (asi-legacy/openfg: the game's DLSS-G under an official OptiScaler, docs/ASI.md), with the shared shell
# asi-legacy/common; and its tests (asi-legacy/test: a stand-in OptiScaler, official or our build, and a host that drives
# the NGX exports as a DLSS-G game). The DLL above is untouched by it.
option(OPENFG_ASI_LEGACY "build the legacy OpenFG.asi" ON)
if(OPENFG_ASI_LEGACY)
    set(ASI_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../asi-legacy)
    set(ONR_ASI_TESTS OFF CACHE BOOL "" FORCE)
    add_subdirectory(${ASI_DIR}/common ${CMAKE_BINARY_DIR}/onr_asi)
    add_library(OpenFG_asi SHARED src/runtime.cpp src/d3d12.cpp src/vkc.cpp src/vkhost.cpp src/weights.cpp ${ASI_DIR}/openfg/openfg_asi.cpp)
    target_include_directories(OpenFG_asi PRIVATE include src ${CMAKE_BINARY_DIR}/gen)
    target_compile_definitions(OpenFG_asi PRIVATE OPENFG_STATIC _CRT_SECURE_NO_WARNINGS)
    target_link_libraries(OpenFG_asi PRIVATE onr_asi Vulkan::Vulkan d3d12 dxgi gdi32 shell32 ole32 delayimp)
    # loaded inside OptiScaler's DllMain: the graphics DLLs come in at the first use, not with the plugin
    target_link_options(OpenFG_asi PRIVATE /DELAYLOAD:vulkan-1.dll /DELAYLOAD:d3d12.dll /DELAYLOAD:dxgi.dll)
    set_target_properties(OpenFG_asi PROPERTIES OUTPUT_NAME OpenFG SUFFIX ".asi"
        RUNTIME_OUTPUT_DIRECTORY ${STAGE}/asi RUNTIME_OUTPUT_DIRECTORY_RELEASE ${STAGE}/asi)
    add_dependencies(OpenFG_asi rt_shaders rt_nop)
    # the sidebar's language files (asi/common/lang) beside the kernels
    add_custom_command(TARGET OpenFG_asi POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_directory ${ASI_DIR}/common/lang ${STAGE}/openfg/lang)

    foreach(flavour official fork)
        add_library(fake_opti_${flavour} SHARED ${ASI_DIR}/test/fake_opti.cpp ${ASI_DIR}/test/fake_${flavour}.rc)
        target_include_directories(fake_opti_${flavour} PRIVATE ${ASI_DIR}/common/include ${ASI_DIR}/test)
        set_target_properties(fake_opti_${flavour} PROPERTIES OUTPUT_NAME OptiScaler
            RUNTIME_OUTPUT_DIRECTORY ${STAGE}/asi-test/${flavour} RUNTIME_OUTPUT_DIRECTORY_RELEASE ${STAGE}/asi-test/${flavour}
            ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib-${flavour})
    endforeach()
    add_executable(ofg_asi_test ${ASI_DIR}/test/asi_host.cpp)
    target_include_directories(ofg_asi_test PRIVATE ${ASI_DIR}/common/include)
    target_link_libraries(ofg_asi_test PRIVATE d3d12 dxgi)
    target_compile_definitions(ofg_asi_test PRIVATE _CRT_SECURE_NO_WARNINGS)
    set_target_properties(ofg_asi_test PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${STAGE} RUNTIME_OUTPUT_DIRECTORY_RELEASE ${STAGE})
endif()
