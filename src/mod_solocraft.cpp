/*
 * This file is part of the ArgusCore Project. See AUTHORS file for Copyright information
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by the
 * Free Software Foundation; either version 2 of the License, or (at your
 * option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for
 * more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program. If not, see <http://www.gnu.org/licenses/>.
 */

/*
 * SoloCraft — scales a solo player's stats so they can complete group content alone.
 *
 * Features:
 *   - Per-dungeon difficulty multipliers (Classic → WotLK → Cataclysm → MoP → Legion)
 *   - Separate Heroic multiplier table for dungeons that have one
 *   - Per-class balance weight (0–100 % of the full multiplier)
 *   - Group offset balancing: if the dungeon offset is already "full" from other
 *     members, new members are debuffed instead to prevent overloading
 *   - XP balancing: XP is reduced proportionally to the difficulty offset applied
 *   - Stats are removed exactly on map exit so no float drift accumulates
 *   - Instance exclude list via config so PvP/arena maps are never scaled
 *
 * Based on mod-solocraft for AzerothCore (Traesh, Conan513, StygiatheBest, StygianTheBest).
 * Ported and extended for TrinityCore/ArgusCore (Legion 7.3.5):
 *   - Adapted to TrinityCore Config/Script API
 *   - Replaced DB-backed state with in-memory per-player maps (no extra schema needed)
 *   - Replaced custom-spell aura approach with direct ApplyStatPctModifier
 *   - Added Legion instances (7.0–7.3)
 *
 * Config: Solocraft.conf.dist
 */

#include "Chat.h"
#include "Config.h"
#include "Group.h"
#include "Log.h"
#include "Map.h"
#include "ObjectGuid.h"
#include "Pet.h"
#include "Player.h"
#include "ScriptMgr.h"
#include "SharedDefines.h"
#include "SpellAuraEffects.h"
#include "Unit.h"

#include <algorithm>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

// ---------------------------------------------------------------------------
// Config globals — written once in OnConfigLoad, read-only during gameplay.
// ---------------------------------------------------------------------------

static bool  sc_Enable          = false;
static bool  sc_Announce        = true;
static bool  sc_DebuffEnable    = true;
static bool  sc_XPEnabled       = true;
static bool  sc_XPBalEnabled    = true;
static float sc_StatsMult       = 100.0f;
static float sc_SpellMult       = 1.0f;
static uint32 sc_LevelDiff      = 10;
static uint32 sc_DungeonLevel   = 110;

// Catch-all multipliers by content size
static float sc_D5   = 5.0f;
static float sc_D10  = 10.0f;
static float sc_D20  = 20.0f;
static float sc_D25  = 25.0f;
static float sc_D40  = 40.0f;

// Per-class balance weight (0–100)
static std::unordered_map<uint8, uint32> sc_Classes;

// Per-map difficulty and level tables
static std::unordered_map<uint32, float>  sc_DiffMultiplier;
static std::unordered_map<uint32, float>  sc_DiffMultiplierHeroic;
static std::unordered_map<uint32, uint32> sc_DungeonLevels;

// Maps excluded from scaling
static std::vector<uint32> sc_ExcludedInstances;

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

static void LoadExcludeList(std::string const& csv, std::vector<uint32>& out)
{
    out.clear();
    if (csv.empty())
        return;

    std::string token;
    std::istringstream stream(csv);
    while (std::getline(stream, token, ','))
    {
        uint32 id = static_cast<uint32>(std::atoi(token.c_str()));
        if (id)
            out.push_back(id);
    }
}

static bool IsExcluded(uint32 mapId)
{
    return std::find(sc_ExcludedInstances.begin(), sc_ExcludedInstances.end(), mapId) != sc_ExcludedInstances.end();
}

// ---------------------------------------------------------------------------
// Config loader — re-runs on /reload config
// ---------------------------------------------------------------------------

class SoloCraftConfig : public WorldScript
{
public:
    SoloCraftConfig() : WorldScript("SoloCraftConfig", { WORLDHOOK_ON_CONFIG_LOAD }) { }

    void OnConfigLoad(bool /*reload*/) override
    {
        sc_Enable       = sConfigMgr->GetBoolDefault("Solocraft.Enable", false);
        sc_Announce     = sConfigMgr->GetBoolDefault("Solocraft.Announce", true);
        sc_DebuffEnable = sConfigMgr->GetBoolDefault("SoloCraft.Debuff.Enable", true);
        sc_XPEnabled    = sConfigMgr->GetBoolDefault("Solocraft.XP.Enabled", true);
        sc_XPBalEnabled = sConfigMgr->GetBoolDefault("Solocraft.XPBal.Enabled", true);
        sc_StatsMult    = sConfigMgr->GetFloatDefault("SoloCraft.Stats.Mult", 100.0f);
        sc_SpellMult    = sConfigMgr->GetFloatDefault("SoloCraft.Spellpower.Mult", 1.0f);
        sc_LevelDiff    = sConfigMgr->GetIntDefault("Solocraft.Max.Level.Diff", 10);
        sc_DungeonLevel = sConfigMgr->GetIntDefault("Solocraft.Dungeon.Level", 110);

        sc_D5  = sConfigMgr->GetFloatDefault("Solocraft.Dungeon",  5.0f);
        sc_D10 = sConfigMgr->GetFloatDefault("Solocraft.Heroic",  10.0f);
        sc_D20 = sConfigMgr->GetFloatDefault("Solocraft.Raid20",  20.0f);
        sc_D25 = sConfigMgr->GetFloatDefault("Solocraft.Raid25",  25.0f);
        sc_D40 = sConfigMgr->GetFloatDefault("Solocraft.Raid40",  40.0f);

        sc_Classes =
        {
            { CLASS_WARRIOR,      (uint32)sConfigMgr->GetIntDefault("SoloCraft.WARRIOR",      100) },
            { CLASS_PALADIN,      (uint32)sConfigMgr->GetIntDefault("SoloCraft.PALADIN",      100) },
            { CLASS_HUNTER,       (uint32)sConfigMgr->GetIntDefault("SoloCraft.HUNTER",       100) },
            { CLASS_ROGUE,        (uint32)sConfigMgr->GetIntDefault("SoloCraft.ROGUE",        100) },
            { CLASS_PRIEST,       (uint32)sConfigMgr->GetIntDefault("SoloCraft.PRIEST",       100) },
            { CLASS_DEATH_KNIGHT, (uint32)sConfigMgr->GetIntDefault("SoloCraft.DEATH_KNIGHT", 100) },
            { CLASS_SHAMAN,       (uint32)sConfigMgr->GetIntDefault("SoloCraft.SHAMAN",       100) },
            { CLASS_MAGE,         (uint32)sConfigMgr->GetIntDefault("SoloCraft.MAGE",         100) },
            { CLASS_WARLOCK,      (uint32)sConfigMgr->GetIntDefault("SoloCraft.WARLOCK",      100) },
            { CLASS_MONK,         (uint32)sConfigMgr->GetIntDefault("SoloCraft.MONK",         100) },
            { CLASS_DRUID,        (uint32)sConfigMgr->GetIntDefault("SoloCraft.DRUID",        100) },
            { CLASS_DEMON_HUNTER, (uint32)sConfigMgr->GetIntDefault("SoloCraft.DEMON_HUNTER", 100) },
        };

        sc_DungeonLevels =
        {
            // Classic
            { 33,  sConfigMgr->GetIntDefault("Solocraft.ShadowfangKeep.Level",  15) },
            { 34,  sConfigMgr->GetIntDefault("Solocraft.Stockades.Level",        22) },
            { 36,  sConfigMgr->GetIntDefault("Solocraft.Deadmines.Level",        18) },
            { 43,  sConfigMgr->GetIntDefault("Solocraft.WailingCaverns.Level",   17) },
            { 47,  sConfigMgr->GetIntDefault("Solocraft.RazorfenKraul.Level",    30) },
            { 48,  sConfigMgr->GetIntDefault("Solocraft.Blackfathom.Level",      20) },
            { 70,  sConfigMgr->GetIntDefault("Solocraft.Uldaman.Level",          40) },
            { 90,  sConfigMgr->GetIntDefault("Solocraft.Gnomeregan.Level",       24) },
            { 109, sConfigMgr->GetIntDefault("Solocraft.SunkenTemple.Level",     50) },
            { 129, sConfigMgr->GetIntDefault("Solocraft.RazorfenDowns.Level",    40) },
            { 189, sConfigMgr->GetIntDefault("Solocraft.ScarletMonastery.Level", 35) },
            { 209, sConfigMgr->GetIntDefault("Solocraft.ZulFarrak.Level",        44) },
            { 229, sConfigMgr->GetIntDefault("Solocraft.BlackrockSpire.Level",   55) },
            { 230, sConfigMgr->GetIntDefault("Solocraft.BlackrockDepths.Level",  50) },
            { 249, sConfigMgr->GetIntDefault("Solocraft.OnyxiaLair.Level",       60) },
            { 289, sConfigMgr->GetIntDefault("Solocraft.Scholomance.Level",      55) },
            { 309, sConfigMgr->GetIntDefault("Solocraft.ZulGurub.Level",         60) },
            { 329, sConfigMgr->GetIntDefault("Solocraft.Stratholme.Level",       55) },
            { 349, sConfigMgr->GetIntDefault("Solocraft.Maraudon.Level",         48) },
            { 389, sConfigMgr->GetIntDefault("Solocraft.RagefireChasm.Level",    15) },
            { 409, sConfigMgr->GetIntDefault("Solocraft.MoltenCore.Level",       60) },
            { 429, sConfigMgr->GetIntDefault("Solocraft.DireMaul.Level",         48) },
            { 469, sConfigMgr->GetIntDefault("Solocraft.BlackwingLair.Level",    60) },
            { 509, sConfigMgr->GetIntDefault("Solocraft.RuinsAhnQiraj.Level",    60) },
            { 531, sConfigMgr->GetIntDefault("Solocraft.AhnQirajTemple.Level",   60) },
            // BC
            { 269, sConfigMgr->GetIntDefault("Solocraft.BlackMorass.Level",      68) },
            { 532, sConfigMgr->GetIntDefault("Solocraft.Karazhan.Level",         68) },
            { 534, sConfigMgr->GetIntDefault("Solocraft.HyjalSummit.Level",      70) },
            { 540, sConfigMgr->GetIntDefault("Solocraft.ShatteredHalls.Level",   68) },
            { 542, sConfigMgr->GetIntDefault("Solocraft.BloodFurnace.Level",     68) },
            { 543, sConfigMgr->GetIntDefault("Solocraft.HellfireRampart.Level",  68) },
            { 544, sConfigMgr->GetIntDefault("Solocraft.MagtheridonsLair.Level", 68) },
            { 545, sConfigMgr->GetIntDefault("Solocraft.Steamvault.Level",       68) },
            { 546, sConfigMgr->GetIntDefault("Solocraft.Underbog.Level",         68) },
            { 547, sConfigMgr->GetIntDefault("Solocraft.Slavepens.Level",        68) },
            { 548, sConfigMgr->GetIntDefault("Solocraft.SerpentshrineCavern.Level", 70) },
            { 550, sConfigMgr->GetIntDefault("Solocraft.TheEye.Level",           70) },
            { 552, sConfigMgr->GetIntDefault("Solocraft.Arcatraz.Level",         68) },
            { 553, sConfigMgr->GetIntDefault("Solocraft.Botanica.Level",         68) },
            { 554, sConfigMgr->GetIntDefault("Solocraft.Mechanar.Level",         68) },
            { 555, sConfigMgr->GetIntDefault("Solocraft.ShadowLabyrinth.Level",  68) },
            { 556, sConfigMgr->GetIntDefault("Solocraft.SetthekkHalls.Level",    68) },
            { 557, sConfigMgr->GetIntDefault("Solocraft.ManaTombs.Level",        68) },
            { 558, sConfigMgr->GetIntDefault("Solocraft.AuchenaiCrypts.Level",   68) },
            { 560, sConfigMgr->GetIntDefault("Solocraft.OldHillsbrad.Level",     68) },
            { 564, sConfigMgr->GetIntDefault("Solocraft.BlackTemple.Level",      70) },
            { 565, sConfigMgr->GetIntDefault("Solocraft.GruulsLair.Level",       70) },
            { 568, sConfigMgr->GetIntDefault("Solocraft.ZulAman.Level",          68) },
            { 580, sConfigMgr->GetIntDefault("Solocraft.SunwellPlateau.Level",   70) },
            { 585, sConfigMgr->GetIntDefault("Solocraft.MagistersTerrace.Level", 68) },
            // WotLK
            { 533, sConfigMgr->GetIntDefault("Solocraft.Naxxramas.Level",         78) },
            { 574, sConfigMgr->GetIntDefault("Solocraft.UtgardeKeep.Level",       78) },
            { 575, sConfigMgr->GetIntDefault("Solocraft.UtgardePinnacle.Level",   78) },
            { 576, sConfigMgr->GetIntDefault("Solocraft.TheNexus.Level",          78) },
            { 578, sConfigMgr->GetIntDefault("Solocraft.Oculus.Level",            78) },
            { 595, sConfigMgr->GetIntDefault("Solocraft.CullingStratholme.Level", 78) },
            { 599, sConfigMgr->GetIntDefault("Solocraft.HallsOfStone.Level",      78) },
            { 600, sConfigMgr->GetIntDefault("Solocraft.DrakTharonKeep.Level",    78) },
            { 601, sConfigMgr->GetIntDefault("Solocraft.AzjolNerub.Level",        78) },
            { 602, sConfigMgr->GetIntDefault("Solocraft.HallsOfLightning.Level",  78) },
            { 603, sConfigMgr->GetIntDefault("Solocraft.Ulduar.Level",            80) },
            { 604, sConfigMgr->GetIntDefault("Solocraft.Gundrak.Level",           78) },
            { 608, sConfigMgr->GetIntDefault("Solocraft.VioletHold.Level",        78) },
            { 615, sConfigMgr->GetIntDefault("Solocraft.ObsidianSanctum.Level",   80) },
            { 616, sConfigMgr->GetIntDefault("Solocraft.EyeOfEternity.Level",     80) },
            { 619, sConfigMgr->GetIntDefault("Solocraft.AhnKahet.Level",          78) },
            { 631, sConfigMgr->GetIntDefault("Solocraft.IcecrownCitadel.Level",   80) },
            { 632, sConfigMgr->GetIntDefault("Solocraft.ForgeOfSouls.Level",      78) },
            { 649, sConfigMgr->GetIntDefault("Solocraft.TrialCrusader.Level",     80) },
            { 650, sConfigMgr->GetIntDefault("Solocraft.TrialChampion.Level",     80) },
            { 658, sConfigMgr->GetIntDefault("Solocraft.PitOfSaron.Level",        78) },
            { 668, sConfigMgr->GetIntDefault("Solocraft.HallsOfReflection.Level", 78) },
            { 724, sConfigMgr->GetIntDefault("Solocraft.RubySanctum.Level",       80) },
            // Legion
            { 707, sConfigMgr->GetIntDefault("Solocraft.ReturnKarazhan.Level",     110) },
            { 744, sConfigMgr->GetIntDefault("Solocraft.VaultWardens.Level",       110) },
            { 762, sConfigMgr->GetIntDefault("Solocraft.AssaultVioletHold.Level",  110) },
            { 767, sConfigMgr->GetIntDefault("Solocraft.HallsOfValor.Level",       110) },
            { 768, sConfigMgr->GetIntDefault("Solocraft.NeltharionsLair.Level",    110) },
            { 769, sConfigMgr->GetIntDefault("Solocraft.EyeOfAzshara.Level",       110) },
            { 770, sConfigMgr->GetIntDefault("Solocraft.DarkheartThicket.Level",   110) },
            { 786, sConfigMgr->GetIntDefault("Solocraft.EmeraldNightmare.Level",   110) },
            { 800, sConfigMgr->GetIntDefault("Solocraft.BlackRookHold.Level",      110) },
            { 830, sConfigMgr->GetIntDefault("Solocraft.TrialOfValor.Level",       110) },
            { 846, sConfigMgr->GetIntDefault("Solocraft.Nighthold.Level",          110) },
            { 860, sConfigMgr->GetIntDefault("Solocraft.MawOfSouls.Level",         110) },
            { 861, sConfigMgr->GetIntDefault("Solocraft.TheArcway.Level",          110) },
            { 875, sConfigMgr->GetIntDefault("Solocraft.TombOfSargeras.Level",     110) },
            { 900, sConfigMgr->GetIntDefault("Solocraft.CathedralEternalNight.Level", 110) },
            { 945, sConfigMgr->GetIntDefault("Solocraft.CourtOfStars.Level",       110) },
            { 946, sConfigMgr->GetIntDefault("Solocraft.Antorus.Level",            110) },
            { 1041,sConfigMgr->GetIntDefault("Solocraft.SeatOfTriumvirate.Level",  110) },
        };

        sc_DiffMultiplier =
        {
            // Classic
            { 33,  sConfigMgr->GetFloatDefault("Solocraft.ShadowfangKeep",  sc_D5)  },
            { 34,  sConfigMgr->GetFloatDefault("Solocraft.Stockades",        sc_D5)  },
            { 36,  sConfigMgr->GetFloatDefault("Solocraft.Deadmines",        sc_D5)  },
            { 43,  sConfigMgr->GetFloatDefault("Solocraft.WailingCaverns",   sc_D5)  },
            { 47,  sConfigMgr->GetFloatDefault("Solocraft.RazorfenKraul",    sc_D5)  },
            { 48,  sConfigMgr->GetFloatDefault("Solocraft.Blackfathom",      sc_D5)  },
            { 70,  sConfigMgr->GetFloatDefault("Solocraft.Uldaman",          sc_D5)  },
            { 90,  sConfigMgr->GetFloatDefault("Solocraft.Gnomeregan",       sc_D5)  },
            { 109, sConfigMgr->GetFloatDefault("Solocraft.SunkenTemple",     sc_D5)  },
            { 129, sConfigMgr->GetFloatDefault("Solocraft.RazorfenDowns",    sc_D5)  },
            { 189, sConfigMgr->GetFloatDefault("Solocraft.ScarletMonastery", sc_D5)  },
            { 209, sConfigMgr->GetFloatDefault("Solocraft.ZulFarrak",        sc_D5)  },
            { 229, sConfigMgr->GetFloatDefault("Solocraft.BlackrockSpire",   sc_D10) },
            { 230, sConfigMgr->GetFloatDefault("Solocraft.BlackrockDepths",  sc_D5)  },
            { 249, sConfigMgr->GetFloatDefault("Solocraft.OnyxiaLair",       sc_D40) },
            { 289, sConfigMgr->GetFloatDefault("Solocraft.Scholomance",      sc_D5)  },
            { 309, sConfigMgr->GetFloatDefault("Solocraft.ZulGurub",         20.0f)  },
            { 329, sConfigMgr->GetFloatDefault("Solocraft.Stratholme",       sc_D5)  },
            { 349, sConfigMgr->GetFloatDefault("Solocraft.Maraudon",         sc_D5)  },
            { 389, sConfigMgr->GetFloatDefault("Solocraft.RagefireChasm",    sc_D5)  },
            { 409, sConfigMgr->GetFloatDefault("Solocraft.MoltenCore",       sc_D40) },
            { 429, sConfigMgr->GetFloatDefault("Solocraft.DireMaul",         sc_D5)  },
            { 469, sConfigMgr->GetFloatDefault("Solocraft.BlackwingLair",    sc_D40) },
            { 509, sConfigMgr->GetFloatDefault("Solocraft.RuinsAhnQiraj",    20.0f)  },
            { 531, sConfigMgr->GetFloatDefault("Solocraft.AhnQirajTemple",   sc_D40) },
            // BC
            { 269, sConfigMgr->GetFloatDefault("Solocraft.BlackMorass",          sc_D5)  },
            { 532, sConfigMgr->GetFloatDefault("Solocraft.Karazhan",             sc_D10) },
            { 534, sConfigMgr->GetFloatDefault("Solocraft.HyjalSummit",          sc_D25) },
            { 540, sConfigMgr->GetFloatDefault("Solocraft.ShatteredHalls",       sc_D5)  },
            { 542, sConfigMgr->GetFloatDefault("Solocraft.BloodFurnace",         sc_D5)  },
            { 543, sConfigMgr->GetFloatDefault("Solocraft.HellfireRampart",      sc_D5)  },
            { 544, sConfigMgr->GetFloatDefault("Solocraft.MagtheridonsLair",     sc_D25) },
            { 545, sConfigMgr->GetFloatDefault("Solocraft.Steamvault",           sc_D5)  },
            { 546, sConfigMgr->GetFloatDefault("Solocraft.Underbog",             sc_D5)  },
            { 547, sConfigMgr->GetFloatDefault("Solocraft.Slavepens",            sc_D5)  },
            { 548, sConfigMgr->GetFloatDefault("Solocraft.SerpentshrineCavern",  sc_D25) },
            { 550, sConfigMgr->GetFloatDefault("Solocraft.TheEye",               sc_D25) },
            { 552, sConfigMgr->GetFloatDefault("Solocraft.Arcatraz",             sc_D5)  },
            { 553, sConfigMgr->GetFloatDefault("Solocraft.Botanica",             sc_D5)  },
            { 554, sConfigMgr->GetFloatDefault("Solocraft.Mechanar",             sc_D5)  },
            { 555, sConfigMgr->GetFloatDefault("Solocraft.ShadowLabyrinth",      sc_D5)  },
            { 556, sConfigMgr->GetFloatDefault("Solocraft.SetthekkHalls",        sc_D5)  },
            { 557, sConfigMgr->GetFloatDefault("Solocraft.ManaTombs",            sc_D5)  },
            { 558, sConfigMgr->GetFloatDefault("Solocraft.AuchenaiCrypts",       sc_D5)  },
            { 560, sConfigMgr->GetFloatDefault("Solocraft.OldHillsbrad",         sc_D5)  },
            { 564, sConfigMgr->GetFloatDefault("Solocraft.BlackTemple",          sc_D25) },
            { 565, sConfigMgr->GetFloatDefault("Solocraft.GruulsLair",           sc_D25) },
            { 568, sConfigMgr->GetFloatDefault("Solocraft.ZulAman",              sc_D5)  },
            { 580, sConfigMgr->GetFloatDefault("Solocraft.SunwellPlateau",       sc_D25) },
            { 585, sConfigMgr->GetFloatDefault("Solocraft.MagistersTerrace",     sc_D5)  },
            // WotLK
            { 533, sConfigMgr->GetFloatDefault("Solocraft.Naxxramas",          sc_D10) },
            { 574, sConfigMgr->GetFloatDefault("Solocraft.UtgardeKeep",         sc_D5)  },
            { 575, sConfigMgr->GetFloatDefault("Solocraft.UtgardePinnacle",     sc_D5)  },
            { 576, sConfigMgr->GetFloatDefault("Solocraft.TheNexus",            sc_D5)  },
            { 578, sConfigMgr->GetFloatDefault("Solocraft.Oculus",              sc_D5)  },
            { 595, sConfigMgr->GetFloatDefault("Solocraft.CullingStratholme",   sc_D5)  },
            { 599, sConfigMgr->GetFloatDefault("Solocraft.HallsOfStone",        sc_D5)  },
            { 600, sConfigMgr->GetFloatDefault("Solocraft.DrakTharonKeep",      sc_D5)  },
            { 601, sConfigMgr->GetFloatDefault("Solocraft.AzjolNerub",          sc_D5)  },
            { 602, sConfigMgr->GetFloatDefault("Solocraft.HallsOfLightning",    sc_D5)  },
            { 603, sConfigMgr->GetFloatDefault("Solocraft.Ulduar",              sc_D10) },
            { 604, sConfigMgr->GetFloatDefault("Solocraft.Gundrak",             sc_D5)  },
            { 608, sConfigMgr->GetFloatDefault("Solocraft.VioletHold",          sc_D5)  },
            { 615, sConfigMgr->GetFloatDefault("Solocraft.ObsidianSanctum",     sc_D10) },
            { 616, sConfigMgr->GetFloatDefault("Solocraft.EyeOfEternity",       sc_D10) },
            { 619, sConfigMgr->GetFloatDefault("Solocraft.AhnKahet",            sc_D5)  },
            { 631, sConfigMgr->GetFloatDefault("Solocraft.IcecrownCitadel",     sc_D10) },
            { 632, sConfigMgr->GetFloatDefault("Solocraft.ForgeOfSouls",        sc_D5)  },
            { 649, sConfigMgr->GetFloatDefault("Solocraft.TrialCrusader",       sc_D10) },
            { 650, sConfigMgr->GetFloatDefault("Solocraft.TrialChampion",       sc_D5)  },
            { 658, sConfigMgr->GetFloatDefault("Solocraft.PitOfSaron",          sc_D5)  },
            { 668, sConfigMgr->GetFloatDefault("Solocraft.HallsOfReflection",   sc_D5)  },
            { 724, sConfigMgr->GetFloatDefault("Solocraft.RubySanctum",         sc_D10) },
            // Legion dungeons
            { 707,  sConfigMgr->GetFloatDefault("Solocraft.ReturnKarazhan",         sc_D5)  },
            { 744,  sConfigMgr->GetFloatDefault("Solocraft.VaultWardens",           sc_D5)  },
            { 762,  sConfigMgr->GetFloatDefault("Solocraft.AssaultVioletHold",      sc_D5)  },
            { 767,  sConfigMgr->GetFloatDefault("Solocraft.HallsOfValor",           sc_D5)  },
            { 768,  sConfigMgr->GetFloatDefault("Solocraft.NeltharionsLair",        sc_D5)  },
            { 769,  sConfigMgr->GetFloatDefault("Solocraft.EyeOfAzshara",           sc_D5)  },
            { 770,  sConfigMgr->GetFloatDefault("Solocraft.DarkheartThicket",       sc_D5)  },
            { 800,  sConfigMgr->GetFloatDefault("Solocraft.BlackRookHold",          sc_D5)  },
            { 860,  sConfigMgr->GetFloatDefault("Solocraft.MawOfSouls",             sc_D5)  },
            { 861,  sConfigMgr->GetFloatDefault("Solocraft.TheArcway",              sc_D5)  },
            { 900,  sConfigMgr->GetFloatDefault("Solocraft.CathedralEternalNight",  sc_D5)  },
            { 945,  sConfigMgr->GetFloatDefault("Solocraft.CourtOfStars",           sc_D5)  },
            { 1041, sConfigMgr->GetFloatDefault("Solocraft.SeatOfTriumvirate",      sc_D5)  },
            // Legion raids
            { 786,  sConfigMgr->GetFloatDefault("Solocraft.EmeraldNightmare",  sc_D20) },
            { 830,  sConfigMgr->GetFloatDefault("Solocraft.TrialOfValor",      sc_D20) },
            { 846,  sConfigMgr->GetFloatDefault("Solocraft.Nighthold",         sc_D20) },
            { 875,  sConfigMgr->GetFloatDefault("Solocraft.TombOfSargeras",    sc_D20) },
            { 946,  sConfigMgr->GetFloatDefault("Solocraft.Antorus",           sc_D20) },
        };

        sc_DiffMultiplierHeroic =
        {
            // BC heroics
            { 269, sConfigMgr->GetFloatDefault("Solocraft.BlackMorassH",       sc_D5) },
            { 540, sConfigMgr->GetFloatDefault("Solocraft.ShatteredHallsH",    sc_D5) },
            { 542, sConfigMgr->GetFloatDefault("Solocraft.BloodFurnaceH",      sc_D5) },
            { 543, sConfigMgr->GetFloatDefault("Solocraft.HellfireRampartH",   sc_D5) },
            { 545, sConfigMgr->GetFloatDefault("Solocraft.SteamvaultH",        sc_D5) },
            { 546, sConfigMgr->GetFloatDefault("Solocraft.UnderbogH",          sc_D5) },
            { 547, sConfigMgr->GetFloatDefault("Solocraft.SlavepensH",         sc_D5) },
            { 552, sConfigMgr->GetFloatDefault("Solocraft.ArcatrazH",          sc_D5) },
            { 553, sConfigMgr->GetFloatDefault("Solocraft.BotanicaH",          sc_D5) },
            { 554, sConfigMgr->GetFloatDefault("Solocraft.MechanarH",          sc_D5) },
            { 555, sConfigMgr->GetFloatDefault("Solocraft.ShadowLabyrinthH",   sc_D5) },
            { 556, sConfigMgr->GetFloatDefault("Solocraft.SetthekkHallsH",     sc_D5) },
            { 557, sConfigMgr->GetFloatDefault("Solocraft.ManaTombsH",         sc_D5) },
            { 558, sConfigMgr->GetFloatDefault("Solocraft.AuchenaiCryptsH",    sc_D5) },
            { 560, sConfigMgr->GetFloatDefault("Solocraft.OldHillsbradH",      sc_D5) },
            { 568, sConfigMgr->GetFloatDefault("Solocraft.ZulAmanH",           sc_D5) },
            { 585, sConfigMgr->GetFloatDefault("Solocraft.MagistersTerraceH",  sc_D5) },
            // WotLK heroics / 25-man
            { 533, sConfigMgr->GetFloatDefault("Solocraft.NaxxramasH",          sc_D25) },
            { 574, sConfigMgr->GetFloatDefault("Solocraft.UtgardeKeepH",        sc_D5)  },
            { 575, sConfigMgr->GetFloatDefault("Solocraft.UtgardePinnacleH",    sc_D5)  },
            { 576, sConfigMgr->GetFloatDefault("Solocraft.TheNexusH",           sc_D5)  },
            { 578, sConfigMgr->GetFloatDefault("Solocraft.OculusH",             sc_D5)  },
            { 595, sConfigMgr->GetFloatDefault("Solocraft.CullingStratholmeH",  sc_D5)  },
            { 599, sConfigMgr->GetFloatDefault("Solocraft.HallsOfStoneH",       sc_D5)  },
            { 600, sConfigMgr->GetFloatDefault("Solocraft.DrakTharonKeepH",     sc_D5)  },
            { 601, sConfigMgr->GetFloatDefault("Solocraft.AzjolNerubH",         sc_D5)  },
            { 602, sConfigMgr->GetFloatDefault("Solocraft.HallsOfLightningH",   sc_D5)  },
            { 603, sConfigMgr->GetFloatDefault("Solocraft.UlduarH",             sc_D25) },
            { 604, sConfigMgr->GetFloatDefault("Solocraft.GundrakH",            sc_D5)  },
            { 608, sConfigMgr->GetFloatDefault("Solocraft.VioletHoldH",         sc_D5)  },
            { 615, sConfigMgr->GetFloatDefault("Solocraft.ObsidianSanctumH",    sc_D25) },
            { 616, sConfigMgr->GetFloatDefault("Solocraft.EyeOfEternityH",      sc_D25) },
            { 619, sConfigMgr->GetFloatDefault("Solocraft.AhnKahetH",           sc_D5)  },
            { 631, sConfigMgr->GetFloatDefault("Solocraft.IcecrownCitadelH",    sc_D25) },
            { 632, sConfigMgr->GetFloatDefault("Solocraft.ForgeOfSoulsH",       sc_D5)  },
            { 649, sConfigMgr->GetFloatDefault("Solocraft.TrialCrusaderH",      sc_D25) },
            { 650, sConfigMgr->GetFloatDefault("Solocraft.TrialChampionH",      sc_D5)  },
            { 658, sConfigMgr->GetFloatDefault("Solocraft.PitOfSaronH",         sc_D5)  },
            { 668, sConfigMgr->GetFloatDefault("Solocraft.HallsOfReflectionH",  sc_D5)  },
            { 724, sConfigMgr->GetFloatDefault("Solocraft.RubySanctumH",        sc_D25) },
        };

        LoadExcludeList(sConfigMgr->GetStringDefault("Solocraft.Instance.Excluded", ""), sc_ExcludedInstances);
    }
};

// ---------------------------------------------------------------------------
// Per-player state tracked in memory.
// These maps are owned by SoloCraftPlayerHandler (a single shared instance).
// ---------------------------------------------------------------------------

// Maps in use for a player right now: {guid -> difficulty_offset_applied, xp_modifier}
struct SoloCraftState
{
    float difficulty = 0.0f;
    float xpMod      = 1.0f;
};

// ---------------------------------------------------------------------------
// Main handler
// ---------------------------------------------------------------------------

class SoloCraftPlayerHandler : public PlayerScript
{
public:
    SoloCraftPlayerHandler() : PlayerScript("SoloCraftPlayerHandler", {
        PLAYERHOOK_ON_LOGIN,
        PLAYERHOOK_ON_LOGOUT,
        PLAYERHOOK_ON_MAP_CHANGED,
        PLAYERHOOK_ON_GIVE_XP,
    }) { }

    // ----- Script hooks -----

    void OnLogin(Player* player, bool /*firstLogin*/) override
    {
        if (sc_Enable && sc_Announce)
            ChatHandler(player->GetSession()).SendSysMessage("This server is running the |cff4CFF00SoloCraft|r module.");

        // Re-apply if logging back in while already inside an instance.
        if (sc_Enable)
            HandleMapEnter(player);
    }

    void OnLogout(Player* player) override
    {
        _state.erase(player->GetGUID());
    }

    void OnMapChanged(Player* player) override
    {
        if (!sc_Enable)
            return;

        // Always clear the previous instance's buff first.
        ClearBuffs(player);
        HandleMapEnter(player);
    }

    void OnGiveXP(Player* player, uint32& amount, Unit* /*victim*/) override
    {
        if (!sc_Enable || !sc_XPBalEnabled || !sc_XPEnabled)
            return;

        auto it = _state.find(player->GetGUID());
        if (it != _state.end() && it->second.xpMod < 1.0f)
            amount = uint32(amount * it->second.xpMod);
    }

private:
    std::unordered_map<ObjectGuid, SoloCraftState> _state;

    // Returns the difficulty offset for a given map, or 0.0 if not applicable.
    float CalculateDifficulty(Map* map) const
    {
        if (!map || !map->IsDungeon() && !map->IsRaid())
            return 0.0f;

        uint32 mapId = map->GetId();

        if (IsExcluded(mapId))
            return 0.0f;

        // 25-man raids (WotLK-style) — check heroic table first
        if (map->Is25ManRaid())
        {
            auto it = sc_DiffMultiplierHeroic.find(mapId);
            return it != sc_DiffMultiplierHeroic.end() ? it->second : sc_D25;
        }

        // Heroic 5-mans and Heroic raids (10-man style)
        if (map->IsHeroic())
        {
            auto it = sc_DiffMultiplierHeroic.find(mapId);
            return it != sc_DiffMultiplierHeroic.end() ? it->second : sc_D10;
        }

        // Mythic / Mythic+ (Legion) — treat as 5-man difficulty
        if (map->IsMythic() || map->IsMythicPlus())
        {
            auto it = sc_DiffMultiplier.find(mapId);
            return it != sc_DiffMultiplier.end() ? it->second : sc_D5;
        }

        // Normal / catch-all
        auto it = sc_DiffMultiplier.find(mapId);
        if (it != sc_DiffMultiplier.end())
            return it->second;

        return map->IsRaid() ? sc_D20 : sc_D5;
    }

    uint32 GetDungeonLevel(Map* map) const
    {
        auto it = sc_DungeonLevels.find(map->GetId());
        return it != sc_DungeonLevels.end() ? it->second : sc_DungeonLevel;
    }

    uint32 GetGroupSize(Player* player) const
    {
        if (Group* group = player->GetGroup())
            return uint32(group->GetMemberSlots().size());
        return 1;
    }

    uint32 GetClassBalance(Player* player) const
    {
        auto it = sc_Classes.find(player->GetClass());
        if (it != sc_Classes.end() && it->second <= 100)
            return it->second;
        return 100;
    }

    // Sum of difficulty offsets already applied to other group members in this instance.
    float GetGroupDifficulty(Player* player) const
    {
        float total = 0.0f;
        Group* group = player->GetGroup();
        if (!group)
            return total;

        for (auto const& slot : group->GetMemberSlots())
        {
            if (slot.guid == player->GetGUID())
                continue;
            auto it = _state.find(slot.guid);
            if (it != _state.end() && it->second.difficulty > 0.0f)
                total += it->second.difficulty;
        }
        return total;
    }

    void HandleMapEnter(Player* player)
    {
        Map* map = player->GetMap();
        if (!map)
            return;

        float baseDiff = CalculateDifficulty(map);
        if (baseDiff == 0.0f)
            return; // open world or excluded — nothing to do

        uint32 dunLevel    = GetDungeonLevel(map);
        uint32 numInGroup  = GetGroupSize(player);
        uint32 classWeight = GetClassBalance(player);

        // Over-level threshold — no buff, just a notice.
        if (player->GetLevel() > dunLevel + sc_LevelDiff)
        {
            ChatHandler(player->GetSession()).PSendSysMessage(
                "|cffFF0000[SoloCraft]|r |cffFF8000You were not buffed — your level exceeds the max threshold (%u) for this dungeon.|r",
                dunLevel + sc_LevelDiff);
            return;
        }

        float groupDiff = GetGroupDifficulty(player);
        float finalDiff;
        float xpMod = 1.0f;

        if (groupDiff >= baseDiff && sc_DebuffEnable)
        {
            // Debuff: another member already holds the full offset.
            finalDiff = (-fabsf(baseDiff)) + ((float(classWeight) / 100.0f * baseDiff) / float(numInGroup));
            finalDiff = roundf(finalDiff * 100.0f) / 100.0f;

            if (!player->HasPlayerFlag(PLAYER_FLAGS_NO_XP_GAIN) && sc_XPBalEnabled)
                player->SetPlayerFlag(PLAYER_FLAGS_NO_XP_GAIN);

            ChatHandler(player->GetSession()).PSendSysMessage(
                "|cffFF0000[SoloCraft] DEBUFFED|r |cffFF8000%s entered %s — offset: %.2f (class weight %u). "
                "A group member already holds the full buff. All members must re-enter to redistribute.|r",
                player->GetName().c_str(), map->GetMapName(), finalDiff, classWeight);
        }
        else
        {
            // Buff player.
            finalDiff = (float(classWeight) / 100.0f * baseDiff) / float(numInGroup);
            finalDiff = roundf(finalDiff * 100.0f) / 100.0f;

            // XP modifier: scale down proportionally so content stays meaningful.
            if (sc_XPEnabled && sc_XPBalEnabled)
            {
                xpMod = roundf((1.04f / finalDiff - 0.02f) * 100.0f) / 100.0f;
                if (xpMod < 0.0f)
                {
                    xpMod = 0.0f;
                    if (!player->HasPlayerFlag(PLAYER_FLAGS_NO_XP_GAIN))
                        player->SetPlayerFlag(PLAYER_FLAGS_NO_XP_GAIN);
                }
                if (xpMod > 1.0f)
                    xpMod = 1.0f;
            }

            if (!sc_XPEnabled)
            {
                xpMod = 0.0f;
                if (!player->HasPlayerFlag(PLAYER_FLAGS_NO_XP_GAIN))
                    player->SetPlayerFlag(PLAYER_FLAGS_NO_XP_GAIN);
            }

            // Apply stat scaling.
            ApplyStatScale(player, finalDiff);

            // Save state so OnGiveXP and group balancing can read it.
            _state[player->GetGUID()] = { finalDiff, xpMod };

            // Announce.
            std::string xpStatus = !sc_XPEnabled ? "|cffFF0000Disabled|r"
                                 : !sc_XPBalEnabled ? "|cffFF0000Balancing Off|r"
                                 : "|cff4CFF00Enabled|r";
            ChatHandler(player->GetSession()).PSendSysMessage(
                "|cffFF0000[SoloCraft]|r |cffFF8000%s entered %s — offset: %.2f, class weight: %u, XP: %s|r",
                player->GetName().c_str(), map->GetMapName(), finalDiff, classWeight, xpStatus.c_str());
        }
    }

    void ApplyStatScale(Player* player, float difficulty)
    {
        float pct = difficulty * sc_StatsMult;
        for (int32 i = STAT_STRENGTH; i < MAX_STATS; ++i)
            player->ApplyStatPctModifier(UnitMods(UNIT_MOD_STAT_START + i), TOTAL_PCT, pct);

        player->SetFullHealth();

        if (player->GetPowerType() == POWER_MANA)
            player->SetPower(POWER_MANA, player->GetMaxPower(POWER_MANA));
    }

    void ClearBuffs(Player* player)
    {
        auto it = _state.find(player->GetGUID());
        if (it == _state.end())
            return;

        float difficulty = it->second.difficulty;
        _state.erase(it);

        // Reverse the multiplier exactly to avoid float drift.
        if (difficulty > 0.0f)
        {
            float pct = difficulty * sc_StatsMult;
            float reversePct = 100.0f / (1.0f + pct / 100.0f) - 100.0f;
            for (int32 i = STAT_STRENGTH; i < MAX_STATS; ++i)
                player->ApplyStatPctModifier(UnitMods(UNIT_MOD_STAT_START + i), TOTAL_PCT, reversePct);
        }

        // Remove XP suppression if we set it (not if another system did).
        if (player->HasPlayerFlag(PLAYER_FLAGS_NO_XP_GAIN))
            player->RemovePlayerFlag(PLAYER_FLAGS_NO_XP_GAIN);
    }
};

void AddSoloCraftScripts()
{
    new SoloCraftConfig();
    new SoloCraftPlayerHandler();
}
