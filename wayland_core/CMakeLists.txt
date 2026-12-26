cmake_minimum_required(VERSION 3.22)
project(wayland_core LANGUAGES C CXX)

include(CTest)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(WAYLAND_CORE_ENABLE_PROTOCOLS "Enable wayland-scanner protocol generation when XMLs exist" ON)
option(WAYLAND_CORE_ENABLE_HOST_VULKAN "Enable host Vulkan compilation when libvulkan-dev is present" ON)

set(WAYLAND_ROOT "" CACHE PATH "Optional sysroot/prefix containing wayland-server headers and libraries")
set(WAYLAND_PROTOCOLS_DIR "" CACHE PATH "Optional directory containing standard wayland-protocols XML files")

# ------------------------------------------------------------------------------
# 严格编译门禁（严格对齐 AGENTS.md）
# ------------------------------------------------------------------------------
set(WC_COMMON_WARNINGS
    -Wall
    -Wextra
    -Werror
    -Wshadow
    -Wconversion
    -Wno-sign-conversion
)

set(WC_CXX_FLAGS
    ${WC_COMMON_WARNINGS}
    -fno-exceptions
    -fno-rtti
)

set(WC_C_FLAGS
    ${WC_COMMON_WARNINGS}
    -pedantic
)

# ------------------------------------------------------------------------------
# 依赖查找：libwayland-server（兼容 Android NDK 交叉编译与 Linux 宿主机）
# ------------------------------------------------------------------------------
if(NOT TARGET Wayland::Server)
if(WAYLAND_ROOT AND EXISTS "${WAYLAND_ROOT}/include/wayland-server.h" AND EXISTS "${WAYLAND_ROOT}/lib/libwayland-server.a")
    set(WAYLAND_SERVER_INCLUDE_DIR "${WAYLAND_ROOT}/include")
    set(WAYLAND_SERVER_LIBRARY "${WAYLAND_ROOT}/lib/libwayland-server.a")
    if(EXISTS "${WAYLAND_ROOT}/lib/libffi.a")
        set(WAYLAND_FFI_LIBRARY "${WAYLAND_ROOT}/lib/libffi.a")
    endif()
endif()
set(_wl_search_hints "")
if(WAYLAND_ROOT)
    list(APPEND _wl_search_hints "${WAYLAND_ROOT}")
endif()

find_path(WAYLAND_SERVER_INCLUDE_DIR
    NAMES wayland-server.h
    HINTS ${_wl_search_hints}
    PATH_SUFFIXES include
    NO_CMAKE_FIND_ROOT_PATH
    NO_DEFAULT_PATH
)

find_library(WAYLAND_SERVER_LIBRARY
    NAMES wayland-server libwayland-server.a
    HINTS ${_wl_search_hints}
    PATH_SUFFIXES lib lib64 lib/aarch64-linux-gnu
    NO_CMAKE_FIND_ROOT_PATH
    NO_DEFAULT_PATH
)

find_library(WAYLAND_FFI_LIBRARY
    NAMES ffi libffi.a
    HINTS ${_wl_search_hints}
    PATH_SUFFIXES lib lib64 lib/aarch64-linux-gnu
    NO_CMAKE_FIND_ROOT_PATH
    NO_DEFAULT_PATH
)

if(NOT WAYLAND_SERVER_INCLUDE_DIR OR NOT WAYLAND_SERVER_LIBRARY)
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(PC_WAYLAND_SERVER QUIET wayland-server)
        if(PC_WAYLAND_SERVER_FOUND)
            if(NOT WAYLAND_SERVER_INCLUDE_DIR)
                find_path(WAYLAND_SERVER_INCLUDE_DIR
                    NAMES wayland-server.h
                    HINTS ${PC_WAYLAND_SERVER_INCLUDE_DIRS}
                )
            endif()
            if(NOT WAYLAND_SERVER_LIBRARY)
                find_library(WAYLAND_SERVER_LIBRARY
                    NAMES wayland-server
                    HINTS ${PC_WAYLAND_SERVER_LIBRARY_DIRS}
                )
            endif()
        endif()
    endif()
endif()

if(NOT WAYLAND_SERVER_INCLUDE_DIR OR NOT WAYLAND_SERVER_LIBRARY)
    message(FATAL_ERROR
        "libwayland-server not found. Provide -DWAYLAND_ROOT=<prefix> or ensure wayland-server is discoverable via pkg-config.")
endif()

add_library(Wayland::Server UNKNOWN IMPORTED)
set_target_properties(Wayland::Server PROPERTIES
    IMPORTED_LOCATION "${WAYLAND_SERVER_LIBRARY}"
    INTERFACE_INCLUDE_DIRECTORIES "${WAYLAND_SERVER_INCLUDE_DIR}"
)
if(WAYLAND_FFI_LIBRARY)
    set_property(TARGET Wayland::Server APPEND PROPERTY
        INTERFACE_LINK_LIBRARIES "${WAYLAND_FFI_LIBRARY}" m
    )
endif()
endif()

# ------------------------------------------------------------------------------
# 平台图形与系统依赖：Android NDK vs Linux 宿主机验证
# ------------------------------------------------------------------------------
find_package(Threads REQUIRED)

if(ANDROID)
    find_library(WC_ANDROID_LIB android REQUIRED)
    find_library(WC_LOG_LIB log REQUIRED)
    find_library(WC_VULKAN_LIB vulkan REQUIRED)
    set(WC_PLATFORM_LIBS
        ${WC_ANDROID_LIB}
        ${WC_LOG_LIB}
        ${WC_VULKAN_LIB}
        Threads::Threads
    )
else()
    set(WC_PLATFORM_LIBS Threads::Threads)
    if(WAYLAND_CORE_ENABLE_HOST_VULKAN)
        find_package(Vulkan QUIET)
        if(Vulkan_FOUND)
            list(APPEND WC_PLATFORM_LIBS Vulkan::Vulkan)
            add_compile_definitions(WC_HAVE_HOST_VULKAN=1)
        endif()
    endif()
endif()

# ------------------------------------------------------------------------------
# wayland-scanner 协议代码生成辅助
# ------------------------------------------------------------------------------
find_program(WAYLAND_SCANNER_EXECUTABLE NAMES wayland-scanner HINTS ${_wl_search_hints} PATH_SUFFIXES bin)

if(NOT WAYLAND_PROTOCOLS_DIR)
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(PC_WAYLAND_PROTOCOLS QUIET wayland-protocols)
        if(PC_WAYLAND_PROTOCOLS_FOUND)
            execute_process(
                COMMAND "${PKG_CONFIG_EXECUTABLE}" --variable=pkgdatadir wayland-protocols
                OUTPUT_VARIABLE _wl_proto_pkgdatadir
                OUTPUT_STRIP_TRAILING_WHITESPACE
                RESULT_VARIABLE _wl_proto_rc
            )
            if(_wl_proto_rc EQUAL 0 AND EXISTS "${_wl_proto_pkgdatadir}")
                set(WAYLAND_PROTOCOLS_DIR "${_wl_proto_pkgdatadir}")
            endif()
        endif()
    endif()
endif()

set(WC_GENERATED_PROTO_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated-protocols")
file(MAKE_DIRECTORY "${WC_GENERATED_PROTO_DIR}")

function(wc_resolve_protocol_xml out_var local_name system_rel_path)
    set(_local_xml "${CMAKE_CURRENT_SOURCE_DIR}/protocols/${local_name}")
    if(EXISTS "${_local_xml}")
        set(${out_var} "${_local_xml}" PARENT_SCOPE)
        return()
    endif()
    if(WAYLAND_PROTOCOLS_DIR AND EXISTS "${WAYLAND_PROTOCOLS_DIR}/${system_rel_path}")
        set(${out_var} "${WAYLAND_PROTOCOLS_DIR}/${system_rel_path}" PARENT_SCOPE)
        return()
    endif()
    set(${out_var} "" PARENT_SCOPE)
endfunction()

function(wc_generate_protocol out_c_list xml_path stem)
    if(NOT WAYLAND_SCANNER_EXECUTABLE)
        message(FATAL_ERROR "wayland-scanner is required to generate ${stem} protocol files.")
    endif()
    set(_hdr "${WC_GENERATED_PROTO_DIR}/${stem}-server-protocol.h")
    set(_src "${WC_GENERATED_PROTO_DIR}/${stem}-protocol.c")
    add_custom_command(
        OUTPUT "${_hdr}" "${_src}"
        COMMAND "${WAYLAND_SCANNER_EXECUTABLE}" server-header "${xml_path}" "${_hdr}"
        COMMAND "${WAYLAND_SCANNER_EXECUTABLE}" private-code "${xml_path}" "${_src}"
        DEPENDS "${xml_path}"
        COMMENT "Generating Wayland server protocol: ${stem}"
        VERBATIM
    )
    set(${out_c_list} "${${out_c_list}};${_src}" PARENT_SCOPE)
endfunction()

set(WC_PROTOCOL_C_SOURCES "")
set(WC_ALL_PROTOCOLS_READY TRUE)

if(WAYLAND_CORE_ENABLE_PROTOCOLS)
    wc_resolve_protocol_xml(WC_XML_XDG_SHELL "xdg-shell.xml" "stable/xdg-shell/xdg-shell.xml")
    wc_resolve_protocol_xml(WC_XML_DMABUF "linux-dmabuf-unstable-v1.xml" "unstable/linux-dmabuf/linux-dmabuf-unstable-v1.xml")
    wc_resolve_protocol_xml(WC_XML_EXPLICIT_SYNC "linux-explicit-synchronization-unstable-v1.xml" "unstable/linux-explicit-synchronization/linux-explicit-synchronization-unstable-v1.xml")
    wc_resolve_protocol_xml(WC_XML_RELATIVE_POINTER "relative-pointer-unstable-v1.xml" "unstable/relative-pointer/relative-pointer-unstable-v1.xml")
    wc_resolve_protocol_xml(WC_XML_POINTER_CONSTRAINTS "pointer-constraints-unstable-v1.xml" "unstable/pointer-constraints/pointer-constraints-unstable-v1.xml")
    wc_resolve_protocol_xml(WC_XML_TABLET_V2 "tablet-unstable-v2.xml" "unstable/tablet/tablet-unstable-v2.xml")
    wc_resolve_protocol_xml(WC_XML_TEXT_INPUT_V3 "text-input-unstable-v3.xml" "unstable/text-input/text-input-unstable-v3.xml")
    wc_resolve_protocol_xml(WC_XML_VIEWPORTER "viewporter.xml" "stable/viewporter/viewporter.xml")
    wc_resolve_protocol_xml(WC_XML_FRACTIONAL_SCALE "fractional-scale-v1.xml" "staging/fractional-scale/fractional-scale-v1.xml")

    foreach(_xml_pair
        "WC_XML_XDG_SHELL:xdg-shell"
        "WC_XML_DMABUF:linux-dmabuf-unstable-v1"
        "WC_XML_EXPLICIT_SYNC:linux-explicit-synchronization-unstable-v1"
        "WC_XML_RELATIVE_POINTER:relative-pointer-unstable-v1"
        "WC_XML_POINTER_CONSTRAINTS:pointer-constraints-unstable-v1"
        "WC_XML_TABLET_V2:tablet-unstable-v2"
        "WC_XML_TEXT_INPUT_V3:text-input-unstable-v3"
        "WC_XML_VIEWPORTER:viewporter"
        "WC_XML_FRACTIONAL_SCALE:fractional-scale-v1"
    )
        string(REPLACE ":" ";" _parts "${_xml_pair}")
        list(GET _parts 0 _var_name)
        list(GET _parts 1 _stem)
        if(${_var_name})
            wc_generate_protocol(WC_PROTOCOL_C_SOURCES "${${_var_name}}" "${_stem}")
        else()
            set(WC_ALL_PROTOCOLS_READY FALSE)
        endif()
    endforeach()
else()
    set(WC_ALL_PROTOCOLS_READY FALSE)
endif()

# ------------------------------------------------------------------------------
# MT-01 ~ MT-03 起始契约与无锁原语编译/单测门禁（无需等待 MT-04~MT-08）
# ------------------------------------------------------------------------------
set(WC_CHECK_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated-checks")
file(MAKE_DIRECTORY "${WC_CHECK_DIR}")

file(WRITE "${WC_CHECK_DIR}/abi_c_check.c" [=[
#include "wayland_core.h"

int wc_abi_c_compile_check(void) {
    wc_config_t cfg = {0};
    cfg.initial_listen_fd = -1;
    cfg.width_px = 1920U;
    cfg.height_px = 1080U;
    cfg.refresh_mhz = 120000U;
    wc_input_event_t ev = {0};
    ev.type = WC_INPUT_KEY;
    ev.u.key.code = 30;
    ev.u.key.value = 1;
    ASurfaceControl *sc = NULL;
    (void)sc;
    (void)&wc_set_surface_control;
    (void)&wc_watch_fd;
    return (cfg.width_px == 1920U && ev.type == WC_INPUT_KEY) ? (int)WC_OK : (int)WC_ERR_STATE;
}
]=])

file(WRITE "${WC_CHECK_DIR}/contract_cpp_check.cpp" [=[
#include "wayland_core.h"
#include "util/raii_ipc.hpp"
#include "core/core_state.hpp"

#include <atomic>
#include <cstdint>
#include <thread>
#include <unistd.h>

static int check_unique_fd() {
    int pipes[2] = {-1, -1};
    if (::pipe(pipes) != 0) {
        return 1;
    }
    wc::UniqueFd rfd(pipes[0]);
    wc::UniqueFd wfd(pipes[1]);
    if (!rfd.valid() || !wfd.valid()) {
        return 1;
    }
    wc::UniqueFd moved(std::move(rfd));
    if (rfd.valid() || !moved.valid()) {
        return 1;
    }
    wc::UniqueFd duped = moved.dup_cloexec();
    if (!duped.valid()) {
        return 1;
    }
    return 0;
}

static int check_spsc_and_eventfd() {
    wc::SpscRing<uint32_t, 1024> ring;
    wc::WakeupEventFd wakeup;
    if (!wakeup.init()) {
        return 1;
    }

    constexpr uint32_t kTotal = 100000U;
    std::atomic<uint32_t> received{0};
    std::atomic<bool> failed{false};

    std::thread consumer([&]() {
        uint32_t expected = 0;
        while (expected < kTotal) {
            uint32_t val = 0;
            if (ring.pop(val)) {
                if (val != expected) {
                    failed.store(true, std::memory_order_relaxed);
                    break;
                }
                ++expected;
            } else {
                (void)wakeup.drain();
            }
        }
        received.store(expected, std::memory_order_release);
    });

    for (uint32_t i = 0; i < kTotal; ++i) {
        while (!ring.push(i)) {
            /* 测试驱动自旋等待消费者消费 */
        }
        wakeup.notify();
    }

    consumer.join();
    if (failed.load(std::memory_order_relaxed) ||
        received.load(std::memory_order_acquire) != kTotal) {
        return 1;
    }
    return 0;
}

int main() {
    if (check_unique_fd() != 0) {
        return 1;
    }
    if (check_spsc_and_eventfd() != 0) {
        return 2;
    }
    wc::PendingCommit commit_a;
    wc::PendingCommit commit_b(std::move(commit_a));
    (void)commit_b;
    return 0;
}
]=])

if(BUILD_TESTING)
    add_library(wc_abi_c_check OBJECT "${WC_CHECK_DIR}/abi_c_check.c")
    target_include_directories(wc_abi_c_check PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
    target_compile_options(wc_abi_c_check PRIVATE ${WC_C_FLAGS})

    add_executable(wc_contract_cpp_check
        "${WC_CHECK_DIR}/contract_cpp_check.cpp"
        $<TARGET_OBJECTS:wc_abi_c_check>
    )
    target_include_directories(wc_contract_cpp_check PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
    )
    target_link_libraries(wc_contract_cpp_check PRIVATE Wayland::Server Threads::Threads)
    target_compile_options(wc_contract_cpp_check PRIVATE ${WC_CXX_FLAGS})

    add_test(NAME wc_contract_cpp_check COMMAND wc_contract_cpp_check)
endif()

# ------------------------------------------------------------------------------
# 增量模块门禁与最终 libwayland_core.so 共享库目标（MT-04 ~ MT-08）
# ------------------------------------------------------------------------------
set(WC_REQUIRED_IMPL_SOURCES
    "${CMAKE_CURRENT_SOURCE_DIR}/src/core/event_loop.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/wayland/xdg_shell.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/wayland/dmabuf.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/wayland/explicit_sync.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/wayland/seat.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/wayland/tablet.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/wayland/data_device.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/wayland/text_input.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/wayland/viewport.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/graphics/vk_renderer.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/graphics/vk_dmabuf_ahb.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/graphics/vk_scanout.cpp"
)

set(WC_ALL_IMPL_EXIST TRUE)
foreach(_src_file IN LISTS WC_REQUIRED_IMPL_SOURCES)
    if(NOT EXISTS "${_src_file}")
        set(WC_ALL_IMPL_EXIST FALSE)
    endif()
endforeach()

if(WC_ALL_IMPL_EXIST AND WC_ALL_PROTOCOLS_READY)
    add_library(wayland_core_protocols OBJECT ${WC_PROTOCOL_C_SOURCES})
    target_include_directories(wayland_core_protocols PRIVATE
        "${WC_GENERATED_PROTO_DIR}"
        "${WAYLAND_SERVER_INCLUDE_DIR}"
    )
    target_link_libraries(wayland_core_protocols PRIVATE Wayland::Server)
    target_compile_options(wayland_core_protocols PRIVATE -Wall -Wextra -Werror -fPIC -fvisibility=hidden)

    add_library(wayland_core SHARED
        ${WC_REQUIRED_IMPL_SOURCES}
        $<TARGET_OBJECTS:wayland_core_protocols>
    )
    target_include_directories(wayland_core
        PUBLIC
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
            $<INSTALL_INTERFACE:include>
        PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/src"
            "${WC_GENERATED_PROTO_DIR}"
    )
    target_compile_options(wayland_core PRIVATE ${WC_CXX_FLAGS} -fvisibility=hidden)
    option(WAYLAND_CORE_ENABLE_SANITIZERS "Enable ASan and UBSan for host wayland_core tests" OFF)
    option(WAYLAND_CORE_ENABLE_TSAN "Enable ThreadSanitizer for host wayland_core tests" OFF)
    if(WAYLAND_CORE_ENABLE_SANITIZERS AND NOT ANDROID)
        target_compile_options(wayland_core PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(wayland_core PRIVATE -fsanitize=address,undefined)
    elseif(WAYLAND_CORE_ENABLE_TSAN AND NOT ANDROID)
        target_compile_options(wayland_core PRIVATE -fsanitize=thread -fno-omit-frame-pointer)
        target_link_options(wayland_core PRIVATE -fsanitize=thread)
    endif()
    target_link_options(wayland_core PRIVATE
        -Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/libwayland_core.map
        -Wl,--exclude-libs,ALL
    )
    target_link_libraries(wayland_core PRIVATE Wayland::Server ${WC_PLATFORM_LIBS})
    set_target_properties(wayland_core PROPERTIES
        OUTPUT_NAME "wayland_core"
        POSITION_INDEPENDENT_CODE ON
        LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/libwayland_core.map"
    )

    if(NOT ANDROID AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/core_lifecycle_test.cpp")
        add_executable(wc_lifecycle_test
            "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/core_lifecycle_test.cpp"
        )
        target_include_directories(wc_lifecycle_test PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/include"
        )
        target_compile_options(wc_lifecycle_test PRIVATE ${WC_CXX_FLAGS})
        if(WAYLAND_CORE_ENABLE_SANITIZERS)
            target_compile_options(wc_lifecycle_test PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
            target_link_options(wc_lifecycle_test PRIVATE -fsanitize=address,undefined)
        elseif(WAYLAND_CORE_ENABLE_TSAN)
            target_compile_options(wc_lifecycle_test PRIVATE -fsanitize=thread -fno-omit-frame-pointer)
            target_link_options(wc_lifecycle_test PRIVATE -fsanitize=thread)
        endif()
        target_link_libraries(wc_lifecycle_test PRIVATE wayland_core)
        add_test(NAME wc_lifecycle_test COMMAND wc_lifecycle_test)

        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/core_protocol_stress_test.cpp")
            pkg_check_modules(WAYLAND_CLIENT QUIET IMPORTED_TARGET wayland-client)
            find_program(WC_WAYLAND_SCANNER wayland-scanner)
            if(TARGET PkgConfig::WAYLAND_CLIENT AND WC_WAYLAND_SCANNER)
                set(_xdg_client_hdr "${WC_GENERATED_PROTO_DIR}/xdg-shell-client-protocol.h")
                set(_xdg_client_src "${WC_GENERATED_PROTO_DIR}/xdg-shell-client-protocol.c")
                set(_sync_client_hdr "${WC_GENERATED_PROTO_DIR}/linux-explicit-synchronization-unstable-v1-client-protocol.h")
                set(_sync_client_src "${WC_GENERATED_PROTO_DIR}/linux-explicit-synchronization-unstable-v1-client-protocol.c")
                add_custom_command(
                    OUTPUT "${_xdg_client_hdr}" "${_xdg_client_src}"
                    COMMAND "${WC_WAYLAND_SCANNER}" client-header "${CMAKE_CURRENT_SOURCE_DIR}/protocols/xdg-shell.xml" "${_xdg_client_hdr}"
                    COMMAND "${WC_WAYLAND_SCANNER}" private-code "${CMAKE_CURRENT_SOURCE_DIR}/protocols/xdg-shell.xml" "${_xdg_client_src}"
                    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/protocols/xdg-shell.xml"
                    VERBATIM
                )
                add_custom_command(
                    OUTPUT "${_sync_client_hdr}" "${_sync_client_src}"
                    COMMAND "${WC_WAYLAND_SCANNER}" client-header "${CMAKE_CURRENT_SOURCE_DIR}/protocols/linux-explicit-synchronization-unstable-v1.xml" "${_sync_client_hdr}"
                    COMMAND "${WC_WAYLAND_SCANNER}" private-code "${CMAKE_CURRENT_SOURCE_DIR}/protocols/linux-explicit-synchronization-unstable-v1.xml" "${_sync_client_src}"
                    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/protocols/linux-explicit-synchronization-unstable-v1.xml"
                    VERBATIM
                )
                add_executable(wc_protocol_stress_test
                    "${CMAKE_CURRENT_SOURCE_DIR}/src/tests/core_protocol_stress_test.cpp"
                    "${_xdg_client_src}"
                    "${_sync_client_src}"
                )
                target_include_directories(wc_protocol_stress_test PRIVATE
                    "${CMAKE_CURRENT_SOURCE_DIR}/include"
                    "${WC_GENERATED_PROTO_DIR}"
                )
                target_compile_options(wc_protocol_stress_test PRIVATE
                    $<$<COMPILE_LANGUAGE:CXX>:${WC_CXX_FLAGS}>
                    $<$<COMPILE_LANGUAGE:C>:-Wall -Wextra -Werror>
                )
                if(WAYLAND_CORE_ENABLE_SANITIZERS)
                    target_compile_options(wc_protocol_stress_test PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
                    target_link_options(wc_protocol_stress_test PRIVATE -fsanitize=address,undefined)
                elseif(WAYLAND_CORE_ENABLE_TSAN)
                    target_compile_options(wc_protocol_stress_test PRIVATE -fsanitize=thread -fno-omit-frame-pointer)
                    target_link_options(wc_protocol_stress_test PRIVATE -fsanitize=thread)
                endif()
                target_link_libraries(wc_protocol_stress_test PRIVATE wayland_core PkgConfig::WAYLAND_CLIENT)
                add_test(NAME wc_protocol_stress_test COMMAND wc_protocol_stress_test)
            endif()
        endif()
    endif()
else()
    # 增量开发阶段：对已存在的 .cpp 单独执行严格编译门禁检查
    set(_incremental_pairs
        "event_loop:${CMAKE_CURRENT_SOURCE_DIR}/src/core/event_loop.cpp:FALSE"
        "xdg_shell:${CMAKE_CURRENT_SOURCE_DIR}/src/wayland/xdg_shell.cpp:TRUE"
        "dmabuf:${CMAKE_CURRENT_SOURCE_DIR}/src/wayland/dmabuf.cpp:TRUE"
        "explicit_sync:${CMAKE_CURRENT_SOURCE_DIR}/src/wayland/explicit_sync.cpp:TRUE"
    )
    foreach(_entry IN LISTS _incremental_pairs)
        string(REPLACE ":" ";" _fields "${_entry}")
        list(GET _fields 0 _name)
        list(GET _fields 1 _path)
        list(GET _fields 2 _needs_proto)
        if(EXISTS "${_path}")
            if(_needs_proto AND NOT WC_ALL_PROTOCOLS_READY)
                message(STATUS "Skipping incremental check for ${_name}: protocol XMLs not ready.")
            else()
                add_library("wc_obj_${_name}" OBJECT "${_path}")
                target_include_directories("wc_obj_${_name}" PRIVATE
                    "${CMAKE_CURRENT_SOURCE_DIR}/include"
                    "${CMAKE_CURRENT_SOURCE_DIR}/src"
                    "${WC_GENERATED_PROTO_DIR}"
                    "${WAYLAND_SERVER_INCLUDE_DIR}"
                )
                target_compile_options("wc_obj_${_name}" PRIVATE ${WC_CXX_FLAGS} -fPIC)
                if(_needs_proto AND WC_PROTOCOL_C_SOURCES)
                    # 确保生成头先于增量对象编译
                    set_source_files_properties("${_path}" PROPERTIES OBJECT_DEPENDS "${WC_PROTOCOL_C_SOURCES}")
                endif()
            endif()
        endif()
    endforeach()
    message(STATUS "wayland_core: running contract/incremental gate (libwayland_core.so awaits MT-04..MT-08 & protocol XMLs).")
endif()