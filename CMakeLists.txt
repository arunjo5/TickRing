cmake_minimum_required(VERSION 3.20)
project(TickRing LANGUAGES CXX)

set(CMAKE_CXX_EXTENSIONS OFF)
add_library(itch INTERFACE)
target_compile_features(itch INTERFACE cxx_std_20)
target_include_directories(itch INTERFACE include)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    add_compile_options(-Wall -Wextra -Wpedantic -Wconversion -Wshadow)
endif()

add_library(itch-reference STATIC src/reference.cpp)
target_link_libraries(itch-reference PUBLIC itch)

add_executable(itch-verify src/verify.cpp)
target_link_libraries(itch-verify PRIVATE itch)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_executable(itch-replay src/replay.cpp)
    add_executable(mold-check src/check.cpp)
    add_executable(udp-recv src/udp.cpp)
    target_link_libraries(udp-recv PRIVATE itch-reference)
    target_link_libraries(itch-replay PRIVATE itch)
    target_link_libraries(mold-check PRIVATE itch)

    option(TICKRING_XDP "Build the AF_XDP receiver, sender and BPF programs" OFF)
    if(TICKRING_XDP)
        find_package(PkgConfig REQUIRED)
        pkg_check_modules(XDP REQUIRED IMPORTED_TARGET libxdp libbpf)
        find_program(BPF_CLANG NAMES clang REQUIRED)
        set(bpf_object "${CMAKE_CURRENT_BINARY_DIR}/feed.bpf.o")
        add_custom_command(OUTPUT "${bpf_object}"
            COMMAND "${BPF_CLANG}" -target bpf -O2 -g -Wall -Werror
                    -I/usr/include/${CMAKE_LIBRARY_ARCHITECTURE}
                    -I${CMAKE_CURRENT_SOURCE_DIR}/include -c
                    "${CMAKE_CURRENT_SOURCE_DIR}/src/xdp/feed.bpf.c" -o "${bpf_object}"
            DEPENDS src/xdp/feed.bpf.c src/xdp/abi.h include/feed/frame.h VERBATIM)
        add_custom_target(feed-bpf DEPENDS "${bpf_object}")
        add_executable(xdp-recv src/xdp.cpp)
        add_dependencies(xdp-recv feed-bpf)
        target_link_libraries(xdp-recv PRIVATE itch-reference PkgConfig::XDP)
        set(pass_object "${CMAKE_CURRENT_BINARY_DIR}/pass.bpf.o")
        add_custom_command(OUTPUT "${pass_object}"
            COMMAND "${BPF_CLANG}" -target bpf -O2 -g -Wall -Werror
                    -I/usr/include/${CMAKE_LIBRARY_ARCHITECTURE}
                    -c "${CMAKE_CURRENT_SOURCE_DIR}/src/xdp/pass.bpf.c" -o "${pass_object}"
            DEPENDS src/xdp/pass.bpf.c VERBATIM)
        add_custom_target(pass-bpf DEPENDS "${pass_object}")
        add_executable(xdp-replay src/xdp_replay.cpp)
        add_dependencies(xdp-replay pass-bpf)
        target_include_directories(xdp-replay PRIVATE src)
        target_link_libraries(xdp-replay PRIVATE itch PkgConfig::XDP)
    endif()

    add_executable(hot-path EXCLUDE_FROM_ALL bench/hot_path.cpp)
    target_include_directories(hot-path PRIVATE src)
    target_link_libraries(hot-path PRIVATE itch)
endif()

include(CTest)
if(BUILD_TESTING)
    foreach(test IN ITEMS wire bounds reference packet sequence plan handler frame checksum tx_frame tx_frames ingress)
        add_executable(${test}_test tests/${test}_test.cpp)
        target_include_directories(${test}_test PRIVATE src)
        target_link_libraries(${test}_test PRIVATE itch)
        add_test(NAME ${test} COMMAND ${test}_test)
    endforeach()

    target_link_libraries(wire_test PRIVATE itch-reference)
    target_link_libraries(bounds_test PRIVATE itch-reference)
    target_link_libraries(reference_test PRIVATE itch-reference)

    add_test(NAME day COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/day_test.sh $<TARGET_FILE:itch-verify>)
    if(TARGET itch-replay)
        add_executable(dispatch_test tests/dispatch_test.cpp)
        target_include_directories(dispatch_test PRIVATE src)
        target_link_libraries(dispatch_test PRIVATE itch)
        add_test(NAME dispatch COMMAND dispatch_test)
        add_executable(latency_test tests/latency_test.cpp)
        target_include_directories(latency_test PRIVATE src)
        target_link_libraries(latency_test PRIVATE itch)
        target_link_options(latency_test PRIVATE "LINKER:--wrap=clock_gettime")
        add_test(NAME latency COMMAND latency_test)

        find_package(Python3 REQUIRED COMPONENTS Interpreter)
        add_test(NAME ingress_bins COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/tests/ingress_test.py)
        add_test(NAME compare COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/tests/compare_test.py)
        add_test(NAME replay COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/tests/replay_test.py
                 $<TARGET_FILE:itch-replay> $<TARGET_FILE:mold-check>)
        add_test(NAME udp COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/tests/udp_test.py
                 $<TARGET_FILE:udp-recv>)
        set_tests_properties(replay udp PROPERTIES TIMEOUT 30)
    endif()
endif()
