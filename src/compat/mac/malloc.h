#pragma once
// macOS stand-in for glibc's <malloc.h> (see MacCompat.h): malloc_trim -> the default zone's pressure relief.
#include <malloc/malloc.h>
#include <stddef.h>

inline int malloc_trim(size_t) { return malloc_zone_pressure_relief(nullptr, 0) > 0 ? 1 : 0; }
