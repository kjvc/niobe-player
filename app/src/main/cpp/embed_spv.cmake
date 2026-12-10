# Converts compiled SPIR-V binaries into an aligned C++ uint8_t header
file(READ "${VERT_SPV}" VERT_HEX HEX)
file(READ "${FRAG_SPV}" FRAG_HEX HEX)

string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1, " VERT_BYTES "${VERT_HEX}")
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1, " FRAG_BYTES "${FRAG_HEX}")

file(WRITE "${OUT_HEADER}" "#pragma once\n#include <cstdint>\n#include <cstddef>\n\n"
    "alignas(4) static constexpr uint8_t kDisplayVertSpv[] = { ${VERT_BYTES} };\n"
    "alignas(4) static constexpr uint8_t kDisplayFragSpv[] = { ${FRAG_BYTES} };\n")
