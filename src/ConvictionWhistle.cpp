// ConvictionWhistle - Ultimate ASI Loader plugin for Splinter Cell: Conviction (PC, Conviction_game.exe retail
// 1.04 and the Ubisoft Connect 2015 build). Addresses in comments are retail 1.04; the tables below give both
// builds (scc::VA). Any other build: nothing is patched.
//
//   Whistle key   Sam whistles: the nearest guard in earshot comes to look where he was standing.
//
// It reuses the game's own sticky camera whistle (UseStickyCamState action 2 -> 0x54C012 on the camera):
//   * sound   GI_Sticky_Camera m_sndCamNoise = DareStudio.Play_Sfx_Gadget_sticky_cam_make_noise (camera +0x938),
//             or m_sndCamNoise_COOP (+0x93C) when engine +0xD4 (co-op map) is set. Played with the actor's
//             PlaySound (vtable +0x320: sound, slot 0, 0.0f, 0, 1, -1), here on Sam's pawn. The DareStudio bank
//             has no human whistle; this is the only "whistle" sound the game has.
//   * noise   AI event 0x14 AI_HEAR_WHISTLE. Vanilla broadcasts it (0x586161(ev, 1, 1, 0)) to everyone in range;
//             v2 sends it with AIController::PostEvent 0x5121E3 to the NEAREST guard
//             only: living, perception on and taking events (warrior / undercover perception), within the row's
//             fRange x Loudness + his pawn +0x860 (what CanPerceive allows) of Sam. Civilians are not told.
//             Layout: type, location +0x08 (vanilla = camera +0x94), flags +0x28 = 1 | 2 if he is relaxed,
//             instigator +0x14, controller +0x18. Retail row: fRange 1300, SEARCH, investigate the spot at a walk,
//             look around 10 s, stop 300 short, also reacts in combat. While the event is sent, the five
//             soldier-class rows (AIManager +0x5AC, index class*256 + event, row +0x0C) are scaled by Loudness and
//             restored right after, so any range check inside the perception code agrees with the pick.
// The instigator is Sam's pawn, so the guard investigates his position at the moment of the whistle.
//
// Runs from the engine tick (UGameEngine vtable 0x10B7FEC +0x5C, chained if another plugin wrapped it), so
// every game call happens on the game thread. Ignored while the game is paused (game time not advancing),
// while Sam is dead, and always in a networked session (lockstep: a whistle only one peer sends desyncs).
//
// Every address is checked against its expected bytes first; on any mismatch nothing is patched.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <share.h>
#define SCC_LOG_LOCK  // Log() serialises on g_logLock
#include "scc.h"

using scc::g_log;
using scc::g_logLock;
using scc::g_pid;
using scc::IsGameProcess;
using scc::OpenLog;
using scc::Log;
using scc::ParseKey;
using scc::GameIsForeground;
using scc::CheckBytes;
using scc::PatchSlot;
using scc::PatchLock;
using scc::VA;

namespace {

// ---------------------------------------------------------------------------------------------
// Game addresses (Conviction_game.exe, image base 0x400000, no ASLR): VA(retail 1.04, Ubisoft Connect 2015),
// 0 on any other build
// ---------------------------------------------------------------------------------------------
const DWORD VT_GameEngine = VA(0x010B7FEC, 0x010B8044);
constexpr DWORD SLOT_Tick = 0x5C;                // void __thiscall(engine, float dt), ret 4
const DWORD FN_Tick = VA(0x0079F0D9, 0x0079F601);
constexpr DWORD SLOT_LocalController = 0x128;    // APlayerController* __thiscall(engine)
const DWORD FN_LocalController = VA(0x00796F8A, 0x00797210);
const DWORD G_NetSession = VA(0x0142DFC4, 0x0142F084);       // != 0: networked lockstep session
const DWORD FN_GetEngine = VA(0x00792C63, 0x00792ECC);       // engine* __cdecl(); +0xD4 = co-op map
constexpr DWORD ENG_Coop = 0xD4;
const DWORD FN_GetAIManager = VA(0x005817C7, 0x00581D3F);    // AEAIManager* __cdecl()
constexpr DWORD AIM_LevelInfo = 0x130;
constexpr DWORD LI_TimeSeconds = 0x688;
constexpr DWORD AIM_Diversions = 0x5AC;          // rows, 0x38 bytes each, index class*256 + event
constexpr DWORD AIM_DiversionCount = 0x5B0;
constexpr DWORD ROW_Size = 0x38;
constexpr DWORD ROW_Range = 0x0C;
constexpr int kSoldierClasses = 5;
const DWORD FN_Broadcast = VA(0x00586161, 0x00586684);       // void __cdecl(event*, int, int queued, int): checked only
const DWORD FN_PostEvent = VA(0x005121E3, 0x00512976);       // bool __thiscall(controller, event*, int queued, int)
constexpr DWORD LI_AIPawns = 0xC64;              // TArray<pawn*> (data, count)
constexpr DWORD PAWN_Flags6A = 0x6A;             // bit0: perception switched off
constexpr DWORD PAWN_AIController = 0xA38;
constexpr DWORD PAWN_HearingBonus = 0x860;       // added to the row range by CanPerceive
constexpr DWORD CTRL_Pawn = 0x5D0;
constexpr DWORD CTRL_Perception = 0x5E8;
constexpr DWORD PER_Active = 0xA8;               // bit0: takes events
constexpr DWORD PER_Mode = 0x568;                // 0 relaxed, 1 search, 2 combat
const DWORD VT_WarriorPerception = VA(0x0105094C, 0x010509B4);
const DWORD VT_UndercoverPerception = VA(0x01050B04, 0x01050B6C);
const DWORD FN_FindObject = VA(0x0044E286, 0x0044EAE1);      // UObject* __cdecl(UClass*, UObject* outer, const char*, int exact)
const DWORD FN_CamWhistle = VA(0x0054C012, 0x0054C821);      // the sticky camera's whistle (only checked, never called)
const DWORD VT_PlayerPawn = VA(0x00FFF134, 0x00FFF16C);      // AEPlayerPawn
constexpr DWORD SLOT_PlaySound = 0x320;          // int __thiscall(actor, USound*, BYTE slot, float, int, int, int), ret 0x18
const DWORD FN_PawnPlaySound = VA(0x00556576, 0x00556C42);
constexpr DWORD SLOT_IsDead = 0x2D0;

constexpr int EV_HearWhistle = 0x14;

constexpr DWORD PC_Pawn = 0x388;
constexpr DWORD ACTOR_Flags64 = 0x64;            // bit 0x100000: player pawn
constexpr DWORD ACTOR_Location = 0x94;
constexpr DWORD PAWN_Controller = 0x3D0;         // what the camera whistle puts in event +0x18 (owner +0x3D0)

const char* const kSound = "DareStudio.Play_Sfx_Gadget_sticky_cam_make_noise";
const char* const kSoundCoop = "DareStudio.Play_Sfx_Gadget_sticky_cam_make_noise_coop";

struct Sig {
    DWORD va;            // address on the running build
    const char* hex;     // expected bytes (retail 1.04)
    const char* ubiHex;  // Ubisoft Connect 2015 bytes where they differ (call targets, globals), else nullptr
    const char* what;
};
const Sig kSigs[] = {
    {FN_LocalController, "8B 81 9C 01 00 00 56 33 F6 3B C6 75", nullptr, "GetLocalController"},
    {FN_Tick, "55 8D 6C 24 8C 81 EC 0C 01 00 00 53 56 57 33 FF", nullptr, "UGameEngine::Tick"},
    {FN_GetEngine, "83 3D 78 21 3A 01 00 75 09 A1 70 23 3A 01 85 C0 75 05 A1 6C 23 3A 01 C3",
     "83 3D 38 32 3A 01 00 75 09 A1 2C 34 3A 01 85 C0 75 05 A1 28 34 3A 01 C3", "GetEngine"},
    {FN_GetAIManager, "E8 69 0F 01 00 85 C0 74 07 8B 80 B8 11 00 00 C3",
     "E8 65 0F 01 00 85 C0 74 07 8B 80 B8 11 00 00 C3", "AIManager accessor"},
    {FN_Broadcast, "55 8B EC 83 EC 58 53 57 E8 59 B6 FF FF 8B D8 33", "55 8B EC 83 EC 58 53 57 E8 AE B6 FF FF 8B D8 33",
     "AI event broadcast"},
    // Ubisoft Connect: longer, its first 14 bytes also start the 5-argument variant right after it
    {FN_FindObject, "55 8B EC 51 33 C0 83 7D 0C FF 57 0F 94 C0",
     "55 8B EC 51 33 C0 83 7D 0C FF 57 0F 94 C0 6A 00 6A 00 8B F8 F7 D8 1B C0 F7 D0 23 45 0C 89 45 FC 8D 45 10 50 "
     "8D 45 FC 50 E8 85 FD FF FF",
     "StaticFindObject"},
    // camera whistle: GetEngine, +0xD4 test, then the sound fields +0x93C / +0x938
    {FN_CamWhistle, "55 8B EC 83 EC 3C 53 56 8B D9 E8 42 6C 24 00 33 F6 39 B0 D4 00 00 00 8B CB 74 27 FF B3 3C 09 00",
     "55 8B EC 83 EC 3C 53 56 8B D9 E8 9C 66 24 00 33 F6 39 B0 D4 00 00 00 8B CB 74 27 FF B3 3C 09 00",
     "camera whistle"},
    // ... and its broadcast of event 0x14 (layout reference for the event this plugin sends). The call
    // target is not checked: SoundMask redirects this call.
    {VA(0x0054C0B3, 0x0054C8C2), "6A 00 6A 01 8D 45 C4 6A 01 50 89 5D D8 C7 45 C4 14 00 00 00 E8 ?? ?? ?? ?? 83 C4 10",
     nullptr, "camera whistle broadcast"},
    {FN_PostEvent, "55 8B EC 8B 89 E8 05 00 00 83 EC 10", nullptr, "AIController::PostEvent (+0x5E8)"},
    {VA(0x006385AB, 0x0063876E), "8B 8E 68 0C 00 00", nullptr, "LevelInfo+0xC68 AI pawn count"},
    {VA(0x006385C1, 0x00638784), "8B 8E 64 0C 00 00", nullptr, "LevelInfo+0xC64 AI pawns"},
    {VA(0x006385E2, 0x006387A5), "F6 80 A8 00 00 00 01", nullptr, "perception+0xA8 bit0 active"},
    {FN_PawnPlaySound, "55 8B EC 53 56 8B F1 F6 46 5C 01 57 0F 85 BB 00", nullptr, "pawn PlaySound"},
};

// ---------------------------------------------------------------------------------------------
// Config / log
// ---------------------------------------------------------------------------------------------
struct Config {
    int key = 'H';
    int modifier = 0;
    int loudness = 100;     // % of the game's whistle hearing range (1300)
    int cooldownMs = 2000;
    bool sound = true;
    bool log = true;
};
Config g_cfg;
char g_dir[MAX_PATH];

void LoadConfig() {
    char ini[MAX_PATH], buf[64];
    snprintf(ini, sizeof(ini), "%s\\ConvictionWhistle.ini", g_dir);
    auto key = [&](const char* name, const char* def) {
        GetPrivateProfileStringA("Keys", name, def, buf, sizeof(buf), ini);
        return ParseKey(buf);
    };
    g_cfg.key = key("Whistle", "H");
    g_cfg.modifier = key("Modifier", "None");
    g_cfg.loudness = GetPrivateProfileIntA("Whistle", "Loudness", 100, ini);
    if (g_cfg.loudness < 10) g_cfg.loudness = 10;
    if (g_cfg.loudness > 1000) g_cfg.loudness = 1000;
    g_cfg.cooldownMs = GetPrivateProfileIntA("Whistle", "CooldownMs", 2000, ini);
    if (g_cfg.cooldownMs < 0) g_cfg.cooldownMs = 0;
    if (g_cfg.cooldownMs > 60000) g_cfg.cooldownMs = 60000;
    g_cfg.sound = GetPrivateProfileIntA("Whistle", "Sound", 1, ini) != 0;
    g_cfg.log = GetPrivateProfileIntA("Whistle", "Log", 1, ini) != 0;
}

inline DWORD& U32(BYTE* p, DWORD off) { return *reinterpret_cast<DWORD*>(p + off); }
inline BYTE* PTR(BYTE* p, DWORD off) { return reinterpret_cast<BYTE*>(U32(p, off)); }
inline float& F32(BYTE* p, DWORD off) { return *reinterpret_cast<float*>(p + off); }

using TickFn = void(__fastcall*)(BYTE* eng, void*, float dt);
using PtrFn = BYTE*(__fastcall*)(BYTE* self, void*);
using BoolFn = int(__fastcall*)(BYTE* self, void*);
using CdeclPtrFn = BYTE*(__cdecl*)();
using PostEventFn = bool(__fastcall*)(BYTE* ctrl, void*, BYTE* ev, int, int);
using FindObjectFn = void*(__cdecl*)(void* cls, void* outer, const char* name, int exact);
using PlaySoundFn = int(__fastcall*)(BYTE* actor, void*, void* sound, int slot, float f, int a, int b, int c);
TickFn g_origTick = reinterpret_cast<TickFn>(FN_Tick);

// True in a networked session. Treated as networked if the flag can't be read.
bool Networked() {
    __try {
        return *reinterpret_cast<volatile DWORD*>(G_NetSession) != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return true;
    }
}

// ---------------------------------------------------------------------------------------------
// The whistle (game thread only)
// ---------------------------------------------------------------------------------------------
bool g_prevKey = false;
bool g_pending = false;      // key pressed, waiting for the next unpaused tick with a living pawn
DWORD g_lastWhistle = 0;
float g_lastTime = -1.0f;    // game time at the previous tick
bool g_timeRuns = false;     // game time advanced since the previous tick (not paused / in a menu)
void* g_snd[2] = {};         // [0] solo, [1] co-op variant
bool g_sndLogged[2] = {};
bool g_warnedNet = false;
int g_count = 0;

DWORD g_soundGen = 0;  // scc::LevelGen() the cached sounds belong to

void* WhistleSound(bool coopMap) {
    int i = coopMap ? 1 : 0;
    DWORD gen = scc::LevelGen();
    if (gen != g_soundGen) {
        g_soundGen = gen;  // a map load may unload sound objects: look them up again
        g_snd[0] = g_snd[1] = nullptr;
    }
    if (!g_snd[i]) {
        // Cached per map. FindObject only looks up existing names, so a miss costs nothing and is retried
        // next whistle.
        __try {
            g_snd[i] = reinterpret_cast<FindObjectFn>(FN_FindObject)(nullptr, reinterpret_cast<void*>(-1),
                                                                     i ? kSoundCoop : kSound, 0);
            if (!g_snd[i] && i) g_snd[i] = WhistleSound(false);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            g_snd[i] = nullptr;
        }
        if (!g_sndLogged[i]) {
            g_sndLogged[i] = true;
            Log("Whistle sound %s: %p", i ? kSoundCoop : kSound, g_snd[i]);
        }
    }
    return g_snd[i];
}

// The hearing range rows for HEAR_WHISTLE (one per soldier class). Scaled by Loudness while the event is
// sent, so the game's own range check (if PostEvent's perception path makes one) agrees with ours.
struct RowScale {
    float saved[kSoldierClasses] = {};
    float* rows[kSoldierClasses] = {};
    float base = 1300.0f;  // BSC_None row before scaling (fallback: the retail value)
};

void ApplyRows(RowScale& rs) {
    __try {
        BYTE* aim = reinterpret_cast<CdeclPtrFn>(FN_GetAIManager)();
        BYTE* tab = aim ? PTR(aim, AIM_Diversions) : nullptr;
        int count = aim ? static_cast<int>(U32(aim, AIM_DiversionCount)) : 0;
        for (int cls = 0; cls < kSoldierClasses && tab; ++cls) {
            int idx = cls * 256 + EV_HearWhistle;
            if (idx >= count) continue;
            float* r = reinterpret_cast<float*>(tab + idx * ROW_Size + ROW_Range);
            if (!(*r > 0.0f && *r < 1.0e9f)) continue;
            if (cls == 0) rs.base = *r;
            if (g_cfg.loudness == 100) continue;
            rs.rows[cls] = r;
            rs.saved[cls] = *r;
            *r *= g_cfg.loudness / 100.0f;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void RestoreRows(RowScale& rs) {
    __try {
        for (int cls = 0; cls < kSoldierClasses; ++cls)
            if (rs.rows[cls]) *rs.rows[cls] = rs.saved[cls];
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

struct Target {
    BYTE* pawn;
    BYTE* ctrl;
    int mode;
    float d2;
};

// One AI pawn: fills t and returns true if it is a living guard that can take the event and hears a whistle
// at Sam's position (row fRange x Loudness + his pawn +0x860, as CanPerceive adds it).
bool Candidate(BYTE* pawn, BYTE* sam, float range, Target& t) {
    __try {
        if (!pawn || pawn == sam || (U32(pawn, ACTOR_Flags64) & 0x100000)) return false;
        if (*(pawn + PAWN_Flags6A) & 1) return false;  // perception switched off
        BYTE* ctrl = PTR(pawn, PAWN_AIController);
        if (!ctrl || PTR(ctrl, CTRL_Pawn) != pawn) return false;
        BYTE* per = PTR(ctrl, CTRL_Perception);
        if (!per) return false;
        DWORD pvt = U32(per, 0);
        if (pvt != VT_WarriorPerception && pvt != VT_UndercoverPerception) return false;
        if (!(*(per + PER_Active) & 1)) return false;
        if (reinterpret_cast<BoolFn>(U32(PTR(pawn, 0), SLOT_IsDead))(pawn, nullptr)) return false;
        const float* g = reinterpret_cast<const float*>(pawn + ACTOR_Location);
        const float* s = reinterpret_cast<const float*>(sam + ACTOR_Location);
        float dx = g[0] - s[0], dy = g[1] - s[1], dz = g[2] - s[2];
        float d2 = dx * dx + dy * dy + dz * dz;
        float reach = range + F32(pawn, PAWN_HearingBonus);
        if (!(reach > 0.0f) || d2 > reach * reach) return false;
        t.pawn = pawn;
        t.ctrl = ctrl;
        t.mode = static_cast<int>(U32(per, PER_Mode));
        t.d2 = d2;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// The nearest guard (LevelInfo AI pawn list) that hears the whistle; pawn = nullptr if none.
Target NearestGuard(BYTE* sam, float range) {
    Target best = {};
    BYTE* aim = reinterpret_cast<CdeclPtrFn>(FN_GetAIManager)();
    BYTE* li = aim ? PTR(aim, AIM_LevelInfo) : nullptr;
    if (!li) return best;
    BYTE** pawns = reinterpret_cast<BYTE**>(U32(li, LI_AIPawns));
    int count = static_cast<int>(U32(li, LI_AIPawns + 4));
    for (int i = 0; pawns && i < count && i < 512; ++i) {
        Target t = {};
        if (Candidate(pawns[i], sam, range, t) && (!best.pawn || t.d2 < best.d2)) best = t;
    }
    return best;
}

float Sqrt(float d) {  // Newton, avoids pulling in the CRT's sqrt for one log line
    float x = d > 1.0f ? d : 1.0f;
    for (int k = 0; k < 24; ++k) x = 0.5f * (x + d / x);
    return x;
}

void Whistle(BYTE* pc, BYTE* pawn) {
    ++g_count;
    BYTE* eng = reinterpret_cast<CdeclPtrFn>(FN_GetEngine)();
    bool coopMap = eng && U32(eng, ENG_Coop) != 0;

    int played = -1;
    if (g_cfg.sound) {
        if (void* snd = WhistleSound(coopMap)) {
            __try {
                auto play = reinterpret_cast<PlaySoundFn>(U32(PTR(pawn, 0), SLOT_PlaySound));
                played = play(pawn, nullptr, snd, 0, 0.0f, 0, 1, -1);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                played = -2;
            }
        }
    }

    RowScale rs;
    ApplyRows(rs);
    float range = rs.base * g_cfg.loudness / 100.0f;
    Target t = {};
    __try {
        t = NearestGuard(pawn, range);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        t = Target{};
    }
    int sent = 0;  // 0 nobody in range, 1 sent, -1 refused, -2 fault
    if (t.pawn) {
        BYTE ev[0x3C] = {};
        *reinterpret_cast<int*>(ev) = EV_HearWhistle;
        memcpy(ev + 0x08, pawn + ACTOR_Location, 12);
        *reinterpret_cast<BYTE**>(ev + 0x14) = pawn;  // a living player pawn (the target resolver needs one)
        BYTE* ctrl = PTR(pawn, PAWN_Controller);
        *reinterpret_cast<BYTE**>(ev + 0x18) = ctrl == pc ? ctrl : pc;
        *reinterpret_cast<DWORD*>(ev + 0x28) = 1 | (t.mode == 0 ? 2 : 0);
        __try {
            sent = reinterpret_cast<PostEventFn>(FN_PostEvent)(t.ctrl, nullptr, ev, 0, 0) ? 1 : -1;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            sent = -2;
        }
    }
    RestoreRows(rs);
    const float* loc = reinterpret_cast<const float*>(pawn + ACTOR_Location);
    const char* snd = played == -1 ? (g_cfg.sound ? "not found" : "off") : played == -2 ? "FAULT" : "played";
    if (t.pawn) {
        const char* what = sent == 1 ? "sent" : sent == -1 ? "REFUSED by PostEvent" : "FAULT";
        Log("Whistle #%d at (%.0f, %.0f, %.0f): sound %s; nearest guard %p at %.0f (range %.0f, mode %d): %s",
            g_count, loc[0], loc[1], loc[2], snd, t.pawn, Sqrt(t.d2), range, t.mode, what);
    } else {
        Log("Whistle #%d at (%.0f, %.0f, %.0f): sound %s; no guard in range %.0f", g_count, loc[0], loc[1], loc[2],
            snd, range);
    }
}

BYTE* LocalPawn(BYTE* eng, BYTE** outPc) {
    BYTE* pc = reinterpret_cast<PtrFn>(FN_LocalController)(eng, nullptr);
    BYTE* pawn = pc ? PTR(pc, PC_Pawn) : nullptr;
    if (pawn && (!(U32(pawn, ACTOR_Flags64) & 0x100000) || U32(pawn, 0) != VT_PlayerPawn)) pawn = nullptr;
    *outPc = pc;
    return pawn;
}

void Update(BYTE* eng) {
    // Game time: a whistle while paused or in a menu would be heard when play resumes.
    float now = -1.0f;
    __try {
        BYTE* aim = reinterpret_cast<CdeclPtrFn>(FN_GetAIManager)();
        BYTE* li = aim ? PTR(aim, AIM_LevelInfo) : nullptr;
        if (li) now = F32(li, LI_TimeSeconds);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        now = -1.0f;
    }
    g_timeRuns = now >= 0.0f && g_lastTime >= 0.0f && now != g_lastTime;
    g_lastTime = now;

    bool fg = GameIsForeground();
    bool down = fg && g_cfg.key && (GetAsyncKeyState(g_cfg.key) & 0x8000);
    bool mod = !g_cfg.modifier || (GetAsyncKeyState(g_cfg.modifier) & 0x8000);
    if (down && !g_prevKey && mod) g_pending = true;
    g_prevKey = down;
    if (!g_pending) return;
    g_pending = false;

    if (!g_timeRuns) return;  // paused, menu or loading: drop the press
    DWORD t = GetTickCount();
    if (g_lastWhistle && t - g_lastWhistle < static_cast<DWORD>(g_cfg.cooldownMs)) return;

    bool net = Networked();
    if (net) {
        if (!g_warnedNet) {
            g_warnedNet = true;
            Log("Networked session: whistle ignored (it would desync the session)");
        }
        return;
    }

    BYTE* pc = nullptr;
    BYTE* pawn = nullptr;
    __try {
        pawn = LocalPawn(eng, &pc);
        if (pawn && reinterpret_cast<BoolFn>(U32(PTR(pawn, 0), SLOT_IsDead))(pawn, nullptr)) pawn = nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        pawn = nullptr;
    }
    if (!pawn) return;
    g_lastWhistle = t;
    Whistle(pc, pawn);
}

bool g_tickSeen = false;

void __fastcall Hook_Tick(BYTE* eng, void* edx, float dt) {
    if (!g_tickSeen) {
        g_tickSeen = true;
        Log("Engine tick running (engine %p)", eng);
    }
    __try {
        Update(eng);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    g_origTick(eng, edx, dt);
}

// ---------------------------------------------------------------------------------------------
// Install
// ---------------------------------------------------------------------------------------------
// The shared map-load counter (scc::LevelGen) on both builds. scc::InstallLevelGen hooks the retail call
// (0x7A186A -> 0x795364); on the Ubisoft Connect build the same LoadMap call, 0x10 bytes before the viewport
// layout call, is 0x7A1D92 -> 0x7955A6. Same shared block and flag, so the first mod to hook serves all.
bool InstallLevelGenAnyBuild() {
    if (scc::GameBuild() != scc::BUILD_UBI2015) return scc::InstallLevelGen();
    scc::LevelShared* s = scc::LevelBlock();
    if (!s) return false;
    if (s->hooked) return true;
    PatchLock lock;
    if (s->hooked) return true;
    int r = scc::ChainCall5(0x007A1D92, 0x007955A6, reinterpret_cast<void*>(&scc::LevelLoadStub), &scc::g_levelNext);
    if (r > 0) s->hooked = 1;
    return r > 0;
}

bool Install() {
    bool ok = true;
    bool ubi = scc::GameBuild() == scc::BUILD_UBI2015;
    for (const Sig& s : kSigs)
        if (!s.va || !CheckBytes(s.va, ubi && s.ubiHex ? s.ubiHex : s.hex)) {
            Log("Signature mismatch at %08lX (%s)", s.va, s.what);
            ok = false;
        }
    const DWORD* vt = reinterpret_cast<const DWORD*>(VT_GameEngine);
    if (vt[SLOT_LocalController / 4] != FN_LocalController) {
        Log("UGameEngine vtable does not match");
        ok = false;
    }
    if (reinterpret_cast<const DWORD*>(VT_PlayerPawn)[SLOT_PlaySound / 4] != FN_PawnPlaySound) {
        Log("AEPlayerPawn vtable does not match");
        ok = false;
    }
    DWORD tick = vt[SLOT_Tick / 4];
    if (tick != FN_Tick) {
        if (tick >= 0x400000 && tick < 0x1600000) {
            Log("UGameEngine::Tick slot holds %08lX, expected %08lX", tick, FN_Tick);
            ok = false;
        } else {
            Log("UGameEngine::Tick already wrapped by another plugin (%08lX): chaining", tick);
        }
    }
    if (!ok) return false;
    g_origTick = reinterpret_cast<TickFn>(tick);
    return PatchSlot(VT_GameEngine, SLOT_Tick, reinterpret_cast<void*>(&Hook_Tick));
}

}  // namespace

// Re-reads this mod's INI and applies every setting that can change while the game runs.
// Called by Conviction.Sync on the game thread, outside a running co-op match. Returns 1.
// Every setting is read from g_cfg on the game thread (engine tick / whistle), so this is all it takes.
// A key rebound while the new one is held down doesn't fire until it is pressed again.
extern "C" __declspec(dllexport) int __cdecl ConvictionReload() {
    if (!g_dir[0]) return 1;  // not loaded into the game
    int oldKey = g_cfg.key;
    LoadConfig();
    if (g_cfg.key != oldKey) g_prevKey = GameIsForeground() && g_cfg.key && (GetAsyncKeyState(g_cfg.key) & 0x8000);
    Log("Settings reloaded (Conviction.Sync): Whistle=0x%X Modifier=0x%X Loudness=%d%% CooldownMs=%d Sound=%d",
        g_cfg.key, g_cfg.modifier, g_cfg.loudness, g_cfg.cooldownMs, g_cfg.sound);
    return 1;
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason != DLL_PROCESS_ATTACH) return TRUE;
    DisableThreadLibraryCalls(module);

    if (!IsGameProcess()) return TRUE;

    InitializeCriticalSection(&g_logLock);
    GetModuleFileNameA(module, g_dir, MAX_PATH);
    if (char* slash = strrchr(g_dir, '\\')) *slash = '\0';
    LoadConfig();
    if (g_cfg.log) {
        g_log = OpenLog(g_dir, "ConvictionWhistle");
    }
    g_pid = GetCurrentProcessId();
    Log("ConvictionWhistle 2 loaded: Whistle=0x%X Modifier=0x%X Loudness=%d%% CooldownMs=%d Sound=%d",
        g_cfg.key, g_cfg.modifier, g_cfg.loudness, g_cfg.cooldownMs, g_cfg.sound);
    int build = scc::GameBuild();
    Log("Game build: %s", scc::BuildName(build));
    if (build == scc::BUILD_UNKNOWN) {
        Log("Unsupported game build; nothing was changed");
        return TRUE;
    }
    if (!Install()) {
        Log("Not installed; nothing was changed");
        return TRUE;
    }
    if (!InstallLevelGenAnyBuild() && build == scc::BUILD_UBI2015)
        Log("Map load counter not hooked (%08X); the cached sounds are not dropped after a map load", 0x007A1D92);
    Log("Hooks installed");
    return TRUE;
}
