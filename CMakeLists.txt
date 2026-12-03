cmake_minimum_required(VERSION 4.0)
project(CAandOS_labs)

set(CMAKE_CXX_STANDARD 14)

include_directories(.)
include_directories(threads_lab3)
include_directories(threads_lab3/include)

add_executable(CAandOS_labs
        threads_lab3/include/blocking_queue.h
        threads_lab3/include/filters.h
        threads_lab3/include/image.h
        threads_lab3/include/stb_image.h
        threads_lab3/include/stb_image_write.h
        threads_lab3/src/filters.cpp
        threads_lab3/src/image.cpp
        threads_lab3/src/main.cpp)
