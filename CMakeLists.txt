cmake_minimum_required(VERSION 3.22)
project(resscale LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_subdirectory(preloader-sdk preloader)

add_library(resscale SHARED resscale.cpp)
target_link_libraries(resscale PRIVATE preloader EGL android log)
