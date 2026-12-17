photon_add_test(test-ecosystem test.cpp test_simple_dom.cpp test_redis.cpp test_oss_custom_headers.cpp)
photon_add_test(test-oss-resolve-ip test_oss_resolve_ip.cpp)
photon_add_test(test-oss test_oss.cpp LIBS Photon::gflags)
<<<<<<< HEAD
=======
photon_add_test(test-aliyun-credentials test.cpp test_aliyun_credentials.cpp)
photon_add_test(test-mns test.cpp test_mns.cpp LIBS Photon::openssl)
>>>>>>> e87256e (fix(kqueue): avoid timed waits during zero-timeout I/O polls (#1828))
