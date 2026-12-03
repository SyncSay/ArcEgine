cmake_minimum_required(VERSION 3.30)
project(untitled3 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# По умолчанию собираем в Release, если не указано иное
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Choose the type of build." FORCE)
endif()

add_executable(untitled3
        main.cpp
        Core/GrahpCore.hpp
        Core/arc.hpp
        Core/bake.hpp
        Core/bake_fusion.hpp
        Core/arc_core.hpp
)


target_include_directories(untitled3 PRIVATE Core)

# 1. Включаем IPO / LTO (Link Time Optimization) — критично для шаблонов и .hpp
include(CheckIPOSupported)
check_ipo_supported(RESULT ipo_supported OUTPUT error)
if(ipo_supported)
    set_property(TARGET untitled3 PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
endif()

# 2. Агрессивные флаги оптимизации только для Release-сборки
if(MSVC)
    target_compile_options(untitled3 PRIVATE
            $<$<CONFIG:Release>:
            /O2            # Максимальная скорость
            /Ob3           # Агрессивный инлайнинг
            /Oi            # Встроенные функции процессора (intrinsics)
            /Ot            # Приоритет скорости над размером
            /GL            # Оптимизация всей программы
            /arch:AVX2     # Векторизация (можно заменить на AVX512, если CPU тянет)
            /fp:fast       # Быстрая математика с плавающей точкой
            >
    )
    target_link_options(untitled3 PRIVATE
            $<$<CONFIG:Release>:/LTCG>
    )
else()
    # GCC / Clang
    target_compile_options(untitled3 PRIVATE
            $<$<CONFIG:Release>:
            -O3                 # Максимальный уровень оптимизации и автовекторизация
            -march=native       # Заточка под инструкции именно твоего процессора (AVX2/AVX-512)
            -mtune=native       # Планирование инструкций под микроархитектуру твоего CPU
            -flto=auto          # Многопоточная оптимизация на этапе линковки
            -fno-math-errno     # Убирает лишние проверки ошибок в math.h
            -funroll-loops      # Разворачивание циклов (ускоряет обход графов)
            >
    )
    target_link_options(untitled3 PRIVATE
            $<$<CONFIG:Release>:-flto=auto>
    )
endif()

# Отключаем assert'ы в Release
target_compile_definitions(untitled3 PRIVATE $<$<CONFIG:Release>:NDEBUG>)
