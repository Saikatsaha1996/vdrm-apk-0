cmake_minimum_required(VERSION 3.10)
project(screen_bridge C)
add_library(screen_bridge SHARED screen_bridge.c)
target_link_libraries(screen_bridge log)
