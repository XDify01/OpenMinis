# Linux build of the host Wayland server core, for tests on a desktop:
#   cmake -S src/android/app/src/main/cpp/wayland/tests -B /tmp/wlhost-build && cmake --build /tmp/wlhost-build
cmake_minimum_required(VERSION 3.16)
project(wlhost_tests C)
set(CMAKE_C_STANDARD 11)
set(W ${CMAKE_CURRENT_SOURCE_DIR}/..)
add_compile_options(-Wall -Wextra -Wno-unused-parameter -g -fsanitize=address,undefined)
add_link_options(-fsanitize=address,undefined)
add_executable(wlhost-headless
  wlhost_headless.c
  ${W}/server.c ${W}/comp.c ${W}/output.c ${W}/shm.c ${W}/dmabuf.c ${W}/pool.c
  ${W}/xdg.c ${W}/seat.c ${W}/helper.c ${W}/platform_headless.c ${W}/protocol/protocol.c)
target_link_libraries(wlhost-headless pthread z)
