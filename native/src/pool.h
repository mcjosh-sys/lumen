// Internal access to lumen_pool (pool.cpp) for the rest of liblumen.
#pragma once

#include "lumen_core.h"

typedef struct AHardwareBuffer AHardwareBuffer;

namespace lumen {

// Pool buffer index, owned by the pool, or null.
AHardwareBuffer* pool_buffer(const lumen_pool* p, int index);

}  // namespace lumen
