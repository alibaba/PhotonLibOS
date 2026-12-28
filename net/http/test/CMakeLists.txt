include_directories(${CMAKE_SOURCE_DIR}/include)
link_directories(${CMAKE_LIBRARY_OUTPUT_DIRECTORY})
add_definitions(-w)

add_executable(client_perf client_perf.cpp)
target_link_libraries(client_perf PRIVATE photon_shared ${testing_libs})

add_executable(server_perf server_perf.cpp)
target_link_libraries(server_perf PRIVATE photon_shared ${testing_libs})

add_executable(pure_libcurl pure_libcurl.cpp)
target_link_libraries(pure_libcurl PRIVATE photon_shared ${testing_libs})

add_executable(client_function_test client_function_test.cpp)
target_link_libraries(client_function_test PRIVATE photon_shared ${testing_libs})
add_test(NAME client_function_test COMMAND $<TARGET_FILE:client_function_test>)

add_executable(server_function_test server_function_test.cpp)
target_link_libraries(server_function_test PRIVATE photon_shared ${testing_libs})
add_test(NAME server_function_test COMMAND $<TARGET_FILE:server_function_test>)

add_executable(cookie_jar_test cookie_jar_test.cpp)
target_link_libraries(cookie_jar_test PRIVATE photon_shared ${testing_libs})
add_test(NAME cookie_jar_test COMMAND $<TARGET_FILE:cookie_jar_test>)

add_executable(headers_test headers_test.cpp)
target_link_libraries(headers_test PRIVATE photon_shared ${testing_libs})
add_test(NAME headers_test COMMAND $<TARGET_FILE:headers_test>)

add_executable(client_tls_test client_tls_test.cpp)
<<<<<<< HEAD
target_link_libraries(client_tls_test PRIVATE photon_shared ${testing_libs})
=======
target_include_directories(client_tls_test PRIVATE ${OPENSSL_INCLUDE_DIRS})
target_link_libraries(client_tls_test PRIVATE photon_shared ${testing_libs} ${OPENSSL_LIBRARIES})
>>>>>>> 9e7205d ([Backport][0.9 to 0.8] | | build: link the shared library's dependencies privately (#1859) (#1861) (#1872) (#1876) (#1882))
add_test(NAME client_tls_test COMMAND $<TARGET_FILE:client_tls_test>)
