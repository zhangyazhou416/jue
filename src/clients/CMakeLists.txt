set(libclients_src
    asciiheader.cpp
    datablock.cpp
    blockwrite.cpp
    blockread.cpp
    blockview.cpp
)

add_library(jueclients SHARED ${libclients_src})
target_link_libraries(jueclients PUBLIC juebuffer)

install(TARGETS jueclients EXPORT jueTargets LIBRARY DESTINATION lib)
set_target_properties(jueclients PROPERTIES
    VERSION ${PROJECT_VERSION}
    SOVERSION ${PROJECT_VERSION_MAJOR})
