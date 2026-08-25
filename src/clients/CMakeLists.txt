set(libclients_src

    asciiheader.cpp

    # client.cpp
    # readclient.cpp
    # viewclient.cpp
    # writeclient.cpp
    datablock.cpp
    blockwrite.cpp
    blockread.cpp
    blockview.cpp
)

add_library(jueclients SHARED ${libclients_src})
target_link_libraries(jueclients PUBLIC juebuffer)

install(TARGETS jueclients LIBRARY DESTINATION lib)