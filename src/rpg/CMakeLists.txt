# Shattered Shield RPG layer: sqlite3 (vendored amalgamation 3.54.1, public
# domain) + the persistence module. Built as a static lib so both the client
# (whose dedicated-server mode runs the game server) and the standalone
# server can link it.
add_library(rpg STATIC
    rpg.cpp
    events.cpp
    systems.cpp
    abilities.cpp
    stats.cpp
    items.cpp
    quests.cpp
    npcs.cpp
    crafting.cpp
    gathering.cpp
    navmesh.cpp
    detour/Source/DetourAlloc.cpp
    detour/Source/DetourAssert.cpp
    detour/Source/DetourCommon.cpp
    detour/Source/DetourNavMesh.cpp
    detour/Source/DetourNavMeshBuilder.cpp
    detour/Source/DetourNavMeshQuery.cpp
    detour/Source/DetourNode.cpp
    sqlite3.c)

target_include_directories(rpg PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/detour/Include)

find_package(Threads REQUIRED)
target_link_libraries(rpg PUBLIC Threads::Threads ${CMAKE_DL_LIBS})
