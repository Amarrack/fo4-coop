#include "shots.h"
#include "combat_fx.h"
#include "diag.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <format>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "anim_drive.h"
#include "party_hits.h"
#include "shot_sync.h"
#include "throwables.h"
#include "allies.h"
#include "crash_log.h"
#include "rtti_peek.h"

namespace wp::plugin::shots {
namespace {

// Slots in a projectile class's table (CommonLibF4's Projectile.h numbering).
constexpr std::size_t kInitialize = 0xE2;       // InitializeImpl()
constexpr std::size_t kAddImpact = 0xE4;        // AddImpact(const ImpactCreation&)
constexpr std::size_t kInitialVelocity = 0xE7;  // AddInitialVelocity()
constexpr std::size_t kFormIdOffset = 0x14;     // TESForm::formID
constexpr std::uint8_t kGrenadeTable = 3;       // GrenadeProjectile in g_tables: thrown grenades and laid mines

using generic_t = std::uint64_t (*)(void*, void*, void*, void*);

struct Table {
    const char*            name;
    const char*            rtti;
    std::uintptr_t         address = 0;
    std::atomic<generic_t> init{nullptr}, velocity{nullptr}, impact{nullptr};
};
std::array<Table, 7> g_tables{{
    {"MissileProjectile", ".?AVMissileProjectile@@"},
    {"ArrowProjectile", ".?AVArrowProjectile@@"},
    {"BeamProjectile", ".?AVBeamProjectile@@"},
    {"GrenadeProjectile", ".?AVGrenadeProjectile@@"},
    {"FlameProjectile", ".?AVFlameProjectile@@"},
    {"ConeProjectile", ".?AVConeProjectile@@"},
    {"BarrierProjectile", ".?AVBarrierProjectile@@"},
}};

enum class Stage : std::uint8_t { Start, Velocity, Impact };

// What a hook saw, copied out on whatever thread the game runs projectiles on.
struct Seen {
    Stage         stage = Stage::Start;
    std::uint8_t  table = 0;
    bool          readable = false, impactReadable = false;
    std::uint32_t ref = 0, base = 0, shooter = 0, weapon = 0, ammo = 0, explosion = 0;
    bool          defused = false;    // a stand-in's grenade whose explosion we took away
    std::uint32_t shooterHandle = 0;  // as the projectile stores it; looked up on the game thread
    float         pos[3] = {}, angle[3] = {}, vel[3] = {}, dir[3] = {};
    float         damage = 0, range = 0, power = 0, age = 0, moved = 0, speedMult = 0;
    std::uint64_t flags = 0;
    bool          disarmed = false;   // a stand-in's shot whose damage we took away
    bool          aimed = false;      // a stand-in's shot turned onto its player's line
    float         damageWas = 0;
    // Impact
    float         point[3] = {}, normal[3] = {};
    std::uint32_t collidee = 0, collideeBase = 0, index = 0;
    bool          backface = false, trigger = false;
    bool          passed = false;  // one of the party's bullets that would have landed on one of the party
};
std::mutex        g_mtx;
std::vector<Seen> g_seen;  // under g_mtx
std::atomic<std::uint64_t> g_dropped{0};

// Who fires, known inside the hooks without asking the game: the handles of our own
// character and of the other players' stand-ins, refreshed every frame.
std::atomic<std::uint32_t>                g_ownHandle{0};
std::array<std::atomic<std::uint32_t>, 8> g_standInHandles{};
std::atomic<bool>                         g_harmless{true};   // INI standin_shots_harmless
std::atomic<bool>                         g_partyPass{false}; // friendly_fire 0 and INI party_shots_pass
std::atomic<std::uint64_t>                g_passedCount{0};
std::atomic<std::int64_t>                 g_ownShotMs{0};     // steady clock, ms; 0 = never
std::atomic<std::uint64_t>                g_disarmed{0};
std::atomic<std::uint64_t>                g_defused{0};      // stand-ins' grenades whose explosion was taken off

std::int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

bool isStandInHandle(std::uint32_t handle) {
    if (!handle) return false;
    for (const auto& h : g_standInHandles)
        if (h.load(std::memory_order_relaxed) == handle) return true;
    return false;
}

std::uint32_t formIdAt(const void* form) {
    std::uint32_t id = 0;
    if (!form || !rtti::copyBytes(static_cast<const unsigned char*>(form) + kFormIdOffset, &id, sizeof(id))) return 0;
    return id;
}

template <class T>
T field(const unsigned char* bytes, std::size_t offset) {
    T v{};
    std::memcpy(&v, bytes + offset, sizeof(T));
    return v;
}

void read(void* self, Seen& s) {
    unsigned char bytes[sizeof(RE::Projectile)];
    if (!rtti::copyBytes(self, bytes, sizeof(bytes))) return;
    s.readable = true;
    using P = RE::Projectile;
    s.ref = field<std::uint32_t>(bytes, kFormIdOffset);
    const auto loc = field<RE::NiPoint3>(bytes, offsetof(P, data) + offsetof(RE::OBJ_REFR, location));
    const auto ang = field<RE::NiPoint3>(bytes, offsetof(P, data) + offsetof(RE::OBJ_REFR, angle));
    const auto vel = field<RE::NiPoint3>(bytes, offsetof(P, velocity));
    const auto dir = field<RE::NiPoint3>(bytes, offsetof(P, movementDirection));
    s.pos[0] = loc.x, s.pos[1] = loc.y, s.pos[2] = loc.z;
    s.angle[0] = ang.x, s.angle[1] = ang.y, s.angle[2] = ang.z;
    s.vel[0] = vel.x, s.vel[1] = vel.y, s.vel[2] = vel.z;
    s.dir[0] = dir.x, s.dir[1] = dir.y, s.dir[2] = dir.z;
    s.damage = field<float>(bytes, offsetof(P, damage));
    s.range = field<float>(bytes, offsetof(P, range));
    s.power = field<float>(bytes, offsetof(P, power));
    s.age = field<float>(bytes, offsetof(P, age));
    s.moved = field<float>(bytes, offsetof(P, distanceMoved));
    s.speedMult = field<float>(bytes, offsetof(P, speedMult));
    s.flags = field<std::uint64_t>(bytes, offsetof(P, flags));
    s.base = formIdAt(field<void*>(bytes, offsetof(P, data) + offsetof(RE::OBJ_REFR, objectReference)));
    s.weapon = formIdAt(field<void*>(bytes, offsetof(P, weaponSource)));  // its first member is the weapon record
    s.ammo = formIdAt(field<void*>(bytes, offsetof(P, ammoSource)));
    s.shooterHandle = field<std::uint32_t>(bytes, offsetof(P, shooter));
    s.explosion = formIdAt(field<void*>(bytes, offsetof(P, explosion)));
}

// Who fired decides two things, right in the hook. Our own character's shot marks "we
// are attacking" (a pipe pistol's single shot is over before anything else notices it:
// fifth Steam test, the guest's hits were not counted as his). A stand-in's shot is for
// show: the player behind it does the damage in their own game and reports it, so the
// copy of the bullet here must not hurt anyone a second time.
void judge(void* self, Seen& s) {
    if (!s.readable || !s.shooterHandle) return;
    // Grenades and mines (throwables.h): the thrower's game is the only one that flies one.
    // A signal gun's shot (the flare gun, allies.h) is followed the same way.
    const bool thrown = s.table == kGrenadeTable || allies::isCallGun(s.weapon);
    if (s.shooterHandle == g_ownHandle.load(std::memory_order_relaxed)) {
        g_ownShotMs.store(nowMs(), std::memory_order_relaxed);
        // A signal whose help the host's game has to run (flare gun, artillery smoke): on a
        // guest it loses its explosion, so our own game calls nobody; the host sets it off
        // at the spot where ours ends. The others are still told which explosion it was.
        if (thrown && s.explosion && allies::defuseOwn(s.weapon)) {
            void* none = nullptr;
            std::memcpy(static_cast<unsigned char*>(self) + offsetof(RE::Projectile, explosion), &none, sizeof(none));
            s.defused = true;
        }
        if (thrown && s.stage == Stage::Start) throwables::ownLaunched(s.ref, s.base, s.weapon, s.explosion);
        // Every other projectile of ours is told to the others, so their stand-in of us
        // fires the same shot (shot_sync.h).
        if (!thrown && s.stage == Stage::Start) shot_sync::ownLaunched(s.ref, s.base, s.weapon, s.ammo, s.pos, s.angle);
    } else if (isStandInHandle(s.shooterHandle)) {
        if (g_harmless.load(std::memory_order_relaxed) && s.damage != 0.f) {
            const float none = 0.f;
            std::memcpy(static_cast<unsigned char*>(self) + offsetof(RE::Projectile, damage), &none, sizeof(none));
            s.damageWas = s.damage;
            s.damage = 0.f;
            s.disarmed = true;
            g_disarmed.fetch_add(1, std::memory_order_relaxed);
        }
        // The grenade our game launched for a stand-in flies from the stand-in's aim, not
        // its player's (Dec 21 test: it came down 28 m from the real one and went off
        // there). It loses its explosion here and is taken out of the game on the next
        // frame; its player's own throw is shown instead.
        // A missile or an explosive bullet our game fires for a stand-in: its player's own
        // game says where the real one went off (combat_fx.h), so this copy must not go off
        // as well, somewhere else and with damage of its own.
        if (!thrown && s.explosion && combat_fx::defuseStandInBlasts()) {
            void* none = nullptr;
            std::memcpy(static_cast<unsigned char*>(self) + offsetof(RE::Projectile, explosion), &none, sizeof(none));
            s.defused = true;
            g_defused.fetch_add(1, std::memory_order_relaxed);
        }
        if (thrown && throwables::defuse()) {
            if (s.explosion) {
                void* none = nullptr;
                std::memcpy(static_cast<unsigned char*>(self) + offsetof(RE::Projectile, explosion), &none, sizeof(none));
                s.defused = true;
                g_defused.fetch_add(1, std::memory_order_relaxed);
            }
            if (s.stage == Stage::Start) throwables::standInLaunched(s.ref);
        }
        // The stand-in's shot stands for one its player fired: when that one is known
        // already, ours is turned onto its line, so it lands where the real one did.
        if (!thrown && s.stage == Stage::Start) {
            if (const auto aim = shot_sync::standInLaunched(s.shooterHandle, s.ref)) {
                const float x = aim->x, z = aim->z;
                auto* angle = static_cast<unsigned char*>(self) + offsetof(RE::Projectile, data) + offsetof(RE::OBJ_REFR, angle);
                std::memcpy(angle + offsetof(RE::NiPoint3, x), &x, sizeof(x));
                std::memcpy(angle + offsetof(RE::NiPoint3, z), &z, sizeof(z));
                s.aimed = true;
                s.angle[0] = x, s.angle[2] = z;
            }
        }
    }
}

void keep(const Seen& s) {
    std::scoped_lock lock(g_mtx);
    if (g_seen.size() >= 512) {
        ++g_dropped;
        return;
    }
    g_seen.push_back(s);
}

Table* tableOf(void* self) {
    std::uintptr_t vtable = 0;
    std::memcpy(&vtable, self, sizeof(vtable));
    for (auto& t : g_tables)
        if (t.address == vtable) return &t;
    return nullptr;
}

std::uint64_t startThunk(void* self, void* b, void* c, void* d) {
    auto* t = tableOf(self);
    const auto orig = t ? t->init.load() : nullptr;
    const auto r = orig ? orig(self, b, c, d) : 0;
    Seen s;
    s.stage = Stage::Start;
    s.table = t ? static_cast<std::uint8_t>(t - g_tables.data()) : 0xFF;
    read(self, s);
    judge(self, s);
    keep(s);
    return r;
}

std::uint64_t velocityThunk(void* self, void* b, void* c, void* d) {
    auto* t = tableOf(self);
    const auto orig = t ? t->velocity.load() : nullptr;
    const auto r = orig ? orig(self, b, c, d) : 0;
    Seen s;
    s.stage = Stage::Velocity;
    s.table = t ? static_cast<std::uint8_t>(t - g_tables.data()) : 0xFF;
    read(self, s);
    judge(self, s);
    keep(s);
    return r;
}

std::uint64_t impactThunk(void* self, void* data, void* c, void* d) {
    auto* t = tableOf(self);
    const auto orig = t ? t->impact.load() : nullptr;
    Seen s;
    s.stage = Stage::Impact;
    s.table = t ? static_cast<std::uint8_t>(t - g_tables.data()) : 0xFF;
    unsigned char bytes[sizeof(RE::Projectile::ImpactCreation)];
    if (rtti::copyBytes(data, bytes, sizeof(bytes))) {
        using I = RE::Projectile::ImpactCreation;
        s.impactReadable = true;
        const auto point = field<RE::NiPoint3>(bytes, offsetof(I, contactPoint));
        const auto normal = field<RE::NiPoint3>(bytes, offsetof(I, contactNormal));
        s.point[0] = point.x, s.point[1] = point.y, s.point[2] = point.z;
        s.normal[0] = normal.x, s.normal[1] = normal.y, s.normal[2] = normal.z;
        const auto* collidee = field<const unsigned char*>(bytes, offsetof(I, collidee));
        s.collidee = formIdAt(collidee);
        if (s.collidee) {
            void* base = nullptr;
            if (rtti::copyBytes(collidee + offsetof(RE::TESObjectREFR, data) + offsetof(RE::OBJ_REFR, objectReference), &base,
                                sizeof(base)))
                s.collideeBase = formIdAt(base);
        }
        s.backface = field<std::uint8_t>(bytes, offsetof(I, backface)) != 0;
        s.trigger = field<std::uint8_t>(bytes, offsetof(I, trigger)) != 0;
    }
    read(self, s);
    judge(self, s);  // before the game works out what the hit does
    if (s.readable && s.impactReadable && s.shooterHandle && s.table != kGrenadeTable) {
        if (s.shooterHandle == g_ownHandle.load(std::memory_order_relaxed)) shot_sync::ownImpact(s.ref, s.point, s.normal, s.collidee);
        else if (isStandInHandle(s.shooterHandle)) shot_sync::standInImpact(s.ref, s.point);
    }
    // Our own character's shot landed: what it sets off there is told to the others
    // (combat_fx.h). Grenades and mines are throwables.h's.
    if (s.readable && s.impactReadable && s.shooterHandle && s.shooterHandle == g_ownHandle.load(std::memory_order_relaxed) &&
        s.table != kGrenadeTable)
        combat_fx::ownImpact(s.base, s.weapon, s.explosion, s.collidee, s.point);
    // Players never shoot each other (friendly_fire 0): one of the party's bullets that
    // would land on one of the party (our character or a stand-in) lands on nothing. The
    // game gets a copy of the impact with no object in it, so it neither hurts nor makes
    // the hit actor flinch or fight back (Dec 20 test: the host shot his friend's stand-in
    // and it punched him).
    const auto own = g_ownHandle.load(std::memory_order_relaxed);
    const bool partyShooter = s.shooterHandle && (s.shooterHandle == own || isStandInHandle(s.shooterHandle));
    if (g_partyPass.load(std::memory_order_relaxed) && s.impactReadable && partyShooter && s.collidee &&
        party_hits::isPartyId(s.collidee)) {
        alignas(16) unsigned char copy[sizeof(RE::Projectile::ImpactCreation)];
        std::memcpy(copy, bytes, sizeof(copy));
        RE::TESObjectREFR* none = nullptr;
        std::memcpy(copy + offsetof(RE::Projectile::ImpactCreation, collidee), &none, sizeof(none));
        const float noDamage = 0.f;
        std::memcpy(static_cast<unsigned char*>(self) + offsetof(RE::Projectile, damage), &noDamage, sizeof(noDamage));
        s.passed = true;
        g_passedCount.fetch_add(1, std::memory_order_relaxed);
        const auto r = orig ? orig(self, copy, c, d) : 0;
        s.index = static_cast<std::uint32_t>(r);
        keep(s);
        return r;
    }
    const auto r = orig ? orig(self, data, c, d) : 0;
    s.index = static_cast<std::uint32_t>(r);
    keep(s);
    return r;
}

std::string nameOf(std::uint32_t formId) {
    if (!formId) return "none";
    auto* form = RE::TESForm::GetFormByID(formId);
    if (!form) return std::format("{:08X}", formId);
    const auto name = RE::TESFullName::GetFullName(*form);
    return name.empty() ? std::format("{:08X}", formId) : std::format("{:08X} '{}'", formId, name);
}

std::string who(std::uint32_t shooter, std::uint32_t handle) {
    if (!shooter) return handle ? std::format("handle {:X} (not looked up)", handle) : std::string("nobody (no shooter recorded)");
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (player && player->GetFormID() == shooter) return "OUR OWN CHARACTER";
    auto* form = RE::TESForm::GetFormByID(shooter);
    auto* actor = form ? form->As<RE::Actor>() : nullptr;
    if (!actor) return std::format("{:08X} (not an actor)", shooter);
    const auto* npc = actor->GetNPC();
    const auto name = npc ? RE::TESFullName::GetFullName(*npc) : std::string_view{};
    return std::format("{}{:08X} ({})", anim_drive::standInBaseOf(actor) ? "ANOTHER PLAYER'S STAND-IN " : "actor ", shooter,
                       name.empty() ? std::string_view{"unnamed"} : name);
}

bool          g_installed = false;
bool          g_handles = false;  // the game's handle lookup is in the Address Library

// The shooter is stored as a handle. The game's own lookup turns a stale or wrong one
// into "nobody"; it is only called when the Address Library really has it.
std::uint32_t shooterOf(std::uint32_t handle) {
    if (!handle || !g_handles) return 0;
    RE::ObjectRefHandle h;
    static_assert(sizeof(h) == sizeof(handle));
    std::memcpy(static_cast<void*>(&h), &handle, sizeof(handle));
    const auto ref = h.get();
    return ref ? ref->GetFormID() : 0;
}
int           g_logged = 0;
std::uint64_t g_starts = 0, g_velocities = 0, g_impacts = 0, g_ownShots = 0, g_standInShots = 0, g_otherShots = 0;
std::chrono::steady_clock::time_point g_summaryAt{};

}  // namespace

void install(const Settings& s) {
    if (g_installed) return;
    g_installed = true;
    g_harmless = s.standinShotsHarmless;
    g_partyPass = !s.friendlyFire && s.partyShotsPass;
    if (!s.shotProbe) {
        LOG_I(Sync, "shots: shot_probe 0; the game's projectile tables are left alone");
        return;
    }
    const std::array<REL::ID, 7> ids{RE::VTABLE::MissileProjectile[0], RE::VTABLE::ArrowProjectile[0],
                                     RE::VTABLE::BeamProjectile[0],    RE::VTABLE::GrenadeProjectile[0],
                                     RE::VTABLE::FlameProjectile[0],   RE::VTABLE::ConeProjectile[0],
                                     RE::VTABLE::BarrierProjectile[0]};
    const auto base = rtti::imageBase();
    const auto lookup = RE::ID::BSPointerHandle::BSPointerHandleManagerInterface::GetSmartPointer;
    g_handles = crash_log::knowsId(lookup.id()) && rtti::inGameImage(lookup.address());
    if (!g_handles)
        LOG_W(Sync, "shots: the Address Library has no handle lookup (id {}); shooters are logged as raw handles only",
              lookup.id());
    int hooked = 0;
    for (std::size_t i = 0; i < g_tables.size(); ++i) {
        auto& t = g_tables[i];
        const REL::Relocation<std::uintptr_t> where{ids[i]};
        const auto address = where.address();
        char cls[96] = "?";
        std::uint32_t offset = 0xFFFFFFFFu;
        const bool named = rtti::inGameImage(address) && rtti::className(address, cls, sizeof(cls), &offset);
        if (!named || std::strcmp(cls, t.rtti) != 0 || offset != 0) {
            LOG_W(Sync, "shots: {} not watched: the table at +{:X} reads as class '{}' offset {}", t.name, address - base,
                  named ? cls : "unreadable", offset);
            continue;
        }
        auto* vtbl = reinterpret_cast<std::uintptr_t*>(address);
        const auto wasInit = vtbl[kInitialize], wasVel = vtbl[kInitialVelocity], wasImpact = vtbl[kAddImpact];
        if (!rtti::inGameImage(wasInit) || !rtti::inGameImage(wasVel) || !rtti::inGameImage(wasImpact)) {
            LOG_W(Sync, "shots: {} not watched: its table slots don't point into the game", t.name);
            continue;
        }
        t.init = reinterpret_cast<generic_t>(wasInit);
        t.velocity = reinterpret_cast<generic_t>(wasVel);
        t.impact = reinterpret_cast<generic_t>(wasImpact);
        t.address = address;
        const auto start = reinterpret_cast<std::uintptr_t>(&startThunk);
        const auto velocity = reinterpret_cast<std::uintptr_t>(&velocityThunk);
        const auto impact = reinterpret_cast<std::uintptr_t>(&impactThunk);
        const bool ok = REL::WriteSafe(reinterpret_cast<std::uintptr_t>(&vtbl[kInitialize]), &start, sizeof(start)) &&
                        REL::WriteSafe(reinterpret_cast<std::uintptr_t>(&vtbl[kInitialVelocity]), &velocity, sizeof(velocity)) &&
                        REL::WriteSafe(reinterpret_cast<std::uintptr_t>(&vtbl[kAddImpact]), &impact, sizeof(impact));
        LOG_I(Sync, "shots: {} {} (table +{:X}; start was +{:X}, first velocity +{:X}, impact +{:X})", t.name,
              ok ? "watched" : "COULD NOT BE HOOKED", address - base, wasInit - base, wasVel - base, wasImpact - base);
        hooked += ok;
    }
    LOG_I(Sync, "shots: watching {} of {} projectile classes (shot_probe = 1). Our own shots mark us as attacking; a "
                "stand-in's shots {} (standin_shots_harmless = {})",
          hooked, g_tables.size(), s.standinShotsHarmless ? "do no damage here" : "keep their damage",
          s.standinShotsHarmless ? 1 : 0);
}

void setStandIns(const std::vector<RE::Actor*>& actors) {
    std::size_t i = 0;
    for (auto* a : actors) {
        if (!a || i >= g_standInHandles.size()) continue;
        const auto h = a->GetHandle();
        std::uint32_t raw = 0;
        static_assert(sizeof(h) == sizeof(raw));
        std::memcpy(&raw, static_cast<const void*>(&h), sizeof(raw));
        g_standInHandles[i++].store(raw, std::memory_order_relaxed);
    }
    for (; i < g_standInHandles.size(); ++i) g_standInHandles[i].store(0, std::memory_order_relaxed);
}

void noteOwnAttack() { g_ownShotMs.store(nowMs(), std::memory_order_relaxed); }

bool ownShotWithin(std::chrono::milliseconds span) {
    const auto at = g_ownShotMs.load(std::memory_order_relaxed);
    return at != 0 && nowMs() - at < span.count();
}

void onFrame() {
    if (!g_installed) return;
    if (auto* own = RE::PlayerCharacter::GetSingleton()) {
        const auto h = own->GetHandle();
        std::uint32_t raw = 0;
        std::memcpy(&raw, static_cast<const void*>(&h), sizeof(raw));
        g_ownHandle.store(raw, std::memory_order_relaxed);
    }
    std::vector<Seen> seen;
    {
        std::scoped_lock lock(g_mtx);
        if (g_seen.empty()) return;
        seen.swap(g_seen);
    }
    auto* player = RE::PlayerCharacter::GetSingleton();
    const auto own = player ? player->GetFormID() : 0u;
    for (auto& s : seen) {
        s.shooter = shooterOf(s.shooterHandle);
        const char* cls = s.table < g_tables.size() ? g_tables[s.table].name : "unknown class";
        if (s.stage == Stage::Start) {
            ++g_starts;
            if (s.shooter == own && own) ++g_ownShots;
            else if (auto* f = RE::TESForm::GetFormByID(s.shooter); f && f->As<RE::Actor>() && anim_drive::standInBaseOf(f->As<RE::Actor>()))
                ++g_standInShots;
            else ++g_otherShots;
        } else if (s.stage == Stage::Velocity) {
            ++g_velocities;
        } else {
            ++g_impacts;
        }
        // The first 600 in full, then one in 20: an automatic weapon fills a log fast.
        if (g_logged >= 600 && !s.passed && (g_starts + g_velocities + g_impacts) % 20 != 0) continue;
        ++g_logged;
        if (!s.readable) {
            LOG_I(Sync, "shots: {} {}: the projectile was unreadable", cls,
                  s.stage == Stage::Start ? "start" : s.stage == Stage::Velocity ? "first velocity" : "impact");
            continue;
        }
        const float speed = std::sqrt(s.vel[0] * s.vel[0] + s.vel[1] * s.vel[1] + s.vel[2] * s.vel[2]);
        if (s.stage != Stage::Impact) {
            LOG_I(Sync, "shots: {} {} {:08X} (projectile {}) by {}: at ({:.0f}, {:.0f}, {:.0f}), angles ({:.3f}, {:.3f}, {:.3f}), "
                        "velocity ({:.0f}, {:.0f}, {:.0f}) = {:.0f} a second, direction ({:.3f}, {:.3f}, {:.3f}), weapon {}, "
                        "ammo {}, damage {:.1f}{}, range {:.0f}, power {:.2f}, speed mult {:.2f}, flags {:X}{}",
                  cls, s.stage == Stage::Start ? "START" : "FIRST VELOCITY", s.ref, nameOf(s.base), who(s.shooter, s.shooterHandle), s.pos[0],
                  s.pos[1], s.pos[2], s.angle[0], s.angle[1], s.angle[2], s.vel[0], s.vel[1], s.vel[2], speed, s.dir[0],
                  s.dir[1], s.dir[2], nameOf(s.weapon), nameOf(s.ammo), s.damage,
                  (s.disarmed ? std::format(" (was {:.1f}; a stand-in's shot is for show)", s.damageWas) : std::string()) +
                      (s.aimed ? " (turned onto its player's line)" : ""),
                  s.range,
                  s.power, s.speedMult, s.flags,
                  s.defused ? std::format("; its explosion {:08X} was taken off (its player's own throw is the one shown)", s.explosion)
                            : s.explosion ? std::format(", explosion {:08X}", s.explosion) : std::string());
        } else if (!s.impactReadable) {
            LOG_I(Sync, "shots: {} IMPACT {:08X} by {}: the impact data was unreadable (projectile at ({:.0f}, {:.0f}, {:.0f}))",
                  cls, s.ref, who(s.shooter, s.shooterHandle), s.pos[0], s.pos[1], s.pos[2]);
        } else {
            LOG_I(Sync, "shots: {} IMPACT {:08X} (projectile {}) by {}: hit at ({:.0f}, {:.0f}, {:.0f}), surface normal ({:.2f}, "
                        "{:.2f}, {:.2f}), on {}{}{}{}; it had flown {:.0f} units in {:.2f} s, was at ({:.0f}, {:.0f}, {:.0f}), "
                        "damage {:.1f}, impact number {}",
                  cls, s.ref, nameOf(s.base), who(s.shooter, s.shooterHandle), s.point[0], s.point[1], s.point[2], s.normal[0], s.normal[1],
                  s.normal[2],
                  s.collidee ? std::format("{:08X} (a {})", s.collidee, nameOf(s.collideeBase)) : std::string("the world (no object)"),
                  s.backface ? ", back face" : "", s.trigger ? ", a trigger" : "",
                  s.passed ? "; ONE OF THE PARTY: the bullet lands on nothing (friendly_fire 0)" : "", s.moved, s.age, s.pos[0], s.pos[1], s.pos[2],
                  s.damage, s.index);
        }
    }
    const auto now = std::chrono::steady_clock::now();
    if (now - g_summaryAt > std::chrono::seconds(10)) {
        g_summaryAt = now;
        LOG_D(Sync, "shots: so far {} projectiles started ({} by our own character, {} by other players' stand-ins, {} by "
                    "others), {} first velocities, {} impacts; {} times a stand-in's shot had its damage taken away, {} times its grenade its explosion; {} party bullets "
                    "kept off a party member; {} not logged because too many came at once",
              g_starts, g_ownShots, g_standInShots, g_otherShots, g_velocities, g_impacts, g_disarmed.load(), g_defused.load(),
              g_passedCount.load(), g_dropped.load());
    }
}

}  // namespace wp::plugin::shots
