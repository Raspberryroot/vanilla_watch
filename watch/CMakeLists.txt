# vanilla-watch: shows what another client sees, using the video and audio
# that vanilla-pipe mirrors to this machine with '-mirror'
find_package(PkgConfig REQUIRED)
pkg_check_modules(WATCH_SDL2 REQUIRED IMPORTED_TARGET sdl2)
pkg_check_modules(WATCH_FFMPEG REQUIRED IMPORTED_TARGET libavcodec libavutil)

add_executable(vanilla-watch vanilla-watch.c)
target_include_directories(vanilla-watch PRIVATE ${CMAKE_SOURCE_DIR}/lib)
target_link_libraries(vanilla-watch PRIVATE libvanilla PkgConfig::WATCH_SDL2 PkgConfig::WATCH_FFMPEG pthread m)
install(TARGETS vanilla-watch)
