add_executable(test-extfs test.cpp)
target_link_libraries(test-extfs PRIVATE photon_shared)

<<<<<<< HEAD
add_test(NAME test-extfs COMMAND $<TARGET_FILE:test-extfs>)

=======
# the test drives libext2fs itself, which photon_shared no longer propagates
add_executable(test-extfs-fsck test_fsck.cpp)
target_include_directories(test-extfs-fsck PRIVATE ${E2FS_INCLUDE_DIRS})
target_link_libraries(test-extfs-fsck PRIVATE photon_shared ${E2FS_LIBRARIES})
add_test(NAME test-extfs-fsck COMMAND $<TARGET_FILE:test-extfs-fsck>)
>>>>>>> b89595b ([Backport][0.10 to 0.9] | build: link the shared library's dependencies privately (#1859) (#1861) (#1872))
if(PHOTON_ENABLE_RESIZE)
    add_executable(test-extfs-resize test_resize.cpp)
    target_link_libraries(test-extfs-resize PRIVATE photon_shared)
    target_compile_definitions(test-extfs-resize PRIVATE PHOTON_ENABLE_RESIZE)
    add_test(NAME test-extfs-resize COMMAND $<TARGET_FILE:test-extfs-resize>)
endif()
