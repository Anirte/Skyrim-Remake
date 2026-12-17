cmake_minimum_required(VERSION 4.1)
cmake_policy(SET CMP0116 NEW)
set(CMAKE_POLICY_WARNING_CMP0116 OFF)

project(
    CreationEngineRaytracing
    VERSION 0.0.1
    LANGUAGES CXX
)

# Make INSTALL depend on ALL build targets (default, but force it explicitly)
set(CMAKE_SKIP_INSTALL_ALL_DEPENDENCY OFF CACHE BOOL "" FORCE)

list(APPEND CMAKE_MODULE_PATH "${PROJECT_SOURCE_DIR}/cmake")

set(DEPLOY_DIR $ENV{DEPLOY_DIR})

# ########################################################################################################################
# ## Build options
# ########################################################################################################################
message("Options:")

option(
    AUTO_DEPLOYMENT
    "Copy the build output and addons to env:DEPLOY_DIR"
    OFF
)

option(
    NVRHI_WITH_NVAPI
    "Builds NVRHI with NVAPI for runtime shader profiling"
    OFF
)

if (NVRHI_WITH_NVAPI)
    add_compile_definitions(NVAPI)
endif()

# #######################################################################################################################
# # Add CMake features
# #######################################################################################################################
include(XSEPlugin)

add_subdirectory(extern/imgui)

target_link_libraries(${PROJECT_NAME} PRIVATE imgui)

# #######################################################################################################################
# # Find dependencies
# #######################################################################################################################
find_path(BSHOSHANY_THREAD_POOL_INCLUDE_DIRS "BS_thread_pool.hpp")
find_package(magic_enum CONFIG REQUIRED)
find_package(xbyak CONFIG REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)
find_package(EASTL CONFIG REQUIRED)
find_package(directxtk CONFIG REQUIRED)
find_path(CLIB_UTIL_INCLUDE_DIRS "ClibUtil/utils.hpp")
find_package(cppwinrt CONFIG REQUIRED)
find_package(directx-dxc CONFIG REQUIRED)
find_package(spdlog CONFIG REQUIRED)
find_package(mikktspace CONFIG REQUIRED)
find_package(unordered_dense CONFIG REQUIRED)

include(detours)

target_link_libraries(
	${PROJECT_NAME}
	PRIVATE
	Microsoft::DirectXTK
	Microsoft::DirectX-Headers
    EASTL
	unordered_dense::unordered_dense
	d3d12.lib
	magic_enum::magic_enum
    xbyak::xbyak
    mikktspace::mikktspace
	d3dcompiler.lib
	${DETOURS_LIBRARIES}
)

if(BUILD_FALLOUT4)
    target_link_libraries(
	    ${PROJECT_NAME}
	    PRIVATE
        spdlog::spdlog
	    bcrypt.lib
	    d3d11.lib
	    dxgi.lib
	    version.lib
	    ws2_32.lib
	    dbghelp.lib
    )
endif()

# Some third-party libs (e.g. nvrhi with dx12) are built with /GL.
# In RelWithDebInfo, align linker options to avoid LNK4075/LNK1218 when warnings are treated as errors.
if(MSVC)
    target_link_options(
        ${PROJECT_NAME}
        PRIVATE
            "$<$<CONFIG:RelWithDebInfo>:/LTCG>"
            "$<$<CONFIG:RelWithDebInfo>:/INCREMENTAL:NO>"
    )
endif()

include(NVRHI)

include(NRD)

# RTXDI library (ReSTIR DI / GI / PT)
include(RTXDI)

# NVIDIA OMM SDK: pinned by extern/OMM's git submodule revision. Initialize
# its nested submodules too (git submodule update --init --recursive).
# Embed DXIL for the GPU baker; ShaderMake supplies DXC during configuration.
set(OMM_BUILD_BENCHMARK OFF)
set(OMM_BUILD_VIEWER OFF)
set(OMM_ENABLE_TESTS OFF)
set(OMM_ENABLE_GPU_TESTS OFF)
# [remake] Build the NVIDIA OMM <-> NVRHI integration layer so the GPU baker can
# dispatch through our existing nvrhi_d3d12 device (Milestone 2B).
set(OMM_INTEGRATION_LAYER_NVRHI ON)
set(OMM_BUILD_OMM_GPU_NVRHI ON)
set(OMM_STATIC_LIBRARY ON)
set(OMM_ENABLE_PRECOMPILED_SHADERS_DXIL ON)
set(OMM_ENABLE_PRECOMPILED_SHADERS_SPIRV OFF)
set(OMM_LIB_INSTALL OFF)
set(OMM_LIB_TARGET_NAME omm-lib)
add_subdirectory(extern/OMM EXCLUDE_FROM_ALL)
# The parent enables /W4 /WX globally; upstream OMM emits warnings at /W4.
# Keep its warnings visible without treating them as errors for this target.
if(MSVC)
    target_compile_options(omm-lib PRIVATE /WX-)
    # [remake] same reason as omm-lib: the integration layer is upstream code at /W4.
    if(TARGET omm-gpu-nvrhi)
        target_compile_options(omm-gpu-nvrhi PRIVATE /WX-)
    endif()
endif()
target_link_libraries(${PROJECT_NAME} PRIVATE omm-lib)
if(TARGET omm-gpu-nvrhi) # [remake] GPU OMM baker (omm::GpuBakeNvrhi)
    target_link_libraries(${PROJECT_NAME} PRIVATE omm-gpu-nvrhi)
endif()

# meshoptimizer: spatial clusterization (meshlets <= 256 tris) for RTX Mega Geometry (CLAS)
set(MESHOPT_BUILD_DEMO OFF CACHE BOOL "" FORCE)
set(MESHOPT_BUILD_GLTFPACK OFF CACHE BOOL "" FORCE)
set(MESHOPT_BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
add_subdirectory(extern/meshoptimizer EXCLUDE_FROM_ALL)
target_link_libraries(${PROJECT_NAME} PRIVATE meshoptimizer)

# [remake] Camera-centred TESObjectLAND heightfield extraction for future terrain-aware GPU passes.
target_sources("${PROJECT_NAME}" PRIVATE "src/Remake/Terrain/HeightfieldClipmap.cpp")

# [remake] Git revision baked into the binary for Aftermath crash dump descriptions.
execute_process(COMMAND git rev-parse --short HEAD WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    OUTPUT_VARIABLE CERT_GIT_HEAD OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
execute_process(COMMAND git status --porcelain WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    OUTPUT_VARIABLE CERT_GIT_STATUS OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
if(NOT CERT_GIT_HEAD)
    set(CERT_GIT_HEAD "unknown")
endif()
if(CERT_GIT_STATUS STREQUAL "")
    set(CERT_GIT_DIRTY 0)
else()
    set(CERT_GIT_DIRTY 1)
endif()

# [remake] NVIDIA Nsight Aftermath SDK (headers + runtime DLL copied next to the plugin).
set(AFTERMATH_SDK_DIR "${CMAKE_SOURCE_DIR}/extern/Aftermath" CACHE PATH "Nsight Aftermath SDK root")
if(EXISTS "${AFTERMATH_SDK_DIR}/include/GFSDK_Aftermath.h")
    message(STATUS "Aftermath SDK: ${AFTERMATH_SDK_DIR}")
    target_include_directories(${PROJECT_NAME} PRIVATE "${AFTERMATH_SDK_DIR}/include")
    add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${AFTERMATH_SDK_DIR}/lib/x64/GFSDK_Aftermath_Lib.x64.dll"
            $<TARGET_FILE_DIR:${PROJECT_NAME}>)
else()
    message(WARNING "Aftermath SDK not found at ${AFTERMATH_SDK_DIR}; AftermathCrashDump.cpp will fail to compile")
endif()

target_compile_definitions(
    ${PROJECT_NAME}
    PRIVATE 
    CERT_EXPORTS
    CERT_GIT_HEAD=\"${CERT_GIT_HEAD}\"
    CERT_GIT_DIRTY=${CERT_GIT_DIRTY}
    PLUGIN_FOLDER_W=L\"Data/${ScriptExtenderName}/Plugins\"
    PLUGIN_FOLDER=\"Data/${ScriptExtenderName}/Plugins\"
)

if(AUTO_DEPLOYMENT)
    if(NOT DEFINED DEPLOY_DIR OR DEPLOY_DIR STREQUAL "")
        message(FATAL_ERROR "AUTO_DEPLOYMENT is enabled but DEPLOY_DIR is not set. Please set the DEPLOY_DIR environment variable or use a preset that defines it.")
    endif()

    message(STATUS "Auto deployment enabled. Build output and addons will be copied to ${DEPLOY_DIR}")

    install(TARGETS ${PROJECT_NAME} RUNTIME DESTINATION ${DEPLOY_DIR}/${ScriptExtenderName}/Plugins)

    install(FILES $<TARGET_PDB_FILE:${PROJECT_NAME}> DESTINATION ${DEPLOY_DIR}/${ScriptExtenderName}/Plugins OPTIONAL)

    install(FILES $<TARGET_RUNTIME_DLLS:${PROJECT_NAME}> DESTINATION ${DEPLOY_DIR}/${ScriptExtenderName}/Plugins OPTIONAL)

    install(FILES "$<TARGET_FILE_DIR:${PROJECT_NAME}>/GFSDK_Aftermath_Lib.x64.dll" DESTINATION ${DEPLOY_DIR}/${ScriptExtenderName}/Plugins OPTIONAL)

    install(FILES "$<TARGET_FILE:Microsoft::DirectXShaderCompiler>" DESTINATION ${DEPLOY_DIR}/${ScriptExtenderName}/Plugins OPTIONAL)

    file(GLOB_RECURSE D3D12_CORE_DLL "${CMAKE_BINARY_DIR}/vcpkg_installed/*/bin/D3D12Core.dll")
    if(D3D12_CORE_DLL)
        list(GET D3D12_CORE_DLL 0 D3D12_CORE_DLL_FIRST)
        install(FILES ${D3D12_CORE_DLL_FIRST} DESTINATION "${DEPLOY_DIR}/${ScriptExtenderName}/Plugins")
    endif()

    file(GLOB_RECURSE D3D12_SDK_LAYERS "${CMAKE_BINARY_DIR}/vcpkg_installed/*/bin/d3d12SDKLayers.dll")
    if(D3D12_SDK_LAYERS)
        list(GET D3D12_SDK_LAYERS 0 D3D12_SDK_LAYERS_FIRST)
        install(FILES ${D3D12_SDK_LAYERS_FIRST} DESTINATION "${DEPLOY_DIR}/${ScriptExtenderName}/Plugins")
    endif()

    install(DIRECTORY ${CMAKE_SOURCE_DIR}/shaders/ DESTINATION ${DEPLOY_DIR}/Shaders)

    install(DIRECTORY ${CMAKE_SOURCE_DIR}/interop/ DESTINATION ${DEPLOY_DIR}/Shaders/Interop)
endif()

option(BUILD_BENCHMARKS "Build microbenchmarks" ON)
if(BUILD_BENCHMARKS)
    add_subdirectory(benchmarks)
endif()
