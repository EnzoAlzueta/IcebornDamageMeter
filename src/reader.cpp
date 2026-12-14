#include "runtime.hpp"
#include "guiding_hits.hpp"
#include "version.hpp"
#include <MinHook.h>
#include <bcrypt.h>
#include <intrin.h>
#include <array>
#include <cstring>
#include <vector>
namespace meter {
namespace {
std::uintptr_t base;
constexpr char TestedHash[] = IDM_GAME_SHA256;
constexpr std::uintptr_t ZoneRva = 0x0500eca0;
constexpr std::uintptr_t QuestRva = 0x0500ed30;
constexpr std::uintptr_t DisplayHitRva = 0x2c3030;
constexpr std::uintptr_t DamageNumberRva = 0x1cc5f80;
constexpr std::uintptr_t DamageNumberReturnRva = 0x2c3333;
constexpr std::uintptr_t FindPlayerRva = 0x1b42010;
constexpr std::uintptr_t ApplyHitRva = 0x2c66b0;
constexpr std::uintptr_t ReceivedHitReturnRva = 0x2c41f9;
constexpr std::uintptr_t NonOwnerDisplayReturnRva = 0x2c3ddc;
constexpr std::uintptr_t CombatSlotRva = 0x16b3620;
constexpr std::uintptr_t PartyRva = 0x05013530;
using Address = std::uintptr_t;
using DisplayHit = void(*)(Address, Address, Address);
using DamageNumber = void(*)(Address, std::uint32_t, Address, std::uint32_t,
                            std::uint32_t, std::uint32_t, std::uint32_t, bool, std::uint32_t);
DisplayHit originalDisplayHit = nullptr;
DisplayHit originalApplyHit = nullptr;
DamageNumber originalDamageNumber = nullptr;
bool guidingLandsHooks = false;
bool guidingRemoteHook = false;
std::atomic<Address> guidingPlayer{0};
std::mutex guidingMutex;
int visitStage = 0;
std::uint64_t guidingGeneration = 0;
std::uint32_t guidingDamage = 0;
std::uint64_t guidingRemoteCandidates = 0;
GuidingRemoteHits guidingRemoteHits;
int guidingLocalSlot = -1;
std::array<GuidingPartyRow, 4> guidingRoster{};
struct HitScope {
    Address monster = 0;
    Address actor = 0;
    std::uint64_t generation = 0;
};
thread_local HitScope displayedHit;
template<class T> bool read(std::uintptr_t address, T& result) {
    SIZE_T copied = 0;
    return address >= 0x10000 && ReadProcessMemory(GetCurrentProcess(),
        reinterpret_cast<const void*>(address), &result, sizeof(T), &copied) && copied == sizeof(T);
}
std::uintptr_t chain(std::uintptr_t address, std::initializer_list<std::uintptr_t> offsets) {
    for (const auto offset : offsets) {
        std::uintptr_t p = 0;
        if (!read(address, p) || p < 0x10000 || p > 0x00007fffffffffffULL) return 0;
        address = p + offset;
    }
    return address;
}
std::wstring hunterName(const char* bytes) {
    const int count = static_cast<int>(strnlen_s(bytes, 31));
    if (!count) return {};
    wchar_t wide[33]{};
    const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes, count, wide, 32);
    if (!n) return {};
    for (int i = 0; i < n; ++i) if (wide[i] < 32) return {};
    return {wide, static_cast<size_t>(n)};
}
std::wstring nameAt(std::uintptr_t address) {
    char bytes[32]{};
    return read(address, bytes) ? hunterName(bytes) : std::wstring{};
}
GuidingPartyRow partyRow(Address party, unsigned slot) {
    GuidingPartyRow row;
    const auto entry = party + slot * 0x58;
    Address endingRow = 0;
    if (!party || slot >= 4 || !read(entry, row.address) || !row.address ||
        !read(row.address + 0x49, row.name) || !read(entry, endingRow) || endingRow != row.address) return {};
    row.name.back() = 0;
    std::fill(std::find(row.name.begin(), row.name.end(), '\0'), row.name.end(), '\0');
    return row;
}
int combatSlot(Address actor) {
    std::uint8_t flags = 0;
    int selector = -1;
    const auto networkSelector = chain(base + 0x051c46b8, {0x549bc});
    if (!actor || !read(actor + 0x60, flags) || !(flags & 1) || !networkSelector ||
        !read(networkSelector, selector) || selector != 0 || !chain(base + ZoneRva, {0})) return -1;
    const int slot = reinterpret_cast<int(*)(Address)>(base + CombatSlotRva)(actor);
    return slot >= 0 && slot < 4 ? slot : -1;
}
std::wstring localName() {
    const auto header = chain(base + 0x05013950, {0xa8});
    std::uint32_t slot = 0;
    std::uintptr_t saves = 0;
    if (!header || !read(header + 0x44, slot) || slot > 2 || !read(header, saves)) return {};
    return nameAt(saves + 0x26cc00ULL * slot + 0x50);
}
int localWeapon() {
    const auto address = chain(base + 0x050139a0, {0x50, 0xc0, 0x8, 0x78, 0x2e8});
    std::uint8_t type = 255;
    return address && read(address, type) && validWeapon(type) ? type : UnknownWeapon;
}
bool stillInExpedition(int expectedStage) {
    const auto quest = chain(base + QuestRva, {0});
    const auto zone = chain(base + ZoneRva, {0xaed0});
    int id = 0, state = 0, stage = 0;
    return expectedStage && quest && zone && read(zone, stage) && stage == expectedStage &&
        read(quest + 0x4c, id) && read(quest + 0x54, state) && isExpeditionField(id, state, stage);
}
// Caller holds guidingMutex and has checked the visit and actor.
void creditRemoteHit(Address actor, std::uint32_t value) {
    ++guidingRemoteCandidates;
    if (guidingLocalSlot < 0) return;
    const int slot = combatSlot(actor);
    if (slot < 0 || slot == guidingLocalSlot) return;
    const auto party = chain(base + PartyRva, {0x1ab0});
    if (!(partyRow(party, guidingLocalSlot) == guidingRoster[guidingLocalSlot])) return;
    const auto row = partyRow(party, slot);
    Address key = 0;
    if (!row.address || !(row == guidingRoster[slot]) || !read(actor + 0x12600, key)) return;
    std::uint8_t weapon = 255;
    read(row.address + 0x7c, weapon);
    guidingRemoteHits.record(slot, row, key, value, weapon);
}
void displayHit(Address controller, Address context, Address result) {
    const auto previous = displayedHit;
    displayedHit = {};
    Address actor = 0, monster = 0;
    const auto player = guidingPlayer.load();
    const auto caller = reinterpret_cast<Address>(_ReturnAddress());
    // A received hit can also invoke displayHit inside applyHit. Only accept
    // a remote HUD number from the disjoint non-owner display call.
    if (player && read(context, actor) && actor && (actor == player || caller == base + NonOwnerDisplayReturnRva)
        && read(controller + 8, monster) && monster) {
        std::lock_guard<std::mutex> lock(guidingMutex);
        if (guidingPlayer.load() == player) displayedHit = {monster, actor, guidingGeneration};
    }
    originalDisplayHit(controller, context, result);
    displayedHit = previous;
}
void damageNumber(Address monster, std::uint32_t value, Address position, std::uint32_t type,
                  std::uint32_t first, std::uint32_t second, std::uint32_t third, bool extra,
                  std::uint32_t flags) {
    // The renderer also handles status and environmental numbers.
    const auto caller = reinterpret_cast<Address>(_ReturnAddress());
    if (displayedHit.monster && displayedHit.monster == monster && caller == base + DamageNumberReturnRva &&
        value && value <= 100000) {
        std::lock_guard<std::mutex> lock(guidingMutex);
        if (guidingPlayer.load() && displayedHit.generation == guidingGeneration && stillInExpedition(visitStage)) {
            if (displayedHit.actor == guidingPlayer.load())
                guidingDamage += (std::min)(value, UINT32_MAX - guidingDamage);
            else
                creditRemoteHit(displayedHit.actor, value);
        }
    }
    originalDamageNumber(monster, value, position, type, first, second, third, extra, flags);
}
template<size_t N> bool matchesCode(Address address, const std::array<unsigned char, N>& expected) {
    std::array<unsigned char, N> bytes{};
    return read(address, bytes) && bytes == expected;
}
void recordReceivedHit(Address context, Address result) {
    std::lock_guard<std::mutex> lock(guidingMutex);
    Address actor = 0;
    float first = 0, second = 0;
    if (!guidingPlayer.load() || !read(context, actor) || !actor ||
        actor == guidingPlayer.load() || !read(result + 4, first) || !read(result + 0xc, second)) return;
    const auto value = guidingHitValue(first, second);
    if (!value || !stillInExpedition(visitStage)) return;
    creditRemoteHit(actor, value);
}
void applyHit(Address controller, Address context, Address result) {
    // Only the received cPacketEmDamage call has a reconstructed remote
    // attacker here. The local hit has its own HUD source.
    if (guidingPlayer.load() && reinterpret_cast<Address>(_ReturnAddress()) == base + ReceivedHitReturnRva)
        recordReceivedHit(context, result);
    originalApplyHit(controller, context, result);
}
bool initializeReceivedHits() {
    constexpr std::array<unsigned char, 11> hitBytes{0x48,0x8b,0xc4,0x53,0x55,0x56,0x57,0x41,0x54,0x41,0x55};
    constexpr std::array<unsigned char, 16> slotBytes{0xf6,0x41,0x60,0x01,0x74,0x0a,0xba,0x80,
        0x00,0x00,0x00,0xe9,0x00,0x56,0x98,0x00};
    if (!matchesCode(base + ApplyHitRva, hitBytes) || !matchesCode(base + CombatSlotRva, slotBytes)) return false;
    auto* target = reinterpret_cast<void*>(base + ApplyHitRva);
    if (MH_CreateHook(target, reinterpret_cast<void*>(&applyHit),
                      reinterpret_cast<void**>(&originalApplyHit)) != MH_OK) return false;
    return MH_EnableHook(target) == MH_OK;
}
bool initializeGuidingLands() {
    // Build 421810, previously observed by the local direct-hit investigation.
    constexpr std::array<unsigned char, 9> displayBytes{0x40,0x55,0x56,0x41,0x55,0x48,0x81,0xec,0x80};
    constexpr std::array<unsigned char, 11> numberBytes{0x48,0x83,0xec,0x68,0x83,0xb9,0x80,0x22,0x01,0x00,0x0f};
    constexpr std::array<unsigned char, 11> playerBytes{0x45,0x33,0xc9,0x4c,0x8d,0x41,0x50,0x66,0x0f,0x1f,0x84};
    const auto display = base + DisplayHitRva;
    const auto number = base + DamageNumberRva;
    if (!matchesCode(display, displayBytes) || !matchesCode(number, numberBytes) ||
        !matchesCode(base + FindPlayerRva, playerBytes)) return false;
    const auto init = MH_Initialize();
    if (init != MH_OK && init != MH_ERROR_ALREADY_INITIALIZED) return false;
    auto* displayTarget = reinterpret_cast<void*>(display);
    auto* numberTarget = reinterpret_cast<void*>(number);
    if (MH_CreateHook(displayTarget, reinterpret_cast<void*>(&displayHit),
        reinterpret_cast<void**>(&originalDisplayHit)) != MH_OK) return false;
    if (MH_CreateHook(numberTarget, reinterpret_cast<void*>(&damageNumber),
        reinterpret_cast<void**>(&originalDamageNumber)) != MH_OK) {
        MH_RemoveHook(displayTarget);
        return false;
    }
    if (MH_EnableHook(numberTarget) == MH_OK && MH_EnableHook(displayTarget) == MH_OK) return true;
    // An already-entered callback may still use its trampoline.
    MH_DisableHook(displayTarget);
    MH_DisableHook(numberTarget);
    return false;
}
void sampleExpedition(Sample& sample) {
    if (!guidingLandsHooks) return;
    const int stage = sample.expedition ? sample.stage : 0;
    const auto zone = stage ? chain(base + ZoneRva, {0}) : 0;
    const auto player = zone ? reinterpret_cast<Address(*)(Address)>(base + FindPlayerRva)(zone) : 0;
    auto name = player ? localName() : std::wstring{};
    const auto weapon = name.empty() ? UnknownWeapon : localWeapon();
    const int ownSlot = guidingRemoteHook && player && !name.empty() ? combatSlot(player) : -1;
    std::array<GuidingPartyRow, 4> roster{};
    if (ownSlot >= 0) {
        const auto party = chain(base + PartyRva, {0x1ab0});
        for (unsigned slot = 0; slot < roster.size(); ++slot) roster[slot] = partyRow(party, slot);
    }
    if (stage && !stillInExpedition(stage)) {
        sample.valid = false;
        return;
    }
    std::lock_guard<std::mutex> lock(guidingMutex);
    if (stage != visitStage) {
        if (visitStage) {
            std::uint64_t remoteDamage = 0;
            for (const auto& hunter : guidingRemoteHits.hunters) remoteDamage += hunter.damage;
            log("Expedition stage=%d: remote hit candidates=%llu, attributed remote damage=%llu",
                visitStage, guidingRemoteCandidates, remoteDamage);
        }
        visitStage = stage;
        guidingDamage = 0;
        guidingRemoteCandidates = 0;
        guidingRemoteHits = {};
        ++guidingGeneration;
    }
    const auto currentPlayer = name.empty() ? 0 : player;
    if (guidingPlayer.exchange(currentPlayer) != currentPlayer) ++guidingGeneration;
    guidingLocalSlot = ownSlot >= 0 && roster[ownSlot].address && hunterName(roster[ownSlot].name.data()) == name
        ? ownSlot : -1;
    guidingRoster = roster;
    if (!currentPlayer) return;
    sample.players[0] = {1, std::move(name), guidingDamage, true, true, weapon};
    for (size_t i = 0; i < guidingRemoteHits.hunters.size(); ++i) {
        const auto& hunter = guidingRemoteHits.hunters[i];
        if (!hunter.actorKey) break;
        sample.players[i + 1] = {i + 2, hunterName(hunter.row.name.data()), hunter.damage, false,
            guidingLocalSlot >= 0 && roster[hunter.slot] == hunter.row, hunter.weapon};
    }
    sample.expeditionHitsValid = true;
}
bool hashExecutable(char (&hex)[65]) {
    wchar_t path[32768]{};
    if (!GetModuleFileNameW(nullptr, path, 32768)) return false;
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    bool ok = BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) >= 0;
    if (ok) ok = BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0) >= 0;
    std::vector<UCHAR> buffer(1024 * 1024);
    DWORD count = 0;
    while (ok) {
        if (!ReadFile(file, buffer.data(), static_cast<DWORD>(buffer.size()), &count, nullptr)) { ok = false; break; }
        if (!count) break;
        ok = BCryptHashData(hash, buffer.data(), count, 0) >= 0;
    }
    UCHAR digest[32]{};
    if (ok) ok = BCryptFinishHash(hash, digest, sizeof(digest), 0) >= 0;
    if (hash) BCryptDestroyHash(hash);
    if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0);
    CloseHandle(file);
    constexpr char digits[] = "0123456789abcdef";
    if (ok) for (int i = 0; i < 32; ++i) {
        hex[2*i] = digits[digest[i] >> 4]; hex[2*i+1] = digits[digest[i] & 15];
    }
    hex[64] = 0;
    return ok;
}
}
void initializeReader() {
    base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
    char hash[65]{};
    if (!hashExecutable(hash)) { log("Cannot verify game executable. Damage reading disabled."); return; }
    const bool compatible = std::strcmp(hash, TestedHash) == 0;
    if (compatible) {
        guidingLandsHooks = initializeGuidingLands();
        guidingRemoteHook = guidingLandsHooks && initializeReceivedHits();
        log("Expedition hit capture: local=%d received=%d", guidingLandsHooks, guidingRemoteHook);
    }
    supported = compatible;
    log("Game SHA256 %s; memory profile %s", hash, compatible ? "421810 enabled" : "unsupported (disabled)");
}
Sample readSample() {
    Sample s;
    if (!supported.load()) return s;
    const auto quest = chain(base + QuestRva, {0});
    if (!quest || !read(quest + 0x4c, s.questId) || !read(quest + 0x54, s.state)) return s;
    if (s.questId < -1 || s.questId > 1000000 || s.state < 0 || s.state > 7) return s;
    if (s.questId == -1) s.questId = 0; // normal no-quest sentinel in town
    // Known read-only zone field in the verified 421810 profile.
    const auto zone=chain(base+ZoneRva,{0xaed0});
    if ((!zone || !read(zone,s.stage)) && s.questId == 0) return s;
    s.expedition=isExpeditionField(s.questId,s.state,s.stage);
    s.valid = true;
    static int lastId=-2,lastState=-1,lastStage=-1;
    if(lastId!=s.questId||lastState!=s.state||lastStage!=s.stage) {
        log("Field context: quest=%d state=%d stage=%d expedition=%d",s.questId,s.state,s.stage,s.expedition);
        lastId=s.questId;lastState=s.state;lastStage=s.stage;
    }
    sampleExpedition(s);
    if(s.expedition)return s;
    if (s.state < 2 || s.state > 5 || s.questId <= 0) return s;
    const auto party = chain(base + PartyRva, {0x1ab0});
    const auto damage = chain(base + 0x051c46b8, {0x258, 0x38, 0x450, 0x8, 0x48});
    if (!party || !damage) return s;
    const auto ownName = localName();
    const int ownWeapon = localWeapon();
    bool any = false;
    for (size_t i = 0; i < 4; ++i) {
        std::uintptr_t player = 0;
        // Party entries: nine int64 fields and four int32 fields.
        if (!read(party + i * 0x58, player)) return s;
        if (!player) continue;
        auto name = nameAt(player + 0x49);
        if (name.empty()) continue;
        std::int32_t value = 0;
        if (!read(damage + i * 0x2a0, value) || value < 0 || value > 100000000) return s;
        s.players[i] = {player, name, static_cast<std::uint32_t>(value), !ownName.empty() && ownName == name, true};
        std::uint8_t weapon = 255;
        if (s.players[i].local && validWeapon(ownWeapon)) s.players[i].weapon = ownWeapon;
        else if (read(player + 0x7c, weapon) && validWeapon(weapon)) s.players[i].weapon = weapon;
        any = true;
    }
    // Reject a sample taken across a quest transition or party-slot replacement.
    int endingState = -1, endingId = -1;
    if (!read(quest + 0x54, endingState) || !read(quest + 0x4c, endingId) ||
        endingState != s.state || endingId != s.questId) return Sample{};
    for (size_t i = 0; i < 4; ++i) if (s.players[i].id) {
        std::uintptr_t current = 0;
        if (!read(party + i * 0x58, current) || current != s.players[i].id) return Sample{};
    }
    s.countersValid = any;
    return s;
}
}
