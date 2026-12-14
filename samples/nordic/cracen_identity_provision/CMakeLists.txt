# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(cracen_identity_provision)

target_sources(app PRIVATE src/main.c)

# Result block at the start of RAM, the same address on every nRF54L SoC
zephyr_linker_sources(RAM_SECTIONS src/result.ld)

# Oberon SHA-256 for the challenge hash
target_link_libraries(app PRIVATE nrfxlib_crypto)
