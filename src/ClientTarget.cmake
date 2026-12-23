add_library(JellyGameClient STATIC
    "${CMAKE_CURRENT_LIST_DIR}/GameClientSession.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/HostSession.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/GuestSession.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/SessionInput.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/ClientSessionController.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/WorldView.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/UserFiles.cpp")
target_link_libraries(JellyGameClient PUBLIC JellyGameCore)
if(TARGET Jolt::Jolt)
    include("${CMAKE_CURRENT_LIST_DIR}/NetworkTarget.cmake")
    target_sources(JellyGameClient PRIVATE
        "${CMAKE_CURRENT_LIST_DIR}/OnlineMatch.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/OnlineGame.cpp")
    target_link_libraries(JellyGameClient PRIVATE JellyGameNetwork)
endif()
set_target_properties(JellyGameClient PROPERTIES POSITION_INDEPENDENT_CODE ON)
