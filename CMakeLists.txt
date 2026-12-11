cmake_minimum_required(VERSION 3.20)
project(arc_engine CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(ARC_SANITIZE "ASan + UBSan + LSan" OFF)
if (ARC_SANITIZE AND NOT MSVC)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer -g)
    add_link_options(-fsanitize=address,undefined)
endif()


add_library(arc INTERFACE)
target_include_directories(arc INTERFACE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_features(arc INTERFACE cxx_std_23)

add_executable(arc_bench main.cpp)
target_link_libraries(arc_bench PRIVATE arc)

enable_testing()

foreach (t test_core test_entt)
    add_executable(${t} tests/${t}.cpp
            )
    target_link_libraries(${t} PRIVATE arc)
    add_test(NAME ${t} COMMAND ${t})
endforeach()

# compile-fail: таргет вне all; тест "проходит", если сборка ПАДАЕТ.
# Контроль ложных срабатываний: test_core/test_entt включают те же заголовки
# теми же путями — если путь сломан, упадут они, а не compile-fail "позеленеет".
set(CF_TESTS
        seam_device_reads_host
        seam_host_reads_device
        seam_derived_device
        bind_root_wrong_type
        moveonly_bake_output)

set(EXPECT_seam_device_reads_host "seam_check")
set(EXPECT_seam_host_reads_device "seam_check")
set(EXPECT_seam_derived_device    "seam_check")
set(EXPECT_bind_root_wrong_type   "bind_root")
set(EXPECT_moveonly_bake_output   "copy-assignable")

foreach (cf ${CF_TESTS})
    add_executable(cf_${cf} EXCLUDE_FROM_ALL tests/compile_fail/${cf}.cpp)
    target_link_libraries(cf_${cf} PRIVATE arc)
    add_test(NAME cf_${cf}
            COMMAND ${CMAKE_COMMAND}
            -DBUILD_DIR=${CMAKE_BINARY_DIR}
            -DTARGET=cf_${cf}
            -DCONFIG=$<CONFIG>
            -DEXPECT=${EXPECT_${cf}}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/compile_fail/expect.cmake)
    # WILL_FAIL больше не нужен: скрипт сам возвращает ошибку на неверной причине
endforeach()