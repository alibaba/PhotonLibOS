add_executable(test-tls test.cpp)
target_include_directories(test-tls PRIVATE ${OPENSSL_INCLUDE_DIRS})
target_link_libraries(test-tls PRIVATE photon_shared ${OPENSSL_LIBRARIES})
add_test(NAME test-tls COMMAND $<TARGET_FILE:test-tls>)

if (PHOTON_ENABLE_SASL AND (NOT (APPLE AND (${ARCH} STREQUAL arm64))))
    add_executable(test-sasl test-sasl.cpp)
    target_include_directories(test-sasl PRIVATE ${GSASL_INCLUDE_DIRS})
    target_link_libraries(test-sasl PRIVATE photon_shared ${GSASL_LIBRARIES})
    add_test(NAME test-sasl COMMAND $<TARGET_FILE:test-sasl>)
endif ()

