/* Added to the SDK's linker script: stop the build if the firmware would run
 * into the filesystem, which would erase part of it on the first write.
 * src/CMakeLists.txt sets __picoos_fs_start to where the filesystem begins. */
ASSERT(__flash_binary_end <= __picoos_fs_start,
       "picoOS: the firmware is too big; it overlaps the filesystem in flash")
