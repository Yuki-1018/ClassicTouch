#pragma once
#include <cstdlib>
#include <malloc.h>
inline size_t malloc_zone_pressure_relief(void*, size_t) { return 0; }
