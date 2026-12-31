# SPDX-License-Identifier: BSD-2-Clause
cmake_minimum_required(VERSION 3.20)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(controller)
set(CONTROLLER_VERSION "0.1" CACHE STRING "printed by the command `version`")
target_sources(app PRIVATE src/main.c src/power.c src/board.c src/health.c src/flash.c src/console.c)
target_sources_ifdef(CONFIG_BOARD_NATIVE_SIM app PRIVATE src/sim.c)
target_compile_definitions(app PRIVATE CONTROLLER_VERSION="${CONTROLLER_VERSION}")
