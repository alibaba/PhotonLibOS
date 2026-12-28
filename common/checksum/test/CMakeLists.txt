include_directories(${CMAKE_SOURCE_DIR}/include)
link_directories(${CMAKE_LIBRARY_OUTPUT_DIRECTORY})
SET(TEST_WORKING_DIR ${CMAKE_CURRENT_SOURCE_DIR}/)
ADD_DEFINITIONS(-w -DDATA_DIR=${TEST_WORKING_DIR})

add_executable(test-checksum test_checksum.cpp)
<<<<<<< HEAD
target_link_libraries(test-checksum PRIVATE photon_shared ${testing_libs})
add_test(NAME test-checksum COMMAND $<TARGET_FILE:test-checksum>)
=======
target_link_libraries(test-checksum PRIVATE photon_shared)
add_test(NAME test-checksum COMMAND $<TARGET_FILE:test-checksum>)
>>>>>>> 9e7205d ([Backport][0.9 to 0.8] | | build: link the shared library's dependencies privately (#1859) (#1861) (#1872) (#1876) (#1882))
