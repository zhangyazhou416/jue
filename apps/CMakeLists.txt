add_executable(dada_db dada_db.cpp)
target_link_libraries(dada_db juebuffer)

add_executable(dada_monitor dada_monitor.cpp)
target_link_libraries(dada_monitor juebuffer)

add_executable(dada_cleanup dada_cleanup.cpp)
target_link_libraries(dada_cleanup juebuffer)

add_executable(dada_header dada_header.cpp)
target_link_libraries(dada_header juebuffer)

add_executable(dada_speed dada_speed.cpp)
target_link_libraries(dada_speed jueclients)

install(TARGETS dada_db dada_monitor dada_cleanup dada_header dada_speed
        RUNTIME DESTINATION bin)
