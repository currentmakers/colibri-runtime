# SPDX-License-Identifier: Apache-2.0
# The EEPROM store of Hakkas' retained values (src/hakkas/retain-store.c) on
# native_sim's simulated EEPROM: tests/retain-store/run.sh
cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(retain_store_test C)

set(RUNTIME ${CMAKE_CURRENT_SOURCE_DIR}/../..)
target_sources(app PRIVATE src/main.c ${RUNTIME}/src/hakkas/retain-store.c)
target_include_directories(app PRIVATE ${RUNTIME}/include ${RUNTIME}/../hakkas/src)
