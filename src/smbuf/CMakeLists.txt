set(libbuffer_src
    ipcbuf.cpp
    ipcio.cpp
    ipcutil.c
)

if(CUDAToolkit_FOUND)
    list(APPEND libbuffer_src ipcutil_cuda.cu)
endif()

add_library(juebuffer SHARED ${libbuffer_src})

if(CUDAToolkit_FOUND)
    target_link_libraries(juebuffer PRIVATE CUDA::cudart)
endif()

install(TARGETS juebuffer EXPORT jueTargets LIBRARY DESTINATION lib)
set_target_properties(juebuffer PROPERTIES
    VERSION ${PROJECT_VERSION}
    SOVERSION ${PROJECT_VERSION_MAJOR})
target_include_directories(juebuffer PUBLIC
    $<BUILD_INTERFACE:${CMAKE_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)
