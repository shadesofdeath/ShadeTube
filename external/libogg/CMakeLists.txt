# libogg 1.3.6 (Xiph.Org, BSD-3-Clause, see COPYING): Ogg bit packing and framing, used by libvorbis and opusfile.
# Vendored unchanged from https://downloads.xiph.org/releases/ogg/libogg-1.3.6.tar.gz
# (SHA-256 83e6704730683d004d20e21b8f7f55dcb3383cdf84c0daedf30bde175f774638); only the sources the build needs.
add_library(xiph_ogg STATIC src/framing.c src/bitwise.c)
target_include_directories(xiph_ogg PUBLIC include)
if(NOT WIN32)
    # os_types.h takes ogg/config_types.h on Linux (configure generates it upstream): the <stdint.h> types.
    file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/include/ogg/config_types.h
         "#ifndef __CONFIG_TYPES_H__\n#define __CONFIG_TYPES_H__\n#include <stdint.h>\n"
         "typedef int16_t ogg_int16_t;\ntypedef uint16_t ogg_uint16_t;\ntypedef int32_t ogg_int32_t;\n"
         "typedef uint32_t ogg_uint32_t;\ntypedef int64_t ogg_int64_t;\ntypedef uint64_t ogg_uint64_t;\n#endif\n")
    target_include_directories(xiph_ogg PUBLIC ${CMAKE_CURRENT_BINARY_DIR}/include)
endif()
target_compile_options(xiph_ogg PRIVATE $<IF:$<C_COMPILER_ID:MSVC>,/W0,-w>)
