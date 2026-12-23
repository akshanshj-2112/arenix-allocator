cmake_minimum_required(VERSION 3.16)
project(arenix_region_alloc LANGUAGES C)

add_library(region_alloc STATIC
    src/region_alloc.c
)

set_target_properties(region_alloc PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
)

if(DEFINED RA_INCLUDE_DIR)
    target_include_directories(region_alloc PRIVATE "${RA_INCLUDE_DIR}")
else()
    target_include_directories(region_alloc PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/arenix/include")
endif()

target_compile_options(region_alloc PRIVATE -Wall -Wextra)
