# PROJECT:     LiberNT host-native tests
# LICENSE:     GPL-2.0-or-later (https://spdx.org/licenses/GPL-2.0-or-later)
# PURPOSE:     Verify STORAGE_QUERY_DEPENDENT_VOLUME_RESPONSE in XDK iotypes.h uses WDK ANYSIZE_ARRAY (valid ISO C11)
# COPYRIGHT:   Copyright 2026 LiberNT
#
# cmake -DIOTYPES=<sdk/include/xdk/iotypes.h> -DCC=<c compiler> -DCOMPILER_ID=<id>
#       -DWORK=<scratch dir> -P xdk_dependent_volume_union.cmake

cmake_minimum_required(VERSION 3.16)

foreach(_var IOTYPES CC WORK)
    if(NOT DEFINED ${_var} OR "${${_var}}" STREQUAL "")
        message(FATAL_ERROR "xdk_dependent_volume_union.cmake: ${_var} is not set")
    endif()
endforeach()

set(CHECKS 0)
set(FAILURES 0)

function(extract_typedef Out Text StartMarker EndMarker)
    set(${Out} "" PARENT_SCOPE)
    string(FIND "${Text}" "${StartMarker}" Begin)
    if(Begin LESS 0)
        return()
    endif()
    string(SUBSTRING "${Text}" ${Begin} -1 Tail)
    string(FIND "${Tail}" "${EndMarker}" End)
    if(End LESS 0)
        return()
    endif()
    string(LENGTH "${EndMarker}" EndLen)
    math(EXPR Len "${End} + ${EndLen}")
    string(SUBSTRING "${Tail}" 0 ${Len} Block)
    set(${Out} "${Block}" PARENT_SCOPE)
endfunction()

file(READ "${IOTYPES}" IoTypes)
extract_typedef(VstDecl "${IoTypes}"
    "typedef struct _VIRTUAL_STORAGE_TYPE {"
    "} VIRTUAL_STORAGE_TYPE, *PVIRTUAL_STORAGE_TYPE;")
extract_typedef(Lev1Decl "${IoTypes}"
    "typedef struct _STORAGE_QUERY_DEPENDENT_VOLUME_LEV1_ENTRY {"
    "} STORAGE_QUERY_DEPENDENT_VOLUME_LEV1_ENTRY, *PSTORAGE_QUERY_DEPENDENT_VOLUME_LEV1_ENTRY;")
extract_typedef(Lev2Decl "${IoTypes}"
    "typedef struct _STORAGE_QUERY_DEPENDENT_VOLUME_LEV2_ENTRY {"
    "} STORAGE_QUERY_DEPENDENT_VOLUME_LEV2_ENTRY, *PSTORAGE_QUERY_DEPENDENT_VOLUME_LEV2_ENTRY;")
extract_typedef(RespDecl "${IoTypes}"
    "typedef struct _STORAGE_QUERY_DEPENDENT_VOLUME_RESPONSE {"
    "} STORAGE_QUERY_DEPENDENT_VOLUME_RESPONSE, *PSTORAGE_QUERY_DEPENDENT_VOLUME_RESPONSE;")

math(EXPR CHECKS "${CHECKS} + 1")
if(VstDecl STREQUAL "" OR Lev1Decl STREQUAL "" OR Lev2Decl STREQUAL "" OR RespDecl STREQUAL "")
    math(EXPR FAILURES "${FAILURES} + 1")
    message("FAIL: extract declarations from ${IOTYPES}")
    file(REMOVE_RECURSE "${WORK}")
    message("${CHECKS} checks, ${FAILURES} failures")
    message(FATAL_ERROR "Failed to extract STORAGE_QUERY_DEPENDENT_VOLUME_RESPONSE from ${IOTYPES}")
endif()

file(REMOVE_RECURSE "${WORK}")
file(MAKE_DIRECTORY "${WORK}")

set(ProbeC "${WORK}/probe.c")
set(ProbeBin "${WORK}/probe")
if(CMAKE_HOST_WIN32)
    set(ProbeBin "${WORK}/probe.exe")
endif()

file(WRITE "${ProbeC}"
"#include <stddef.h>\n"
"#include <stdint.h>\n"
"#include <stdio.h>\n"
"\n"
"typedef uint32_t ULONG;\n"
"typedef uint16_t USHORT;\n"
"typedef uint8_t UCHAR;\n"
"typedef struct _GUID {\n"
"    ULONG Data1;\n"
"    USHORT Data2;\n"
"    USHORT Data3;\n"
"    UCHAR Data4[8];\n"
"} GUID;\n"
"\n"
"#define ANYSIZE_ARRAY 1\n"
"#define _ANONYMOUS_UNION\n"
"#define DUMMYUNIONNAME\n"
"\n"
"${VstDecl}\n\n"
"${Lev1Decl}\n\n"
"${Lev2Decl}\n\n"
"${RespDecl}\n\n"
"int main(void)\n"
"{\n"
"    int fail = 0;\n"
"    if (sizeof(VIRTUAL_STORAGE_TYPE) != 20) { printf(\"VST=%zu\\n\", sizeof(VIRTUAL_STORAGE_TYPE)); fail++; }\n"
"    if (sizeof(STORAGE_QUERY_DEPENDENT_VOLUME_LEV1_ENTRY) != 32) { printf(\"LEV1=%zu\\n\", sizeof(STORAGE_QUERY_DEPENDENT_VOLUME_LEV1_ENTRY)); fail++; }\n"
"    if (sizeof(STORAGE_QUERY_DEPENDENT_VOLUME_LEV2_ENTRY) != 68) { printf(\"LEV2=%zu\\n\", sizeof(STORAGE_QUERY_DEPENDENT_VOLUME_LEV2_ENTRY)); fail++; }\n"
"    if (offsetof(STORAGE_QUERY_DEPENDENT_VOLUME_RESPONSE, ResponseLevel) != 0) fail++;\n"
"    if (offsetof(STORAGE_QUERY_DEPENDENT_VOLUME_RESPONSE, NumberEntries) != 4) fail++;\n"
"    if (offsetof(STORAGE_QUERY_DEPENDENT_VOLUME_RESPONSE, Lev1Depends) != 8) fail++;\n"
"    if (offsetof(STORAGE_QUERY_DEPENDENT_VOLUME_RESPONSE, Lev2Depends) != 8) fail++;\n"
"    if (sizeof(STORAGE_QUERY_DEPENDENT_VOLUME_RESPONSE) != 76) { printf(\"RESP=%zu\\n\", sizeof(STORAGE_QUERY_DEPENDENT_VOLUME_RESPONSE)); fail++; }\n"
"    if (sizeof(((STORAGE_QUERY_DEPENDENT_VOLUME_RESPONSE *)0)->Lev1Depends) != 32) fail++;\n"
"    if (sizeof(((STORAGE_QUERY_DEPENDENT_VOLUME_RESPONSE *)0)->Lev2Depends) != 68) fail++;\n"
"    printf(\"layout: 10 checks, %d failures\\n\", fail);\n"
"    return fail ? 1 : 0;\n"
"}\n"
)

if(COMPILER_ID STREQUAL "MSVC")
    set(StrictCmd "${CC}" /nologo /std:c11 /permissive- /W4 /WX /c "${ProbeC}" "/Fo${WORK}/strict.obj")
    set(BuildCmd "${CC}" /nologo /W4 /WX "${ProbeC}" "/Fe${ProbeBin}")
else()
    set(StrictCmd "${CC}" -std=c11 -pedantic-errors -Wall -Wextra -Werror -fsyntax-only "${ProbeC}")
    set(BuildCmd "${CC}" -Wall -Wextra -Werror "${ProbeC}" -o "${ProbeBin}")
endif()

math(EXPR CHECKS "${CHECKS} + 1")
execute_process(COMMAND ${StrictCmd} RESULT_VARIABLE StrictRes OUTPUT_VARIABLE StrictOut ERROR_VARIABLE StrictErr)
if(NOT StrictRes EQUAL 0)
    math(EXPR FAILURES "${FAILURES} + 1")
    message("FAIL: strict C11 compile (${StrictRes}): ${StrictErr}${StrictOut}")
endif()

math(EXPR CHECKS "${CHECKS} + 1")
execute_process(COMMAND ${BuildCmd} RESULT_VARIABLE BuildRes OUTPUT_VARIABLE BuildOut ERROR_VARIABLE BuildErr)
if(NOT BuildRes EQUAL 0)
    math(EXPR FAILURES "${FAILURES} + 1")
    message("FAIL: default compile (${BuildRes}): ${BuildErr}${BuildOut}")
endif()

math(EXPR CHECKS "${CHECKS} + 1")
if(BuildRes EQUAL 0 AND EXISTS "${ProbeBin}")
    execute_process(COMMAND "${ProbeBin}" RESULT_VARIABLE RunRes OUTPUT_VARIABLE RunOut ERROR_VARIABLE RunErr)
    if(NOT RunRes EQUAL 0)
        math(EXPR FAILURES "${FAILURES} + 1")
        message("FAIL: WDK layout check (${RunRes}): ${RunOut}${RunErr}")
    else()
        string(STRIP "${RunOut}" RunOut)
        message("${RunOut}")
    endif()
else()
    math(EXPR FAILURES "${FAILURES} + 1")
    message("FAIL: WDK layout check skipped because probe failed to compile")
endif()

file(REMOVE_RECURSE "${WORK}")
message("${CHECKS} checks, ${FAILURES} failures")
if(FAILURES)
    message(FATAL_ERROR "STORAGE_QUERY_DEPENDENT_VOLUME_RESPONSE failed ISO C11 / WDK layout checks")
endif()
