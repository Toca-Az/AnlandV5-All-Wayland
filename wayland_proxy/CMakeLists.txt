cmake_minimum_required(VERSION 3.22)
project(anland_wayland_proxy LANGUAGES CXX)

include(CTest)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(WP_CXX_FLAGS
    -Wall
    -Wextra
    -Werror
    -Wshadow
    -Wconversion
    -Wno-sign-conversion
    -fno-exceptions
    -fno-rtti
)

find_package(Python3 REQUIRED COMPONENTS Interpreter)

set(WAYLAND_XML "/usr/share/wayland/wayland.xml" CACHE FILEPATH "Path to wayland.xml")
set(WAYLAND_PROTOCOLS_DIR "/usr/share/wayland-protocols" CACHE PATH "Path to wayland-protocols")

set(GEN_HEADER "${CMAKE_CURRENT_BINARY_DIR}/generated/protocol_table.hpp")

file(GLOB_RECURSE PROTOCOL_XML_DEPS "${WAYLAND_PROTOCOLS_DIR}/*.xml")

add_custom_command(
    OUTPUT "${GEN_HEADER}"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_protocol_table.py"
        --wayland-xml "${WAYLAND_XML}"
        --protocols-dir "${WAYLAND_PROTOCOLS_DIR}"
        --output "${GEN_HEADER}"
    DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_protocol_table.py"
        "${WAYLAND_XML}"
        ${PROTOCOL_XML_DEPS}
    COMMENT "Generating Wayland protocol signature table"
    VERBATIM
)

add_library(wayland_proxy_core STATIC
    src/proxy_core.cpp
    "${GEN_HEADER}"
)
target_include_directories(wayland_proxy_core PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_BINARY_DIR}/generated"
)
target_compile_options(wayland_proxy_core PRIVATE ${WP_CXX_FLAGS})

add_executable(anland-wayland-proxy
    src/main.cpp
)
target_link_libraries(anland-wayland-proxy PRIVATE wayland_proxy_core)
target_compile_options(anland-wayland-proxy PRIVATE ${WP_CXX_FLAGS})

if(BUILD_TESTING)
    add_executable(proxy_smoke_test
        tests/proxy_smoke_test.cpp
    )
    target_link_libraries(proxy_smoke_test PRIVATE wayland_proxy_core)
    target_compile_options(proxy_smoke_test PRIVATE ${WP_CXX_FLAGS})
    add_test(NAME proxy_smoke_test COMMAND proxy_smoke_test)
endif()
