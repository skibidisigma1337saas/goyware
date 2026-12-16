#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <Windows.h>
#include <cstdint>
#include <cstdio>
#include <cstring>

// Безопасное подключение MinHook
#if __has_include("MinHook.h")
#include "MinHook.h"
#elif __has_include("../MinHook.h")
#include "../MinHook.h"
#elif __has_include(<MinHook.h>)
#include <MinHook.h>
#else
extern "C" {
    typedef enum MH_STATUS { MH_UNKNOWN = -1, MH_OK = 0 } MH_STATUS;
    MH_STATUS __stdcall MH_Initialize(void);
    MH_STATUS __stdcall MH_CreateHook(void* pTarget, void* pDetour, void** ppOriginal);
    MH_STATUS __stdcall MH_EnableHook(void* pTarget);
    MH_STATUS __stdcall MH_DisableHook(void* pTarget);
}
#endif

// Логирование
extern void LogEvent(const char* fmt, ...);
extern void LogFlush();

// Глобальные переменные настроек
bool  g_bChamsEnabled = true;
bool  g_bChamsXQZ = true;
bool  g_bChamsEnemyOnly = true;
float g_flChamsColorVis[4] = { 1.0f, 0.0f, 1.0f, 1.0f }; // Magenta (в поле зрения)
float g_flChamsColorXQZ[4] = { 0.0f, 1.0f, 1.0f, 1.0f }; // Cyan (за стеной)

namespace {
    using DrawArrayFn = bool(__fastcall*)(
        void* pSceneAnimatableObject,
        void* dxCtx,
        void* drawList,
        int   count,
        void* a5,
        void* a6,
        void* a7,
        void* a8,
        void* a9,
        void* a10
        );

    DrawArrayFn oDrawArray = nullptr;

    void* g_pCustomChamsMat = nullptr;
    void* g_pEngineVisMat = nullptr;
    bool     g_bMaterialsInit = false;
    uint64_t g_LocalPawn = 0;
    uint8_t  g_LocalTeam = 0;

    inline bool IsValidMaterialPtr(void* ptr) {
        if (!ptr || reinterpret_cast<uintptr_t>(ptr) < 0x10000 || reinterpret_cast<uintptr_t>(ptr) > 0x7FFFFFFFFFFF) {
            return false;
        }
        __try {
            uintptr_t vtbl = *reinterpret_cast<uintptr_t*>(ptr);
            if (vtbl < 0x10000 || vtbl > 0x7FFFFFFFFFFF) return false;
            if (IsBadReadPtr(reinterpret_cast<void*>(vtbl), 8)) return false;
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    const char* SafeGetMaterialName(void* pMat) {
        if (!IsValidMaterialPtr(pMat)) return nullptr;
        __try {
            static const uintptr_t candidateOffsets[] = { 0x10, 0x18, 0x20, 0x28, 0x08, 0x30 };
            for (uintptr_t off : candidateOffsets) {
                const char* pName = *reinterpret_cast<const char**>(reinterpret_cast<uintptr_t>(pMat) + off);
                if (pName && !IsBadReadPtr(pName, 4)) {
                    if (pName[0] >= 0x20 && pName[0] <= 0x7E) {
                        if (strchr(pName, '/') != nullptr || strstr(pName, ".vmat") != nullptr) {
                            return pName;
                        }
                    }
                }
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            return nullptr;
        }
        return nullptr;
    }

    void* UnwrapMaterialHandle(void* outHandle) {
        if (!outHandle) return nullptr;
        __try {
            void* pData = *reinterpret_cast<void**>(outHandle);
            if (IsValidMaterialPtr(pData)) {
                LogEvent("[CHAMS] Successfully unwrapped CMaterial2*: %p", pData);
                return pData;
            }
            if (IsValidMaterialPtr(outHandle)) {
                LogEvent("[CHAMS] outHandle is directly CMaterial2*: %p", outHandle);
                return outHandle;
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            LogEvent("[CHAMS] Exception during unwrapping outHandle");
        }
        return nullptr;
    }

    struct SavedPrimitive {
        void** pMatSlot1;
        void* pOrigMat1;
        void** pMatSlot2;
        void* pOrigMat2;
        uint8_t* pColorBytes;
        uint8_t  origColor[4];
    };

    bool __fastcall hkDrawArray(
        void* pSceneAnimatableObject,
        void* dxCtx,
        void* drawList,
        int   count,
        void* a5,
        void* a6,
        void* a7,
        void* a8,
        void* a9,
        void* a10
    ) {
        if (!drawList || count <= 0) {
            return oDrawArray(pSceneAnimatableObject, dxCtx, drawList, count, a5, a6, a7, a8, a9, a10);
        }

        // Автозахват оригинального материала видимости Valve
        for (int i = 0; i < count && i < 8; ++i) {
            uint8_t* pElem = reinterpret_cast<uint8_t*>(drawList) + (i * 0x70);
            void* curMat = *reinterpret_cast<void**>(pElem + 0x20);
            const char* name = SafeGetMaterialName(curMat);
            if (name && strstr(name, "player_visibility_datacolor.vmat")) {
                if (!g_pEngineVisMat) {
                    g_pEngineVisMat = curMat;
                    LogEvent("[CHAMS] Engine player_visibility_datacolor.vmat captured = %p", curMat);
                    LogFlush();
                }
            }
        }

        if (!g_bChamsEnabled) {
            return oDrawArray(pSceneAnimatableObject, dxCtx, drawList, count, a5, a6, a7, a8, a9, a10);
        }

        void* pTargetMat = nullptr;
        if (g_pCustomChamsMat && IsValidMaterialPtr(g_pCustomChamsMat)) {
            pTargetMat = g_pCustomChamsMat;
        }
        else if (g_pEngineVisMat && IsValidMaterialPtr(g_pEngineVisMat)) {
            pTargetMat = g_pEngineVisMat;
        }

        if (!pTargetMat) {
            return oDrawArray(pSceneAnimatableObject, dxCtx, drawList, count, a5, a6, a7, a8, a9, a10);
        }

        SavedPrimitive saved[32]{};
        int savedCount = 0;

        __try {
            for (int i = 0; i < count && savedCount < 32; ++i) {
                uint8_t* pElem = reinterpret_cast<uint8_t*>(drawList) + (i * 0x70);
                void** pMatSlot1 = reinterpret_cast<void**>(pElem + 0x20);
                void** pMatSlot2 = reinterpret_cast<void**>(pElem + 0x28);

                void* curMat = *pMatSlot1;
                const char* name = SafeGetMaterialName(curMat);
                if (!name) continue;

                // 1. Исключаем руки, перчатки, рукава и оружие игрока
                if (strstr(name, "sleeve") != nullptr ||
                    strstr(name, "arms") != nullptr ||
                    strstr(name, "glove") != nullptr ||
                    strstr(name, "v_models") != nullptr ||
                    strstr(name, "weapons/") != nullptr ||
                    strstr(name, "shared/arms") != nullptr) {
                    continue;
                }

                // 2. Применяем ко всем компонентам моделей персонажей (голова, тело, ноги)
                bool isCharacter = (strstr(name, "characters/models/") != nullptr) ||
                    (strstr(name, "_balaclava_") != nullptr) ||
                    (strstr(name, "_body_") != nullptr) ||
                    (strstr(name, "_legs_") != nullptr);

                if (isCharacter) {
                    saved[savedCount].pMatSlot1 = pMatSlot1;
                    saved[savedCount].pOrigMat1 = curMat;
                    saved[savedCount].pMatSlot2 = pMatSlot2;
                    saved[savedCount].pOrigMat2 = *pMatSlot2;

                    saved[savedCount].pColorBytes = pElem + 0x40;
                    memcpy(saved[savedCount].origColor, pElem + 0x40, 4);

                    // Устанавливаем чамс-материал
                    *pMatSlot1 = pTargetMat;
                    *pMatSlot2 = pTargetMat;

                    // Модуляция цвета: видимый цвет (Magenta)
                    pElem[0x40] = static_cast<uint8_t>(g_flChamsColorVis[0] * 255.0f);
                    pElem[0x41] = static_cast<uint8_t>(g_flChamsColorVis[1] * 255.0f);
                    pElem[0x42] = static_cast<uint8_t>(g_flChamsColorVis[2] * 255.0f);
                    pElem[0x43] = static_cast<uint8_t>(g_flChamsColorVis[3] * 255.0f);

                    savedCount++;
                }
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {}

        // Если включен XQZ (сквозь стены) и есть модели врагов, делаем проход XQZ цвета
        if (g_bChamsXQZ && savedCount > 0) {
            for (int i = 0; i < savedCount; ++i) {
                saved[i].pColorBytes[0] = static_cast<uint8_t>(g_flChamsColorXQZ[0] * 255.0f);
                saved[i].pColorBytes[1] = static_cast<uint8_t>(g_flChamsColorXQZ[1] * 255.0f);
                saved[i].pColorBytes[2] = static_cast<uint8_t>(g_flChamsColorXQZ[2] * 255.0f);
                saved[i].pColorBytes[3] = static_cast<uint8_t>(g_flChamsColorXQZ[3] * 255.0f);
            }
            oDrawArray(pSceneAnimatableObject, dxCtx, drawList, count, a5, a6, a7, a8, a9, a10);

            // Возвращаем видимый цвет для второго прохода поверх
            for (int i = 0; i < savedCount; ++i) {
                saved[i].pColorBytes[0] = static_cast<uint8_t>(g_flChamsColorVis[0] * 255.0f);
                saved[i].pColorBytes[1] = static_cast<uint8_t>(g_flChamsColorVis[1] * 255.0f);
                saved[i].pColorBytes[2] = static_cast<uint8_t>(g_flChamsColorVis[2] * 255.0f);
                saved[i].pColorBytes[3] = static_cast<uint8_t>(g_flChamsColorVis[3] * 255.0f);
            }
        }

        // Отрисовка
        bool ret = oDrawArray(pSceneAnimatableObject, dxCtx, drawList, count, a5, a6, a7, a8, a9, a10);

        // ОБЯЗАТЕЛЬНОЕ ВОССТАНОВЛЕНИЕ: возвращаем оригинальные материалы
        for (int i = 0; i < savedCount; ++i) {
            *saved[i].pMatSlot1 = saved[i].pOrigMat1;
            *saved[i].pMatSlot2 = saved[i].pOrigMat2;
            memcpy(saved[i].pColorBytes, saved[i].origColor, 4);
        }

        return ret;
    }
}

// -----------------------------------------------------------------------------
// Экспортируемые функции для hooks.cpp и menu.cpp
// -----------------------------------------------------------------------------

void EnsureChamsMaterials() {
    if (g_bMaterialsInit) return;
    g_bMaterialsInit = true;

    HMODULE hMatSys = GetModuleHandleA("materialsystem2.dll");
    HMODULE hTier0 = GetModuleHandleA("tier0.dll");
    HMODULE hClient = GetModuleHandleA("client.dll");

    if (!hMatSys) return;

    using CreateInterfaceFn = void* (*)(const char*, int*);
    CreateInterfaceFn matSysFactory = reinterpret_cast<CreateInterfaceFn>(GetProcAddress(hMatSys, "CreateInterface"));
    if (!matSysFactory) return;

    void* pMatSys = matSysFactory("VMaterialSystem2_001", nullptr);
    if (!pMatSys) return;

    using KV3CtorFn = void* (*)(void*, __int64, __int64);
    using LoadKV3Fn = bool (*)(void*, void*, const char*, const void*, const char*, unsigned int);
    using CreateMatFn = void* (__fastcall*)(void*, void**, const char*, void*, __int64, __int64);

    KV3CtorFn fnKV3Ctor = nullptr;
    LoadKV3Fn fnLoadKV3 = nullptr;

    if (hClient) {
        fnKV3Ctor = reinterpret_cast<KV3CtorFn>(reinterpret_cast<uintptr_t>(hClient) + 0x19B64D0);
    }
    if (hTier0) {
        // Точное манглированное имя в tier0.dll Build 14184: exp[931]
        fnLoadKV3 = reinterpret_cast<LoadKV3Fn>(GetProcAddress(hTier0, "?LoadKV3@@YA_NPEAVKeyValues3@@PEAVCUtlString@@PEBDAEBUKV3ID_t@@2I@Z"));
        if (!fnLoadKV3) {
            fnLoadKV3 = reinterpret_cast<LoadKV3Fn>(reinterpret_cast<uintptr_t>(hTier0) + 0x1249E0);
        }
    }

    void** pMatSysVt = *reinterpret_cast<void***>(pMatSys);
    CreateMatFn fnCreateMat = reinterpret_cast<CreateMatFn>(pMatSysVt[29]);

    if (!fnKV3Ctor || !fnLoadKV3 || !fnCreateMat) {
        LogEvent("[CHAMS] Missing required functions (Ctor=%p, Load=%p, Create=%p)", fnKV3Ctor, fnLoadKV3, fnCreateMat);
        return;
    }

    alignas(16) uint8_t kvBuffer[512]{};
    void* pKV3 = fnKV3Ctor(kvBuffer, 0, 0);
    if (!pKV3) pKV3 = kvBuffer;

    alignas(16) uint8_t dummyKV3ID[64]{};

    // Нативный шейдер персонажей Source 2 с отключенным Z-буфером
    const char vmatData[] =
        "<!-- kv3 encoding:text:version{e21c7f3c-8a33-41c5-9977-a76d3a32aa0d} "
        "format:generic:version{7412167c-06e9-4698-aff2-e63eb59037e7} -->\n"
        "{\n"
        "    shader = \"csgo_character.vfx\"\n"
        "    F_DISABLE_Z_BUFFERING = 1\n"
        "    F_DISABLE_Z_PREPASS = 1\n"
        "    F_DISABLE_Z_WRITE = 1\n"
        "    g_tColor = resource:\"materials/dev/primary_white_color_tga_f7b257f6.vtex\"\n"
        "}\n";

    LogEvent("[CHAMS] Compiling custom csgo_character.vfx KV3 material...");
    if (fnLoadKV3(pKV3, nullptr, vmatData, dummyKV3ID, nullptr, 0)) {
        void* outHandle = nullptr;
        fnCreateMat(pMatSys, &outHandle, "materials/dev/goyware_chams_char.vmat", pKV3, 0, 1);
        g_pCustomChamsMat = UnwrapMaterialHandle(outHandle);
        LogEvent("[CHAMS] Compiled custom material = %p", g_pCustomChamsMat);
    }
    else {
        LogEvent("[CHAMS] fnLoadKV3 parse failed, trying unlitgeneric fallback");
        const char vmatUnlit[] =
            "<!-- kv3 encoding:text:version{e21c7f3c-8a33-41c5-9977-a76d3a32aa0d} "
            "format:generic:version{7412167c-06e9-4698-aff2-e63eb59037e7} -->\n"
            "{\n"
            "    shader = \"csgo_unlitgeneric.vfx\"\n"
            "    F_DISABLE_Z_BUFFERING = 1\n"
            "    g_tColor = resource:\"materials/dev/primary_white_color_tga_f7b257f6.vtex\"\n"
            "}\n";
        if (fnLoadKV3(pKV3, nullptr, vmatUnlit, dummyKV3ID, nullptr, 0)) {
            void* outHandle = nullptr;
            fnCreateMat(pMatSys, &outHandle, "materials/dev/goyware_chams_flat.vmat", pKV3, 0, 1);
            g_pCustomChamsMat = UnwrapMaterialHandle(outHandle);
            LogEvent("[CHAMS] Compiled unlit fallback material = %p", g_pCustomChamsMat);
        }
    }
}

void UpdateChamsTargets(uint64_t localPawn, uint8_t localTeam) {
    g_LocalPawn = localPawn;
    g_LocalTeam = localTeam;
}

void ShutdownChamsBegin() {
    if (oDrawArray) {
        HMODULE hSceneSystem = GetModuleHandleA("scenesystem.dll");
        if (hSceneSystem) {
            void* pTarget = reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(hSceneSystem) + 0x59FC0);
            MH_DisableHook(pTarget);
        }
    }
    LogEvent("[CHAMS] ShutdownChamsBegin completed");
}

void ShutdownChamsEnd() {
    oDrawArray = nullptr;
    g_pCustomChamsMat = nullptr;
    g_pEngineVisMat = nullptr;
    g_bMaterialsInit = false;
    LogEvent("[CHAMS] ShutdownChamsEnd completed");
}

const char* GetChamsStatusText() {
    if (!g_bChamsEnabled) return "Disabled";
    if (g_pCustomChamsMat && IsValidMaterialPtr(g_pCustomChamsMat)) return "Custom KV3 Active";
    if (g_pEngineVisMat && IsValidMaterialPtr(g_pEngineVisMat)) return "Engine Vis Active";
    if (oDrawArray != nullptr) return "Hooked (Waiting mat)";
    return "Not Hooked";
}

void InitChams() {
    LogEvent("[CHAMS] InitChams enter");

    HMODULE hSceneSystem = GetModuleHandleA("scenesystem.dll");
    if (!hSceneSystem) {
        hSceneSystem = LoadLibraryA("scenesystem.dll");
    }
    if (!hSceneSystem) {
        LogEvent("[CHAMS] scenesystem.dll not found");
        return;
    }

    uintptr_t drawArrayAddr = reinterpret_cast<uintptr_t>(hSceneSystem) + 0x59FC0;
    LogEvent("[CHAMS] Hooking DrawArray at %p", reinterpret_cast<void*>(drawArrayAddr));

    MH_STATUS st = MH_CreateHook(
        reinterpret_cast<void*>(drawArrayAddr),
        reinterpret_cast<void*>(hkDrawArray),
        reinterpret_cast<void**>(&oDrawArray)
    );

    if (st == MH_OK) {
        MH_EnableHook(reinterpret_cast<void*>(drawArrayAddr));
        LogEvent("[CHAMS] DrawArray hook enabled successfully");
        EnsureChamsMaterials();
    }
    else {
        LogEvent("[CHAMS] MH_CreateHook failed (status=%d)", st);
    }
}