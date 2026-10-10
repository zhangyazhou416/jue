cmake_minimum_required(VERSION 3.17)

project(jue VERSION 3.0.0 LANGUAGES C CXX)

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
# ---- install rules: versioned shared libs, headers, CMake package ----
include(CMakePackageConfigHelpers)

install(DIRECTORY include/ DESTINATION include)

install(EXPORT jueTargets
    NAMESPACE jue::
    FILE jueTargets.cmake
    DESTINATION lib/cmake/jue)

configure_package_config_file(
    cmake/jueConfig.cmake.in
    jueConfig.cmake
    INSTALL_DESTINATION lib/cmake/jue)
write_basic_package_version_file(
    jueConfigVersion.cmake
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion)
install(FILES
    ${CMAKE_CURRENT_BINARY_DIR}/jueConfig.cmake
    ${CMAKE_CURRENT_BINARY_DIR}/jueConfigVersion.cmake
    DESTINATION lib/cmake/jue)
