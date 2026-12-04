# luvit-compat runtime for the dedicated server (Option B).
# Included from src/CMakeLists.txt when BUILD_SERVER is ON.
#
# Inputs (cache variables; no defaults because the sources are not in the repo):
#   LUV_SOURCE_DIR          luv checkout at 79f6934, submodules initialised
#                           (needs deps/lua-compat-5.3)
#   LUVIT_DEPS_SOURCE_DIR   luvit 2.18.1 (8e5a6ac) "deps" directory
#   LUAJIT_INCLUDE_DIRS     dir with lua.h/lauxlib.h/lualib.h/luajit.h (built tree src/)
#   LUAJIT_LIBRARIES        Windows: libluajit-5.1.dll.a (import lib)
#   LUAJIT_DLL              Windows: lua51.dll, installed next to the server exe
# Outputs: LUVIT_LIBRARIES, LUVIT_INCLUDE_DIRS (names the old build already used)

set(LUV_SOURCE_DIR "" CACHE PATH "luv checkout (79f6934) with submodules")
set(LUVIT_DEPS_SOURCE_DIR "" CACHE PATH "luvit 2.18.1 deps/ directory")
set(LUAJIT_DLL "" CACHE FILEPATH "lua51.dll to ship next to the server (Windows)")

if(NOT EXISTS "${LUV_SOURCE_DIR}/src/luv.c")
    message(FATAL_ERROR "Set -DLUV_SOURCE_DIR=<luv checkout at 79f6934>")
endif()
if(NOT EXISTS "${LUVIT_DEPS_SOURCE_DIR}/core.lua")
    message(FATAL_ERROR "Set -DLUVIT_DEPS_SOURCE_DIR=<luvit 2.18.1>/deps")
endif()
if(NOT EXISTS "${LUV_SOURCE_DIR}/deps/lua-compat-5.3/c-api/compat-5.3.h")
    message(FATAL_ERROR "luv submodule deps/lua-compat-5.3 not initialised (git submodule update --init)")
endif()
if(NOT LUAJIT_INCLUDE_DIRS)
    message(FATAL_ERROR "Set -DLUAJIT_INCLUDE_DIRS=<LuaJIT>/src")
endif()
if(${BUILD_TARGET_WINDOWS} AND (NOT LUAJIT_LIBRARIES OR "${LUAJIT_LIBRARIES}" STREQUAL "luajit"))
    message(FATAL_ERROR "On Windows set -DLUAJIT_LIBRARIES=<path to libluajit-5.1.dll.a> (the top-level fallback 'luajit' will not link)")
endif()

# Compile luv's C sources directly instead of using luv's own CMake build
# (its CI targets MSVC/GCC, not llvm-mingw; this avoids its option/bundling logic).
# luv is an amalgamation: the .c files in src/ are #include'd into luv.c and
# are NOT standalone compilation units (6 of 31 fail to compile on their own),
# so compile src/luv.c only, which is what luv's own CMake does.
add_library(luv_static STATIC "${LUV_SOURCE_DIR}/src/luv.c")
target_include_directories(luv_static PUBLIC
    "${LUV_SOURCE_DIR}/src"
    "${LUV_SOURCE_DIR}/deps/lua-compat-5.3"
    "${LUV_SOURCE_DIR}/deps/lua-compat-5.3/c-api"
    ${LUAJIT_INCLUDE_DIRS}
    ${UV_INCLUDE_DIRS})
set_target_properties(luv_static PROPERTIES POSITION_INDEPENDENT_CODE OFF)

set(LUVIT_LIBRARIES luv_static)
set(LUVIT_INCLUDE_DIRS "${LUV_SOURCE_DIR}/src" "${LUAJIT_INCLUDE_DIRS}")

# Lua tree: shim + luvit 2.18.1 deps -> <install>/resources/lua/luvit[/deps]
set(LUVIT_SHIM_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../resources/lua/luvit")
install(DIRECTORY "${LUVIT_SHIM_DIR}/" DESTINATION ${INSTALL_LUA_DIR}/luvit
        FILES_MATCHING PATTERN "*.lua" PATTERN "deps" EXCLUDE)
install(DIRECTORY "${LUVIT_DEPS_SOURCE_DIR}/" DESTINATION ${INSTALL_LUA_DIR}/luvit/deps
        FILES_MATCHING PATTERN "*.lua")
if(LUAJIT_DLL)
    install(FILES "${LUAJIT_DLL}" DESTINATION ${INSTALL_RUNTIME_DIR})
endif()
