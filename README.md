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

## Project Structure
- `src/`: Application source code.
- `boards/<board>.overlay`, `boards/<board>.conf`: per-board devicetree and configuration (the slot code arena).
- `prj.conf`: Project configuration.
- `CMakeLists.txt`: Build configuration, referencing sibling modules.
- `west.yml`: The dependency management configuration for the project.
