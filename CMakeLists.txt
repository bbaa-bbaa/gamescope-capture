cmake_minimum_required(VERSION 3.16)
project(gamescope-capture)

set(CMAKE_C_STANDARD 23)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

find_package(PkgConfig REQUIRED)

pkg_check_modules(GSTREAMER REQUIRED gstreamer-1.0)
include_directories(${GSTREAMER_INCLUDE_DIRS})
link_directories(${GSTREAMER_LIBRARY_DIRS})

pkg_check_modules(GST_APP REQUIRED gstreamer-app-1.0)
include_directories(${GST_APP_INCLUDE_DIRS})
link_directories(${GST_APP_LIBRARY_DIRS})

add_library(gamescope-capture STATIC gamescope-capture.c)
target_link_libraries(gamescope-capture PRIVATE ${GSTREAMER_LIBRARIES} ${GST_APP_LIBRARIES} pthread)
target_include_directories(gamescope-capture PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

if(BUILD_EXAMPLE)
add_executable(capture main.c)
target_link_libraries(capture gamescope-capture)
endif()