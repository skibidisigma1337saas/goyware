#pragma once
#include "core/types.h"

void InvalidatePageCache();
bool IsReadableRange(uintptr_t addr, size_t size);
bool SafeCopyRaw(uintptr_t addr, void* dst, size_t size);
bool SafeWriteRaw(uintptr_t addr, const void* src, size_t size);

template <typename T>
inline bool SafeRead(uintptr_t addr, T& out) {
    return SafeCopyRaw(addr, &out, sizeof(T));
}

template <typename T>
inline bool SafeWrite(uintptr_t addr, const T& val) {
    return SafeWriteRaw(addr, &val, sizeof(T));
}