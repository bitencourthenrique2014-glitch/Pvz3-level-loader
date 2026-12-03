cmake_minimum_required(VERSION 3.18)
project(pvzloader CXX)
set(CMAKE_CXX_STANDARD 17)
set(DOBBY_GENERATE_SHARED OFF CACHE BOOL "" FORCE)
add_subdirectory(Dobby)            # git clone https://github.com/jmpews/Dobby.git Dobby
add_library(pvzloader SHARED src/loader.cpp)
target_include_directories(pvzloader PRIVATE Dobby/include)
target_link_libraries(pvzloader dobby log dl android)
