#include "ModNerfHerder.h"
#include <algorithm>
#include <cmath>
#include "ScriptMgr.h"
#include "Formulas.h"
#include "Config.h"
#include "World.h"
#include "WorldPacket.h"
#include "Unit.h"
#include "Creature.h"
#include "Player.h"
#include "Unit.h"
#include "Pet.h"
#include "Chat.h"
#include "SpellAuraEffects.h"
#include "Spell.h"
#include "SpellAuras.h"
#include "SpellInfo.h"
#include "SpellMgr.h"
#include "GameTime.h"
#include "Random.h"
#include "Log.h"
#include <unordered_map>

// NpcBots test that also compiles on a core WITHOUT NpcBots: the virtual Object::IsNPCBotOrPet() only exists in the NpcBots fork; where it is missing this is always false.
namespace
{
    template <typename U> auto NhIsBotUnit(U* u, int) -> decltype(u->IsNPCBotOrPet()) { return u->IsNPCBotOrPet(); }
    template <typename U> bool NhIsBotUnit(U*, long) { return false; }
}

uint32_t NerfHerder_Enabled = 0;
uint32_t NerfHerder_PlayerLevelEnabled = 0;
uint32_t NerfHerder_ZoneLevelEnabled = 0;
uint32_t NerfHerder_MaxPlayerLevel = 80;

uint32_t NerfHerder_PartyNerf_Enabled = 0;
float NerfHerder_PartyNerf_Exponent = 1.75f; // CUSTOM(whipowill:partycurve) 1 = plain level ratio, higher = steeper
uint32_t NerfHerder_RaidFixes_Enabled = 0;

uint32_t NerfHerder_Heroics_Enabled = 0;
float NerfHerder_Heroics_DamageRate = 0;

class NerfHerderConfig : public WorldScript
{
public:
    NerfHerderConfig() : WorldScript("NerfHerderConfig") {}

    void OnBeforeConfigLoad(bool reload)
    {
        if (!reload)
        {
            SetInitialWorldSettings();
        }
    }

    void SetInitialWorldSettings()
    {
        // pull configs
        NerfHerder_MaxPlayerLevel = sConfigMgr->GetOption<int>("MaxPlayerLevel", 80); // <-- from worldserver.conf
        NerfHerder_Enabled = sConfigMgr->GetOption<int>("NerfHerder.Enabled", 0);
        NerfHerder_PlayerLevelEnabled = sConfigMgr->GetOption<int>("NerfHerder.PlayerLevelEnabled", 0);
        NerfHerder_ZoneLevelEnabled = sConfigMgr->GetOption<int>("NerfHerder.ZoneLevelEnabled", 0);

        NerfHerder_PartyNerf_Enabled = sConfigMgr->GetOption<int>("NerfHerder.PartyNerfEnabled", 0);
        NerfHerder_PartyNerf_Exponent = std::clamp(sConfigMgr->GetOption<float>("NerfHerder.PartyNerfExponent", 1.75f), 1.0f, 4.0f);
        NerfHerder_RaidFixes_Enabled = sConfigMgr->GetOption<int>("NerfHerder.RaidFixesEnabled", 0);

        NerfHerder_Heroics_Enabled = sConfigMgr->GetOption<int>("NerfHerder.Heroics.Enabled", 0);
        NerfHerder_Heroics_DamageRate = sConfigMgr->GetOption<float>("NerfHerder.Heroics.DamageRate", 0);
    }
};

class NerfHerderCreatureInfo : public DataMap::Base
{
public:
    NerfHerderCreatureInfo() {}

    uint32_t is_brand_new = 1;
    uint32_t is_altered = 0;
    uint32_t world_checked = 0; // the world nerf was looked at once since this creature entered the world; from then on only creatures that were ever nerfed are revisited
    uint32_t auras_stuck = 0; // the nerf auras were really on it after the last nerf (some creatures may be immune): only then a missing aura means "gone, put it back"

    uint32_t original_level = 0;
    uint32_t forced_party_level = 0; // .nerf party <level>: test switch, the party nerf acts as if the lowest party member had this level (0 = off)
    uint32_t original_health = 0;
    uint32_t original_armor = 0;

    uint32_t new_level = 0;
};

struct TownData {
    uint32_t teamID; // 0=neutral, 1=alliance, 2=horde
    uint32_t isCapitolCity; // 0=false, 1=true
};

struct ZoneData {
    uint32_t minLevel;
    uint32_t maxLevel;
};

// zone_id, aura_id
struct raidDisallowedAurasData {
    uint32_t map_id;
    uint32_t aura_id; // spell id
};

// zone_id, unit_id
struct raidDisallowedMobsData {
    uint32_t map_id;
    uint32_t creature_id;
};

// zone_id, unit_id, health % to start bleeding, heath % stop bleeding, amount to bleed per second
struct raidBleedingMobsData {
    uint32_t map_id;
    uint32_t creature_id;
    uint32_t health_percentage_start;
    uint32_t health_percentage_stop;
    float damage;
};

// map_id, creature_id, multiplier (.1 = 90% reduction)
struct raidHealMultiMobsData {
    uint32_t map_id;
    uint32_t creature_id;
    float multi;
};

// zone_id, unit_id, dmg multi (.1 = 90% reduction)
struct raidDmgMultiMobsData {
    uint32_t map_id;
    uint32_t creature_id;
    float multi;
};

// zone_id, unit_id, spell_id, dmg multi
struct raidDmgMultiSpellsData {
    uint32_t map_id;
    uint32_t creature_id;
    uint32_t spell_id;
    float multi;
};

class NerfHerderHelper
{
public:
    static std::unordered_map<uint32_t, ZoneData> zoneDataMap;
    static std::unordered_map<uint32_t, TownData> townDataMap;

    static std::vector<raidDisallowedAurasData> raidDisallowedAurasMap;
    static std::vector<raidDisallowedMobsData> raidDisallowedMobsMap;
    static std::vector<raidDisallowedMobsData> raidKillAtOneHpMobsMap;
    static std::vector<raidBleedingMobsData> raidBleedingMobsMap;
    static std::vector<raidHealMultiMobsData> raidHealMultiMobsMap;
    static std::vector<raidDmgMultiMobsData> raidDmgMultiMobsMap;
    static std::vector<raidDmgMultiSpellsData> raidDmgMultiSpellsMap;

    // The DataMap key is a std::string: a literal here would build (and heap-allocate, it is longer than the small-string buffer) a new string on EVERY
    // call, and this is called for every creature on every update. One shared string instead.
    static NerfHerderCreatureInfo* GetInfo(Unit* unit)
    {
        static std::string const key = "NerfHerderCreatureInfo";
        return unit->CustomData.GetDefault<NerfHerderCreatureInfo>(key);
    }

    // The raid-fix tables above are lists that were scanned in full for every hit and every creature update. These indexes (built once in
    // BuildRaidIndex(), called from AddSC) give only the entries of the map the unit is on, which is empty almost everywhere.
    template <class T> using MapIndex = std::unordered_map<uint32_t, std::vector<T const*>>;
    static MapIndex<raidDisallowedAurasData> raidDisallowedAurasByMap;
    static MapIndex<raidDisallowedMobsData> raidDisallowedMobsByMap;
    static MapIndex<raidDisallowedMobsData> raidKillAtOneHpMobsByMap;
    static MapIndex<raidBleedingMobsData> raidBleedingMobsByMap;
    static MapIndex<raidHealMultiMobsData> raidHealMultiMobsByMap;
    static MapIndex<raidDmgMultiMobsData> raidDmgMultiMobsByMap;
    static MapIndex<raidDmgMultiSpellsData> raidDmgMultiSpellsByMap;

    template <class T> static std::vector<T const*> const& ForMap(MapIndex<T> const& index, uint32_t mapId)
    {
        static std::vector<T const*> const none;
        auto it = index.find(mapId);
        return it == index.end() ? none : it->second;
    }

    template <class T> static MapIndex<T> BuildMapIndex(std::vector<T> const& rows)
    {
        MapIndex<T> index;
        for (T const& row : rows)
            index[row.map_id].push_back(&row);
        return index;
    }

    static void BuildRaidIndex();

    static uint32_t IsFieldAgent(Creature* creature)
    {
        // this will get the area id (as opposed to zone id or map id)
        uint32_t area_id = creature->GetAreaId();

        // find any NPC NOT in an alliance/horde town
        if (NerfHerderHelper::townDataMap.find(area_id) == NerfHerderHelper::townDataMap.end())
        {
            // not in a town, mark as false
            return 0;
        }

        // yes, this npc is in a faction town
        return 1;
    }

    static uint32_t GetZoneLevel(Creature* creature)
    {
        uint32_t zone_id = creature->GetZoneId();

        auto it = NerfHerderHelper::zoneDataMap.find(zone_id);
        if (it == NerfHerderHelper::zoneDataMap.end())
            return 0;

        return it->second.maxLevel;
    }

    static int32_t GetNerfValueHP(uint32_t /*current_health*/)
    {
        return 0; // disable this for now, never nerf health

        // no longer nerfing npcs based on high health, going to
        // nerf world bosses individually instead.

        /*
        if (!NerfHerder_WorldEvent_Enabled) return 0;
        if (!NerfHerder_WorldEvent_MaxHealth) return 0;
        if (current_health <= NerfHerder_WorldEvent_MaxHealth) return 0;

        // Calculate health ratio based on max_allowed_health
        float health_ratio = static_cast<float>(NerfHerder_WorldEvent_MaxHealth) / static_cast<float>(current_health);

        // Calculate health nerf percentage
        int32_t health_nerf = static_cast<int>((1.0f - health_ratio) * 100.0f);

        // Ensure the nerf is within the -1 to -99 range
        health_nerf = std::min(-1, std::max(-99, -health_nerf));

        // Return
        return health_nerf;
        */
    }

    // exponent 1 = the plain level ratio (the old behaviour, used by the creature nerfs). The player party nerf passes NerfHerder.PartyNerfExponent:
    // damage kept = ratio ^ exponent, so the cut is -(1 - ratio^exponent) * 100. It is smooth, 0 at equal levels, always inside (-100, 0) (no clamp needed
    // to stay legal), and grows faster than the ratio the further apart the levels are, as player damage does with level (gear, talents, ratings).
    static int32_t GetNerfValue(uint32_t current_level, uint32_t new_level, float exponent = 1.0f)
    {
        // calc proportional level change
        float ratio = static_cast<float>(new_level) / static_cast<float>(current_level);
        if (exponent != 1.0f && ratio < 1.0f)
            ratio = std::pow(ratio, exponent);

        // calc nerf multiplier (negative)
        float multiplier = -100 + (ratio * 100);

        // (owner, 2026-12-06: the old extra x1.25 "for exponential differences" is gone, it pushed a 70 with a 10 to -107% -> -99%; the plain level ratio gives about -85%)

        // make it an integer
        int32_t negative_multiplier = static_cast<int>(multiplier);

        // check for errors
        if (negative_multiplier > 0) negative_multiplier = -1;
        if (negative_multiplier < -100) negative_multiplier = -99;

        // return
        return negative_multiplier;
    }

    // True once a second for every unit, each in its own part of the second so that they do not all come at once. This runs for every unit on every
    // update: it only looks at the clock, nothing is looked up or stored. diff = the time since the unit's last update.
    static bool OncePerSecond(Unit* unit, uint32 diff)
    {
        uint64 const now = uint64(GameTime::GetGameTimeMS().count()) + uint64(unit->GetGUID().GetCounter()) * 37;
        return now % 1000 < diff;
    }

    static void ResetCreatureWorld(Creature* creature)
    {
        if (creature->isDead()) return; // go no further

        // load info
        NerfHerderCreatureInfo *creatureInfo = NerfHerderHelper::GetInfo(creature);

        // if not a modified creature, bail...
        if (!creatureInfo->is_altered) return;

        // we would reset if the auras are gone (an evade drops them all), or if respawned. Asking "is it evading?" here is not enough: this runs once a second,
        // and a creature close to its home is back before anybody asks.
        if ((creatureInfo->auras_stuck && !creature->HasAura(89502)) || creatureInfo->new_level != creature->GetLevel())
        {
            // amend logs
            creatureInfo->is_altered = 0;

            // nerf auras
            uint32_t HpAura = 89501;
            uint32_t DamageDoneTakenAura = 89502;
            uint32_t BaseStatAura = 89503;
            uint32_t AbsorbAura = 89505;
            uint32_t HealingAura = 89506;
            uint32_t PhysicalDamageTakenAura = 89507;

            // remove auras
            creature->RemoveAura(HpAura);
            creature->RemoveAura(DamageDoneTakenAura);
            creature->RemoveAura(BaseStatAura);
            creature->RemoveAura(AbsorbAura);
            creature->RemoveAura(HealingAura);
            creature->RemoveAura(PhysicalDamageTakenAura);

            // reset level
            creature->SetLevel(creatureInfo->original_level); // happens so fast you never see it
        }
    }

    static void UpdateCreatureWorld(Creature* creature, uint32_t new_level)
    {
        // load info
        NerfHerderCreatureInfo *creatureInfo = NerfHerderHelper::GetInfo(creature);

        // if creature is already altered, bail...
        if (creatureInfo->is_altered) return;

        // if first time...
        if (creatureInfo->is_brand_new)
        {
            // log original numbers
            creatureInfo->original_level = creature->GetLevel();
            creatureInfo->original_health = creature->GetMaxHealth();
            creatureInfo->original_armor = creature->GetArmor();

            // mark as not new anymore
            creatureInfo->is_brand_new = 0;
        }

        // log changes (every time: the allowed level can differ from the last one, in another zone)
        creatureInfo->new_level = new_level;

        // get nerf multiplier
        int32_t negative_multiplier_hp = NerfHerderHelper::GetNerfValueHP(creatureInfo->original_health);
        int32_t negative_multiplier = NerfHerderHelper::GetNerfValue(creatureInfo->original_level, new_level);
        int32_t positive_multiplier = -1 * negative_multiplier;

        // make sure numbers make sense
        if (negative_multiplier > 0) negative_multiplier = -1;
        if (negative_multiplier < -100) negative_multiplier = -99;
        if (negative_multiplier_hp > 0) negative_multiplier_hp = -1;
        if (negative_multiplier_hp < -100) negative_multiplier_hp = -99;

        // some assumptions here:
        // the proportional difference between a lvl 80 and lvl 60 is 25%, but
        // the dmg done by a lvl 80 is not only 25% higher than a lvl 60, it's
        // probably closer to 3x as much!  so our nerf needs to not be a linear
        // or proportional nerf, it needs to curve.
        // AT THE PRESENT TIME I WILL DO NOTHING
        // https://us.forums.blizzard.com/en/wow/t/a-look-back-at-health-values/587645

        // nerf auras
        uint32_t HpAura = 89501;
        uint32_t DamageDoneTakenAura = 89502;
        //uint32_t BaseStatAura = 89503;
        uint32_t AbsorbAura = 89505;
        uint32_t HealingAura = 89506;
        uint32_t PhysicalDamageTakenAura = 89507;

        // You can't mix HpAura and BaseStatAura????  HpAura cannot be removed after it's given.

        // nerf their damage done, base stats, absorbsion, and healing done
        creature->CastCustomSpell(creature, HpAura, &negative_multiplier_hp, NULL, NULL, true, NULL, NULL, creature->GetGUID());
        creature->CastCustomSpell(creature, DamageDoneTakenAura, 0, &negative_multiplier, NULL, true, NULL, NULL, creature->GetGUID());
        //creature->CastCustomSpell(creature, BaseStatAura, &negative_multiplier, &negative_multiplier, &negative_multiplier, true, NULL, NULL, creature->GetGUID());
        creature->CastCustomSpell(creature, AbsorbAura, &negative_multiplier, NULL, NULL, true, NULL, NULL, creature->GetGUID());
        creature->CastCustomSpell(creature, HealingAura, &negative_multiplier, NULL, NULL, true, NULL, NULL, creature->GetGUID());
        creature->CastCustomSpell(creature, PhysicalDamageTakenAura, &positive_multiplier, NULL, NULL, true, NULL, NULL, creature->GetGUID());

        // set new level
        creature->SetLevel(new_level, false); // flag false to bypass any hooray animations

        // amend logs
        creatureInfo->is_altered = 1;
        creatureInfo->auras_stuck = creature->HasAura(DamageDoneTakenAura) ? 1 : 0;
    }

    static void ProcessCreatureWorld(Creature* creature)
    {
        // catch errors
        if (!NerfHerder_Enabled) return;

        // catch errors
        if (!creature) return;
        if (creature->IsPlayer() || creature->IsPet()) return;

        // DO NOT RUN ON NPC BOTS (no-op on a core without NpcBots)
        if (NhIsBotUnit(creature, 0)) return;

        // do not run in instances
        if (creature->GetMap()->IsDungeon() || creature->GetMap()->IsRaid() || creature->GetMap()->IsBattlegroundOrArena()) return;

        // load info
        NerfHerderCreatureInfo *creatureInfo = NerfHerderHelper::GetInfo(creature);

        // reset (this checks a mob to see if they need to be renerfed, and will do so)
        NerfHerderHelper::ResetCreatureWorld(creature);

        // if not a modified creature (we only will do this once)...
        if (!creatureInfo->is_altered)
        {
            // init
            uint32_t max_level;

            // determine alliance / horde npcs in the world
            uint32_t is_field_agent = NerfHerderHelper::IsFieldAgent(creature);

            // if max zone level is enabled...
            if (NerfHerder_ZoneLevelEnabled)
            {
                if (is_field_agent) // this won't catch goblin guards in gadgetzan bc it's not faction?
                {
                    // get max level for zone
                    max_level = NerfHerderHelper::GetZoneLevel(creature);

                    // if valid
                    if (max_level && max_level >= 10)
                    {
                        // if creature is too high...
                        if (creature->GetLevel() > max_level)
                        {
                            // nerf em
                            NerfHerderHelper::UpdateCreatureWorld(creature, max_level); // don't add additional nerf to these guys
                        }
                    }
                }
            }

            // if max player level is enabled...
            if (NerfHerder_PlayerLevelEnabled)
            {
                // what is max level allowed
                max_level = NerfHerder_MaxPlayerLevel;

                // if valid
                if (max_level && max_level >= 10)
                {
                    // if creature is too high...
                    if (creature->GetLevel() > max_level)
                    {
                        // calc new max level
                        max_level = creature->isElite() ? max_level : max_level - 5;

                        // nerf em
                        NerfHerderHelper::UpdateCreatureWorld(creature, max_level);
                    }
                }
            }
        }
    }

    static void ResetPlayerParty(Player* creature)
    {
        // if not a modified creature, bail...
        if (!creature->HasAura(89501) && !creature->HasAura(89502) && !creature->HasAura(89503) && !creature->HasAura(89504) && !creature->HasAura(89505) && !creature->HasAura(89506) && !creature->HasAura(89507) && !creature->HasAura(89509))
            return;

        // load info
        NerfHerderCreatureInfo *creatureInfo = NerfHerderHelper::GetInfo(creature);

        // if not a modified creature, bail...
        //if (!creatureInfo->is_altered) return;

        // tell the player (chat only)
        if (creature->GetSession())
            ChatHandler(creature->GetSession()).SendSysMessage("NerfHerder: party nerf OFF.");

        // nerf auras
        uint32_t HpAura = 89501;
        uint32_t DamageDoneTakenAura = 89502;
        uint32_t BaseStatAura = 89503;
        uint32_t AbsorbAura = 89505;
        uint32_t HealingAura = 89506;
        uint32_t PhysicalDamageTakenAura = 89507;

        // remove auras
        creature->RemoveAura(HpAura);
        creature->RemoveAura(DamageDoneTakenAura);
        creature->RemoveAura(AbsorbAura);
        creature->RemoveAura(BaseStatAura);
        creature->RemoveAura(HealingAura);
        creature->RemoveAura(89509);                     // the party nerf's healing DONE aura
        creature->RemoveAura(PhysicalDamageTakenAura);
        creature->RemoveAura(89504);                     // leftover rage amplifier from before it moved to wow-acore-mod-endless-rage

        // amend logs
        creatureInfo->new_level = 0;
        creatureInfo->is_altered = 0;
    }

    static void UpdatePlayerParty(Player* creature, uint32_t new_level)
    {
        // load info
        NerfHerderCreatureInfo *creatureInfo = NerfHerderHelper::GetInfo(creature);

        // if we don't need to make a change, bail -- but only while the auras are really still on the player: a zone / instance change (or anything else
        // that drops them) must not leave the nerf missing just because we remember having applied it
        if (creatureInfo->new_level == new_level &&
            creature->HasAura(89501) && creature->HasAura(89502) && creature->HasAura(89509) && creature->HasAura(89507))
            return;

        // calc nerf value
        //int32_t negative_multiplier_hp = NerfHerderHelper::GetNerfValueHP(creature->GetMaxHealth());
        int32_t negative_multiplier = NerfHerderHelper::GetNerfValue(creature->GetLevel(), new_level, NerfHerder_PartyNerf_Exponent); // CUSTOM(whipowill:partycurve)
        int32_t positive_multiplier = -1 * negative_multiplier;

        // tell the player (chat only), but only when the level changes: this point is also reached every second when the auras are missing
        // (e.g. they did not stick while on a taxi flight), and that spammed the chat
        if (creature->GetSession() && creatureInfo->new_level != new_level)
            ChatHandler(creature->GetSession()).PSendSysMessage("NerfHerder: party nerf ON ({}%, lowest party level {}).", negative_multiplier, new_level);

        // nerf auras
        uint32_t HpAura = 89501;
        uint32_t DamageDoneTakenAura = 89502;
        //uint32_t BaseStatAura = 89503;
        uint32_t AbsorbAura = 89505;
        uint32_t HealingAura = 89506;
        uint32_t PhysicalDamageTakenAura = 89507;

        // nerf their damage done, base stats, absorbsion, and healing done
        creature->CastCustomSpell(creature, HpAura, &negative_multiplier, NULL, NULL, true, NULL, NULL, creature->GetGUID());
        creature->CastCustomSpell(creature, DamageDoneTakenAura, 0, &negative_multiplier, NULL, true, NULL, NULL, creature->GetGUID());
        //creature->CastCustomSpell(creature, BaseStatAura, &negative_multiplier, &negative_multiplier, &negative_multiplier, true, NULL, NULL, creature->GetGUID());
        // NO 89505 on the player party nerf (owner, 2026-12-06: asked to drop whatever touches mana regen). 89505 is NOT an absorb aura, whatever its name says: it is
        // SPELL_AURA_ADD_PCT_MODIFIER / SPELLMOD_ALL_EFFECTS with an empty class mask, which the core applies to EVERY spell the player casts (SpellInfo::IsAffected),
        // so it cut the effect of all own spells by X%: heals, shields and spells that give mana (Innervate, Life Tap, Mana Tide...) - and spell damage a second time
        // on top of 89502. Clear one left over from before this change:
        creature->RemoveAura(AbsorbAura);
        creature->RemoveAura(89504); // same for the old rage amplifier (now wow-acore-mod-endless-rage)
        // 89506 (HealingAura) is SPELL_AURA_MOD_HEALING_PCT: healing RECEIVED. On a player that only cut the heals the player gets, not the heals they cast (2026-12-13).
        // The player party nerf now uses 89509 (SPELL_AURA_MOD_HEALING_DONE_PERCENT, healing DONE) and clears a leftover 89506.
        uint32_t HealingDoneAura = 89509;
        creature->RemoveAura(HealingAura);
        creature->CastCustomSpell(creature, HealingDoneAura, &negative_multiplier, NULL, NULL, true, NULL, NULL, creature->GetGUID());
        creature->CastCustomSpell(creature, PhysicalDamageTakenAura, &positive_multiplier, NULL, NULL, true, NULL, NULL, creature->GetGUID());

        // (the rage refund for warriors / bears moved to the separate wow-acore-mod-endless-rage module, 2026-12-10)

        // NOTE (2026-12-05, owner testing): the casts above hand the nerf values to the game as spell values (CastCustomSpell), and that is how this module
        // has always applied them. On the PLAYER party nerf the auras came out on the player, but with an amount of 0 on every effect (even effect 1 of
        // 89502, whose own spell data says +100): they were present and did nothing; max health and damage did not change. Seen with `.nerf auras` /
        // a temporary read-back of aura->GetEffect(i)->GetAmount(). Setting each effect's amount directly after the cast (ChangeAmount, which also
        // recalculates the stat the aura modifies) made the party nerf work, with a real friend and with `.nerf party <level>`.
        // WHY the amounts were 0 is NOT known: nothing in the core's amount code (SpellEffectInfo::CalcValue, AuraEffect::CalculateAmount) or in the modules
        // zeroes them. Where the same cast style still works, it was left alone: the creature world nerf (UpdateCreatureWorld; a town guard showed its
        // damage / absorb / healing auras with values; its health aura is 0 on purpose, GetNerfValueHP) and the Savage Roar buff (89508, reads 30 in cat form).
        // If the party nerf ever reads 0 again, check `.nerf auras` first. Effect 1 of the damage spell keeps its own value from the spell data.
        auto setAmount = [creature](uint32_t id, uint8 effIndex, int32_t value)
        {
            if (Aura* aura = creature->GetAura(id))
                if (aura->HasEffect(effIndex))
                    aura->GetEffect(effIndex)->ChangeAmount(value);
        };
        setAmount(HpAura, 0, negative_multiplier);
        if (SpellInfo const* dmgInfo = sSpellMgr->GetSpellInfo(DamageDoneTakenAura))
            setAmount(DamageDoneTakenAura, 0, dmgInfo->Effects[0].CalcValue(creature));
        setAmount(DamageDoneTakenAura, 1, negative_multiplier);
        setAmount(HealingDoneAura, 0, negative_multiplier);
        setAmount(PhysicalDamageTakenAura, 0, positive_multiplier);

        // prob need to amend player pet too??

        // amend logs
        creatureInfo->new_level = new_level;
        creatureInfo->is_altered = 1;
    }

    static void ProcessPlayerParty(Player* creature)
    {
        // catch errors
        if (!NerfHerder_Enabled) return;
        if (!NerfHerder_PartyNerf_Enabled) return;

        // catch errors
        if (!creature) return;
        if (creature->isDead()) return;

        // test switch (.nerf party <level>): act as if the lowest party member had that level, group or not
        if (uint32_t const forced = NerfHerderHelper::GetInfo(creature)->forced_party_level)
        {
            if (forced < creature->GetLevel())
                NerfHerderHelper::UpdatePlayerParty(creature, forced);
            else
                NerfHerderHelper::ResetPlayerParty(creature);
            return;
        }

        // if in a group (and not in a battleground)...
        if (Group* group = creature->GetGroup())
        {
            if (!group->isRaidGroup() && !creature->GetMap()->IsBattlegroundOrArena())
            {
                uint32_t lowestLevel = creature->GetLevel(); // Initialize with the current player's level

                for (GroupReference* itr = group->GetFirstMember(); itr != nullptr; itr = itr->next())
                {
                    Player* member = itr->GetSource();
                    if (member)
                    {
                        if (member->GetLevel() < lowestLevel)
                        {
                            lowestLevel = member->GetLevel();
                        }
                    }
                }

                // if lowest lvl teammate is more than 5 levels below you...
                if (lowestLevel + 5 < creature->GetLevel()) // not "level - 5": below level 5 that wrapped around, and everybody in a group was nerfed
                {
                    NerfHerderHelper::UpdatePlayerParty(creature, lowestLevel);
                }
                else
                {
                    NerfHerderHelper::ResetPlayerParty(creature);
                }
            }
            else
            {
                NerfHerderHelper::ResetPlayerParty(creature);
            }
        }
        else
        {
            NerfHerderHelper::ResetPlayerParty(creature);
        }
    }

    static uint32 NerfIncomingHeals(Unit* patient, Unit* /*healer*/, uint32 amount, uint32 /*spellID*/ = 0)
    {
        float famount = static_cast<float>(amount);

        // catch errors...
        if (!patient) return static_cast<uint32>(amount);

        // if custom end game fixes...
        if (NerfHerder_RaidFixes_Enabled)
        {
            // enact custom healing multipliers
            for (const auto* entryp : NerfHerderHelper::ForMap(NerfHerderHelper::raidHealMultiMobsByMap, patient->GetMapId()))
            {
                const auto& entry = *entryp;
                if (patient->GetEntry() == entry.creature_id)
                {
                    famount = famount * entry.multi;
                }
            }
        }

        return static_cast<uint32>(famount);
    }

    static uint32 NerfIncomingDamage(Unit* victim, Unit* attacker, uint32 damage, uint32 spellID = 0)
    {
        float fdamage = static_cast<float>(damage);

        // catch errors...
        if (!victim || !attacker) return static_cast<uint32>(fdamage);

        // if heroic...
        if (NerfHerder_Heroics_Enabled)
        {
            if (victim->GetMap()->IsHeroic())
            {
                // if player or npcbot or pet of either
                bool isPlayerOrBotControlled = false;

                // We don't want ourselves to be nerfed in heroic instances!

                if (attacker->IsPlayer() || NhIsBotUnit(attacker, 0))
                    isPlayerOrBotControlled = true;

                // pets, and also totems and other helpers
                if (Unit* owner = attacker->GetOwner())
                {
                    if (owner->IsPlayer() || NhIsBotUnit(owner, 0))
                        isPlayerOrBotControlled = true;
                }

                if (!isPlayerOrBotControlled)
                {
                    fdamage = fdamage * NerfHerder_Heroics_DamageRate;
                }
            }
        }

        // if custom end game fixes...
        if (NerfHerder_RaidFixes_Enabled)
        {
            // enact custom damage multipliers
            for (const auto* entryp : NerfHerderHelper::ForMap(NerfHerderHelper::raidDmgMultiMobsByMap, victim->GetMapId()))
            {
                const auto& entry = *entryp;
                if (attacker->GetEntry() == entry.creature_id)
                {
                    fdamage = fdamage * entry.multi;
                }
            }

            // enact custom spell damage multipliers
            for (const auto* entryp : NerfHerderHelper::ForMap(NerfHerderHelper::raidDmgMultiSpellsByMap, victim->GetMapId()))
            {
                const auto& entry = *entryp;
                if ((attacker->GetEntry() == entry.creature_id || !entry.creature_id) && spellID == entry.spell_id)
                {
                    fdamage = fdamage * entry.multi;
                }
            }

            // if dungeon or raid...
            if (victim->GetMap()->IsDungeon() || victim->GetMap()->IsRaid())
            {
                // kara chess event horde king
                if (victim->GetEntry() == 21752)
                {
                    fdamage = 0; // you can't lose
                }

                // kara chess event (any alliance piece)
                if (victim->GetEntry() == 21684 || victim->GetEntry() == 17211 || victim->GetEntry() == 21160 || victim->GetEntry() == 21664 || victim->GetEntry() == 21682|| victim->GetEntry() == 21683)
                {
                    fdamage = fdamage * 10;
                }

                // sunwell kalecgos fight
                if (victim->GetEntry() == 24891)
                {
                    // human for of kalecgos cannot die
                    fdamage = 0;
                }
                if (attacker->GetEntry() == 24891)
                {
                    // human form of kalecgos cannot damage either
                    fdamage = 0;
                }
            }

            // if world...
            if (!victim->GetMap()->IsDungeon() && !victim->GetMap()->IsRaid() && !victim->GetMap()->IsBattlegroundOrArena())
            {
                // World Faction Leaders
                // Horde: Thrall (4949), Lady Sylvanis (10181), Cairne Bloodhoof (3057), Lor'themar Theron (16802)
                // Alliance: King Varian (29611), King Mangi (2784), Tyrande Whisperwind (7999), Prophet Velen (17468)
                if (attacker->GetEntry() == 4949 || attacker->GetEntry() == 10181 || attacker->GetEntry() == 3057 || attacker->GetEntry() == 16802 || attacker->GetEntry() == 29611 || attacker->GetEntry() == 2784 || attacker->GetEntry() == 7999 || attacker->GetEntry() == 17468)
                {
                    if (NerfHerder_MaxPlayerLevel <= 60)
                        fdamage = fdamage * 0.33;

                    else if (NerfHerder_MaxPlayerLevel > 60 && NerfHerder_MaxPlayerLevel <= 70)
                        fdamage = fdamage * 0.66;
                }
            }
        }

        return static_cast<uint32>(fdamage);
    }
};

/*
Best place to lookup map ids:
https://wago.tools/db2/AreaTable?build=3.4.0.43659&page=1
*/

std::unordered_map<uint32_t, TownData> NerfHerderHelper::townDataMap =
{
    // These are the towns wherein all NPCs will be nerfed to zone appropriate levels.

    // This data may be imperfect and I will fix as I discover mistakes.

    // =================================================
    // Kalimdor
    // =================================================
    // Ashenvale
    {2897, {2, 0}}, // Zoram'gar Outpost
    {415, {1, 0}}, // Astranaar
    {431, {2, 0}}, // Splintertree Post
    {2358, {1, 0}}, // Forest Song
    // Azshara
    // Azuremist Isle
    {3576, {1, 0}}, // Azure Watch
    {3573, {1, 0}}, // Odesyus' Landing
    {3572, {1, 0}}, // Stillpine Hold
    {3557, {1, 1}}, // The Exodar
    // Bloodmist Isle
    {3584, {1, 0}}, // Blood Watch
    {3608, {1, 0}}, // Vindicator's Rest
    // Darkshore
    {442, {1, 0}}, // Auberdine
    // Desolace
    {2408, {2, 0}}, // Shadowprey Village
    {608, {1, 0}}, // Nijel's Point
    // Durotar
    {1637, {2, 1}}, // Orgrimmar
    {362, {2, 0}}, // Razor Hill
    {367, {2, 0}}, // Sen'jin Village
    // Dustwallow Marsh
    {496, {2, 0}}, // Brackenwall Village
    {513, {1, 0}}, // Theramore Isle
    // Felwood
    {1997, {2, 0}}, // Bloodvenom Post
    {2479, {1, 0}}, // Emerald Sanctuary
    {1998, {1, 0}}, // Talonbranch Glade
    // Feralas
    {1116, {1, 0}}, // Feathermoon Stronghold
    {1099, {2, 0}}, // Camp Mojache
    // Moonglade
    // Nighthaven -- considered a neutral town
    // Mulgore
    {1638, {2, 1}}, // Thunder Bluff
    {1639, {2, 1}}, // Thunder Bluff
    {1640, {2, 1}}, // Thunder Bluff
    {1641, {2, 1}}, // Thunder Bluff
    {222, {2, 0}}, // Bloodhoof Village
    // Silithus
    // Cenarion Hold -- considered a neutral town
    // Stonetalon Mountains
    {2539, {2, 0}}, // Malaka'jin
    {460, {2, 0}}, // Sun Rock Retreat
    {467, {1, 0}}, // Stonetalon Peak
    // Tanaris
    // Teldrassil
    {1657, {1, 1}}, // Darnassus
    {186, {1, 0}}, // Dolanaar
    {256, {1, 0}}, // Aldrassil
    // The Barrens
    {380, {2, 0}}, // Crossroads
    {378, {2, 0}}, // Camp Taurajo
    // Thousand Needles
    {484, {2, 0}}, // Freewind Post
    {489, {1, 0}}, // Thalanaar
    // Un'goro Crater
    //{541, {0, 0}}, // Marshal's Refuge - considered a neutral town
    // Winterspring
    // =================================================
    // Eastern Kingdoms
    // =================================================
    // Alterac Mountains
    // Arathi Highlands
    {320, {1, 0}}, // Refuge Pointe
    {321, {2, 0}}, // Hammerfall
    // Badlands
    {340, {2, 0}}, // Kargath
    // Blasted Lands
    {1438, {1, 0}}, // Nethergarde Keep
    // Burning Steppes
    {2418, {1, 0}}, // Morgan's Vigil
    // Deadwind Pass
    // Dun Morogh
    {77, {1, 0}}, // Anvilmar
    {131, {1, 0}}, // Kharanos
    {1537, {1, 1}}, // Ironforge
    {189, {1, 0}}, // Steelgrill's Depot
    // Duskwood
    {42, {1, 0}}, // Darkshire
    // Eastern Plaguelands
    // Light's Hope Chapel - considered a neutral town
    // Elwynn Forest
    {87, {1, 0}}, // Goldshire
    {1519, {1, 1}}, // Stormwind
    {4411, {1, 1}}, // Stormwind Harbor
    {24, {1, 0}}, // Northshire Abbey
    // Eversong Woods
    {3487, {1, 1}}, // Silvermoon City
    {3665, {1, 0}}, // Falconwing Square
    // Ghostlands
    {3488, {2, 0}}, // Tranquillien
    // Hillsbrad Foothills
    {271, {1, 0}}, // Southshore
    {2369, {1, 0}}, // Southshore
    {272, {2, 0}}, // Tauren Mill
    {2368, {2, 0}}, // Tauren Mill
    // Isle of Quel'Danas
    // Loch Modan
    {144, {1, 0}}, // Thelsamar
    // Redridge Mountains
    {69, {1, 0}}, // Lakeshire
    // Searing Gorge
    // Thorium Point - considered a neutral town
    // Silverpine Forest
    {228, {2, 0}}, // The Sepulcher
    // Stranglethorn Vale
    {117, {2, 0}}, // Grom'gol Base Camp
    {99, {1, 0}}, // Rebel Camp
    // Swamp of Sorrows
    {75, {2, 0}}, // Stonard
    // Hinterlands
    {348, {1, 0}}, // Aerie Peak
    {3317, {2, 0}}, // Revantusk Village
    // Tirisfal Glades
    {1497, {2, 1}}, // Undercity
    {159, {2, 0}}, // Brill
    {2118, {2, 0}}, // Brill
    {152, {2, 0}}, // The Bulwark
    {813, {2, 0}}, // The Bulwark
    // Western Plaguelands
    {3197, {1, 0}}, // Chillwind Camp
    // Westfall
    {108, {1, 0}}, // Sentinel Hill
    // Wetlands
    {150, {1, 0}}, // Menethil Harbor
    {269, {1, 0}}, // Dun Algaz (tunnels?)
    // =================================================
    // Outland
    // =================================================
    // Blades Edge Mountains
    {3772, {1, 0}}, // Sylvanaar
    {3769, {2, 0}}, // Thunderlord Stronghold
    // Hellfire Peninsula
    {3536, {2, 0}}, // Thrallmar
    {3538, {1, 0}}, // Honor Hold
    // Nagrand
    {3626, {1, 0}}, // Telaar
    {3613, {2, 0}}, // Garadar
    // Netherstorm
    // Shadowmoon Valley
    {3745, {2, 0}}, // Wildhammer Stronghold
    {3744, {1, 0}}, // Shadowmoon Village
    // Terokkar Forest
    {3684, {1, 0}}, // Allerian Stronghold
    {3683, {2, 0}}, // Stonebreaker Hold
    // Zangamarsh
    {3644, {1, 0}}, // Telredor
    {3645, {2, 0}}, // Zabra'jin
    {3718, {2, 0}}, // Swamprat Post
    // =================================================
    // Northrend
    // =================================================
    // Borean Tundra
    {4122, {2, 0}}, // Bor'gorok Outpost
    {4129, {2, 0}}, // Warsong Hold
    {4037, {2, 0}}, // Taunka'le Village
    {4032, {1, 0}}, // Valiance Keep
    {4108, {1, 0}}, // Fizzcrank Airstrip
    // ?? // Valiance Landing Camp
    // Howling Fjord
    {3981, {1, 0}}, // Valgarde
    {4379, {1, 0}}, // Valgarde
    {3998, {1, 0}}, // Westguard Keep
    {4000, {2, 0}}, // Vengeance Landing
    {4532, {2, 0}}, // Vengeance Landing Inn
    {3991, {2, 0}}, // New Agamand
    {4404, {2, 0}}, // New Agamand Inn
    // Dragonblight
    {4177, {1, 0}}, // Wintergarde Keep
    {4165, {2, 0}}, // Agmar's Hammer
    {14339, {2, 0}}, // Agmar's Hammer (Wintergrasp)
    // Grizzly Hills
    {4204, {1, 0}}, // Amberpine Lodge
    {4159, {1, 0}}, // Westfall Brigade Encampment
    {4206, {2, 0}}, // Conquest Hold
    {4211, {2, 0}}, // Camp Oneqwah
    // Zul'Drak
    // The Argent Stand - considered a neutral town
    // Sholazar Basin
    // Crystalsong Forest
    // Hrothgar's Landing
    // Icecrown
    {4427, {1, 0}}, // Argent Vanguard
    {4501, {1, 0}}, // The Argent Vanguard ??
    {4580, {1, 0}}, // Crusaders' Pinnacle
    {4512, {2, 0}}, // Orgrim's Hammer
    {4477, {2, 0}}, // The Shadow Vault
    // Storm Peaks
    // Wintergrasp
};

// list of zones and the ideal level range
std::unordered_map<uint32_t, ZoneData> NerfHerderHelper::zoneDataMap =
{
    // 1-10
    {3524, {1, 10}}, // Azuremyst Isle
    {1, {1, 10}}, // Dun Morogh
    {14, {1, 10}}, // Durotar
    {12, {1, 10}}, // Elwynn Forest
    {3430, {1, 10}}, // Eversong Woods
    {215, {1, 10}}, // Mulgore
    {141, {1, 10}}, // Teldrassil
    {85, {1, 10}}, // Tirisfal Glades

    // 10-20
    {3525, {10, 20}}, // Bloodmyst Isle
    {148, {10, 20}}, // Darkshore
    {3433, {10, 20}}, // Ghostlands
    {38, {10, 20}}, // Loch Modan
    {130, {10, 20}}, // Silverpine Forest
    {40, {10, 20}}, // Westfall
    {17, {10, 25}}, // Barrens

    // 15-25
    {44, {15, 25}}, // Redridge Mountains
    {406, {15, 27}}, // Stonetalon Mountains

    // 20-30
    {331, {18, 30}}, // Ashenvale
    {10, {18, 30}}, // Duskwood
    {267, {20, 30}}, // Hillsbrad Foothills
    {11, {20, 30}}, // Wetlands

    // 25-35
    {400, {25, 35}}, // Thousand Needles

    // 30-40
    {36, {30, 40}}, // Alterac Mountains
    {45, {30, 40}}, // Arathi Highlands
    {405, {30, 40}}, // Desolace
    {33, {30, 45}}, // Stranglethorn Vale

    // 35-45
    {15, {35, 45}}, // Dustwallow Marsh
    {3, {35, 45}}, // Badlands
    {51, {35, 45}}, // Swamp of Sorrows

    // 40-50
    {357, {40, 50}}, // Feralas
    {47, {40, 50}}, // Hinterlands
    {440, {40, 50}}, // Tanaris

    // 45-55
    {51, {45, 50}}, // Searing Gorge
    {16, {45, 55}}, // Azshara
    {4, {45, 55}}, // Blasted Lands
    {490, {48, 55}}, // Un'goro Crater
    {361, {48, 55}}, // Felwood

    // 50-60
    {38, {50, 58}}, // Burning Steppes
    {28, {51, 58}}, // Western Plaguelands
    {139, {53, 60}}, // Eastern Plaguelands
    {618, {53, 60}}, // Winterspring

    // 55-60
    {609, {55, 58}}, // Plaguelands: The Scarlet Enclave
    {41, {55, 60}}, // Deadwind Pass
    {80, {55, 60}}, // Moonglade
    {261, {55, 60}}, // Silithus
    {36, {55, 60}}, // Blackrock Mountain
    {772, {55, 60}}, // Ahn'Qiraj

    // 60-70
    {3483, {58, 63}}, // Hellfire Peninsula
    {3521, {60, 64}}, // Zangarmarsh
    {3519, {62, 65}}, // Terokkar Forest
    {3518, {64, 67}}, // Nagrand
    {3522, {65, 68}}, // Blade's Edge Mountains
    {3523, {67, 70}}, // Netherstorm
    {3520, {67, 70}}, // Shadowmoon Valley
    {4080, {70, 73}}, // Isle of Quel'Danas

    // 70-80
    {3537, {68, 72}}, // Borean Tundra
    {495, {68, 72}}, // Howling Fjord
    {65, {71, 75}}, // Dragonblight
    {394, {73, 75}}, // Grizzly Hills
    {66, {74, 76}}, // Zul'Drak
    {67, {76, 78}}, // Sholazar Basin
    {2817, {77, 80}}, // Crystalsong Forest
    {4742, {77, 80}}, // Hrothgar's Landing
    {210, {77, 80}}, // Icecrown
    {67, {77, 80}}, // Storm Peaks
    {4197, {77, 80}} // Wintergrasp
};

// auras that will be cancelled in dungeon or raid
std::vector<raidDisallowedAurasData> NerfHerderHelper::raidDisallowedAurasMap =
{
    // zone_id, aura_id
    {532, 30468}, // kara, netherspite domination
    {532, 30466}, // kara, netherspite perserverance
    {532, 30467}, // kara, netherspite serenity
    {532, 30423}, // kara, netherspite domination
    {532, 30421}, // kara, netherspite perserverance
    {532, 30422}, // kara, netherspite serenity
    {550, 34190}, // tempest keep, void reaver arcane orb silence
    {550, 37135}, // tempest keep, domination charm effect
    {550, 36797}, // tempest keep, mind control charm effect
    {548, 37749}, // ssc, consuming madness (demon fight)
    {548, 38112}, // serpenshrine carverns, magic barrier (lady vashj phase 2)
    {534, 31306}, // hyjal summit, anetheron carrion swarm
    {564, 39584}, // black temple, wing clip (from shade of akama adds)
    {564, 41337}, // black temple, reliquary, aura or anger
    {564, 41350}, // black temple, reliquary, aura of desire
    {564, 41292}, // black temple, reliquary, aura of suffering
    //{564, 40251}, // black temple, gorefiend, shadow of death
    {568, 42479}, // zulaman, protective ward (trash mobs cast this)
    {580, 46021}, // sunwell, spectral realm (kalageos)
    //{580, 44806}, // sunwell, crazed rage (kalageos)
    {580, 45150}, // sunwell, meteor slash (brutallus)
    {580, 46394}, // sunwell, burn (brutallus)
    {580, 26662}, // sunwell, berserk (brutallus)
    {580, 45411}, // sunwell, demonic vapor (felmyst)
    {580, 45399}, // sunwell, demonic vapor periodic (felmyst)
    //{580, 45717}, // sunwell, fog of corruption charm 1 (felmyst) <-- dispelling killed player
    //{580, 45726}, // sunwell, fog of corruption charm 2 (felmyst)
    {580, 45342}, // sunwell, conflagration (eredar twins)
    {580, 45996}, // sunwell, darkness (muru)
    {580, 46161}, // sunwell, void blast (void sentinel)
    {580, 45885}, // sunwell, shadow spike (kil'jaeden): removes the -50% healing taken debuff that stacks when players bunch up (the damage is instant and is not affected)

    // note that outland (all zones) have map_id 530
    {530, 32960}, // hellfire peninsula, doom lord kazzak mark of kazzak
    {530, 37128}, // shadowmoon valley, doomwalker mark of death
};

// mobs that will be killed in dungeon or raid
std::vector<raidDisallowedMobsData> NerfHerderHelper::raidDisallowedMobsMap =
{
    // zone_id, unit_id
    {289, 11284}, // scholo, malicia dark shade
    {531, 15728}, // aq40, cthun tentacles (phase 2)
    {531, 15334}, // aq40, cthun tentacles (phase 2)
    {533, 351069}, // naxx60, zombie chow
    {556, 20343}, // sethek halls, charming totem
    {554, 20481}, // mechanar, nethermancer sepethrea raging flames
    {550, 19551}, // tempest keep, ember of alar
    {550, 21364}, // tempest keep, phoenix egg
    //{550, 21362}, // tempest keep, phoenix
    {564, 23111}, // black temple, shadowy construct (gorefiend adds)
    {564, 23498}, // black temple, parasitic shadowfiends (illidan adds)
    {564, 23375}, // black temple, shadow demon (illidan adds)
    {534, 17906}, // hyjal summit, gargoyles (horde camp)
    {534, 17907}, // hyjal summit, frost wyrms (horde camp)
    {580, 25268}, // sunwell, unyeilding dead (felmyst)
    {580, 25851}, // sunwell, volatile fiend
    //{580, 25214}, // sunwell, shadow image (eredar twins)
    {580, 25744}, // sunwell, dark fiend (muru)
    {580, 25824}, // sunwell, void spawn (muru)


};

// mobs that die when they are left at 1 HP in a raid (killed with a real killing blow from a nearby player, so loot, credit and the encounter script work)
std::vector<raidDisallowedMobsData> NerfHerderHelper::raidKillAtOneHpMobsMap =
{
    // map_id, unit_id
    {533, 351035}, // naxx60, gothik the harvester
};

// mobs that will be bled in dungeon or raid
std::vector<raidBleedingMobsData> NerfHerderHelper::raidBleedingMobsMap =
{
    // zone_id, unit_id, health % to start bleeding, heath % stop bleeding, % amount to bleed per second
    {531, 15299, 10, 0, 10}, // aq40, viscidus <-- to skip freeze phase
    {531, 15727, 100, 0, 10}, // aq40, cthun (phase 2)
    {533, 351000, 100, 50, 10}, // naxx60, thaddius
    {550, 19514, 100, 50, 10}, // tempest keep, alar
    {564, 22951, 100, 0, 10}, // black temple, lady malande (buggy stuff here, bleeding is the only solution I could find)
    /*
    This encounter with Illidari Council is buggy!  Lady Malande being alive seems to heal the other
    members no matter what she's doing, just by her being alive.  Every 2 seconds, reset to full health.
    I tried outright killing her, but that bugged the other NPCs.  I tried removing health sharing, that
    didn't work either.  A slight bleed of 10% seemed to be enough to counteract this healing effect.
    And I have all healing turned off on these NPCs anyway!
    */
    {564, 22997, 100, 0, 5}, // black temple, flame of azinoth (illidan adds)
    {580, 24882, 100, 50, 10}, // sunwell, brutallus (after 2 minutes he will lose 60%)
    //{580, 25038, 100, 0, 0.5}, // sunwell, felmyst
    {580, 25798, 100, 0, 5}, // shadowsword berserker (muru fight)
    {580, 25799, 100, 0, 5}, // shadowsword mage (muru fight)
    {580, 25772, 100, 0, 5}, // void sentinel (muru fight)
    {580, 25708, 100, 0, 15}, // sunwell, sinister reflection (kil'jaeden): copies of the players, they bleed out in about 7 seconds
    {580, 25502, 100, 0, 15}, // sunwell, shield orb (kil'jaeden): bleeds out in about 7 seconds

};

// mobs that cannot heal at all
std::vector<raidHealMultiMobsData> NerfHerderHelper::raidHealMultiMobsMap =
{
    // map_id, entry_id, multiplier (.1 = 90% reduction)
    {531, 15276, 0}, // aq40, twin emperors
    {531, 15275, 0}, // aq40, twin emperors
    {532, 15689, 0}, // kara, netherspite
    {544, 17256, 0}, // magetheridons lair, hellfire channeler
    {544, 18829, 0}, // magetheridons lair, hellfire warder
    {564, 22949, 0}, // black temple, gathios the shatterer (doesn't work??)
    {564, 22950, 0}, // black temple, high nethermancer zerevor (doesn't work??)
    {564, 22951, 0}, // black temple, lady malande (doesn't work??)
    {564, 22952, 0}, // black temple, veras darkshadow (doesn't work??)
    {534, 17808, 0}, // hyjal summit, anetheron
    {530, 18728, 0}, // hellfire peninsula, doom lord kazzak

    // this is essential bc they can evade and reset easily
    {1, 4949, 0}, // horde leader, thrall (4949),
    {0, 10181, 0}, // horde leader, lady sylvanis (10181),
    {1, 3057, 0}, // horde leader, cairne bloodhoof (3057),
    {530, 16802, 0}, // horde leader, lor'themar theron (16802)
    {0, 29611, 0}, // alliance leader, king varian (29611),
    {0, 2784, 0}, // alliance leader, king mangi (2784),
    {1, 7999, 0}, // alliance leader, tyrande whisperwind (7999),
    {530, 17468, 0}, // alliance leader, prophet velen (17468)
};

// damage multiplier for specific mobs
std::vector<raidDmgMultiMobsData> NerfHerderHelper::raidDmgMultiMobsMap =
{
    // zone_id, unit_id, dmg multi (.1 = 90% reduction)
    {533, 351037, 0.5}, // naxx60, four horsemen
    {533, 351038, 0.5}, // naxx60, four horsemen
    {533, 351039, 0.5}, // naxx60, four horsemen
    {533, 351040, 0.5}, // naxx60, four horsemen
    //{556, 18473, 0.5}, // sethek halls, talon king ikiss
    {532, 15689, 0.7}, // kara, netherspite
    {532, 17225, 0.7}, // kara, nightbane
    {544, 17256, 0.5}, // magtheridons lair, hellfire channeler
    {544, 18829, 0.5}, // magtheridons lair, hellfire warderer
    //{564, 22950, 0.5}, // black temple, high nethermancer zerevor
    //{564, 22917, 0.7}, // black temple, illidan <-- special code used elsewhere
    {530, 18728, 0.7}, // hellfire peninsula, doom lord kazzak
    //{530, 17711, 0.7}, // shadowmoon valley, doomwalker
    {548, 21216, 0.7}, // serpentshrine caverns, hydross the unstable
    //{550, 19622, 0.5}, // tempest keep, kaelthas sunstrider
    {564, 22917, 0.8}, // black temple, illidan
    {564, 22997, 0.1}, // black temple, flame of azzinoth
    {580, 24882, 0.8}, // sunwell, brutallus
    //{580, 25166, 0.5}, // sunwell, eredar twin red
    //{580, 25165, 0.5}, // sunwell, eredar twin purple
};

// damage multiplier for specific spells
std::vector<raidDmgMultiSpellsData> NerfHerderHelper::raidDmgMultiSpellsMap =
{
    // If the spell is an AOE, you prob need the caster ID as 0.
    // zone_id, unit_id, spell_id, dmg multi (.1 = 90% reduction)
    {556, 0, 38197, 0.5}, // sethek halls, talon king ikiss, arcane explosion
    {540, 16808, 30739, 0.5}, // shattered halls, warchief kargath bladefist, blade dance
    {552, 0, 36717, 0.3}, // arcatraz, arcatraz sentinel, energy discharge (pulses every second on everyone near it), normal
    {552, 0, 38829, 0.3}, // arcatraz, arcatraz sentinel, energy discharge, heroic
    {552, 0, 36837, 0.3}, // arcatraz, gargantuan abyssal, meteor (split between those it hits, so all of it on somebody standing alone), normal
    {552, 0, 38903, 0.3}, // arcatraz, gargantuan abyssal, meteor, heroic
    {469, 0, 23478, 0.3}, // bwl, vaelastrasz (but comes from allies?), burning adrenaline -- hurt your neighbor version (23478), instakill version (23644)
    {531, 15509, 26053, 0.7}, // aq40, princess huhuran, noxious poison
    {531, 15509, 26050, 0.7}, // aq40, princess huhuran, acid spit
    {531, 15509, 26052, 0.3}, // aq40, princess huhuran, poison bolt
    {531, 0, 26134, 0.1}, // aq40, cthun (but doesn't originate from him?), eye beam
    {531, 0, 26029, 0.1}, // aq40, cthun (but doesn't originate from him?), dark glare
    {533, 351036, 26613, 0.5}, // naxx60, razuvious, unbalancing strike
    {533, 16024, 28322, 0.5}, // naxx60, embalming slime, embalming cloud
    {533, 16027, 28433, 0.1}, // naxx60, living poison, explode
    {533, 351028, 28308, 0.5}, // naxx60, patchwerk, hateful strike
    {533, 0, 28084, 0.5}, // naxx60, thaddius (but not from him), charges
    {533, 0, 28085, 0.5}, // naxx60, thaddius (but not from him), charges
    {533, 0, 29660, 0.5}, // naxx60, thaddius (but not from him), charges
    {533, 0, 28062, 0.5}, // naxx60, thaddius (but not from him), charges
    {533, 0, 28059, 0.5}, // naxx60, thaddius (but not from him), charges
    {533, 0, 29659, 0.5}, // naxx60, thaddius (but not from him), charges
    {533, 16218, 28099, 0.5}, // naxx60, thaddius (this is tesla coil unit), tesla coil shock
    {533, 351000, 28167, 0.5}, // naxx60, thaddius, chain lightning
    {533, 351018, 28524, 0.1}, // naxx60, saphiron, frost breath
    {544, 17256, 30616, 0.5}, // magtheridons lair, magtheridon, blast nova
    {544, 17256, 30613, 0.5}, // magtheridons lair, magtheridon, blast nova
    {550, 19514, 34229, 0}, // tempest keep, alar, flame quills
    {550, 19514, 34269, 0}, // tempest keep, alar, flame quills
    {550, 19514, 34270, 0}, // tempest keep, alar, flame quills
    {550, 19514, 34271, 0}, // tempest keep, alar, flame quills
    {550, 19514, 34272, 0}, // tempest keep, alar, flame quills
    {550, 19514, 34273, 0}, // tempest keep, alar, flame quills
    {550, 19514, 34274, 0}, // tempest keep, alar, flame quills
    {550, 19514, 34275, 0}, // tempest keep, alar, flame quills
    {550, 19514, 34276, 0}, // tempest keep, alar, flame quills
    {550, 19514, 34277, 0}, // tempest keep, alar, flame quills
    {550, 19514, 34278, 0}, // tempest keep, alar, flame quills
    {550, 19514, 34279, 0}, // tempest keep, alar, flame quills
    {550, 19514, 34280, 0}, // tempest keep, alar, flame quills
    {550, 19514, 34281, 0}, // tempest keep, alar, flame quills
    {550, 19514, 34282, 0}, // tempest keep, alar, flame quills
    {550, 19514, 34283, 0}, // tempest keep, alar, flame quills
    {550, 19514, 34284, 0}, // tempest keep, alar, flame quills
    {550, 19514, 34285, 0}, // tempest keep, alar, flame quills
    {550, 19514, 34286, 0}, // tempest keep, alar, flame quills
    {550, 19514, 34287, 0}, // tempest keep, alar, flame quills
    {550, 19514, 34288, 0}, // tempest keep, alar, flame quills
    {550, 19514, 34289, 0}, // tempest keep, alar, flame quills
    {550, 19514, 34314, 0}, // tempest keep, alar, flame quills
    {550, 19514, 34315, 0}, // tempest keep, alar, flame quills
    {550, 19514, 34316, 0}, // tempest keep, alar, flame quills
    {550, 20052, 37123, 0.5}, // tempest keep, crystalcore mechanic, saw blades
    //{550, 19622, 36805, 0.5}, // tempest keep, kaelthas, fireball
    {550, 19622, 36819, 0.5}, // tempest keep, kaelthas, pyroblast
    {550, 0, 36731, 0}, // tempest keep, kaelthas, flamestrike (doesn't originate from boss)
    {564, 0, 40832, 0.4}, // black temple, illidan, flame crash (may not originate from him?)
    {564, 0, 23336, 0.4}, // black temple, illidan, flame crash (may not originate from him?)
    {564, 0, 40611, 0.4}, // black temple, illidan, blaze (may not originate from him?)
    {564, 0, 40834, 0.4}, // black temple, illidan, agonizing flames (may not originate from him?)
    {564, 0, 40932, 0.4}, // black temple, illidan, agonizing flames (may not originate from him?)
    {564, 0, 41078, 0}, // black temple, illidan, shadow blast (may not originate from him?)
    {564, 0, 38085, 0}, // black temple, illidan, shadow blast (may not originate from him?)
    {564, 0, 41126, 0.4}, // black temple, illidan, flame burst (may not originate from him?)
    {564, 0, 41131, 0.4}, // black temple, illidan, flame burst (may not originate from him?)
    {564, 0, 41080, 0}, // black temple, illidan, consume soul (from shadow demons)
    {534, 17968, 31984, 0}, // hyjal summit, archimonde, finger of death
    {534, 17968, 32111, 0}, // hyjal summit, archimonde, finger of death
    {534, 17968, 39369, 0}, // hyjal summit, archimonde, finger of death
    {580, 0, 45235, 0}, // sunwell, twins, blaze
    {580, 0, 45246, 0}, // sunwell, twins, blaze
    {580, 0, 45348, 0.2}, // sunwell, twins, flame touched
    //{580, 0, 45347, 0}, // sunwell, twins, dark touched (this effects healing, so no purpose)
    {580, 0, 45342, 0}, // sunwell, twins, conflagration
    {580, 0, 46768, 0}, // sunwell, twins, conflagration
    {580, 0, 45996, 0}, // sunwell, muru, darkness
    {580, 0, 46161, 0}, // sunwell, void sentinel, void blast
    {580, 0, 45944, 0}, // sunwell, entropius, dark fiend
    {580, 0, 46238, 0}, // sunwell, entropius, singularity (still shakes you around tho)
    {580, 25840, 46285, 0.5}, // sunwell, entropius, negative energy
    {580, 0, 46264, 0.5}, // sunwell, entropius, void black hole
    {580, 0, 45915, 0.8}, // sunwell, kil'jaeden, armageddon (10000 per impact, 9 yd)
    {580, 0, 45885, 0.7}, // sunwell, kil'jaeden, shadow spike (8 yd)
    {580, 0, 45657, 0.5}, // sunwell, kil'jaeden, darkness of a thousand souls (raid-wide)
    {530, 17711, 28167, 0.3}, // shadowmoon valley, doomwalker, chain lightning
};

NerfHerderHelper::MapIndex<raidDisallowedAurasData> NerfHerderHelper::raidDisallowedAurasByMap;
NerfHerderHelper::MapIndex<raidDisallowedMobsData> NerfHerderHelper::raidDisallowedMobsByMap;
NerfHerderHelper::MapIndex<raidDisallowedMobsData> NerfHerderHelper::raidKillAtOneHpMobsByMap;
NerfHerderHelper::MapIndex<raidBleedingMobsData> NerfHerderHelper::raidBleedingMobsByMap;
NerfHerderHelper::MapIndex<raidHealMultiMobsData> NerfHerderHelper::raidHealMultiMobsByMap;
NerfHerderHelper::MapIndex<raidDmgMultiMobsData> NerfHerderHelper::raidDmgMultiMobsByMap;
NerfHerderHelper::MapIndex<raidDmgMultiSpellsData> NerfHerderHelper::raidDmgMultiSpellsByMap;

void NerfHerderHelper::BuildRaidIndex()
{
    raidDisallowedAurasByMap = BuildMapIndex(raidDisallowedAurasMap);
    raidDisallowedMobsByMap = BuildMapIndex(raidDisallowedMobsMap);
    raidKillAtOneHpMobsByMap = BuildMapIndex(raidKillAtOneHpMobsMap);
    raidBleedingMobsByMap = BuildMapIndex(raidBleedingMobsMap);
    raidHealMultiMobsByMap = BuildMapIndex(raidHealMultiMobsMap);
    raidDmgMultiMobsByMap = BuildMapIndex(raidDmgMultiMobsMap);
    raidDmgMultiSpellsByMap = BuildMapIndex(raidDmgMultiSpellsMap);
}

class NerfHerderUnit : public UnitScript
{
public:
    NerfHerderUnit() : UnitScript("NerfHerderUnit") {}

    void ModifyPeriodicDamageAurasTick(Unit* victim, Unit* attacker, uint32& damage, SpellInfo const* spellInfo)
    {
        // catch errors
        if (!NerfHerder_Enabled) return;

        // nerf world bosses & raids
        uint32 udamage = NerfHerderHelper::NerfIncomingDamage(victim, attacker, static_cast<uint32>(damage), spellInfo->Id);

        // modify damage
        damage = static_cast<uint32>(udamage);
    }

    void ModifyMeleeDamage(Unit* victim, Unit* attacker, uint32& damage)
    {
        // catch errors
        if (!NerfHerder_Enabled) return;

        // nerf world bosses & raids
        uint32 udamage = NerfHerderHelper::NerfIncomingDamage(victim, attacker, static_cast<uint32>(damage));

        // modify damage
        damage = static_cast<uint32>(udamage);
    }

    void ModifyHealReceived(Unit* victim, Unit* healer, uint32& addHealth, SpellInfo const* spellInfo)
    {
        // catch errors
        if (!NerfHerder_Enabled) return;

        // nerf world bosses & raids
        uint32 udamage = NerfHerderHelper::NerfIncomingHeals(victim, healer, static_cast<uint32>(addHealth), spellInfo->Id);

        // modify damage
        addHealth = static_cast<int32>(udamage);
    }

    void ModifySpellDamageTaken(Unit* victim, Unit* attacker, int32& damage, SpellInfo const* spellInfo)
    {
        // catch errors
        if (!NerfHerder_Enabled) return;

        // spellInfo->IsPositive() if is healing, even tho amount is positive number whether heal or dmg

        // nerf world bosses & raids
        uint32 udamage = NerfHerderHelper::NerfIncomingDamage(victim, attacker, static_cast<uint32>(damage), spellInfo->Id);

        // modify damage
        damage = static_cast<int32>(udamage);
    }
};

class NerfHerderCreature : public AllCreatureScript
{
public:
    NerfHerderCreature() : AllCreatureScript("NerfHerderCreature") {}

    void OnAllCreatureUpdate(Creature* creature, uint32 diff)
    {
        // catch errors...
        if (!creature) return;
        if (!NerfHerder_Enabled) return;
        if (!creature->IsAlive())
        {
            if (!creature->GetMap()->Instanceable())
                NerfHerderHelper::GetInfo(creature)->world_checked = 0;     // it may come back with another level
            return;
        }

        // only run once a second
        if (!NerfHerderHelper::OncePerSecond(creature, diff) || creature->IsDuringRemoveFromWorld()) return;

        // add any blanket debuffs (only effects world): decided ONCE, on the first update after the creature enters the world or respawns. After that only a creature
        // that was nerfed before is looked at again (an evade takes the nerf off and it has to be put back on); the rest are skipped.
        // Not while it runs home: a guard that chased somebody out of town is not in a town area then (IsFieldAgent), so it got its real level back and kept it.
        if (!creature->GetMap()->Instanceable())
        {
            NerfHerderCreatureInfo* worldInfo = NerfHerderHelper::GetInfo(creature);
            if ((!worldInfo->world_checked || !worldInfo->is_brand_new) && !creature->IsInEvadeMode())
            {
                NerfHerderHelper::ProcessCreatureWorld(creature);
                worldInfo->world_checked = 1;
            }
        }

        // fix weird dead but not dead creatures (bug fix)
        if (creature->GetMap()->IsDungeon() || creature->GetMap()->IsRaid())
        {
            if (creature->GetHealth() < 1 && creature->IsAlive())
            {
                // Scripted boss phases (M'uru is held at 1 HP and flagged unselectable while his script summons Entropius) must NOT be marked dead
                // here: setDeathState skips the creature's AI, so the encounter would never progress. Put such a creature back to 1 HP instead.
                if (creature->IsDungeonBoss() || creature->HasUnitFlag(UNIT_FLAG_NOT_SELECTABLE))
                {
                    LOG_INFO("module", "NerfHerder: {} ({}) was alive at 0 HP in map {}; set to 1 HP instead of killing it (boss or unselectable)", creature->GetName(), creature->GetEntry(), creature->GetMapId());
                    creature->SetHealth(1);
                }
                else
                {
                    creature->setDeathState(DeathState::JustDied);
                }
            }
        }

        // end game fixes
        if (NerfHerder_RaidFixes_Enabled)
        {
            // find and remove disallowed auras
            for (const auto* entryp : NerfHerderHelper::ForMap(NerfHerderHelper::raidDisallowedAurasByMap, creature->GetMapId()))
            {
                const auto& entry = *entryp;
                if (creature->HasAura(entry.aura_id))
                {
                    creature->RemoveAura(entry.aura_id);
                }
            }

            // find and remove disallowed mobs
            for (const auto* entryp : NerfHerderHelper::ForMap(NerfHerderHelper::raidDisallowedMobsByMap, creature->GetMapId()))
            {
                const auto& entry = *entryp;
                if (creature->GetEntry() == entry.creature_id)
                {
                    if (creature->IsInCombat())
                        creature->setDeathState(DeathState::JustDied);
                }
            }

            // find mobs that must die when left at 1 HP and finish them with a real killing blow (a nearby player is the killer, so the
            // loot, the credit and the boss script's JustDied all happen; setDeathState would skip them)
            for (const auto* entryp : NerfHerderHelper::ForMap(NerfHerderHelper::raidKillAtOneHpMobsByMap, creature->GetMapId()))
            {
                if (creature->GetEntry() == entryp->creature_id && creature->IsAlive() && creature->GetHealth() <= 1)
                {
                    if (Player* nearest_player = creature->SelectNearestPlayer(150.0f))
                    {
                        // make sure the kill pays out: a loot recipient, and the "players did enough of the damage" rule (it can be unmet when the
                        // last health did not come from a player, e.g. the boss's own script) must both hold, or Unit::Kill gives no loot or credit
                        if (!creature->hasLootRecipient())
                            creature->SetLootRecipient(nearest_player);
                        if (creature->GetPlayerDamageReq())
                            creature->LowerPlayerDamageReq(creature->GetPlayerDamageReq());
                        nearest_player->DealDamage(nearest_player, creature, 1);
                    }
                }
            }

            // find and bleed bleedable mobs
            uint32 current_health_percentage = 100;
            uint32 bleed_amount = 0;
            for (const auto* entryp : NerfHerderHelper::ForMap(NerfHerderHelper::raidBleedingMobsByMap, creature->GetMapId()))
            {
                const auto& entry = *entryp;
                if (creature->GetEntry() == entry.creature_id)
                {
                    // summons count too (the shield orbs of Kil'jaeden run a null AI and may never be 'in combat')
                    if (creature->IsInCombat() || creature->IsSummon())
                    {
                        current_health_percentage = static_cast<uint32>(100.0f * (
                            static_cast<float>(creature->GetHealth()) / static_cast<float>(creature->GetMaxHealth())
                        ));

                        bleed_amount = static_cast<uint32>(static_cast<float>(entry.damage / 100.0f) * static_cast<float>(creature->GetMaxHealth()));

                        if (current_health_percentage <= entry.health_percentage_start && current_health_percentage > entry.health_percentage_stop)
                        {
                            if (Player* nearest_player = creature->SelectNearestPlayer(100.0f))
                            {
                                nearest_player->DealDamage(nearest_player, creature, bleed_amount);
                            }
                        }
                    }
                }
            }

            // if dungeon or raid...
            if (creature->GetMap()->IsDungeon() || creature->GetMap()->IsRaid())
            {
                // if in AQ40...
                if (creature->GetMapId() == 531)
                {
                    // ouro (AQ40)
                    if (creature->GetEntry() == 15712)
                    {
                        // if this mound is NOT the respawn for boss
                        if (!creature->HasAura(26642))
                        {
                            // die
                            creature->setDeathState(DeathState::JustDied);
                        }
                    }

                    // special fix for cthun phase 2
                    /*
                    if (creature->GetEntry() == 15727) // 15589 is the eye? 15727 is c'thun?
                    {
                        // if he is attackable (meaning the eye is dead)...
                        if (!(creature->GetUnitFlags() & UNIT_FLAG_NON_ATTACKABLE))
                        {
                            if (Player* nearest_player = creature->SelectNearestPlayer(100.0f))
                            {
                                // bleed him till he dies (a few seconds)
                                nearest_player->DealDamage(nearest_player, creature, 50000);
                            }
                        }
                    }
                    */
                }

                // if in kara...
                if (creature->GetMapId() == 532)
                {
                    // kara chess event (all alliance non-king peices)
                    if (creature->GetEntry() == 17211)
                    {
                        // has Heroism buff (meaning game has started)
                        if (creature->HasAura(37471))
                        {
                            // find horde king
                            if (Creature* king = creature->FindNearestCreature(21752, 100.0f))
                            {
                                // bleed him
                                creature->DealDamage(king, creature, 50000);
                            }
                        }
                    }

                    // kara chess event (horde pawns)
                    if (creature->GetEntry() == 17469)
                    {
                        // has Bloodlust buff (meaning game has started)
                        if (creature->HasAura(37472))
                        {
                            // find alliance king
                            if (Creature* king = creature->FindNearestCreature(21684, 100.0f))
                            {
                                // bleed him
                                king->DealDamage(king, creature, 50000);
                            }
                        }
                    }

                    // Prince Malchezaar Enfeebled (this is here for bots)
                    if (creature->HasAura(30843) || creature->HasAura(41624))
                    {
                        Unit::DealHeal(creature, creature, std::max<uint32>(500, creature->GetMaxHealth() / 10)); // help them recover: a tenth of their health each second (Shadow Nova comes after 5.5)
                    }
                }

                // if in sunwell...
                if (creature->GetMapId() == 580)
                {
                    // if sathrovarr the corruptor
                    if (creature->GetEntry() == 24892)
                    {
                        // match health percentage to kathecgos
                        if (Creature* dragon = creature->FindNearestCreature(24850, 300.0f))
                        {
                            // get his health percentage and match it to demon
                            float dragonHealthPct = dragon->GetHealthPct();
                            uint32 targetHealth = creature->GetMaxHealth() * (dragonHealthPct / 100.0f);
                            uint32 currentHealth = creature->GetHealth();
                            uint32 damageNeeded = currentHealth - targetHealth;

                            if (damageNeeded > 0)
                            {
                                // Find nearest player
                                if (Player* player = creature->SelectNearestPlayer(300.0f))
                                {
                                    // Have the player deal the damage to establish loot eligibility
                                    player->DealDamage(player, creature, damageNeeded);
                                }
                                else
                                {
                                    // Fallback: just set health directly if no player found
                                    creature->SetHealth(targetHealth);
                                }
                            }
                        }
                    }
                }
            }

            // custom fixes world...
            if (!creature->GetMap()->IsDungeon() && !creature->GetMap()->IsRaid() && !creature->GetMap()->IsBattlegroundOrArena())
            {
                // World Faction Leaders
                // Horde: Thrall (4949), Lady Sylvanis (10181), Cairne Bloodhoof (3057), Lor'themar Theron (16802)
                // Alliance: King Varian (29611), King Mangi (2784), Tyrande Whisperwind (7999), Prophet Velen (17468)
                if (creature->GetEntry() == 4949 || creature->GetEntry() == 10181 || creature->GetEntry() == 3057 || creature->GetEntry() == 16802 || creature->GetEntry() == 29611 || creature->GetEntry() == 2784 || creature->GetEntry() == 7999 || creature->GetEntry() == 17468)
                {
                    if (creature->IsInCombat())
                    {
                        if (NerfHerder_MaxPlayerLevel <= 60)
                        {
                            if (creature->GetHealth() > (creature->GetMaxHealth() / 8))
                            {
                                //creature->SetHealth(creature->GetMaxHealth() / 8);
                                if (Player* nearest_player = creature->SelectNearestPlayer(100.0f))
                                {
                                    // bleed him
                                    nearest_player->DealDamage(nearest_player, creature, 10000);
                                }
                            }
                        }

                        else if (NerfHerder_MaxPlayerLevel > 60 && NerfHerder_MaxPlayerLevel <= 70)
                        {
                            if (creature->GetHealth() > (creature->GetMaxHealth() / 4))
                            {
                                //creature->SetHealth(creature->GetMaxHealth() / 4);
                                if (Player* nearest_player = creature->SelectNearestPlayer(100.0f))
                                {
                                    // bleed him
                                    nearest_player->DealDamage(nearest_player, creature, 10000);
                                }
                            }
                        }
                    }
                }
            }
        } // end raid fixes
    }
};

class NerfHerderPlayer : public PlayerScript
{
public:
    NerfHerderPlayer() : PlayerScript("NerfHerderPlayer") {}

    void OnPlayerUpdate(Player* player, uint32 diff)
    {
        // catch errors
        if (!player) return;
        if (!player->IsAlive()) return;
        if (!NerfHerder_Enabled) return;

        // only run once a second
        if (!NerfHerderHelper::OncePerSecond(player, diff) || player->IsDuringRemoveFromWorld()) return;

        // add any debuffs for when playing w/ lower level teammates
        NerfHerderHelper::ProcessPlayerParty(player);

        // custom end game fixes
        if (NerfHerder_RaidFixes_Enabled)
        {
            // find and remove disallowed auras
            for (const auto* entryp : NerfHerderHelper::ForMap(NerfHerderHelper::raidDisallowedAurasByMap, player->GetMapId()))
            {
                const auto& entry = *entryp;
                if (player->HasAura(entry.aura_id))
                {
                    player->RemoveAura(entry.aura_id);
                }
            }

            // if in dungeon or raid...
            if (player->GetMap()->IsDungeon() || player->GetMap()->IsRaid())
            {
                // if in kara...
                if (player->GetMapId() == 532)
                {
                    // Prince Malchezaar Enfeebled
                    if (player->HasAura(30843) || player->HasAura(41624))
                    {
                        Unit::DealHeal(player, player, std::max<uint32>(500, player->GetMaxHealth() / 10)); // help them recover: a tenth of their health each second (Shadow Nova comes after 5.5)
                    }
                }
            }
        } // end raid fixes
    }
};

using namespace Acore::ChatCommands;

class NerfHerderCommand : public CommandScript
{
public:
    NerfHerderCommand() : CommandScript("NerfHerderCommand") { }

    ChatCommandTable GetCommands() const override
    {
        static ChatCommandTable commandNerfHerderTable =
        {
            { "auras", HandleAuras, SEC_GAMEMASTER, Console::No },
            { "party", HandleParty, SEC_GAMEMASTER, Console::No },
        };

        static ChatCommandTable commandTable =
        {
            { "nerf", commandNerfHerderTable },
        };

        return commandTable;
    }

    // .nerf party <level> | off : test the party nerf without a party. The selected player (else you) is nerfed as if the lowest party member were that level.
    // A level of 1 .. (their level - 1); "off" ends the test (the normal party check takes over again).
    static bool HandleParty(ChatHandler* handler, std::string_view arg)
    {
        Player* target = handler->getSelectedPlayer();
        if (!target)
            target = handler->GetSession() ? handler->GetSession()->GetPlayer() : nullptr;
        if (!target)
            return false;

        NerfHerderCreatureInfo* info = NerfHerderHelper::GetInfo(target);
        if (arg == "off" || arg == "0")
        {
            info->forced_party_level = 0;
            NerfHerderHelper::ProcessPlayerParty(target);
            handler->PSendSysMessage("NerfHerder: party nerf test off for {} (the normal party check applies again).", target->GetName());
            return true;
        }

        uint32_t level = 0;
        for (char c : arg)
        {
            if (c < '0' || c > '9') { level = 0; break; }
            level = level * 10 + uint32_t(c - '0');
        }
        if (level < 1 || level >= target->GetLevel())
        {
            handler->PSendSysMessage("Usage: .nerf party <level 1-{}> | off", target->GetLevel() - 1);
            return true;
        }
        if (!NerfHerder_Enabled || !NerfHerder_PartyNerf_Enabled)
        {
            handler->SendSysMessage("NerfHerder: the party nerf is switched off in the config (NerfHerder.Enabled / NerfHerder.PartyNerfEnabled).");
            return true;
        }

        info->forced_party_level = level;
        NerfHerderHelper::ProcessPlayerParty(target);
        return true;
    }

    // .nerf auras : what the nerf / buff auras (89501 - 89509: party nerf, world nerf, druid buff) look like on the selected unit (a creature, a player, a bot), or on you when
    // nothing is selected. For every one that is present: each effect's amount as the server uses it, whether the effect is enabled, and the base amount it stores.
    static bool HandleAuras(ChatHandler* handler)
    {
        Unit* target = handler->getSelectedUnit();
        if (!target)
            target = handler->GetSession() ? handler->GetSession()->GetPlayer() : nullptr;
        if (!target)
            return false;

        handler->PSendSysMessage("NerfHerder auras on {} (level {}, health {}/{}):", target->GetName(), target->GetLevel(), target->GetHealth(), target->GetMaxHealth());
        uint32 shown = 0;
        for (uint32 id = 89501; id <= 89509; ++id)
        {
            Aura* aura = target->GetAura(id);
            if (!aura)
                continue;
            ++shown;
            std::string effects;
            for (uint8 i = 0; i < MAX_SPELL_EFFECTS; ++i)
                if (aura->HasEffect(i))
                    effects += Acore::StringFormat("[effect {}: amount {}, enabled {}, base {}] ", i + 1, aura->GetEffect(i)->GetAmount(),
                        aura->GetEffect(i)->IsEnabled() ? "yes" : "NO", aura->GetEffect(i)->GetBaseAmount());
            handler->PSendSysMessage("  {}: stack {}, duration {} {}", id, aura->GetStackAmount(), aura->GetDuration(), effects);
        }
        if (!shown)
            handler->SendSysMessage("  none of the auras 89501 - 89509 are on it.");
        return true;
    }
};

void AddNerfHerderScripts()
{
    NerfHerderHelper::BuildRaidIndex(); // before any script runs
    new NerfHerderConfig();
    new NerfHerderHelper();
    new NerfHerderCreature();
    new NerfHerderPlayer();
    new NerfHerderUnit();
    new NerfHerderCommand();
}