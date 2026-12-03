add_definitions(-DSERVER -DSTANDALONE -DRR_INSTALL_LOCATIONS="${BUILD_SYSTEM_INSTALL_LOCATIONS}")

if(${BUILD_TARGET_WINDOWS})
    # libuv (static) needs these on Windows
    set(EXTRA_LIBS ${EXTRA_LIBS} opengl32 ws2_32 winmm iphlpapi userenv psapi dbghelp ole32 shell32 advapi32 user32)
elseif(${BUILD_TARGET_WINDOWS})
    set(EXTRA_LIBS ${EXTRA_LIBS} dl -pthread)
elseif(${BUILD_TARGET_WINDOWS})
    set(EXTRA_LIBS ${EXTRA_LIBS} socket nsl)
endif()

set(SERVER_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/../shared/crypto
    ${CMAKE_CURRENT_SOURCE_DIR}/../shared/geom
    ${CMAKE_CURRENT_SOURCE_DIR}/../shared/stream
    ${CMAKE_CURRENT_SOURCE_DIR}/../shared/tools
    ${CMAKE_CURRENT_SOURCE_DIR}/../shared/zip

    ${CMAKE_CURRENT_SOURCE_DIR}/../shared/version

    ${CMAKE_CURRENT_SOURCE_DIR}/../engine/server
    ${CMAKE_CURRENT_SOURCE_DIR}/../engine/worldio
    ${CMAKE_CURRENT_SOURCE_DIR}/../engine/worldio_server
    ${CMAKE_CURRENT_SOURCE_DIR}/../engine/octa
    ${CMAKE_CURRENT_SOURCE_DIR}/../engine/raycube_server

    ${CMAKE_CURRENT_SOURCE_DIR}/../fpsgame/ai/monster

    ${CMAKE_CURRENT_SOURCE_DIR}/../fpsgame/weapon
    ${CMAKE_CURRENT_SOURCE_DIR}/../fpsgame/server
    ${CMAKE_CURRENT_SOURCE_DIR}/../fpsgame/auth
    ${CMAKE_CURRENT_SOURCE_DIR}/../fpsgame/entities

    ${CMAKE_CURRENT_SOURCE_DIR}/lua.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/lenv_compat.c
)

set(RR_SERVER_BINARY "server_${BUILD_PLATFORM_BIN}_${BUILD_TARGET_ARCH}${BUILD_VERSION_POSTFIX}" CACHE INTERNAL "Revelade revolution server binary name.")
add_executable(${RR_SERVER_BINARY} ${SERVER_SOURCES})
target_link_libraries(${RR_SERVER_BINARY}
    ${TOMCRYPT_LIBRARIES}
    ${ENET_LIBRARIES}
    ${ZLIB_LIBRARIES}
    ${UV_LIBRARIES}
    ${LUVIT_LIBRARIES}
    ${UV_LIBRARIES}
    ${LUAJIT_LIBRARIES}
    ${EXTRA_LIBS}
    rpg)

install(TARGETS
    ${RR_SERVER_BINARY}
    RUNTIME DESTINATION ${INSTALL_RUNTIME_DIR}
    LIBRARY DESTINATION ${INSTALL_LIBRARY_DIR}
    ARCHIVE DESTINATION ${INSTALL_ARCHIVE_DIR})