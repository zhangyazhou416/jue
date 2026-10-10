# test_write / test_read are a paired shared-memory ring buffer demo.
# They connect to blocks created by dada_db, so run `dada_db` first.

add_executable(test_write test_write.cpp)
target_link_libraries(test_write PRIVATE jueclients)

add_executable(test_read test_read.cpp)
target_link_libraries(test_read PRIVATE jueclients)

# Self-contained regression tests: create their own rings on per-run keys,
# no running dada_db needed.
add_executable(test_ipcbuf_blocking test_ipcbuf_blocking.cpp)
target_link_libraries(test_ipcbuf_blocking PRIVATE juebuffer)
add_test(NAME ipcbuf_blocking COMMAND test_ipcbuf_blocking)

# Crash-safety / corruption / drop-policy regression tests.
add_executable(test_crash_safety test_crash_safety.cpp)
target_link_libraries(test_crash_safety PRIVATE juebuffer)
add_test(NAME crash_safety COMMAND test_crash_safety)
