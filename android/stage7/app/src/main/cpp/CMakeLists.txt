cmake_minimum_required(VERSION 3.21)
project(JellyGameAndroidValidation LANGUAGES CXX)

find_package(SDL3 REQUIRED CONFIG)

function(AddPinnedRecastNavigation)
    set(CMAKE_POLICY_VERSION_MINIMUM 3.10)
    set(CMAKE_POSITION_INDEPENDENT_CODE ON)
    set(RECASTNAVIGATION_DEMO OFF)
    set(RECASTNAVIGATION_TESTS OFF)
    set(RECASTNAVIGATION_EXAMPLES OFF)
    # Recast 1.6.0 declares CMake 3.1. Preserve these options under its older policy scope.
    set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)
    add_subdirectory("${STAGE7_DEPENDENCIES}/recastnavigation-1.6.0"
        "${CMAKE_CURRENT_BINARY_DIR}/recast" EXCLUDE_FROM_ALL)
endfunction()
AddPinnedRecastNavigation()

add_library(glm::glm-header-only INTERFACE IMPORTED)
set_target_properties(glm::glm-header-only PROPERTIES
    INTERFACE_INCLUDE_DIRECTORIES "${STAGE7_DEPENDENCIES}/glm-1.0.3")
configure_file("${STAGE7_DEPENDENCIES}/json.hpp" "${CMAKE_CURRENT_BINARY_DIR}/headers/nlohmann/json.hpp" COPYONLY)
add_library(nlohmann_json::nlohmann_json INTERFACE IMPORTED)
set_target_properties(nlohmann_json::nlohmann_json PROPERTIES
    INTERFACE_INCLUDE_DIRECTORIES "${CMAKE_CURRENT_BINARY_DIR}/headers")
set(sharedSource "${CMAKE_CURRENT_LIST_DIR}/../../../../../../src")
include("${sharedSource}/RuntimeTarget.cmake")
include("${sharedSource}/JoltTarget.cmake")
include("${sharedSource}/WorldTarget.cmake")
include("${sharedSource}/CoreTarget.cmake")
set(JELLYGAME_BUILD_SERVER ON)
include("${sharedSource}/ServerTarget.cmake")
include("${sharedSource}/ClientTarget.cmake")
set(MINIAUDIO_INCLUDE_DIR "${STAGE7_DEPENDENCIES}")
include("${sharedSource}/PresentationTarget.cmake")

add_library(main SHARED AndroidGameClient.cpp AndroidProfiler.cpp TouchGameUi.cpp AndroidContentSource.cpp SdlGpuWorldRenderer.cpp
    "${sharedSource}/WorldReplay.cpp")
target_compile_features(main PRIVATE cxx_std_17)
option(JELLYGAME_PROFILE_BUILD "Enable detailed Android performance measurements" OFF)
option(JELLYGAME_S8_VULKAN_TRIAL "Enable the Galaxy S8 Vulkan 1.0 test configuration" OFF)
target_compile_definitions(main PRIVATE
    JELLYGAME_DEBUG_PROFILER=$<OR:$<CONFIG:Debug>,$<BOOL:${JELLYGAME_PROFILE_BUILD}>>
    JELLYGAME_PROFILE_DETAILS=$<BOOL:${JELLYGAME_PROFILE_BUILD}>
    JELLYGAME_S8_VULKAN_TRIAL=$<BOOL:${JELLYGAME_S8_VULKAN_TRIAL}>)
if(JELLYGAME_PROFILE_BUILD)
    target_compile_definitions(JellyGameWorld PRIVATE JELLYGAME_PROFILE_DETAILS=1)
    target_compile_definitions(JellyGamePresentation PRIVATE JELLYGAME_PROFILE_DETAILS=1)
    target_link_libraries(main PRIVATE android)
endif()
target_include_directories(main SYSTEM PRIVATE "${STAGE7_DEPENDENCIES}")
target_link_libraries(main PRIVATE JellyGameClient JellyGamePresentation JellyGameServerCore SDL3::SDL3 log vulkan)

