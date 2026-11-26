cmake_minimum_required(VERSION 3.10)
project(aoss4 VERSION 4.0.1 LANGUAGES C)

set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)          # glibc extensions (fopencookie, RTLD_NEXT)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

include(GNUInstallDirs)
# libaoss4 depends on libalsatoss4; make that work from non-system prefixes
set(CMAKE_INSTALL_RPATH "${CMAKE_INSTALL_FULL_LIBDIR}")
find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)
# The prefix 'ALSA' gives ALSA_LIBRARIES / PkgConfig::ALSA (the old file used
# the lower-case prefix 'alsa' but referenced ${ALSA_LIBRARIES}, which was empty).
pkg_check_modules(ALSA REQUIRED IMPORTED_TARGET alsa)

add_compile_options(-Wall -Wextra -Wno-unused-parameter)

# --- libalsatoss4: the ALSA based emulation (PCM, mixer, MIDI, sysinfo) -------
add_library(alsatoss4 SHARED
  src/pcm.c src/mixer.c src/midi.c src/devpath.c src/oss4-sys.c)
target_include_directories(alsatoss4 PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(alsatoss4 PRIVATE PkgConfig::ALSA Threads::Threads)
set_target_properties(alsatoss4 PROPERTIES VERSION ${PROJECT_VERSION} SOVERSION 0)

# --- libaoss4: the LD_PRELOAD interposer ----------------------------------------
add_library(aoss4 SHARED src/alsa-oss4.c)
target_compile_definitions(aoss4 PRIVATE AOSS4_VERSION="${PROJECT_VERSION}")
target_include_directories(aoss4 PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(aoss4 PRIVATE alsatoss4 PkgConfig::ALSA
                      ${CMAKE_DL_LIBS} Threads::Threads)
set_target_properties(aoss4 PROPERTIES VERSION ${PROJECT_VERSION} SOVERSION 0)

# --- aoss4-enum: standalone OSS4 enumeration tool (does not depend on aoss4) ---
add_executable(aoss4-enum tools/aoss4-enum.c)
target_include_directories(aoss4-enum PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)

# --- aoss4-hwtest: standalone test against real devices (not part of ctest) ---
add_executable(aoss4-hwtest tools/aoss4-hwtest.c)
target_include_directories(aoss4-hwtest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(aoss4-hwtest PRIVATE m ${CMAKE_DL_LIBS})

# --- launcher script ---------------------------------------------------------------
# The script preloads the exact installed path (the loader's $LIB token is only
# a fallback, because it need not match CMAKE_INSTALL_LIBDIR).
configure_file(aoss4.in ${CMAKE_CURRENT_BINARY_DIR}/aoss4 @ONLY)

install(TARGETS alsatoss4 aoss4 aoss4-enum aoss4-hwtest
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(PROGRAMS ${CMAKE_CURRENT_BINARY_DIR}/aoss4 DESTINATION ${CMAKE_INSTALL_BINDIR})
install(FILES aoss4.1 DESTINATION ${CMAKE_INSTALL_MANDIR}/man1)
# Applications may build against this to get the OSS4 additions on Linux.
install(FILES include/oss4-compat.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/aoss4)

# --- tests -------------------------------------------------------------------------
option(AOSS4_BUILD_TESTS "Build the self tests (need no sound hardware)" ON)
if(AOSS4_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()
