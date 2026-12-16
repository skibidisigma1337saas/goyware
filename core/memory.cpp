#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <Windows.h>
#include <cstdint>
#include <cstring>

#include "core/memory.h"

namespace {
    struct RegionCacheEntry {
        uintptr_t base = 0;
        uintptr_t end = 0;
        ULONGLONG expireMs = 0;
        bool      ok = false;
    };

    struct PageHashEntry {
        uintptr_t page = 0;
        uintptr_t regStart = 0;
        uintptr_t regEnd = 0;
        ULONGLONG expireMs = 0;
        bool      ok = false;
    };

    constexpr int kMruCount = 16;
    constexpr int kRegCount = 4096;
    constexpr int kPageBuckets = 16384;

    RegionCacheEntry g_Mru[kMruCount]{};
    int              g_MruCursor = 0;

    RegionCacheEntry g_RegCache[kRegCount]{};
    int              g_RegCursor = 0;

    PageHashEntry    g_PageHash[kPageBuckets]{};

    inline uint32_t HashPage(uintptr_t page) {
        return static_cast<uint32_t>(page ^ (page >> 14) ^ (page >> 28)) & (kPageBuckets - 1);
    }

    inline void StoreMru(uintptr_t base, uintptr_t end, ULONGLONG expireMs, bool ok) {
        g_Mru[g_MruCursor] = { base, end, expireMs, ok };
        g_MruCursor = (g_MruCursor + 1) & (kMruCount - 1);
    }

    void EvictAddressFromCache(uintptr_t addr) {
        uintptr_t page = addr >> 12;
        uint32_t  hidx = HashPage(page);
        if (g_PageHash[hidx].page == page ||
            (g_PageHash[hidx].regStart && addr >= g_PageHash[hidx].regStart && addr < g_PageHash[hidx].regEnd)) {
            g_PageHash[hidx] = {};
        }

        for (int i = 0; i < kMruCount; ++i) {
            if (g_Mru[i].base && addr >= g_Mru[i].base && addr < g_Mru[i].end) {
                g_Mru[i] = {};
            }
        }

        for (int i = 0; i < kRegCount; ++i) {
            if (g_RegCache[i].base && addr >= g_RegCache[i].base && addr < g_RegCache[i].end) {
                g_RegCache[i] = {};
            }
        }
    }

    bool CopyRawSEH(uintptr_t addr, void* dst, size_t size) {
        __try {
            std::memcpy(dst, reinterpret_cast<const void*>(addr), size);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool WriteRawSEH(uintptr_t addr, const void* src, size_t size) {
        __try {
            std::memcpy(reinterpret_cast<void*>(addr), src, size);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }
}

void InvalidatePageCache() {
    // Персистентный кэш (TTL 5..7 мин + мгновенный SEH-эвикшен при освобождении страниц)
}

bool IsReadableRange(uintptr_t addr, size_t size) {
    if (addr < 0x10000ULL || addr > 0x7FFFFFFFFFFFULL) return false;
    if (size == 0 || size > 0x10000000ULL) return false;
    uintptr_t endAddr = addr + size;
    if (endAddr < addr || endAddr > 0x7FFFFFFFFFFFULL) return false;

    ULONGLONG nowMs = GetTickCount64();
    uintptr_t cur = addr;

    while (cur < endAddr) {
        bool found = false;
        for (int i = 0; i < kMruCount; ++i) {
            const RegionCacheEntry& m = g_Mru[i];
            if (m.base && cur >= m.base && cur < m.end && nowMs < m.expireMs) {
                if (!m.ok) return false;
                cur = m.end;
                found = true;
                break;
            }
        }
        if (found) continue;

        uintptr_t page = cur >> 12;
        uint32_t  hidx = HashPage(page);
        const PageHashEntry& ph = g_PageHash[hidx];
        if (ph.page == page && ph.regStart && cur >= ph.regStart && cur < ph.regEnd && nowMs < ph.expireMs) {
            if (!ph.ok) return false;
            StoreMru(ph.regStart, ph.regEnd, ph.expireMs, true);
            cur = ph.regEnd;
            continue;
        }

        for (int i = 0; i < kRegCount; ++i) {
            const RegionCacheEntry& r = g_RegCache[i];
            if (r.base && cur >= r.base && cur < r.end && nowMs < r.expireMs) {
                g_PageHash[hidx] = { page, r.base, r.end, r.expireMs, r.ok };
                StoreMru(r.base, r.end, r.expireMs, r.ok);
                if (!r.ok) return false;
                cur = r.end;
                found = true;
                break;
            }
        }
        if (found) continue;

        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<LPCVOID>(cur), &mbi, sizeof(mbi)) != sizeof(mbi)) {
            return false;
        }

        bool ok = (mbi.State == MEM_COMMIT) &&
            ((mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
                PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0) &&
            ((mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) == 0);

        uintptr_t regStart = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
        uintptr_t regEnd = regStart + mbi.RegionSize;
        if (regEnd <= cur) return false;

        ULONGLONG ttl = 300000ULL + static_cast<ULONGLONG>((g_RegCursor & 63) * 2000);
        ULONGLONG expireMs = nowMs + ttl;

        g_RegCache[g_RegCursor] = { regStart, regEnd, expireMs, ok };
        g_RegCursor = (g_RegCursor + 1) & (kRegCount - 1);

        g_PageHash[hidx] = { page, regStart, regEnd, expireMs, ok };
        StoreMru(regStart, regEnd, expireMs, ok);

        if (!ok) return false;
        cur = regEnd;
    }

    return true;
}

bool SafeCopyRaw(uintptr_t addr, void* dst, size_t size) {
    if (!dst || !IsReadableRange(addr, size)) return false;
    if (CopyRawSEH(addr, dst, size)) return true;

    EvictAddressFromCache(addr);
    return false;
}

bool SafeWriteRaw(uintptr_t addr, const void* src, size_t size) {
    if (!src || size == 0 || addr < 0x10000ULL || addr > 0x7FFFFFFFFFFFULL) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<LPCVOID>(addr), &mbi, sizeof(mbi)) != sizeof(mbi)) return false;
    if (mbi.State != MEM_COMMIT) return false;
    if ((mbi.Protect & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) == 0)
        return false;
    if ((mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0)
        return false;

    return WriteRawSEH(addr, src, size);
}