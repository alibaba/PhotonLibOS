<<<<<<< HEAD
add_executable(test-extfs test.cpp)
target_link_libraries(test-extfs PRIVATE photon_shared)
add_test(NAME test-extfs COMMAND $<TARGET_FILE:test-extfs>)

add_executable(test-extfs-fsck test_fsck.cpp)
target_link_libraries(test-extfs-fsck PRIVATE photon_shared)
add_test(NAME test-extfs-fsck COMMAND $<TARGET_FILE:test-extfs-fsck>)

=======
photon_add_test(test-extfs test.cpp)
# the test drives libext2fs itself, which photon_shared no longer propagates
photon_add_test(test-extfs-fsck test_fsck.cpp LIBS Photon::e2fs)
>>>>>>> df773ed (build: link the shared library's dependencies privately (#1859) (#1861))
if(PHOTON_ENABLE_RESIZE)
    add_executable(test-extfs-resize test_resize.cpp)
    target_link_libraries(test-extfs-resize PRIVATE photon_shared)
    target_compile_definitions(test-extfs-resize PRIVATE PHOTON_ENABLE_RESIZE)
    add_test(NAME test-extfs-resize COMMAND $<TARGET_FILE:test-extfs-resize>)
endif()
