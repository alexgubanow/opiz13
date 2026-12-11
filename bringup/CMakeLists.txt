cmake_minimum_required(VERSION 3.20)
project(opiz13-bench LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_executable(opiz13-bench bench.cpp)
target_compile_options(opiz13-bench PRIVATE -Wall -Wextra -Wpedantic)

install(TARGETS opiz13-bench)

add_executable(opiz13-ccflash ccflash.cpp)
target_compile_options(opiz13-ccflash PRIVATE -Wall -Wextra -Wpedantic)
install(TARGETS opiz13-ccflash)
