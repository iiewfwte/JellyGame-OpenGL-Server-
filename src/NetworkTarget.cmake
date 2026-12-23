# Both the client and the server use this file.
include_guard(GLOBAL)
include(FetchContent)

# Keep the socket dependency and its generic cache options out of the core build.
function(AddJellyWebSocket)
    if(POLICY CMP0135)
        cmake_policy(SET CMP0135 NEW)
    endif()
    set(CMAKE_POLICY_VERSION_MINIMUM 3.10)
    set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)
    set(CMAKE_POSITION_INDEPENDENT_CODE ON)
    set(IXWEBSOCKET_INSTALL OFF)
    set(USE_ZLIB OFF)
    set(BUILD_SHARED_LIBS OFF)
    FetchContent_Declare(ixwebsocket
        URL https://codeload.github.com/machinezone/IXWebSocket/tar.gz/refs/tags/v13.0.0
        URL_HASH SHA256=39620f5b7f85f806e8189cffde9c3ffbb37f8374fccf57d3e5aaced929690ea3)
    FetchContent_MakeAvailable(ixwebsocket)
endfunction()
AddJellyWebSocket()

add_library(JellyGameNetwork STATIC
    "${CMAKE_CURRENT_LIST_DIR}/RoomTransport.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/ConnectionRouter.cpp")
target_link_libraries(JellyGameNetwork PUBLIC JellyGameCore PRIVATE ixwebsocket::ixwebsocket)
target_compile_features(JellyGameNetwork PUBLIC cxx_std_17)
set_target_properties(JellyGameNetwork PROPERTIES POSITION_INDEPENDENT_CODE ON)
if(WIN32)
    target_link_libraries(JellyGameNetwork PRIVATE iphlpapi ws2_32)
endif()
