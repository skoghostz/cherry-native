<p align="center"><img src="https://raw.githubusercontent.com/skoghostz/cherry-native/main/android/images/cherry.png" alt="Cherry Native logo" width="128"></p>

<h1 align="center">Cherry Native</h1>

<p align="center">
  Nintendo Switch 1 and Switch 2 games, from dumps of your own console, running natively on Android.
</p>

<p align="center">
  <a href="https://github.com/skoghostz/cherry-native/releases"><img alt="release" src="https://img.shields.io/github/v/release/skoghostz/cherry-native?include_prereleases&color=c2185b"></a>
  <img alt="license" src="https://img.shields.io/badge/license-GPL--3.0--or--later-blue">
  <img alt="platform" src="https://img.shields.io/badge/Android-10%2B%20(Legacy%2C%20Mali)%20%C2%B7%2013%2B%20(Standard)-green">
</p>

> [!NOTE]
> Unofficial and experimental. Not affiliated with Nintendo. Cherry Native contains no Nintendo code, firmware or keys:
> it only reads dumps of games you own, made from your own console. Don't ask for games, keys or dumps.

## What it is

Cherry Native plays **Switch 1 and Switch 2 games** on Android phones and handhelds. It is not an emulator: like Wine,
the game's own ARM64 code runs on the phone's CPU, Cherry Native supplies the system services it calls, and its
graphics are translated to Vulkan. Shaders are prepared once per game and kept between starts.

Cherry Native is a fork of **[Banana Native](https://git.eden-emu.dev/Wick3dPhant0m/BananaNative)** (Switch 2) and
**[Peanuts Native](https://github.com/igawa6/peanuts-native)** (Switch 1), joined into one app with its own interface,
performance presets and fixes.

## Download

Get the APK from [Releases](https://github.com/skoghostz/cherry-native/releases). Install it, allow **All files
access**, then add your game with the **+** button and tap **Build**.

## Cherry comes in three flavours: Standard, Legacy and Mali

Pick the APK that matches your phone's **Android version** and **GPU**. All three read the same game folders and saves.

> [!IMPORTANT]
> **Check your Android version first** (Settings › About phone › Android version). 
> Standard needs **Android 12 or newer**; the APKs named `-android10` need **Android 10 or newer**.
> On Android 10 or 11 the Standard APK does not install ("App not installed" / "There was a problem parsing the package"): take Legacy (Snapdragon) or Mali.

| | **Standard** | **Legacy** | **Mali** |
|---|---|---|---|
| APK | `CherryNative-…-standard.apk` | `CherryNative-…-legacy-android10.apk` | `CherryNative-…-mali-android10.apk` |
| **Android** | **12, 13, 14, 15, 16** (not 10 or 11) | **10, 11, 12, 13, 14, 15, 16** | **10, 11, 12, 13, 14, 15, 16** |
| GPU | Snapdragon (Adreno 6xx, 7xx, 8xx) | Older Snapdragon (Adreno 6xx) | MediaTek Dimensity, Exynos, Tensor (Arm Mali / Immortalis) |
| CPU | 64-bit ARM (arm64-v8a) | 64-bit ARM (arm64-v8a) | 64-bit ARM (arm64-v8a) |
| RAM | 8 GB+ for Switch 1, 12 GB+ for Switch 2 | 3 to 6 GB | 8 GB+ for Switch 1, 12 GB+ for Switch 2 |
| Switch 1 games | Yes | Yes | Yes, with the engine made for Mali GPUs |
| Switch 2 games | Yes (Asterwake engine) | No | Yes, experimental (Asterwake engine with Mali shadow buffers) |
| GPU drivers included | Turnip 944ddb8 | Turnip Autotuner and Turnip 944ddb8 (Adreno 610 and up) | The phone's own driver; PanVK drivers can be downloaded in the app |
| RAM defaults | The game's profile | RAM saver on, smaller image blocks, softer textures | RAM saver on, smaller image blocks |
| Recommended for | Recent Snapdragon phones and handhelds (e.g. AYN Thor, Snapdragon 8 Gen 2 / 8 Elite, Poco F5) | Old or low-RAM Snapdragon phones (e.g. Redmi Note 8) | Phones with a Mali or Immortalis GPU |

Not sure? Go in this order:

1. **Mali or Immortalis GPU** (MediaTek, Exynos, Tensor) → **Mali**, on any Android from 10.
2. **Snapdragon on Android 10 or 11** → **Legacy** (Standard does not install there).
3. **Snapdragon with 6 GB of RAM or less** → **Legacy**.
4. **Any other Snapdragon on Android 12 or newer** → **Standard**. Switch 2 games need a Vulkan 1.3 driver.

Free storage: a game needs room for its shaders and pack, about 1.3× the size of the game plus 0.5 GB (the app shows the estimate before Prepare).

## What you need

- A phone or handheld that matches one of the flavours above (Android 12+ for Standard, Android 10+ for Legacy and Mali).
- Your own dump of the game: a folder (`base/`, `updates/`, `dlc/`) or an NSP made from your own console.
- For Switch 1 games, the keys and firmware dumped from your own console.

## Supported games

- **Switch 1:** 229 games. 202 come from our library (Peanuts Native's profiles plus our own fixes); the 28 listed first are newer (8 in 1.2.1, 20 in 351) and have not been tested in Cherry yet.
- **Switch 2:** the games under *Switch 2* are supported and tested on Android phones.
- **Switch 2, tested with problems:** games players ran on Android that do not look or run right yet.
- **Switch 2, experimental:** more Switch 2 games are in the app, with no report of them starting on Android yet. They are listed under
  [*Switch 2, experimental*](#switch-2-experimental-not-confirmed-on-android): try them, but no promise that they work yet.

### Switch 2 (from Banana Native)

| Game | Title ID | Version |
|---|---|---|
| Donkey Kong Bananza | `040074A01BF12000` | update 458752 |
| Fire Emblem: Fortune's Weave | `04007EF01F8AE000` | update 131072 |
| Mario Kart World | `0400C3F00006E000` | 1.0.0, 1.8.0 |
| Pokémon Pokopia | `0400A3A01EE4C000` | update 655360 (2.0.1) |
| The Legend of Zelda: Ocarina of Time | `0400486024DEC000` | 2.0 |
| Star Fox | `0400E88025B1A000` | update 131072 |
| Mario Tennis Fever | `0400D4201C6EA000` | update 327680 (1.1.1) |
| Fast Fusion | `040041E0212AE000` | update 262144 |
| Hyrule Warriors: Age of Imprisonment | `04003F40232DE000` | update 196608 |
| Super Mario Bros. Wonder - Nintendo Switch 2 Edition | `040015100B514001` | update 327680 (1.2.1) |
| Yoshi and the Mysterious Book | `0400245021D2C000` | 1.0.2 |
| Orbitals | `040032B023CA4000` | 1.1.2.0 |
| Kirby and the Forgotten Land - Nintendo Switch 2 Edition | `04004D300C5AE001` | 1.1.0 (program 1) |
| Nintendo Switch 2 Welcome Tour | `040057C02159A000` | v262144 |
| Kirby Air Riders | `040077201BE50000` | v458752 |
| The Duskbloods Network Test (not playable yet) | `0400D1D02399A000` | v0 |
| Splatoon Raiders (runs; some dialog text is missing, the rewards page is slow) | `0400380020056000` | update 65536 |

### Switch 2, tested on Android by players (with problems)

These left the experimental list: the developer or a player ran them on an Android device. **Tested does not mean fixed:** see *Result*.

| Game | Title ID | Version | Result | Tested by |
|---|---|---|---|---|
| Resident Evil 4 | `0400569027BF4000` | v131072 | Draws its whole picture in the 354 test builds with a Turnip driver, about 15 to 22 fps on a Snapdragon 8 Elite. The Qualcomm driver 891.14 still draws it black | the developer, [DrMarte-67](https://github.com/DrMarte-67) |
| ELDEN RING Tarnished Edition | `0400F5802371E000` | v0 (1.0.1) | Tested on a Snapdragon phone. Has its own settings page, from Elden Native | the developer |
| The Witcher 3: Wild Hunt — Nintendo Switch 2 Edition | `040012F028BC2000` | v0 (5.01) | Runs with the right picture since 1.2.1, about 26 to 30 fps on a Snapdragon 8 Elite. Plants still shimmer while the camera moves, and heat lowers the frame rate | the developer, [Drik0](https://github.com/Drik0) |
| Xenoblade Chronicles: Definitive Edition – Nintendo Switch 2 Edition | `0400FF500E34A001` | v0 (2.0.0) | Crashed at start on 349. Fixed in 351, waiting for a new test | [halasik3](https://github.com/halasik3) |
| PRAGMATA | `0400C76024710000` | v196608 | Crashed at start on 349. Fixed in 351, waiting for a new test | [xxxnas](https://github.com/xxxnas), [dazziboo-ctrl](https://github.com/dazziboo-ctrl), [viva-dany-lgtm](https://github.com/viva-dany-lgtm) |
| Stellar Blade Complete Edition | `0400341027E14000` | v0 (1.0.0) | Prepare stopped on 352. Fixed in the code in 1.2.1, waiting for a new test | [dazziboo-ctrl](https://github.com/dazziboo-ctrl) |

### Switch 2, experimental (not confirmed on Android)

These games are in the APK, but we have no report of them starting on Android yet. Most profiles come from [nxnative](https://github.com/seedds/nxnative), where they were brought up on the Mac; the last ones come from Banana Native. They may not boot, may crash, or may need more RAM than your phone has (several reserve the Switch 2's 9 GB memory pool). No promise that they work: reports of what happens on your device are welcome.

| Game | Title ID | Version |
|---|---|---|
| Red Dead Redemption: Nintendo Switch 2 Edition | `040000B0196AA000` | v458752 |
| Kunitsu-Gami: Path of the Goddess | `04000470212CE000` | v0 (4.1.0) |
| Resident Evil 7 Biohazard Gold Edition | `0400101024F7A000` | v0 |
| Hollow Knight: Silksong – Nintendo Switch 2 Edition | `040013C00E930000` | v0 (1.0.30000) |
| Mario Kart 8 Deluxe | `0400152000022000` | v0 (4.0.1) |
| DELTARUNE | `0400303021AAC000` | v655360 |
| Xenoblade Chronicles X: Definitive Edition – Nintendo Switch 2 Edition | `0400453019AA8001` | v0 (2.0.0) |
| Animal Crossing: New Horizons – Nintendo Switch 2 Edition | `04006F8002326000` | v0 (3.0.3) |
| Xenoblade Chronicles 3 – Nintendo Switch 2 Edition | `040074F013262001` | v786432 (3.0.0) |
| The Legend of Zelda: Breath of the Wild – Nintendo Switch 2 Edition | `04007EF00011E001` | v0 (1.9.0) |
| The Elder Scrolls V: Skyrim Anniversary Edition | `04008C6024BB4000` | v0 (1.7.86.0) |
| Persona 3 Reload | `040091C0232EE000` | v262144 |
| Hogwarts Legacy | `04009570209F8000` | v0 |
| eFootball Kick-Off! | `0400984020BE8000` | v0 |
| Pokémon Scarlet – Nintendo Switch 2 Edition | `0400A3D008C5C000` | v0 (4.0.0) |
| Resident Evil Requiem | `0400A58024718000` | v0 |
| The Elder Scrolls IV: Oblivion Remastered | `0400A71024D16000` | v0 (0.1) |
| The Adventures of Elliot: The Millennium Tales | `0400B6302227E000` | v196608 |
| Pikmin 4 – Nintendo Switch 2 Edition | `0400B7C00933A000` | v0 (2.0.0) |
| Devil May Cry 5 | `0400CA902660C000` | v0 (1.1.0) |
| Bravely Default Flying Fairy HD Remaster | `0400DC401FCE6000` | v131072 |
| Cyberpunk 2077 | `0400DDB020648000` | v262144 |
| Xenoblade Chronicles 2 – Nintendo Switch 2 Edition | `0400E95004038001` | v0 (3.0.1) |
| The Legend of Zelda: Tears of the Kingdom – Nintendo Switch 2 Edition | `0400F2C0115B6001` | v0 (1.4.3) |
| Pokémon Legends: Z-A – Nintendo Switch 2 Edition | `0400F43008C44001` | v0 (2.0.2) |
| Nintendo Switch Sports Resort | `04008E001F098000` | v65536 |
| Sonic Frontiers Definitive Edition | `0400921025B32000` | v65536 (1.0.0) |
| Overcooked! 2 - Nintendo Switch 2 Edition | `04006FD0080B2001` | v0 |
| Super Mario Odyssey - Nintendo Switch 2 Edition | `0400000000010000` | v0 |
| Super Mario Party Jamboree - Nintendo Switch 2 Edition + Jamboree TV | `0400965017338001` | v458752 |
| DAVE THE DIVER – Nintendo Switch 2 Edition | `040097F018538001` | v0 (1.0.5), new in 1.2.1 |
| DYNASTY WARRIORS: ORIGINS | `0400617024E42000` | v0 (1.0.6), new in 1.2.1 |
| EA SPORTS FC 26 | `0400C460219B2000` | v0, new in 1.2.1 |
| EA SPORTS FC 27 | `0400CE0025D42000` | v0, new in 1.2.1 |
| Fallout 4 Anniversary Edition | `0400B7A02454A000` | v0 (1.11.290), new in 1.2.1 |
| FINAL FANTASY VII REBIRTH | `04008BE0262BC000` | v0 (1.0.3), new in 1.2.1 |
| FINAL FANTASY VII REMAKE INTERGRADE | `040093D0233B0000` | v0 (1.0.1), new in 1.2.1 |
| Harvest Moon: Echoes of Teradea – Nintendo Switch 2 Edition | `0400839022642001` | v0 (1.1.0), new in 1.2.1 |
| High On Life 2 | `0400410024C4E000` | v0 (1.0.9), new in 1.2.1 |
| HITMAN World of Assassination – Signature Edition | `04006CC0223D2000` | v0 (1.0.12), new in 1.2.1 |
| Metroid Prime 4: Beyond – Nintendo Switch 2 Edition | `040019A01E2F2001` | v0 (1.1.0), new in 1.2.1 |
| Mewgenics | `04009B802881A000` | v0 (1.1.21220), new in 1.2.1 |
| Mina the Hollower – Nintendo Switch 2 Edition | `0400DCD01F306000` | v0 (1.0.5), new in 1.2.1 |
| RAIDOU Remastered: The Mystery of the Soulless Army | `04003FB022F4E000` | v0 (1.11), new in 1.2.1 |
| SnowRunner | `0400B3E026C64000` | v0 (1.45.1), new in 1.2.1 |
| Sonic Racing: CrossWorlds – Nintendo Switch 2 Edition | `04006E001823C001` | v0 (2.01), new in 1.2.1 |
| Starsand Island | `0400C3F0272EE000` | v524288, new in 1.2.1 |
| STREET FIGHTER 6 | `040078001CCF6000` | v0 (1.0.17), new in 1.2.1 |
| Super Meat Boy 3D | `040062C02722A000` | v0 (1.5.3), new in 1.2.1 |
| Wo Long: Fallen Dynasty Complete Edition | `04009360204A8000` | v0 (1.0.1), new in 1.2.1 |
| Yakuza 0 Director's Cut | `0400BBB020FF0000` | v0 (1.15), new in 1.2.1 |
| Yakuza Kiwami | `0400F65024266000` | v0 (2.12), new in 1.2.1 |

### Switch 1 (from Peanuts Native 0.2.3 and Banana Native, 229 games)

| Game | Title ID | Game update |
|---|---|---|
| Constance | `010030B01DC52000` | v131072 (1.1.2), new in 1.2.1, not tested in Cherry |
| Dreadout | `01000B202041A000` | v131072 (1.0.3), new in 1.2.1, not tested in Cherry |
| Moomin: Midsummer Madness | `010009E0263CA000` | v262144 (1.0.4), new in 1.2.1, not tested in Cherry |
| Ni no Kuni II: Revenant Kingdom | `0100BE7013E06000` | v65536 (1.10), new in 1.2.1, not tested in Cherry |
| Sifu | `01007B5017A12000` | v393216 (experimental), new in 1.2.1, not tested in Cherry |
| SIGNALIS | `0100307018934000` | v262144 (1.4), new in 1.2.1, not tested in Cherry |
| Slots & Daggers | `0100A23026CF6000` | v131072 (1.0.2), new in 1.2.1, not tested in Cherry |
| Woodo | `01001B90277BE000` | v131072 (1.1), new in 1.2.1, not tested in Cherry |
| Apollo Justice: Ace Attorney Trilogy | `010020D01B890000` | v65536 (new in 351, not tested in Cherry) |
| Bloodstained: Curse of the Moon 2 | `01004680124E6000` | v327680 (new in 351, not tested in Cherry) |
| Cytus α | `010063100B2C2000` | v393216 (new in 351, not tested in Cherry) |
| FINAL FANTASY V | `0100AA201415C000` | v393216 (new in 351, not tested in Cherry) |
| FINAL FANTASY VI | `0100AA001415E000` | v458752 (new in 351, not tested in Cherry) |
| It Takes Two | `010092A0172E4000` | v196608 (new in 351, not tested in Cherry) |
| Kirby's Dream Buffet | `0100A8E016236000` | v0 (new in 351, not tested in Cherry) |
| Mario Golf: Super Rush | `0100C9C00E25C000` | v262144 (new in 351, not tested in Cherry) |
| Metroid Prime 4: Beyond | `010019A01E2F2000` | v131072 (new in 351, not tested in Cherry) |
| Overcooked! All You Can Eat | `0100F28011892000` | v786432 (new in 351, not tested in Cherry) |
| Persona 5 Tactica | `010087701B092000` | v262144 (new in 351, not tested in Cherry) |
| Princess Peach: Showtime! | `01007A3009184000` | v0 (new in 351, not tested in Cherry) |
| ROMANCE OF THE THREE KINGDOMS XIV: Diplomacy and Strategy Expansion Pack | `0100ED7012DB2000` | v458752 (new in 351, not tested in Cherry) |
| Sonic Superstars | `01008F701C074000` | v327680 (new in 351, not tested in Cherry) |
| South Park: The Stick of Truth | `010095300B6A4000` | v65536 (new in 351, not tested in Cherry) |
| Super Mario 3D All-Stars | `010049900F546000` | v393216 (new in 351, not tested in Cherry) |
| Super Nintendo Entertainment System – Nintendo Classics | `01008D300C50C000` | v1966080 (new in 351, not tested in Cherry) |
| The Binding of Isaac: Rebirth | `01009BC00C38A000` | v0 (new in 351, not tested in Cherry) |
| The Rogue Prince of Persia | `01008D9022462000` | v262144 (new in 351, not tested in Cherry) |
| Twelve Minutes | `0100CD701434C000` | v0 (new in 351, not tested in Cherry) |
| 13 Sentinels: Aegis Rim | `01003FC01670C000` | 1.10 |
| Advance Wars 1+2: Re-Boot Camp | `0100300012F2A000` | 1.0.0 (base) |
| AI: THE SOMNIUM FILES - nirvanA Initiative | `0100713016CCC000` | 1.0.2 |
| Animal Crossing: New Horizons | `01006F8002326000` | 3.0.3 |
| AO Tennis 2 | `010047000E9AA000` | 1.7.0 |
| ASTLIBRA Revision | `0100F8D01A06E000` | 1.1.0 |
| ASTRAL CHAIN | `01007300020FA000` | 1.0.1 |
| BALL x PIT | `010086A022444000` | 1.308 |
| Batman: Arkham Asylum | `0100E870163CA000` | 1.0.0 (base) |
| Batman: Arkham Knight | `0100ACD0163D0000` | 1.0.5 |
| Battle Brothers | `0100C5000F294000` | 1.14.0 |
| Bayonetta | `010076F0049A2000` | 1.1 |
| Bayonetta 2 | `01007960049A0000` | 1.2 |
| Bayonetta 3 | `01004A4010FEA000` | 1.2.0 |
| BioShock Infinite: The Complete Edition | `0100D560102C8000` | 1.0.1 |
| Bluey: The Videogame | `01008C2019598000` | 1.0.13 |
| Borderlands 3 Ultimate Edition | `01009970122E4000` | 1.0.3 |
| Broforce | `010060A00B53C000` | 1.1.3167 |
| Brotato | `01002EF01A316000` | 1.1.14.5a |
| Burnout Paradise Remastered | `0100DBF01000A000` | 1.0.0 (base) |
| Captain Toad: Treasure Tracker | `01009BF0072D4000` | 1.4.2 |
| Captain Tsubasa 2: World Fighters | `01009720213B0000` | 1.0.6 |
| Captain Tsubasa: Rise of New Champions | `0100EAE010560000` | v1048576 |
| Castlevania: Belmont's Curse | `0100BA4026E94000` | 1.1.0 |
| Chained Echoes | `0100C510166F0000` | v1310720 |
| Crash Bandicoot 4: It's About Time | `010073401175E000` | 1.2 (provisional) |
| Crash Bandicoot N. Sane Trilogy | `0100D1B006744000` | 1.0.0 |
| Crash Team Racing Nitro-Fueled | `0100F9F00C696000` | 1.0.15 |
| CRISIS CORE –FINAL FANTASY VII– REUNION | `01004BC0166CC000` | 1.0.0 |
| Cult of the Lamb | `01002E7016C46000` | 1.5.28 |
| DAVE THE DIVER | `010097F018538000` | 1.0.6.1267 |
| Dead Cells | `0100646009FBE000` | 1.25.0 |
| DEAD OR ALIVE Xtreme 3 Scarlet | `01009CC00C97C000` | 1.0.6 |
| Demon Slayer -Kimetsu no Yaiba- The Hinokami Chronicles 2 | `0100AD80208A8000` | 1.80 |
| Devil May Cry 3 Special Edition | `01007B600D5BC000` | 1.0.0, 1.0.1 |
| Diablo III: Eternal Collection | `01001B300B9BE000` | 2.7.7.92380 |
| Digimon Story Time Stranger | `010062E01FE0C000` | 1.2.2 |
| Dispatch | `01008BA02525A000` | 1.0.19657 |
| Donkey Kong Country Returns HD | `01009D901BC56000` | 1.1.0 |
| Donkey Kong Country: Tropical Freeze | `0100C1F0051B6000` | 1.0.2 |
| Doraemon Story of Seasons | `010073700E412000` | 1.1.0 |
| Doraemon Story of Seasons - Friends of the Great Kingdom | `01009B50139A8000` | 1.3.0 |
| Double Dragon Revive | `01006AE02236C000` | 1.0.0, N1.10 |
| DRAGON BALL FIGHTERZ | `0100A250097F0000` | 1.0.0 (base), v1703936 (1.33) |
| DRAGON BALL Z: KAKAROT + A NEW POWER AWAKENS SET | `010051C0134F8000` | 1.70 |
| DRAGON BALL: Sparking! ZERO | `010035F022078000` | 1.0.0 (base) |
| DRAGON QUEST I & II HD-2D Remake | `0100D7C01F254000` | 1.0.2 |
| DRAGON QUEST III HD-2D Remake | `01003E601E324000` | 1.1.2 |
| DRAGON QUEST VII Reimagined | `0100A9D01C446000` | 1.2.0 |
| DRAGON QUEST XI S: Echoes of an Elusive Age – Definitive Edition | `01006C300E9F0000` | 1.0.4 |
| Dreadout 2 | `010032B01C6F2000` | 0.7 |
| EA SPORTS FC 27 | `0100C49025D3E000` | 1.8d.6523 |
| Europa | `0100C8E01DD16000` | 1.4.0 |
| FANTASIAN Neo Dimension | `01001BB01E8E2000` | 1.0.0, 1.0.2 |
| FANTASY LIFE i: The Girl Who Steals Time | `0100755017EE0000` | 2.2.0 (and 1.5.0) |
| FINAL FANTASY (Pixel Remaster) | `01000EA014150000` | 1.2.0 |
| FINAL FANTASY RESONANCE | `0100606026F12000` | 1.0.1 |
| FINAL FANTASY RESONANCE, Asian release | `0100B8A026F14000` | 1.0.1 |
| FINAL FANTASY TACTICS - The Ivalice Chronicles | `010038B015560000` | 1.2.0 |
| FINAL FANTASY XII THE ZODIAC AGE | `0100EB100AB42000` | 1.1.0 |
| Fire Emblem Engage | `0100A6301214E000` | 2.0.0 |
| Fire Emblem: Three Houses | `010055D009F78000` | 1.2.0 |
| GrimGrimoire OnceMore | `0100189018E56000` | 1.0.0 |
| Hades | `0100535012974000` | 1.0.38233 |
| Hades II | `0100A00019DE0000` | base game |
| Hogwarts Legacy | `0100F7E00C70E000` | 1.0.5 |
| Hollow Knight | `0100633007D48000` | 1.5.12620 |
| Hollow Knight: Silksong | `010013C00E930000` | 1.0.30000 |
| Hyrule Warriors: Age of Calamity | `01002B00111A2000` | 1.3.0, 1.4.1 |
| Iconoclasts | `0100BC60099FE000` | 1.15p |
| INAZUMA ELEVEN: Victory Road | `0100B36008F90000` | 7.0.0 |
| Inscryption | `010027F017B12000` | 1.41.2 |
| INSIDE | `0100D2D009028000` | 1.0.3 (and 1.0.0) |
| Is This Seat Taken? | `0100B1F023E08000` | 1.0.1 |
| Katamari Damacy REROLL | `0100D7000C2C6000` | 1.2 |
| Kingdom Hearts Final Mix | `010090C022978001` | 1.0.0 (program 1) |
| Kingdom Hearts II Final Mix | `010090C022978003` | 1.0.0 (program 3) |
| Kirby and the Forgotten Land | `01004D300C5AE000` | 1.1.0 |
| Kirby Star Allies | `01007E3006DDA000` | 4.0.0a |
| Kirby's Return to Dream Land Deluxe | `01006B601380E000` | 1.0.0 (base) |
| K-Pop Rising - Dream to Shine | `0100C9302832C000` | 1.0.6962 |
| LEGO 2K Drive | `0100739018020000` | 1.17 |
| LEGO CITY UNDERCOVER | `010085500130A000` | 1.0.3 |
| LEGO MARVEL Super Heroes | `01006F600FFC8000` | 1.0.1 |
| Luigi's Mansion 3 | `0100DCA0064A6000` | 1.4.0 |
| Mario & Luigi: Brothership | `01006D0017F7A000` | 1.0.1 (Android unverified) |
| Mario + Rabbids Kingdom Battle | `010067300059A000` | 1.9.589692 |
| Mario Kart 8 Deluxe | `0100152000022000` | 4.0.0, 4.0.1 |
| Mario Tennis Aces | `0100BDE00862A000` | 3.1.0 |
| Mario vs. Donkey Kong | `0100B99019412000` | 1.0.0 |
| Master Detective Archives: RAIN CODE | `0100149019460000` | 1.4.0 |
| Mega Man 11 | `0100B0C0086B0000` | 1.0.1 |
| Mega Man Star Force Legacy Collection | `0100C99024EDE000` | 1.0.1 |
| Melatonin | `010012301932A000` | 231013_2 (provisional; plays on Android with Turnip) |
| Metroid Dread | `010093801237C000` | 2.1.0 |
| Metroid Prime Remastered | `010012101468C000` | 1.0.0 (base) |
| Mighty Morphin Power Rangers: Rita's Rewind | `0100CAC01C2E4000` | 1.0.7 (Android bring-up) |
| Mina the Hollower | `0100DCD01F306000` | 1.0.0 |
| Minecraft Dungeons II | `0100A7C01B792000` | 1.1.3.0 |
| Monster Hunter Rise | `0100B04011742000` | 16.0.2 |
| Monster Hunter Stories 2: Wings of Ruin | `0100E21011446000` | 1.5.2 |
| Monster Sanctuary | `0100A0F00DA68000` | 2.1.0 (provisional, packed on a PC, not run on a device) |
| MotoGP 25 | `01006C7021024000` | 1.0.4 (`v262144`) |
| My Time at Sandrock | `0100B63016916000` | 1.4.2.0 (provisional, packed on a PC, not run on a device) |
| NARUTO X BORUTO Ultimate Ninja STORM CONNECTIONS | `01005A20190A6000` | 1.70 (Android bring-up) |
| NARUTO X BORUTO Ultimate Ninja STORM CONNECTIONS, US release | `0100D2D0190A4000` | 1.70 (Android bring-up) |
| NBA 2K26 | `0100CBF022E18000` | 1.03 |
| New Pokemon Snap | `0100F4300BF2C000` | v0 |
| NieR:Automata The End of YoRHa Edition, Asian release | `0100B8E016F76000` | 1.0.3 |
| No More Heroes 3 | `01007C600EB42000` | 1.1.1 |
| OCTOPATH TRAVELER | `010057D006492000` | 1.0.5 |
| Octopath Traveler 0 | `01005270232F2000` | 1.0.5 |
| OCTOPATH TRAVELER II | `0100A3501946E000` | 1.1.1 |
| Ōkami HD | `0100276009872000` | 1.0.0 (base) |
| Once Upon a Katamari | `0100BDF0197C8000` | 2.0.2 |
| One Piece Odyssey Deluxe Edition | `0100D9601A994000` | 1.0.0 |
| One Piece Pirate Warriors 4 | `01008FE00E2F6000` | 1.0.0, 1.8.7 |
| Ori and the Blind Forest: Definitive Edition | `010061D00DB74000` | 1.0.2 |
| Ori and the Will of the Wisps | `01008DD013200000` | 1.2.1 |
| Outer Wilds | `01003DC0144B6000` | 1.1.14 |
| Paper Mario: The Thousand-Year Door | `0100ECD018EBE000` | 1.0.1 |
| Pepper Grinder | `0100B98019068000` | 1.0.4 |
| Persona 4 Golden | `010062B01525C000` | 1.0.2 |
| Persona 5 Royal | `01005CA01580E000` | 1.0.2 |
| PICROSS S | `0100BA0003EEA000` | 1.6.2 |
| PICROSS S GENESIS & Master System edition | `010089701567A000` | 1.1.0 |
| PICROSS S2 | `0100C9600A88E000` | 1.5.3 |
| PICROSS S3 | `010079200D330000` | 1.5.3 |
| PICROSS S4 | `0100C250115DC000` | 1.4.2 |
| PICROSS S5 | `0100AC30133EC000` | 1.3.2 |
| PICROSS S6 | `010025901432A000` | 1.3.0 |
| PICROSS S7 | `01009B2016104000` | 1.2.0 |
| PICROSS S8 | `01002CE017D26000` | 1.0.0 (base) |
| PICROSS S9 | `010021A0197BA000` | 1.0.0 (base) |
| Pokémon Brilliant Diamond | `0100000011D90000` | 1.3.0 |
| Pokémon Legends: Arceus | `01001F5010DFA000` | 1.1.1 |
| Pokémon Legends: Z-A | `0100F43008C44000` | 2.0.2 |
| Pokémon Mystery Dungeon: Rescue Team DX | `01003D200BAA2000` | 1.0.0 (base) |
| Pokémon Scarlet | `0100A3D008C5C000` | 1.0.0, 4.0.0 |
| Pokémon Shield | `01008DB008C2C000` | 1.3.2 |
| Pokémon Shining Pearl | `010018E011D92000` | 1.3.0 |
| Pokémon Sword | `0100ABF008968000` | 1.3.2 |
| Pokémon Violet | `01008F6008C5E000` | 1.0.0, 4.0.0 |
| Pokémon: Let's Go, Eevee! | `0100187003A36000` | 1.0.2 |
| Pokémon: Let's Go, Pikachu! | `010003F003A34000` | 1.0.2 |
| Professor Layton and the New World of Steam | `01007E301AA90000` | 1.0.1 |
| Red Dead Redemption | `01007820196A6000` | v458752 |
| Resident Evil 4 | `010099A00BC1E000` | v131072 |
| Resident Evil 6 | `01002A000CD48000` | 2.0.0 |
| Rhythm Heaven Groove | `0100D9F01D474000` | 1.0.0 |
| Sea of Stars | `01008C0016544000` | 1.0.45861 / 2.0.59001 / 3.0.60151 |
| SHIN MEGAMI TENSEI V: Vengeance | `010069C01AB82000` | 1.0.3 |
| SONIC X SHADOW GENERATIONS | `01005EA01C0FC000` | 1.1.0 |
| SONIC X SHADOW GENERATIONS - Sonic Generations | `01005EA01C0FC001` | 1.1.0 (program 1) |
| SPY×ANYA: Operation Memories | `010089B01AB44000` | 1.0.1 |
| STAR OCEAN THE SECOND STORY R | `010065301A2E0000` | 1.1.0 (plays on an AYN Thor, Turnip) |
| STEINS;GATE RE:BOOT | `01008BC024FDE000` | 1.0.3 |
| Steven Universe: Save the Light | `010008C00B2F2000` | 1.0.2 |
| Steven Universe: Unleash the Light | `0100599012F08000` | 4.0.2 |
| Story of Seasons: A Wonderful Life | `010076801929A000` | 1.0.2 |
| Story of Seasons: Friends of Mineral Town | `0100ED400EEC2000` | 1.0.5 |
| STORY OF SEASONS: Grand Bazaar | `0100DAE01E4C8000` | v655360 |
| Stray | `010075101EF84000` | 1.0.0 (base) |
| Super Mario 3D World + Bowser's Fury | `010028600EBDA000` | 1.2.2 |
| Super Mario Bros. Wonder | `010015100B514000` | 1.2.0, 1.2.1 (and 1.0.0) |
| Super Mario Galaxy | `010099C022B96000` | 1.3.1 |
| Super Mario Galaxy 2 | `0100FD8022DAA000` | 1.4.0 |
| Super Mario Odyssey | `0100000000010000` | 1.3.0, 1.4.1 |
| Super Mario RPG | `0100BC0018138000` | 1.0.1 |
| Super Smash Bros. Ultimate | `01006A800016E000` | 13.0.5 |
| Tales of Eternia Remastered | `010006E0230AC000` | 2.1.0 (v131072) |
| Tetris Effect: Connected | `0100DE501433A000` | 2.0.2.2 |
| The Binding of Isaac: Afterbirth+ | `010021C000B6A000` | 1.7.9b |
| THE HOUSE OF THE DEAD 2: Remake | `01007A3024D10000` | 1.0.2 |
| THE HOUSE OF THE DEAD: Remake | `010088401495E000` | 1.1.0 |
| The Hundred Line -Last Defense Academy- | `010093C0215B4000` | 1.2.1 (plays: title, story and the first battle on a Retroid Pocket Nova, Turnip T30) |
| The Legend of Heroes: Trails beyond the Horizon | `01007B102141A000` | 1.0.6 (update over base 1.0.0; bring-up) |
| The Legend of Heroes: Trails through Daybreak II | `0100F6701FED4000` | 1.0.0 (base; bring-up) |
| The Legend of Zelda: Breath of the Wild | `01007EF00011E000` | 1.9.0 |
| The Legend of Zelda: Echoes of Wisdom | `01008CF01BAAC000` | 1.1.0 |
| The Legend of Zelda: Link's Awakening | `01006BB00C6F0000` | 1.1.0 |
| The Legend of Zelda: Skyward Sword HD | `01002DA013484000` | 1.0.1 |
| The Legend of Zelda: Tears of the Kingdom | `0100F2C0115B6000` | 1.4.3 |
| The Witcher 3: Wild Hunt — Complete Edition | `01003D100E9C6000` | 4.04b |
| Tiebreak: Official Game of the ATP and WTA | `010008301AA96000` | 1.5.0 |
| Tomodachi Life: Living the Dream | `010051F0207B2000` | 1.0.4 |
| Trails in the Sky 1st Chapter | `01002C9022770000` | 1.0.7, 1.0.8 |
| Trails in the Sky 2nd Chapter | `01007A2027548000` | 1.0.3 |
| TRIANGLE STRATEGY | `0100CC80140F8000` | 1.1.1 |
| TUNIC | `0100DA801624E000` | 1.0.3 |
| Unicorn Overlord | `010069401ADB8000` | 1.05 |
| Untitled Goose Game | `010082400BCC6000` |  |
| Viewfinder | `0100F9D023176000` | 1.0.0 (base) |
| WarioWare: Get It Together! | `0100563010E0C000` | 1.0.0 |
| We Love Katamari REROLL + Royal Reverie | `010089D018D18000` | 1.0.2 |
| Xenoblade Chronicles 2 | `0100E95004038000` | 2.1.0 |
| Xenoblade Chronicles 3 | `010074F013262000` | 2.2.1 |
| Xenoblade Chronicles X: Definitive Edition | `0100453019AA8000` | 1.0.2 (experimental) |
| Xenoblade Chronicles: Definitive Edition | `0100FF500E34A000` | 1.1.2 |
| Yoru, Tomosu | `0100C2901153C000` | v0 (base, Japanese release) |
| Yoshi's Crafted World | `01006000040C2000` | 1.0.1 |

The app tells you if your dump is another version.

## Help wanted: RE Engine games

Resident Evil 4 (and probably other Capcom games on the RE Engine) draws its whole picture since build 354, but it is still slow. If you know Vulkan, NVN or this engine, please take a look:

- **Speed:** about 15 to 22 fps on a Snapdragon 8 Elite, limited by the GPU. The materials, the depth prepass and a 256x128 occlusion pass cost the most.
- **Qualcomm driver 891.14:** the materials are black. Sparse buffers there do not accept the memory type the game's pools live in.

The Witcher 3 was on this list until 352. Its picture is right now, thanks to [Drik0](https://github.com/Drik0)'s pull requests.

Ideas, logs, captures and pull requests are welcome in the [issues](https://github.com/skoghostz/cherry-native/issues).

## Credits

Cherry Native exists thanks to these projects and the people behind them:

- **[Asterwake](https://github.com/Link-248/asterwake)** by its developers: the Switch 2 engine (1.3.4) in Standard and Mali, and the RAM saver, image memory,
  texture and pipeline-cache work ported into the Switch 1 engine of all three flavours (GPL-3.0).
- **MaliPeanutGPT** by its developers: the Switch 1 engine for Mali GPUs in the Mali flavour.
- **[Banana Native](https://git.eden-emu.dev/Wick3dPhant0m/BananaNative)** by moceure and its contributors: the Switch 2 side.
- **[Peanuts Native](https://github.com/igawa6/peanuts-native)** by igawa6 and its contributors: the Switch 1 side and much of the interface.
- **[nxnative](https://github.com/seedds/nxnative)** by seedds: the base both projects are built on, and everything it credits. Its Switch 2 profiles and The Witcher 3's shader-cache readers are in Cherry too.
- **[Swap2-Native](https://github.com/mamcjr/Swap2-Native)** by its contributors: Resident Evil 4's motion fix and faster RE Engine shaders, mesh programs, and Ocarina of Time work (MIT).
- **[pragmata-android-lab](https://github.com/KintsugiVK/pragmata-android-lab)** by KintsugiVK: PRAGMATA's shader queue and memory settings (GPL-3.0).
- **[Elden Native](https://github.com/0xm3trix/elden-native)** by 0xm3trix: ELDEN RING's settings and fixes, and the tessellation modes every Switch 2 game uses.
- **[DroidPlay Core](https://github.com/enjoyerofslop/droidplay-core)** by enjoyerofslop and its contributors: mesh shaders on GPUs with 16-lane subgroups.
- **[ZeroFG](https://github.com/ZeroFGLabs/ZeroFG)** by hy300leosquizz and its contributors: frame generation without Lossless Scaling.
- **[Evenwake](https://github.com/Royal-Leiru/evenwake)** by Royal-Leiru: the optional Ocarina of Time performance settings (GPL-3.0).
- **[banana-native-android-fixes](https://github.com/mrsnicoleahall/banana-native-android-fixes)** by mrsnicoleahall: Switch 2 shader translator fixes.
- **[nx-cheats-db](https://github.com/sthetix/nx-cheats-db)** by sthetix and HamletDuFromage's cheat database, and [GameBanana](https://gamebanana.com) and its mod authors: the in-app cheat and mod downloads.
- [Ryujinx](https://github.com/Ryujinx/Ryujinx)'s shader translator, [Eden](https://git.eden-emu.dev/eden-emu/eden),
  [lsfg-vk](https://github.com/PancakeTAS/lsfg-vk), [switch2mac](https://github.com/azmasm/switch2mac),
  [Eglantine](https://github.com/djihads80/eglantine), [kartnative](https://github.com/pahorema/kartnative),
  [nx2android](https://github.com/shirai91/nx2android) and [d2r-mobile](https://github.com/jhaizhou-ops/d2r-mobile).

### Cherry Native contributors and testers

[Drik0](https://github.com/Drik0), [NELL512](https://github.com/NELL512), [kmb808](https://github.com/kmb808), [navamejiapablito-cpu](https://github.com/navamejiapablito-cpu), [cherryuserhe](https://github.com/cherryuserhe), [Digitron123](https://github.com/Digitron123), [Brucelyu6](https://github.com/Brucelyu6), [HeroCaedus](https://github.com/HeroCaedus), [HARVEST-cmd](https://github.com/HARVEST-cmd), [higornaitt](https://github.com/higornaitt), [lorepappo99](https://github.com/lorepappo99), [kaihatsufu-bit](https://github.com/kaihatsufu-bit), [glencatt](https://github.com/glencatt), [tokyokks](https://github.com/tokyokks), [Avelinorg](https://github.com/Avelinorg), [MRBHS](https://github.com/MRBHS), [Mrppkk](https://github.com/Mrppkk), [godfish523-crypto](https://github.com/godfish523-crypto), [TGffxi](https://github.com/TGffxi), [halasik3](https://github.com/halasik3), [trypixar-cloud](https://github.com/trypixar-cloud), [3decker](https://github.com/3decker), [Thudham](https://github.com/Thudham), [Felipemon00](https://github.com/Felipemon00), [RianGouveia](https://github.com/RianGouveia), [pume123456-cmd](https://github.com/pume123456-cmd), [izzat12312](https://github.com/izzat12312), [Jacky7890](https://github.com/Jacky7890), [Swieteen](https://github.com/Swieteen), [betojozpk-dotcom](https://github.com/betojozpk-dotcom), [dazziboo-ctrl](https://github.com/dazziboo-ctrl), [xxxnas](https://github.com/xxxnas), [viva-dany-lgtm](https://github.com/viva-dany-lgtm), [DrMarte-67](https://github.com/DrMarte-67), [Varyag1915](https://github.com/Varyag1915), [Gediael1](https://github.com/Gediael1), [BLUNOXD](https://github.com/BLUNOXD), [MadDevilBR](https://github.com/MadDevilBR), [Dasvin96](https://github.com/Dasvin96), [1of1script-1](https://github.com/1of1script-1)

### Banana Native contributors

[Dokgo](https://git.eden-emu.dev/Dokgo), [rseeley1188](https://git.eden-emu.dev/rseeley1188), [1982tito](https://git.eden-emu.dev/1982tito), [aidankinzett](https://git.eden-emu.dev/aidankinzett), [Amost-](https://github.com/Amost-), [blasteryui](https://git.eden-emu.dev/blasteryui), [casual-goon](https://git.eden-emu.dev/casual-goon), [Cer0-D](https://github.com/Cer0-D), [cr1stian](https://git.eden-emu.dev/cr1stian), [dopper](https://git.eden-emu.dev/dopper), [drew2388](https://git.eden-emu.dev/drew2388), [endSly](https://git.eden-emu.dev/endSly), [FrenklinFish](https://git.eden-emu.dev/FrenklinFish), [huahuahuahuahuahuahuahua](https://github.com/huahuahuahuahuahuahuahua), [iH8Ecchi](https://git.eden-emu.dev/iH8Ecchi), [inazuma2k8](https://git.eden-emu.dev/inazuma2k8), [ishtiaq156](https://github.com/ishtiaq156), [ligne12](https://github.com/ligne12), [loganrennick](https://git.eden-emu.dev/loganrennick), [lsmsmx](https://github.com/lsmsmx), [miol7s.h](https://git.eden-emu.dev/miol7s.h), [mleo2003](https://github.com/mleo2003), [MOHAMM3DX](https://git.eden-emu.dev/MOHAMM3DX), [nebadasSwifty](https://git.eden-emu.dev/nebadasSwifty), [nevercholt](https://git.eden-emu.dev/nevercholt), [Omnicrash](https://git.eden-emu.dev/Omnicrash), [P1R4N351](https://git.eden-emu.dev/P1R4N351), [parsifal295](https://github.com/parsifal295), [pyrodonkey](https://git.eden-emu.dev/pyrodonkey), [racerx](https://git.eden-emu.dev/racerx), [Raphix91](https://github.com/Raphix91), [sabogalc](https://git.eden-emu.dev/sabogalc), [ts-miller](https://git.eden-emu.dev/ts-miller), [v0lumehi](https://github.com/v0lumehi), [vscunha](https://git.eden-emu.dev/vscunha), [Wick3dPhant0m](https://git.eden-emu.dev/Wick3dPhant0m), [wraphs](https://git.eden-emu.dev/wraphs)

### Peanuts Native contributors

[zerosparrows](https://github.com/zerosparrows), [aidencantcode](https://github.com/aidencantcode), [JohnnyM93](https://github.com/JohnnyM93), [mushishixian](https://github.com/mushishixian), [ZahakJ](https://github.com/ZahakJ), [igawa6](https://github.com/igawa6), [davdxpx](https://github.com/davdxpx), [intermission88](https://github.com/intermission88), [tapionallanaire](https://github.com/tapionallanaire), [g0giberry](https://github.com/g0giberry), [thehobbit85](https://github.com/thehobbit85), [shamonj03](https://github.com/shamonj03), [codetz7](https://github.com/codetz7), [rossmessing](https://github.com/rossmessing), [dnyan007](https://github.com/dnyan007), [aaron4567891-prog](https://github.com/aaron4567891-prog), [Alliance-Sky](https://github.com/Alliance-Sky), [zelkibuilds](https://github.com/zelkibuilds), [zeedif](https://github.com/zeedif), [ts-miller](https://github.com/ts-miller), [ridhanwara](https://github.com/ridhanwara), [bryan-era24](https://github.com/bryan-era24), [Filip722](https://github.com/Filip722), [Sed-El](https://github.com/Sed-El), [aldotms89](https://github.com/aldotms89), [beep124214eaw](https://github.com/beep124214eaw), [999sian](https://github.com/999sian), [andradereyes](https://github.com/andradereyes), [raptaml](https://github.com/raptaml), [vhoxha08](https://github.com/vhoxha08), [ydorb-design](https://github.com/ydorb-design), [ssv0225](https://github.com/ssv0225), [marojiro](https://github.com/marojiro), [fireworksordie](https://github.com/fireworksordie), [ddagent](https://github.com/ddagent), [buinghia98](https://github.com/buinghia98), [danielcamilo1](https://github.com/danielcamilo1), [bombastompa](https://github.com/bombastompa), [skyhong2002](https://github.com/skyhong2002), [trefeon](https://github.com/trefeon), [Tauburn42](https://github.com/Tauburn42), [ltkien0105](https://github.com/ltkien0105), [gerdguerrero](https://github.com/gerdguerrero), [arlomonroe](https://github.com/arlomonroe), [kenccc](https://github.com/kenccc), [elliott-groves](https://github.com/elliott-groves), [nomnomab](https://github.com/nomnomab), [2435520275](https://github.com/2435520275), [Shape6253](https://github.com/Shape6253), [nckstwrt](https://github.com/nckstwrt), [jhuerta27](https://github.com/jhuerta27), [frankzzz](https://github.com/frankzzz), [delusional-png](https://github.com/delusional-png), [darth0n3](https://github.com/darth0n3), [darkwuta](https://github.com/darkwuta), [SolberLight](https://github.com/SolberLight), [virizar](https://github.com/virizar), [Unknown15u](https://github.com/Unknown15u), [ArchOwlen](https://github.com/ArchOwlen), [joonhyuk](https://github.com/joonhyuk), [Filip722-glorium](https://github.com/Filip722-glorium), [Ezequiel-CE](https://github.com/Ezequiel-CE), [Eduard-Golub](https://github.com/Eduard-Golub), [EduardGolub](https://github.com/EduardGolub)

## License

The Android app is **GPL-3.0-or-later** as a whole, as are Banana Native and Peanuts Native it is built from
([android/NOTICE.md](https://github.com/skoghostz/cherry-native/blob/main/android/NOTICE.md)). nxnative's own files keep their MIT licence ([LICENSE](https://github.com/skoghostz/cherry-native/blob/main/LICENSE)); third-party
code keeps its own ([dm/third_party](https://github.com/skoghostz/cherry-native/blob/main/dm/third_party/README.md)).

Only use games you own.
