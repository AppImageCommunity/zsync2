cmake_minimum_required(VERSION 3.11)

project(librcksum)

set(CMAKE_POSITION_INDEPENDENT_CODE true)

# there are tests, so enable testing
enable_testing()

# add actual library
add_library(librcksum STATIC rsum.c hash.c state.c range.c md4.c parallel.c internal.h rcksum.h md4.h)
# since the target is called libsomething, one doesn't need CMake's additional lib prefix
set_target_properties(librcksum PROPERTIES PREFIX "")
# the seed file is searched by several threads
set(THREADS_PREFER_PTHREAD_FLAG ON)
find_package(Threads REQUIRED)
target_link_libraries(librcksum PUBLIC Threads::Threads)
# set includes
target_include_directories(librcksum INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}")

# add tests
add_executable(md4test md4test.c md4.c)
add_test(md4test md4test)

add_executable(paralleltest paralleltest.c)
target_link_libraries(paralleltest librcksum)
add_test(paralleltest paralleltest)
