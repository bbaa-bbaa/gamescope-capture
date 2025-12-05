cmake_minimum_required(VERSION 3.16)
project(gamescope-capture)

set(CMAKE_C_STANDARD 23)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Options
option(BUILD_EXAMPLE "Build example application" OFF)
option(BUILD_TEST "Build test application" OFF)
option(BUILD_TOOLS "Build additional tools" OFF)

find_package(PkgConfig REQUIRED)

# Dependencies
pkg_check_modules(PIPEWIRE REQUIRED libpipewire-0.3)
pkg_check_modules(SPA REQUIRED libspa-0.2)

if(BUILD_TOOLS)
  pkg_check_modules(MagickWand REQUIRED MagickWand)
endif()

add_library(gamescope-capture STATIC gamescope-capture.c)
target_compile_definitions(gamescope-capture PRIVATE
  -D_GNU_SOURCE
)
target_link_libraries(gamescope-capture PRIVATE 
  ${PIPEWIRE_LIBRARIES}
  ${SPA_LIBRARIES}
  pthread
)
if(BUILD_TEST)
  target_compile_options(gamescope-capture PRIVATE -fsanitize=thread -g)
  target_link_options(gamescope-capture PRIVATE -fsanitize=thread)
  message(STATUS "Building with ThreadSanitizer enabled for tests")
endif()
target_include_directories(gamescope-capture PRIVATE
  ${PIPEWIRE_INCLUDE_DIRS}
  ${SPA_INCLUDE_DIRS}
)
target_include_directories(gamescope-capture PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

# Example
if(BUILD_EXAMPLE)
add_executable(gamescope-capture-example example.c)
target_link_libraries(gamescope-capture-example gamescope-capture)
endif()

# Test
if(BUILD_TEST)
add_executable(gamescope-test test.c)
target_link_libraries(gamescope-test gamescope-capture)
target_compile_definitions(gamescope-test PRIVATE -D_GNU_SOURCE)
target_compile_options(gamescope-test PRIVATE -fsanitize=thread -g)
target_link_options(gamescope-test PRIVATE -fsanitize=thread)
endif()

# Tools
if(BUILD_TOOLS)
add_executable(gamescope-sixel gamescope-sixel.c)
target_link_libraries(gamescope-sixel gamescope-capture ${MagickWand_LIBRARIES} m)
target_include_directories(gamescope-sixel PRIVATE ${MagickWand_INCLUDE_DIRS})
target_compile_options(gamescope-sixel PRIVATE ${MagickWand_CFLAGS_OTHER})
target_compile_definitions(gamescope-sixel PRIVATE -D_GNU_SOURCE)
endif()
