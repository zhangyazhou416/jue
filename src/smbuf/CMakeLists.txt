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

install(TARGETS juebuffer LIBRARY DESTINATION lib)