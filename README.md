# mod-solocraft

ArgusCore module that scales a solo player's stats so they can complete group content alone.

Built for **ArgusCore** (TrinityCore Legion 7.3.5 fork).

---

## What it does

When a player enters a dungeon or raid solo, SoloCraft applies a stat percentage bonus proportional to the content's difficulty. The harder the content, the larger the buff. When the player leaves, stats are reversed exactly — no float drift.

- **Stats scaled:** Strength, Agility, Stamina, Intellect, Spirit
- **XP balancing:** XP earned inside a scaled instance is reduced proportionally so solo farming isn't trivially fast
- **Group balancing:** If a group enters together, the offset is split across members. If one member already holds the full offset, new joiners are debuffed instead
- **Per-class weight:** Each class can be tuned independently (0–100 % of the full multiplier)
- **Per-dungeon tables:** Every instance from Classic through Legion has its own configurable multiplier and base level
- **Exclude list:** PvP/arena maps can be excluded from scaling

---

## Installation

### 1. Build with ArgusCore

Pass the module path to CMake when configuring ArgusCore:

```
cmake -DARGUS_EXTRA_MODULE_DIRS="C:/path/to/mod-solocraft" C:/path/to/ArgusCore
```

Multiple modules:

```
cmake -DARGUS_EXTRA_MODULE_DIRS="C:/path/mod-solocraft;C:/path/mod-solo-lfg" C:/path/to/ArgusCore
```

### 2. Copy the config

Copy `conf/Solocraft.conf.dist` to your worldserver config folder and rename it to `Solocraft.conf`. Then set `Solocraft.Enable = 1` to turn it on.

---

## Configuration

| Key | Default | Description |
|---|---|---|
| `Solocraft.Enable` | `0` | Master switch. Set to `1` to enable. |
| `Solocraft.Announce` | `1` | Print a login message to players when enabled. |
| `SoloCraft.Debuff.Enable` | `1` | Debuff group members who enter after the full offset is already claimed. |
| `SoloCraft.Spellpower.Mult` | `1.0` | Spellpower bonus multiplier for casters. |
| `SoloCraft.Stats.Mult` | `100.0` | Stat percentage multiplier applied per difficulty unit. |
| `Solocraft.XP.Enabled` | `1` | Allow XP gain inside scaled instances. |
| `Solocraft.XPBal.Enabled` | `1` | Reduce XP proportionally to the difficulty offset applied. |
| `Solocraft.Max.Level.Diff` | `10` | Max player level above the dungeon's base level for scaling to apply. |
| `Solocraft.Dungeon.Level` | `110` | Catch-all base level for instances not explicitly listed. |

### Catch-all difficulty multipliers

| Key | Default | Applies to |
|---|---|---|
| `Solocraft.Dungeon` | `5.0` | Normal 5-man dungeons |
| `Solocraft.Heroic` | `10.0` | Heroic dungeons and 10-man raids |
| `Solocraft.Raid20` | `20.0` | Legion raids |
| `Solocraft.Raid25` | `25.0` | 25-man raids |
| `Solocraft.Raid40` | `40.0` | 40-man raids |

### Per-class balance weight

Each class can be weighted independently. `100` = full multiplier, `0` = no scaling for that class.

```
SoloCraft.WARRIOR      = 100
SoloCraft.PALADIN      = 100
SoloCraft.HUNTER       = 100
SoloCraft.ROGUE        = 100
SoloCraft.PRIEST       = 100
SoloCraft.DEATH_KNIGHT = 100
SoloCraft.SHAMAN       = 100
SoloCraft.MAGE         = 100
SoloCraft.WARLOCK      = 100
SoloCraft.MONK         = 100
SoloCraft.DRUID        = 100
SoloCraft.DEMON_HUNTER = 100
```

### Exclude maps from scaling

```
Solocraft.Instance.Excluded = "489,529,559,562"
```

Comma-separated list of map IDs. Useful for PvP and arena maps where scaling would be disruptive.

---

## Instance coverage

| Expansion | Coverage |
|---|---|
| Classic | Full — all dungeons and raids |
| Burning Crusade | Full — all dungeons, heroics, and raids |
| Wrath of the Lich King | Full — all dungeons, heroics, 10-man, and 25-man raids |
| Cataclysm / MoP / WoD | Catch-all multipliers (no per-dungeon entries needed) |
| Legion (7.0–7.3) | Full — all 13 dungeons and 5 raids |

Per-instance multipliers and base levels are fully configurable in `Solocraft.conf.dist`.

---

## Credits

Based on [mod-solocraft](https://github.com/azerothcore/mod-solocraft) for AzerothCore (Traesh, Conan513, StygiatheBest, StygianTheBest).  
Ported and extended for ArgusCore: adapted to TrinityCore API, replaced DB-backed state with in-memory tracking, added Legion instances.
