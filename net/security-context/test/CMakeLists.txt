include_directories(${CMAKE_SOURCE_DIR}/include)
link_directories(${CMAKE_LIBRARY_OUTPUT_DIRECTORY})
add_definitions(-w)

add_executable(test-tls test.cpp)
target_link_libraries(test-tls PRIVATE photon_shared ${testing_libs})
add_test(NAME test-tls COMMAND $<TARGET_FILE:test-tls>)

if (PHOTON_ENABLE_SASL AND (NOT (APPLE AND (${ARCH} STREQUAL arm64))))
    add_executable(test-sasl test-sasl.cpp)
<<<<<<< HEAD
    target_link_libraries(test-sasl PRIVATE photon_shared ${testing_libs})
=======
    target_include_directories(test-sasl PRIVATE ${GSASL_INCLUDE_DIRS})
    target_link_libraries(test-sasl PRIVATE photon_shared ${GSASL_LIBRARIES})
>>>>>>> 9e7205d ([Backport][0.9 to 0.8] | | build: link the shared library's dependencies privately (#1859) (#1861) (#1872) (#1876) (#1882))
    add_test(NAME test-sasl COMMAND $<TARGET_FILE:test-sasl>)
endif ()

