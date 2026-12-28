cmake_minimum_required(VERSION 3.16)
project(tideline LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(TIDELINE_SANITIZE "Build with AddressSanitizer and UndefinedBehaviorSanitizer" OFF)

find_package(Threads REQUIRED)

file(GLOB TIDELINE_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cc")
add_library(tideline STATIC ${TIDELINE_SOURCES})
target_include_directories(tideline PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_options(tideline PRIVATE -O2 -Wall -Wextra -Werror)
target_link_libraries(tideline PUBLIC Threads::Threads)
if(TIDELINE_SANITIZE)
  target_compile_options(tideline PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer -g)
  target_link_options(tideline PUBLIC -fsanitize=address,undefined)
endif()

add_executable(tideline_bench bench/tideline_bench.cc)
target_link_libraries(tideline_bench PRIVATE tideline)
target_compile_options(tideline_bench PRIVATE -O2 -Wall -Wextra -Werror)

add_executable(tideline_selftest tests/selftest.cc)
target_link_libraries(tideline_selftest PRIVATE tideline)
target_compile_options(tideline_selftest PRIVATE -O2 -Wall -Wextra -Werror)
