set(TEST_WORKING_DIR ${CMAKE_CURRENT_SOURCE_DIR}/)
add_definitions(-DDATA_DIR=${TEST_WORKING_DIR})

add_executable(test-checksum test_checksum.cpp)
target_link_libraries(test-checksum PRIVATE photon_shared)
<<<<<<< HEAD
add_test(NAME test-checksum COMMAND $<TARGET_FILE:test-checksum>)
=======
add_test(NAME test-checksum COMMAND $<TARGET_FILE:test-checksum>)

add_executable(test-digest test_digest.cpp)
target_include_directories(test-digest PRIVATE ${OPENSSL_INCLUDE_DIRS})
target_link_libraries(test-digest PRIVATE photon_shared ${OPENSSL_LIBRARIES})
add_test(NAME test-digest COMMAND $<TARGET_FILE:test-digest>)
>>>>>>> b89595b ([Backport][0.10 to 0.9] | build: link the shared library's dependencies privately (#1859) (#1861) (#1872))
