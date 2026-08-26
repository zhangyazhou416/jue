cmake_minimum_required(VERSION 3.17)

project(jue, LANGUAGES C CXX)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

include_directories(${CMAKE_SOURCE_DIR}/include)
include_directories(${CMAKE_SOURCE_DIR}/3rdparty/pybind11/include)

find_package(CUDAToolkit QUIET)

if(CUDAToolkit_FOUND)
    enable_language(CUDA)
    set(CMAKE_CUDA_ARCHITECTURES native)
    set(CMAKE_CUDA_SEPARABLE_COMPILATION ON)
    set(CMAKE_CUDA_FLAGS "${CMAKE_CUDA_FLAGS} -diag-suppress=2417 -diag-suppress=128")
    include_directories("${CUDAToolkit_INCLUDE_DIRS}")
    link_directories(${CUDAToolkit_LIBRARY_DIR})
    add_definitions(-DHAVE_CUDA)
    message(STATUS "cuda version: " ${CUDAToolkit_VERSION})
endif()

enable_testing()

add_subdirectory(src)
add_subdirectory(apps)
add_subdirectory(test)