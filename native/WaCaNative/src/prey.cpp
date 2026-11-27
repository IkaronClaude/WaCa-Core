// Prey that flee (tickets.md 9, hunting rework): when a prey animal notices a cat, the game runs its reaction - the
// prey charges / an encounter starts. With PreyFlee on, that reaction is skipped for prey whose size tag isn't
// excluded, and the Lua event PreyFlee(nil, prey full name, cat full name) lets the mod make it run away; the
// game's pounce (USwtAdventurePreyComponent) still catches it.
// The reaction: AWrcPouncePrey's UFunction OnCharacterDetected(detectedCharacter) is native; its exec thunk calls
// the prey's VIRTUAL vtable +0x9F0 (rcx = prey, rdx = the cat) - hooked from a live prey's vtable. Anchors: the
// thunk (from the UFunction by name) calls exactly that slot (call qword ptr [rax+9F0h]); tools/check_hooks.py
// checks the same offline.
#include "prey.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include <Unreal/NameTypes.hpp>
#include <Unreal/UFunction.hpp>
#include <Unreal/UObject.hpp>
#include <Unreal/UObjectGlobals.hpp>

#include "MinHook.h"
#include "bridge.h"
#include "hunt.h"
#include "log.h"
#include "scan.h"

using namespace RC;
using namespace RC::Unreal;

namespace {

using ReactFn = void(__fastcall*)(void* prey, void* character);
// (several classes can sit behind the slot - the hunting kind WrcPouncePrey and the roaming field creatures,
// WrcRoamingEnemy: a field mouse is the latter, operator log 2026-11-27 - each implementation hooked once; the detour
// finds its original through the prey's own vtable entry)
std::mutex g_reactMutex;
std::map<void*, ReactFn> g_reacts;          // hooked implementation -> its original
constexpr int kReactSlot = 0x9F0;

ReactFn OriginalFor(void* prey) {
    void* impl = (*reinterpret_cast<void***>(prey))[kReactSlot / 8];
    std::lock_guard<std::mutex> lock(g_reactMutex);
    auto it = g_reacts.find(impl);
    return it == g_reacts.end() ? nullptr : it->second;
}

std::atomic<bool> g_on{false};
std::mutex g_mutex;
std::vector<std::wstring> g_excluded;      // size tags (DimensionsTag) that keep the game's reaction

std::string Narrow(const std::wstring& w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? n - 1 : 0, '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring SizeTag(UObject* prey) {
    auto* tag = prey->GetValuePtrByPropertyNameInChain<FName>(STR("DimensionsTag"));
    return tag ? tag->ToString() : L"";
}

bool IsPeaceful(UObject* prey);

void __fastcall ReactDetour(void* preyPtr, void* characterPtr) {
    auto* prey = static_cast<UObject*>(preyPtr);
    auto* cat = static_cast<UObject*>(characterPtr);
    ReactFn original = OriginalFor(preyPtr);
    if (!original) return;      // (not one of ours - can't happen: the hook sits on this implementation)
    // MID-LEAP: no reaction at all - the pounce's own landing decides (operator 2026-11-27: "no animal can react in 0.3
    // secs"; a mouse and a bird detected the cat 0.3 s before the landing and the game's reaction started a fight)
    if (prey && hunt::Leaping(prey)) {
        logx::Line(L"[prey] %s noticed the cat mid-leap - too late to react (the landing decides)", prey->GetName().c_str());
        return;
    }
    // only the kinds that run instead of fighting (PreyPeace) - rats and the rest keep the game's charge
    if (!g_on || !prey || !cat || !IsPeaceful(prey)) {
        original(preyPtr, characterPtr);
        return;
    }
    std::wstring tag = SizeTag(prey);
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        for (const auto& t : g_excluded) {
            if (!t.empty() && tag == t) {
                original(preyPtr, characterPtr);
                return;
            }
        }
    }
    static std::vector<std::wstring> seenTags;
    if (std::find(seenTags.begin(), seenTags.end(), tag) == seenTags.end()) {
        seenTags.push_back(tag);
        logx::Line(L"[prey] a prey with size tag '%s' noticed a cat - it flees (hunting.ini ExcludeTags keeps the game's "
                   L"reaction for a tag)", tag.c_str());
    }
    bridge::Emit("PreyFlee", {Narrow(prey->GetFullName()), Narrow(cat->GetFullName())});
}

// SMALL PREY STARTS NO FIGHT (operator 2026-10-30: a field mouse still fought back; 2026-10-27: "catch = instant on
// touch; rats stay hostile"). Touching a prey creature starts the game's fight through its UFunction
// ASwtAdventureCharacter::OnEncounterOverlap (a dynamic delegate -> ProcessEvent -> its native exec thunk). Its encounter
// capsule's collision off didn't stop it (VM: the overlap still came). So the thunk is hooked: for the CharacterTypes Lua
// lists the call is dropped - no fight; the catch stays the pounce. Called through ProcessEvent the frame is discarded
// after the call, so not reading its parameters is safe.
using ExecFn = void(__fastcall*)(UObject* context, void* stack, void* result);
ExecFn g_encounter = nullptr;
bool g_encounterTried = false;
std::mutex g_peaceMutex;
std::set<int> g_peace;                     // CharacterType values that start no fight

bool IsPeaceful(UObject* prey) {
    auto* type = prey->GetValuePtrByPropertyNameInChain<uint8_t>(STR("CharacterType"));
    if (!type) return false;
    std::lock_guard<std::mutex> lock(g_peaceMutex);
    return g_peace.count(*type) > 0;
}

void __fastcall EncounterDetour(UObject* context, void* stack, void* result) {
    if (context) {
        auto* type = context->GetValuePtrByPropertyNameInChain<uint8_t>(STR("CharacterType"));
        if (type) {
            bool calm;
            {
                std::lock_guard<std::mutex> lock(g_peaceMutex);
                calm = g_peace.count(*type) > 0;
            }
            if (calm) {
                static UObject* lastLogged = nullptr;
                if (lastLogged != context) {
                    lastLogged = context;
                    logx::Line(L"[prey] %s (type %d) touched - no fight (small prey)", context->GetName().c_str(), *type);
                }
                return;
            }
        }
    }
    g_encounter(context, stack, result);
}

bool HookEncounter() {
    if (g_encounterTried) return g_encounter != nullptr;
    g_encounterTried = true;
    auto* fn = UObjectGlobals::StaticFindObject<UFunction*>(nullptr, nullptr,
        STR("/Script/SwtAdventure.SwtAdventureCharacter:OnEncounterOverlap"));
    auto* thunk = fn ? reinterpret_cast<void*>(fn->GetFunc()) : nullptr;
    if (!thunk) {
        logx::Line(L"[prey] OnEncounterOverlap not found - small prey fights as the game has it");
        return false;
    }
    bool ok = MH_CreateHook(thunk, reinterpret_cast<void*>(&EncounterDetour), reinterpret_cast<void**>(&g_encounter)) == MH_OK &&
              MH_EnableHook(thunk) == MH_OK;
    logx::Line(L"[prey] OnEncounterOverlap's thunk at %p%s", thunk, ok ? L" hooked" : L" - could not hook");
    if (!ok) g_encounter = nullptr;
    return ok;
}

}  // namespace

namespace prey {

void Peace(const std::wstring& types) {
    size_t n = 0;
    {
        std::lock_guard<std::mutex> lock(g_peaceMutex);
        g_peace.clear();
        size_t start = 0;
        while (start < types.size()) {
            size_t end = types.find(L',', start);
            std::wstring t = types.substr(start, end == std::wstring::npos ? std::wstring::npos : end - start);
            if (!t.empty()) g_peace.insert(_wtoi(t.c_str()));
            if (end == std::wstring::npos) break;
            start = end + 1;
        }
        n = g_peace.size();
    }
    if (n > 0) HookEncounter();
    logx::Line(L"[prey] %zu prey kinds start no fight when touched", n);
}


// from any live prey / field creature: its class's OnCharacterDetected thunk must call the reaction slot (the anchor),
// then the implementation behind that slot in ITS vtable is hooked - once per implementation (several classes)
bool HookFrom(void* preyObject) {
    if (!preyObject) return false;
    void* target = (*reinterpret_cast<void***>(preyObject))[kReactSlot / 8];
    {
        std::lock_guard<std::mutex> lock(g_reactMutex);
        if (g_reacts.count(target)) return true;
    }
    auto* obj = static_cast<UObject*>(preyObject);
    UFunction* fn = nullptr;
    for (UStruct* c = obj->GetClassPrivate(); c && !fn; c = c->GetSuperStruct()) {
        fn = UObjectGlobals::StaticFindObject<UFunction*>(nullptr, nullptr, c->GetPathName() + STR(":OnCharacterDetected"));
    }
    auto* thunk = fn ? reinterpret_cast<uint8_t*>(fn->GetFunc()) : nullptr;
    if (!thunk || !scan::BodyContains(thunk, "FF 90 F0 09 00 00", 1)) {
        logx::Line(L"[prey] %s: OnCharacterDetected's thunk %p doesn't call the reaction slot - anchors disagree, not hooked",
                   obj->GetClassPrivate()->GetName().c_str(), thunk);
        return false;
    }
    ReactFn original = nullptr;
    bool ok = MH_CreateHook(target, reinterpret_cast<void*>(&ReactDetour), reinterpret_cast<void**>(&original)) == MH_OK &&
              MH_EnableHook(target) == MH_OK;
    if (ok) {
        std::lock_guard<std::mutex> lock(g_reactMutex);
        g_reacts[target] = original;
    }
    logx::Line(L"[prey] detection reaction of %s at %p (confirmed: %s's thunk calls its slot)%s",
               obj->GetClassPrivate()->GetName().c_str(), target, fn->GetFullName().c_str(), ok ? L"" : L" - could not hook");
    return ok;
}

void Configure(bool on, const std::wstring& excludedTags) {
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_excluded.clear();
        size_t start = 0;
        while (start <= excludedTags.size()) {
            size_t end = excludedTags.find(L',', start);
            std::wstring t = excludedTags.substr(start, end == std::wstring::npos ? std::wstring::npos : end - start);
            while (!t.empty() && t.front() == L' ') t.erase(t.begin());
            while (!t.empty() && t.back() == L' ') t.pop_back();
            if (!t.empty()) g_excluded.push_back(t);
            if (end == std::wstring::npos) break;
            start = end + 1;
        }
    }
    if (g_on.exchange(on) != on || on)
        logx::Line(L"[prey] prey flee %s (%zu size tags keep the game's reaction)", on ? L"on" : L"off", g_excluded.size());
}

}  // namespace prey
