# usage: cmake -DBUILD_DIR=.. -DTARGET=.. -DEXPECT=<regex> [-DCONFIG=..] -P expect.cmake
if (NOT DEFINED BUILD_DIR OR NOT DEFINED TARGET OR NOT DEFINED EXPECT)
    message(FATAL_ERROR "expect.cmake: нужны BUILD_DIR, TARGET, EXPECT")
endif()

set(_cmd ${CMAKE_COMMAND} --build ${BUILD_DIR} --target ${TARGET})
if (DEFINED CONFIG AND NOT CONFIG STREQUAL "")
    list(APPEND _cmd --config ${CONFIG})
endif()

execute_process(COMMAND ${_cmd}
        OUTPUT_VARIABLE _out ERROR_VARIABLE _err RESULT_VARIABLE _rc)
set(_log "${_out}${_err}")

if (_rc EQUAL 0)
    message(FATAL_ERROR "${TARGET}: СОБРАЛСЯ, а обязан падать")
endif()

# [GUARD] падение на ненайденном include — это не тест, а сломанный путь
if (_log MATCHES "fatal error:.*(No such file|Нет такого файла)")
    message(FATAL_ERROR
            "${TARGET}: упал на ненайденном include — тест ничего не проверяет\n${_log}")
endif()

if (NOT _log MATCHES "${EXPECT}")
    message(FATAL_ERROR
            "${TARGET}: упал не по той причине (ожидали /${EXPECT}/)\n${_log}")
endif()

message(STATUS "${TARGET}: упал по ожидаемой причине /${EXPECT}/")