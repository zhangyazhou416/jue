set(libbuffer_src
    ipcbuf.c
    ipcio.c
    ipcutil.c
)

if(CUDA_FOUND)
    list(APPEND libbuffer_src ipcutil_cuda.cu)
endif()

add_library(juebuffer SHARED ${libbuffer_src})

install(TARGETS juebuffer LIBRARY DESTINATION lib)