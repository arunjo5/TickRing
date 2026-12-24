cmake_minimum_required(VERSION 3.20)
project(TickRing LANGUAGES CXX)

set(CMAKE_CXX_EXTENSIONS OFF)
add_library(itch INTERFACE)
target_compile_features(itch INTERFACE cxx_std_20)
target_include_directories(itch INTERFACE include)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    add_compile_options(-Wall -Wextra -Wpedantic -Wconversion -Wshadow)
endif()

add_executable(itch-verify src/verify.cpp)
target_link_libraries(itch-verify PRIVATE itch)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_executable(itch-replay src/replay.cpp)
    add_executable(mold-check src/check.cpp)
    add_executable(udp-recv src/udp.cpp)
    target_link_libraries(udp-recv PRIVATE itch)
    target_link_libraries(itch-replay PRIVATE itch)
    target_link_libraries(mold-check PRIVATE itch)

    add_executable(hot-path EXCLUDE_FROM_ALL bench/hot_path.cpp)
    target_include_directories(hot-path PRIVATE src)
    target_link_libraries(hot-path PRIVATE itch)
endif()

include(CTest)
if(BUILD_TESTING)
    foreach(test IN ITEMS wire bounds packet sequence plan handler)
        add_executable(${test}_test tests/${test}_test.cpp)
        target_include_directories(${test}_test PRIVATE src)
        target_link_libraries(${test}_test PRIVATE itch)
        add_test(NAME ${test} COMMAND ${test}_test)
    endforeach()

    add_test(NAME day COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/day_test.sh $<TARGET_FILE:itch-verify>)
    if(TARGET itch-replay)
        add_executable(latency_test tests/latency_test.cpp)
        target_include_directories(latency_test PRIVATE src)
        target_link_libraries(latency_test PRIVATE itch)
        target_link_options(latency_test PRIVATE "LINKER:--wrap=clock_gettime")
        add_test(NAME latency COMMAND latency_test)

        find_package(Python3 REQUIRED COMPONENTS Interpreter)
        add_test(NAME replay COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/tests/replay_test.py
                 $<TARGET_FILE:itch-replay> $<TARGET_FILE:mold-check>)
        add_test(NAME udp COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/tests/udp_test.py
                 $<TARGET_FILE:udp-recv>)
        set_tests_properties(replay udp PROPERTIES TIMEOUT 30)
    endif()
endif()
