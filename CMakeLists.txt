cmake_minimum_required(VERSION 3.12)

project(jue, LANGUAGES C CXX)

include_directories(${CMAKE_SOURCE_DIR}/include)

find_package(CUDA QUIET)
if(CUDA_FOUND)
    enable_language(CUDA)
    set(CMAKE_CUDA_ARCHITECTURES 52;70;75;86)
    set(CMAKE_CUDA_SEPARABLE_COMPILATION ON)
    set(CMAKE_CUDA_FLAGS "${CMAKE_CUDA_FLAGS} -diag-suppress=2417 -diag-suppress=128")
    include_directories("${CUDA_INCLUDE_DIRS}")
    link_directories(${CUDA_TOOLKIT_ROOT_DIR}/lib64)
    add_definitions(-DHAVE_CUDA)
    message(STATUS "cuda version: " ${CUDA_VERSION_STRING})
endif()

add_subdirectory(src)