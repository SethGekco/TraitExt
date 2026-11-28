#include "TraitEngine.h"

#include <Phobos.h>
#include <CCINIClass.h>
#include <ScenarioClass.h>
#include <SessionClass.h>
#include <TechnoTypeClass.h>
#include <TechnoClass.h>        // proximity gates walk TechnoClass::Array
#include <HouseClass.h>         // ... and ask it who owns what
#include <Fundamentals.h>       // Unsorted::CurrentFrame / LeptonsPerCell
#include <FootClass.h>          // generic_cast needs it complete
#include <FileSystem.h>
#include <CCFileClass.h>
#include <FileFormats/VXL.h>
#include <FileFormats/HVA.h>
#include <Memory.h>
#include <Utilities/Debug.h>

#include <ctime>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <cctype>
#include <iterator>             // std::size
#include <cmath>
#include <string>
#include <algorithm>
#include <unordered_map>
#include <unordered_set>

namespace TraitExt
{
    namespace
    {
        // Trait defs must outlive ProcessINI because instance pools point at
        // them for the whole match.
        // Per-match salt, published for the per-instance draw. Declared here
        // because InstanceRandom::Salt() reads it well before the load-time
        // state further down is declared.
        unsigned g_Salt = 0;
        // Deadband, in percentage points, for threshold gates. Without one a
        // unit sitting AT the threshold flips the gate every re-check - twice a
        // second - and each flip re-applies art and weapon.
        int g_GateHysteresis = 5;
        // Minimum frames a gate stays open. The value deadband cannot help a
        // proximity or mission gate - there is no value to widen - so those need
        // a TIME deadband instead. 30 frames is about two seconds.
        int g_GateDwell = 30;
        bool g_Report = false;
        std::unordered_map<std::string, TraitDef> g_Traits;
        std::unordered_map<std::string, InstancePool> g_InstancePools;
    }

    namespace
    {
        std::vector<std::pair<std::string, std::string>> g_CameoRestore;
        struct CameoOverride { std::string Target, Cameo, AltCameo; };
        std::vector<CameoOverride> g_CameoOverrides;
        // Targets a weapon key was written to, so the parsed result can be
        // read back once types exist.
        std::vector<std::string> g_WeaponTargets;
        bool g_CameoFixEnabled = true;
        bool g_CameoApplied = false;
    }

    namespace
    {
        std::vector<std::pair<std::string, std::string>> g_MixedTurrets;
        bool g_MixedTurretEnabled = true;
        bool g_MixedTurretApplied = false;

        // Load "<name>.VXL" + "<name>.HVA" into a VoxelStruct the caller owns.
        // Modelled on Antares' own turret loader so the pair is prepared the
        // same way (notably the HVA scale from the VXL tailer).
        bool LoadVoxelPair(VoxelStruct& out, const char* pName)
        {
            char filename[0x40];
            out.VXL = nullptr;
            out.HVA = nullptr;

            std::snprintf(filename, sizeof(filename), "%s.VXL", pName);
            VoxLib* pVXL = nullptr;
            {
                CCFileClass* const pFile = GameCreate<CCFileClass>(filename);
                if (!pFile)
                    return false;
                if (!pFile->Exists())
                {
                    GameDelete(pFile);
                    return false;
                }

                pVXL = static_cast<VoxLib*>(YRMemory::AllocateChecked(sizeof(VoxLib)));
                std::memset(pVXL, 0, sizeof(VoxLib));
                if (!pVXL->ReadFile(pFile, false))
                    pVXL->Initialized = true;
                GameDelete(pFile);
            }

            std::snprintf(filename, sizeof(filename), "%s.HVA", pName);
            MotLib* pHVA = nullptr;
            if (CCFileClass* const pFile = GameCreate<CCFileClass>(filename))
            {
                if (pFile->Exists())
                {
                    pHVA = static_cast<MotLib*>(YRMemory::AllocateChecked(sizeof(MotLib)));
                    std::memset(pHVA, 0, sizeof(MotLib));
                    if (!pHVA->ReadFile(pFile))
                        pHVA->LoadedFailed = 1;
                }
                GameDelete(pFile);
            }

            if (pHVA && !pVXL->Initialized && !pHVA->LoadedFailed)
            {
                auto const& tailer = pVXL->TailerData[pVXL->HeaderData->limb_number];
                pHVA->Scale(tailer.HVAMultiplier);
                out.VXL = pVXL;
                out.HVA = pHVA;
                return true;
            }
            return false;
        }
    }

    namespace
    {
        // Read from TechnoClass::GetWeapon, which PerfExt lane 3 reaches on
        // WORKER threads, and written by gate evaluation from
        // TechnoClass::Update on the game thread. It still needs no lock, and
        // that is load-bearing enough to write down:
        //
        // lane 3 is FORK-JOIN. Workers run CanAutoTargetObject only inside
        // Pool::Run; the game thread enters Pool::Run from within one
        // FootClass::GreatestThreat call, takes its own share of the same jobs,
        // and leaves only once every job is done (acquire load on a done
        // counter the workers bump with release). It runs nothing else
        // meanwhile - no TechnoClass::Update, no gate evaluation - and between
        // forks the workers only spin on the pool. So Update cannot be writing
        // this map while a worker reads it, and concurrent READS of an
        // unordered_map are safe. (From the PerfExt session 2026-11-09; don't
        // re-derive it.)
        //
        // Reachability of the read is from the static call tree in
        // PerfExt/docs/lane3-audit-gamemd.md - row 0x70e140, pass 1 - NOT from
        // an observed call. The "GetWeapon hook REACHED" line in a Verify game
        // does not show phase 1 reached it, because GetWeapon has many callers.
        //
        // An SRW lock was added here on 2026-11-09 and reverted the same day:
        // it guarded a race the architecture already precludes, and cost every
        // worker an interlocked acquire on one shared lock word in the game's
        // hottest loop.
        //
        // WHAT WOULD BREAK IT: lane 3 overlapping game logic with the worker
        // phase instead of joining first, or any worker-side path gaining a
        // WRITE to this map. Either one brings the lock back.
        std::unordered_map<void*, TechnoTypeClass*> g_VariantWeapon;
        std::unordered_set<std::string> g_WeaponClones;
        bool g_VariantWeaponEnabled = true;
        // Slots the trait spelled out per clone, and whether that clone's own
        // gun outranks the slot the engine asks for.
        std::unordered_map<std::string, std::vector<int>> g_DeclaredSlots;
        std::unordered_map<std::string, bool> g_ForceWeapon;
        bool g_ForceWeaponDefault = false;
    }

    // GateMode=Auto|Draw|Convert. Auto is deliberately the default: the
    // classification already knows which mechanism can deliver each key, so
    // the author writes vanilla tags and never has to choose. Draw pins a
    // trait to the cheap swap (and accepts that type keys will not apply);
    // Convert forces the full repoint even for an art-only trait.
    // Keys a GATED trait can never deliver, reported where the report is
    // actually reachable.
    //
    // These warnings used to live inside the clone-furnishing loop, which only
    // runs when a clone exists - and a trait made of nothing but Cost= creates
    // no clone, so the one diagnostic that would have explained it was behind
    // the early-out. Rex's T_BadCost test produced a REPORT line and complete
    // silence otherwise. That is the fourth time a diagnostic of mine has been
    // unreachable from the case it describes, so it now runs off the trait
    // definition itself, before any clone decision is taken.
    void WarnUnreachableKeys(const TraitDef& def, const std::string& target)
    {
        for (const auto& e : def.Entries)
        {
            const char* const k = e.first.c_str();
            switch (VariantType::ClassifyKey(k))
            {
            case VariantType::Reach::BuildScope:
                Debug::Log("[TraitExt] WARN trait '%s' on %s: '%s' is a HOUSE "
                    "question - it is asked while deciding what can be built, "
                    "before the unit exists, so there is no single unit for it to "
                    "answer about. Set it on [%s] with a load-time trait, where it "
                    "works fully.\n",
                    def.Name.c_str(), target.c_str(), k, target.c_str());
                break;
            case VariantType::Reach::ArtFile:
                Debug::Log("[TraitExt] WARN trait '%s' on %s: '%s' lives in "
                    "artmd.ini, which TraitExt does not read. Put it in the art "
                    "section that Image= names. (Cameo/AltCameo are the exceptions "
                    "and are handled.)\n", def.Name.c_str(), target.c_str(), k);
                break;
            default:
                break;
            }
        }
    }

    VariantType::Mode ParseGateMode(const std::string& v, const char* who)
    {
        if (v.empty())
            return VariantType::Mode::Auto;
        if (!_stricmp(v.c_str(), "auto"))
            return VariantType::Mode::Auto;
        if (!_stricmp(v.c_str(), "draw"))
            return VariantType::Mode::Draw;
        if (!_stricmp(v.c_str(), "convert"))
            return VariantType::Mode::Convert;
        Debug::Log("[TraitExt] WARN %s: GateMode='%s' is not one of "
            "Auto/Draw/Convert; using Auto\n", who, v.c_str());
        return VariantType::Mode::Auto;
    }

    bool IsWeaponKey(const char* k)
    {
        static const char* const kWeaponKeys[] = {
            "Primary", "Secondary", "ElitePrimary", "EliteSecondary",
            // The SELECTORS belong to the family too. Without them a variant
            // could carry Weapon1= and still be read through Primary=, or vice
            // versa - and a clone silently dropped WeaponCount entirely, which
            // is how "Weapon1= plus WeaponCount=1" could not be expressed.
            "WeaponCount", "Gunner", "IsGattling",
        };
        for (const char* w : kWeaponKeys)
            if (!_stricmp(k, w))
                return true;
        // WeaponN / EliteWeaponN across the engine's WHOLE 18-slot array. The
        // slots used to be spelled out and the list stopped at 8, so a gated
        // trait that set only Weapon9= did not look like it wanted a weapon,
        // never got a clone, and did nothing - even though FurnishClone has
        // always carried all 18 slots across. Gattling types reach past 8.
        const char* digits = nullptr;
        if (!_strnicmp(k, "EliteWeapon", 11))
            digits = k + 11;
        else if (!_strnicmp(k, "Weapon", 6))
            digits = k + 6;
        if (!digits || !*digits)
            return false;
        for (const char* d = digits; *d; ++d)
            if (*d < '0' || *d > '9')
                return false;
        const int slot = std::atoi(digits);
        return slot >= 1 && slot <= 18;
    }

    namespace VariantWeapon
    {
        void MarkClone(const std::string& cloneID)
        {
            if (g_WeaponClones.insert(cloneID).second)
                Debug::Log("[TraitExt]   %s: carries its own weapon(s)\n", cloneID.c_str());
        }
        bool CloneHasWeapon(const std::string& cloneID)
        {
            return g_WeaponClones.count(cloneID) != 0;
        }
        void Assign(::TechnoClass* pThis, const char* cloneID)
        {
            if (!pThis || !cloneID || !*cloneID)
                return;
            if (!g_WeaponClones.count(cloneID))
                return;     // this variant defines no weapon: keep the base one

            TechnoTypeClass* const p = TechnoTypeClass::Find(cloneID);
            if (!p)
            {
                static std::unordered_set<std::string> s_warned;
                if (s_warned.insert(cloneID).second)
                    Debug::Log("[TraitExt] WARN weapon variant '%s' is not a TechnoType\n",
                        cloneID);
                return;
            }
            g_VariantWeapon[pThis] = p;
        }
        void DeclareSlot(const std::string& cloneID, int index)
        {
            if (index < 0)
                return;
            auto& v = g_DeclaredSlots[cloneID];
            if (std::find(v.begin(), v.end(), index) == v.end())
                v.push_back(index);
        }
        bool SlotDeclared(const char* cloneID, int index)
        {
            if (!cloneID)
                return false;
            const auto it = g_DeclaredSlots.find(cloneID);
            if (it == g_DeclaredSlots.end())
                return false;
            return std::find(it->second.begin(), it->second.end(), index)
                != it->second.end();
        }
        int FirstDeclaredSlot(const char* cloneID)
        {
            if (!cloneID)
                return -1;
            const auto it = g_DeclaredSlots.find(cloneID);
            if (it == g_DeclaredSlots.end() || it->second.empty())
                return -1;
            return *std::min_element(it->second.begin(), it->second.end());
        }
        void SetForce(const std::string& cloneID, bool on) { g_ForceWeapon[cloneID] = on; }
        bool Force(const char* cloneID)
        {
            if (!cloneID)
                return false;
            const auto it = g_ForceWeapon.find(cloneID);
            return it == g_ForceWeapon.end() ? g_ForceWeaponDefault : it->second;
        }

        void Forget(::TechnoClass* pThis) { g_VariantWeapon.erase(pThis); }
        bool Any() { return !g_VariantWeapon.empty(); }
        bool Enabled() { return g_VariantWeaponEnabled; }
        void SetEnabled(bool on) { g_VariantWeaponEnabled = on; }

        TechnoTypeClass* For(::TechnoClass* pThis)
        {
            const auto it = g_VariantWeapon.find(pThis);
            return it == g_VariantWeapon.end() ? nullptr : it->second;
        }
    }

    namespace MixedTurret
    {
        void Remember(const std::string& cloneID, const std::string& turretArt)
        {
            g_MixedTurrets.emplace_back(cloneID, turretArt);
        }

        bool Enabled() { return g_MixedTurretEnabled; }
        void SetEnabled(bool on) { g_MixedTurretEnabled = on; }

        void Apply()
        {
            if (!g_MixedTurretEnabled || g_MixedTurrets.empty() || g_MixedTurretApplied)
                return;
            g_MixedTurretApplied = true;

            for (const auto& kv : g_MixedTurrets)
            {
                TechnoTypeClass* const pType = TechnoTypeClass::Find(kv.first.c_str());
                if (!pType)
                    continue;

                char name[0x40];
                int loaded = 0;

                // Slot 0 covers the single-turret case; the indexed slots cover
                // multi-turret donors (Prism-style). Missing files are normal.
                std::snprintf(name, sizeof(name), "%sTUR", kv.second.c_str());
                if (LoadVoxelPair(pType->TurretVoxel, name))
                    ++loaded;
                if (LoadVoxelPair(pType->ChargerTurrets[0], name))
                    ++loaded;

                std::snprintf(name, sizeof(name), "%sBARL", kv.second.c_str());
                if (LoadVoxelPair(pType->BarrelVoxel, name))
                    ++loaded;
                if (LoadVoxelPair(pType->ChargerBarrels[0], name))
                    ++loaded;

                for (int i = 1; i < 4; ++i)
                {
                    std::snprintf(name, sizeof(name), "%sTUR%d", kv.second.c_str(), i);
                    if (LoadVoxelPair(pType->ChargerTurrets[i], name))
                        ++loaded;
                    std::snprintf(name, sizeof(name), "%sBARL%d", kv.second.c_str(), i);
                    if (LoadVoxelPair(pType->ChargerBarrels[i], name))
                        ++loaded;
                }

                Debug::Log("[TraitExt] mixed turret: %s now wears '%s' turret art (%d voxel pair(s))\n",
                    kv.first.c_str(), kv.second.c_str(), loaded);
            }
        }
    }

    namespace Diagnostics
    {
        // Its OWN entry point, not folded into CameoFix::Apply. The first
        // version lived there and never ran, because Apply bails when
        // g_CameoRestore is empty - a diagnostic hidden behind an unrelated
        // feature's guard is the third instance of that mistake in this project.
        void ReportParsedWeapons()
        {
            static bool s_done = false;
            if (s_done || g_WeaponTargets.empty())
                return;
            s_done = true;

            for (const auto& id : g_WeaponTargets)
            {
                TechnoTypeClass* const pT = TechnoTypeClass::Find(id.c_str());
                if (!pT)
                {
                    Debug::Log("[TraitExt] PARSED %s: type NOT FOUND\n", id.c_str());
                    continue;
                }
                Debug::Log("[TraitExt] PARSED %s: WeaponCount=%d TurretCount=%d "
                    "Weapon[0]=%s Weapon[1]=%s Elite[0]=%s\n",
                    pT->ID, pT->WeaponCount, pT->TurretCount,
                    pT->Weapon[0].WeaponType ? pT->Weapon[0].WeaponType->ID : "(null)",
                    pT->Weapon[1].WeaponType ? pT->Weapon[1].WeaponType->ID : "(null)",
                    pT->EliteWeapon[0].WeaponType
                        ? pT->EliteWeapon[0].WeaponType->ID : "(null)");
            }
        }
    }

    namespace CameoFix
    {
        void Remember(const std::string& targetID, const std::string& originalArt)
        {
            g_CameoRestore.emplace_back(targetID, originalArt);
        }

        bool Enabled() { return g_CameoFixEnabled; }
        void SetEnabled(bool on) { g_CameoFixEnabled = on; }

        void Apply()
        {
            if (!g_CameoFixEnabled || g_CameoRestore.empty())
                return;

            // 0x679CAF fires once per rules pass, so without this guard the
            // whole restore re-runs several times per game start, reloading and
            // leaking an SHP for every affected type each time. Reset by
            // ProcessINI so a later match still gets its cameos restored.
            if (g_CameoApplied)
                return;
            g_CameoApplied = true;

            // Explicit overrides are applied LAST, below, so they beat the
            // keep-original restore for the same type.

            for (const auto& kv : g_CameoRestore)
            {
                TechnoTypeClass* const pType = TechnoTypeClass::Find(kv.first.c_str());
                if (!pType)
                    continue;

                // Resolve the cameo the ORIGINAL art section would have used:
                // an explicit Cameo= in that art section, else the <art>ICON
                // filename convention.
                char buffer[0x40];
                // INI_Art is a CCINIClass by value, not a pointer.
                CCINIClass::INI_Art.ReadString(kv.second.c_str(), "Cameo", "", buffer, sizeof(buffer));

                std::string cameo(buffer);
                while (!cameo.empty() && static_cast<unsigned char>(cameo.back()) <= ' ')
                    cameo.pop_back();
                size_t lead = 0;
                while (lead < cameo.size() && static_cast<unsigned char>(cameo[lead]) <= ' ')
                    ++lead;
                cameo = cameo.substr(lead);
                if (cameo.empty())
                    cameo = kv.second + "ICON";
                if (cameo.size() < 5 || _stricmp(cameo.c_str() + cameo.size() - 4, ".shp") != 0)
                    cameo += ".shp";

                if (SHPStruct* const pSHP = FileSystem::LoadSHPFile(cameo.c_str()))
                {
                    std::strncpy(pType->CameoFile, cameo.c_str(), sizeof(pType->CameoFile) - 1);
                    pType->CameoFile[sizeof(pType->CameoFile) - 1] = '\0';
                    pType->Cameo = pSHP;
                    Debug::Log("[TraitExt] cameo kept for %s: '%s' (original art '%s')\n",
                        kv.first.c_str(), cameo.c_str(), kv.second.c_str());
                }
                else
                {
                    Debug::Log("[TraitExt] WARN cameo '%s' for %s failed to load; "
                        "sidebar will show the redirected art's cameo instead\n",
                        cameo.c_str(), kv.first.c_str());
                }
            }

            // Explicit trait cameos, last so they beat the restore above.
            for (const auto& ov : g_CameoOverrides)
            {
                TechnoTypeClass* const pType = TechnoTypeClass::Find(ov.Target.c_str());
                if (!pType)
                {
                    Debug::Log("[TraitExt] WARN Cameo= for '%s': no such type\n",
                        ov.Target.c_str());
                    continue;
                }

                auto load = [&](const std::string& name, char* pField, int fieldSize,
                    SHPStruct** ppSHP, const char* what) -> void
                {
                    if (name.empty())
                        return;

                    // Authors write "GTNKICON"; the loader wants a filename.
                    std::string file = name;
                    if (file.size() < 5
                        || _stricmp(file.c_str() + file.size() - 4, ".shp") != 0)
                        file += ".shp";

                    if (SHPStruct* const pSHP = FileSystem::LoadSHPFile(file.c_str()))
                    {
                        std::strncpy(pField, file.c_str(), fieldSize - 1);
                        pField[fieldSize - 1] = '\0';
                        *ppSHP = pSHP;
                        Debug::Log("[TraitExt] %s: %s set to '%s'\n",
                            ov.Target.c_str(), what, file.c_str());
                    }
                    else
                    {
                        // Naming a cameo that is not in any MIX is the likely
                        // mistake, and it is silent otherwise.
                        Debug::Log("[TraitExt] WARN %s: %s '%s' failed to load - "
                            "is it in an installed MIX?\n",
                            ov.Target.c_str(), what, file.c_str());
                    }
                };

                load(ov.Cameo, pType->CameoFile,
                    static_cast<int>(sizeof(pType->CameoFile)), &pType->Cameo, "Cameo");
                load(ov.AltCameo, pType->AltCameoFile,
                    static_cast<int>(sizeof(pType->AltCameoFile)), &pType->AltCameo,
                    "AltCameo");
            }
        }

        void Override(const std::string& targetID, const std::string& cameo,
            const std::string& altCameo)
        {
            g_CameoOverrides.push_back(CameoOverride { targetID, cameo, altCameo });
        }
    }

    namespace
    {
        std::unordered_map<std::string, std::vector<const TraitDef*>> g_SpyTraits;
    }

    namespace
    {
        std::unordered_map<std::string, std::vector<ConditionalTrait>> g_Conditional;

        // Every type ID any proximity gate watches for, and the per-frame
        // snapshot of where those objects currently are.
        // Every ID that appears in a real type list. A donor NOT in here is a
        // dummy "package" section, and must be treated as a FRAGMENT rather than
        // a complete unit - see ExpandInheritFrom.
        std::unordered_set<std::string> g_RealTypes;
        // ART name -> a real unit that wears that art. Needed because a trait
        // writes Image=<ART SECTION>, and art sections live in artmd.ini: the
        // Grizzly's art is [GTNK], which does not exist in the RULES ini at
        // all. Reading turret tags from the art name therefore found nothing
        // and the clone was written Turret=no - a Grizzly hull with no turret,
        // on every gated trait using Image=GTNK. Image=SREF only worked
        // because SREF happens to be both a unit and its own art name.
        std::unordered_map<std::string, std::string> g_ArtOwner;   // lazy cache
        // Which registered unit wears this art? Scanned on demand: 581 types
        // times a handful of clones is nothing, and it sidesteps the ordering
        // problem that made the precomputed map wrong.
        std::string ArtOwnerOf(CCINIClass* pINI, const std::string& art);
        // Defined further down, used by FurnishClone above it.
        std::string ResolveArtName(CCINIClass* pINI, const std::string& id);


        std::unordered_set<std::string> g_NearWatch;
        std::unordered_map<std::string, std::vector<TechnoClass*>> g_NearIndex;
        int g_NearIndexFrame = -1;
    }

    namespace Conditional
    {
        const std::vector<ConditionalTrait>* Find(const char* typeID)
        {
            if (!typeID || g_Conditional.empty())
                return nullptr;
            const auto it = g_Conditional.find(typeID);
            return (it == g_Conditional.end()) ? nullptr : &it->second;
        }
        bool Any() { return !g_Conditional.empty(); }
        void Register(const std::string& targetID, const ConditionalTrait& ct)
        {
            g_Conditional[targetID].push_back(ct);
            for (const auto& id : ct.NearTypes)
                g_NearWatch.insert(id);
        }
        void Clear() { g_Conditional.clear(); g_NearWatch.clear(); g_NearIndex.clear(); }

        bool AnyNear() { return !g_NearWatch.empty(); }

        // The index is a snapshot of every watched object's position, rebuilt on
        // the same cadence the conditional check itself runs on. Without it each
        // unit would walk the whole TechnoClass::Array, which is units x technos
        // of work; with it the walk happens once and each unit only scans the
        // handful of objects it actually cares about.
        //
        // SYNC (encyclopedia/Logic-Frame-Update.md): this feeds gameplay, so the
        // rebuild iterates TechnoClass::Array in INDEX order — never a hash map
        // — and distances are integer leptons. Pointer-ordered iteration here is
        // the classic desync that only shows up after minutes of play.
        static void RebuildNearIndex()
        {
            const int now = Unsorted::CurrentFrame;
            if (now == g_NearIndexFrame)
                return;
            g_NearIndexFrame = now;

            for (auto& kv : g_NearIndex)
                kv.second.clear();

            for (int i = 0; i < TechnoClass::Array.Count; ++i)
            {
                TechnoClass* const pOther = TechnoClass::Array.GetItem(i);
                if (!pOther || !pOther->IsAlive || pOther->InLimbo)
                    continue;

                TechnoTypeClass* const pType = pOther->GetTechnoType();
                if (!pType || !g_NearWatch.count(pType->ID))
                    continue;

                g_NearIndex[pType->ID].push_back(pOther);
            }
        }

        bool NearMeets(::TechnoClass* pThis, const ConditionalTrait& ct)
        {
            if (ct.NearTypes.empty())
                return true;        // no proximity gate on this trait
            if (!pThis)
                return false;

            // The suspect worth counting: this runs for every gated unit, on
            // every pass, forever - unlike a conversion, which is bounded by
            // the dwell.
            Profile::CountQuery();

            RebuildNearIndex();

            HouseClass* const pOwner = pThis->Owner;
            const int reach = ct.NearRange * Unsorted::LeptonsPerCell;

            // Counted, not first-match: NearCount= asks for N in range, and
            // NearNot= inverts the whole verdict ("while nothing is near").
            int found = 0;
            for (const auto& id : ct.NearTypes)
            {
                const auto it = g_NearIndex.find(id);
                if (it == g_NearIndex.end())
                    continue;

                for (TechnoClass* const pOther : it->second)
                {
                    if (pOther == pThis)
                        continue;   // a unit must not satisfy its own gate

                    HouseClass* const pTheirs = pOther->Owner;
                    switch (ct.NearOwner)
                    {
                    case ConditionalTrait::Whose::Owner:
                        if (pTheirs != pOwner) continue;
                        break;
                    case ConditionalTrait::Whose::Ally:
                        if (!pOwner || !pOwner->IsAlliedWith(pTheirs)) continue;
                        break;
                    case ConditionalTrait::Whose::Enemy:
                        if (!pOwner || pOwner->IsAlliedWith(pTheirs)) continue;
                        break;
                    case ConditionalTrait::Whose::Any:
                        break;
                    }

                    if (pThis->DistanceFrom(pOther) <= reach)
                    {
                        if (++found >= ct.NearCountMin)
                            return !ct.NearInvert;
                    }
                }
            }
            return ct.NearInvert;
        }
    }

    namespace SpyTraits
    {
        const std::vector<const TraitDef*>* Find(const char* buildingTypeID)
        {
            if (!buildingTypeID || g_SpyTraits.empty())
                return nullptr;
            const auto it = g_SpyTraits.find(buildingTypeID);
            return (it == g_SpyTraits.end()) ? nullptr : &it->second;
        }

        bool Any() { return !g_SpyTraits.empty(); }
    }

    namespace InstanceRandom
    {
        unsigned Salt() { return g_Salt; }
        int GateHysteresis() { return g_GateHysteresis; }
        int GateDwell() { return g_GateDwell; }

        const InstancePool* Find(const char* typeID)
        {
            if (!typeID || g_InstancePools.empty())
                return nullptr;
            const auto it = g_InstancePools.find(typeID);
            return (it == g_InstancePools.end()) ? nullptr : &it->second;
        }

        bool Any()
        {
            return !g_InstancePools.empty();
        }
    }

    namespace
    {
        constexpr const char* SectTraitTypes = "TraitTypes";
        constexpr const char* SectConfig = "TraitExt";
        constexpr const char* KeyApplied = "$Applied";

        // Sections whose listed entries are candidate trait targets.
        const char* const TargetLists[] = {
            "VehicleTypes", "InfantryTypes", "BuildingTypes", "AircraftTypes"
        };

        std::string Trim(const std::string& s)
        {
            size_t b = 0, e = s.size();
            while (b < e && static_cast<unsigned char>(s[b]) <= ' ') ++b;
            while (e > b && static_cast<unsigned char>(s[e - 1]) <= ' ') --e;
            return s.substr(b, e - b);
        }

        std::string ReadKey(CCINIClass* pINI, const char* section, const char* key,
            const char* def = "")
        {
            char buffer[0x400];
            // Routes through Phobos's lazy $Inherits fallback (0x528BAC), so a
            // target's inherited value is visible here as its base.
            pINI->ReadString(section, key, def, buffer, sizeof(buffer));
            return Trim(std::string(buffer));
        }

        // Primary= and WeaponN= are MUTUALLY EXCLUSIVE SELECTORS, not two names
        // for one slot. A type answers from its WeaponN list when that list is
        // engaged (WeaponCount>0, Gunner=yes, or TurretCount>1) and from
        // Primary/Secondary otherwise - never both. So writing both does not
        // make them "agree": it leaves the type contradictory and lets the
        // selector decide, which is why the same trait worked on one unit and
        // not another:
        //   MTNK  Primary only          -> Weapon1 inert  (worked only because
        //                                   the mirror also wrote Primary)
        //   FV    Gunner/WeaponCount=17 -> Weapon1 correct
        //   ROBO  Primary only          -> Weapon1 inert, gun unchanged
        //   LCRF  no weapon keys at all -> Weapon1 inert
        // The fix is to write ONE form: whichever the target natively uses.
        bool IsYes(const std::string& v)
        {
            return !v.empty() && (v[0] == 'y' || v[0] == 'Y' || v[0] == 't'
                || v[0] == 'T' || v[0] == '1');
        }

        // Which SELECTOR does this type answer through - its WeaponN list, or
        // Primary/Secondary?
        //
        // WeaponCount is deliberately NOT part of this test. It only BOUNDS the
        // list; it does not engage it. That used to be the first clause here and
        // it was wrong, which is how a trait written Weapon1= could be written
        // onto a clone untranslated and then never read:
        //
        //   SREF$C0  WeaponCount=1 TurretCount=0 Weapon1=105mm -> ALL 18 slots null
        //   base SREF WeaponCount=1 TurretCount=4 Weapon1=Comet -> Weapon[0]=Comet
        //   MGTK$C2  WeaponCount=0 TurretCount=0 Primary=Comet  -> Weapon[0]=Comet
        //   BFRT$C1  WeaponCount=0 TurretCount=0 Primary=105mm  -> Weapon[0]=105mm
        //
        // The first two isolate it: same WeaponCount, same key, and only the
        // turret count differs. The last two kill the converse claim that
        // WeaponCount=0 suppresses Primary= - it does not.
        bool UsesWeaponList(CCINIClass* pINI, const std::string& section)
        {
            if (std::atoi(ReadKey(pINI, section.c_str(), "TurretCount").c_str()) > 1)
                return true;
            // Gattling types sit on TurretCount=1 and declare six slots, so
            // IsGattling is their only way in (vanilla [YTNK]).
            if (IsYes(ReadKey(pINI, section.c_str(), "IsGattling")))
                return true;
            return IsYes(ReadKey(pINI, section.c_str(), "Gunner"));
        }

        // The elite spelling of a weapon key, or "" when there is none.
        //
        // Elite weapons are a PARALLEL array, not a fallback:
        // TechnoTypeClass::GetWeapon reads EliteWeapon[] whenever
        // Veterancy.IsElite(), so a trait that writes only Primary= is
        // invisible to any unit that is already elite - and an Academy makes
        // units elite the moment they are built. Worse, the clone inherits the
        // BASE type's elite keys, so the base's own elite gun actively beats the
        // trait: MGTK$C2 parsed Weapon[0]=Comet (the trait) alongside
        // EliteWeapon[1]=MirageGunE (the base), and an elite Mirage Tank fired
        // the base's gun while wearing the variant.
        // base weapon name -> its elite counterpart, as the RULESET declares
        // the pairing.
        //
        // There is no [105mm] EliteVersion= key. The relationship exists only
        // because types declare both halves in the SAME SLOT - [MTNK] carries
        // Primary=105mm and ElitePrimary=105mmE - so it has to be collected
        // from the types themselves. Built by enumerating each section's
        // literal keys: probing every candidate key on every type would be
        // tens of thousands of misses, and $Inherits would answer some of them
        // from a parent, which is not a declaration this type made.
        //
        // A base weapon two types disagree about is DROPPED rather than
        // guessed. Measured on Rex's ruleset: 109 pairings, 3 of them
        // ambiguous - Comet is claimed by both 120mmE and SuperComet, so a
        // trait asking for Comet keeps Comet when promoted. Silently picking
        // one would make the elite gun depend on INI order.
        const std::unordered_map<std::string, std::string>& ElitePairs(CCINIClass* pINI)
        {
            static std::unordered_map<std::string, std::string> s_pairs;
            static bool s_built = false;
            if (s_built)
                return s_pairs;
            s_built = true;

            std::unordered_set<std::string> ambiguous;
            for (const std::string& t : g_RealTypes)
            {
                const int n = pINI->GetKeyCount(t.c_str());
                for (int i = 0; i < n; ++i)
                {
                    const char* const k = pINI->GetKeyName(t.c_str(), i);
                    if (!k || _strnicmp(k, "Elite", 5))
                        continue;

                    std::string base;
                    if (!_stricmp(k, "ElitePrimary"))
                        base = "Primary";
                    else if (!_stricmp(k, "EliteSecondary"))
                        base = "Secondary";
                    else if (!_strnicmp(k, "EliteWeapon", 11))
                    {
                        const char* d = k + 11;
                        if (!*d)
                            continue;
                        bool digits = true;
                        for (const char* q = d; *q; ++q)
                            if (*q < '0' || *q > '9') { digits = false; break; }
                        if (!digits)
                            continue;
                        base = k + 5;       // "EliteWeapon3" -> "Weapon3"
                    }
                    else
                        continue;

                    const std::string b = ReadKey(pINI, t.c_str(), base.c_str());
                    const std::string e = ReadKey(pINI, t.c_str(), k);
                    if (b.empty() || e.empty() || !_stricmp(b.c_str(), e.c_str()))
                        continue;
                    if (ambiguous.count(b))
                        continue;

                    const auto it = s_pairs.find(b);
                    if (it == s_pairs.end())
                        s_pairs.emplace(b, e);
                    else if (_stricmp(it->second.c_str(), e.c_str()))
                    {
                        Debug::Log("[TraitExt] weapon '%s' has no single elite version - "
                            "'%s' and '%s' are both claimed, so a trait asking for '%s' "
                            "will keep it when the unit is promoted\n",
                            b.c_str(), it->second.c_str(), e.c_str(), b.c_str());
                        s_pairs.erase(it);
                        ambiguous.insert(b);
                    }
                }
            }
            Debug::Log("[TraitExt] %d weapon(s) have an unambiguous elite version\n",
                static_cast<int>(s_pairs.size()));
            return s_pairs;
        }

        std::string EliteFormOf(const char* k)
        {
            if (!_strnicmp(k, "Elite", 5))
                return "";
            if (!_stricmp(k, "Primary"))   return "ElitePrimary";
            if (!_stricmp(k, "Secondary")) return "EliteSecondary";
            if (!_strnicmp(k, "Weapon", 6))
            {
                const char* d = k + 6;
                if (!*d)
                    return "";
                for (const char* q = d; *q; ++q)
                    if (*q < '0' || *q > '9')
                        return "";
                return std::string("Elite") + k;
            }
            return "";
        }

        // Map a weapon key the author wrote onto the form this target reads.
        // Returns an empty string to mean "write it unchanged".
        std::string WeaponKeyFor(CCINIClass* pINI, const std::string& section,
            const char* key)
        {
            const bool list = UsesWeaponList(pINI, section);

            if (!_stricmp(key, "Primary"))   return list ? "Weapon1" : "";
            if (!_stricmp(key, "Secondary")) return list ? "Weapon2" : "";
            if (!_stricmp(key, "Weapon1"))   return list ? "" : "Primary";
            if (!_stricmp(key, "Weapon2"))   return list ? "" : "Secondary";
            return "";
        }

        std::vector<std::string> SplitCSV(const std::string& s)
        {
            std::vector<std::string> out;
            size_t start = 0;
            while (start <= s.size())
            {
                const size_t comma = s.find(',', start);
                const size_t end = (comma == std::string::npos) ? s.size() : comma;
                std::string item = Trim(s.substr(start, end - start));
                if (!item.empty())
                    out.push_back(item);
                if (comma == std::string::npos)
                    break;
                start = comma + 1;
            }
            return out;
        }

        bool ParseNumber(const std::string& s, double& out)
        {
            if (s.empty())
                return false;
            char* end = nullptr;
            const double v = std::strtod(s.c_str(), &end);
            if (!end || end == s.c_str())
                return false;
            while (*end && static_cast<unsigned char>(*end) <= ' ')
                ++end;
            if (*end)
                return false;
            out = v;
            return true;
        }

        std::string FormatNumber(double v)
        {
            char buffer[64];
            if (std::fabs(v - std::floor(v + 0.5)) < 1e-9 && std::fabs(v) < 1e15)
            {
                std::snprintf(buffer, sizeof(buffer), "%lld",
                    static_cast<long long>(std::floor(v + 0.5)));
                return std::string(buffer);
            }
            std::snprintf(buffer, sizeof(buffer), "%.6f", v);
            std::string s(buffer);
            while (!s.empty() && s.back() == '0')
                s.pop_back();
            if (!s.empty() && s.back() == '.')
                s.pop_back();
            return s;
        }

        MergeMode ParseMode(const std::string& s, MergeMode fallback)
        {
            std::string v;
            v.reserve(s.size());
            for (char c : s)
                v.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));

            if (v == "override" || v == "replace") return MergeMode::Override;
            if (v == "keep" || v == "first")       return MergeMode::Keep;
            if (v == "add" || v == "addition")     return MergeMode::Add;
            if (v == "multiply" || v == "mult")    return MergeMode::Multiply;
            if (v == "min")                        return MergeMode::Min;
            if (v == "max")                        return MergeMode::Max;
            if (v == "average" || v == "mean")     return MergeMode::Average;
            if (v == "append" || v == "listadd")   return MergeMode::Append;
            if (v == "remove" || v == "listremove")return MergeMode::Remove;
            return fallback;
        }

        const char* ModeName(MergeMode m)
        {
            switch (m)
            {
            case MergeMode::Keep:     return "Keep";
            case MergeMode::Add:      return "Add";
            case MergeMode::Multiply: return "Multiply";
            case MergeMode::Min:      return "Min";
            case MergeMode::Max:      return "Max";
            case MergeMode::Average:  return "Average";
            case MergeMode::Append:   return "Append";
            case MergeMode::Remove:   return "Remove";
            default:                  return "Override";
            }
        }

        // A value may carry a per-key sigil that overrides the Trait's Merge=.
        // "+300" => Add, "*0.75" => Multiply. A bare "-5" stays a plain negative
        // number (Override/whatever the trait mode is), because "-" is ambiguous
        // with negative literals.
        MergeMode ModeForValue(const std::string& raw, MergeMode traitMode, std::string& valueOut)
        {
            if (!raw.empty() && (raw[0] == '+' || raw[0] == '*'))
            {
                const std::string rest = Trim(raw.substr(1));
                double probe = 0.0;
                if (ParseNumber(rest, probe))
                {
                    valueOut = rest;
                    return (raw[0] == '+') ? MergeMode::Add : MergeMode::Multiply;
                }
            }
            valueOut = raw;
            return traitMode;
        }

        std::uint32_t HashString(const std::string& s)
        {
            std::uint32_t h = 2166136261u;
            for (char c : s)
            {
                h ^= static_cast<unsigned char>(std::tolower(static_cast<unsigned char>(c)));
                h *= 16777619u;
            }
            return h;
        }

        // splitmix32 finalizer — decorrelates nearby seeds. Matters because
        // per-match seeds (Scenario UniqueID) can be close together, and raw
        // xorshift32 on adjacent seeds produces visibly correlated first draws.
        // The CnCNet spawner rewrites spawn.ini per match with a Seed= that is
        // identical on every client — the one true per-match synced value that
        // already exists at rules-load time. (ScenarioClass::Random is NOT yet
        // seeded this early: its state was byte-identical across matches.)
        std::uint32_t ReadSpawnSeed()
        {
            FILE* fp = std::fopen("spawn.ini", "r");
            if (!fp)
                return 0;

            std::uint32_t seed = 0;
            char line[256];
            while (std::fgets(line, sizeof(line), fp))
            {
                const char* p = line;
                while (*p && static_cast<unsigned char>(*p) <= ' ')
                    ++p;
                if (std::strncmp(p, "Seed", 4) != 0)
                    continue;
                p += 4;
                while (*p && static_cast<unsigned char>(*p) <= ' ')
                    ++p;
                if (*p != '=')
                    continue;
                seed = static_cast<std::uint32_t>(std::strtoul(p + 1, nullptr, 10));
                break;
            }
            std::fclose(fp);
            return seed;
        }

        std::uint32_t MixSeed(std::uint32_t x)
        {
            x += 0x9E3779B9u;
            x ^= x >> 16; x *= 0x21F0AAADu;
            x ^= x >> 15; x *= 0x735A2D97u;
            x ^= x >> 15;
            return x;
        }

        std::uint32_t NextRand(std::uint32_t& state)
        {
            // xorshift32 — deterministic and identical on every client.
            state ^= state << 13;
            state ^= state >> 17;
            state ^= state << 5;
            return state;
        }

        struct Contribution
        {
            MergeMode Mode;
            std::string Value;
            const TraitDef* Source;
        };

        // Fold an ordered contributor list for one key onto a base value.
        std::string FoldKey(const std::string& base, const std::vector<Contribution>& contribs,
            const char* target, const char* key)
        {
            std::string cur = base;

            // Average reduces over the whole set, not pairwise, so precompute it
            // and apply at the position of the first Average contributor.
            double avgSum = 0.0;
            int avgCount = 0;
            for (const auto& c : contribs)
            {
                double v = 0.0;
                if (c.Mode == MergeMode::Average && ParseNumber(c.Value, v))
                {
                    avgSum += v;
                    ++avgCount;
                }
            }
            bool avgApplied = false;

            for (const auto& c : contribs)
            {
                if (c.Mode == MergeMode::Average)
                {
                    if (!avgApplied && avgCount > 0)
                    {
                        cur = FormatNumber(avgSum / avgCount);
                        avgApplied = true;
                    }
                    continue;
                }

                if (c.Mode == MergeMode::Override)
                {
                    cur = c.Value;
                    continue;
                }

                if (c.Mode == MergeMode::Keep)
                {
                    if (cur.empty())
                        cur = c.Value;
                    continue;
                }

                // List modes operate element-wise on CSV values, so a trait can
                // add a prerequisite without restating the whole list.
                if (c.Mode == MergeMode::Append || c.Mode == MergeMode::Remove)
                {
                    std::vector<std::string> items = SplitCSV(cur);
                    const std::vector<std::string> operand = SplitCSV(c.Value);

                    for (const auto& op : operand)
                    {
                        const auto it = std::find(items.begin(), items.end(), op);
                        if (c.Mode == MergeMode::Append)
                        {
                            if (it == items.end())
                                items.push_back(op);
                        }
                        else if (it != items.end())
                        {
                            items.erase(it);
                        }
                    }

                    std::string joined;
                    for (size_t i = 0; i < items.size(); ++i)
                    {
                        if (i)
                            joined += ',';
                        joined += items[i];
                    }
                    cur = joined;
                    continue;
                }

                // Numeric modes need both sides numeric; anything else Overrides,
                // which is what makes "Radar=yes" behave sanely under Merge=Add.
                double lhs = 0.0, rhs = 0.0;
                const bool lhsNum = ParseNumber(cur, lhs);
                const bool rhsNum = ParseNumber(c.Value, rhs);

                if (!rhsNum)
                {
                    cur = c.Value;
                    continue;
                }

                if (!lhsNum)
                {
                    if (!cur.empty())
                    {
                        Debug::Log("[TraitExt]   WARN %s.%s: base '%s' is not numeric; "
                            "trait '%s' (%s) overrides instead of folding\n",
                            target, key, cur.c_str(), c.Source->Name.c_str(), ModeName(c.Mode));
                    }
                    else
                    {
                        Debug::Log("[TraitExt]   WARN %s.%s: no INI base value; trait '%s' (%s) "
                            "applied as Override (engine defaults are not INI-visible)\n",
                            target, key, c.Source->Name.c_str(), ModeName(c.Mode));
                    }
                    cur = c.Value;
                    continue;
                }

                switch (c.Mode)
                {
                case MergeMode::Add:      lhs += rhs; break;
                case MergeMode::Multiply: lhs *= rhs; break;
                case MergeMode::Min:      lhs = (std::min)(lhs, rhs); break;
                case MergeMode::Max:      lhs = (std::max)(lhs, rhs); break;
                default: break;
                }
                cur = FormatNumber(lhs);
            }

            return cur;
        }

        // Flatten a trait's Composes= chain into `out`, depth-first, with the
        // trait's own contribution appended last so its keys win. Cycles are
        // reported and cut (Phobos's own $Inherits has no such guard).
        void ExpandTrait(const std::string& name,
            const std::unordered_map<std::string, TraitDef>& traits,
            std::vector<const TraitDef*>& out,
            std::vector<std::string>& stack,
            const char* target)
        {
            if (std::find(stack.begin(), stack.end(), name) != stack.end())
            {
                Debug::Log("[TraitExt] WARN %s: trait cycle detected at '%s', cutting\n",
                    target, name.c_str());
                return;
            }

            const auto it = traits.find(name);
            if (it == traits.end())
            {
                Debug::Log("[TraitExt] WARN %s: unknown trait '%s' (not in [TraitTypes])\n",
                    target, name.c_str());
                return;
            }

            stack.push_back(name);
            for (const auto& child : it->second.Composes)
                ExpandTrait(child, traits, out, stack, target);
            stack.pop_back();

            if (std::find(out.begin(), out.end(), &it->second) == out.end())
                out.push_back(&it->second);
        }

        void ReadListSection(CCINIClass* pINI, const char* section, std::vector<std::string>& out)
        {
            const int count = pINI->GetKeyCount(section);
            for (int i = 0; i < count; ++i)
            {
                const char* keyName = pINI->GetKeyName(section, i);
                if (!keyName)
                    continue;
                const std::string value = ReadKey(pINI, section, keyName);
                if (!value.empty())
                    out.push_back(value);
            }
        }
    }

    namespace
    {
        // Everything a synthesised clone type needs beyond $Inherits+Image.
        // Shared by the random-pool path and the prerequisite-gated path: it
        // used to live only in the former, which is why a gated Battle
        // Fortress FV changed its image but kept its old turret and weapon.
        // Make a clone section STAND ALONE rather than lean on $Inherits.
        //
        // This cost Rex a broken GI: a gated Speed= trait converted E1 onto a
        // clone whose section held four literal keys, and the log read
        // "hp 31/31 -> 1/0" because the clone's Strength was ZERO. $Inherits
        // is not load-time flattening - it is a Phobos fallback on the INI
        // READ path (INIClass::GetString's not-found branch, plus companion
        // typed readers), and those typed hooks are flow-replacing, so
        // anything else hooking the same readers takes the slot. String reads
        // inherited, which is why variant ART always worked; the typed int
        // read for Strength did not. The draw swap never noticed, because for
        // the width of one DrawIt call nothing asks for Strength. Conversion
        // made the unit permanently BE the hollow type.
        //
        // We write the INI before the engine parses it, so a literal copy is
        // immune to read-path hook ordering AND to Phobos being absent. Keep
        // $Inherits as well - it is harmless and covers any key added later.
            bool IsTurretFamilyKey(const char* k)
        {
            static const char* const kTurret[] = {
                "Turret", "TurretCount", "TurretOffset", "UseTurretShadow",
                "Turret.RangeBands", "Turret.RangeIndices",
                "TurretNotExportedOnGround", "TurretAnim", "TurretAnimIsVoxel",
                "TurretAnimX", "TurretAnimY", "TurretAnimZAdjust",
                "WeaponTurretIndex1", "WeaponTurretIndex2",
                "WeaponTurretIndex3", "WeaponTurretIndex4",
            };
            for (const char* t : kTurret)
                if (!_stricmp(k, t))
                    return true;

            // The per-weapon turret MAPPING (<Name>TurretIndex= /
            // <Name>TurretWeapon= over Antares' IFV name list) is deliberately
            // NOT skipped here, and that is a measured decision rather than an
            // oversight.
            //
            // Skipping it was tried and was strictly worse. The engine already
            // complained that [FV$C4] carried RepairTurretIndex=2 while
            // TurretCount=4 had been dropped for the borrowed art - four
            // "invalid turret index" warnings. Removing the mapping took that
            // to SEVENTEEN, one per weapon, with the index now reported as -1:
            // a Gunner type needs a turret index for every weapon it declares,
            // so an absent mapping is less valid than a stale one, not more.
            //
            // The real fix is a turret COUNT the mapping can index into, which
            // means deciding whether a clone wearing single-turret art should
            // keep the base's count - and that trades against the draw
            // incoherence dropping it was introduced to fix. Unresolved, and
            // left as the smaller of two known-wrong states until there is a
            // test for it. See Ext-Turrets.md.
            return false;
        }

    void CopyWholeSection(CCINIClass* pINI, const std::string& from,
            const std::string& to, bool borrowsArt)
        {
            const int n = pINI->GetKeyCount(from.c_str());
            int copied = 0, skipped = 0;
            for (int i = 0; i < n; ++i)
            {
                const char* const k = pINI->GetKeyName(from.c_str(), i);
                if (!k || !*k)
                    continue;
                if (*k == '$')          // $Inherits and friends
                    continue;

                // The clone is registered in the same [VehicleTypes] /
                // [InfantryTypes] list as a real type, so copying the build
                // keys across would put a duplicate in the sidebar. They are
                // also exactly the keys that cannot be per-unit anyway.
                if (VariantType::ClassifyKey(k) == VariantType::Reach::BuildScope)
                {
                    ++skipped;
                    continue;
                }

                // A clone wearing BORROWED art must not inherit the parent's
                // turret family. FurnishClone exists to make the turret agree
                // with the art the clone now wears, and this literal copy was
                // running first and pre-empting it: the Prism Tank's clone kept
                // TurretCount=4 while wearing a Grizzly voxel that has one
                // turret, so the draw had nothing coherent to do. That is a
                // regression this copy introduced - before it, the parent's
                // turret keys were simply never on the clone.
                if (borrowsArt && IsTurretFamilyKey(k))
                {
                    ++skipped;
                    continue;
                }

                const std::string v = ReadKey(pINI, from.c_str(), k);
                if (v.empty())
                    continue;
                pINI->WriteString(to.c_str(), k, v.c_str());
                ++copied;
            }

            // Belt and braces on the sidebar: not buildable, whatever the
            // parent said. Without this the clone was only kept out of the
            // sidebar BY THE BUG - TechLevel is an int, and int inheritance
            // was the half that did not work.
            pINI->WriteString(to.c_str(), "TechLevel", "-1");

            Debug::Log("[TraitExt]   %s: copied %d key(s) from '%s' literally "
                "(%d build key(s) skipped) so the clone is a COMPLETE type and "
                "does not depend on $Inherits being honoured\n",
                to.c_str(), copied, from.c_str(), skipped);
        }

        void FurnishClone(CCINIClass* pINI, const std::string& cloneID,
            const TraitDef& def, const std::string& artDonor,
            const std::string& target)
        {
            // Turret presence must agree with the borrowed art.
            // The clone inherits the TARGET's Turret= (e.g. the
            // Grizzly's "yes"), but the art it now wears may have
            // no turret voxel at all (TNKD is Turret=no, Mirage
            // has none), which is why bodies changed while
            // turrets vanished. Adopt the art donor's turret
            // settings unless the trait states them itself.
            // Turret rendering is driven by a FAMILY of tags, not
            // just Turret=. The Prism Tank, for example, is
            // TurretCount=4 with WeaponCount=1 and picks a turret
            // voxel by RANGE (Turret.RangeBands /
            // Turret.RangeIndices) — copying only Turret and
            // TurretCount left the selector unset, so the body
            // drew and the turret did not. Inherit the whole
            // family from the art donor so type and art agree.
            static const char* const kTurretKeys[] = {
                "Turret", "TurretCount", "TurretOffset", "UseTurretShadow",
                "Turret.RangeBands", "Turret.RangeIndices",
                "TurretNotExportedOnGround", "TurretAnim", "TurretAnimIsVoxel",
                "TurretAnimX", "TurretAnimY", "TurretAnimZAdjust",
                "WeaponTurretIndex1", "WeaponTurretIndex2",
                "WeaponTurretIndex3", "WeaponTurretIndex4",
            };

            // The turret family lives on the UNIT, but artDonor is an ART
            // section name - and art sections are in artmd.ini. [GTNK] (the
            // Grizzly's art) is not in the rules INI at all, so every lookup
            // below came back empty and the clone was stamped Turret=no: a
            // Grizzly hull with no turret. Map the art back to a unit that
            // wears it and read the family from there.
            std::string turretDonor = artDonor;
            if (!pINI->GetSection(turretDonor.c_str()))
            {
                const std::string ao = ArtOwnerOf(pINI, artDonor);
                if (!ao.empty())
                {
                    turretDonor = ao;
                    Debug::Log("[TraitExt]   %s: art '%s' is not a rules section; "
                        "reading turret tags from '%s', which wears it\n",
                        cloneID.c_str(), artDonor.c_str(), turretDonor.c_str());
                }
                else
                {
                    // Unknown art: leave the target's own turret alone rather
                    // than asserting it has none. Stripping it on a guess is
                    // what produced the turretless hull.
                    Debug::Log("[TraitExt]   WARN %s: art '%s' maps to no known unit, "
                        "so its turret settings are left untouched\n",
                        cloneID.c_str(), artDonor.c_str());
                    turretDonor.clear();
                }
            }

            // A turret the engine will never AIM is worse than no turret.
            //
            // Observed on the Battle Fortress, which is Turret=no in rules:
            // wearing the Grizzly's art it DREW the Grizzly's turret and then
            // never turned it toward what it was shooting. That is the draw
            // swap's boundary showing through - only the draw reads the clone,
            // while the aiming code runs against the REAL type, so an object
            // the engine believes has no turret never drives a turret facing
            // and the voxel renders at whatever angle it was left at.
            //
            // So the donor's turret is adopted only when the unit itself has
            // one. A hull without a turret is coherent; a turret frozen at
            // north is a bug the player can see. An author who wants it anyway
            // says Turret= or TurretFrom= on the trait, and that wins.
            bool traitStatesTurret = !def.TurretFrom.empty();
            for (const auto& te : def.Entries)
                if (!_stricmp(te.first.c_str(), "Turret"))
                    { traitStatesTurret = true; break; }

            bool suppressTurret = false;
            if (!turretDonor.empty()
                && !IsYes(ReadKey(pINI, target.c_str(), "Turret"))
                && IsYes(ReadKey(pINI, turretDonor.c_str(), "Turret")))
            {
                if (traitStatesTurret)
                    Debug::Log("[TraitExt]   WARN %s: '%s' has no turret of its own, so the "
                        "engine will not aim the one this trait asks for - it will draw and "
                        "stay put. Only a trait that CONVERTS gives the type a turret the "
                        "engine drives.\n", cloneID.c_str(), target.c_str());
                else
                {
                    suppressTurret = true;
                    pINI->WriteString(cloneID.c_str(), "Turret", "no");
                    Debug::Log("[TraitExt]   %s: '%s' has no turret, so the turret tags of "
                        "'%s' are NOT adopted - the engine would draw that turret and never "
                        "turn it. Add Turret=yes to the trait if you want it anyway.\n",
                        cloneID.c_str(), target.c_str(), turretDonor.c_str());
                }
            }

            int copied = 0;
            for (const char* ak : kTurretKeys)
            {
                if (turretDonor.empty() || suppressTurret)
                    break;      // unknown art, or a turret nothing would aim

                bool traitSpecifies = false;
                for (const auto& te : def.Entries)
                {
                    if (!_stricmp(te.first.c_str(), ak)) { traitSpecifies = true; break; }
                }
                if (traitSpecifies)
                    continue;   // author's own value wins

                const std::string donor = ReadKey(pINI, turretDonor.c_str(), ak);
                if (!donor.empty())
                {
                    pINI->WriteString(cloneID.c_str(), ak, donor.c_str());
                    ++copied;
                }
                else if (!_stricmp(ak, "Turret"))
                {
                    // Donor has no turret at all: say so
                    // explicitly rather than inheriting the
                    // target's "yes" and hunting a voxel that
                    // does not exist.
                    pINI->WriteString(cloneID.c_str(), ak, "no");
                }
            }
            if (!turretDonor.empty() && !suppressTurret)
                Debug::Log("[TraitExt]   %s: inherited %d turret tag(s) from '%s'\n",
                    cloneID.c_str(), copied, turretDonor.c_str());

            // Mixed turrets: resolve the turret donor's ART name
            // the same way the body image is resolved, then have
            // the clone load that turret art for itself.
            if (!def.TurretFrom.empty())
            {
                const std::string tart = ResolveArtName(pINI, def.TurretFrom);
                MixedTurret::Remember(cloneID, tart);
                Debug::Log("[TraitExt]   %s: turret art from '%s' (resolved '%s')\n",
                    cloneID.c_str(), def.TurretFrom.c_str(), tart.c_str());

                // See the static path: a turret donor implies a turret.
                bool traitSetsTurret = false;
                for (const auto& e : def.Entries)
                    if (!_stricmp(e.first.c_str(), "Turret"))
                        { traitSetsTurret = true; break; }
                if (!traitSetsTurret)
                    pINI->WriteString(cloneID.c_str(), "Turret", "yes");
            }

            // Any other TYPE-level key on the trait belongs on
            // the clone — that is what makes "change the body
            // but keep the turret" (or vice versa) expressible.
            // Read the finished section back. The GetWeapon dump showed a clone
            // whose weapon slots were ALL null while its TurretCount parsed
            // fine - so "we wrote the key" and "the engine used the key" have
            // to be told apart, and only a read-back separates them.
            struct SectionDump
            {
                CCINIClass* pINI; const std::string& id;
                ~SectionDump()
                {
                    const int n = pINI->GetKeyCount(id.c_str());
                    std::string all;
                    for (int i = 0; i < n; ++i)
                    {
                        const char* k = pINI->GetKeyName(id.c_str(), i);
                        if (!k) continue;
                        if (!all.empty()) all += ' ';
                        all += k; all += '='; all += ReadKey(pINI, id.c_str(), k);
                    }
                    Debug::Log("[TraitExt]   %s SECTION AS WRITTEN (%d keys): %s\n",
                        id.c_str(), n, all.c_str());
                }
            } s_dump{ pINI, cloneID };

            bool gaveWeaponN = false;

            // Does the trait touch weapons at all?
            bool traitHasWeapon = false;
            for (const auto& te : def.Entries)
                if (IsWeaponKey(te.first.c_str())) { traitHasWeapon = true; break; }

            // If so, copy the BASE's ENTIRE weapon declaration onto the clone
            // first, so the clone is self-contained and the trait's own keys
            // then overwrite individual slots.
            //
            // Why not just let $Inherits supply it: measured, it does not.
            // FV$0 was written with Weapon1=Comet and $Inherits=FV, and parsed
            // with WeaponCount=0 while its base had WeaponCount=17 - so every
            // slot came out null, because WeaponN is only read when
            // WeaponCount>0. MTNK$C0 lost its inherited Primary the same way.
            // This is the same reason the TURRET family is copied explicitly
            // rather than inherited: a partial weapon declaration is not a
            // smaller version of the base, it is a broken type.
            if (traitHasWeapon)
            {
                static const char* const kDecl[] = {
                    "WeaponCount", "Gunner", "IsGattling",
                    "Primary", "Secondary", "ElitePrimary", "EliteSecondary",
                };
                for (const char* k : kDecl)
                {
                    const std::string v = ReadKey(pINI, target.c_str(), k);
                    if (!v.empty())
                        pINI->WriteString(cloneID.c_str(), k, v.c_str());
                }
                int carried = 0;
                for (int i = 1; i <= 18; ++i)
                {
                    char key[24];
                    std::snprintf(key, sizeof(key), "Weapon%d", i);
                    std::string v = ReadKey(pINI, target.c_str(), key);
                    if (!v.empty()) { pINI->WriteString(cloneID.c_str(), key, v.c_str()); ++carried; }
                    std::snprintf(key, sizeof(key), "EliteWeapon%d", i);
                    v = ReadKey(pINI, target.c_str(), key);
                    if (!v.empty()) { pINI->WriteString(cloneID.c_str(), key, v.c_str()); ++carried; }
                }
                if (carried)
                    Debug::Log("[TraitExt]   %s: carried %d weapon slot(s) over from '%s' "
                        "so the variant's own slot replaces one rather than "
                        "emptying the list\n", cloneID.c_str(), carried, target.c_str());
            }

            // Does the author's own key list end up writing this key, AFTER
            // translation? Asking about the literal spelling is not enough: on
            // a Primary/Secondary clone both Weapon1= and EliteWeapon1= are
            // rewritten, so only the translated form says whether the author
            // claimed the elite slot or left it to be mirrored.
            const auto traitWritesKey = [&](const char* key)
            {
                for (const auto& e : def.Entries)
                {
                    const char* const ek = e.first.c_str();
                    if (!IsWeaponKey(ek))
                        continue;
                    const std::string m = WeaponKeyFor(pINI, cloneID, ek);
                    if (!_stricmp((m.empty() ? ek : m.c_str()), key))
                        return true;
                }
                return false;
            };

            for (const auto& te : def.Entries)
            {
                const char* k = te.first.c_str();
                if (!_strnicmp(k, "Weapon", 6) && k[6] >= '1' && k[6] <= '9')
                    gaveWeaponN = true;
                if (!_stricmp(k, "Image")
                    || !_stricmp(k, "Health") || !_stricmp(k, "Strength")
                    || !_stricmp(k, "Veterancy") || !_stricmp(k, "Ammo"))
                    continue;   // instance-level, applied per unit

                // TraitExt's own key, not a game key — don't
                // write it into the clone section.
                if (!_stricmp(k, "ForceBodyFacing"))
                {
                    const bool on = !te.second.empty()
                        && (te.second[0] == 'y' || te.second[0] == 'Y'
                            || te.second[0] == 't' || te.second[0] == 'T'
                            || te.second[0] == '1');
                    VariantArt::SetForceBodyFacing(cloneID, on);
                    if (on)
                        Debug::Log("[TraitExt]   %s: must aim with its hull "
                            "(ForceBodyFacing)\n", cloneID.c_str());
                    continue;
                }

                // The clone is swapped in ONLY for the draw, so
                // only keys the renderer reads can have any
                // effect. Cost/Armor/Strength/Prerequisite and
                // friends belong to the real buildable type —
                // writing them here would look like it works and
                // silently do nothing (Rex hit exactly this with
                // Cost). Name the limit instead.
                static const char* const kDrawKeys[] = {
                    "Turret", "TurretCount", "TurretOffset", "UseTurretShadow",
                    "Turret.RangeBands", "Turret.RangeIndices",
                    "TurretNotExportedOnGround", "TurretAnim", "TurretAnimIsVoxel",
                    "TurretAnimX", "TurretAnimY", "TurretAnimZAdjust",
                    "WeaponTurretIndex1", "WeaponTurretIndex2",
                    "WeaponTurretIndex3", "WeaponTurretIndex4",
                    "Voxel", "Remapable", "AlphaImage", "Palette",
                };

                bool drawRelevant = false;
                for (const char* dk : kDrawKeys)
                {
                    if (!_stricmp(k, dk)) { drawRelevant = true; break; }
                }

                // Weapons ARE answerable per unit, because the
                // engine asks the instance (TechnoClass::
                // GetWeapon) rather than the type. Let them onto
                // the clone and flag it.
                if (!drawRelevant && IsWeaponKey(k))
                {
                    VariantWeapon::MarkClone(cloneID);

                    // Write the key in the form THIS clone is read through, not
                    // the form the author happened to pick. A clone that borrows
                    // art loses the turret family, and with it the TurretCount>1
                    // that engaged its base's WeaponN list - so a trait written
                    // Weapon1= has to land as Primary= here or nothing reads it.
                    // Both spellings mean the same thing to an author; translate
                    // rather than make them learn which one this clone needs.
                    const std::string mapped = WeaponKeyFor(pINI, cloneID, k);
                    const std::string write = mapped.empty() ? std::string(k) : mapped;
                    if (!mapped.empty())
                        Debug::Log("[TraitExt]   %s: '%s' written as '%s', because this "
                            "type is read through %s\n", cloneID.c_str(), k, write.c_str(),
                            UsesWeaponList(pINI, cloneID) ? "its WeaponN list"
                                                          : "Primary/Secondary");

                    pINI->WriteString(cloneID.c_str(), write.c_str(), te.second.c_str());

                    // The same gun into the elite slot, so promotion does not
                    // silently hand the unit back its original weapon. Skipped
                    // when the author spelled the elite form out themselves -
                    // tested on the TRANSLATED key, so Weapon1=/EliteWeapon1=
                    // cannot race each other through Primary=/ElitePrimary=.
                    const std::string elite = EliteFormOf(write.c_str());
                    if (!elite.empty() && !traitWritesKey(elite.c_str()))
                    {
                        // Prefer the ELITE VERSION of the gun the author asked
                        // for, where the ruleset names one. Borrowing the
                        // Grizzly's 105mm and then firing plain 105mm while
                        // elite is not what "this unit now fires the Grizzly's
                        // gun" means to an author - the Grizzly itself fires
                        // 105mmE when promoted. Falls back to the same gun when
                        // the weapon has no elite version or an ambiguous one.
                        const auto& pairs = ElitePairs(pINI);
                        const auto it = pairs.find(te.second);
                        const std::string& val = (it != pairs.end()) ? it->second : te.second;

                        pINI->WriteString(cloneID.c_str(), elite.c_str(), val.c_str());
                        if (it != pairs.end())
                            Debug::Log("[TraitExt]   %s: '%s'='%s', so '%s'='%s' - the "
                                "ruleset names that as its elite version. Write %s= "
                                "yourself to pin it.\n", cloneID.c_str(), write.c_str(),
                                te.second.c_str(), elite.c_str(), val.c_str(), elite.c_str());
                        else
                            Debug::Log("[TraitExt]   %s: '%s' mirrored into '%s' - no "
                                "elite version of '%s' is declared, so a promoted unit "
                                "reads the same gun rather than the base type's\n",
                                cloneID.c_str(), write.c_str(), elite.c_str(),
                                te.second.c_str());
                    }

                    // Which SLOT did the author actually spell out? Only those
                    // are "this variant's own gun"; the rest the clone merely
                    // inherits, and a Gunner unit asking for an inherited slot
                    // is exactly the passenger case ForceWeapon= decides.
                    const char* const w = write.c_str();
                    int slot = -1;
                    if (!_stricmp(w, "Primary") || !_stricmp(w, "ElitePrimary"))
                        slot = 0;
                    else if (!_stricmp(w, "Secondary") || !_stricmp(w, "EliteSecondary"))
                        slot = 1;
                    else
                    {
                        const char* digits = nullptr;
                        if (!_strnicmp(w, "EliteWeapon", 11)) digits = w + 11;
                        else if (!_strnicmp(w, "Weapon", 6))  digits = w + 6;
                        if (digits && *digits >= '1' && *digits <= '9')
                            slot = std::atoi(digits) - 1;
                    }
                    VariantWeapon::DeclareSlot(cloneID, slot);
                    continue;
                }

                if (!drawRelevant)
                {
                    // Not draw-reachable and not a weapon — so the draw-time
                    // swap cannot deliver it. That used to be the end of the
                    // story and the key was refused. Now classify it: most of
                    // them are ordinary type fields, and leaving the Type
                    // pointer repointed answers them, so write the key onto the
                    // clone and promote the trait to conversion. The author
                    // writes a vanilla tag and never learns there are two
                    // mechanisms.
                    const auto reach = VariantType::ClassifyKey(k);

                    // Reported once at registration by WarnUnreachableKeys,
                    // which is reachable whether or not a clone exists. Just
                    // keep them off the clone here.
                    if (reach == VariantType::Reach::BuildScope
                        || reach == VariantType::Reach::ArtFile)
                        continue;

                    VariantType::MarkTypeKey(cloneID);
                    pINI->WriteString(cloneID.c_str(), k, te.second.c_str());

                    // ...unless the author pinned this trait to the cheap path,
                    // in which case saying "this trait converts" is a lie. Rex's
                    // T_DrawOnly test caught exactly that: GateMode=Draw with
                    // Speed=2 logged "needs the full type, so this trait
                    // converts" and then silently did nothing.
                    if (VariantType::ModeOf(cloneID.c_str()) == VariantType::Mode::Draw)
                        Debug::Log("[TraitExt]   WARN %s: '%s' needs the full type, "
                            "but GateMode=Draw pins this trait to the draw swap - so "
                            "'%s' will NOT apply. Remove GateMode, or set it to "
                            "Convert.\n", cloneID.c_str(), k, k);
                    else
                        Debug::Log("[TraitExt]   %s: '%s' needs the full type, so this "
                            "trait converts rather than only redrawing\n",
                            cloneID.c_str(), k);
                    continue;
                }

                pINI->WriteString(cloneID.c_str(), k, te.second.c_str());
            }

            // A type whose turret/weapon-count machinery is engaged answers
            // from its WeaponN list and IGNORES Primary=. A clone that borrows
            // multi-turret art inherits TurretCount>1 and lands in exactly that
            // state, so a trait written the obvious way - Primary=Comet - left
            // EVERY weapon slot null. Verified: the section contained
            // Primary=Comet and the parsed type still had Weapon[0]=(null).
            //
            // Both forms mean the same thing to an author, so translate rather
            // than make them learn which one this particular variant needs.
            if (!def.ForceWeapon.empty())
                VariantWeapon::SetForce(cloneID,
                    def.ForceWeapon[0] == 'y' || def.ForceWeapon[0] == 'Y'
                    || def.ForceWeapon[0] == 't' || def.ForceWeapon[0] == 'T'
                    || def.ForceWeapon[0] == '1');

            // A clone that is NOT read through its WeaponN list must not carry
            // a WeaponCount either. Leaving the base's behind would make the
            // section a shape nothing has ever been measured in: SREF$C0 was
            // WeaponCount=1 with TurretCount gone and NO Primary at all, so it
            // proves WeaponCount=1 does not engage the list but says nothing
            // about whether it suppresses Primary=. Zeroing it makes this clone
            // structurally identical to BFRT$C1 and MGTK$C2, which are the two
            // shapes observed firing in game.
            if (!UsesWeaponList(pINI, cloneID))
            {
                const int had = std::atoi(ReadKey(pINI, cloneID.c_str(), "WeaponCount").c_str());
                if (had > 0)
                {
                    pINI->WriteString(cloneID.c_str(), "WeaponCount", "0");
                    Debug::Log("[TraitExt]   %s: WeaponCount %d -> 0, because this clone is "
                        "read through Primary/Secondary and a leftover count would leave "
                        "the section in a shape nothing has measured\n",
                        cloneID.c_str(), had);
                }
            }
            // WeaponN is only read when WeaponCount covers it, so a declared
            // slot with too small a count is silently dropped - which is exactly
            // how FV$0 ended up with every slot null. Only meaningful on a clone
            // whose list is actually engaged; on the others the keys were
            // translated to Primary/Secondary and the count is deliberately 0.
            if (gaveWeaponN && UsesWeaponList(pINI, cloneID))
            {
                int highest = 0;
                for (const auto& te : def.Entries)
                {
                    const char* k = te.first.c_str();
                    const char* digits = nullptr;
                    if (!_strnicmp(k, "EliteWeapon", 11)) digits = k + 11;
                    else if (!_strnicmp(k, "Weapon", 6))  digits = k + 6;
                    if (digits && *digits >= '1' && *digits <= '9')
                    {
                        const int nn = std::atoi(digits);
                        if (nn > highest) highest = nn;
                    }
                }
                const int have = std::atoi(ReadKey(pINI, cloneID.c_str(), "WeaponCount").c_str());
                if (highest > have)
                {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "%d", highest);
                    pINI->WriteString(cloneID.c_str(), "WeaponCount", buf);
                    Debug::Log("[TraitExt]   %s: WeaponCount %d -> %d so the declared "
                        "Weapon%d slot is actually read\n",
                        cloneID.c_str(), have, highest, highest);
                }
            }

            // Mismatched spellings used to be WARNed about here and left alone.
            // They are translated at the point of writing now, so warning about
            // them would describe a problem that no longer exists - and a
            // diagnostic that lies is worse than none. What CANNOT be
            // translated is a slot with no Primary/Secondary spelling: this
            // clone is read through two slots and Weapon3= upwards has nowhere
            // to go, so that one is still the author's to fix.
            if (!UsesWeaponList(pINI, cloneID))
            {
                for (const auto& te : def.Entries)
                {
                    const char* const k = te.first.c_str();
                    const char* digits = nullptr;
                    if (!_strnicmp(k, "EliteWeapon", 11)) digits = k + 11;
                    else if (!_strnicmp(k, "Weapon", 6))  digits = k + 6;
                    if (!digits || *digits < '1' || *digits > '9')
                        continue;
                    if (std::atoi(digits) <= 2)
                        continue;   // translated to Primary/Secondary
                    Debug::Log("[TraitExt]   WARN %s: '%s' cannot apply - this type is read "
                        "through Primary/Secondary only, which is 2 slots, and nothing asks "
                        "for slot %d. Use Primary=/Secondary=, or give the type a turret "
                        "count or Gunner=yes so its WeaponN list is read.\n",
                        cloneID.c_str(), k, std::atoi(digits));
                }
            }
        }
    }

    namespace
    {
        // ---- InheritFrom: copy a whole TechnoType into a trait --------------
        //
        // The point of the feature: name a real (or dummy) unit and take what it
        // defines, instead of hand-writing every key. Expanded at LOAD into the
        // trait's own Entries, so the existing fold, clone and gate machinery
        // all work unchanged - there is no new runtime path.
        //
        // A donor takes EVERYTHING it defines, including name, cost and
        // buildability. That is deliberate: the donor is data, so the way to not
        // inherit a key is to leave it out of the donor section. Filtering in
        // code would only duplicate a decision the INI already expresses. Where
        // a donor IS a real unit and some keys are unwanted, InheritExcept= (per
        // trait) and [TraitExt] InheritExcept= (global default) take key names
        // or family names.
        //
        // What genuinely cannot be left to the data:
        //
        //    TAGS COME IN FAMILIES. Half a family is worse than none: copying
        //    Turret= without Turret.RangeBands= drew a body with no turret, and
        //    inheriting Primary= onto a Gunner/WeaponCount unit did nothing at
        //    all because that unit answers from its Weapon1..N list. Both cost a
        //    debugging round in this project. So a family moves together, and
        //    where the donor lacks the family the target's copy is explicitly
        //    switched OFF rather than left to contradict the new values.

        struct KeyFamily { const char* Name; const char* const* Keys; int Count; };

        const char* const kFamArt[] = {
            "Image", "Voxel", "Remapable", "AlphaImage", "Palette",
            "Cameo", "AltCameo", "Anim", "FireUp", "WaterImage",
        };
        const char* const kFamTurret[] = {
            "Turret", "TurretCount", "TurretOffset", "UseTurretShadow",
            "Turret.RangeBands", "Turret.RangeIndices",
            "TurretNotExportedOnGround", "TurretAnim", "TurretAnimIsVoxel",
            "TurretAnimX", "TurretAnimY", "TurretAnimZAdjust",
            "WeaponTurretIndex1", "WeaponTurretIndex2",
            "WeaponTurretIndex3", "WeaponTurretIndex4",
        };
        const char* const kFamWeapons[] = {
            "Primary", "Secondary", "ElitePrimary", "EliteSecondary",
            "Gunner", "WeaponCount", "IsGattling", "OpportunityFire",
            "Weapon1", "Weapon2", "Weapon3", "Weapon4",
            "EliteWeapon1", "EliteWeapon2", "EliteWeapon3", "EliteWeapon4",
        };
        const char* const kFamArmor[] = {
            "Armor", "Strength", "SelfHealing", "ImmuneToRadiation",
            "ImmuneToPsionics", "ImmuneToVeins", "Explodes",
        };
        const char* const kFamMovement[] = {
            "Speed", "SpeedType", "MovementZone", "Locomotor", "ROT",
            "TurnRate", "Crusher", "Crushable", "OmniCrusher",
            "JumpJet", "Accelerates", "MovementRestrictedTo",
        };
        // Excluded by default - these say WHICH UNIT THIS IS, not what it can do.
        const char* const kFamIdentity[] = {
            "UIName", "Name", "AIBasePlanningSide", "DeploysInto",
            "UndeploysInto", "Category",
        };
        const char* const kFamEconomy[] = {
            "Cost", "Soylent", "Points", "TechLevel", "Prerequisite",
            "Owner", "ForbiddenHouses", "RequiredHouses", "BuildLimit",
            "AIBuildThis", "Nominal",
        };

        const KeyFamily kFamilies[] = {
            { "Art",      kFamArt,      static_cast<int>(std::size(kFamArt))      },
            { "Turret",   kFamTurret,   static_cast<int>(std::size(kFamTurret))   },
            { "Weapons",  kFamWeapons,  static_cast<int>(std::size(kFamWeapons))  },
            { "Armor",    kFamArmor,    static_cast<int>(std::size(kFamArmor))    },
            { "Movement", kFamMovement, static_cast<int>(std::size(kFamMovement)) },
            { "Identity", kFamIdentity, static_cast<int>(std::size(kFamIdentity)) },
            { "Economy",  kFamEconomy,  static_cast<int>(std::size(kFamEconomy))  },
        };

        const KeyFamily* FindFamily(const char* name)
        {
            for (const auto& f : kFamilies)
                if (!_stricmp(f.Name, name))
                    return &f;
            return nullptr;
        }

        bool FamilyHasKey(const KeyFamily& f, const char* key)
        {
            for (int i = 0; i < f.Count; ++i)
                if (!_stricmp(f.Keys[i], key))
                    return true;
            // The Weapons family owns the engine's whole 18-slot array; the
            // list above only spells out the low slots, so Exclude=Weapons
            // would have let Weapon5..18 through.
            if (!_stricmp(f.Name, "Weapons") && IsWeaponKey(key))
                return true;
            return false;
        }

        // Does this filter list (of key names AND/OR family names) name the key?
        bool ListNamesKey(const std::vector<std::string>& list, const char* key)
        {
            for (const auto& entry : list)
            {
                if (!_stricmp(entry.c_str(), key))
                    return true;
                if (const KeyFamily* const f = FindFamily(entry.c_str()))
                    if (FamilyHasKey(*f, key))
                        return true;
            }
            return false;
        }

        // Applied to every InheritFrom unless the trait says otherwise, from
        // [TraitExt] InheritExcept=. Empty by default: a donor type is data, so
        // the way to not inherit a key is to not put it in the donor.
        std::vector<std::string> g_InheritExceptDefault;
        // Names that actually reached a target this run. Anything declared and
        // never applied is almost always the real reason a test "did nothing".
        std::unordered_set<std::string> g_TraitsApplied;
        // Family coherence: switch OFF a family the donor does not use, so the
        // target's own setting cannot contradict the values just copied. On by
        // default because the failures it prevents are invisible (a body with
        // no turret; an inherited Primary= that is never read). Turn it off to
        // get a literal copy and nothing else.
        bool g_InheritCoherence = true;

        // Resolve the ART SECTION a type actually draws from: its own Image= if
        // it redirects, else its own ID. [SREF] does NOT contain "Image=SREF",
        // so "look like a Prism Tank" has to be synthesised rather than copied.
        // EXACTLY ONE HOP. Image= on a rules section names an ART section, and
        // art sections live in artmd.ini - they carry no Image= in rules. So
        // after one hop you are already in art-name space and must stop.
        //
        // Following further silently cross-wires any unit whose ART name
        // collides with another unit's RULES id, and YR is full of those:
        //   [APOC] Image=MTNK   (Apocalypse wears art "MTNK")
        //   [MTNK] Image=GTNK   (MTNK is ALSO the Grizzly's rules id)
        // so a multi-hop walk took APOC -> MTNK -> GTNK and handed the
        // Apocalypse the GRIZZLY's art. It also made the art->unit reverse
        // lookup claim GTNK belonged to APOC, which is why a clone wearing
        // Image=GTNK could find no turret donor.
        std::string ResolveArtName(CCINIClass* pINI, const std::string& id)
        {
            const std::string nx = ReadKey(pINI, id.c_str(), "Image");
            return (nx.empty() || nx == id) ? id : nx;
        }

        std::string ArtOwnerOf(CCINIClass* pINI, const std::string& art)
        {
            if (art.empty())
                return std::string();

            const auto hit = g_ArtOwner.find(art);
            if (hit != g_ArtOwner.end())
                return hit->second;

            for (const auto& id : g_RealTypes)
            {
                if (!_stricmp(id.c_str(), art.c_str())
                    || !_stricmp(ResolveArtName(pINI, id).c_str(), art.c_str()))
                {
                    g_ArtOwner.emplace(art, id);
                    return id;
                }
            }
            return std::string();
        }

        // A gate makes a trait RUNTIME-ONLY. This must agree with the
        // registration test, or the trait is both registered as a gate AND
        // folded in permanently - which is exactly what made a proximity
        // Grizzly a Prism Tank with no Pillbox anywhere near it.
        bool IsGated(const TraitDef& def)
        {
            return !def.Requirement.empty() || !def.NearTypes.empty()
                || !def.RequirePower.empty() || !def.RequireNot.empty()
                || !def.RequireHealthBelow.empty() || !def.RequireVeterancy.empty()
                || !def.RequireAmmoBelow.empty()
                || !def.RequirePassengers.empty() || !def.RequireMission.empty()
                || !def.RequireHealthAbove.empty() || !def.RequireVeterancyMax.empty()
                || !def.RequireCountry.empty() || !def.RequireCountryNot.empty();
        }

        void ExpandInheritFrom(CCINIClass* pINI,
            std::unordered_map<std::string, TraitDef>& traits)
        {
            for (auto& kv : traits)
            {
                TraitDef& def = kv.second;
                if (def.InheritFrom.empty())
                    continue;

                // The trait's own keys must win, so collect them first and skip
                // anything the author already stated.
                std::unordered_set<std::string> own;
                for (const auto& e : def.Entries)
                {
                    std::string k = e.first;
                    for (auto& c : k) c = static_cast<char>(std::tolower(c));
                    own.insert(k);
                }

                std::vector<std::pair<std::string, std::string>> copied;

                // GetKeyName enumerates only keys LITERALLY in the section, so a
                // donor that is itself built on $Inherits would hand over only
                // its own overrides - not "the whole section". Walk its parent
                // chain and enumerate those too, nearest-first so the donor's own
                // keys still win (the `own` set makes first-seen stick). This is
                // what makes layered dummy "packages" work as donors.
                std::vector<std::string> chain;
                for (const auto& d : def.InheritFrom)
                    chain.push_back(d);
                for (size_t ci = 0; ci < chain.size() && chain.size() < 32; ++ci)
                {
                    for (const auto& parent : SplitCSV(ReadKey(pINI, chain[ci].c_str(), "$Inherits")))
                    {
                        if (parent.empty())
                            continue;
                        bool seen = false;
                        for (const auto& c : chain)
                            if (!_stricmp(c.c_str(), parent.c_str())) { seen = true; break; }
                        if (!seen)
                            chain.push_back(parent);   // bounded: cycles cannot grow it
                    }
                }
                if (chain.size() > def.InheritFrom.size())
                    Debug::Log("[TraitExt] trait '%s': donor chain is %d section(s) deep "
                        "($Inherits followed)\n", def.Name.c_str(), (int)chain.size());

                for (const auto& donor : chain)
                {
                    if (!pINI->GetSection(donor.c_str()))
                    {
                        Debug::Log("[TraitExt] WARN trait '%s': InheritFrom names '%s', "
                            "which is not a section in the rules\n",
                            def.Name.c_str(), donor.c_str());
                        continue;
                    }

                    int took = 0, skipped = 0;
                    const int n = pINI->GetKeyCount(donor.c_str());
                    for (int i = 0; i < n; ++i)
                    {
                        const char* const key = pINI->GetKeyName(donor.c_str(), i);
                        if (!key || !*key || key[0] == '$')
                            continue;   // leave $Inherits to Phobos

                        std::string lower(key);
                        for (auto& c : lower) c = static_cast<char>(std::tolower(c));
                        if (own.count(lower))
                            continue;   // author stated it themselves

                        // InheritOnly, when present, is the whole allow-list.
                        if (!def.InheritOnly.empty())
                        {
                            if (!ListNamesKey(def.InheritOnly, key))
                                continue;
                        }
                        if (ListNamesKey(def.InheritExcept, key)
                            || ListNamesKey(g_InheritExceptDefault, key))
                        {
                            ++skipped;
                            continue;
                        }

                        copied.emplace_back(key, ReadKey(pINI, donor.c_str(), key));
                        own.insert(lower);
                        ++took;
                    }

                    // ART: the donor's look is its section name, not a key, so it
                    // is never picked up by the loop above. Synthesise it unless
                    // Art was filtered out or the author set Image themselves.
                    // A dummy package has NO ART. Synthesising Image= from its
                    // section name pointed the target at "PkgBase.vxl", which
                    // does not exist, and the unit rendered as nothing at all.
                    // Only a real TechnoType can donate a look.
                    const bool donorIsRealType = g_RealTypes.count(donor) != 0;
                    const bool wantArt = donorIsRealType && (def.InheritOnly.empty()
                        ? !ListNamesKey(def.InheritExcept, "Image")
                            && !ListNamesKey(g_InheritExceptDefault, "Image")
                        : ListNamesKey(def.InheritOnly, "Image"));
                    if (!donorIsRealType)
                        Debug::Log("[TraitExt]   %s: '%s' is not a registered type, so it "
                            "is treated as a partial PACKAGE - its keys are copied but it "
                            "donates no look and no \"absent means off\" defaults\n",
                            def.Name.c_str(), donor.c_str());
                    if (wantArt && !own.count("image"))
                    {
                        const std::string art = ResolveArtName(pINI, donor);
                        copied.emplace_back("Image", art);
                        own.insert("image");
                        ++took;
                        Debug::Log("[TraitExt]   %s: look from '%s' (art '%s')\n",
                            def.Name.c_str(), donor.c_str(), art.c_str());
                    }

                    Debug::Log("[TraitExt] trait '%s': inherited %d key(s) from '%s' "
                        "(%d excluded)\n",
                        def.Name.c_str(), took, donor.c_str(), skipped);
                }

                if (copied.empty())
                    continue;

                // Per-trait override of the global switch.
                const bool coherence = def.InheritCoherence.empty()
                    ? g_InheritCoherence
                    : (def.InheritCoherence[0] != 'n' && def.InheritCoherence[0] != 'N');
                if (!coherence)
                {
                    Debug::Log("[TraitExt]   %s: family coherence OFF - copying "
                        "literally, nothing switched off on your behalf\n",
                        def.Name.c_str());
                    copied.insert(copied.end(), def.Entries.begin(), def.Entries.end());
                    def.Entries.swap(copied);
                    continue;
                }

                // ---- family coherence ------------------------------------
                // A donor that does not use a family must TURN THE TARGET'S OFF,
                // or the target keeps its own setting and silently contradicts
                // the values we just copied. Both of these cost a debugging
                // round before being understood.
                auto haveKey = [&](const char* k) -> bool
                {
                    for (const auto& c : copied)
                        if (!_stricmp(c.first.c_str(), k))
                            return true;
                    return false;
                };

                const std::string& firstDonor = def.InheritFrom.front();

                // "The donor does not use this family, so switch the target's
                // off" is sound for a COMPLETE unit and wrong for a fragment: a
                // package that simply does not mention Turret is not saying the
                // target has no turret. This stripped a Grizzly's turret because
                // a two-key package never mentioned one.
                const bool firstDonorIsRealType = g_RealTypes.count(firstDonor) != 0;
                if (!firstDonorIsRealType)
                {
                    copied.insert(copied.end(), def.Entries.begin(), def.Entries.end());
                    def.Entries.swap(copied);
                    continue;
                }

                // Weapons: a WeaponCount/Gunner target answers from Weapon1..N
                // and never reads Primary. Inheriting Primary= from a plain tank
                // onto an IFV therefore does nothing at all unless the list is
                // switched off too.
                if (haveKey("Primary") && !haveKey("WeaponCount")
                    && !own.count("weaponcount"))
                {
                    const std::string wc = ReadKey(pINI, firstDonor.c_str(), "WeaponCount");
                    if (wc.empty())
                    {
                        copied.emplace_back("WeaponCount", "0");
                        copied.emplace_back("Gunner", "no");
                        Debug::Log("[TraitExt]   %s: donor has no WeaponCount, so the "
                            "target's Weapon1..N list is switched off - otherwise the "
                            "inherited Primary= would never be read\n", def.Name.c_str());
                    }
                }

                // Turret tags DESCRIBE THE DONOR'S ART. TurretCount=4 plus a
                // range selector only means anything if you are also wearing
                // the art that has four turrets. Inheriting the Turret family
                // WITHOUT the Art family therefore produces a type whose
                // turret config cannot be satisfied by its own voxels - which
                // rendered the Mirage Tank as nothing at all, body included.
                // TurretFrom= is the key that actually expresses "keep my
                // body, wear their turret".
                {
                    bool tookTurretShape = false;
                    for (const auto& c : copied)
                    {
                        if (!_stricmp(c.first.c_str(), "TurretCount")
                            || !_stricmp(c.first.c_str(), "Turret.RangeBands")
                            || !_stricmp(c.first.c_str(), "Turret.RangeIndices"))
                        {
                            tookTurretShape = true;
                            break;
                        }
                    }
                    if (tookTurretShape && !haveKey("Image"))
                    {
                        Debug::Log("[TraitExt] WARN trait '%s': inherited the Turret "
                            "family from '%s' but NOT its art, so the target now claims "
                            "turrets its own voxels do not have - it may render as "
                            "nothing at all. Add Art to InheritOnly, or use "
                            "TurretFrom=%s to keep this body and wear that turret.\n",
                            def.Name.c_str(), firstDonor.c_str(), firstDonor.c_str());
                    }
                }

                // A donor with no turret must say so, or the target keeps
                // Turret=yes and hunts a voxel that does not exist.
                if (!haveKey("Turret") && !own.count("turret"))
                {
                    const std::string t = ReadKey(pINI, firstDonor.c_str(), "Turret");
                    if (t.empty())
                    {
                        copied.emplace_back("Turret", "no");
                        Debug::Log("[TraitExt]   %s: donor has no turret, saying so "
                            "explicitly\n", def.Name.c_str());
                    }
                }

                // Inherited keys go BEFORE the author's own, so the author wins.
                copied.insert(copied.end(), def.Entries.begin(), def.Entries.end());
                def.Entries.swap(copied);
            }
        }
    }

    namespace
    {
        // Every key TraitExt consumes itself. Single source of truth for both
        // "skip it when folding" and "did the author typo it".
        const char* const kReservedTraitKeys[] = {
            "Merge", "Traits", "AppliesTo", "RandomPoolFor", "RandomScope",
            "TurretFrom", "RerollInterval", "Requirement",
            "InheritFrom", "InheritOnly", "InheritExcept", "InheritCoherence",
            "ForceWeapon", "ForceBodyFacing", "BlockedFor",
            "NearTypes", "NearRange", "NearOwner", "NearCount", "NearNot",
            "RequirePower", "RequireNot", "RequireHealthBelow",
            "RequireVeterancy", "RequireVeterancyMax", "RequireHealthAbove",
            "AppliesToList", "RequireCountry", "RequireCountryNot",
            "RequireAmmoBelow", "GateMode", "Weight",
            "TraitBuildLimit", "TraitBuildLimitMode", "TraitBuildLimitForced",
            "Cameo", "AltCameo", "RequirePassengers", "RequireMission",
        };

        bool IsReservedTraitKey(const char* key)
        {
            for (const char* r : kReservedTraitKeys)
                if (!_stricmp(key, r))
                    return true;
            return false;
        }

        // Prefixes that only ever belong to TraitExt config. A key starting with
        // one of these that is NOT reserved is almost certainly a misspelling.
        bool LooksLikeConfigKey(const char* key)
        {
            // Real VANILLA keys that happen to start with one of our prefixes.
            // RequiredHouses appears 4x in stock rulesmd, so the bare prefix
            // test told an author their perfectly good key was a typo - the
            // worst failure mode for a linter, because it teaches you to stop
            // reading its output. Extend this list, do not loosen the check.
            static const char* const kRealGameKeys[] = {
                "RequiredHouses", "RequiredStructures", "RequiredAnim",
                "NearFireCoords", "NearAnim",
            };
            for (const char* r : kRealGameKeys)
                if (!_stricmp(key, r))
                    return false;

            static const char* const kPrefixes[] = {
                "Require", "Near", "Inherit", "RandomPool", "RandomScope",
                "Reroll", "Blocked", "AppliesTo",
            };
            for (const char* p : kPrefixes)
                if (!_strnicmp(key, p, static_cast<int>(std::strlen(p))))
                    return true;
            return false;
        }
    }

    void Engine::ProcessINI(CCINIClass* pINI)
    {
        if (!pINI)
            return;

        if (!pINI->GetSection(SectTraitTypes))
            return; // nothing to do for this INI

        // Read_File fires once per rules pass (rulesmd x3 via Init, game mode,
        // map). Folding Add/Multiply more than once would compound, so guard.
        if (!ReadKey(pINI, SectConfig, KeyApplied).empty())
            return;
        pINI->WriteString(SectConfig, KeyApplied, "1");

        // ---- 1. Trait registry -------------------------------------------
        std::vector<std::string> traitNames;
        ReadListSection(pINI, SectTraitTypes, traitNames);

        g_Traits.clear();
        g_InstancePools.clear();
        g_SpyTraits.clear();
        g_CameoRestore.clear();
        g_CameoApplied = false;
        // Kill switch: the draw-time Type swap is the riskiest thing here, so
        // it can be disabled from INI without a rebuild.
        VariantArt::SetEnabled(ReadKey(pINI, SectConfig, "VariantArt", "yes")[0] != 'n');
        MixedTurret::SetEnabled(ReadKey(pINI, SectConfig, "MixedTurrets", "yes")[0] != 'n');
        g_MixedTurrets.clear();
        g_InheritExceptDefault = SplitCSV(ReadKey(pINI, SectConfig, "InheritExcept"));
        if (ReadKey(pINI, SectConfig, "Disable", "no")[0] == 'y'
            || ReadKey(pINI, SectConfig, "Disable", "no")[0] == 'Y')
        {
            // One switch to take the whole DLL out of the picture without
            // rebuilding or un-registering it - the cheapest way to answer
            // "is TraitExt causing this?" in a stack of 25 DLLs.
            Debug::Log("[TraitExt] [TraitExt] Disable=yes - doing nothing this run\n");
            return;
        }

        {
            const std::string h = ReadKey(pINI, SectConfig, "GateHysteresis", "5");
            g_GateHysteresis = (std::max)(0, std::atoi(h.c_str()));
            const std::string d = ReadKey(pINI, SectConfig, "GateDwell", "30");
            g_GateDwell = (std::max)(0, std::atoi(d.c_str()));
        }
        g_Report = ReadKey(pINI, SectConfig, "Report", "no")[0] == 'y'
            || ReadKey(pINI, SectConfig, "Report", "no")[0] == 'Y';
        Profile::SetEnabled(ReadKey(pINI, SectConfig, "Profile", "no")[0] == 'y'
            || ReadKey(pINI, SectConfig, "Profile", "no")[0] == 'Y');
        VariantType::SetDwellFloor(
            std::atoi(ReadKey(pINI, SectConfig, "ConvertDwellFloor", "15").c_str()));
        g_ForceWeaponDefault =
            ReadKey(pINI, SectConfig, "ForceWeapon", "no")[0] == 'y'
            || ReadKey(pINI, SectConfig, "ForceWeapon", "no")[0] == 'Y';
        g_InheritCoherence =
            ReadKey(pINI, SectConfig, "InheritFamilyCoherence", "yes")[0] != 'n'
            && ReadKey(pINI, SectConfig, "InheritFamilyCoherence", "yes")[0] != 'N';
        g_WeaponClones.clear();
        VariantWeapon::SetEnabled(ReadKey(pINI, SectConfig, "VariantWeapons", "yes")[0] != 'n');
        Conditional::Clear();
        g_MixedTurretApplied = false;
        // Default ON: a random-art trait almost never wants the cameo to follow.
        g_CameoFixEnabled = ReadKey(pINI, SectConfig, "KeepOriginalCameo", "yes")[0] != 'n'
            && ReadKey(pINI, SectConfig, "KeepOriginalCameo", "yes")[0] != 'N';
        std::unordered_map<std::string, TraitDef>& traits = g_Traits;
        for (const auto& name : traitNames)
        {
            if (!pINI->GetSection(name.c_str()))
            {
                Debug::Log("[TraitExt] WARN trait '%s' listed in [TraitTypes] has no section\n",
                    name.c_str());
                continue;
            }

            TraitDef def;
            def.Name = name;
            def.Order = static_cast<int>(traits.size());
            def.Mode = ParseMode(ReadKey(pINI, name.c_str(), "Merge", "Override"),
                MergeMode::Override);

            def.Composes = SplitCSV(ReadKey(pINI, name.c_str(), "Traits"));
            def.AppliesTo = SplitCSV(ReadKey(pINI, name.c_str(), "AppliesTo"));
            def.AppliesToList = SplitCSV(ReadKey(pINI, name.c_str(), "AppliesToList"));
            def.RandomPoolFor = SplitCSV(ReadKey(pINI, name.c_str(), "RandomPoolFor"));
            def.RandomScope = ReadKey(pINI, name.c_str(), "RandomScope");
            def.TurretFrom = ReadKey(pINI, name.c_str(), "TurretFrom");
            def.RerollInterval = ReadKey(pINI, name.c_str(), "RerollInterval");
            def.Requirement = SplitCSV(ReadKey(pINI, name.c_str(), "Requirement"));
            def.InheritFrom = SplitCSV(ReadKey(pINI, name.c_str(), "InheritFrom"));
            def.InheritOnly = SplitCSV(ReadKey(pINI, name.c_str(), "InheritOnly"));
            def.InheritExcept = SplitCSV(ReadKey(pINI, name.c_str(), "InheritExcept"));
            def.InheritCoherence = ReadKey(pINI, name.c_str(), "InheritCoherence");
            def.ForceWeapon = ReadKey(pINI, name.c_str(), "ForceWeapon");
            def.NearTypes = SplitCSV(ReadKey(pINI, name.c_str(), "NearTypes"));
            def.NearOwner = ReadKey(pINI, name.c_str(), "NearOwner");
            def.RequirePower = ReadKey(pINI, name.c_str(), "RequirePower");
            def.RequireNot = SplitCSV(ReadKey(pINI, name.c_str(), "RequireNot"));
            def.RequireCountry = SplitCSV(ReadKey(pINI, name.c_str(), "RequireCountry"));
            def.RequireCountryNot = SplitCSV(ReadKey(pINI, name.c_str(), "RequireCountryNot"));
            def.RequireHealthBelow = ReadKey(pINI, name.c_str(), "RequireHealthBelow");
            def.RequireHealthAbove = ReadKey(pINI, name.c_str(), "RequireHealthAbove");
            def.RequireVeterancy = ReadKey(pINI, name.c_str(), "RequireVeterancy");
            def.RequireVeterancyMax = ReadKey(pINI, name.c_str(), "RequireVeterancyMax");
            def.NearCount = ReadKey(pINI, name.c_str(), "NearCount");
            def.NearNot = ReadKey(pINI, name.c_str(), "NearNot");
            def.RequireAmmoBelow = ReadKey(pINI, name.c_str(), "RequireAmmoBelow");
            def.GateMode = ReadKey(pINI, name.c_str(), "GateMode");
            def.BlockedFor = SplitCSV(ReadKey(pINI, name.c_str(), "BlockedFor"));
            def.Cameo = ReadKey(pINI, name.c_str(), "Cameo");
            def.AltCameo = ReadKey(pINI, name.c_str(), "AltCameo");
            def.RequirePassengers = ReadKey(pINI, name.c_str(), "RequirePassengers");
            def.RequireMission = SplitCSV(ReadKey(pINI, name.c_str(), "RequireMission"));
            {
                const std::string w = ReadKey(pINI, name.c_str(), "Weight");
                def.Weight = w.empty() ? 1 : std::atoi(w.c_str());
                if (def.Weight < 1)
                {
                    // Weight=0 would be "never", which is what commenting the
                    // trait out already says more clearly - and a zero in the
                    // ladder makes an unreachable rung rather than an error.
                    Debug::Log("[TraitExt] WARN trait '%s': Weight=%s is not >= 1; "
                        "using 1. To exclude it, remove it from the pool.\n",
                        name.c_str(), w.c_str());
                    def.Weight = 1;
                }
            }

            {
                const std::string bl = ReadKey(pINI, name.c_str(), "TraitBuildLimit");
                if (!bl.empty())
                {
                    const int n = std::atoi(bl.c_str());
                    if (n < 0)
                    {
                        // "N ever, deaths do not refund" is HISTORY, not live
                        // state: the units that spent the quota are gone, so
                        // nothing on the map can reconstruct the count and it
                        // would have to be written into the savegame - which
                        // this DLL does not touch at all yet. Refusing is
                        // honest; accepting it would silently reset the quota
                        // on every load and let a reload farm the trait.
                        Debug::Log("[TraitExt] WARN trait '%s': TraitBuildLimit=%d is not "
                            "supported. A negative limit means 'N ever', which cannot be "
                            "recomputed from the live map and needs savegame persistence "
                            "TraitExt does not have. Treating it as unlimited.\n",
                            name.c_str(), n);
                    }
                    else
                    {
                        def.HasLimit = true;
                        def.BuildLimit = n;
                        Debug::Log("[TraitExt] trait '%s': TraitBuildLimit=%d (%s)\n",
                            name.c_str(), n,
                            n == 0 ? "parked - stays in the pool, never drawn"
                                   : "per house, counted among living units");
                    }
                }

                const std::string lm = ReadKey(pINI, name.c_str(), "TraitBuildLimitMode");
                if (!lm.empty())
                {
                    if (!_stricmp(lm.c_str(), "Redistribute"))
                        def.LimitRedistribute = true;
                    else if (!_stricmp(lm.c_str(), "Forfeit"))
                        def.LimitRedistribute = false;
                    else
                        Debug::Log("[TraitExt] WARN trait '%s': TraitBuildLimitMode=%s is "
                            "neither Forfeit nor Redistribute; using Forfeit.\n",
                            name.c_str(), lm.c_str());

                    if (!def.HasLimit)
                        Debug::Log("[TraitExt] WARN trait '%s': TraitBuildLimitMode= is set "
                            "but TraitBuildLimit= is not, so there is no limit for it to "
                            "describe and it does nothing.\n", name.c_str());
                }

                const std::string lf = ReadKey(pINI, name.c_str(), "TraitBuildLimitForced");
                if (IsYes(lf))
                {
                    if (def.HasLimit && def.BuildLimit > 0)
                    {
                        def.LimitForced = true;
                        Debug::Log("[TraitExt] trait '%s': TraitBuildLimitForced=yes - its "
                            "limit also gates PRODUCTION of its targets, not just the "
                            "trait\n", name.c_str());
                    }
                    else
                    {
                        // A forced limit with nothing to enforce would refuse
                        // production on a sum of zero, i.e. permanently.
                        Debug::Log("[TraitExt] WARN trait '%s': TraitBuildLimitForced=yes "
                            "needs a POSITIVE TraitBuildLimit= to gate production with. "
                            "TraitBuildLimit=%s, so the flag is ignored rather than refusing "
                            "every build.\n", name.c_str(),
                            def.HasLimit ? "0 (parked)" : "absent (unlimited)");
                    }
                }
            }

            // A trait that BOTH gates on veterancy and sets it feeds back into
            // its own condition, which oscillates instead of settling.
            if (!def.RequireVeterancy.empty())
                for (const auto& e : def.Entries)
                    if (!_stricmp(e.first.c_str(), "Veterancy"))
                    {
                        Debug::Log("[TraitExt] WARN trait '%s': gates on RequireVeterancy "
                            "AND sets Veterancy - it would re-trigger its own condition. "
                            "Split it into two traits.\n", name.c_str());
                        break;
                    }
            {
                const std::string r = ReadKey(pINI, name.c_str(), "NearRange");
                def.NearRange = r.empty() ? 0 : std::atoi(r.c_str());
                if (!def.NearTypes.empty() && def.NearRange <= 0)
                {
                    // Defaulting silently would look like a gate that never opens.
                    def.NearRange = 5;
                    Debug::Log("[TraitExt] WARN trait '%s': NearTypes needs NearRange "
                        "(in cells); assuming %d\n", name.c_str(), def.NearRange);
                }
            }

            const int keyCount = pINI->GetKeyCount(name.c_str());
            for (int i = 0; i < keyCount; ++i)
            {
                const char* keyName = pINI->GetKeyName(name.c_str(), i);
                // Reserved metadata keys — these configure the trait, they are
                // NOT values to fold into targets. Missing one here leaks it
                // into every target section (e.g. "E1.AppliesTo -> E1,GGI").
                // One ARRAY, not a strcmp chain: the chain had to be edited in
                // two places for every new key, and a miss is silent.
                if (!keyName)
                    continue;
                if (IsReservedTraitKey(keyName))
                    continue;

                // A near-miss on a config key is otherwise invisible: it is
                // written to every target as data, and the feature it was meant
                // to configure simply never happens. Typos here have already
                // cost whole test rounds in this project.
                if (LooksLikeConfigKey(keyName))
                    Debug::Log("[TraitExt] NOTE trait '%s': key '%s' resembles a "
                        "TraitExt config key but is not one. If it is a real game key "
                        "this is a false alarm and can be ignored; if it is a typo, "
                        "the feature it was meant to configure will never happen and "
                        "the key is applied to targets as DATA.\n",
                        name.c_str(), keyName);
                if (keyName[0] == '$')
                    continue; // leave $Inherits and friends to Phobos

                // "<Key>.Merge=" sets the mode for one key only.
                const std::string keyStr(keyName);
                const std::string suffix = ".Merge";
                if (keyStr.size() > suffix.size() &&
                    keyStr.compare(keyStr.size() - suffix.size(), suffix.size(), suffix) == 0)
                {
                    def.KeyModes.emplace_back(keyStr.substr(0, keyStr.size() - suffix.size()),
                        ParseMode(ReadKey(pINI, name.c_str(), keyName), def.Mode));
                    continue;
                }

                def.Entries.emplace_back(keyName, ReadKey(pINI, name.c_str(), keyName));
            }

            Debug::Log("[TraitExt] trait '%s' Merge=%s keys=%d composes=%d\n",
                name.c_str(), ModeName(def.Mode), static_cast<int>(def.Entries.size()),
                static_cast<int>(def.Composes.size()));
            traits.emplace(name, std::move(def));
        }

        if (traits.empty())
            return;

        // Resolve InheritFrom before ANY folding: it only rewrites each trait's
        // own Entries, so every downstream path (fold, clone, gate) sees a
        // trait that looks hand-written.
        // Which IDs are REAL types? Needed before expansion, because that is
        // where a donor is judged complete-unit vs partial-package. Cheap: four
        // list sections. Anything not in here donates keys only - no art, and no
        // "absent means off" coherence.
        g_RealTypes.clear();
        for (const char* list : TargetLists)
        {
            std::vector<std::string> got;
            ReadListSection(pINI, list, got);
            for (const auto& g : got)
                g_RealTypes.insert(g);
        }
        // Art->unit is resolved ON DEMAND (see ArtOwnerOf) rather than
        // precomputed here. The precomputed version produced one key per type
        // instead of one per ART - 581 where simulating the identical logic on
        // the same file offline gives 535 - which means ReadKey(id,"Image")
        // returned EMPTY at this point in the pass, while the fold later reads
        // other keys from the same sections without trouble. Resolving at the
        // point of use removes that timing question entirely.
        Debug::Log("[TraitExt] %d registered type(s) known; InheritFrom donors "
            "outside that set are treated as partial packages\n",
            static_cast<int>(g_RealTypes.size()));

        // One-shot probe for the read above: if this prints empty, Image= is
        // simply not readable this early and anything art-derived must wait.
        Debug::Log("[TraitExt] probe: ReadKey(MTNK,Image)='%s'  ResolveArtName(MTNK)='%s'\n",
            ReadKey(pINI, "MTNK", "Image").c_str(),
            ResolveArtName(pINI, "MTNK").c_str());

        // Expand list targets BEFORE anything reads AppliesTo. One line covering
        // every vehicle beats a hand-maintained roster that silently goes stale
        // as the mod grows.
        for (auto& kv : traits)
        {
            TraitDef& def = kv.second;
            for (const auto& listName : def.AppliesToList)
            {
                const int n = pINI->GetKeyCount(listName.c_str());
                if (n <= 0)
                {
                    Debug::Log("[TraitExt] WARN trait '%s': AppliesToList names '%s', "
                        "which is empty or not a list section\n",
                        def.Name.c_str(), listName.c_str());
                    continue;
                }

                int added = 0;
                for (int i = 0; i < n; ++i)
                {
                    const char* const key = pINI->GetKeyName(listName.c_str(), i);
                    if (!key)
                        continue;
                    const std::string id = ReadKey(pINI, listName.c_str(), key);
                    if (id.empty())
                        continue;
                    bool seen = false;
                    for (const auto& t : def.AppliesTo)
                        if (!_stricmp(t.c_str(), id.c_str())) { seen = true; break; }
                    if (!seen) { def.AppliesTo.push_back(id); ++added; }
                }
                Debug::Log("[TraitExt] trait '%s': AppliesToList '%s' added %d target(s)\n",
                    def.Name.c_str(), listName.c_str(), added);
            }
        }

        ExpandInheritFrom(pINI, traits);

        // Seed selection. A FIXED seed means the same draw every launch forever,
        // which makes "random" useless in practice. ScenarioClass::UniqueID is a
        // per-match salt that is identical on every client, so it gives real
        // per-match variety while staying sync-safe — but only once a scenario
        // exists. Log what is actually available so the timing is provable.
        ScenarioClass* pScen = ScenarioClass::Instance;

        // Per-match seed source. UniqueID turned out not to vary usefully, so
        // prefer the STATE of ScenarioClass::Random — the synced in-match RNG,
        // seeded from the game seed (spawn.ini "Seed="), hence identical on every
        // client and different every match. We only READ its state; drawing from
        // it would consume the synced stream and shift vanilla randomness.
        // Seed policy hinges on whether the match must stay in lockstep:
        //
        //  * MULTIPLAYER  -> spawn.ini "Seed=" only. The CnCNet client rewrites
        //    it per game and every client gets the same value, so all clients
        //    draw identically. Anything machine-local here would desync.
        //  * SKIRMISH / CAMPAIGN -> no lockstep requirement at all, so mix in a
        //    local clock. This is what finally makes the draw vary per match:
        //    spawn.ini is only rewritten when the CnCNet client launches the
        //    game, so on a direct launch its Seed is constant (observed
        //    identical across matches), and ScenarioClass::Random is not seeded
        //    this early either.
        const std::uint32_t spawnSeed = ReadSpawnSeed();
        const bool isMP = SessionClass::IsMultiplayer();

        std::uint32_t matchSalt = spawnSeed;
        const char* saltSource = "spawn.ini Seed (MP: identical on all clients)";

        if (!isMP)
        {
            const std::uint32_t localEntropy =
                static_cast<std::uint32_t>(GetTickCount())
                ^ (static_cast<std::uint32_t>(std::time(nullptr)) << 1);
            matchSalt = spawnSeed ^ localEntropy;
            saltSource = "spawn.ini Seed ^ local clock (offline: no sync needed)";
        }

        if (matchSalt == 0 && pScen)
        {
            matchSalt = static_cast<std::uint32_t>(pScen->UniqueID);
            saltSource = "Scenario UniqueID (last-resort fallback, may not vary)";
        }

        Debug::Log("[TraitExt] seed context: MP=%d spawnSeed=%u UniqueID=%d -> salt=%08X (%s)\n",
            isMP ? 1 : 0, spawnSeed, pScen ? pScen->UniqueID : 0, matchSalt, saltSource);

        std::uint32_t globalSeed = 0x5EED1234u;
        bool seedFromScenario = false;
        {
            const std::string seedStr = ReadKey(pINI, SectConfig, "RandomSeed");
            double parsed = 0.0;
            if (ParseNumber(seedStr, parsed) && static_cast<long long>(parsed) != 0)
            {
                globalSeed = static_cast<std::uint32_t>(static_cast<long long>(parsed));
            }
            else if (matchSalt != 0)
            {
                // RandomSeed=0 (or absent) => per-match seed when one exists.
                globalSeed = matchSalt;
                seedFromScenario = true;
            }
        }
        g_Salt = globalSeed;
        Debug::Log("[TraitExt] using seed %u (%s)\n", globalSeed,
            seedFromScenario ? "per-match" : "fixed from RandomSeed");

        // ---- 2. Targets ---------------------------------------------------
        // Default scope is the four TechnoType lists; [TraitExt] TargetLists=
        // adds more list sections (Warheads, SuperWeaponTypes, ...) and
        // [TraitTargets] names individual sections directly.
        std::vector<std::string> targets;

        std::vector<std::string> listSections;
        for (const char* list : TargetLists)
            listSections.emplace_back(list);
        for (const auto& extra : SplitCSV(ReadKey(pINI, SectConfig, "TargetLists")))
        {
            if (std::find(listSections.begin(), listSections.end(), extra) == listSections.end())
                listSections.push_back(extra);
        }

        // Remember which list each target came from, so a synthesised variant
        // type can be registered in that same list (or it never loads).
        std::unordered_map<std::string, std::string> targetList;
        for (const auto& list : listSections)
        {
            std::vector<std::string> got;
            ReadListSection(pINI, list.c_str(), got);
            for (const auto& g : got)
            {
                targets.push_back(g);
                targetList.emplace(g, list);
            }
        }

        ReadListSection(pINI, "TraitTargets", targets);

        // A trait naming a section in AppliesTo= is a clear statement of intent,
        // so treat that section as a target even if it is not in any type list.
        // This is what lets traits reach sections the lists never cover —
        // weapons, warheads, projectiles — since YR has no master list for them
        // (they exist only as sections referenced by name).
        // Variant art swaps the Type pointer inside UnitClass::DrawAsVXL /
        // DrawAsSHP and resolves clones through UnitTypeClass - both are
        // VEHICLE paths. Infantry, aircraft and buildings draw elsewhere, so a
        // clone for them would be built and then never used. Say so at load.
        // Vehicles AND infantry now: the clone trick needs a draw path that
        // reads Type, and both UnitClass::DrawAsVXL/DrawAsSHP and
        // InfantryClass::DrawIt do. Aircraft and buildings still draw elsewhere.
        auto artCapable = [&](const std::string& tgt) -> bool
        {
            const auto lit = targetList.find(tgt);
            if (lit == targetList.end())
                return false;
            return !_stricmp(lit->second.c_str(), "VehicleTypes")
                || !_stricmp(lit->second.c_str(), "InfantryTypes");
        };

        // Conversion repoints the instance's own type pointer, which only
        // FootClass subclasses have. Aircraft DO convert (unlike variant art,
        // which needs a Type-reading draw path they lack); buildings do not,
        // because a building's foundation is written into map cells at Unlimbo
        // and would be left behind by the repoint.
        auto convertCapable = [&](const std::string& tgt) -> bool
        {
            const auto lit = targetList.find(tgt);
            if (lit == targetList.end())
                return false;
            return !_stricmp(lit->second.c_str(), "VehicleTypes")
                || !_stricmp(lit->second.c_str(), "InfantryTypes")
                || !_stricmp(lit->second.c_str(), "AircraftTypes");
        };

        // Conditional traits are NOT folded statically — they must be judged
        // per unit against its owner's buildings, or one player's Battle Lab
        // would upgrade everybody's units.
        int condClones = 0;
        for (const auto& kv : traits)
        {
            const TraitDef& def = kv.second;
            // A proximity gate is a conditional too, and may stand alone: a
            // trait can be "while near a Battle Fortress" with no house-wide
            // prerequisite at all.
            if (!IsGated(def))
                continue;

            int gatedTargets = 0;
            for (const auto& want : def.AppliesTo)
            {
                if (!pINI->GetSection(want.c_str()))
                {
                    // This used to be a silent `continue`, and the silence has
                    // now cost three test rounds: a trait aimed at HARV when the
                    // unit wanted was CMIN, one watching GAPILL when it meant
                    // GAPILE, and T_BadCost aimed at ROCK - which is the
                    // Rocketeer's ART name, its rules id being JUMPJET. In every
                    // case the trait registered nothing, said nothing, and the
                    // REPORT line still named the target, because REPORT is
                    // built from the definition rather than from what actually
                    // registered.
                    Debug::Log("[TraitExt] WARN trait '%s' AppliesTo '%s', which is "
                        "NOT a section in this INI - nothing was registered for it. "
                        "Check for an ART name used where a RULES id belongs (ROCK "
                        "is art, JUMPJET is the unit; GTNK is art, MTNK is the "
                        "Grizzly).\n", def.Name.c_str(), want.c_str());
                    continue;
                }
                ++gatedTargets;

                ConditionalTrait ct;
                ct.Def = &def;
                ct.Requirement = def.Requirement;
                ct.NearTypes = def.NearTypes;
                ct.RequireNot = def.RequireNot;
                ct.Country = def.RequireCountry;
                ct.CountryNot = def.RequireCountryNot;
                if (!def.RequireHealthBelow.empty())
                    ct.HealthBelowPct = std::atoi(def.RequireHealthBelow.c_str());
                if (!def.RequireHealthAbove.empty())
                    ct.HealthAbovePct = std::atoi(def.RequireHealthAbove.c_str());
                auto rank = [](const std::string& v) -> int
                {
                    return !_stricmp(v.c_str(), "elite") ? 2
                        : !_stricmp(v.c_str(), "veteran") ? 1 : 0;
                };
                if (!def.RequireVeterancy.empty())
                    ct.MinVeterancy = rank(def.RequireVeterancy);
                if (!def.RequireVeterancyMax.empty())
                    ct.MaxVeterancy = rank(def.RequireVeterancyMax);
                // Mission NAMES, resolved at load. An unknown name is an error
                // worth reporting: it would otherwise gate on nothing and the
                // trait would simply never fire.
                for (const auto& mn : def.RequireMission)
                {
                    static const struct { const char* Name; int Value; } kMissions[] = {
                        { "Sleep", 0 }, { "Attack", 1 }, { "Move", 2 }, { "QMove", 3 },
                        { "Retreat", 4 }, { "Guard", 5 }, { "Sticky", 6 }, { "Enter", 7 },
                        { "Capture", 8 }, { "Harvest", 10 }, { "AreaGuard", 11 },
                        { "Return", 12 }, { "Stop", 13 }, { "Ambush", 14 }, { "Hunt", 15 },
                        { "Unload", 16 }, { "Sabotage", 17 }, { "Construction", 18 },
                        { "Selling", 19 }, { "Repair", 20 }, { "Rescue", 21 },
                        { "Missile", 22 }, { "Harmless", 23 }, { "Open", 24 },
                        { "Patrol", 25 },
                    };
                    bool found = false;
                    for (const auto& m : kMissions)
                        if (!_stricmp(m.Name, mn.c_str()))
                        { ct.Missions.push_back(m.Value); found = true; break; }
                    if (!found)
                        Debug::Log("[TraitExt] WARN trait '%s': RequireMission '%s' is not a "
                            "known mission name, so this gate can never open\n",
                            def.Name.c_str(), mn.c_str());
                }
                if (!def.RequirePassengers.empty())
                    ct.MinPassengers = std::atoi(def.RequirePassengers.c_str());
                if (!def.RequireAmmoBelow.empty())
                    ct.AmmoBelow = std::atoi(def.RequireAmmoBelow.c_str());
                if (!def.NearCount.empty())
                    ct.NearCountMin = (std::max)(1, std::atoi(def.NearCount.c_str()));
                ct.NearInvert = !def.NearNot.empty()
                    && (def.NearNot[0] == 'y' || def.NearNot[0] == 'Y'
                        || def.NearNot[0] == 't' || def.NearNot[0] == 'T'
                        || def.NearNot[0] == '1');
                if (!def.RequirePower.empty())
                    ct.NeedPower = (def.RequirePower[0] == 'y' || def.RequirePower[0] == 'Y'
                        || def.RequirePower[0] == 't' || def.RequirePower[0] == 'T'
                        || def.RequirePower[0] == '1')
                        ? ConditionalTrait::Power::Full
                        : ConditionalTrait::Power::Low;
                ct.NearRange = def.NearRange;
                if (!_stricmp(def.NearOwner.c_str(), "Ally"))
                    ct.NearOwner = ConditionalTrait::Whose::Ally;
                else if (!_stricmp(def.NearOwner.c_str(), "Enemy"))
                    ct.NearOwner = ConditionalTrait::Whose::Enemy;
                else if (!_stricmp(def.NearOwner.c_str(), "Any"))
                    ct.NearOwner = ConditionalTrait::Whose::Any;

                // A gated trait needs a clone for a different LOOK *or* a
                // different WEAPON. This used to key on Image alone, so every
                // weapons-only gate built no clone and silently did nothing -
                // the same bug already fixed on the random-pool path, left
                // behind here. It is why four gates reported dead at once.
                // ...and now for a different TYPE: any key the draw swap and
                // GetWeapon cannot reach is delivered by leaving the pointer
                // repointed, and the clone is what it points AT. Without this
                // a gate made of Armor= alone built no clone at all.
                std::string condArt;
                bool condWantsWeapon = false;
                bool condWantsType = false;
                for (const auto& e : def.Entries)
                {
                    if (!_stricmp(e.first.c_str(), "Image"))
                        condArt = e.second;
                    else if (IsWeaponKey(e.first.c_str()))
                        condWantsWeapon = true;
                    else if (VariantType::ClassifyKey(e.first.c_str())
                        == VariantType::Reach::Type)
                        condWantsType = true;
                }

                if (condWantsType && !convertCapable(want))
                {
                    Debug::Log("[TraitExt] WARN %s: trait '%s' sets keys that need the "
                        "whole type, which means converting the unit - and only "
                        "vehicles, infantry and aircraft can be converted. A "
                        "building's foundation is already written into the map cells. "
                        "Apply it as a load-time trait instead.\n",
                        want.c_str(), def.Name.c_str());
                    condWantsType = false;
                }

                bool condWantsArt = !condArt.empty();
                if (condWantsArt && !artCapable(want))
                {
                    Debug::Log("[TraitExt] WARN %s: trait '%s' sets Image, but variant "
                        "art needs a draw path that reads Type - vehicles and infantry "
                        "have one, aircraft and buildings do not. %s is neither, so its "
                        "look cannot change; the trait's other keys still apply.\n",
                        want.c_str(), def.Name.c_str(), want.c_str());
                    condWantsArt = false;
                }

                if (condWantsArt || condWantsWeapon || condWantsType)
                {
                    std::string art = condArt.empty()
                        ? condArt : ResolveArtName(pINI, condArt);
                    if (!condWantsArt)
                        art = ResolveArtName(pINI, want);   // keep its own look

                    char buf[24];
                    std::snprintf(buf, sizeof(buf), "%.14s$C%d", want.c_str(), condClones++);
                    ct.CloneID = buf;

                    pINI->WriteString(ct.CloneID.c_str(), "$Inherits", want.c_str());
                    CopyWholeSection(pINI, want, ct.CloneID, condWantsArt);
                    pINI->WriteString(ct.CloneID.c_str(), "Image", art.c_str());

                    VariantType::SetMode(ct.CloneID,
                        ParseGateMode(def.GateMode, def.Name.c_str()));
                    if (condWantsType)
                        VariantType::MarkTypeKey(ct.CloneID);

                    // Same furnishing as a random variant: turret tags that
                    // match the borrowed art, plus the trait's own draw and
                    // weapon keys. Without this the unlock changed the image
                    // and nothing else.
                    // artDonor is the ART the clone now wears; empty-art
                    // (weapons-only) keeps its own, so pass the target.
                    FurnishClone(pINI, ct.CloneID, def,
                        condWantsArt ? condArt : want, want);

                    const auto lit = targetList.find(want);
                    if (lit == targetList.end())
                    {
                        // Unregistered = the type never parses, so every key on
                        // it is inert. The random path said so and this one did
                        // not, which made the two indistinguishable in the log.
                        Debug::Log("[TraitExt] WARN %s: no source list known, gated "
                            "variant '%s' cannot be registered as a type\n",
                            want.c_str(), ct.CloneID.c_str());
                    }
                    else
                    {
                        const int n2 = pINI->GetKeyCount(lit->second.c_str());
                        char idx[16];
                        std::snprintf(idx, sizeof(idx), "%d", n2);
                        pINI->WriteString(lit->second.c_str(), idx, ct.CloneID.c_str());
                        Debug::Log("[TraitExt] %s: gated variant '%s' -> [%s] %s=%s\n",
                            want.c_str(), ct.CloneID.c_str(), lit->second.c_str(),
                            idx, ct.CloneID.c_str());
                    }
                }

                // READ THE CLONE BACK. Writing a key is not the same as the
                // clone being usable, and the difference is what broke E1:
                // the section looked fine in the log line that listed what we
                // WROTE, while the value the engine would convert onto was
                // zero. Check the one field whose absence is fatal, at load,
                // where it is a warning instead of a hollow unit.
                if (!ct.CloneID.empty())
                {
                    const std::string str = ReadKey(pINI, ct.CloneID.c_str(), "Strength");
                    if (str.empty() || std::atoi(str.c_str()) <= 0)
                    {
                        Debug::Log("[TraitExt] WARN %s: clone '%s' has no usable "
                            "Strength (got '%s'). Conversion onto it will be REFUSED "
                            "at runtime rather than leave the unit at 0 HP. The "
                            "literal copy from [%s] did not land.\n",
                            want.c_str(), ct.CloneID.c_str(),
                            str.empty() ? "(absent)" : str.c_str(), want.c_str());
                    }
                }

                ct.SetsArt = condWantsArt;
                ct.SetsWeapon = condWantsWeapon;

                WarnUnreachableKeys(def, want);

                // Resolve the mechanism now rather than per unit per tick.
                // Must come after FurnishClone, which is where the remaining
                // type keys get classified and marked.
                ct.ConvertMode = !ct.CloneID.empty()
                    && VariantType::WantsConvert(ct.CloneID.c_str());

                Conditional::Register(want, ct);
                // Requirement may now be empty (a proximity-only gate), so this
                // can no longer index it blindly.
                Debug::Log("[TraitExt] %s: conditional trait '%s' (needs %s%s%s)%s\n",
                    want.c_str(), def.Name.c_str(),
                    def.Requirement.empty() ? "-" : def.Requirement[0].c_str(),
                    def.NearTypes.empty() ? "" : ", near ",
                    def.NearTypes.empty() ? "" : def.NearTypes[0].c_str(),
                    ct.CloneID.empty() ? "" : " [has variant art]");
            }

            // The safety net for every "my trait does nothing" report: a gated
            // trait that matched no target cannot fire, whatever REPORT says.
            if (gatedTargets == 0)
                Debug::Log("[TraitExt] WARN trait '%s' is gated but matched NO "
                    "targets - it can never fire. Every id in its AppliesTo list "
                    "is missing from this INI.\n", def.Name.c_str());
        }

        for (const auto& kv : traits)
        {
            if (IsGated(kv.second))
                continue;       // handled above, at runtime
            for (const auto& want : kv.second.AppliesTo)
            {
                if (std::find(targets.begin(), targets.end(), want) != targets.end())
                    continue;
                if (!pINI->GetSection(want.c_str()))
                {
                    Debug::Log("[TraitExt] WARN trait '%s' AppliesTo '%s', which is not a "
                        "section in this INI\n", kv.second.Name.c_str(), want.c_str());
                    continue;
                }
                targets.push_back(want);
                Debug::Log("[TraitExt] '%s' added as a target via AppliesTo (trait '%s')\n",
                    want.c_str(), kv.second.Name.c_str());
            }
        }

        std::sort(targets.begin(), targets.end());
        targets.erase(std::unique(targets.begin(), targets.end()), targets.end());

        int appliedTargets = 0;

        for (const auto& target : targets)
        {
            if (!pINI->GetSection(target.c_str()))
                continue;

            // Spy-triggered traits: registered now, forced on at infiltration.
            {
                const std::vector<std::string> spy =
                    SplitCSV(ReadKey(pINI, target.c_str(), "SpyTraits"));
                if (!spy.empty())
                {
                    std::vector<const TraitDef*> defs;
                    for (const auto& n : spy)
                    {
                        const auto it = traits.find(n);
                        if (it == traits.end())
                        {
                            Debug::Log("[TraitExt] WARN %s: unknown SpyTraits entry '%s'\n",
                                target.c_str(), n.c_str());
                            continue;
                        }
                        defs.push_back(&it->second);
                    }
                    if (!defs.empty())
                    {
                        g_SpyTraits[target] = defs;
                        Debug::Log("[TraitExt] %s: registered %d spy trait(s)\n",
                            target.c_str(), static_cast<int>(defs.size()));
                    }
                }
            }

            std::vector<std::string> wanted = SplitCSV(ReadKey(pINI, target.c_str(), "Traits"));

            // Inverse assignment: traits that name this target via AppliesTo=.
            // Applied before the target's own Traits= so the target-side list
            // stays the more specific (later-folding) one.
            {
                std::vector<std::pair<int, std::string>> inverse;
                for (const auto& kv : traits)
                {
                    const TraitDef& def = kv.second;
                    if (IsGated(def))
                        continue;   // gated: applied per unit at runtime, not folded here
                    if (std::find(def.AppliesTo.begin(), def.AppliesTo.end(), target)
                        != def.AppliesTo.end())
                    {
                        inverse.emplace_back(def.Order, def.Name);
                    }
                }
                // Fold in [TraitTypes] declaration order. Sorting by NAME instead
                // silently reorders the fold and changes results: with
                // T_Absolute(=500) and T_Beefy(+200), alphabetical put Override
                // first and yielded 700 instead of the intended 500.
                std::sort(inverse.begin(), inverse.end());
                for (auto it = inverse.rbegin(); it != inverse.rend(); ++it)
                    wanted.insert(wanted.begin(), it->second);
            }

            // ---- 3. Random pool (deterministic; identical on every client) --
            // "TraitsRandomPool" is the clearer name (it sits next to
            // TraitsRandomCount, which is a min,max range rather than a list);
            // "TraitsRandom" stays accepted as an alias.
            std::string poolStr = ReadKey(pINI, target.c_str(), "TraitsRandomPool");
            if (poolStr.empty())
                poolStr = ReadKey(pINI, target.c_str(), "TraitsRandom");

            // Merge in traits that nominated themselves via RandomPoolFor=,
            // in [TraitTypes] declaration order so the pool is stable.
            std::string inverseScope;
            {
                std::vector<std::pair<int, std::string>> joined;
                for (const auto& kv : traits)
                {
                    const TraitDef& def = kv.second;
                    if (std::find(def.RandomPoolFor.begin(), def.RandomPoolFor.end(), target)
                        == def.RandomPoolFor.end())
                        continue;
                    joined.emplace_back(def.Order, def.Name);
                    if (!def.RandomScope.empty())
                    {
                        if (inverseScope.empty())
                            inverseScope = def.RandomScope;
                        else if (_stricmp(inverseScope.c_str(), def.RandomScope.c_str()) != 0)
                        {
                            Debug::Log("[TraitExt] WARN %s: conflicting RandomScope in pool "
                                "('%s' vs '%s'); using '%s'\n", target.c_str(),
                                inverseScope.c_str(), def.RandomScope.c_str(), inverseScope.c_str());
                        }
                    }
                }
                std::sort(joined.begin(), joined.end());
                for (const auto& j : joined)
                {
                    if (!poolStr.empty())
                        poolStr += ',';
                    poolStr += j.second;
                }
            }
            if (!poolStr.empty())
            {
                std::vector<std::string> pool = SplitCSV(poolStr);

                // Scope toggle. Type (default) = one draw at load shared by the
                // whole type for the match. Instance = each unit draws its own
                // at runtime.
                std::string scope = ReadKey(pINI, target.c_str(), "TraitsRandomScope", "");
                if (scope.empty())
                    scope = inverseScope;      // trait-side RandomScope=
                if (scope.empty())
                    scope = "Type";            // default
                const bool perInstance =
                    (!scope.empty() && (scope[0] == 'I' || scope[0] == 'i'));

                // A limit only exists on the INSTANCE pool - TraitLimit's
                // eligibility is asked about an InstancePool and nothing else -
                // so a limited trait in a TYPE-scope pool is completely inert.
                // Type scope is also the DEFAULT, which makes this the easy
                // mistake rather than the exotic one: write TraitBuildLimit= on
                // a pool trait, change nothing else, and get silence.
                //
                // Silence is the failure this project keeps paying for, so name
                // it and name the fix.
                if (!perInstance)
                {
                    for (const std::string& nm : pool)
                    {
                        const auto lit = traits.find(nm);
                        if (lit == traits.end() || !lit->second.HasLimit)
                            continue;
                        Debug::Log("[TraitExt] WARN trait '%s' on %s: TraitBuildLimit= "
                            "applies only to a per-INSTANCE pool, and this pool is %s "
                            "scope - where every unit of the type shares ONE draw for "
                            "the match, so there is nothing per-unit to limit. The "
                            "limit will do NOTHING. Add RandomScope=Instance to the "
                            "trait, or TraitsRandomScope=Instance to [%s].\n",
                            nm.c_str(), target.c_str(), scope.c_str(), target.c_str());
                    }
                }

                if (perInstance && !pool.empty())
                {
                    InstancePool ip;
                    const std::vector<std::string> cp =
                        SplitCSV(ReadKey(pINI, target.c_str(), "TraitsRandomCount", "1,1"));
                    double tmp = 0.0;
                    if (cp.size() >= 1 && ParseNumber(cp[0], tmp)) ip.CountMin = static_cast<int>(tmp);
                    ip.CountMax = ip.CountMin;
                    if (cp.size() >= 2 && ParseNumber(cp[1], tmp)) ip.CountMax = static_cast<int>(tmp);

                    // "N" or "min,max" — a range keeps a group of units from
                    // morphing in lockstep.
                    auto readInterval = [&](const std::string& spec)
                    {
                        if (spec.empty())
                            return;
                        const std::vector<std::string> parts = SplitCSV(spec);
                        double v = 0.0;
                        if (parts.size() >= 1 && ParseNumber(parts[0], v))
                        {
                            ip.RerollMin = static_cast<int>(v);
                            ip.RerollMax = ip.RerollMin;
                        }
                        if (parts.size() >= 2 && ParseNumber(parts[1], v))
                            ip.RerollMax = static_cast<int>(v);
                        if (ip.RerollMax < ip.RerollMin)
                            ip.RerollMax = ip.RerollMin;
                    };

                    readInterval(ReadKey(pINI, target.c_str(), "TraitsRandomInterval"));
                    for (const auto& n2 : pool)
                    {
                        const auto t2 = traits.find(n2);
                        if (t2 != traits.end() && !t2->second.RerollInterval.empty())
                            readInterval(t2->second.RerollInterval);
                    }
                    if (ip.RerollMin > 0)
                        Debug::Log("[TraitExt] %s: look re-rolls every %d..%d frames\n",
                            target.c_str(), ip.RerollMin, ip.RerollMax);

                    int cloneIdx = 0;
                    for (const auto& n : pool)
                    {
                        const auto it = traits.find(n);
                        if (it == traits.end())
                        {
                            Debug::Log("[TraitExt] WARN %s: unknown trait '%s' in instance pool\n",
                                target.c_str(), n.c_str());
                            continue;
                        }
                        ip.Traits.push_back(&it->second);
                        ip.CumWeight.push_back(
                            (ip.CumWeight.empty() ? 0 : ip.CumWeight.back())
                            + it->second.Weight);

                        // A per-unit variant needs a real second type to carry
                        // the differing values, because Image and the weapon
                        // arrays both live on the shared TechnoTypeClass. The
                        // clone $Inherits the target, so it matches in every
                        // other respect, and is registered in the same list.
                        //
                        // TWO reasons to build one, not one: a different LOOK
                        // (swapped in around the draw) and a different WEAPON
                        // (answered per instance via TechnoClass::GetWeapon).
                        // Only art was considered before, so a weapons-only
                        // trait produced no clone and silently did nothing -
                        // the same shape of no-op as writing Primary= onto a
                        // Gunner unit.
                        // THREE reasons now. The third is a key that only the
                        // full type can answer - Armor, Speed, Sight, Locomotor
                        // and the rest of the type surface. Those used to be
                        // refused outright, so a trait made of nothing but
                        // Armor= produced no clone and had nothing to convert
                        // to; the clone is the conversion target.
                        std::string artValue;
                        bool wantsWeapon = false;
                        bool wantsType = false;
                        for (const auto& e : it->second.Entries)
                        {
                            if (!_stricmp(e.first.c_str(), "Image"))
                                artValue = e.second;
                            else if (IsWeaponKey(e.first.c_str()))
                                wantsWeapon = true;
                            else if (VariantType::ClassifyKey(e.first.c_str())
                                == VariantType::Reach::Type)
                                wantsType = true;
                        }

                        // Art needs a Type-reading draw path (vehicles, infantry);
                        // weapons are not, because GetWeapon takes the instance
                        // whatever class it is.
                        bool wantsArt = !artValue.empty();
                        if (wantsArt && !artCapable(target))
                        {
                            Debug::Log("[TraitExt] WARN %s: trait '%s' sets Image, but "
                                "variant art needs a draw path that reads Type - vehicles "
                                "and infantry have one, aircraft and buildings do not. %s "
                                "is neither, so its look cannot vary per unit; other keys "
                                "still apply.\n",
                                target.c_str(), n.c_str(), target.c_str());
                            wantsArt = false;
                        }

                        if (wantsType && !convertCapable(target))
                        {
                            Debug::Log("[TraitExt] WARN %s: trait '%s' sets keys that "
                                "need the whole type, which means converting the unit - "
                                "and only vehicles, infantry and aircraft can be "
                                "converted. A building's foundation is already written "
                                "into the map cells. Apply it as a load-time trait "
                                "instead.\n", target.c_str(), n.c_str());
                            wantsType = false;
                        }

                        std::string cloneID;
                        if (wantsArt || wantsWeapon || wantsType)
                        {
                            std::string art = artValue.empty()
                                ? artValue : ResolveArtName(pINI, artValue);

                            char buf[24];
                            std::snprintf(buf, sizeof(buf), "%.16s$%d", target.c_str(), cloneIdx++);
                            cloneID = buf;

                            pINI->WriteString(cloneID.c_str(), "$Inherits", target.c_str());
                            CopyWholeSection(pINI, target, cloneID, wantsArt);

                            VariantType::SetMode(cloneID,
                                ParseGateMode(it->second.GateMode, n.c_str()));
                            if (wantsType)
                                VariantType::MarkTypeKey(cloneID);

                            // ALWAYS write Image, even for a weapons-only
                            // variant. Image= is usually ABSENT from a unit
                            // section (the engine falls back to the section
                            // NAME), and $Inherits cannot inherit a key the
                            // parent does not have - so an Image-less clone
                            // goes looking for "FV$1.vxl", loads with null
                            // voxels, and the first draw divides through
                            // HVA+8 and takes the game down. A weapons-only
                            // variant must look exactly like its base, so
                            // point it at the base's own art explicitly.
                            if (!wantsArt)
                                art = ResolveArtName(pINI, target);
                            pINI->WriteString(cloneID.c_str(), "Image", art.c_str());

                            // artValue is the turret donor; empty for a
                            // weapons-only variant, which keeps its own turret.
                            FurnishClone(pINI, cloneID, it->second,
                                wantsArt ? artValue : target, target);

                            const auto lit = targetList.find(target);
                            if (lit == targetList.end())
                            {
                                Debug::Log("[TraitExt] WARN %s: no source list known, variant "
                                    "'%s' cannot be registered as a type\n",
                                    target.c_str(), cloneID.c_str());
                            }
                            else
                            {
                                const int n2 = pINI->GetKeyCount(lit->second.c_str());
                                char idx[16];
                                std::snprintf(idx, sizeof(idx), "%d", n2);
                                pINI->WriteString(lit->second.c_str(), idx, cloneID.c_str());

                                Debug::Log("[TraitExt] %s: variant '%s' (%s%s) for '%s' "
                                    "-> [%s] %s=%s\n",
                                    target.c_str(), cloneID.c_str(),
                                    wantsArt ? "Image=" : "weapons only",
                                    wantsArt ? art.c_str() : "", n.c_str(),
                                    lit->second.c_str(), idx, cloneID.c_str());
                            }
                        }
                        ip.CloneIDs.push_back(cloneID);
                    }

                    if (!ip.Traits.empty())
                    {
                        const int poolN = static_cast<int>(ip.Traits.size());
                        ip.CountMin = (std::max)(0, (std::min)(ip.CountMin, poolN));
                        ip.CountMax = (std::min)(poolN, (std::max)(ip.CountMin, ip.CountMax));
                        g_InstancePools[target] = ip;
                        Debug::Log("[TraitExt] %s: registered PER-INSTANCE pool of %d (count %d..%d)\n",
                            target.c_str(), poolN, ip.CountMin, ip.CountMax);
                    }
                    // These ARE applied - per unit, at runtime. Recording that
                    // here matters because the never-applied report runs off
                    // this set, and an instance pool leaves this function by a
                    // different door than the static fold below. Without it the
                    // report cried wolf about every instance-scope trait, which
                    // is worse than no report at all.
                    for (const TraitDef* def : ip.Traits)
                        g_TraitsApplied.insert(def->Name);

                    pool.clear(); // handled at runtime, not at load
                }

                if (!pool.empty())
                {
                    int lo = 1, hi = 1;
                    const std::vector<std::string> countParts =
                        SplitCSV(ReadKey(pINI, target.c_str(), "TraitsRandomCount", "1,1"));
                    double tmp = 0.0;
                    if (countParts.size() >= 1 && ParseNumber(countParts[0], tmp))
                        lo = static_cast<int>(tmp);
                    hi = lo;
                    if (countParts.size() >= 2 && ParseNumber(countParts[1], tmp))
                        hi = static_cast<int>(tmp);

                    // Clamp BOTH ends to the pool size. Clamping only the max
                    // lets min exceed it, which inverts the range and makes the
                    // span negative (undefined once cast for the modulo).
                    const int poolSize = static_cast<int>(pool.size());
                    lo = (std::max)(0, (std::min)(lo, poolSize));
                    hi = (std::min)(poolSize, (std::max)(lo, hi));

                    std::uint32_t state = MixSeed(globalSeed ^ HashString(target));
                    if (!state)
                        state = 0x9E3779B9u;

                    const int span = hi - lo + 1;
                    const int pick = lo + static_cast<int>(NextRand(state) % static_cast<std::uint32_t>(span));

                    // Partial Fisher-Yates: draw `pick` distinct entries.
                    for (int i = 0; i < pick && i < static_cast<int>(pool.size()); ++i)
                    {
                        const int remaining = static_cast<int>(pool.size()) - i;
                        // Weighted pick over the remaining entries. Uniform
                        // was a hidden policy: an author asking for "rare"
                        // could only fake it by repeating a name, which the
                        // duplicate check rejects.
                        int total = 0;
                        for (int k = i; k < static_cast<int>(pool.size()); ++k)
                        {
                            const auto wt = traits.find(pool[k]);
                            total += (wt == traits.end()) ? 1 : wt->second.Weight;
                        }
                        int roll = static_cast<int>(NextRand(state)
                            % static_cast<std::uint32_t>(total > 0 ? total : 1));
                        int j = i;
                        for (int k = i; k < static_cast<int>(pool.size()); ++k)
                        {
                            const auto wt = traits.find(pool[k]);
                            roll -= (wt == traits.end()) ? 1 : wt->second.Weight;
                            if (roll < 0) { j = k; break; }
                        }
                        (void)remaining;
                        std::swap(pool[i], pool[j]);
                        wanted.push_back(pool[i]);
                    }

                    Debug::Log("[TraitExt] %s: random pool %d/%d picked\n",
                        target.c_str(), pick, static_cast<int>(pool.size()));
                }
            }

            if (wanted.empty())
                continue;

            // ---- 4. Blocks --------------------------------------------------
            const std::vector<std::string> blocked =
                SplitCSV(ReadKey(pINI, target.c_str(), "BlockTraits"));

            std::vector<const TraitDef*> resolved;
            std::vector<std::string> seen;
            for (const auto& name : wanted)
            {
                if (std::find(blocked.begin(), blocked.end(), name) != blocked.end())
                {
                    Debug::Log("[TraitExt] %s: trait '%s' blocked\n", target.c_str(), name.c_str());
                    continue;
                }
                if (std::find(seen.begin(), seen.end(), name) != seen.end())
                {
                    Debug::Log("[TraitExt] %s: trait '%s' listed twice, ignoring repeat\n",
                        target.c_str(), name.c_str());
                    continue;
                }
                seen.push_back(name);

                std::vector<std::string> stack;
                ExpandTrait(name, traits, resolved, stack, target.c_str());
            }

            // Trait-side refusal. Mirror of the target's BlockTraits=, so a
            // broadly-applied trait can carve out exceptions without editing
            // the unit sections other tools keep rewriting.
            resolved.erase(std::remove_if(resolved.begin(), resolved.end(),
                [&target](const TraitDef* def)
                {
                    for (const auto& no : def->BlockedFor)
                        if (!_stricmp(no.c_str(), target.c_str()))
                        {
                            Debug::Log("[TraitExt] %s: trait '%s' refuses this target "
                                "(BlockedFor)\n", target.c_str(), def->Name.c_str());
                            return true;
                        }
                    return false;
                }), resolved.end());

            // A composed trait can be pulled in indirectly; honour blocks on it.
            if (!blocked.empty())
            {
                resolved.erase(std::remove_if(resolved.begin(), resolved.end(),
                    [&blocked](const TraitDef* def)
                    {
                        return std::find(blocked.begin(), blocked.end(), def->Name) != blocked.end();
                    }), resolved.end());
            }

            if (resolved.empty())
                continue;

            // TurretFrom on a plain (non-variant) trait. It used to be honoured
            // only inside FurnishClone, so it worked on random/gated VARIANTS
            // and silently did nothing when applied straight to a real type —
            // which is the obvious way to ask for "keep this body, wear that
            // turret". The donor art is loaded by the target itself, so there
            // is no pointer aliasing and nothing can be freed twice.
            for (const TraitDef* def : resolved)
            {
                if (def->TurretFrom.empty())
                    continue;

                const std::string tart = ResolveArtName(pINI, def->TurretFrom);
                MixedTurret::Remember(target, tart);
                Debug::Log("[TraitExt]   %s: turret art from '%s' (resolved '%s')\n",
                    target.c_str(), def->TurretFrom.c_str(), tart.c_str());

                // A turret donor on a Turret=no type is a contradiction: the
                // voxels load and the engine never draws them, because the type
                // says it has no turret. The Mirage Tank is Turret=no, so
                // "wear the Prism turret" silently produced nothing. Asking
                // for a turret donor IS asking for a turret.
                if (g_InheritCoherence)
                {
                    bool traitSetsTurret = false;
                    for (const auto& e : def->Entries)
                        if (!_stricmp(e.first.c_str(), "Turret"))
                            { traitSetsTurret = true; break; }

                    const std::string cur = ReadKey(pINI, target.c_str(), "Turret");
                    const bool hasTurret = !cur.empty()
                        && (cur[0] == 'y' || cur[0] == 'Y' || cur[0] == 't'
                            || cur[0] == 'T' || cur[0] == '1');
                    if (!traitSetsTurret && !hasTurret)
                    {
                        pINI->WriteString(target.c_str(), "Turret", "yes");
                        Debug::Log("[TraitExt]   %s: was Turret=no, so the borrowed "
                            "turret would never be drawn - setting Turret=yes "
                            "(InheritFamilyCoherence)\n", target.c_str());
                    }
                }
            }

            for (const TraitDef* def : resolved)
            {
                g_TraitsApplied.insert(def->Name);
                if (!def->Cameo.empty() || !def->AltCameo.empty())
                    CameoFix::Override(target, def->Cameo, def->AltCameo);
            }

            // ---- 5. Collect contributions per key, preserving order ---------
            std::vector<std::string> keyOrder;
            std::unordered_map<std::string, std::vector<Contribution>> byKey;

            for (const TraitDef* def : resolved)
            {
                for (const auto& entry : def->Entries)
                {
                    // Mode precedence: value sigil > "<Key>.Merge" > trait Merge=.
                    MergeMode keyMode = def->Mode;
                    for (const auto& km : def->KeyModes)
                    {
                        if (km.first == entry.first)
                        {
                            keyMode = km.second;
                            break;
                        }
                    }

                    std::string value;
                    const MergeMode mode = ModeForValue(entry.second, keyMode, value);

                    auto it = byKey.find(entry.first);
                    if (it == byKey.end())
                    {
                        keyOrder.push_back(entry.first);
                        it = byKey.emplace(entry.first, std::vector<Contribution>()).first;
                    }
                    it->second.push_back(Contribution{ mode, value, def });
                }
            }

            // ---- 6. Fold and write -----------------------------------------
            for (const auto& key : keyOrder)
            {
                const std::string base = ReadKey(pINI, target.c_str(), key.c_str());
                std::string result = FoldKey(base, byKey[key], target.c_str(), key.c_str());

                // Image= must name an ART SECTION, not a unit ID. Many units
                // redirect their own art (MGTK -> RTNK, APOC -> MTNK), so a
                // trait saying Image=MGTK would point at a section that does not
                // exist and the unit renders as nothing with no cameo. Follow
                // the redirect so "look like a Mirage Tank" does what it says.
                if (!_stricmp(key.c_str(), "Image") && !result.empty())
                {
                    const std::string art = ResolveArtName(pINI, result);
                    if (art != result)
                    {
                        Debug::Log("[TraitExt]   %s.Image '%s' redirects its own art -> using '%s'\n",
                            target.c_str(), result.c_str(), art.c_str());
                        result = art;
                    }
                }

                if (result == base)
                    continue;
                pINI->WriteString(target.c_str(), key.c_str(), result.c_str());
                Debug::Log("[TraitExt]   %s.%s: '%s' -> '%s'\n",
                    target.c_str(), key.c_str(), base.c_str(), result.c_str());

                // Setting Primary= on a unit that answers from the WeaponN list
                // writes cleanly and then does nothing, which reads in the log
                // as a successful change. The IFV is the worst case: Gunner=yes
                // with WeaponCount=17, so it picks by PASSENGER and Primary= is
                // never consulted. Say so rather than let the log look like it
                // worked.
                if (IsWeaponKey(key.c_str()))
                {
                    if (std::find(g_WeaponTargets.begin(), g_WeaponTargets.end(), target)
                        == g_WeaponTargets.end())
                        g_WeaponTargets.push_back(target);

                    // Warn, do NOT translate. Writing the wrong form is an
                    // authoring mistake, and silently rewriting it would hide
                    // the mistake and make the data stop meaning what it says.
                    // Just name the key that would have worked.
                    const std::string want = WeaponKeyFor(pINI, target, key.c_str());
                    if (!want.empty())
                        Debug::Log("[TraitExt]   WARN %s: '%s' has no effect on this type - "
                            "it reads its weapons from %s, so use %s= instead\n",
                            target.c_str(), key.c_str(),
                            UsesWeaponList(pINI, target) ? "its WeaponN list" : "Primary/Secondary",
                            want.c_str());

                    const std::string wc = ReadKey(pINI, target.c_str(), "WeaponCount");
                    const std::string gn = ReadKey(pINI, target.c_str(), "Gunner");

                    // Unconditional, because "the weapon key was written and
                    // nothing changed in game" is otherwise undiagnosable from
                    // the log: state which selector this type actually uses.
                    Debug::Log("[TraitExt]   %s weapon selector: WeaponCount='%s' "
                        "Gunner='%s' Weapon1='%s' Primary='%s'\n",
                        target.c_str(),
                        wc.empty() ? "(unset)" : wc.c_str(),
                        gn.empty() ? "(unset)" : gn.c_str(),
                        ReadKey(pINI, target.c_str(), "Weapon1", "(unset)").c_str(),
                        ReadKey(pINI, target.c_str(), "Primary", "(unset)").c_str());

                    const bool listDriven = !wc.empty() && std::atoi(wc.c_str()) > 0;
                    if (listDriven
                        && (!_stricmp(key.c_str(), "Primary")
                            || !_stricmp(key.c_str(), "Secondary")))
                    {
                        const std::string g = ReadKey(pINI, target.c_str(), "Gunner");
                        const bool gunner = !g.empty()
                            && (g[0] == 'y' || g[0] == 'Y' || g[0] == 't'
                                || g[0] == 'T' || g[0] == '1');
                        Debug::Log("[TraitExt]   WARN %s: '%s' was written, but this type "
                            "is WeaponCount=%s%s, so the engine answers from its "
                            "Weapon1..N list and IGNORES %s. Set Weapon1= (the "
                            "default/empty slot) instead.\n",
                            target.c_str(), key.c_str(), wc.c_str(),
                            gunner ? " with Gunner=yes (weapon chosen by PASSENGER)" : "",
                            key.c_str());
                    }
                }

                // A changed Image also moves the cameo, since the cameo is read
                // from the art section ImageFile names. Remember the art section
                // in use beforehand so the cameo can be put back.
                if (!_stricmp(key.c_str(), "Image"))
                    CameoFix::Remember(target, base.empty() ? target : base);
            }

            ++appliedTargets;
        }

        Debug::Log("[TraitExt] applied traits to %d target(s) from %d trait definition(s)\n",
            appliedTargets, static_cast<int>(traits.size()));

        // Authoring report. With 18 traits staged at once, "what is actually
        // live and what does each one do" is not something you can hold in your
        // head, and reading it back out of the INI is exactly the error-prone
        // step this replaces. Opt-in because it is one line per trait.
        if (g_Report)
        {
            for (const auto& kv : traits)
            {
                const TraitDef& d = kv.second;

                std::string gates;
                auto gate = [&gates](const char* label, const std::string& v)
                {
                    if (v.empty()) return;
                    if (!gates.empty()) gates += ' ';
                    gates += label; gates += '='; gates += v;
                };
                auto gateList = [&gates](const char* label, const std::vector<std::string>& v)
                {
                    if (v.empty()) return;
                    if (!gates.empty()) gates += ' ';
                    gates += label; gates += '=';
                    for (size_t i = 0; i < v.size(); ++i)
                    { if (i) gates += ','; gates += v[i]; }
                };
                gateList("need", d.Requirement);
                gateList("lack", d.RequireNot);
                gateList("country", d.RequireCountry);
                gateList("notCountry", d.RequireCountryNot);
                gateList("near", d.NearTypes);
                gate("nearRange", d.NearRange ? std::to_string(d.NearRange) : "");
                gate("nearCount", d.NearCount);
                gate("nearNot", d.NearNot);
                gate("power", d.RequirePower);
                gate("hpBelow", d.RequireHealthBelow);
                gate("hpAbove", d.RequireHealthAbove);
                gate("rankMin", d.RequireVeterancy);
                gate("rankMax", d.RequireVeterancyMax);
                gate("ammoBelow", d.RequireAmmoBelow);
                gate("passengers", d.RequirePassengers);

                std::string payload;
                for (const auto& e : d.Entries)
                {
                    if (payload.size() > 120) { payload += ",..."; break; }
                    if (!payload.empty()) payload += ',';
                    payload += e.first;
                }
                if (!d.TurretFrom.empty()) { payload += payload.empty() ? "" : ","; payload += "TurretFrom"; }
                if (!d.Cameo.empty())      { payload += payload.empty() ? "" : ","; payload += "Cameo"; }

                std::string where;
                for (size_t i = 0; i < d.AppliesTo.size() && i < 6; ++i)
                { if (i) where += ','; where += d.AppliesTo[i]; }
                if (d.AppliesTo.size() > 6)
                    where += ",+" + std::to_string(d.AppliesTo.size() - 6) + " more";
                for (const auto& r : d.RandomPoolFor)
                { if (!where.empty()) where += ','; where += "pool:" + r; }

                Debug::Log("[TraitExt] REPORT %-14s %s | gates{%s} | sets{%s} | on{%s}\n",
                    d.Name.c_str(),
                    IsGated(d) ? "RUNTIME" : "load   ",
                    gates.empty() ? "-" : gates.c_str(),
                    payload.empty() ? "-" : payload.c_str(),
                    where.empty() ? "(nothing)" : where.c_str());
            }
        }

        // The single most common false alarm in this project: a trait is staged,
        // the run looks wrong, and the trait was never wired to anything. Gated
        // traits are excluded - they apply per unit at runtime, not here.
        for (const auto& kv : traits)
        {
            if (IsGated(kv.second) || g_TraitsApplied.count(kv.first))
                continue;
            Debug::Log("[TraitExt] WARN trait '%s' was NEVER APPLIED to any target. "
                "It needs AppliesTo= / RandomPoolFor=, or a target listing it in "
                "Traits= / TraitsRandomPool=.\n", kv.first.c_str());
        }

        // Image= cycle check. A -> B while B -> A makes the engine fail to
        // resolve art: the unit renders as nothing and the sidebar shows a
        // garbage cameo, with no indication of why. Traits make this easy to
        // create accidentally across two independent random pools, so name it.
        for (const auto& target : targets)
        {
            const std::string img = ReadKey(pINI, target.c_str(), "Image");
            if (img.empty() || img == target)
                continue;
            const std::string back = ReadKey(pINI, img.c_str(), "Image");
            if (!back.empty() && back == target)
            {
                Debug::Log("[TraitExt] WARN circular Image: [%s] Image=%s and [%s] Image=%s "
                    "— the engine cannot resolve this; expect an invisible unit and a wrong "
                    "cameo. Break the cycle so at most one side redirects.\n",
                    target.c_str(), img.c_str(), img.c_str(), back.c_str());
            }
        }
    }
}
