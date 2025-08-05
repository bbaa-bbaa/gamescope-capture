cmake_minimum_required(VERSION 3.16)
project(gamescope-capture)

set(CMAKE_C_STANDARD 23)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

find_package(PkgConfig REQUIRED)
pkg_check_modules(PIPEWIRE REQUIRED libpipewire-0.3)
pkg_check_modules(SPA REQUIRED libspa-0.2)

add_library(gamescope-capture STATIC gamescope-capture.c)
target_compile_definitions(gamescope-capture PRIVATE
  -D_GNU_SOURCE
)
target_link_libraries(gamescope-capture PRIVATE 
  ${PIPEWIRE_LIBRARIES}
  ${SPA_LIBRARIES}
  pthread
)
target_include_directories(gamescope-capture PRIVATE
  ${PIPEWIRE_INCLUDE_DIRS}
  ${SPA_INCLUDE_DIRS}
  ${CMAKE_CURRENT_BINARY_DIR}
)
target_include_directories(gamescope-capture PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

if(BUILD_EXAMPLE)
add_executable(capture main.c)
target_link_libraries(capture gamescope-capture)
endif()

if(BUILD_TEST)
add_executable(test test.c)
target_link_libraries(test gamescope-capture)
target_compile_definitions(test PRIVATE
  -D_GNU_SOURCE
)
endif()
