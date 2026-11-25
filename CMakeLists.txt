cmake_minimum_required(VERSION 3.13)
project(armSAT C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_EXTENSIONS ON)
if(NOT CMAKE_BUILD_TYPE)
	set(CMAKE_BUILD_TYPE Release)
endif()
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
add_compile_options(-Wall -Wextra -Wno-unused-parameter)

set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)

if(EXISTS ${CMAKE_SOURCE_DIR}/deps/libchdr/CMakeLists.txt)
	add_subdirectory(deps/libchdr EXCLUDE_FROM_ALL)
	set(ARMSAT_CHD chdr-static)
endif()

add_library(armsat STATIC
	src/cart.c
	src/cdb.c
	src/disc.c
	src/game.c
	src/m68k.c
	src/sat.c
	src/scsp.c
	src/scu.c
	src/sh2.c
	src/smpc.c
	src/state.c
	src/vdp1.c
	src/vdp2.c
	src/vdp2_render.c
)
target_include_directories(armsat PUBLIC src)
find_package(Threads REQUIRED)
target_link_libraries(armsat PUBLIC ${ARMSAT_CHD} m Threads::Threads)
target_compile_options(armsat PRIVATE -O2)
set_target_properties(armsat PROPERTIES C_VISIBILITY_PRESET hidden)
# The SMPC, VDP1 and CD block coroutines fall through case labels on purpose (as in Mednafen).
set_source_files_properties(src/cdb.c PROPERTIES COMPILE_OPTIONS "-Wno-implicit-fallthrough;-Wno-type-limits;-Wno-sign-compare")
set_source_files_properties(src/smpc.c src/vdp1.c PROPERTIES COMPILE_OPTIONS -Wno-implicit-fallthrough)

add_executable(satrun tests/satrun.c)
target_link_libraries(satrun armsat)

add_library(armsat_libretro SHARED libretro/libretro.c)
target_include_directories(armsat_libretro PRIVATE libretro)
target_link_libraries(armsat_libretro armsat)
set_target_properties(armsat_libretro PROPERTIES PREFIX "" C_VISIBILITY_PRESET hidden)
