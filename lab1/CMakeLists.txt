cmake_minimum_required(VERSION 3.16)
project(tcp_chat_lab1 VERSION 1.1 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(chat_common INTERFACE)
target_include_directories(chat_common INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_definitions(chat_common INTERFACE _POSIX_C_SOURCE=200809L)

add_executable(chat_server src/server.cpp)
target_link_libraries(chat_server PRIVATE chat_common)
target_compile_options(chat_server PRIVATE -Wall -Wextra -Wpedantic)

add_executable(chat_client src/client.cpp)
target_link_libraries(chat_client PRIVATE chat_common)
target_compile_options(chat_client PRIVATE -Wall -Wextra -Wpedantic)
