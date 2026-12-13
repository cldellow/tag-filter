cmake_minimum_required(VERSION 3.16)
project(tag-filter CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

find_path(PROTOZERO_INCLUDE_DIR protozero/pbf_reader.hpp REQUIRED)
find_path(LIBDEFLATE_INCLUDE_DIR libdeflate.h REQUIRED)
find_library(LIBDEFLATE_LIBRARY deflate REQUIRED)
find_package(Threads REQUIRED)

add_executable(tag-filter src/tag-filter.cpp)
target_include_directories(tag-filter SYSTEM PRIVATE ${PROTOZERO_INCLUDE_DIR} ${LIBDEFLATE_INCLUDE_DIR})
target_compile_options(tag-filter PRIVATE -Wall -Wextra -pedantic)
target_link_libraries(tag-filter PRIVATE ${LIBDEFLATE_LIBRARY} Threads::Threads)
install(TARGETS tag-filter)
