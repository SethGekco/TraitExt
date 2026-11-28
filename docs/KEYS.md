# TraitExt key reference

Everything below is verified in-game unless marked otherwise.

## Declaring traits

```ini
[TraitTypes]        ; the registry. Declaration order IS fold order.
0=T_Beefy
1=T_Cheap
```

A trait is a section listed there. It holds keys to apply, plus the config keys
below (which are consumed by TraitExt and never written to targets).

| Key | Meaning |
|---|---|
| `Merge=` | fold mode for this trait's keys: `Override` (default), `Keep`, `Addition`, `Multiply`, `Min`, `Max`, `Average`, `Append`, `Remove` |
| `<Key>.Merge=` | fold mode for one key only |
| `Traits=` | compose other traits into this one (cycle-checked) |
| `AppliesTo=` | targets this trait applies to. **Also registers that section as a target**, which is how weapons/warheads work |
| `AppliesToList=` | apply to every member of a list section — `VehicleTypes`, `InfantryTypes`, … |
| `RandomPoolFor=` | targets whose random pool this trait belongs to |
| `RandomScope=` | `Type` (default) or `Instance` for those pools |
| `RerollInterval=` | morph cadence in frames, `N` or `min,max` |
| `InheritFrom=` | copy a whole TechnoType's tags into this trait (see below) |
| `InheritOnly=` | restrict the copy to these keys **or families** |
| `InheritExcept=` | drop these keys **or families** from the copy (adds to the global `[TraitExt] InheritExcept=`) |
| `InheritCoherence=` | `no` disables family coherence for this trait (see below) |
| `TurretFrom=` | take turret + barrel art from another unit (mixed turrets) |
| `ForceBodyFacing=` | unit must rotate its hull to fire, like a turretless tank |
| `ForceWeapon=` | `yes` = this variant's gun beats the slot the engine asks for (see below) |
| `Requirement=` | the unit's OWNER must have all of these present |
| `NearTypes=` | applies only while one of these stands within `NearRange` |
| `NearRange=` | proximity radius in **cells** (required by `NearTypes`) |
| `NearOwner=` | whose objects count: `Owner` (default), `Ally`, `Enemy`, `Any` |
| `RequirePower=` | `yes` = only while the owner's base has FULL power; `no` = only while it is in LOW power |
| `RequireNot=` | the owner must have **none** of these — the "while you lack X" case |
| `RequireCountry=` | only for units owned by these countries |
| `RequireCountryNot=` | ... or by any country except these |
| `RequireHealthBelow=` | only while the unit is at or below this **percent** health |
| `RequireHealthAbove=` | only while at or above this percent |
| `RequireVeterancy=` | only at this rank or above: `rookie`, `veteran`, `elite` |
| `RequireVeterancyMax=` | only at this rank or **below** — pair them for an exact rank |
| `NearCount=` | how many must be in range (default 1) |
| `NearNot=` | `yes` inverts the proximity gate: applies while **nothing** is near |
| `RequireAmmoBelow=` | only while the unit has this much ammo or less |
| `BlockedFor=` | targets this trait REFUSES — the mirror of a target's `BlockTraits=` |
| `Weight=` | relative likelihood in a random pool (default 1; `3` = three times as likely) |
| `TraitBuildLimit=` | how many units may carry this trait at once, per house (see below) |
| `TraitBuildLimitMode=` | `Forfeit` (default) / `Redistribute` — what a unit does when the limit is spent |
| `TraitBuildLimitForced=` | `yes` makes the limit gate **production of the unit**, not just the trait |
| `Cameo=` / `AltCameo=` | set the sidebar cameo directly (see below) |
| `RequirePassengers=` | only while at least this many passengers are aboard |
| `RequireMission=` | only while the unit is doing one of these: `Attack`, `Move`, `Guard`, `AreaGuard`, `Harvest`, `Hunt`, `Patrol`, `Unload`, `Sleep`, … |
| `GateMode=` | `Auto` (default) / `Draw` / `Convert` — how the gate delivers its keys; see below |

All gates combine — every gate present must hold. Any one alone is fine too.

## `GateMode=` — which mechanism delivers the keys

You should not need this key. It exists for when you want to override a
decision TraitExt makes for you.

A gate changes **one unit** while the match runs, but a `TechnoTypeClass` is
shared by every unit of that type in every house. So a gate can only work
where the engine asks the *instance* instead of the type. There are two
mechanisms, and `Auto` picks between them by looking at the keys you wrote:

| mode | what it does | reaches |
|---|---|---|
| `Draw` | points `Type` at the variant for the width of one draw call, then puts it back | art, turret family, weapons, the four per-instance fields |
| `Convert` | leaves `Type` repointed — the unit *is* the variant until the gate closes | **every type-level tag**: Armor, Speed, Locomotor, Sight, Passengers, ROT, Landable, Strength as max HP, voices, … plus everything `Draw` reaches |
| `Auto` | `Draw` if every key lands on the cheap paths, `Convert` if any key needs the full type | — |

Write vanilla tags and let `Auto` sort it out. Set `Draw` to pin a trait to the
cheap path (type keys then warn and do nothing); set `Convert` to force the
repoint even for an art-only trait.

**What `Convert` costs**, because it is not free:

* HP is rescaled **proportionally** to the new maximum, so a round trip is
  lossy and repeated conversion drifts. Converting gates therefore get a
  minimum `GateDwell` (15 frames) whether you set one or not.
* The unit is re-registered with its house and the tech tree is rechecked, so
  a hundred units crossing a threshold in one frame is real work.
* `Ammo` is clamped if the new maximum is smaller, and cannot be restored.
* The locomotor is rebuilt if `Locomotor=` differs.

**What `Convert` cannot do:**

* **Buildings.** A building's foundation is written into map cells at Unlimbo,
  so repointing its type leaves the old footprint occupied. Vehicles, infantry
  and aircraft only, and only within the same category.
* **Build-list keys** — `Cost`, `Prerequisite`, `TechLevel`, `Owner`,
  `ForbiddenHouses`, `RequiredHouses`, `BuildLimit`, `AIBuildThis`. These are
  asked of the *house* while deciding what can be built, before the unit
  exists; there is no single unit for them to answer about. Set them with a
  load-time trait, where they work completely.
* **artmd.ini keys.** TraitExt reads the rules INI. `Cameo=`/`AltCameo=` are
  the two deliberate exceptions.

**Faction-specific variants need `RequireCountry=`, not a type edit.** A
TechnoType is shared by every house, so there is no type-level way to give one
country a different Grizzly — it must be judged per unit against the owner:

```ini
[T_USGrizzly]
AppliesTo=MTNK
RequireCountry=Americans
Image=HTNK
```

**`AppliesToList=` covers a whole class in one line**, and stays correct as the
mod grows instead of drifting from a hand-kept roster:

```ini
[T_AllTanksTougher]
AppliesToList=VehicleTypes
Armor=heavy
BlockedFor=HARV,AMCV        ; carve out the exceptions
```

```ini
[T_LastStand]               ; desperate form: hurt, and no Battle Lab left
AppliesTo=MTNK
RequireHealthBelow=35
RequireNot=GATECH
Weapon1=Comet

[T_Alone]                   ; no friendly tank within 8 cells
AppliesTo=MTNK
NearTypes=MTNK
NearRange=8
NearNot=yes

[T_Swarm]                   ; only once four of them gather
AppliesTo=MTNK
NearTypes=MTNK
NearRange=5
NearCount=4
```

⚠ A trait must not gate on `RequireVeterancy` **and** set `Veterancy` — it would
re-trigger its own condition. TraitExt warns at load.

**Threshold gates have a deadband.** A unit sitting exactly at
`RequireHealthBelow=35` would otherwise flip the gate on every re-check — four
times a second — re-applying art and weapon each time. So the gate OPENS at your
number and CLOSES 5 points past it. Tune with `[TraitExt] GateHysteresis=5`; `0`
restores the raw comparison. Rank gates have no deadband, since there is no
"just barely veteran" to oscillate around.

`RequirePower=no` is the "powered unit" case: the unit converts when the base
browns out, and converts back when power is restored. Power is a HOUSE property,
so every unit of that owner flips together — which is what makes it read as the
base losing power rather than the unit.

```ini
[T_Brownout]                ; Prism Tank drops to a plain cannon on low power
AppliesTo=SREF
RequirePower=no
InheritFrom=MTNK
```

```ini
[T_Escort]                  ; veteran only while it stays near a Battle Fortress
AppliesTo=FV
NearTypes=BFRT
NearRange=6
Veterancy=2.0
```

### Applying a whole unit — `InheritFrom=`

Name a donor type instead of hand-writing its keys:

```ini
[T_BecomeApoc]
AppliesTo=BFRT
InheritFrom=HTNK        ; Battle Fortress becomes an Apocalypse
```

It copies **everything** the donor section defines — including `UIName`, `Cost`,
`Prerequisite` and `Owner` — plus its look (the art name is synthesised, since
`[SREF]` does not contain `Image=SREF`).

Taking everything is deliberate: the donor is data, so the way to not inherit a
key is to leave it out of the donor. Point `InheritFrom=` at a **dummy type**
that lists only what you want and nothing is filtered in code behind your back.
When the donor is a real unit and some keys are unwanted, exclude them:

```ini
[TraitExt]
InheritExcept=Identity,Economy   ; global default for every InheritFrom
```

```ini
[T_BecomeApoc]
AppliesTo=BFRT
InheritFrom=HTNK
InheritExcept=Cost,UIName        ; this trait only; adds to the global list
```

One behaviour is not a plain copy, because no INI can express it:

* **Tag families move together, and an unused family gets switched off.** If the
  donor has no turret, the target is written `Turret=no` rather than keeping its
  own `Turret=yes` and hunting a voxel that doesn't exist. If the donor has no
  `WeaponCount`, the target's `Weapon1..N` list is disabled so the inherited
  `Primary=` is actually read.

This is on by default because both failures are invisible — the unit just looks
or behaves wrong with nothing in the log. Turn it off for a literal copy:

```ini
[TraitExt]
InheritFamilyCoherence=no   ; global

[T_Literal]
InheritCoherence=no         ; this trait only
```

With it off nothing is switched off on your behalf, and the log says so.

Families for `InheritOnly=` / `InheritExcept=`: `Art`, `Turret`, `Weapons`,
`Armor`, `Movement`, `Economy`, `Identity`.

```ini
[T_PrismGun]
AppliesTo=MGTK
InheritFrom=SREF
InheritOnly=Weapons,Turret   ; the gun and turret only; keep its own body
```

Your own keys in the trait always beat the inherited ones, and the whole result
then flows through the normal merge modes, random pools and gates.
### `ForceWeapon=` — beating the passenger

A `Gunner=yes` unit (the IFV) picks its weapon slot by **passenger**. A variant
that declares `Weapon1=Comet` therefore fires the prism beam only while empty —
board a GI and the engine asks for the GI's slot, which the clone merely
*inherited*, so the passenger's gun wins.

`ForceWeapon=yes` answers from the variant's own **declared** slot instead, so
the variant's gun holds regardless of who is aboard:

```ini
[T_IGun1]
RandomPoolFor=FV
RandomScope=Instance
Weapon1=Comet
ForceWeapon=yes          ; prism beam even with passengers
```

Default is `no` (vanilla gunner behaviour untouched); `[TraitExt] ForceWeapon=yes`
flips the default for every variant. "Declared" means a slot the trait spelled
out — slots the clone inherited from its base are not the variant's own gun.

Value sigils: `Strength=+200` forces `Add`, `Cost=*0.75` forces `Multiply`.

## Declaring on the target instead

| Key | Meaning |
|---|---|
| `Traits=` | traits to apply |
| `BlockTraits=` | refuse specific traits |
| `TraitsRandomPool=` | pool members (alias: `TraitsRandom`) |
| `TraitsRandomCount=` | how many to draw — a `min,max` RANGE, not a list |
| `TraitsRandomScope=` | `Type` or `Instance` |
| `TraitsRandomInterval=` | morph cadence, `N` or `min,max` |
| `SpyTraits=` | forced onto this building when a spy infiltrates it |

Target-side keys are convenient but live in unit sections, which other tools
rewrite. Trait-side (`AppliesTo=` / `RandomPoolFor=`) keeps everything in one
block and survives that.

## Global config

```ini
[TraitExt]
Disable=no              ; yes = TraitExt does nothing at all this run
Report=no               ; yes = log one summary line per trait (gates, payload, targets)
RandomSeed=0            ; 0 = per-match. Non-zero pins a draw for repeatable tests
KeepOriginalCameo=yes   ; keep the unit's own cameo when Image changes
VariantArt=yes          ; kill switch for per-unit looks
MixedTurrets=yes        ; kill switch for TurretFrom
InheritExcept=          ; keys/families every InheritFrom skips by default
InheritFamilyCoherence=yes ; switch off families the donor doesn't use
ForceWeapon=no          ; default for variants: does their gun beat the asked-for slot
GateHysteresis=5        ; deadband (percentage points) for threshold gates; 0 = off
GateDwell=30            ; min frames a gate stays open (time deadband for proximity/mission)
ConvertDwellFloor=15    ; min dwell CONVERTING gates get regardless of GateDwell
Profile=no              ; yes = log a cost line every 900 frames (see below)
TargetLists=            ; extra list sections to scan

[TraitTargets]          ; individual sections to treat as targets
0=SomeWeapon
```

### `Profile=yes` — measuring the cost instead of guessing at it

Logs one line a minute:

```
[TraitExt] PROFILE 900 frames: 1840 evals, 1840 proximity scans, 12 converts,
  11 restores, 23 opens, 22 closes, 140 holds | 38.4 ms total = 0.06% of the
  logic budget | 20.9 us per eval
```

Read it in this order:

* **% of the logic budget** is the only number that decides anything. Under 1%
  the machinery is noise. Over a few percent, switch something off.
* **proximity scans** vs **evals** tells you whether the cost is the radius
  scanning. A scan happens once per gated unit per pass for every trait with
  `NearTypes=`, forever — unlike a conversion, which the dwell bounds. If these
  two numbers are close and the cost is high, the proximity gates are the cost.
* **converts + restores** is conversion churn. If this is large relative to
  opens/closes, gates are flickering and `ConvertDwellFloor` is too low.
* **holds** is how many closes the dwell floor suppressed. A big number means
  the deadband is doing real work — without it, each of those would have been a
  conversion round trip.

## Scope: what each can vary

The line is **what the engine reads from the type while the variant is swapped
in for the draw** versus everything else.

| | Type scope | Instance scope |
|---|---|---|
| When | once at load, whole type shares it | per unit, at its first tick |
| Cost / UIName / Prerequisite | ✅ | ❌ charged against the shared buildable |
| Armor / Speed / ROT / max Strength | ✅ | ❌ read outside the draw |
| Weapons (`Primary=`, `Weapon1=`, …) | ✅ one draw shared by the whole type | ✅ per unit, via `TechnoClass::GetWeapon` |
| Body art, turret art, barrels | ✅ | ✅ |
| Health, Veterancy, Ammo | ✅ | ✅ genuine per-instance fields |
| Mid-match morph | — | ✅ appearance only |

Both scopes can run on the same unit: Type for the price and stats that vary per
match, Instance for per-unit looks.

**Random pools are weighted.** `Weight=` sets relative likelihood; default 1 is
even odds. This is the one thing the data side cannot fake — repeating a name in
a pool is rejected as a duplicate — so a "rare" variant needs the key.

### `TraitBuildLimit=` — how many units may carry a trait at once

A weight makes a trait *rare*. A limit makes it *scarce*: "there is a chance you
build a Hero, but you can only have one."

| value | meaning |
|---|---|
| absent | unlimited |
| `0` | stays in the pool and is **never drawn** — a parked option |
| positive `N` | at most `N` of this house's living units may carry it |
| negative | **refused**, with a warning; see below |

⚠ **Why this is not just called `BuildLimit`.** A TechnoType's own
`BuildLimit` means something different, and `0` is where they part company:
Antares reads a *type's* `BuildLimit=0` as **unlimited**
(`HouseExt::BuildLimitRemaining`), so `0` there does not mean "unbuildable". A
trait can afford to spend `0` on "never drawn" because **absent** already means
unlimited here — a type's always-present field has no spare value for that.

The key is spelled `TraitBuildLimit` precisely so the two never have to be told
apart by context. The unit's own `BuildLimit=` still works as it always did and
is unaffected by anything on this page.

**Negative limits are refused on purpose.** "`N` ever, deaths do not refund" is
*history*, not live state: the units that spent the quota are gone, so nothing
on the map can reconstruct the count. It would have to be written into the
savegame, which TraitExt does not touch at all. Accepting it would silently
reset the quota on every load and let a reload farm the trait, so it warns and
treats the limit as unlimited instead.

**How the limit is counted, and the one surprise in it.** Eligibility is
recomputed from the live map rather than held in a counter — a stored count
would reload as zero and re-grant the trait. The rule is: the trait goes to the
**`N` lowest-`UniqueID` living units of that house whose draw included it**.
`UniqueID` is a synced creation counter, so this is creation order, every client
agrees, and it survives a save/load for free.

The consequence: **when the holder dies, an older unit that drew the trait and
was denied picks it up on its next tick.** A dead hero promotes an existing one
rather than the slot waiting for a newly built unit. If you want the slot to
wait instead, that needs the savegame persistence described above.

⚠ **Limits need `RandomScope=Instance`.** A limit is a per-unit question, so
it is only consulted on a per-instance pool. Type scope — which is the
**default** — resolves one draw at load that the whole type shares for the
match, so there is nothing per-unit to limit and `TraitBuildLimit=` does
nothing at all. Set `RandomScope=Instance` on the trait, or
`TraitsRandomScope=Instance` on the target. TraitExt warns at load if you
forget, naming the trait and the fix.

### `TraitBuildLimitMode=` — Forfeit or Redistribute

What a unit does when it draws a trait whose limit is spent.

* **`Forfeit`** (default) — the draw yields nothing and the unit comes out
  plain. The spent trait keeps its share of the odds, so "10% chance, max one"
  reads as the 10% simply not paying out once the slot is taken.
* **`Redistribute`** — the spent trait leaves the weight ladder and the roll
  lands on something still eligible, so the pool keeps yielding. Closer to how
  vanilla `BuildLimit` behaves, where an exhausted type just is not offered.

```ini
[T_Hero]
RandomPoolFor=MTNK
Weight=1               ; rare
TraitBuildLimit=1      ; and only one at a time
                       ; TraitBuildLimitMode defaults to Forfeit

[T_Veteran]
RandomPoolFor=MTNK
Weight=9
TraitBuildLimit=3
TraitBuildLimitMode=Redistribute   ; once 3 exist, later rolls go elsewhere
```

### `TraitBuildLimitForced=` — let the limit gate the unit, not just the trait

By default a trait's limit gates only the trait: units keep being produced and
simply come out plain once the slots are spent. `TraitBuildLimitForced=yes` makes the
limit bind the **unit** as well — once no forced trait has a slot left, the type
cannot be built at all.

Capacity **adds up across forced traits**, which is the point:

```ini
[T_Hero]
RandomPoolFor=MTNK
TraitBuildLimit=1
TraitBuildLimitForced=yes

[T_Champion]
RandomPoolFor=MTNK
TraitBuildLimit=1
TraitBuildLimitForced=yes
```

Two slots, so the house can build **two** Mirage Tanks — one carrying each —
and the cameo then blacks out. Leave `TraitBuildLimitForced` off on either trait and
that trait stops constraining production; you get unlimited tanks, of which at
most one is a Hero.

**Against the unit's own `BuildLimit=`, the tightest binds**, and it needs no
arbitration: Antares computes its verdict before the seat TraitExt hooks, so
whichever limit is reached first is simply the one that has already refused. A
`BuildLimit=1` on `[MTNK]` beats two forced trait slots; three forced slots lose
to it.

**Requires a positive `TraitBuildLimit=`.** With `TraitBuildLimit=0` or none, the flag is
ignored and warns — a forced limit with nothing to enforce would refuse
production against a sum of zero, i.e. forever.

**Queued units are not counted.** Capacity is measured against units that
exist, so you can queue more than the slots allow; the surplus builds and comes
out plain. That is the same forfeit behaviour, just arriving later.

⚠ **This one needs Antares (or Ares).** It works by extending the verdict at
`CanBuild`'s epilogue, and Phobos loaded *without* an Ares-lineage framework
patches five raw bytes over that address the first time `CanBuild` runs,
destroying any third-party hook there. On such an install the forced limit
silently stops gating production — the plain trait limit above is unaffected.

⚠ **Known limit of `Redistribute`.** A unit redistributed *onto* a trait does
not consume that trait's limit — eligibility counts who *drew* a trait, not who
was given it. With `Forfeit` the two are the same thing, which is why it is the
default. Mixing a redistributing trait into a pool of limited traits can
therefore overshoot the second trait's limit.

```ini
[T_Common]
RandomPoolFor=MTNK
Weight=8
Image=GTNK

[T_Rare]                    ; roughly 1 in 9
RandomPoolFor=MTNK
Weight=1
Image=SREF
```

Applies to both scopes, and the instance draw still comes from the synced
generator so every client resolves the same unit the same way.

**Type scope draws ONCE per match.** A `RandomScope=Type` weapon pool gives every
unit of that type the same weapon for the whole game (it varies between matches,
not within one). For a mixed group, use `RandomScope=Instance` — each unit draws
its own. Don't point both a Type and an Instance pool at the same unit; they
fight over it.

## Load-time self-checks

TraitExt reports the two mistakes that look like a broken feature:

* **`WARN trait 'X' was NEVER APPLIED to any target`** — declared but not wired
  to anything. Check this line first when a test appears to do nothing; gated
  traits are exempt, since they apply per unit at runtime.
* **`WARN trait 'X': key 'Y' looks like a TraitExt config key but is not one`** —
  a misspelled config key (`RequirePowre=`) is otherwise invisible: it gets
  written to targets as data and the feature silently never happens.

## Things that will bite

* **`Image=` names an ART SECTION, not a unit.** Many units redirect their own
  art (`MGTK`→`RTNK`, `APOC`→`MTNK`), so their ID is not a valid art section.
  TraitExt follows the redirect for you, but a hand-written `Image=` will not.
* **Art must suit the unit class.** The IFV picks turret art per passenger
  (`WeaponNFLH`); giving it art that only defines `PrimaryFireFLH` renders
  nothing. Swaps within a class are safe.
* **Circular `Image=`** (A→B and B→A) renders nothing; TraitExt warns.
* **Numeric folds need an INI-visible base.** Engine defaults are in code, not
  INI, so `Add`/`Multiply` on a key absent from rules logs a warning and applies
  as `Override`.
* **`Multiply` compounds against the base, not against your intent.** `Damage=2.0`
  on a 300-damage weapon gives 600; `Damage=200.0` gives 60,000. Easy to crank a
  test value and forget what the comment said.
* **Variant art (per-unit looks) works on VEHICLES and INFANTRY only.** The
  clone trick needs a draw path that reads `Type`: `UnitClass::DrawAsVXL`/
  `DrawAsSHP` and `InfantryClass::DrawIt` have one, aircraft and buildings do
  not. For those two the other trait keys still apply and TraitExt warns at
  load.
* **`Primary=` is ignored by units that define `WeaponCount`.** Those answer
  from their `Weapon1..N` list instead — and for `Gunner=yes` units (the IFV is
  `WeaponCount=17`) the slot is chosen by **passenger**, so `Primary=` is never
  read at all. The write succeeds and the log shows the change, which makes it
  look like it worked; the unit keeps firing its old gun. Set `Weapon1=` (the
  default/empty slot) instead. TraitExt now warns at load when a trait sets
  `Primary=`/`Secondary=` on such a type. The Prism Tank is the same shape:
  `WeaponCount=1` with `Weapon1=Comet` and `Primary=` commented out.
* **`Veterancy` now reverts when a gate closes; `Health` and `Ammo` do not.**
  A gate that grants rank puts the old rank back when it shuts — but only if the
  value is still the one it wrote. If the unit earned a promotion while the gate
  was open, the gain is left alone rather than destroyed, and the log says which
  happened. `Health`/`Ammo` are deliberately one-way: gameplay moves them
  constantly, so restoring a remembered number would fight the game rather than
  undo the trait.
### Cameos — `Cameo=`

`Cameo=` is normally an **artmd.ini** key, which TraitExt never reads, so a trait
could previously only inherit a cameo by changing `Image=` — all-or-nothing. This
key sets it directly on the loaded type instead:

```ini
[T_Disguise]
AppliesTo=MTNK
Image=SREF
Cameo=GTNKICON          ; looks like a Prism Tank, still sells itself as a Grizzly
```

`.shp` is appended if you omit it, and `AltCameo=` works the same way. An
explicit `Cameo=` is applied **after** the `KeepOriginalCameo` pass, so it wins.
A name that isn't in any installed MIX warns rather than failing silently.

* **Cameos otherwise come from `artmd.ini`**, which TraitExt does not process, so a cameo
  cannot be set directly — only inherited via `Image=` (or kept, the default).
