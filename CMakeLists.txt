cmake_minimum_required(VERSION 3.16)

project(lightfeather_data VERSION 1.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(MSVC)
    add_compile_options(/W4 /permissive-)
else()
    add_compile_options(-Wall -Wextra -pedantic)
endif()

add_library(lightfeather_data STATIC
    include/lightfeather_data.h
    src/lightfeather_data.cpp
)

target_include_directories(lightfeather_data PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
find_package(Threads REQUIRED)
target_link_libraries(lightfeather_data PUBLIC Threads::Threads)
