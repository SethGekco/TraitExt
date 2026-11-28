#pragma once

#include <string>
#include <vector>
#include <utility>

class CCINIClass;
// Both must be at GLOBAL scope: declaring them inside namespace TraitExt would
// create distinct TraitExt::TechnoClass / TraitExt::TechnoTypeClass types.
class TechnoClass;
class TechnoTypeClass;
class HouseClass;       // TraitLimit::ForcedExhausted takes one

namespace TraitExt
{
    // Per-key fold modes. A Trait declares its default via Merge=; every key in
    // that Trait folds with that mode unless the key carries a sigil (+ or *).
    enum class MergeMode
    {
        Override,   // absolute: discards prior contributors (default)
        Keep,       // first-wins: applies only if nothing set the key yet
        Add,        // numeric +=
        Multiply,   // numeric *=
        Min,        // numeric clamp low
        Max,        // numeric clamp high
        Average,    // mean of all Average-mode contributors for that key
        Append,     // CSV list: add items not already present
        Remove      // CSV list: drop the listed items
    };

    struct TraitDef
    {
        std::string Name;
        // Index in [TraitTypes]. Inverse (AppliesTo=) assignment folds in this
        // order — declaration order is meaningful to the author, alphabetical
        // order is not, and fold order changes the result.
        int Order = 0;
        MergeMode Mode = MergeMode::Override;
        // Traits this trait is composed of; expanded before its own entries so
        // the trait's own keys act as the more specific override.
        std::vector<std::string> Composes;
        // Inverse assignment: the trait names its own targets, so a trait can be
        // applied without editing the target section at all.
        std::vector<std::string> AppliesTo;
        // Whole LIST sections to apply to - VehicleTypes, InfantryTypes, etc.
        // Expanded into AppliesTo at load, so "every vehicle gets this" is one
        // line instead of a hand-maintained roster that drifts as the mod grows.
        std::vector<std::string> AppliesToList;
        // Inverse random-pool membership: "this trait is one option in these
        // targets' random pools". Same motivation as AppliesTo — keeps all
        // trait config in one place instead of scattered across unit sections.
        std::vector<std::string> RandomPoolFor;
        // Optional scope for the pools this trait joins ("Type" or "Instance").
        std::string RandomScope;
        // TraitBuildLimit= on a TRAIT: how many units may carry it at once, per
        // house. Deliberately NOT the same semantics as a TechnoType's
        // TraitBuildLimit, and the difference is worth knowing:
        //
        //   absent    unlimited (HasLimit stays false)
        //   0         in the pool, never drawn - a parked option
        //   positive  at most N units of this house may carry it at once
        //   negative  rejected at load; "N ever" is history rather than live
        //             state, so it cannot be recomputed and would need the
        //             savegame stream, which this DLL does not touch yet.
        //
        // Antares reads a TechnoType's TraitBuildLimit as 0 = UNLIMITED (see
        // HouseExt::BuildLimitRemaining). A trait can afford to spend 0 on
        // "never" because ABSENT already means unlimited here, which is the
        // meaning a type's always-present field has no room for.
        bool HasLimit = false;
        int TraitBuildLimit = 0;
        // What a unit does when it draws a trait whose limit is spent.
        //   false (default)  FORFEIT - the draw yields nothing and the unit
        //                    comes out plain. "10% chance, max one" then reads
        //                    as the 10% simply not paying out.
        //   true             REDISTRIBUTE - the spent trait leaves the weight
        //                    ladder and the roll lands on something still
        //                    eligible, so the pool always yields what it can.
        bool LimitRedistribute = false;
        // Opt-in: does this trait's limit also gate PRODUCTION of the unit?
        //
        // Off (default) the limit gates only the trait - units keep being built
        // and come out plain once the slots are spent. On, the limit binds the
        // unit too, so two forced traits of TraitBuildLimit=1 on one type mean the
        // house can build two of that unit and no more, one per slot.
        //
        // The unit's OWN TraitBuildLimit needs no arbitration against this: Antares
        // computes its verdict before the seat TraitExt hooks and hands it over,
        // so whichever limit is reached first has simply already refused.
        bool LimitForced = false;
        // Donor TechnoTypes to copy wholesale. This is the "apply another unit
        // to this one" verb: instead of hand-writing every key, name a real (or
        // dummy) type and take what it defines. Expanded into Entries at load,
        // BEFORE the trait's own keys, so a hand-written key still wins.
        std::vector<std::string> InheritFrom;
        // Narrow the copy. Both accept key names and FAMILY names (Art, Turret,
        // Weapons, Armor, Movement, Economy, Identity).
        std::vector<std::string> InheritOnly;
        std::vector<std::string> InheritExcept;
        // Per-trait override of [TraitExt] InheritFamilyCoherence. Empty = use
        // the global. "no" hands the whole result to the data: nothing is
        // switched off on your behalf.
        std::string InheritCoherence;
        // Does this variant's weapon beat whatever slot the engine asks for?
        // A Gunner unit picks its slot by PASSENGER, so without this a variant
        // IFV reverts to the passenger's gun the moment anyone boards. Empty =
        // use the [TraitExt] ForceWeapon default.
        std::string ForceWeapon;
        // Mixed turrets: take the turret (and barrel) art from a DIFFERENT unit
        // than the body. Resolved to an art name at load.
        std::string TurretFrom;
        // Per-trait way to set the pool's re-roll cadence (frames).
        std::string RerollInterval;
        // Prerequisite gate: the unit's OWNER must have all of these present
        // for the trait to apply. Checked per unit, because type data is shared
        // by every house — a type-level unlock would arm the enemy too.
        std::vector<std::string> Requirement;
        // Proximity gate: the trait applies only while one of these types is
        // standing within NearRange CELLS of the unit. Like Requirement it is
        // judged per unit at runtime — but unlike Requirement it depends on
        // where the unit currently is, so it opens and closes as it drives.
        std::vector<std::string> NearTypes;
        int NearRange = 0;
        // Whose objects count: Owner (default), Ally, Enemy or Any.
        std::string NearOwner;
        // Power gate. "yes" = applies only while the owner's base has FULL
        // power; "no" = only while it is in LOW power. That second form is the
        // "powered unit" case: a unit that converts when the base browns out.
        // House-wide, because power is a house property, and re-checked on the
        // same cadence as the other gates so it opens and closes.
        std::string RequirePower;
        // Gate NEGATION: the owner must have NONE of these. Lets a trait be the
        // "while you lack X" case, which Requirement= cannot express.
        std::vector<std::string> RequireNot;
        // Country gate, judged on the unit's OWNER. Faction-specific variants
        // are impossible at type level - a TechnoType is shared by every house -
        // so this has to be a per-unit gate like the rest.
        std::vector<std::string> RequireCountry;
        std::vector<std::string> RequireCountryNot;
        // Self-state gates, judged on the unit itself rather than its owner.
        // Health is a PERCENT so it reads the same for every unit.
        std::string RequireHealthBelow;
        std::string RequireHealthAbove;
        std::string RequireVeterancy;    // rookie | veteran | elite -- and above
        std::string RequireVeterancyMax; // ... and below
        // Proximity refinements: how MANY must be in range, and whether the
        // gate is inverted ("while nothing of this type is near").
        std::string NearCount;
        std::string NearNot;
        std::string RequireAmmoBelow;
        // Auto (default) / Draw / Convert. Auto lets the key classification
        // decide, which is the point: vanilla tags, no mechanism to learn.
        std::string GateMode;
        // Trait-side refusal, the mirror of the target's BlockTraits=. Lets a
        // broadly-applied trait carve out exceptions without editing the units.
        std::vector<std::string> BlockedFor;
        // Relative likelihood inside a random pool. 1 = even odds with every
        // other member; 3 = three times as likely. Uniform pools are the one
        // thing an author cannot fix from the data side by repeating entries,
        // because a repeated name is caught as a duplicate.
        int Weight = 1;
        // Explicit sidebar cameo. A real game key lives in artmd.ini, which this
        // DLL never reads, so these are consumed here and applied to the loaded
        // type instead of being written to the rules.
        std::string Cameo;
        std::string AltCameo;
        // At least this many passengers aboard. The natural gate for transports
        // and for a Gunner unit whose whole behaviour depends on its cargo.
        std::string RequirePassengers;
        // Gate on what the unit is DOING. Names from the Mission enum -
        // Attack, Move, Guard, Harvest, Hunt, Patrol, Unload, Sleep... - so a
        // unit can look or shoot differently while fighting versus idling.
        std::vector<std::string> RequireMission;
        // Author order is preserved: fold order is declaration order.
        std::vector<std::pair<std::string, std::string>> Entries;
        // Per-key mode overrides from "<Key>.Merge=" inside the trait section.
        std::vector<std::pair<std::string, MergeMode>> KeyModes;
    };

    // Load-time trait resolution. Runs at the RulesClass::Read_File entry seam
    // (0x668BF0), before the vanilla section readers, so every value written
    // here is what the game parses. Non-numeric keys always Override; numeric
    // folds need an INI-visible base value (see docs/TESTING.md).
    namespace Engine
    {
        void ProcessINI(CCINIClass* pINI);
    }

    // ---- Per-instance random (TraitsRandomScope=Instance) -------------------
    // Type scope resolves once at load and every unit of the type shares the
    // draw for the whole match. Instance scope defers the draw to each unit's
    // first logic tick, so units of the same type differ from one another.
    //
    // Only INSTANCE-level fields can vary this way (Health, Veterancy, Ammo) —
    // Image/Cost/Armor live on the shared TechnoTypeClass and are therefore
    // Type-scope only. The engine warns rather than silently doing nothing.
    struct InstancePool
    {
        std::vector<const TraitDef*> Traits;
        // Parallel to Traits: the cumulative weight ladder, so a draw is one
        // comparison walk rather than a rebuild every time.
        std::vector<int> CumWeight;
        // Parallel to Traits. Image is TYPE-level, so a per-unit look needs a
        // real second type: for any pooled trait that sets Image we synthesise
        // a clone type ($Inherits the target, differing only in Image) and swap
        // the unit's Type pointer for the duration of its draw. Empty when the
        // trait sets no Image.
        std::vector<std::string> CloneIDs;
        int CountMin = 1;
        int CountMax = 1;
        // >0: re-roll the unit's LOOK on this cadence, so a unit visibly shifts
        // between variants mid-match. A RANGE, re-drawn after each morph, so a
        // group of units does not pulse in lockstep. Appearance only — see the
        // note in Hooks.InstanceRandom.cpp for why stats are excluded.
        int RerollMin = 0;
        int RerollMax = 0;
    };

    // Per-unit cosmetic variant art. Rendering only: the Type pointer is swapped
    // just around UnitClass::DrawObject and restored, so house counts, build
    // limits and prerequisites never observe the clone.
    // The per-unit limit check.
    //
    // Eligibility is deliberately recomputable from LIVE STATE rather than
    // held in a counter, and that is what keeps positive limits correct across
    // a save/load: a stored count would reload as zero and re-grant the trait.
    // So the rule is "the N lowest-UniqueID living units of this house whose
    // DRAW included the trait get it".
    //
    // Consequence worth knowing: when the holder dies, an older unit that drew
    // the trait and was denied becomes eligible and picks it up on its next
    // tick, instead of the slot waiting for a newly produced unit. A dead hero
    // promotes an existing one. That is the price of needing no persistence.
    namespace TraitLimit
    {
        // Would this unit's own pure draw have included pDef?
        bool DrawIncludes(::TechnoClass* pThis, const TraitDef* pDef);
        // Is pDef's limit open for this unit? True when the trait has no limit.
        bool Eligible(::TechnoClass* pThis, const TraitDef* pDef);

        // Are ALL of this type's forced-limit traits spent for this house? Only
        // then may production of the unit itself be refused. Answered from a
        // tally rebuilt at most once per frame, because CanBuild is hot.
        bool ForcedExhausted(::HouseClass* pHouse, ::TechnoTypeClass* pItem);
    }

    namespace VariantArt
    {
        // A variant may require the unit to aim with its BODY rather than a
        // turret — the point of a turretless-looking variant like the Tank
        // Destroyer, which in vanilla has to rotate to fire.
        void SetForceBodyFacing(const std::string& cloneID, bool on);
        bool NeedsBodyFacing(::TechnoClass* pThis);

        void Assign(::TechnoClass* pThis, const char* cloneID);
        void Forget(::TechnoClass* pThis);
        bool Enabled();
        void SetEnabled(bool on);
        bool Any();
    }

    // Per-unit PERSISTENT variant. Where VariantArt repoints the Type pointer
    // for the width of one draw call, this leaves it repointed - so every type
    // field the engine reads as pThis->Type->Field answers with the variant's
    // value, which is every type-level TechnoType tag rather than the art and
    // weapon subset. The cost is the derived state cached at creation (HP scale,
    // ammo cap, ROT, locomotor, house tracking), which Repoint fixes up.
    //
    // Vehicles, infantry and aircraft only, within one category. See
    // Hooks.TypeConvert.cpp for why buildings are excluded.
    // Cost measurement for the per-unit gate machinery. Off unless
    // [TraitExt] Profile=yes. See Profile.cpp for why this exists rather than
    // asking whether the game feels slower.
    namespace Profile
    {
        void SetEnabled(bool on);
        bool Enabled();
        long long Begin();
        void End(long long started);
        void CountQuery();
        void CountConvert();
        void CountRestore();
        void CountOpen();
        void CountClose();
        void CountHeld();
        void Tick();
    }

    namespace VariantType
    {
        // Which mechanism can deliver a given key to ONE unit.
        enum class Reach
        {
            Instance,   // Health/Veterancy/Ammo - genuinely on the object
            Weapon,     // answered through TechnoClass::GetWeapon
            Draw,       // the narrow draw-time swap
            Type,       // needs the pointer left repointed (conversion)
            BuildScope, // a HOUSE question, asked before the unit exists
            ArtFile,    // artmd.ini, which TraitExt never reads
        };

        // Auto is the default: a trait whose keys all land on the cheap paths
        // never pays for a conversion, and one that needs more gets it without
        // the author having to know the difference.
        enum class Mode { Auto, Draw, Convert };

        Reach ClassifyKey(const char* k);
        const char* ReachName(Reach r);

        void SetMode(const std::string& cloneID, Mode m);
        Mode ModeOf(const char* cloneID);
        void MarkTypeKey(const std::string& cloneID);
        bool WantsConvert(const char* cloneID);

        // A gate that flickers would convert back and forth, and conversion is
        // lossy (HP is rescaled proportionally) and expensive (house
        // re-tracking plus a tech-tree recheck). Convert-mode gates get a
        // minimum dwell whether the author set one or not.
        int DwellFloor();
        void SetDwellFloor(int frames);

        bool Supports(::TechnoClass* pThis);
        bool Convert(::TechnoClass* pThis, const char* cloneID);
        bool Restore(::TechnoClass* pThis);
        bool IsConverted(::TechnoClass* pThis);
        ::TechnoTypeClass* OriginalType(::TechnoClass* pThis);
        void Forget(::TechnoClass* pThis);
        void Clear();
        bool Enabled();
        void SetEnabled(bool on);
        bool Any();
        void MarkUsed();
    }

    // ---- Cameo preservation --------------------------------------------
    // In YR the cameo is read from the art section named by ImageFile (see
    // Antares Ext/TechnoType/Body.cpp: CameoPCX.Read(&INI_Art, pThis->ImageFile,
    // ...)). So changing Image= inevitably drags the cameo along with it, which
    // is almost never what a random-art trait wants. When enabled (the default),
    // TraitExt restores each affected type's cameo to the one its ORIGINAL art
    // would have used, after types finish loading.
    // Mixed turrets. YR derives BOTH body and turret art from one ImageFile
    // ("<art>.vxl" / "<art>TUR.vxl"), and Antares builds the same names, so no
    // data key can separate them. Instead the synthesised clone LOADS ITS OWN
    // turret voxels from the donor's art name — the clone owns them, so there is
    // no pointer aliasing and nothing can be freed twice.
    // Per-unit WEAPONS. The weapon is fetched through TechnoClass::GetWeapon,
    // which takes the INSTANCE — so unlike Cost or Armor it can be answered
    // per unit by handing back the variant clone's weapon instead.
    bool IsWeaponKey(const char* key);

    namespace VariantWeapon
    {
        void MarkClone(const std::string& cloneID);   // this clone overrides weapons
        // Which slots the TRAIT actually spelled out, as opposed to the ones the
        // clone merely inherited from its base. Only the declared ones are
        // "this variant's own gun".
        void DeclareSlot(const std::string& cloneID, int index);
        bool SlotDeclared(const char* cloneID, int index);
        int FirstDeclaredSlot(const char* cloneID);      // -1 when none
        void SetForce(const std::string& cloneID, bool on);
        bool Force(const char* cloneID);
        bool CloneHasWeapon(const std::string& cloneID);
        void Assign(::TechnoClass* pThis, const char* cloneID);
        void Forget(::TechnoClass* pThis);
        bool Any();
        bool Enabled();
        void SetEnabled(bool on);
        ::TechnoTypeClass* For(::TechnoClass* pThis);
    }

    namespace MixedTurret
    {
        void Remember(const std::string& cloneID, const std::string& turretArt);
        void Apply();       // once types (and their art) exist
        bool Enabled();
        void SetEnabled(bool on);
    }

    namespace Diagnostics
    {
        // Reads the PARSED weapon arrays back off every target a weapon key was
        // written to. Separate entry point on purpose: a diagnostic must not sit
        // behind another feature's early-out.
        void ReportParsedWeapons();
    }

    namespace CameoFix
    {
        // targetID -> the art section it used before a trait changed Image.
        void Remember(const std::string& targetID, const std::string& originalArt);
        // An EXPLICIT cameo from a trait. Cameo= lives in artmd.ini, which this
        // DLL never reads, so a trait could not set one - only inherit it via
        // Image=. Applied after the keep-original pass so it wins.
        void Override(const std::string& targetID, const std::string& cameo,
            const std::string& altCameo);
        void Apply();   // called once types are loaded
        bool Enabled();
        void SetEnabled(bool on);
    }

    // ---- Spy-triggered traits (forced inheritance on infiltration) ---------
    // A building type may declare SpyTraits=; when a spy infiltrates one of
    // those buildings, the traits are forced onto THAT BUILDING INSTANCE.
    // Instance scope is deliberate: BuildingTypeClass is shared by every house,
    // so type-level application would buff the victim's whole faction (and
    // everyone else's) rather than the infiltrated structure.
    // Prerequisite-gated traits. Registered at load, evaluated per unit at
    // runtime so each house is judged on its own buildings, and re-checked so a
    // unit updates when the building goes up or is destroyed.
    struct ConditionalTrait
    {
        enum class Whose { Owner, Ally, Enemy, Any };
        enum class Power { Ignore, Full, Low };

        const TraitDef* Def = nullptr;
        std::vector<std::string> Requirement;
        std::vector<std::string> NearTypes;
        int NearRange = 0;                  // cells; 0 disables the gate
        Whose NearOwner = Whose::Owner;
        Power NeedPower = Power::Ignore;
        std::vector<std::string> RequireNot;
        std::vector<std::string> Country;
        std::vector<std::string> CountryNot;
        int HealthBelowPct = 0;         // 0 = no health gate
        int HealthAbovePct = -1;        // -1 = no gate
        int MinVeterancy = -1;          // -1 = no rank gate; 0/1/2
        int MaxVeterancy = -1;
        int NearCountMin = 1;
        int AmmoBelow = -1;             // -1 = no ammo gate
        int MinPassengers = -1;         // -1 = no passenger gate
        std::vector<int> Missions;      // empty = no mission gate
        bool NearInvert = false;
        std::string CloneID;        // empty unless the trait changes appearance
        // Resolved ONCE at load. The dwell check and the reconciliation both
        // need it per open gate per unit per evaluation, and asking
        // VariantType::WantsConvert there meant hashing the clone id as a
        // string on a path that runs for every living unit.
        bool ConvertMode = false;
        // WHICH KIND of payload this trait actually declared. Needed because a
        // weapons-only clone still carries an explicit Image= (of its BASE art,
        // to avoid the null-art crash) - so assigning art from it overwrites an
        // art-only trait's look on the same unit.
        bool SetsArt = false;
        bool SetsWeapon = false;
    };

    namespace Conditional
    {
        const std::vector<ConditionalTrait>* Find(const char* typeID);
        bool Any();
        void Register(const std::string& targetID, const ConditionalTrait& ct);
        void Clear();

        // Is something this trait watches for currently standing close enough?
        // Answered from an index rebuilt at most once per check cadence, so the
        // cost is one walk of TechnoClass::Array rather than one per unit.
        bool NearMeets(::TechnoClass* pThis, const ConditionalTrait& ct);
        bool AnyNear();     // true if any registered trait uses a proximity gate
    }

    namespace SpyTraits
    {
        const std::vector<const TraitDef*>* Find(const char* buildingTypeID);
        bool Any();
    }

    // Applies instance-capable keys (Health/Strength, Veterancy, Ammo) to one
    // object. Shared by per-instance random and by spy infiltration.
    void ApplyInstanceTraits(::TechnoClass* pThis,
        const std::vector<const TraitDef*>& traits, const char* reason);

    namespace InstanceRandom
    {
        // The per-match salt the load-time draw used. Exposed so the per-INSTANCE
        // draw can be a pure function of (salt, unit UniqueID) instead of a
        // sequential pull from the synced RNG. See Hooks.InstanceRandom.cpp.
        unsigned Salt();
        // Deadband in percentage points for threshold gates (see the .cpp).
        int GateHysteresis();
        // Minimum frames a gate stays open once opened (time deadband).
        int GateDwell();

        // Registered at load; looked up by TechnoType ID at runtime.
        const InstancePool* Find(const char* typeID);
        bool Any();
    }
}
