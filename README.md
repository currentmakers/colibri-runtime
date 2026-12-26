# Colibri Runtime

The Colibri Runtime is part of the software platform for the Colibri family of products to run user applications
in Web Assembly and allow for I/O module drivers to be dynamically loaded and managed at boot time. It provides
a flexible and modular framework for developing and deploying applications on Colibri and associated ecosystem.

## Build Instructions

Targets: Colibri MCU6 (STM32H735), with MCU2 (STM32H562) and MCU7 (RP2350) to come. On the bench (MCU6 on
Colibri 8 rev B with the carrier flash removed), from the workspace root:
```bash
west build -p -b colibri_mcu6 --shield "colibri_carrier colibri_carrier_noflash colibri_comm_ethernet" colibri-runtime
```

## Lua scripts

A script's functions (`src/lua/lua.c`); `events` has the event types (`events.OUTPUT`, `events.MEASURED_VALUE`, …):

- `publish(type, parameter, value [, slot])`: with a slot, an event to the I/O module there, IO1–IO7:
  `publish(events.OUTPUT, 2, 5.5, 6)` sets output 2 of the module in IO6 to 5.5. Without one, an event of the
  controller itself, with an integer value: `publish(events.RGB_SET, 0, 4)`.
- `subscribe(type, parameter [, slot])`: with a slot, only the module's events there; without one, every slot's. Returns
  what `unsubscribe` takes.
- `event(type, parameter, value, slot)`, which the script defines: called with each event subscribed to. `slot` is `nil`
  for an event that is not a module's.

A module's values are in the unit of the channel (volts, °C), or `true`/`false`, converted as its descriptor says
(`colibri-sdk/module-descriptor.md`). For an output, `1` and `0` do for `true` and `false`.

Hakkas and Lua do not know of each other's outputs: if both write to one, the last value stands.

The channels of Modbus devices behind an RS485U are not in its descriptor: a script gets and sends them as numbers
(`f32`) only.

Samples: `samples/`. Tests, on a PC: `tests/lua/run.sh`.

## Project Structure
- `src/`: Application source code.
- `boards/<board>.overlay`, `boards/<board>.conf`: per-board devicetree and configuration (the slot code arena).
- `prj.conf`: Project configuration.
- `CMakeLists.txt`: Build configuration, referencing sibling modules.
- `west.yml`: The dependency management configuration for the project.
