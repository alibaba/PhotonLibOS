photon_add_test(test-extfs test.cpp)
# the test drives libext2fs itself, which photon_shared no longer propagates
photon_add_test(test-extfs-fsck test_fsck.cpp LIBS Photon::e2fs)
if(PHOTON_ENABLE_RESIZE)
    photon_add_test(test-extfs-resize test_resize.cpp DEFS PHOTON_ENABLE_RESIZE)
endif()
