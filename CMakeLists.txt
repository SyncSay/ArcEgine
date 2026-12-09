cmake_minimum_required(VERSION 3.30)
project(arc_engine LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23 CACHE STRING "C++ standard")
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)


if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Debug CACHE STRING "" FORCE)
endif()

option(ARC_SANITIZE "ASan + UBSan" OFF)
option(ARC_TSAN     "ThreadSanitizer" OFF)
option(ARC_LTO      "LTO в Release" ON)
option(ARC_NATIVE   "-march=native (только для локального бенча)" OFF)
option(ARC_WERROR   "warnings as errors" OFF)
option(ARC_TESTS    "тесты" ON)
option(ARC_BENCH    "бенчмарк" OFF)

if(ARC_SANITIZE AND ARC_TSAN)
    message(FATAL_ERROR "ASan и TSan несовместимы — разные build-каталоги")
endif()
if((ARC_SANITIZE OR ARC_TSAN) AND CMAKE_BUILD_TYPE STREQUAL "Release")
    message(FATAL_ERROR "Санитайзеры в Release: NDEBUG убьёт assert, -O3 испортит стектрейсы")
endif()

# ── ядро: header-only, переиспользуется тестами/бенчом/cf-таргетами ──
add_library(arc INTERFACE
        tests/compile_fail/seam_device_reads_host.cpp
        tests/compile_fail/seam_host_reads_device.cpp
        tests/compile_fail/bind_root_wrong_type.cpp
        tests/compile_fail/moveonly_bake_output.cpp
        Interop/EnTTInterop.hpp
        bench/bench.hpp)
target_include_directories(arc INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/Core)
target_compile_features(arc INTERFACE cxx_std_23)

add_library(arc_warnings INTERFACE)
if(MSVC)
    target_compile_options(arc_warnings INTERFACE /W4 /permissive-)
    if(ARC_WERROR)
        target_compile_options(arc_warnings INTERFACE /WX)
    endif()
else()
    target_compile_options(arc_warnings INTERFACE
            -Wall -Wextra -Wpedantic -Wshadow -Wnon-virtual-dtor -Wcast-align)
    if(ARC_WERROR)
        target_compile_options(arc_warnings INTERFACE -Werror)
    endif()
endif()

# ── санитайзеры: -O1 -g, без LTO, assert живы ──
add_library(arc_san INTERFACE)
if(ARC_SANITIZE)
    if(MSVC)
        target_compile_options(arc_san INTERFACE /fsanitize=address /Zi /Od)
        target_link_options(arc_san INTERFACE /INCREMENTAL:NO)
    else()
        target_compile_options(arc_san INTERFACE
                -fsanitize=address,undefined -fno-sanitize-recover=all
                -fno-omit-frame-pointer -g -O1)
        target_link_options(arc_san INTERFACE -fsanitize=address,undefined)
    endif()
elseif(ARC_TSAN AND NOT MSVC)
    target_compile_options(arc_san INTERFACE
            -fsanitize=thread -fno-omit-frame-pointer -g -O1)
    target_link_options(arc_san INTERFACE -fsanitize=thread)
endif()

#PhysX

add_library(arc_physx INTERFACE)

set(PHYSX_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/PhysX/physx")

# SYSTEM подавляет -Wpedantic, -Wshadow, -Wcast-align и др. внутри заголовков PhysX
target_include_directories(arc_physx SYSTEM INTERFACE "${PHYSX_ROOT}/include")

# Обязательные макросы конфигурации PhysX (без NDEBUG в Release заголовки не скомпилируются)
target_compile_definitions(arc_physx INTERFACE
        $<$<CONFIG:Debug>:_DEBUG;PX_DEBUG=1;PX_CHECKED=1;PX_NVTX=0;PX_SUPPORT_PVD=1>
        $<$<NOT:$<CONFIG:Debug>>:NDEBUG;PX_SUPPORT_PVD=0>
)

# Автовыбор папки библиотек: debug для Debug-сборки, release для остальных
set(PHYSX_LIB_DIR "${PHYSX_ROOT}/bin/linux.x86_64/$<IF:$<CONFIG:Debug>,debug,release>")
target_link_directories(arc_physx INTERFACE "${PHYSX_LIB_DIR}")

# Порядок библиотек критичен для линковщика Linux
target_link_libraries(arc_physx INTERFACE
        PhysXExtensions_static_64
        PhysX_static_64
        PhysXPvdSDK_static_64
        PhysXVehicle2_static_64
        PhysXCharacterKinematic_static_64
        PhysXCooking_static_64
        PhysXCommon_static_64
        PhysXFoundation_static_64
        pthread
        dl
)

# ── тесты (имя таргета сохранено, чтобы не ломать run-конфиг CLion) ──
add_executable(untitled3 main.cpp
        tests/ArchGraphTest.cpp)
add_executable(arc_tests ALIAS untitled3)
target_link_libraries(untitled3 PRIVATE arc arc_warnings arc_san arc_physx)

# ── Release-оптимизации: только когда не санитайзеры ──
if(NOT ARC_SANITIZE AND NOT ARC_TSAN)
    if(ARC_LTO)
        include(CheckIPOSupported)
        check_ipo_supported(RESULT ipo_ok OUTPUT ipo_err)
        if(ipo_ok)
            set_property(TARGET untitled3 PROPERTY
                    INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
        endif()
    endif()
    if(MSVC)
        target_compile_options(untitled3 PRIVATE $<$<CONFIG:Release>:/O2 /Ob3 /Oi>)
    else()
        target_compile_options(untitled3 PRIVATE $<$<CONFIG:Release>:-O3>)
        if(ARC_NATIVE)
            target_compile_options(untitled3 PRIVATE
                    $<$<CONFIG:Release>:-march=native -mtune=native>)
        endif()
    endif()
endif()

if(ARC_TESTS)
    enable_testing()
    add_test(NAME unit COMMAND untitled3)
    set_tests_properties(unit PROPERTIES ENVIRONMENT
            "ASAN_OPTIONS=detect_leaks=1:halt_on_error=1:abort_on_error=1"
            "UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1"
            "TSAN_OPTIONS=halt_on_error=1")

    # тест зелёный, когда сборка ПАДАЕТ
    foreach(f seam_device_reads_host seam_host_reads_device
            bind_root_wrong_type moveonly_bake_output)
        add_executable(cf_${f} EXCLUDE_FROM_ALL tests/compile_fail/${f}.cpp)
        target_link_libraries(cf_${f} PRIVATE arc)
        add_test(NAME cf_${f}
                COMMAND ${CMAKE_COMMAND} --build ${CMAKE_BINARY_DIR}
                --target cf_${f} --config $<CONFIG>)
        set_tests_properties(cf_${f} PROPERTIES WILL_FAIL TRUE)
    endforeach()
endif()

if(ARC_BENCH)
    add_executable(arc_bench bench/bench.cpp)
    target_link_libraries(arc_bench PRIVATE arc)
    target_include_directories(arc_bench PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/bench)
    if(NOT MSVC)
        target_compile_options(arc_bench PRIVATE -O3 -g -march=native)
    else()
        target_compile_options(arc_bench PRIVATE /O2)
    endif()

    # только если таргет arc_entt уже существует
    if(TARGET arc_entt)
        add_executable(arc_bench_entt bench/bench_entt.cpp)
        target_link_libraries(arc_bench_entt PRIVATE arc_entt)
        target_include_directories(arc_bench_entt PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/bench)
        if(NOT MSVC)
            target_compile_options(arc_bench_entt PRIVATE -O3 -g -march=native)
        endif()
    endif()
endif()