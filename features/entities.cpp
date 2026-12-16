#include "features/entities.h"
#include "core/types.h"
#include "core/memory.h"
#include "core/logger.h"

#include <cstring>
#include <utility>

std::vector<CachedPlayer> g_CachedPlayers;
int g_LastSlotsScanned = 0;
int g_LastBonesOk = 0;

namespace {
    bool IsInClientPtr(uintptr_t ptr) {
        return g_ClientBase && g_ClientSize && ptr >= g_ClientBase && ptr < (g_ClientBase + g_ClientSize);
    }

    struct LocalBoneLink {
        int a = 0;
        int b = 0;
    };

    constexpr LocalBoneLink kLocalSkeletonLinks[] = {
        { 7, 6 },{ 6, 5 },{ 5, 4 },{ 4, 3 },{ 3, 2 },{ 2, 1 },
        { 5, 8 },{ 8, 9 },{ 9, 10 },{ 10, 11 },
        { 5, 13 },{ 13, 14 },{ 14, 15 },
        { 1, 17 },{ 17, 18 },{ 18, 19 },
        { 1, 20 },{ 20, 21 },{ 21, 22 }
    };

    struct BoneScanCooldown {
        uintptr_t scene = 0;
        ULONGLONG nextRetryMs = 0;
    };

    uintptr_t                 s_SlotEnt[32768]{};
    uint8_t                   s_SlotState[32768]{};
    uintptr_t                 s_PrevLocalPawn = 0;
    uintptr_t                 s_PrevLocalVTable = 0;
    int                       s_ScanChunk = 0;
    int                       s_ScanSlot = 0;
    int                       s_SlotsAccum = 0;
    ULONGLONG                 s_LastPassDoneMs = 0;
    uintptr_t                 s_ChunkPtrs[64]{};
    std::vector<CachedPlayer> s_StagingPlayers;

    BoneScanCooldown          s_BoneCooldown[64]{};
    int                       s_BoneCooldownCur = 0;
}

bool ValidatePawnBase(uintptr_t pawn, uintptr_t localVTable, uintptr_t* outScene, Vec3* outOrigin) {
    if (!pawn || pawn < 0x10000ULL) return false;

    uintptr_t vt = 0;
    if (!SafeRead(pawn, vt) || !IsInClientPtr(vt)) return false;
    if (localVTable && vt != localVTable) return false;

    uintptr_t scene = 0;
    if (!SafeRead(pawn + Offsets::m_pGameSceneNode, scene) || scene < 0x10000ULL) return false;

    uintptr_t owner = 0;
    if (!SafeRead(scene + Offsets::scene_m_pOwner, owner) || owner != pawn) return false;

    Vec3 origin{};
    if (!SafeRead(scene + Offsets::scene_m_vecAbsOrigin, origin) || !origin.IsFinite()) return false;

    if (outScene)  *outScene = scene;
    if (outOrigin) *outOrigin = origin;
    return true;
}

bool ValidateBoneArray(uintptr_t boneArr, const Vec3& origin, Vec3 outBones[64]) {
    if (boneArr < 0x10000ULL) return false;
    BoneData raw[64]{};
    if (!SafeCopyRaw(boneArr, raw, sizeof(raw))) return false;

    int good = 0;
    for (int i = 1; i <= 22; ++i) {
        if (!raw[i].pos.IsFinite()) return false;
        if (raw[i].pos.DistTo(origin) < 130.0f) ++good;
    }
    if (good < 18) return false;

    float height = raw[7].pos.z - raw[1].pos.z;
    if (height < 5.0f || height > 90.0f) return false;

    for (int i = 0; i < 64; ++i) outBones[i] = raw[i].pos;
    return true;
}

bool FindAndReadBones(uintptr_t scene, const Vec3& origin, CachedPlayer& p) {
    int offToTry = p.boneOff ? p.boneOff : static_cast<int>(Offsets::scene_BoneArray);
    uintptr_t arr = 0;
    if (SafeRead(scene + offToTry, arr) && ValidateBoneArray(arr, origin, p.bones)) {
        p.boneArr = arr;
        p.boneOff = offToTry;
        p.bonesValid = true;
        return true;
    }

    if (p.boneOff == 0) {
        ULONGLONG nowMs = GetTickCount64();
        bool onCooldown = false;
        for (int i = 0; i < 64; ++i) {
            if (s_BoneCooldown[i].scene == scene && nowMs < s_BoneCooldown[i].nextRetryMs) {
                onCooldown = true;
                break;
            }
        }

        if (!onCooldown) {
            LogAddCacheStats(0, 0, 0, 0, 1);
            for (int off = 0x100; off <= 0x380; off += 8) {
                if (off == offToTry) continue;
                if (SafeRead(scene + off, arr) && ValidateBoneArray(arr, origin, p.bones)) {
                    p.boneArr = arr;
                    p.boneOff = off;
                    p.bonesValid = true;
                    return true;
                }
            }
            s_BoneCooldown[s_BoneCooldownCur] = { scene, nowMs + 1000 };
            s_BoneCooldownCur = (s_BoneCooldownCur + 1) & 63;
        }
    }

    p.bonesValid = false;
    return false;
}

bool IsStandardBoneHierarchy(const Vec3 bones[64], const Vec3& origin) {
    for (const auto& link : kLocalSkeletonLinks) {
        if (!bones[link.a].IsFinite() || !bones[link.b].IsFinite()) return false;
        if (bones[link.a].DistTo(origin) > 130.0f || bones[link.b].DistTo(origin) > 130.0f) return false;
        if (bones[link.a].DistTo(bones[link.b]) > 55.0f) return false;
    }
    return true;
}

void UpdateEntityCache(uintptr_t localPawn, uintptr_t localVTable) {
    ULONGLONG nowMs = GetTickCount64();

    if (localPawn != s_PrevLocalPawn || (localVTable && localVTable != s_PrevLocalVTable)) {
        s_PrevLocalPawn = localPawn;
        if (localVTable) s_PrevLocalVTable = localVTable;
        s_ScanChunk = 0;
        s_ScanSlot = 0;
        s_LastPassDoneMs = 0;
        std::memset(s_SlotState, 0, sizeof(s_SlotState));
    }

    int nonNullChunks = 0;
    int chunksScanned = 0;
    int blockFails = 0;

    if (s_ScanChunk == 0 && s_ScanSlot == 0) {
        if (s_LastPassDoneMs != 0 && (nowMs - s_LastPassDoneMs) < 350) {
            return;
        }

        uintptr_t entitySys = 0;
        if (!SafeRead(g_ClientBase + Offsets::dwEntityList, entitySys) || entitySys < 0x10000ULL) {
            g_CachedPlayers.clear();
            s_StagingPlayers.clear();
            return;
        }
        if (!SafeCopyRaw(entitySys + 0x10, s_ChunkPtrs, sizeof(s_ChunkPtrs))) {
            return;
        }

        for (int i = 0; i < 64; ++i) {
            if (s_ChunkPtrs[i] >= 0x10000ULL) ++nonNullChunks;
        }

        s_StagingPlayers.clear();
        if (s_StagingPlayers.capacity() < 32) s_StagingPlayers.reserve(32);
        s_SlotsAccum = 0;
    }

    while (s_ScanChunk < 64 && s_ChunkPtrs[s_ScanChunk] < 0x10000ULL) {
        ++s_ScanChunk;
        s_ScanSlot = 0;
    }

    if (s_ScanChunk < 64) {
        static constexpr int    kBlockSlots = 64;
        static constexpr size_t kEntityStride = 0x70;
        uint8_t blockBuf[kBlockSlots * kEntityStride]{};

        uintptr_t chunkPtr = s_ChunkPtrs[s_ScanChunk];
        uintptr_t blockAddr = chunkPtr + static_cast<uintptr_t>(s_ScanSlot) * kEntityStride;
        bool blockOk = SafeCopyRaw(blockAddr, blockBuf, sizeof(blockBuf));
        if (!blockOk) ++blockFails;

        for (int s = 0; s < kBlockSlots; ++s) {
            int globalIdx = (s_ScanChunk * 512) + s_ScanSlot + s;

            uintptr_t ent = 0;
            if (blockOk) {
                ent = *reinterpret_cast<const uintptr_t*>(blockBuf + static_cast<size_t>(s) * kEntityStride);
            }
            else {
                if (!SafeRead(blockAddr + static_cast<uintptr_t>(s) * kEntityStride, ent)) {
                    continue;
                }
            }

            if (ent < 0x10000ULL) {
                s_SlotEnt[globalIdx] = 0;
                s_SlotState[globalIdx] = 0;
                continue;
            }

            ++s_SlotsAccum;
            if (ent == localPawn) continue;

            if (s_SlotEnt[globalIdx] == ent && s_SlotState[globalIdx] == 1) {
                continue;
            }

            uintptr_t vt = 0;
            if (!SafeRead(ent, vt) || !IsInClientPtr(vt) || (localVTable && vt != localVTable)) {
                if (localVTable != 0) {
                    s_SlotEnt[globalIdx] = ent;
                    s_SlotState[globalIdx] = 1;
                }
                continue;
            }

            s_SlotEnt[globalIdx] = ent;
            s_SlotState[globalIdx] = 2;

            uintptr_t scene = 0;
            Vec3 origin{};
            if (!ValidatePawnBase(ent, localVTable, &scene, &origin)) continue;

            int hp = 0;
            if (!SafeRead(ent + Offsets::m_iHealth, hp) || hp < 1 || hp > 100) continue;

            CachedPlayer cp{};
            cp.pawn = ent;
            cp.scene = scene;
            cp.origin = origin;
            cp.health = hp;

            for (const auto& old : g_CachedPlayers) {
                if (old.pawn == ent) {
                    cp.boneOff = old.boneOff;
                    cp.boneArr = old.boneArr;
                    cp.bonesValid = old.bonesValid;
                    if (old.bonesValid) {
                        std::memcpy(cp.bones, old.bones, sizeof(cp.bones));
                    }
                    break;
                }
            }
            s_StagingPlayers.push_back(cp);
        }

        ++chunksScanned;
        s_ScanSlot += kBlockSlots;
        if (s_ScanSlot >= 512) {
            s_ScanSlot = 0;
            ++s_ScanChunk;
        }
    }

    while (s_ScanChunk < 64 && s_ChunkPtrs[s_ScanChunk] < 0x10000ULL) {
        ++s_ScanChunk;
        s_ScanSlot = 0;
    }

    if (s_ScanChunk >= 64) {
        g_LastSlotsScanned = s_SlotsAccum;
        g_CachedPlayers = s_StagingPlayers;
        s_ScanChunk = 0;
        s_ScanSlot = 0;
        s_LastPassDoneMs = nowMs;
    }

    LogAddCacheStats(chunksScanned, nonNullChunks, blockFails, 0, 0);
}