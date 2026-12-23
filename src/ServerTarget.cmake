# Room rules use only the standard library. A dedicated server and an app that hosts share these targets.
add_library(JellyGameRoom STATIC "${CMAKE_CURRENT_LIST_DIR}/RoomRules.cpp")
target_compile_features(JellyGameRoom PUBLIC cxx_std_17)
target_include_directories(JellyGameRoom PUBLIC "${CMAKE_CURRENT_LIST_DIR}")
set_target_properties(JellyGameRoom PROPERTIES POSITION_INDEPENDENT_CODE ON)

# Several players in one world require Jolt.
if(TARGET Jolt::Jolt)
    find_package(Threads REQUIRED)
    add_library(JellyGameMatch STATIC
        "${CMAKE_CURRENT_LIST_DIR}/MatchSimulation.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/MatchRunner.cpp")
    target_link_libraries(JellyGameMatch PUBLIC JellyGameRoom JellyGameCore Threads::Threads)
    set_target_properties(JellyGameMatch PROPERTIES POSITION_INDEPENDENT_CODE ON)

    # Rooms over the network. No console or window, so an app can host with it too.
    if(JELLYGAME_BUILD_SERVER)
        include("${CMAKE_CURRENT_LIST_DIR}/NetworkTarget.cmake")
        add_library(JellyGameServerCore STATIC
            "${CMAKE_CURRENT_LIST_DIR}/ServerRoom.cpp"
            "${CMAKE_CURRENT_LIST_DIR}/ClientConnection.cpp"
            "${CMAKE_CURRENT_LIST_DIR}/RoomServer.cpp")
        target_link_libraries(JellyGameServerCore PUBLIC JellyGameMatch JellyGameNetwork
            PRIVATE ixwebsocket::ixwebsocket)
        set_target_properties(JellyGameServerCore PROPERTIES POSITION_INDEPENDENT_CODE ON)
        if(WIN32)
            target_link_libraries(JellyGameServerCore PRIVATE winmm ws2_32)
        endif()
    endif()
endif()
