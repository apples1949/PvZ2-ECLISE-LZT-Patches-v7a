#ifndef LEGACY_PATCHES_H
#define LEGACY_PATCHES_H

#include <cstdint>

namespace legacy_patches {
// 在引擎就绪（已拿到 libPVZ2 基址）后调用一次；幂等。
void install(uintptr_t base);
} // namespace legacy_patches

#endif
