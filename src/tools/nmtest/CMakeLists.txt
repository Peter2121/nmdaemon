cmake_minimum_required(VERSION 3.20)

project(nmtest)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(sockpp REQUIRED)

# nmjsonconst.h (nmdaemon's own JSON field-name constants): look in-tree
# first (../.. from here is the repo's src/ directory), then let CMake fall
# back to its own default system search paths (e.g. /usr/local/include)
# combined with PATH_SUFFIXES below - covers an installed
# <prefix>/include/nmdaemon/nmjsonconst.h without hardcoding the prefix.
find_path(NMDAEMON_INCLUDE_DIR
    NAMES nmjsonconst.h
    PATHS ${CMAKE_CURRENT_SOURCE_DIR}/../..
    PATH_SUFFIXES nmdaemon
    DOC "Directory containing nmdaemon's nmjsonconst.h (in-tree src/, or an installed <prefix>/include/nmdaemon)"
)
if(NOT NMDAEMON_INCLUDE_DIR)
    message(FATAL_ERROR "Cannot find nmjsonconst.h - expected either in-tree at ${CMAKE_CURRENT_SOURCE_DIR}/../../nmjsonconst.h or installed at <prefix>/include/nmdaemon/nmjsonconst.h (run nmdaemon's own 'install' target first)")
endif()
message(STATUS "nmtest: using nmjsonconst.h from ${NMDAEMON_INCLUDE_DIR}")

add_executable(nmtest
    nmtest.cpp
    nmclient.cpp
    notificationlistener.cpp
    )
target_include_directories(nmtest PRIVATE ../../json ${NMDAEMON_INCLUDE_DIR})
target_link_libraries(nmtest Sockpp::sockpp-static)
