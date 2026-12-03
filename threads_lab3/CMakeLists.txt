cmake_minimum_required(VERSION 4.0)
project(threads_lab3)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include_directories(include)

add_executable(threads_lab3
        include/blocking_queue.h
        include/filters.h
        include/image.h
        include/stb_image.h
        include/stb_image_write.h
        src/filters.cpp
        src/image.cpp
        src/main.cpp)
