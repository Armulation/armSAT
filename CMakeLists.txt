cmake_minimum_required(VERSION 3.13)
project(arqSAT C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_EXTENSIONS ON)
if(NOT CMAKE_BUILD_TYPE)
	set(CMAKE_BUILD_TYPE Release)
endif()
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
# Link-time optimisation where the compiler has it (calls between the chips' files get inlined).
option(ARQ_SAT_LTO "Link-time optimisation" ON)
include(CheckIPOSupported)
check_ipo_supported(RESULT ARQ_SAT_IPO OUTPUT ARQ_SAT_IPO_ERROR LANGUAGES C)
if(ARQ_SAT_IPO AND ARQ_SAT_LTO)
	set(CMAKE_INTERPROCEDURAL_OPTIMIZATION ON)
endif()
add_compile_options(-Wall -Wextra -Wno-unused-parameter -fno-stack-protector)

set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)

if(EXISTS ${CMAKE_SOURCE_DIR}/deps/libchdr/CMakeLists.txt)
	add_subdirectory(deps/libchdr EXCLUDE_FROM_ALL)
	set(ARQ_SAT_CHD chdr-static)
endif()

add_library(arq_sat STATIC
	src/cart.c
	src/cdb.c
	src/disc.c
	src/zsrc.c
	src/game.c
	src/m68k.c
	src/sat.c
	src/scsp.c
	src/scu.c
	src/scudsp_jit.c
	deps/libco/libco.c
	src/sh2.c
	src/sh2jit.c
	src/smpc.c
	src/state.c
	src/vdp1.c
	src/vdp1_gl.c
	src/vdp2.c
	src/vdp2_render.c
)
target_include_directories(arq_sat PUBLIC src)
find_package(Threads REQUIRED)
target_link_libraries(arq_sat PUBLIC ${ARQ_SAT_CHD} miniz m Threads::Threads ${CMAKE_DL_LIBS})
target_include_directories(arq_sat PRIVATE deps/libchdr/deps/miniz-3.1.1 deps/libco)
target_compile_options(arq_sat PRIVATE -O2)
set_target_properties(arq_sat PROPERTIES C_VISIBILITY_PRESET hidden)
# The SMPC, VDP1 and CD block coroutines fall through case labels on purpose (as in Mednafen).
set_source_files_properties(src/cdb.c PROPERTIES COMPILE_OPTIONS "-Wno-implicit-fallthrough;-Wno-type-limits;-Wno-sign-compare")
set_source_files_properties(src/smpc.c src/vdp1.c PROPERTIES COMPILE_OPTIONS -Wno-implicit-fallthrough)
set_source_files_properties(deps/libco/libco.c PROPERTIES COMPILE_OPTIONS -Wno-parentheses)

# The GPU renderer (src/vdp1_gl.c) draws with Arqulators' gfx, on Vulkan or GL. gfx comes from the arqulators
# submodule (git submodule update --init), and its shaders are compiled to SPIR-V, and to GLSL for GL, as it
# builds. gfx needs C++ for AMD's Vulkan Memory Allocator.
if(NOT EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/arqulators/cmake/gfx.cmake)
	message(FATAL_ERROR "The GPU renderer takes gfx from the arqulators submodule: git submodule update --init")
endif()
enable_language(CXX)
include(arqulators/cmake/gfx.cmake)
arqulators_gfx()
arqulators_spirv(arq_sat src/shaders/vdp1.vert src/shaders/vdp1.frag src/shaders/show.vert src/shaders/show.frag src/shaders/compose.vert
	src/shaders/compose.frag src/shaders/vdp1lines.comp src/shaders/vdp1points.vert src/shaders/vdp1points.frag src/shaders/vdp1resolve.frag)
# vdp1points.frag a second time as fetch_vdp1points.frag.h, reading the pixel it draws over (framebuffer fetch)
arqulators_spirv(arq_sat src/shaders/vdp1points.frag DEFINES FETCH PREFIX fetch_)
# The lines' stepping and resolve again as wide_*, keeping each pixel's word with its winner in 64 bits
# (Vulkan's 64-bit atomics, where the GPU has them)
arqulators_spirv(arq_sat src/shaders/vdp1lines.comp src/shaders/vdp1resolve.frag DEFINES WIDE PREFIX wide_)
target_link_libraries(arq_sat PUBLIC arqulators-gfx)
set(ARQ_SAT_LINKER_LANGUAGE CXX)

add_executable(satrun tests/satrun.c)
set_target_properties(satrun PROPERTIES LINKER_LANGUAGE ${ARQ_SAT_LINKER_LANGUAGE})
target_link_libraries(satrun arq_sat)

add_library(arq_sat_libretro SHARED libretro/libretro.c libretro/options.c)
target_include_directories(arq_sat_libretro PRIVATE libretro)
target_link_libraries(arq_sat_libretro arq_sat)
set_target_properties(arq_sat_libretro PROPERTIES PREFIX "" C_VISIBILITY_PRESET hidden LINKER_LANGUAGE ${ARQ_SAT_LINKER_LANGUAGE})

# arq_sat, the standalone app: Arqulators' (arqulators/app, the only part that needs the submodule)
# with the core linked in, named by app.cmake
option(ARQ_SAT_APP "Build arq_sat, the standalone SDL2 app" OFF)
if(ARQ_SAT_APP)
	add_subdirectory(arqulators)
	set(APP_VULKAN_ARGS VULKAN_INCLUDE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/arqulators/deps/vulkan/include)
	arqulators_app(arq_sat-app DESCRIPTOR ${CMAKE_CURRENT_SOURCE_DIR}/app.cmake
		SOURCES libretro/libretro.c app/hooks.c INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/libretro
		LIBS arq_sat arqulators-libretro ${APP_VULKAN_ARGS})
	set_target_properties(arq_sat-app PROPERTIES LINKER_LANGUAGE ${ARQ_SAT_LINKER_LANGUAGE})
endif()
