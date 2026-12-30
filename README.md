# Nerf Herder for AzerothCore

An AzerothCore module for nerfing creatures en masse for various purposes.

This mod is meant to work in cooperation with [AutoBalance](https://github.com/azerothcore/mod-AutoBalance).

## Features

Each of these features is optional.  Does not affect world database.  Uninstalling the mod and restarting the server will erase any actions taken by this mod.

- World
    - Nerf capitol guards to match max player level
    - Nerf town guards to match zone recommended level
    - Nerf faction leaders to be defeatable w/ small party
    - Nerf world bosses to be defeatable w/ small party
- Dungeons & Raids
    - Nerf specific encounters to be completable solo or w/ small group (see [details](https://github.com/whipowill/wow-acore-mod-nerf-herder/tree/master/RAIDS.md)) **<-- most development is here now**
- Heroic
    - Nerf heroic dungeons with a flat percentage damage cut
- Party
    - Nerf high level players when partied w/ low level friends

## AutoBalance

Below are my recommended "curve floors" for [AutoBalance](https://github.com/azerothcore/mod-AutoBalance) settings.  I share this just as a helpful guide for what has worked really well for me in tuning my server to work with few players while not making instances rediculously easy:

```
5 man = 0.26
10 man = 0.16
15 man = 0.14
20 man = 0.12
25 man = 0.08
40 man = 0.03
```

Essentially, this works out to making dungeons have a minimum difficulty floor of 2 players for dungeons and 5 players for raids (meaning, the strength of the mobs is as if you entered the dungeon w/ this many players, even if you enter with one).

So you can't just waltz into a end game raid and dominate by yourself, bc these settings won't allow mobs in a raid or dungeon to be easier than mobs in the open world.  These settings maintain a difficulty curve that makes sense and feels consistent w/ how difficult mobs are in the open world.

I also recommend limiting crowd control abilities to 2 seconds.

## Additional Notes

- If you are standing right next to a respawn of a previously nerfed creature, they might show the wrong level.  But if you run ``.npc info`` on them (or leave and come back) it will show correct.

## Credits

Special thanks to 55Honey for his [ZoneDebuff](https://github.com/55Honey/Acore_ZoneDebuff) method.

## License

[GNU Affero General Public License v3.0](LICENSE)

## External Links

- [AzerothCore](https://github.com/azerothcore/azerothcore-wotlk)
- [AutoBalance](https://github.com/azerothcore/mod-AutoBalance)
- [NPCBots](https://github.com/trickerer/AzerothCore-wotlk-with-NPCBots)
- [Vanilla Naxx](https://github.com/sogladev/mod-vanilla-naxxramas)