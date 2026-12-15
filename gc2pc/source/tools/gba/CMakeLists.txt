# gc2pc Game Boy Advance converter (T99z82 gc2pc_gbabuild): builds the two programs Installer.ps1 -Gba needs.
#
#   no GBA_GEN_DIR:  gba_discover(.exe), the convert-time discovery program (it runs the game in the convert-time interpreter to
#                    find the code that is reached through pointers or copied into RAM; never part of a converted game).
#   GBA_GEN_DIR=<dir with gba_files.txt from gbarecomp.py>:  gba.dll (gba.so on Linux), one converted Game Boy Advance game: its
#                    translated code plus the hardware model (runtime/gba), loaded by the Game Boy Player (runtime/hle/gbalib.c).
#                    The interpreter is not in it.
cmake_minimum_required(VERSION 3.20)
project(gc2pc_gba C)

set(GBA_RT "${CMAKE_CURRENT_SOURCE_DIR}/../../runtime/gba")
set(GBA_HW gba_mem gba_io gba_ppu gba_save gba_apu gba_cpu)

if (MSVC)
  set(GBA_OPT /O2 /W0 /bigobj /clang:-fno-strict-aliasing)
  set(GBA_GEN_OPT /O1 /W0 /bigobj /clang:-fno-strict-aliasing)   # the generated files are large: -O1 keeps the compile time down
else()
  set(GBA_OPT -O2 -w -fno-strict-aliasing)
  set(GBA_GEN_OPT -O1 -w -fno-strict-aliasing)
endif()

if (NOT GBA_GEN_DIR)
  set(src "${CMAKE_CURRENT_SOURCE_DIR}/discover_main.c" "${GBA_RT}/gba_interp.c")
  foreach (f ${GBA_HW})
    list(APPEND src "${GBA_RT}/${f}.c")
  endforeach()
  add_executable(gba_discover ${src})
  target_include_directories(gba_discover PRIVATE "${GBA_RT}")
  target_compile_definitions(gba_discover PRIVATE GBA_DISCOVER _CRT_SECURE_NO_WARNINGS)
  target_compile_options(gba_discover PRIVATE ${GBA_OPT})
  if (NOT WIN32)
    target_link_libraries(gba_discover m)
  endif()
  return()
endif()

# the converted game: the file list written by gbarecomp.py (files left over from an older conversion are not used)
file(STRINGS "${GBA_GEN_DIR}/gba_files.txt" gen_names)
set(gen "")
foreach (n ${gen_names})
  list(APPEND gen "${GBA_GEN_DIR}/${n}")
endforeach()
set_source_files_properties(${gen} PROPERTIES COMPILE_OPTIONS "${GBA_GEN_OPT}")
set(rt "${GBA_RT}/gba_xlat.c" "${GBA_RT}/gba_dll.c")
foreach (f ${GBA_HW})
  list(APPEND rt "${GBA_RT}/${f}.c")
endforeach()
set_source_files_properties(${rt} PROPERTIES COMPILE_OPTIONS "${GBA_OPT}")
add_library(gba SHARED ${gen} ${rt})
target_include_directories(gba PRIVATE "${GBA_RT}")
target_compile_definitions(gba PRIVATE _CRT_SECURE_NO_WARNINGS)
set_target_properties(gba PROPERTIES PREFIX "" OUTPUT_NAME "gba" C_VISIBILITY_PRESET hidden)
if (NOT WIN32)
  target_link_libraries(gba m)
endif()
