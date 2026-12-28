# Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
# This source file is part of the Cangjie project, licensed under Apache-2.0
# with Runtime Library Exception.
#
# See https://cangjie-lang.cn/pages/LICENSE for license information.

# Loaded at the end of project(FlatBuffers), after the target toolchain is set.
# flatc is created later. Limit these options to that executable.
set(_flatc "$<STREQUAL:$<TARGET_PROPERTY:NAME>,flatc>")
set(_flatc_release "$<AND:${_flatc},$<OR:$<CONFIG:Release>,$<CONFIG:MinSizeRel>>>")

if(CMAKE_SYSTEM_NAME STREQUAL "Linux" OR CMAKE_SYSTEM_NAME STREQUAL "Android")
    # The OHOS toolchains also use CMAKE_SYSTEM_NAME=Linux.
    add_link_options(
        "$<${_flatc}:-Wl,-z,relro,-z,now,-z,noexecstack>"
        "$<${_flatc_release}:-Wl,--strip-all>")
elseif(MINGW)
    add_link_options(
        "$<${_flatc}:-Wl,--dynamicbase,--nxcompat>"
        "$<${_flatc_release}:-Wl,--strip-all>")
elseif(APPLE OR CMAKE_SYSTEM_NAME STREQUAL "Darwin" OR CMAKE_SYSTEM_NAME STREQUAL "ios")
    # The shared Darwin toolchain may supply the obsolete standalone -s.
    string(REGEX REPLACE "(^|[ \t])-s([ \t]|$)" " " CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS}")
    add_link_options("$<${_flatc_release}:-Wl,-S,-x>")
    if(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
        # Some linkers accept -bind_at_load but warn that it is ignored.
        include(CheckCXXSourceCompiles)
        function(flatc_check_bind_at_load)
            set(CMAKE_TRY_COMPILE_TARGET_TYPE EXECUTABLE)
            set(CMAKE_REQUIRED_LINK_OPTIONS "-Wl,-fatal_warnings,-bind_at_load")
            check_cxx_source_compiles("int main() { return 0; }" FLATC_HAS_BIND_AT_LOAD
                FAIL_REGEX "warning:.*bind_at_load")
        endfunction()
        flatc_check_bind_at_load()
        if(FLATC_HAS_BIND_AT_LOAD)
            add_link_options("$<${_flatc}:-Wl,-bind_at_load>")
        else()
            message(STATUS "flatc: skipping -bind_at_load after the macOS linker check")
        endif()
    endif()
endif()

unset(_flatc)
unset(_flatc_release)
