// Per-instance random (TraitsRandomScope=Instance).
//
// Hook choice per the Hook Encyclopedia (encyclopedia/Techno-Instance-Lifecycle.md):
//   0x6F9E50 TechnoClass_Update — the per-instance LOGIC tick, ECX=TechnoClass*.
//   The page documents it as frame-synchronous and explicitly safe for synced
//   game state and for drawing from ScenarioClass::Instance->Random, and records
//   in-game verification from a standalone Syringe DLL. It also warns that the
//   tick is per-instance and re-runs every frame, so one-shot work needs a guard
//   — hence the seen-set below.
//   0x6F4500 TechnoClass_DTOR — used to drop the guard entry, because instance
//   pointers get recycled and a stale entry would silently skip a new unit.
//
// SYNC: Health/Veterancy/Ammo are game LOGIC, so the draw must be identical on
// every client. This used to pull from ScenarioClass::Instance->Random, which is
// synced but has two problems: it is only identical if every client ticks the
// same units in the same ORDER, and every pull SHIFTS the stream, so vanilla
// randomness differed with the DLL loaded even when no trait did anything.
//
// The draw is now a pure function of (per-match salt, AbstractClass::UniqueID).
// UniqueID comes from a synced creation counter, so it agrees across clients on
// creation order rather than tick order, consumes nothing from the shared
// stream, and is saved with the object - so a unit keeps its variant across a
// save/load instead of silently re-rolling, and a match is reproducible.
//
// The LOCAL generator below is still used for the cosmetic morph re-roll, which
// is deliberately unsynced. Do not confuse the two: see [[kratos-rng-desync]]
// for what happens when one generator serves both purposes.

#include "TraitExt.h"
#include "TraitEngine.h"

#include <Phobos.h>
#include <Utilities/Debug.h>
#include <Utilities/Macro.h>
#include <TechnoClass.h>
#include <TechnoTypeClass.h>
#include <FootClass.h>          // generic_cast in TechnoClass.h needs it complete
#include <BuildingClass.h>
#include <BuildingTypeClass.h>
#include <HouseClass.h>
#include <HouseTypeClass.h>    // country gate reads HouseClass::Type->ID
#include <UnitClass.h>
#include <UnitTypeClass.h>
#include <InfantryClass.h>
#include <InfantryTypeClass.h>
#include <unordered_map>
#include <map>
#include <utility>
#include <algorithm>
#include <cmath>
#include <ScenarioClass.h>
#include <Fundamentals.h>   // Unsorted::CurrentFrame

#include <unordered_set>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <cstdint>

namespace
{
    std::unordered_set<void*> g_Seen;
    // unit -> frame at which its LOOK should be re-rolled again.
    std::unordered_map<void*, int> g_NextReroll;
    // unit -> frame of its next prerequisite re-check, and which gated traits
    // are currently satisfied for it.
    std::unordered_map<void*, int> g_NextCondCheck;

    // Frames between evaluations of a given trait list: 1 when nothing in it
    // scans, and the original 15 when something does. Memoised per list,
    // because the answer is fixed once traits are registered - and keyed on the
    // list POINTER, which is stable: g_Conditional is an unordered_map, so a
    // rehash moves buckets but never the mapped values.
    int CadenceFor(const std::vector<TraitExt::ConditionalTrait>* pList)
    {
        static std::unordered_map<const void*, int> s_cadence;
        const auto it = s_cadence.find(pList);
        if (it != s_cadence.end())
            return it->second;

        int cadence = 1;
        for (const auto& c : *pList)
        {
            // The only gate that costs anything: NearMeets walks an index
            // rebuilt per cadence, so letting it run every frame would rebuild
            // that index every frame.
            if (!c.NearTypes.empty() && c.NearRange > 0)
            {
                cadence = 15;
                break;
            }
        }
        s_cadence.emplace(pList, cadence);
        Debug::Log("[TraitExt] trait list %p evaluated every %d frame(s)%s\n",
            static_cast<const void*>(pList), cadence,
            cadence > 1 ? " (it has a proximity gate to amortise)" : "");
        return cadence;
    }
    std::unordered_map<void*, unsigned> g_CondActive;
    // Frame each gate OPENED, per (unit, trait index). Threshold gates have a
    // value deadband; proximity and mission gates have no value to deadband, so
    // they need a TIME one. Measured: T_Swarm (3 GIs within 5 cells) produced
    // 6527 opens and 4655 closes in a single session as infantry shuffled -
    // every one of those re-applied art and wrote a log line.
    std::map<std::pair<void*, int>, int> g_GateOpenedAt;

    // Veterancy a gate overwrote, so closing the gate can put it back.
    // Keyed (unit, trait index) because several gates may touch one unit.
    struct VetSave { float Before; float Applied; };
    std::map<std::pair<void*, int>, VetSave> g_VetSaved;

    // Cosmetic re-roll RNG. Deliberately LOCAL, not ScenarioClass::Random:
    // appearance is unsynced by design, and drawing from the synced generator
    // here would perturb the stream every N frames for purely visual reasons.
    std::uint32_t g_CosmeticRng = 0x1234567u;
    std::uint32_t CosmeticRand()
    {
        g_CosmeticRng ^= g_CosmeticRng << 13;
        g_CosmeticRng ^= g_CosmeticRng >> 17;
        g_CosmeticRng ^= g_CosmeticRng << 5;
        return g_CosmeticRng;
    }

    // Defined further down with the variant-art state; declared here because
    // the logic-tick hook below is the safety net that undoes a draw swap.
    void RestorePending();

    bool ParseDouble(const char* s, double& out)
    {
        if (!s || !*s)
            return false;
        char* end = nullptr;
        const double v = std::strtod(s, &end);
        if (!end || end == s)
            return false;
        out = v;
        return true;
    }

    // One line per type+key for the whole session. These run on the per-unit
    // logic tick, so an unguarded Debug::Log here floods the log.
    void WarnOnce(const char* typeID, const char* key, const char* why)
    {
        static std::unordered_set<std::string> s_seen;
        std::string k(typeID ? typeID : "?"); k += '|'; k += key;
        if (s_seen.insert(k).second)
            Debug::Log("[TraitExt]   (instance) %s: key '%s' %s\n",
                typeID ? typeID : "?", key, why);
    }

    // Does this unit's OWNER have everything the gate asks for? Judged per
    // unit, never per type: types are shared by every house, so a type-level
    // unlock would arm the enemy from your own tech.
    bool OwnerMeets(TechnoClass* pThis, const std::vector<std::string>& req)
    {
        HouseClass* const pOwner = pThis ? pThis->Owner : nullptr;
        if (!pOwner)
            return false;

        for (const auto& id : req)
        {
            TechnoTypeClass* const pNeed = TechnoTypeClass::Find(id.c_str());
            if (!pNeed || pOwner->CountOwnedAndPresent(pNeed) <= 0)
                return false;
        }
        return true;
    }

    // Power is a HOUSE property, so this is house-wide by nature: every unit of
    // the owner flips together when the base browns out. That is what makes a
    // "powered unit" read correctly - it is the base losing power, not the unit.
    bool PowerMeets(TechnoClass* pThis, const TraitExt::ConditionalTrait& ct)
    {
        if (ct.NeedPower == TraitExt::ConditionalTrait::Power::Ignore)
            return true;

        HouseClass* const pOwner = pThis ? pThis->Owner : nullptr;
        if (!pOwner)
            return false;

        return ct.NeedPower == TraitExt::ConditionalTrait::Power::Full
            ? pOwner->HasFullPower()
            : pOwner->HasLowPower();
    }

    // The owner must have NONE of these. Requirement= cannot express "while you
    // lack X", and that is the natural way to write a penalty or a fallback form.
    bool OwnerLacks(TechnoClass* pThis, const std::vector<std::string>& forbid)
    {
        if (forbid.empty())
            return true;
        HouseClass* const pOwner = pThis ? pThis->Owner : nullptr;
        if (!pOwner)
            return false;

        for (const auto& id : forbid)
        {
            TechnoTypeClass* const pNo = TechnoTypeClass::Find(id.c_str());
            if (pNo && pOwner->CountOwnedAndPresent(pNo) > 0)
                return false;
        }
        return true;
    }

    // Country gate. A TechnoType is shared by every house, so "Americans get a
    // different Grizzly" cannot be done at type level at all - it has to be
    // judged per unit against the owner's country, exactly like Requirement=.
    bool CountryMeets(TechnoClass* pThis, const TraitExt::ConditionalTrait& ct)
    {
        if (ct.Country.empty() && ct.CountryNot.empty())
            return true;

        HouseClass* const pOwner = pThis ? pThis->Owner : nullptr;
        if (!pOwner || !pOwner->Type)
            return false;

        const char* const id = pOwner->Type->ID;

        for (const auto& no : ct.CountryNot)
            if (!_stricmp(no.c_str(), id))
                return false;

        if (ct.Country.empty())
            return true;
        for (const auto& yes : ct.Country)
            if (!_stricmp(yes.c_str(), id))
                return true;
        return false;
    }

    // Gates on the unit's OWN state rather than its owner's. Health is a percent
    // so one threshold reads the same on a 300hp tank and a 2000hp one.
    // `active` is whether this gate is ALREADY open for this unit. Threshold
    // gates use it as a deadband: a unit hovering exactly at the line would
    // otherwise flip every re-check - four times a second at a 15-frame cadence
    // - and every flip re-applies art and weapon. So the line to OPEN is the
    // author's number, and the line to CLOSE is that number plus the margin.
    bool SelfMeets(TechnoClass* pThis, const TraitExt::ConditionalTrait& ct, bool active)
    {
        TechnoTypeClass* const pType = pThis ? pThis->GetTechnoType() : nullptr;
        if (!pType)
            return false;

        const int margin = TraitExt::InstanceRandom::GateHysteresis();

        if (ct.HealthBelowPct > 0)
        {
            if (pType->Strength <= 0)
                return false;
            const int pct = pThis->Health * 100 / pType->Strength;
            const int limit = ct.HealthBelowPct + (active ? margin : 0);
            if (pct > limit)
                return false;
        }

        if (ct.HealthAbovePct >= 0)
        {
            if (pType->Strength <= 0)
                return false;
            const int pct = pThis->Health * 100 / pType->Strength;
            const int limit = ct.HealthAbovePct - (active ? margin : 0);
            if (pct < limit)
                return false;
        }

        if (!ct.Missions.empty())
        {
            // MissionClass::CurrentMission. Mission names were resolved to enum
            // values at load, checked against GeneralDefinitions.h rather than
            // guessed, so an unknown name warns there instead of silently
            // gating on the wrong mission here.
            const int cur = static_cast<int>(pThis->CurrentMission);
            bool hit = false;
            for (const int m : ct.Missions)
                if (m == cur) { hit = true; break; }
            if (!hit)
                return false;
        }

        if (ct.MinPassengers >= 0)
        {
            // Passengers lives on TechnoClass (TechnoClass.h:597), not FootClass,
            // so this needs no cast and works for buildings too.
            if (pThis->Passengers.NumPassengers < ct.MinPassengers)
                return false;
        }

        if (ct.AmmoBelow >= 0)
        {
            if (pThis->Ammo > ct.AmmoBelow)
                return false;
        }

        if (ct.MinVeterancy >= 0 || ct.MaxVeterancy >= 0)
        {
            // Rank is discrete, so no deadband applies - there is no "just
            // barely veteran" to oscillate around.
            const int rank = pThis->Veterancy.IsElite() ? 2
                : pThis->Veterancy.IsVeteran() ? 1 : 0;
            if (ct.MinVeterancy >= 0 && rank < ct.MinVeterancy)
                return false;
            if (ct.MaxVeterancy >= 0 && rank > ct.MaxVeterancy)
                return false;
        }
        return true;
    }

    void ApplyOneTrait(TechnoClass* pThis, const TraitExt::TraitDef* pDef, bool hasClone)
    {
        TechnoTypeClass* const pType = pThis->GetTechnoType();
        if (!pType)
            return;

        for (const auto& entry : pDef->Entries)
        {
            const char* key = entry.first.c_str();

            // TraitExt's own config keys, consumed at load. Not stats, and not
            // game keys — skip them here or they warn as "not numeric".
            if (!_stricmp(key, "ForceBodyFacing"))
                continue;

            double value = 0.0;
            if (!ParseDouble(entry.second.c_str(), value))
            {
                // A variant clone already carries this key, so there is nothing
                // to report - and reporting it per unit per frame buried the log.
                if (!hasClone)
                    WarnOnce(pType->ID, key, "is not numeric; instance scope supports "
                        "Health/Strength, Veterancy, Ammo only");
                continue;
            }

            if (!_stricmp(key, "Health") || !_stricmp(key, "Strength"))
            {
                int hp = static_cast<int>(value);
                if (hp < 1) hp = 1;
                if (hp > pType->Strength) hp = pType->Strength;
                pThis->Health = hp;
            }
            else if (!_stricmp(key, "Veterancy"))
            {
                pThis->Veterancy.Veterancy = static_cast<float>(value);
            }
            else if (!_stricmp(key, "Ammo"))
            {
                int ammo = static_cast<int>(value);
                if (ammo < 0) ammo = 0;
                if (ammo > pType->Ammo) ammo = pType->Ammo;
                pThis->Ammo = ammo;
            }
            else if (!_stricmp(key, "Image"))
            {
                // Handled by the variant-clone path, not here.
            }
            else
            {
                // Cost/Armor etc. live on the shared TechnoTypeClass, so they
                // cannot differ between instances. Say so instead of silently
                // doing nothing. (Image is the exception — see VariantArt.)
                if (!hasClone)
                    WarnOnce(pType->ID, key, "is TYPE-level and cannot vary per instance "
                        "- use TraitsRandomScope=Type for it");
            }
        }
    }
}

namespace
{
    // Re-checked on a cadence rather than every frame: prerequisites change
    // when a building finishes or dies, not continuously, and this runs for
    // every unit alive.
    void EvaluateConditionals(TechnoClass* pThis)
    {
        if (!TraitExt::Conditional::Any() || !pThis)
            return;

        // LOOK THE GATES UP BY THE TYPE THE UNIT WAS BUILT AS.
        //
        // The trait registry is keyed by type ID, and a CONVERTED unit reports
        // the clone's ID - so Find() missed, this function returned early, and
        // the unit fell out of gate evaluation the instant it converted. The
        // gate could then never close: conversion was a one-way door.
        //
        // Rex found it from the outside. A SquadExt escort showed up in its log
        // as "E1$C8" - our clone type - following a miner eighteen cells from
        // any barracks, while T_Sluggish had logged 2 opens and 0 closes. The
        // same bug also made the profiler look idle, because converted units
        // stopped being counted.
        TechnoTypeClass* pType = pThis->GetTechnoType();
        if (auto* const pBuiltAs = TraitExt::VariantType::OriginalType(pThis))
            pType = pBuiltAs;
        if (!pType)
            return;

        const auto* pList = TraitExt::Conditional::Find(pType->ID);
        if (!pList)
            return;

        // Proof of life for BUILDINGS specifically.
        //
        // This runs from TechnoClass::Update (0x6F9E50), and whether a building
        // reaches that at all is not something the source here can answer -
        // BuildingClass has its own AI. If a building trait does nothing, the
        // first question is whether its gate was ever evaluated, and without
        // this line "buildings never tick here" and "the payload did not land"
        // are indistinguishable.
        if (pThis->WhatAmI() == AbstractType::Building)
        {
            static bool s_bldgSeen = false;
            if (!s_bldgSeen)
            {
                s_bldgSeen = true;
                Debug::Log("[TraitExt] gate evaluation REACHED a building (%s) - "
                    "TechnoClass::Update does fire for BuildingClass\n", pType->ID);
            }
        }

        // The 15-frame cadence exists for exactly ONE gate: the proximity scan,
        // which walks objects. Every other condition on a ConditionalTrait is a
        // field read or a house counter - MinPassengers is
        // Passengers.NumPassengers, NeedPower is a house flag, Requirement is
        // CountOwnedAndPresent - and throttling those bought nothing while
        // costing up to a second of visible lag.
        //
        // Rex reported it from the outside: board a passenger into an IFV and
        // the art changes a beat later. The gate was right, the cadence was
        // answering a question nobody had asked of it.
        //
        // So the cadence is a property of the TRAIT LIST now. A list with no
        // proximity gate is evaluated every frame and reacts on the next one; a
        // list that scans keeps the old interval. Lists that run every frame
        // skip the throttle map entirely, so they do not pay a lookup and a
        // write per unit per frame for a bound that is always already met.
        const int now = Unsorted::CurrentFrame;   // also used by the dwell checks below
        const int cadence = CadenceFor(pList);
        if (cadence > 1)
        {
            const auto nit = g_NextCondCheck.find(pThis);
            if (nit != g_NextCondCheck.end() && now < nit->second)
                return;
            g_NextCondCheck[pThis] = now + cadence;
        }

        // Timed from HERE, past the cadence early-out: what matters is the
        // cost of a pass that actually runs, not of the 14 frames that skip.
        const long long profStart = TraitExt::Profile::Begin();
        struct ProfEnd
        {
            long long t;
            ~ProfEnd() { TraitExt::Profile::End(t); }
        } profEnd { profStart };

        // Read BEFORE the loop: the threshold gates need to know whether they
        // are currently open to apply their deadband.
        const unsigned was = g_CondActive.count(pThis) ? g_CondActive[pThis] : 0u;

        unsigned mask = 0;
        for (size_t i = 0; i < pList->size() && i < 32; ++i)
        {
            // Both gates must hold: "I have a Battle Lab" AND "I am standing
            // next to one of these". Either half may be absent, in which case
            // it does not constrain.
            const TraitExt::ConditionalTrait& c = (*pList)[i];
            const bool wasOpen = (was & (1u << i)) != 0;

            // Minimum dwell: once open, a gate may not close for GateDwell
            // frames. Without it a unit hovering at the edge of a radius
            // thrashes, and each flip costs an art re-assign.
            if (wasOpen)
            {
                // A CONVERTING gate gets a floor under the author's dwell
                // whether they set one or not. A draw swap that flips costs an
                // art re-assign; a conversion that flips rescales HP
                // proportionally (lossy, so it DRIFTS on every round trip),
                // rebuilds the locomotor, and re-registers the unit with its
                // house. A unit idling on a radius boundary would tear itself
                // apart at one flip per tick.
                int dwell = TraitExt::InstanceRandom::GateDwell();
                if (c.ConvertMode)
                    dwell = (std::max)(dwell, TraitExt::VariantType::DwellFloor());

                const auto oit = g_GateOpenedAt.find({ pThis, static_cast<int>(i) });
                if (oit != g_GateOpenedAt.end() && now - oit->second < dwell)
                {
                    mask |= (1u << i);
                    TraitExt::Profile::CountHeld();
                    continue;
                }
            }

            if (OwnerMeets(pThis, c.Requirement)
                && OwnerLacks(pThis, c.RequireNot)
                && TraitExt::Conditional::NearMeets(pThis, c)
                && PowerMeets(pThis, c)
                && CountryMeets(pThis, c)
                && SelfMeets(pThis, c, wasOpen))
            {
                mask |= (1u << i);
                if (!wasOpen)
                    g_GateOpenedAt[{ pThis, static_cast<int>(i) }] = now;
            }
        }

        if (mask == was)
            return;
        g_CondActive[pThis] = mask;

        // Appearance and weapon follow the gate both ways. VETERANCY now does
        // too: it is a single scalar the gate overwrote, so the old value can be
        // put back. Rex hit the old behaviour - an aura granted elite, the unit
        // drove out of range, and it stayed elite forever, which made every
        // gated stat a one-way door.
        //
        // Health and Ammo are still NOT rolled back, and that is deliberate
        // rather than laziness: gameplay moves them constantly, so restoring a
        // remembered value would fight the game rather than undo the trait.
        //
        // The restore is CONDITIONAL on the value still being the one we wrote.
        // If the unit earned a promotion while the gate was open, putting the
        // old rank back would destroy a legitimate gain, so we leave it alone.
        bool tookLook = false;
        for (size_t i = 0; i < pList->size() && i < 32; ++i)
        {
            const bool on = (mask & (1u << i)) != 0;
            const bool before = (was & (1u << i)) != 0;
            if (on == before)
                continue;

            const TraitExt::ConditionalTrait& ct = (*pList)[i];
            if (on)
            {
                TraitExt::Profile::CountOpen();
                Debug::Log("[TraitExt] (unlock) %s @%p: '%s' satisfied\n",
                    pType->ID, pThis, ct.Def->Name.c_str());

                // Remember the rank BEFORE the trait overwrites it, so closing
                // the gate can undo exactly what opening it did.
                for (const auto& e : ct.Def->Entries)
                {
                    if (_stricmp(e.first.c_str(), "Veterancy") != 0)
                        continue;
                    double want = 0.0;
                    if (!ParseDouble(e.second.c_str(), want))
                        break;
                    g_VetSaved[{ pThis, static_cast<int>(i) }] =
                        VetSave { pThis->Veterancy.Veterancy, static_cast<float>(want) };
                    break;
                }

                ApplyOneTrait(pThis, ct.Def, !ct.CloneID.empty());
                if (!ct.CloneID.empty())
                {
                    // CONVERSION SUBSUMES BOTH. Leaving the Type pointer
                    // repointed means the draw already finds the clone and
                    // GetWeapon already answers from it, so calling the two
                    // narrow mechanisms on top would be redundant - and
                    // VariantArt's own save/restore would fight the persistent
                    // pointer, putting the original type back mid-frame.
                    if (TraitExt::VariantType::WantsConvert(ct.CloneID.c_str()))
                    {
                        TraitExt::VariantType::Convert(pThis, ct.CloneID.c_str());
                    }
                    else
                    {
                        // ONLY from the trait that actually declared that kind
                        // of payload. A weapons-only clone carries an explicit
                        // Image= of its BASE art - required, or an Image-less
                        // clone loads null art and the first draw divides
                        // through HVA+8 - but stating it must not make it an
                        // art authority. Assigning art from it is what
                        // overwrote T_Loaded's Grizzly look on an IFV that also
                        // had T_YankeeOnly open.
                        if (ct.SetsArt)
                            TraitExt::VariantArt::Assign(pThis, ct.CloneID.c_str());
                        if (ct.SetsWeapon)
                            TraitExt::VariantWeapon::Assign(pThis, ct.CloneID.c_str());
                    }
                    tookLook = true;
                }
            }
            else
            {
                TraitExt::Profile::CountClose();
                Debug::Log("[TraitExt] (unlock) %s @%p: '%s' no longer satisfied\n",
                    pType->ID, pThis, ct.Def->Name.c_str());

                const auto vit = g_VetSaved.find({ pThis, static_cast<int>(i) });
                if (vit != g_VetSaved.end())
                {
                    // Only undo our own write. If the unit earned a promotion
                    // while the gate was open, the current value is no longer
                    // the one we set, and putting the old rank back would
                    // destroy a legitimate gain.
                    const float now = pThis->Veterancy.Veterancy;
                    if (std::fabs(now - vit->second.Applied) < 0.01f)
                    {
                        pThis->Veterancy.Veterancy = vit->second.Before;
                        Debug::Log("[TraitExt]   %s @%p: veterancy restored %.2f -> %.2f\n",
                            pType->ID, pThis, now, vit->second.Before);
                    }
                    else
                    {
                        Debug::Log("[TraitExt]   %s @%p: veterancy left at %.2f - it "
                            "changed since the gate opened (we set %.2f), so it was "
                            "earned, not ours to undo\n",
                            pType->ID, pThis, now, vit->second.Applied);
                    }
                    g_VetSaved.erase(vit);
                }
            }
        }

        // Gate closed and nothing else claims the look: back to the base type.
        // The weapon must follow the SAME condition — forgetting it
        // unconditionally here threw away the variant weapon that was just
        // assigned a few lines above, so an unlocked unit changed its image
        // and kept firing its old primary.
        if (!tookLook && mask == 0)
        {
            TraitExt::VariantArt::Forget(pThis);
            TraitExt::VariantWeapon::Forget(pThis);
        }

        // Reconcile the PERSISTENT conversion against whatever is still open.
        // This cannot be folded into the per-gate loop above: with two
        // converting gates on one unit, closing the second would otherwise
        // leave it wearing the closed gate's clone, because the loop only ever
        // sees the gate that changed. Deciding from the whole surviving mask
        // instead makes the state a function of what is true NOW.
        //
        // Lowest index wins when several are open. That is declaration order,
        // which is identical on every client - it has to be, or two machines
        // would convert the same unit to different types and desync.
        const char* wantClone = nullptr;
        for (size_t i = 0; i < pList->size() && i < 32; ++i)
        {
            if ((mask & (1u << i)) == 0)
                continue;
            const TraitExt::ConditionalTrait& c = (*pList)[i];
            if (c.ConvertMode)
            {
                wantClone = c.CloneID.c_str();
                break;
            }
        }

        if (wantClone)
        {
            // A no-op when the unit already wears it: Repoint refuses when the
            // from and to types are the same, before touching anything.
            TraitExt::VariantType::Convert(pThis, wantClone);
        }
        else if (TraitExt::VariantType::IsConverted(pThis))
        {
            // Put the pointer BACK rather than merely forgetting it. The two
            // Forget calls above drop a draw-time swap that is re-applied
            // every tick anyway; a conversion is the unit's actual state until
            // something undoes it. Restore runs the fix-ups in reverse - HP
            // rescaled to the original maximum, house tracking moved back,
            // locomotor rebuilt if it differs.
            TraitExt::VariantType::Restore(pThis);
        }
    }
}

namespace
{
    // splitmix32 over (match salt, unit UniqueID, step). Factored out of the
    // Update hook so the LIMIT check can replay a unit's draw instead of
    // storing what it drew - see TraitLimit::Eligible for why that matters.
    unsigned UnitRand(unsigned uid, unsigned step)
    {
        unsigned x = TraitExt::InstanceRandom::Salt()
            ^ (uid * 0x9E3779B9u) ^ (step * 0x85EBCA6Bu);
        x ^= x >> 16; x *= 0x7FEB352Du;
        x ^= x >> 15; x *= 0x846CA68Bu;
        x ^= x >> 16;
        return x;
    }

    // How many traits this unit draws, and the identity permutation the picks
    // shuffle. Pure in (salt, uid, pool).
    int DrawPool(unsigned uid, const TraitExt::InstancePool* pPool, std::vector<int>& idx)
    {
        const int poolN = static_cast<int>(pPool->Traits.size());
        idx.resize(static_cast<size_t>(poolN));
        for (int i = 0; i < poolN; ++i)
            idx[static_cast<size_t>(i)] = i;

        const int span = pPool->CountMax - pPool->CountMin + 1;
        return (span > 1)
            ? pPool->CountMin + static_cast<int>(UnitRand(uid, 0) % static_cast<unsigned>(span))
            : pPool->CountMin;
    }

    // One weighted pick over the not-yet-taken indices, from the same pure
    // generator so every client resolves the same unit the same way.
    //
    // `ok` excludes a candidate ONLY when that candidate asked to be
    // redistributed. A forfeiting candidate stays in the ladder and keeps its
    // share of the odds - that is the whole difference between the two modes,
    // and dropping it here instead would silently turn forfeit into
    // redistribute.
    int ReweightPick(unsigned uid, const TraitExt::InstancePool* pPool,
        const std::vector<int>& idx, int i, int poolN, const std::vector<char>& ok)
    {
        const auto inLadder = [&](int k) -> bool
        {
            const TraitExt::TraitDef* const pDef = pPool->Traits[idx[static_cast<size_t>(k)]];
            if (ok[static_cast<size_t>(idx[static_cast<size_t>(k)])])
                return true;
            return !pDef->LimitRedistribute;
        };

        if (!pPool->CumWeight.empty())
        {
            int total = 0;
            for (int k = i; k < poolN; ++k)
                if (inLadder(k))
                    total += pPool->Traits[idx[static_cast<size_t>(k)]]->Weight;

            // Everything left asked to be redistributed and everything left is
            // spent. There is nothing eligible to land on, so keep the
            // unfiltered pick and let the forfeit branch report it.
            if (total <= 0)
                return i;

            int roll = static_cast<int>(UnitRand(uid, 1u + static_cast<unsigned>(i))
                % static_cast<unsigned>(total));
            for (int k = i; k < poolN; ++k)
            {
                if (!inLadder(k))
                    continue;
                roll -= pPool->Traits[idx[static_cast<size_t>(k)]]->Weight;
                if (roll < 0)
                    return k;
            }
            return i;
        }

        return i + static_cast<int>(UnitRand(uid, 1u + static_cast<unsigned>(i))
            % static_cast<unsigned>(poolN - i));
    }
}

namespace TraitExt
{
    namespace TraitLimit
    {
        bool DrawIncludes(::TechnoClass* pThis, const TraitDef* pDef)
        {
            if (!pThis || !pDef)
                return false;

            // The unit's ORIGINAL type owns the pool. A converted unit reports
            // the clone's id, which is how a per-type lookup silently stops
            // matching - the one-way-door bug this codebase has already paid
            // for once.
            TechnoTypeClass* pType = pThis->GetTechnoType();
            if (auto* const pBuiltAs = VariantType::OriginalType(pThis))
                pType = pBuiltAs;
            if (!pType)
                return false;

            const InstancePool* const pPool = InstanceRandom::Find(pType->ID);
            if (!pPool)
                return false;

            // The RAW draw, with every candidate eligible. It must not consult
            // Eligible(), or the question "who drew this" would depend on who
            // was granted it, which depends on who drew it.
            const int poolN = static_cast<int>(pPool->Traits.size());
            const std::vector<char> allOk(static_cast<size_t>(poolN), 1);
            std::vector<int> idx;
            const int count = DrawPool(pThis->UniqueID, pPool, idx);

            for (int i = 0; i < count && i < poolN; ++i)
            {
                const int j = ReweightPick(pThis->UniqueID, pPool, idx, i, poolN, allOk);
                const int tmp = idx[static_cast<size_t>(i)];
                idx[static_cast<size_t>(i)] = idx[static_cast<size_t>(j)];
                idx[static_cast<size_t>(j)] = tmp;
                if (pPool->Traits[idx[static_cast<size_t>(i)]] == pDef)
                    return true;
            }
            return false;
        }

        bool Eligible(::TechnoClass* pThis, const TraitDef* pDef)
        {
            if (!pDef || !pDef->HasLimit)
                return true;        // no limit declared
            if (pDef->BuildLimit <= 0)
                return false;       // 0 = parked: in the pool, never drawn
            if (!pThis || !pThis->Owner)
                return true;

            // Count the owner's LIVING units that drew this trait and were
            // created before this one. Strictly lower UniqueID, so the order is
            // creation order rather than tick order and every client agrees.
            int ahead = 0;
            for (int i = 0; i < ::TechnoClass::Array.Count; ++i)
            {
                ::TechnoClass* const pOther = ::TechnoClass::Array.GetItem(i);
                if (!pOther || pOther == pThis)
                    continue;
                if (pOther->Owner != pThis->Owner)
                    continue;       // per house, like a TechnoType's BuildLimit
                if (!pOther->IsAlive || pOther->InLimbo)
                    continue;
                if (pOther->UniqueID >= pThis->UniqueID)
                    continue;
                if (!DrawIncludes(pOther, pDef))
                    continue;
                if (++ahead >= pDef->BuildLimit)
                    return false;
            }
            return true;
        }
    }
}

DEFINE_HOOK(0x6F9E50, TechnoClass_Update_InstanceRandom, 0x5)
{
    GET(TechnoClass*, pThis, ECX);

    // Logic tick is the safety net for the draw-time Type swap: gameplay must
    // never run against a clone type.
    RestorePending();

    TraitExt::Profile::Tick();

    if (!pThis)
        return 0;

    // Conditionals are evaluated from this same tick, so the early-out MUST
    // consider them. It used to test instance pools alone, which meant that
    // retiring the last random pool silently killed EVERY gate - nine tests
    // failed at once with all nine correctly registered, because nothing ever
    // reached the evaluator. Pools and gates are independent features and the
    // guard has to name both.
    const bool anyPool = TraitExt::InstanceRandom::Any();
    const bool anyGate = TraitExt::Conditional::Any();
    if (!anyPool && !anyGate)
        return 0;

    // No pools at all: gates are the only work here.
    if (!anyPool)
    {
        EvaluateConditionals(pThis);
        return 0;
    }

    // Periodic LOOK re-roll, if the pool asked for one. Appearance only: a
    // unit that silently changed armour or veterancy mid-fight would be a
    // gameplay surprise, and those are synced state. This is purely what the
    // draw hook reads, so an unsynced local RNG is correct here.
    if (g_Seen.count(pThis))
    {
        // Same keyed-by-type-ID trap as the gate lookup: a converted unit
        // reports the clone's ID, so its pool would not be found and the
        // periodic re-roll would quietly stop.
        TechnoTypeClass* pT = pThis->GetTechnoType();
        if (auto* const pBuiltAs = TraitExt::VariantType::OriginalType(pThis))
            pT = pBuiltAs;
        const TraitExt::InstancePool* const pP =
            pT ? TraitExt::InstanceRandom::Find(pT->ID) : nullptr;

        if (pP && pP->RerollMin > 0 && !pP->CloneIDs.empty())
        {
            // Draw a fresh delay each time, so units that spawned together do
            // not morph in lockstep.
            auto nextDelay = [&]() -> int
            {
                const int span = pP->RerollMax - pP->RerollMin + 1;
                return pP->RerollMin + (span > 1
                    ? static_cast<int>(CosmeticRand() % static_cast<std::uint32_t>(span))
                    : 0);
            };

            const int now = Unsorted::CurrentFrame;
            const auto nit = g_NextReroll.find(pThis);
            if (nit == g_NextReroll.end())
            {
                g_NextReroll[pThis] = now + nextDelay();
            }
            else if (now >= nit->second)
            {
                nit->second = now + nextDelay();

                // Only pick among pooled traits that actually have a look.
                const int n = static_cast<int>(pP->CloneIDs.size());
                for (int tries = 0; tries < n; ++tries)
                {
                    const int pick = static_cast<int>(CosmeticRand() % static_cast<std::uint32_t>(n));
                    if (!pP->CloneIDs[pick].empty())
                    {
                        // Morphing must move the WEAPON too, or a unit that
                        // looks like a Prism Tank keeps firing shells.
                        TraitExt::VariantArt::Assign(pThis, pP->CloneIDs[pick].c_str());
                        TraitExt::VariantWeapon::Assign(pThis, pP->CloneIDs[pick].c_str());
                        break;
                    }
                }
            }
        }
        EvaluateConditionals(pThis);
        return 0;
    }

    TechnoTypeClass* pType = pThis->GetTechnoType();
    if (auto* const pBuiltAs = TraitExt::VariantType::OriginalType(pThis))
        pType = pBuiltAs;      // see EvaluateConditionals for why
    if (!pType)
        return 0;

    EvaluateConditionals(pThis);

    const TraitExt::InstancePool* pPool = TraitExt::InstanceRandom::Find(pType->ID);
    if (!pPool)
        return 0;

    g_Seen.insert(pThis);

    ScenarioClass* const pScen = ScenarioClass::Instance;
    if (!pScen)
        return 0;

    // The draw is a PURE FUNCTION of (match salt, this unit's UniqueID) rather
    // than a sequential pull from ScenarioClass::Random. Three reasons, in
    // order of how much they matter:
    //
    //  1. SYNC. A sequential pull is only identical across clients if every
    //     client ticks the same units in the same order. UniqueID comes from a
    //     synced creation counter, so this depends on CREATION order instead -
    //     a weaker and much more defensible assumption.
    //  2. It no longer PERTURBS the synced stream. Pulling from
    //     ScenarioClass::Random shifted every later vanilla draw, so the game
    //     played differently with the DLL loaded than without it, even when no
    //     trait did anything.
    //  3. SAVE/LOAD and REPRODUCIBILITY. UniqueID is saved with the object, so
    //     a unit draws the same variant after a reload instead of silently
    //     re-rolling - and a given match is repeatable for testing.
    std::vector<int> idx;
    const int count = DrawPool(pThis->UniqueID, pPool, idx);
    const int poolN = static_cast<int>(pPool->Traits.size());

    // Which pooled traits may this unit actually be granted? Computed ONCE per
    // draw: Eligible() walks the owner's units, so asking it inside the weight
    // ladder would turn one walk into one per candidate per slot.
    std::vector<char> ok(static_cast<size_t>(poolN), 1);
    for (int k = 0; k < poolN; ++k)
        ok[static_cast<size_t>(k)] =
            TraitExt::TraitLimit::Eligible(pThis, pPool->Traits[k]) ? 1 : 0;

    for (int i = 0; i < count && i < poolN; ++i)
    {
        // REDISTRIBUTE pulls a spent trait out of the ladder, so the roll lands
        // on something still eligible. FORFEIT leaves it in and the draw simply
        // yields nothing when it wins - which is why the two produce visibly
        // different pools rather than the same pool at different odds.
        int j = ReweightPick(pThis->UniqueID, pPool, idx, i, poolN, ok);
        const int tmp = idx[i]; idx[i] = idx[j]; idx[j] = tmp;

        const int chosen = idx[i];
        const TraitExt::TraitDef* pDef = pPool->Traits[chosen];

        // FORFEIT. The trait was drawn and its limit is spent, so this unit
        // comes out plain. Logged, because "the hero never showed up" and "the
        // hero slot was already taken" look identical in game and only one of
        // them is a bug.
        if (!ok[static_cast<size_t>(chosen)])
        {
            Debug::Log("[TraitExt] (instance) %s @%p drew '%s' but its TraitBuildLimit=%d "
                "is spent - forfeited, the unit stays plain\n",
                pType->ID, pThis, pDef->Name.c_str(), pDef->BuildLimit);
            continue;
        }

        // A variant clone carries this trait's TYPE-level keys (Image, Cost,
        // Armor...), so the per-instance pass must not complain about them.
        const bool hasClone = chosen < static_cast<int>(pPool->CloneIDs.size())
            && !pPool->CloneIDs[chosen].empty();

        Debug::Log("[TraitExt] (instance) %s @%p drew '%s'\n",
            pType->ID, pThis, pDef->Name.c_str());
        ApplyOneTrait(pThis, pDef, hasClone);

        if (hasClone)
        {
            // BOTH, or a weapons-only variant is drawn and never armed. This is
            // the unit's FIRST draw; the morph re-roll and the gated path
            // already did both, so this was the one path still art-only.
            TraitExt::VariantArt::Assign(pThis, pPool->CloneIDs[chosen].c_str());
            TraitExt::VariantWeapon::Assign(pThis, pPool->CloneIDs[chosen].c_str());
        }
    }

    return 0;
}

// STOLEN SIZE MUST BE 0x5. The prologue is
//   6F4500 51      push ecx
//   6F4501 53      push ebx
//   6F4502 56      push esi
//   6F4503 8B F1   mov esi,ecx     <- cumulative exactly 5
//   6F4505 33 DB   xor ebx,ebx
// Declaring 0x6 splits `33 DB` and leaves a dangling `DB` byte, corrupting the
// instruction stream and sending execution to a wild address. That is what
// caused three reproducible C0000005 crashes at 0x09C00126 (an address in no
// module at all). All four frameworks declare 0x5 here for this reason.
namespace
{
    // unit -> the clone type it should be DRAWN as.
    // g_Variant is read by NeedsBodyFacing, which PerfExt calls through
    // TraitExt_TargetCheckWrites and which the GetFireError hook also reaches.
    // Both of those run on the GAME THREAD under lane 3 - the export is called
    // from WalkStart, not from a worker - so this map has no cross-thread
    // exposure at all and needs no lock.
    //
    // An earlier version of this comment claimed worker-thread reads here. That
    // was wrong (corrected by the PerfExt session 2026-11-09) and it mattered,
    // because it would have had the next reader guarding a map that is only
    // ever touched from one thread. g_VariantWeapon in TraitEngine.cpp is the
    // genuinely worker-read one; see its note for the invariant there.
    std::unordered_map<void*, UnitTypeClass*> g_Variant;
    std::unordered_map<void*, InfantryTypeClass*> g_VariantInf;
    // clone type -> must aim with the body instead of a turret.
    std::unordered_map<void*, bool> g_BodyFacing;
    std::unordered_set<std::string> g_BodyFacingIDs;
    bool g_VariantEnabled = true;

    // Exactly one unit may be mid-swap at a time; draws are sequential, so the
    // next draw (or the logic tick) restores the previous one. Keeping the
    // window this small is what stops house counts / build limits / prereqs
    // from ever seeing a clone.
    UnitClass* g_Swapped = nullptr;
    UnitTypeClass* g_SwappedOriginal = nullptr;
    int g_SwappedTurretNumber = 0;
    bool g_SwappedTurretFixed = false;

    // Infantry keep their OWN pending-restore state and their own map. Type is
    // InfantryTypeClass* there, not UnitTypeClass*, so sharing one map would
    // mean casting a pointer whose real class we only know by context - the
    // kind of cast that works right up until a clone is registered in the
    // other list.
    InfantryClass* g_SwappedInf = nullptr;
    InfantryTypeClass* g_SwappedInfOriginal = nullptr;

    void RestorePending()
    {
        if (g_Swapped && g_SwappedOriginal)
        {
            g_Swapped->Type = g_SwappedOriginal;
            if (g_SwappedTurretFixed)
                g_Swapped->CurrentTurretNumber = g_SwappedTurretNumber;
        }
        g_Swapped = nullptr;
        g_SwappedOriginal = nullptr;
        g_SwappedTurretFixed = false;

        if (g_SwappedInf && g_SwappedInfOriginal)
            g_SwappedInf->Type = g_SwappedInfOriginal;
        g_SwappedInf = nullptr;
        g_SwappedInfOriginal = nullptr;
    }
}

namespace TraitExt
{
    namespace VariantArt
    {
        void Assign(::TechnoClass* pThis, const char* cloneID)
        {
            if (!pThis || !cloneID || !*cloneID)
                return;

            auto* const pClone = UnitTypeClass::Find(cloneID);
            if (pClone)
            {
                g_Variant[pThis] = pClone;
            }
            else if (auto* const pInf = InfantryTypeClass::Find(cloneID))
            {
                g_VariantInf[pThis] = pInf;
            }
            else
            {
                // Logged once per clone id: means the synthesised section never
                // became a real type (not registered in a list the engine
                // reads, or written too late to be parsed).
                static std::unordered_set<std::string> s_warned;
                if (s_warned.insert(cloneID).second)
                {
                    Debug::Log("[TraitExt] WARN variant type '%s' does not exist as a "
                        "UnitType - the clone section was not turned into a type\n", cloneID);
                }
            }
        }

        void Forget(::TechnoClass* pThis)
        {
            if (g_Swapped == static_cast<void*>(pThis)
                || g_SwappedInf == static_cast<void*>(pThis))
                RestorePending();
            g_Variant.erase(pThis);
            g_VariantInf.erase(pThis);
        }

        void SetForceBodyFacing(const std::string& cloneID, bool on)
        {
            if (on)
                g_BodyFacingIDs.insert(cloneID);
            else
                g_BodyFacingIDs.erase(cloneID);
        }

        bool NeedsBodyFacing(::TechnoClass* pThis)
        {
            if (!pThis || g_BodyFacingIDs.empty())
                return false;
            const auto it = g_Variant.find(pThis);
            if (it == g_Variant.end() || !it->second)
                return false;
            return g_BodyFacingIDs.count(it->second->ID) != 0;
        }

        bool Enabled() { return g_VariantEnabled; }
        void SetEnabled(bool on) { g_VariantEnabled = on; }
        bool Any() { return !g_Variant.empty() || !g_VariantInf.empty(); }
    }

    void ApplyInstanceTraits(::TechnoClass* pThis,
        const std::vector<const TraitDef*>& traits, const char* reason)
    {
        if (!pThis)
            return;
        TechnoTypeClass* const pType = pThis->GetTechnoType();
        for (const TraitDef* pDef : traits)
        {
            Debug::Log("[TraitExt] (%s) %s @%p applying '%s'\n",
                reason, pType ? pType->ID : "?", pThis, pDef->Name.c_str());
            ApplyOneTrait(pThis, pDef, false);
        }
    }
}

// Spy infiltration -> force traits onto the infiltrated BUILDING INSTANCE.
//
// ENCYCLOPEDIA-CHECKED (encyclopedia/Spy-Infiltration.md, registry/hooks.csv):
// 0x4571E0 is BuildingClass::Infiltrate. ECX = the entered BuildingClass*,
// [ESP+0x4] = the infiltrator's HouseClass*. Antares/Ares wrap the whole
// function and return 0x4575A2 when their dispatch consumes the event; Syringe
// still runs every registered handler, so an observer here is live regardless
// of load order. Three other consumers already sit on this address (Antares,
// IntelExt, AcademyExt).
//
//   *** THIS HANDLER MUST ALWAYS RETURN 0. ***
//
// Returning a jump target would contend with Antares for control of the site
// and let load order decide whose spy effects run at all. Stolen size is 0x5,
// matching every other consumer — a different size at a shared address can
// overlap a neighbouring patch and corrupt its JMP displacement.
//
// Only instance-level keys are applied, so buildability is untouched and the
// sidebar repaint the page warns about is not required here.
DEFINE_HOOK(0x4571E0, BuildingClass_Infiltrate_TraitExt, 0x5)
{
    GET(BuildingClass*, pVictim, ECX);
    GET_STACK(HouseClass*, pEnterer, 0x4);

    if (!pVictim || !pEnterer || !TraitExt::SpyTraits::Any())
        return 0;

    BuildingTypeClass* const pType = pVictim->Type;
    if (!pType)
        return 0;

    if (const auto* pList = TraitExt::SpyTraits::Find(pType->ID))
        TraitExt::ApplyInstanceTraits(pVictim, *pList, "spy");

    return 0;
}

// Per-unit variant art, rendering only.
//
// Hooked at UnitClass::DrawAsVXL (0x73B470) and DrawAsSHP (0x73C5F0) — YRpp:
// "main drawing functions - Draw() calls one of these". These are the top-level
// per-type draws; hooking the lower-level UnitClass::DrawObject (0x73B140)
// instead was verified in game to be TOO LATE: the swap happened but the art had
// already been resolved, so the unit still rendered as its base type.
//
// Boundaries verified — both start with `81 EC imm32` (6 bytes), so the steal
// MUST be 0x6; a 5-byte steal would split that instruction. Neither address is
// hooked by any framework. ECX = UnitClass*.
//
// Image lives on ObjectTypeClass (shared by the whole type), so a per-unit look
// needs a genuinely different type. Type points at the synthesised clone only
// for the draw and is restored right after, which is why gameplay never sees it.
// The restore runs at the next draw and again on the logic tick, so a missed one
// self-corrects within a frame instead of persisting.
namespace
{
    void SwapForDraw(UnitClass* pThis)
    {
        RestorePending();

        if (!g_VariantEnabled || g_Variant.empty() || !pThis)
            return;

        const auto it = g_Variant.find(pThis);
        if (it == g_Variant.end() || !it->second || pThis->Type == it->second)
            return;

        static bool s_loggedFirst = false;
        if (!s_loggedFirst)
        {
            s_loggedFirst = true;
            Debug::Log("[TraitExt] variant art ACTIVE: first draw swap %s -> %s\n",
                pThis->Type ? pThis->Type->ID : "?", it->second->ID);
        }

        // NEVER swap in a type with no loaded voxel. DrawAsVXL divides through
        // [HVA+8], so a null HVA is not a missing-art no-op - it is an integer
        // divide fault that takes the game down on the unit's first frame.
        // A variant clone whose Image resolves to nothing (or to its own
        // synthesised ID, which is never a real art section) lands here.
        // Refusing the swap costs the variant its look and keeps the match
        // alive, which is the right trade every time.
        if (!it->second->MainVoxel.HVA)
        {
            static std::unordered_set<const void*> s_warned;
            if (s_warned.insert(it->second).second)
                Debug::Log("[TraitExt] WARN variant '%s' has no loaded voxel art "
                    "(Image= names a section with no .vxl/.hva) - refusing the draw "
                    "swap; the unit keeps its own look. Drawing it would divide by a "
                    "null HVA and crash.\n", it->second->ID);
            return;
        }

        g_Swapped = pThis;
        g_SwappedOriginal = pThis->Type;
        pThis->Type = it->second;

        // CurrentTurretNumber is a PER-INSTANCE index into the type's turret
        // voxels, and it was set while this unit was still its base type. Borrow
        // a multi-turret art donor (the Prism Tank is TurretCount=4) and that
        // index is meaningless or -1, which silently kills the turret draw on
        // BOTH paths: Phobos returns early for idx<0, and Antares indexes
        // ChargerTurrets[-1]. PayloadExt documents the same failure
        // ("invisible until the unit first fires"), so clamp it into range for
        // the borrowed type and put the original back afterwards.
        const int turrets = it->second->TurretCount;
        if (turrets > 0
            && (pThis->CurrentTurretNumber < 0 || pThis->CurrentTurretNumber >= turrets))
        {
            g_SwappedTurretNumber = pThis->CurrentTurretNumber;
            g_SwappedTurretFixed = true;
            pThis->CurrentTurretNumber = 0;

            static bool s_loggedTurret = false;
            if (!s_loggedTurret)
            {
                s_loggedTurret = true;
                Debug::Log("[TraitExt] variant turret index repaired: %d -> 0 "
                    "(borrowed type %s has TurretCount=%d)\n",
                    g_SwappedTurretNumber, it->second->ID, turrets);
            }
        }
    }
}

// Per-unit art for INFANTRY. The vehicle path swaps Type around DrawAsVXL /
// DrawAsSHP; infantry draw through their own function, so the same trick needs
// its own seat.
//
// 0x518F90 = InfantryClass::DrawIt. Per the Hook Encyclopedia registry NOTHING
// hooks this entry (Phobos/Kratos take points INSIDE it - 0x518FBC, 0x518FC8,
// 0x519168, 0x51933B, 0x51946D, 0x5194EF - none of which overlap an entry
// steal). Boundary from objdump of gamemd.exe:
//   518F90  83 EC 44        sub esp,0x44        (3)
//   518F93  8B 44 24 48     mov eax,[esp+0x48]  (4)
// so the only clean steal is 0x7. A 5-byte steal splits that mov and leaves a
// dangling tail - the same mis-sizing that crashed the DTOR hook at 0x6F4500.
//
// NOTE there is deliberately NO voxel guard here. Infantry are SHP, so
// MainVoxel.HVA is null for every one of them; the vehicle path's null-HVA
// check would refuse every infantry swap.
DEFINE_HOOK(0x518F90, InfantryClass_DrawIt_VariantArt, 0x7)
{
    RestorePending();

    if (!g_VariantEnabled || g_VariantInf.empty())
        return 0;

    GET(InfantryClass*, pThis, ECX);
    if (!pThis)
        return 0;

    const auto it = g_VariantInf.find(pThis);
    if (it == g_VariantInf.end() || !it->second || pThis->Type == it->second)
        return 0;

    static bool s_logged = false;
    if (!s_logged)
    {
        s_logged = true;
        Debug::Log("[TraitExt] infantry variant art ACTIVE: first draw swap %s -> %s\n",
            pThis->Type ? pThis->Type->ID : "?", it->second->ID);
    }

    g_SwappedInf = pThis;
    g_SwappedInfOriginal = pThis->Type;
    pThis->Type = it->second;
    return 0;
}

DEFINE_HOOK(0x73B470, UnitClass_DrawAsVXL_VariantArt, 0x6)
{
    GET(UnitClass*, pThis, ECX);
    SwapForDraw(pThis);
    return 0;
}

DEFINE_HOOK(0x73C5F0, UnitClass_DrawAsSHP_VariantArt, 0x6)
{
    GET(UnitClass*, pThis, ECX);
    SwapForDraw(pThis);
    return 0;
}

// For PerfExt, which runs target checks (and so UnitClass::GetFireError)
// ahead of time and may run them on several threads: 1 if the ForceBodyFacing
// hook below can turn this scanner, so its target checks must stay serial (the
// last one would win). Same condition as the hook, which runs for units only.
extern "C" __declspec(dllexport) int __cdecl TraitExt_TargetCheckWrites(::TechnoClass* pScanner)
{
    return pScanner && pScanner->WhatAmI() == AbstractType::Unit
        && TraitExt::VariantArt::NeedsBodyFacing(pScanner) ? 1 : 0;
}

// ForceBodyFacing — make a variant aim with its hull instead of a turret.
//
// A variant only LOOKS turretless: gameplay still sees the base type (we swap
// Type for the draw only), so a Tank-Destroyer-looking Grizzly still fires in
// any direction. This restores the expected behaviour — rotate the hull first,
// the way TNKD does and MTNK does not.
//
// 0x740FD0 = UnitClass::GetFireError, UNHOOKED by any framework. Boundary
// verified: 83 EC 0C / 53 / 55 is exactly 5 bytes. ECX = this, stack +0x4 =
// target.
//
// Returning a value needs a flow-replacing jump, and every epilogue in this
// function overwrites EAX with its own constant. Hooking the ENTRY sidesteps
// that: nothing has been pushed yet, so ESP already points at the return
// address and a bare `ret 0xc` at 0x74102A returns correctly with no stack
// fixup at all.
//
// The turret facing (SecondaryFacing) is already aimed at the target, so it
// doubles as "the direction we want" without recomputing target geometry.
DEFINE_HOOK(0x740FD0, UnitClass_GetFireError_ForceBodyFacing, 0x5)
{
    enum { RetFacing = 0x74102A };   // bare `ret 0xc`

    GET(UnitClass*, pThis, ECX);
    GET_STACK(AbstractClass*, pTarget, 0x4);

    if (!pThis || !pTarget || !TraitExt::VariantArt::NeedsBodyFacing(pThis))
        return 0;

    // Aim at the TARGET, not at the turret.
    //
    // Comparing the hull against SecondaryFacing looked right but failed for the
    // first orders after a unit had been idle: a parked tank has hull and turret
    // already aligned, so the difference was ~0 and the check passed even though
    // the target was off to one side. Once the turret began tracking, the two
    // diverged and it started working — exactly the "only the first few orders"
    // symptom. The target's own direction has no such warm-up.
    const CoordStruct here = pThis->GetCoords();
    const CoordStruct there = pTarget->GetCoords();

    const double dx = static_cast<double>(there.X - here.X);
    const double dy = static_cast<double>(there.Y - here.Y);
    if (dx == 0.0 && dy == 0.0)
        return 0;

    // Game Y grows southward, hence the negation before atan2.
    const DirStruct want { std::atan2(-dy, dx) };

    const int body = static_cast<int>(pThis->PrimaryFacing.Current().Raw);
    const int aim = static_cast<int>(want.Raw);

    int diff = body - aim;
    if (diff < 0) diff = -diff;
    if (diff > 32768) diff = 65536 - diff;      // wrap the short way round

    // ~11 degrees of slack, matching how forgiving vanilla hull aiming feels.
    if (diff <= 2048)
        return 0;

    // Point the hull at the target so it actually turns, then report FACING so
    // the engine holds fire until it has.
    pThis->PrimaryFacing.SetDesired(want);

    static bool s_logged = false;
    if (!s_logged)
    {
        s_logged = true;
        Debug::Log("[TraitExt] ForceBodyFacing active: holding fire while hull turns "
            "(body=%d aim=%d diff=%d)\n", body, aim, diff);
    }

    R->EAX(static_cast<int>(FireError::FACING));
    return RetFacing;
}

// GetWeapon's log-once probes. PerfExt may run target checks, and so
// GetWeapon, on several threads at once, so the probes' flags and sets go
// through one lock. So does the log itself: Debug::Log formats into a shared
// buffer. Each probe logs only the first time, so after that it costs a
// shared lock (sets) or a load (flags).
namespace
{
    SRWLOCK g_GetWeaponLogLock = SRWLOCK_INIT;

    template <typename Log>
    void LogOnce(std::atomic<bool>& done, Log log)
    {
        if (done.load(std::memory_order_acquire))
            return;
        AcquireSRWLockExclusive(&g_GetWeaponLogLock);
        if (!done.load(std::memory_order_relaxed))
        {
            done.store(true, std::memory_order_release);
            log();
        }
        ReleaseSRWLockExclusive(&g_GetWeaponLogLock);
    }

    template <typename Log>
    void LogOnce(std::unordered_set<const void*>& seen, const void* key, Log log)
    {
        AcquireSRWLockShared(&g_GetWeaponLogLock);
        const bool known = seen.count(key) != 0;
        ReleaseSRWLockShared(&g_GetWeaponLogLock);
        if (known)
            return;
        AcquireSRWLockExclusive(&g_GetWeaponLogLock);
        if (seen.insert(key).second)
            log();
        ReleaseSRWLockExclusive(&g_GetWeaponLogLock);
    }
}

// Per-unit WEAPONS.
//
// 0x70E140 = TechnoClass::GetWeapon(int). Crucially this takes the INSTANCE
// (ECX), not the type — which is exactly why weapons can vary per unit while
// Cost and Armor cannot: those are only ever asked of the shared type.
//
// Boundary verified: 56 / 57 / 8B 7C 24 0C is exactly 6 bytes. In the RELEASE
// channel nothing hooks it (only Phobos PR#1168, which is not in this build).
//
// Returning a value needs a flow-replacing jump, and the epilogues pop first,
// so we hook the ENTRY: nothing is pushed yet, ESP already points at the return
// address, and 0x70E151 is a bare `ret 4`. Same trick as GetFireError.
//
// SYNC: the variant that selects the weapon was drawn from ScenarioClass::Random
// (the synced generator), so every client resolves the same weapon for the same
// unit. This is game logic, not cosmetics — it must not use the local RNG.
DEFINE_HOOK(0x70E140, TechnoClass_GetWeapon_Variant, 0x6)
{
    enum { RetWeapon = 0x70E151 };   // bare `ret 4`

    // Proof-of-life BEFORE any gating. "variant weapon ACTIVE" never appearing
    // could mean the map is empty, the lookup missed, the slot was empty — or
    // that the game simply does not route weapon selection through this
    // address, in which case the whole seam is wrong. Those need different
    // fixes, and only an ungated entry log tells them apart.
    {
        static std::atomic<bool> s_reached { false };
        LogOnce(s_reached, [] {
            Debug::Log("[TraitExt] GetWeapon hook REACHED (0x70E140 is on a live path)\n");
        });
    }

    if (!TraitExt::VariantWeapon::Enabled())
        return 0;

    if (!TraitExt::VariantWeapon::Any())
    {
        static std::atomic<bool> s_empty { false };
        LogOnce(s_empty, [] {
            Debug::Log("[TraitExt] GetWeapon: no unit has a variant weapon assigned yet\n");
        });
        return 0;
    }

    GET(TechnoClass*, pThis, ECX);
    GET_STACK(int, index, 0x4);

    if (!pThis || index < 0 || index >= TechnoTypeClass::MaxWeapons)
        return 0;

    TechnoTypeClass* const pVariant = TraitExt::VariantWeapon::For(pThis);
    if (!pVariant)
        return 0;

    // Keyed PER VARIANT TYPE, not a single global bool. A one-shot global
    // probe only ever reports the first type that happens to hit it: MTNK
    // matched first and made every IFV match invisible, so the log could not
    // answer "did the FV variant engage" at all.
    {
        static std::unordered_set<const void*> s_matched;
        LogOnce(s_matched, pVariant, [&] {
            Debug::Log("[TraitExt] GetWeapon: '%s' matched a variant, slot %d\n",
                pVariant->ID, index);
        });
    }

    // ForceWeapon: does this variant's own gun beat the slot the engine asked
    // for? It matters because a Gunner unit picks its slot by PASSENGER — so an
    // IFV carrying a variant weapon reverts to the passenger's gun the instant
    // anyone boards, since that slot is one the clone merely INHERITED rather
    // than one the trait declared. With ForceWeapon=yes we answer from the
    // variant's own declared slot instead; with it off, the passenger wins and
    // the vanilla gunner behaviour is untouched.
    int use = index;
    if (TraitExt::VariantWeapon::Force(pVariant->ID)
        && !TraitExt::VariantWeapon::SlotDeclared(pVariant->ID, index))
    {
        const int own = TraitExt::VariantWeapon::FirstDeclaredSlot(pVariant->ID);
        if (own >= 0 && own != index)
        {
            use = own;
            static std::unordered_set<const void*> s_forced;
            LogOnce(s_forced, pVariant, [&] {
                Debug::Log("[TraitExt] GetWeapon: '%s' ForceWeapon=yes, answering slot "
                    "%d from its own declared slot %d\n", pVariant->ID, index, own);
            });
        }
    }

    // Mirror vanilla's elite selection, just off the variant's arrays.
    const bool elite = pThis->Veterancy.IsElite();
    WeaponStruct* pWeapon = elite ? &pVariant->EliteWeapon[use]
                                  : &pVariant->Weapon[use];

    // RANK fallback. An elite unit whose variant has no elite gun in this slot
    // keeps the variant's base-rank gun rather than losing the variant
    // entirely. The clone's INI now mirrors base weapons into the elite slots,
    // so this is belt-and-braces - but it is the difference between "promoted
    // units silently revert" and "promoted units keep the gun", and an Academy
    // makes units elite before they ever fire a shot.
    if (elite && !pWeapon->WeaponType && pVariant->Weapon[use].WeaponType)
    {
        pWeapon = &pVariant->Weapon[use];
        static std::unordered_set<const void*> s_rank;
        LogOnce(s_rank, pVariant, [&] {
            Debug::Log("[TraitExt] GetWeapon: '%s' has no elite gun in slot %d, "
                "answering its base-rank slot instead\n", pVariant->ID, use);
        });
    }

    // SLOT fallback. When a slot is empty, vanilla's own callers drop back to
    // the primary - but if we bail out here that fallback is applied to the REAL
    // type, so the variant's gun loses to the original. That is exactly how
    // BFRT kept firing 20mmRapid while wearing the variant's body: the engine
    // asked for slot 1, the variant declared only slot 0, and vanilla answered
    // from BFRT itself.
    //
    // Only when the real type's slot is EQUALLY empty, though. A populated real
    // slot means the engine is asking about something the variant merely
    // inherited - the Gunner passenger case - and that is deliberately vanilla's
    // to answer, which is what keeps a loaded IFV firing its passenger's gun.
    if (!pWeapon->WeaponType && use != 0)
    {
        TechnoTypeClass* const pReal = pThis->GetTechnoType();
        const bool realEmpty = !pReal
            || !(elite ? pReal->EliteWeapon[use].WeaponType
                       : pReal->Weapon[use].WeaponType);
        WeaponStruct* const pPrim = (elite && pVariant->EliteWeapon[0].WeaponType)
            ? &pVariant->EliteWeapon[0]
            : &pVariant->Weapon[0];
        if (realEmpty && pPrim->WeaponType)
        {
            pWeapon = pPrim;
            static std::unordered_set<const void*> s_slot;
            LogOnce(s_slot, pVariant, [&] {
                Debug::Log("[TraitExt] GetWeapon: '%s' slot %d is empty on the variant "
                    "AND on the real type, so vanilla would fall back to the primary - "
                    "answering the VARIANT's primary (%s) instead of the original's\n",
                    pVariant->ID, use, pPrim->WeaponType->ID);
            });
        }
    }

    if (!pWeapon->WeaponType)
    {
        // The lookup succeeds and then the slot is empty, which is where this
        // has been dying. Dump what the variant type ACTUALLY parsed, once per
        // type, rather than reasoning about what it should contain.
        static std::unordered_set<const void*> s_dumped;
        LogOnce(s_dumped, pVariant, [&] {
            Debug::Log("[TraitExt] GetWeapon: variant '%s' slot %d is EMPTY "
                "(asked for %d, elite=%d). WeaponCount=%d TurretCount=%d\n",
                pVariant->ID, use, index, elite ? 1 : 0,
                pVariant->WeaponCount, pVariant->TurretCount);
            for (int i = 0; i < 4; ++i)
            {
                Debug::Log("[TraitExt]     %s: Weapon[%d]=%s EliteWeapon[%d]=%s\n",
                    pVariant->ID, i,
                    pVariant->Weapon[i].WeaponType
                        ? pVariant->Weapon[i].WeaponType->ID : "(null)",
                    i,
                    pVariant->EliteWeapon[i].WeaponType
                        ? pVariant->EliteWeapon[i].WeaponType->ID : "(null)");
            }
            // And the base, for comparison: if the BASE has it and the clone
            // does not, the clone's own keys never parsed.
            if (TechnoTypeClass* const pBase = pThis->GetTechnoType())
                Debug::Log("[TraitExt]     base %s: Weapon[0]=%s WeaponCount=%d\n",
                    pBase->ID,
                    pBase->Weapon[0].WeaponType
                        ? pBase->Weapon[0].WeaponType->ID : "(null)",
                    pBase->WeaponCount);
        });
        return 0;   // variant leaves this slot empty: fall back to vanilla
    }

    {
        static std::unordered_set<const void*> s_active;
        LogOnce(s_active, pVariant, [&] {
            Debug::Log("[TraitExt] variant weapon ACTIVE: slot %d from '%s' -> %s\n",
                index, pVariant->ID, pWeapon->WeaponType->ID);
        });
    }

    R->EAX(pWeapon);
    return RetWeapon;
}

DEFINE_HOOK(0x6F4500, TechnoClass_DTOR_InstanceRandom, 0x5)
{
    GET(TechnoClass*, pThis, ECX);
    if (pThis)
    {
        g_Seen.erase(pThis);
        g_NextReroll.erase(pThis);
        for (auto it = g_VetSaved.begin(); it != g_VetSaved.end(); )
            it = (it->first.first == static_cast<void*>(pThis)) ? g_VetSaved.erase(it) : ++it;
        g_NextCondCheck.erase(pThis);
        g_CondActive.erase(pThis);
        // This one was LEAKING. Every other per-unit map is erased here, but
        // g_GateOpenedAt was not, so a match left one std::map node per (dead
        // unit x gate) alive for its whole duration - and because the dwell
        // check does a find() on it for every OPEN gate on every living unit,
        // the tree it walks grew with total unit churn rather than with the
        // units actually present. That is a progressive slowdown: the same
        // battle costs more at minute 30 than at minute 3.
        for (auto it = g_GateOpenedAt.begin(); it != g_GateOpenedAt.end(); )
            it = (it->first.first == static_cast<void*>(pThis))
                ? g_GateOpenedAt.erase(it) : ++it;
        TraitExt::VariantArt::Forget(pThis);
        TraitExt::VariantWeapon::Forget(pThis);
        // NOT Restore: the object is being destroyed, and moving house
        // tracking for a dying unit would double-count the loss the engine is
        // registering right now. Just drop the bookkeeping.
        TraitExt::VariantType::Forget(pThis);
    }
    return 0;
}
