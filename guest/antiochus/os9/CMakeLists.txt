# SPDX-License-Identifier: GPL-2.0-or-later
cmake_minimum_required(VERSION 3.9)
project(Antiochus9 C)
if(NOT CMAKE_SYSTEM_NAME STREQUAL "RetroPPC")
    message(FATAL_ERROR "RetroPPC required")
endif()
add_application(Antiochus9 main.c gl.c rave.c glide.c pixels.c pharos.c pharos_ref.c voyage.c size.r CREATOR AnG9)
target_compile_options(Antiochus9 PRIVATE -std=gnu99 -O2 -Wall -Wextra -Werror -mcpu=750 -fno-fast-math -ffp-contract=off)
target_link_libraries(Antiochus9 m)
