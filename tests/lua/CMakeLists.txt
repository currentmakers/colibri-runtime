# SPDX-License-Identifier: Apache-2.0
# The Lua scripts' publish(), subscribe() and event() (src/lua/lua.c) with the
# event system, on native_sim: tests/lua/run.sh
cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(lua_test C)

generate_inc_file_for_target(app ${CMAKE_CURRENT_SOURCE_DIR}/../../samples/loopback/loopback.lua
        ${ZEPHYR_BINARY_DIR}/include/generated/loopback.lua.inc)

set(RUNTIME ${CMAKE_CURRENT_SOURCE_DIR}/../..)
file(GLOB LUA ${RUNTIME}/lua/*.c)
target_sources(app PRIVATE src/main.c ${LUA} ${RUNTIME}/lua/helper/luaHeap.c
        ${RUNTIME}/src/events/events.c ${RUNTIME}/src/slots/channels.c)
target_include_directories(app PRIVATE ${RUNTIME}/include ${RUNTIME}/lua)
