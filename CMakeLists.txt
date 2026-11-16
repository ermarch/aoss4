cmake_minimum_required(VERSION 3.10)
project(aoss4 VERSION 4.0 LANGUAGES C)

# Set C standard if needed
set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)

include_directories("${CMAKE_SOURCE_DIR}/src"
  "${CMAKE_SROUCE_DIR}/include"
  include
  src 
)

# --- Dependencies ---

# Find ALSA (equivalent to -lasound)
find_package(PkgConfig REQUIRED)
pkg_check_modules(alsa REQUIRED IMPORTED_TARGET alsa)

# --- Libraries ---

# libalsatoss4 (corresponds to libalsatoss_la in your Makefile.am)
add_library(alsatoss4 SHARED src/pcm.c src/mixer.c src/midi.c)
target_link_libraries(alsatoss4 PRIVATE ${ALSA_LIBRARIES})
target_include_directories(alsatoss4 PRIVATE ${ALSA_INCLUDE_DIRS})

# libaoss4 (corresponds to libaoss_la in your Makefile.am)
add_library(aoss4 SHARED src/alsa-oss4.c)
# ${CMAKE_DL_LIBS} is the portable way to handle -ldl
target_link_libraries(aoss4 PRIVATE ${CMAKE_DL_LIBS} alsatoss4)

# --- Installation ---

# Install libraries
install(TARGETS alsatoss4 aoss4
    LIBRARY DESTINATION lib
    ARCHIVE DESTINATION lib
    RUNTIME DESTINATION bin
)

# Install the script (bin_SCRIPTS)
install(FILES aoss4 DESTINATION bin)

# Install the man page (man_MANS)
install(FILES aoss4.1 DESTINATION share/man/man1)

