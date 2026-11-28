// TraitBuildLimitForced — letting a TRAIT's limit gate PRODUCTION of the unit.
//
// Without it a trait's TraitBuildLimit gates only the trait: units keep coming and
// simply come out plain once the slots are spent. Opting in makes the limit
// bind the unit too, so with two forced traits of TraitBuildLimit=1 on one type the
// house can build two of that unit and no more — one per trait slot.
//
// The unit's OWN BuildLimit needs no arbitration against this. Antares computes
// its verdict before the seat below and hands it over in EAX, so whichever
// limit is reached first is simply the one that has already refused. Tightest
// binds, for free.
//
// ⚠ ANTARES (or Ares) IS REQUIRED for the 0x4F8361 seat to survive. Phobos
// loaded WITHOUT one of them patches five raw bytes over that address the first
// time CanBuild runs, destroying any third-party hook there. The failure mode is
// nasty — it works in testing and silently no-ops for a user running Phobos
// alone. Rex's install is Antares-based, which is the condition this relies on.
//
// ⚠ Also unverified by anyone, per Buildability-Prerequisites.md: the in-game
// behaviour of both frameworks PLUS a third DLL hooking 0x4F8361 at once. This
// file is that third DLL.

#include "TraitExt.h"
#include "TraitEngine.h"

#include <Phobos.h>
#include <Utilities/Debug.h>
#include <Utilities/Macro.h>
#include <HouseClass.h>
#include <TechnoClass.h>
#include <TechnoTypeClass.h>
#include <FootClass.h>
#include <Fundamentals.h>

#include <unordered_map>
#include <utility>

namespace
{
    // (house, trait) -> how many of that house's LIVING units drew that trait.
    //
    // Rebuilt at most once per frame. CanBuild is asked repeatedly per frame by
    // the sidebar and the AI, and answering each call by walking
    // TechnoClass::Array would be units x queries; one walk per frame answers
    // every query from the same snapshot. Same shape as the proximity index.
    //
    // Counting DRAWERS rather than holders is deliberate and matches
    // TraitLimit::Eligible: the N lowest-UniqueID drawers are the holders, so
    // the drawer count can exceed the limit while the holder count cannot.
    // Remaining capacity is therefore max(0, limit - drawers).
    std::unordered_map<const void*,
        std::unordered_map<const TraitExt::TraitDef*, int>> g_Tally;
    int g_TallyFrame = -1;

    void RebuildTally()
    {
        const int now = Unsorted::CurrentFrame;
        if (now == g_TallyFrame)
            return;
        g_TallyFrame = now;
        g_Tally.clear();

        for (int i = 0; i < TechnoClass::Array.Count; ++i)
        {
            TechnoClass* const pUnit = TechnoClass::Array.GetItem(i);
            if (!pUnit || !pUnit->IsAlive || pUnit->InLimbo || !pUnit->Owner)
                continue;

            // The ORIGINAL type owns the pool. A converted unit reports its
            // clone's id, so keying on GetTechnoType() here would quietly stop
            // counting exactly the units that carry a trait.
            TechnoTypeClass* pType = pUnit->GetTechnoType();
            if (auto* const pBuiltAs = TraitExt::VariantType::OriginalType(pUnit))
                pType = pBuiltAs;
            if (!pType)
                continue;

            const TraitExt::InstancePool* const pPool =
                TraitExt::InstanceRandom::Find(pType->ID);
            if (!pPool)
                continue;

            // Replaying a draw is cheap but not free, so skip any type whose
            // pool has nothing that could bind production.
            bool interesting = false;
            for (const TraitExt::TraitDef* pDef : pPool->Traits)
            {
                if (pDef->LimitForced && pDef->HasLimit && pDef->BuildLimit > 0)
                {
                    interesting = true;
                    break;
                }
            }
            if (!interesting)
                continue;

            auto& perHouse = g_Tally[pUnit->Owner];
            for (const TraitExt::TraitDef* pDef : pPool->Traits)
            {
                if (!pDef->LimitForced || !pDef->HasLimit || pDef->BuildLimit <= 0)
                    continue;
                if (TraitExt::TraitLimit::DrawIncludes(pUnit, pDef))
                    ++perHouse[pDef];
            }
        }
    }
}

namespace TraitExt
{
    namespace TraitLimit
    {
        bool ForcedExhausted(::HouseClass* pHouse, ::TechnoTypeClass* pItem)
        {
            if (!pHouse || !pItem)
                return false;

            const InstancePool* const pPool = InstanceRandom::Find(pItem->ID);
            if (!pPool)
                return false;

            bool anyForced = false;
            int remaining = 0;
            for (const TraitDef* pDef : pPool->Traits)
            {
                if (!pDef->LimitForced || !pDef->HasLimit || pDef->BuildLimit <= 0)
                    continue;
                anyForced = true;
                break;
            }
            if (!anyForced)
                return false;   // nothing here binds production

            RebuildTally();
            const auto hit = g_Tally.find(pHouse);

            for (const TraitDef* pDef : pPool->Traits)
            {
                if (!pDef->LimitForced || !pDef->HasLimit || pDef->BuildLimit <= 0)
                    continue;

                int drew = 0;
                if (hit != g_Tally.end())
                {
                    const auto tit = hit->second.find(pDef);
                    if (tit != hit->second.end())
                        drew = tit->second;
                }

                // Sum of REMAINING capacity, which is what makes two forced
                // traits of TraitBuildLimit=1 add up to two buildable units rather
                // than one: unit A takes the first slot, unit B the second.
                if (pDef->BuildLimit > drew)
                    remaining += pDef->BuildLimit - drew;
            }

            if (remaining > 0)
                return false;

            static std::unordered_map<const void*, int> s_said;
            const int now = Unsorted::CurrentFrame;
            int& when = s_said[pItem];
            if (now - when > 450 || when == 0)
            {
                when = now;
                Debug::Log("[TraitExt] %s refused to house %d: every forced trait "
                    "TraitBuildLimit on it is spent, so there is no slot left for a new "
                    "one to carry\n", pItem->ID, pHouse->ArrayIndex);
            }
            return true;
        }
    }
}

// 0x4F8361 = HouseClass::CanBuild's `ret 0xC` epilogue, reached BOTH by the
// vanilla fall-through and by Antares'/Ares' `return 0x4F8361`. EAX already
// holds the final verdict, so this is the framework-agnostic place to extend
// buildability, and handlers that return 0 chain cleanly — Phobos is already
// here doing the same thing for its upgrade/BuildLimit groups.
//
// STOLEN SIZE 0x5, matching what Phobos' own source declares, and the one thing
// here still genuinely unresolved.
//
// The instruction at this address is a 3-byte `ret 0xC`, and the bytes right
// after it are JUMP TABLE DATA (0x4F8364, indexed at 0x4F7C18) - so 0x3 is the
// size that ends on an instruction boundary and registry/hooks.csv recording
// 0x3 may well be right rather than stale. Either way Syringe writes the same
// 5-byte E9, which overwrites the low two bytes of that table's entry 0.
//
// It works only because the frameworks replace this function's BODY at the
// entry and never execute the switch. A patch dump cannot adjudicate 0x3 vs 0x5
// either: both produce an identical 5-byte run. See Buildability-Prerequisites
// for the retraction of the claim that it could.
//
// BOTH CALLS MUST BE ANSWERED. CanBuild is asked twice — once with
// buildLimitOnly=true and once false — and a hook that early-outs on that flag
// changes only the PICTURE: the cameo greys and the item still builds when
// clicked. So buildLimitOnly is deliberately not read here.
DEFINE_HOOK(0x4F8361, HouseClass_CanBuild_TraitForcedLimit, 0x5)
{
    GET(HouseClass*, pThis, ECX);
    GET_STACK(TechnoTypeClass*, pItem, 0x4);

    // Proof of life, BEFORE any gating.
    //
    // Installing on a `ret` seat does not prove the seat is reached: these are
    // the epilogues of functions the Ares-lineage frameworks REPLACE at the
    // entry, so a handler here only runs on the paths where the replacement
    // actually exits through this ret. "The limit did not refuse" and "the hook
    // never ran" look identical from the sidebar and need different fixes, and
    // only an ungated entry log tells them apart.
    //
    // A plain static is fine: 0x4F7870 is not among the functions reachable
    // from CanAutoTargetObject, so this cannot be entered on a worker thread
    // under PerfExt's lane 3. (Checked by the PerfExt session against the
    // closure, 2026-11-27 - not assumed.)
    {
        static bool s_reached = false;
        if (!s_reached)
        {
            s_reached = true;
            Debug::Log("[TraitExt] CanBuild seat REACHED (0x4F8361 is on a live path; "
                "the framework's replacement does exit through this ret)\n");
        }
    }

    // Only ever tighten. The incoming verdict may already be a refusal from
    // Antares' own BuildLimit or from Phobos, and promoting that back to
    // Buildable would grant what another layer refused.
    if (static_cast<CanBuildResult>(R->EAX<int>()) != CanBuildResult::Buildable)
        return 0;

    if (TraitExt::TraitLimit::ForcedExhausted(pThis, pItem))
    {
        // TemporarilyUnbuildable (-1), not Unbuildable (0): a positive limit
        // frees up when a holder dies, so the cameo should black out rather
        // than be removed. Antares' HasFactory compares (int)CanBuild(...) <= 0,
        // a SIGNED test, so -1 blocks exactly like 0 there.
        R->EAX(static_cast<int>(CanBuildResult::TemporarilyUnbuildable));
    }
    return 0;
}

// …and refusing in CanBuild is NOT enough on its own.
//
// 0x50B370 HouseClass::ShouldDisableCameo is a fifth Ares-lineage full
// replacement in this path, and Antares' version recomputes availability from
// pItem->BuildLimit — the vanilla INI field — via HouseExt::BuildLimitRemaining,
// never calling CanBuild at all. A third-party limit is invisible to it by
// construction, so without this seat the cameo greys (the -1 above reaches the
// draw path) and stays clickable. That looks identical to "the refusal half
// worked", which is why it gets misdiagnosed.
//
// 0x50B669 is Antares' own jump target, where the frame is still the callee's
// and AL holds the bool it computed. RAISE ONLY — lowering would grant
// buildability other layers have refused. Because we only raise, chain order
// against Phobos (also here, also raising) does not matter.
//
// The 5-byte patch spills into the vanilla switch jump table at 0x50B66C, which
// is unreachable for the same reason the 0x4F8361 waiver holds: Antares owns the
// only entry and always returns here.
DEFINE_HOOK(0x50B669, HouseClass_ShouldDisableCameo_TraitForcedLimit, 0x5)
{
    GET(HouseClass*, pThis, ECX);
    GET_STACK(TechnoTypeClass*, pItem, 0x4);

    // Same proof of life, and this is the seat that needs it most. A cameo that
    // greys but stays clickable is the documented symptom of the CanBuild half
    // landing while the disable half does not - and "this handler never ran" is
    // one of the two things that produces it. 0x50B370 is likewise outside the
    // target-check closure, so a plain static is safe here too.
    {
        static bool s_reached = false;
        if (!s_reached)
        {
            s_reached = true;
            Debug::Log("[TraitExt] ShouldDisableCameo seat REACHED (0x50B669 is on a "
                "live path)\n");
        }
    }

    if (TraitExt::TraitLimit::ForcedExhausted(pThis, pItem))
    {
        static bool s_raised = false;
        if (!s_raised)
        {
            s_raised = true;
            Debug::Log("[TraitExt] cameo disable RAISED for %s - if the cameo is still "
                "clickable after this line, something downstream lowered it\n",
                pItem ? pItem->ID : "?");
        }
        R->EAX<bool>(true);
    }

    return 0;
}
