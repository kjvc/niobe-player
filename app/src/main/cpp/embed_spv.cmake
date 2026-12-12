file(READ "${VERT_SPV}" VERT_HEX HEX)
file(READ "${FRAG_SPV}" FRAG_HEX HEX)
file(READ "${PYR_SPV}" PYR_HEX HEX)
file(READ "${CUT_SPV}" CUT_HEX HEX)
file(READ "${FLOW_SPV}" FLOW_HEX HEX)
file(READ "${SYNTH_SPV}" SYNTH_HEX HEX)

string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1, " VERT_BYTES "${VERT_HEX}")
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1, " FRAG_BYTES "${FRAG_HEX}")
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1, " PYR_BYTES "${PYR_HEX}")
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1, " CUT_BYTES "${CUT_HEX}")
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1, " FLOW_BYTES "${FLOW_HEX}")
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1, " SYNTH_BYTES "${SYNTH_HEX}")

file(WRITE "${OUT_HEADER}" "#pragma once\n#include <cstdint>\n#include <cstddef>\n\n"
    "alignas(4) static constexpr uint8_t kDisplayVertSpv[] = { ${VERT_BYTES} };\n"
    "alignas(4) static constexpr uint8_t kDisplayFragSpv[] = { ${FRAG_BYTES} };\n"
    "alignas(4) static constexpr uint8_t kLumaPyramidCompSpv[] = { ${PYR_BYTES} };\n"
    "alignas(4) static constexpr uint8_t kSceneCutCompSpv[] = { ${CUT_BYTES} };\n"
    "alignas(4) static constexpr uint8_t kOpticalFlowCompSpv[] = { ${FLOW_BYTES} };\n"
    "alignas(4) static constexpr uint8_t kSynthesizeCompSpv[] = { ${SYNTH_BYTES} };\n")
