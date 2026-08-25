# test_write / test_read are a paired shared-memory ring buffer demo.
# They connect to blocks created by dada_db, so run `dada_db` first.

add_executable(test_write test_write.cpp)
target_link_libraries(test_write PRIVATE jueclients)

add_executable(test_read test_read.cpp)
target_link_libraries(test_read PRIVATE jueclients)
