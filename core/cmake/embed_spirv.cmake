# Converts a SPIR-V binary into a C++ header with an explicitly named array.
# Usage: cmake -DIN=a.spv -DOUT=b.h -DSYM=fg_shader_foo -P embed_spirv.cmake
file(READ "${IN}" _hex HEX)
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," _bytes "${_hex}")
file(WRITE "${OUT}"
    "#pragma once\n"
    "#include <stdint.h>\n"
    "alignas(4) static const uint8_t ${SYM}_bytes[] = {${_bytes}};\n"
    "static const uint32_t* const ${SYM} = reinterpret_cast<const uint32_t*>(${SYM}_bytes);\n"
    "static const unsigned ${SYM}_size = sizeof(${SYM}_bytes);\n")
