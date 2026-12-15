# gc2pc Game Boy / Game Boy Color converter (T99z85 gc2pc_gbc): builds the two programs Installer.ps1 -GbaQueue needs for a
# .gb / .gbc cartridge.
#
#   no GB_GEN_DIR:  gb_discover(.exe), the convert-time discovery program (it runs the game in the convert-time interpreter to
#                   find the code reached through pointers or copied into RAM; never part of a converted game).
#   GB_GEN_DIR=<dir with gb_files.txt from gbrecomp.py>:  gba.dll (gba.so on Linux), one converted Game Boy / Game Boy Color
#                   game: its translated code plus the hardware model (runtime/gb), with the same interface as a converted Game Boy
#                   Advance game (runtime/gba/gba_api.h), loaded by the Game Boy Player (runtime/hle/gbalib.c).  The interpreter is
#                   not in it.
cmake_minimum_required(VERSION 3.20)
project(gc2pc_gb C)

set(GB_RT "${CMAKE_CURRENT_SOURCE_DIR}/../../runtime/gb")
set(GB_HW gb_mem gb_io gb_ppu gb_apu)

if (MSVC)
  set(GB_OPT /O2 /W0 /bigobj /clang:-fno-strict-aliasing)
  set(GB_GEN_OPT /O1 /W0 /bigobj /clang:-fno-strict-aliasing)
else()
  set(GB_OPT -O2 -w -fno-strict-aliasing)
  set(GB_GEN_OPT -O1 -w -fno-strict-aliasing)
endif()

if (NOT GB_GEN_DIR)
  set(src "${CMAKE_CURRENT_SOURCE_DIR}/discover_main.c" "${GB_RT}/gb_interp.c")
  foreach (f ${GB_HW})
    list(APPEND src "${GB_RT}/${f}.c")
  endforeach()
  add_executable(gb_discover ${src})
  target_include_directories(gb_discover PRIVATE "${GB_RT}")
  target_compile_definitions(gb_discover PRIVATE _CRT_SECURE_NO_WARNINGS)
  target_compile_options(gb_discover PRIVATE ${GB_OPT})
  return()
endif()

file(STRINGS "${GB_GEN_DIR}/gb_files.txt" gen_names)
set(gen "")
foreach (n ${gen_names})
  list(APPEND gen "${GB_GEN_DIR}/${n}")
endforeach()
set_source_files_properties(${gen} PROPERTIES COMPILE_OPTIONS "${GB_GEN_OPT}")
set(rt "${GB_RT}/gb_xlat.c" "${GB_RT}/gb_dll.c")
foreach (f ${GB_HW})
  list(APPEND rt "${GB_RT}/${f}.c")
endforeach()
set_source_files_properties(${rt} PROPERTIES COMPILE_OPTIONS "${GB_OPT}")
add_library(gba SHARED ${gen} ${rt})
target_include_directories(gba PRIVATE "${GB_RT}")
target_compile_definitions(gba PRIVATE _CRT_SECURE_NO_WARNINGS)
set_target_properties(gba PROPERTIES PREFIX "" OUTPUT_NAME "gba" C_VISIBILITY_PRESET hidden)
