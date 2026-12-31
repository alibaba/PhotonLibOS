# signalfd and fork are Linux-only kernel features. Skip these tests on
# macOS and Windows.
if (LINUX)
    photon_add_test(test-epoll test-epoll.cpp)
    photon_add_test(test-epoll-ng test-epoll.cpp DEFS TEST_ENGINE_EPOLL_NG=on)
    photon_add_test(signalfdtest signalfdtest.cpp)
    photon_add_test(signalfdboom signalfdboom.cpp)
    photon_add_test(test-fork test-fork.cpp
        DEFS $<$<BOOL:${PHOTON_ENABLE_URING}>:PHOTON_URING=on>)
endif ()

# test-syncio (POSIX AIO) and test-iouring are Linux-only. Skip on macOS
# (no libaio, no io_uring) and Windows (neither).
if (LINUX)
    photon_add_test(test-syncio test-syncio.cpp)
    # PHOTON_URING reaches photon_obj alone, so a test that calls an iouring_*
    # entry point needs it too -- same as test-fork above.
    photon_add_test(test-iouring test-iouring.cpp
        DEFS $<$<BOOL:${PHOTON_ENABLE_URING}>:PHOTON_URING=on>)
    photon_add_test(test-iouring-uaf test-iouring-uaf.cpp)
    if (PHOTON_ENABLE_URING)
        target_link_libraries(test-iouring PRIVATE Photon::uring)
        target_compile_definitions(test-iouring PRIVATE PHOTON_URING=on)
    endif ()
endif ()

if (PHOTON_ENABLE_SPDK)
    photon_add_test(test-spdkbdev test-spdkbdev.cpp)
    photon_add_test(test-spdknvme test-spdknvme.cpp)
endif()
