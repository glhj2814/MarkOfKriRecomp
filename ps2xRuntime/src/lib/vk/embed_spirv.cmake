# cmake -DIN=<file.spv> -DOUT=<file.h> -DSYM=<name> -P embed_spirv.cmake
file(READ "${IN}" hex HEX)
string(LENGTH "${hex}" n)
math(EXPR rem "${n} % 8")
if(NOT rem EQUAL 0)
    message(FATAL_ERROR "${IN} is not a whole number of 32-bit words")
endif()
# SPIR-V words are little-endian: bytes b0 b1 b2 b3 -> 0xb3b2b1b0
string(REGEX REPLACE "([0-9a-f][0-9a-f])([0-9a-f][0-9a-f])([0-9a-f][0-9a-f])([0-9a-f][0-9a-f])" "0x\\4\\3\\2\\1u," words "${hex}")
string(REGEX REPLACE "(([^,]*,){8})" "\\1\n    " words "${words}")
file(WRITE "${OUT}" "// Generated from ${IN} by embed_spirv.cmake - do not edit\n#pragma once\n#include <cstdint>\nstatic const uint32_t ${SYM}[] = {\n    ${words}\n};\n")
