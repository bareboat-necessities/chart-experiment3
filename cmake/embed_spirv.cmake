file(READ "${INPUT}" bytes HEX)
# SPIR-V stores 32-bit words in little-endian byte order.
string(REGEX REPLACE "(..)(..)(..)(..)" "0x\\4\\3\\2\\1,\n" words "${bytes}")
file(WRITE "${OUTPUT}"
    "#pragma once\n#include <cstdint>\nnamespace chart {\ninline constexpr std::uint32_t ${SYMBOL}[] = {\n${words}};\n}\n")
