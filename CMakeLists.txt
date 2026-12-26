cmake_minimum_required(VERSION 3.20.0)

set(ZEPHYR_TOOLCHAIN_VARIANT zephyr CACHE STRING "Zephyr toolchain variant")

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE} )
project(colibri_runtime C CXX ASM)

target_include_directories(app PRIVATE
        lua/
        include/
)

target_sources(app PRIVATE
        src/main.c
        src/boot/environment.c
        src/boot/error-handling.c
        src/boot/initialization.c
        src/events/events.c
        src/fs/fs_callback.c
        src/fs/nvs.c
        src/leds/neopixels.c
        src/leds/leds.c
        src/lua/load-lua.c
        src/lua/lua.c
        src/management/eeprom.c
        src/management/fs-ops.c
        src/management/io-test.c
        src/slots/channels.c
        src/slots/code-arena.c
        src/slots/host-api.c
        src/slots/slots.c
        src/slots/slotcount.c
        src/slots/i2c.c
        src/slots/spi.c
        src/string/strings.c
        src/timing/timing.c
        src/tasks/io-subsystem.c
        src/tasks/rgb-updater.c
        src/tasks/supervisor.c
        src/usb/usb.c

        lua/lapi.c
        lua/lbaselib.c
        lua/lctype.c
        lua/ldo.c
        lua/lfunc.c
        lua/linit.c
        lua/lmathlib.c
        lua/lobject.c
        lua/lparser.c
        lua/lstring.c
        lua/ltable.c
        lua/ltm.c
        lua/lvm.c
        lua/lauxlib.c
        lua/lcode.c
        lua/ldebug.c
        lua/ldump.c
        lua/lgc.c
        lua/llex.c
        lua/lmem.c
        lua/lopcodes.c
        lua/lstate.c
        lua/lstrlib.c
        lua/ltablib.c
        lua/lundump.c
        lua/lzio.c
        lua/helper/luaHeap.c
)

# Modbus RTU needs a zephyr,modbus-serial node (prj.conf, task T5.6).
target_sources_ifdef(CONFIG_MODBUS app PRIVATE src/modbus/modbus.c)

# The Hakkas engine host (the hakkas Zephyr module, CONFIG_HAKKAS).
target_sources_ifdef(CONFIG_HAKKAS app PRIVATE src/hakkas/hakkas-host.c src/hakkas/hakkas-environment.c
        src/hakkas/retain-store.c)

# Modbus remote I/O through RS485U modules (colibri-manifest/modbus-remote-io.md).
# It parses its descriptors with the cJSON that the Hakkas module compiles,
# with Hakkas' definitions (hakkas/cmake/HakkasSources.cmake), and talks to
# the module's co-processor with the protocol in colibri-drivers/include.
# tests/modbus/ runs the portable part on a PC.
if(CONFIG_HAKKAS)
  if(DEFINED ZEPHYR_HAKKAS_MODULE_DIR)
    set(COLIBRI_HAKKAS_DIR ${ZEPHYR_HAKKAS_MODULE_DIR})
  else()
    set(COLIBRI_HAKKAS_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../hakkas)
  endif()
  target_sources(app PRIVATE
          src/modbus/site.c
          src/modbus/remote-io.c
          src/modbus/remote-io-zephyr.c
  )
  target_include_directories(app PRIVATE
          ${COLIBRI_HAKKAS_DIR}/third_party/cjson
          ${CMAKE_CURRENT_SOURCE_DIR}/../colibri-drivers/include
  )
  target_compile_definitions(app PRIVATE COLIBRI_REMOTE_IO=1 CJSON_NESTING_LIMIT=32)
endif()

target_link_libraries(app PUBLIC m)

# TODO: Build of Colibri SDK, for creating I/O module drivers.
#
# For now, that is symlinked into colibri-drivers

