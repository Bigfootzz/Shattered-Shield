add_definitions(-DFPS -DCLIENT -DSS_DEFERRED_RENDERER -DRR_SERVER_BINARY="server_${BUILD_PLATFORM_BIN}_${BUILD_TARGET_ARCH}" -DRR_SERVER_BINARY_DIR="bin_${BUILD_PLATFORM_BIN}" -DRR_INSTALL_LOCATIONS="${BUILD_SYSTEM_INSTALL_LOCATIONS}")

option(WITH_BULLET "Build with bullet physics support" 1)

if(${WITH_BULLET})
    include_directories(${BULLET_INCLUDE_DIRS})
    add_definitions(-DWITH_BULLET)
    message(STATUS "Bullet enabled (${BULLET_LIBRARIES})")
    set(BUILD_EXTRA_LIBS "${BUILD_EXTRA_LIBS};${BULLET_LIBRARIES}")
endif()

# Lua UI proof-of-concept (Ed, Dec 4): LuaJIT is embedded in the client
# for the first time. The paths come from -DLUAJIT_INCLUDE_DIRS /
# -DLUAJIT_LIBRARIES (Windows) or pkg-config (Linux, top-level CMakeLists).
if(DEFINED LUAJIT_INCLUDE_DIRS AND LUAJIT_INCLUDE_DIRS)
    include_directories(${LUAJIT_INCLUDE_DIRS})
    message(STATUS "LuaJIT enabled (${LUAJIT_INCLUDE_DIRS})")
endif()
# On Linux pkg-config gives -lluajit, so the library dir must be on the
# link path (the top-level CMakeLists only adds ENET/UV/YAJL dirs).
if(DEFINED LUAJIT_LIBRARY_DIRS AND LUAJIT_LIBRARY_DIRS)
    link_directories(${LUAJIT_LIBRARY_DIRS})
endif()

if(${BUILD_CC})
    add_definitions(-DRR_USE_CV=1)
endif()

if(${BUILD_TARGET_WINDOWS})
    set(BUILD_EXTRA_LIBS ${BUILD_EXTRA_LIBS} opengl32 ws2_32 winmm)
    add_definitions(-mwindows)
elseif(${BUILD_TARGET_LINUX})
    set(BUILD_EXTRA_LIBS ${BUILD_EXTRA_LIBS} dl rt)
elseif(${BUILD_TARGET_SOLARIS})
    set(BUILD_EXTRA_LIBS ${BUILD_EXTRA_LIBS} socket nsl)
endif()

set(CLIENT_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/../shared/crypto
    ${CMAKE_CURRENT_SOURCE_DIR}/../shared/geom
    ${CMAKE_CURRENT_SOURCE_DIR}/../shared/glemu
    ${CMAKE_CURRENT_SOURCE_DIR}/../shared/stream
    ${CMAKE_CURRENT_SOURCE_DIR}/../shared/tools
    ${CMAKE_CURRENT_SOURCE_DIR}/../shared/zip

    ${CMAKE_CURRENT_SOURCE_DIR}/../shared/version

    ${CMAKE_CURRENT_SOURCE_DIR}/../engine/3dgui
    ${CMAKE_CURRENT_SOURCE_DIR}/../engine/bih
    ${CMAKE_CURRENT_SOURCE_DIR}/../engine/blend
    ${CMAKE_CURRENT_SOURCE_DIR}/../engine/client
    ${CMAKE_CURRENT_SOURCE_DIR}/../engine/command
    ${CMAKE_CURRENT_SOURCE_DIR}/../engine/console
    ${CMAKE_CURRENT_SOURCE_DIR}/../engine/decal
    ${CMAKE_CURRENT_SOURCE_DIR}/../engine/dynlight
    ${CMAKE_CURRENT_SOURCE_DIR}/../engine/grass
    ${CMAKE_CURRENT_SOURCE_DIR}/../engine/heightmap
    ${CMAKE_CURRENT_SOURCE_DIR}/../engine/terrain
    ${CMAKE_CURRENT_SOURCE_DIR}/../engine/main
    ${CMAKE_CURRENT_SOURCE_DIR}/../engine/material
    ${CMAKE_CURRENT_SOURCE_DIR}/../engine/menus
    ${CMAKE_CURRENT_SOURCE_DIR}/../engine/lua_ui
    ${CMAKE_CURRENT_SOURCE_DIR}/../engine/ui_frame
    ${CMAKE_CURRENT_SOURCE_DIR}/../engine/movie
    ${CMAKE_CURRENT_SOURCE_DIR}/../engine/normal
    ${CMAKE_CURRENT_SOURCE_DIR}/../engine/octa
    ${CMAKE_CURRENT_SOURCE_DIR}/../engine/octaedit
    ${CMAKE_CURRENT_SOURCE_DIR}/../engine/octarender
    ${CMAKE_CURRENT_SOURCE_DIR}/../engine/physics
    ${CMAKE_CURRENT_SOURCE_DIR}/../engine/pvs
    ${CMAKE_CURRENT_SOURCE_DIR}/../engine/rendergl
    ${CMAKE_CURRENT_SOURCE_DIR}/../engine/effekseer_hook
    ${CMAKE_CURRENT_SOURCE_DIR}/../engine/rendermodel
    ${CMAKE_CURRENT_SOURCE_DIR}/../engine/renderparticles
    ${CMAKE_CURRENT_SOURCE_DIR}/../engine/rendersky
    ${CMAKE_CURRENT_SOURCE_DIR}/../engine/rendertext
    ${CMAKE_CURRENT_SOURCE_DIR}/../engine/renderva
    ${CMAKE_CURRENT_SOURCE_DIR}/../engine/server
    ${CMAKE_CURRENT_SOURCE_DIR}/../engine/shader
    ${CMAKE_CURRENT_SOURCE_DIR}/../engine/sound
    ${CMAKE_CURRENT_SOURCE_DIR}/../engine/texture
    ${CMAKE_CURRENT_SOURCE_DIR}/../engine/translate
    ${CMAKE_CURRENT_SOURCE_DIR}/../engine/water
    ${CMAKE_CURRENT_SOURCE_DIR}/../engine/world
    ${CMAKE_CURRENT_SOURCE_DIR}/../engine/worldio
    ${CMAKE_CURRENT_SOURCE_DIR}/../engine/serverbrowser
    ${CMAKE_CURRENT_SOURCE_DIR}/../engine/light
    ${CMAKE_CURRENT_SOURCE_DIR}/../engine/renderlights
    ${CMAKE_CURRENT_SOURCE_DIR}/../engine/aa
    ${CMAKE_CURRENT_SOURCE_DIR}/../engine/glare
    ${CMAKE_CURRENT_SOURCE_DIR}/../engine/blob
    ${CMAKE_CURRENT_SOURCE_DIR}/../engine/localserver
    ${CMAKE_CURRENT_SOURCE_DIR}/../engine/jsonNews
    ${CMAKE_CURRENT_SOURCE_DIR}/../engine/webRadio

    ${CMAKE_CURRENT_SOURCE_DIR}/../fpsgame/ai/ai
    ${CMAKE_CURRENT_SOURCE_DIR}/../fpsgame/ai/bot
    ${CMAKE_CURRENT_SOURCE_DIR}/../fpsgame/ai/monster
    ${CMAKE_CURRENT_SOURCE_DIR}/../fpsgame/ai/waypoint

    ${CMAKE_CURRENT_SOURCE_DIR}/../fpsgame/client
    ${CMAKE_CURRENT_SOURCE_DIR}/../fpsgame/entities
    ${CMAKE_CURRENT_SOURCE_DIR}/../fpsgame/fps
    ${CMAKE_CURRENT_SOURCE_DIR}/../fpsgame/gamemode.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../fpsgame/movable
    ${CMAKE_CURRENT_SOURCE_DIR}/../fpsgame/render
    ${CMAKE_CURRENT_SOURCE_DIR}/../fpsgame/scoreboard
    ${CMAKE_CURRENT_SOURCE_DIR}/../fpsgame/server
    ${CMAKE_CURRENT_SOURCE_DIR}/../fpsgame/weapon
    ${CMAKE_CURRENT_SOURCE_DIR}/../fpsgame/auth
)

if(${BUILD_TARGET_OSX})
    set(CLIENT_SOURCES
        ${CLIENT_SOURCES}
        ${CMAKE_CURRENT_SOURCE_DIR}/../engine/macutils.mm)
elseif(${BUILD_TARGET_WINDOWS})
    set(CLIENT_SOURCES
        ${CLIENT_SOURCES}
        ${CMAKE_CURRENT_SOURCE_DIR}/../vcpp/SDL_win32_main.c
    )

    option(CLIENT_USE_WINDRES "Add icon to executable." 0)

    if(${CLIENT_USE_WINDRES})
        set(CLIENT_SOURCES
            ${CLIENT_SOURCES}
            ${CMAKE_CURRENT_SOURCE_DIR}/../vcpp/rr.rc
        )

        set(CMAKE_RC_COMPILER_INIT windres)
        ENABLE_LANGUAGE(RC)
        SET(CMAKE_RC_COMPILE_OBJECT "<CMAKE_RC_COMPILER> -O coff -I ${CMAKE_CURRENT_SOURCE_DIR}/.. -i <SOURCE> -o <OBJECT>")
    endif()
endif()

set(RR_CLIENT_BINARY "client_${BUILD_PLATFORM_BIN}_${BUILD_TARGET_ARCH}${BUILD_VERSION_POSTFIX}" CACHE INTERNAL "Revelade revolution client binary name.")
add_executable(${RR_CLIENT_BINARY} ${CLIENT_SOURCES})

if(${WITH_BULLET})
    # System Bullet is used now; no ExternalProject "Bullet" target exists.
endif()

target_link_libraries(${RR_CLIENT_BINARY}
    ${ENET_LIBRARIES}
    ${SDL_LIBRARIES}
    ${OPENGL_LIBRARIES}
    ${ZLIB_LIBRARIES}
    ${UV_LIBRARIES}
    ${TOMCRYPT_LIBRARIES}
    ${HTTP_PARSER_LIBRARIES}
    ${YAJL_LIBRARIES}
    ${LUAJIT_LIBRARIES}
    ${BUILD_EXTRA_LIBS}
    rpg
)

# Effekseer particle effects (Flamestrike proof, Dec 8). The hook TU is the
# only one that includes Effekseer headers, so it alone gets C++17 (the
# hook header itself is plain C and leaks no Effekseer types). Include dirs
# cover both styles: Dev/Cpp for the "Effekseer/..." nested includes inside
# the umbrella headers, and the two lib dirs for <Effekseer.h> /
# <EffekseerRendererGL.h> themselves.
if(WITH_EFFEKSEER)
    add_definitions(-DWITH_EFFEKSEER)
    include_directories(${EFFEKSEER_DIR}/Dev/Cpp ${EFFEKSEER_DIR}/Dev/Cpp/Effekseer ${EFFEKSEER_DIR}/Dev/Cpp/EffekseerRendererGL)
    set_source_files_properties(${CMAKE_CURRENT_SOURCE_DIR}/../engine/effekseer_hook.cpp PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
    target_link_libraries(${RR_CLIENT_BINARY} EffekseerRendererGL Effekseer)
    # EffekseerRendererGL includes <GL/gl.h> itself. On Linux the system
    # mesa dev headers are gone (VM replacement); the only GL/gl.h is the
    # one shipped with the workspace SDL2 copy (build-deps/sdl2/include),
    # which the game already gets via SDL_INCLUDE_DIRS. Give the renderer
    # target the same dir so it finds GL/gl.h. Harmless on Windows (the
    # llvm-mingw headers already provide GL/gl.h there).
    target_include_directories(EffekseerRendererGL PRIVATE ${SDL_INCLUDE_DIRS})
endif()

# SDL 1.2 built without x11-shared needs X11 at final link.
if(NOT ${BUILD_TARGET_WINDOWS} AND NOT ${BUILD_TARGET_OSX})
    find_package(X11 REQUIRED)
    target_link_libraries(${RR_CLIENT_BINARY} ${X11_LIBRARIES})
endif()

install(TARGETS
    ${RR_CLIENT_BINARY}
    RUNTIME DESTINATION ${INSTALL_RUNTIME_DIR}
    LIBRARY DESTINATION ${INSTALL_LIBRARY_DIR}
    ARCHIVE DESTINATION ${INSTALL_ARCHIVE_DIR})
