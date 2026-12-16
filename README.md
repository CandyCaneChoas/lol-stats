# LoL Stats

*Made by CandyCaneChaos*

A desktop app that connects to your running League of Legends client and shows your
account statistics in a dashboard, scouts the players in your champ select and game, and
puts your live stats on top of the game. The window is native code: C++ with
[Dear ImGui](https://github.com/ocornut/imgui) on Direct3D 11, drawn every frame. A small Go
engine does the talking to the League client:

- **Live game scout**: during champ select (your team) and from the loading screen on
  (both teams), each player's solo rank, season wins, last 10 games, KDA and how often
  they've recently played their champion
- Live status (in game, champion select, in queue, online) and your profile: Riot ID,
  level, XP ring, honor level, champions owned, Blue Essence, RP
- Ranked: Solo/Duo and Flex tier, LP, wins/losses, win-rate meter, season peak
- Recent form: win rate, a win/loss strip of your last games, KDA / CS-per-minute /
  damage-per-minute / gold-per-minute trends, vision and wards, current streak,
  multikills, best killing spree
- Match history with champion level, summoner spells, keystone rune, queue, role, duration,
  KDA, CS, damage and gold per game. **Click a game** for the full breakdown: items,
  augments (ARAM: Mayhem and Arena, for you and every other player in the game),
  physical/magic/true damage split, kill participation and share of team damage,
  gold/CS/damage per minute, CS at 10, wards and control wards, objective damage, team
  objectives (towers, dragons, barons, heralds) and a 10-player scoreboard
- Most-played champions, roles, queues and highlights (best KDA, most kills, most damage,
  highest vision, longest game)
- Champion mastery. **Click a champion** for its mastery details (level, points and
  progress, marks, highest grade, milestone grades and requirements, last played), your
  recent games on it, and the champion's title, roles, damage type, difficulty, playstyle,
  bio and abilities
- **Season history**: the client only lists your last 20–50 games, so LoL Stats saves every
  game it sees (`%APPDATA%\LoLStats\history\`). The Season section builds from that: your
  Solo/Duo LP graph, champions this season (games, win rate, KDA, CS and damage per minute),
  wins and losses by month, and win rate by role
- **Report card** after every game: a grade from D to S+ comparing your KDA, CS, damage,
  gold, vision and deaths with your own average on that champion, plus personal bests.
  Any game's card is also in its details
- **Gold timeline** in the report card: your team's gold lead minute by minute, with your kills,
  deaths and assists and every tower, dragon and baron (read after the game, for games the client
  kept a record of; Arena has none)
- **Trophies**: 30 badges unlocked by your saved games, on a shelf with the date you got each one
  and how far along the rest are
- **Weekly challenges**: three goals every Monday, set from your own recent games
- **Augment book**: every ARAM: Mayhem augment, lit up once you've taken it, with your games and win
  rate. Riot's list doesn't say which are in the current patch, so a few may be retired
- **Champion wall**: every champion with your mastery level and record on each
- **Your banner**: pick any skin you own as the background of your profile
- **When you win**: your win rate by time of day, weekday, game of the session and the game
  before. It only calls out a pattern when it's unlikely to be luck
- **Season wrapped**: your saved games as a full-screen story, with a picture to share at the end
- **Friends**: who's online, in a lobby, in queue or in game (and on which champion).
  Click a friend to see their stats
- **Match found alert**: a Windows notification when a match pops while you're in another
  window. It only tells you; accepting stays up to you
- **Share card**: one click saves a picture of your rank, season numbers and top champions
  to `Pictures\LoL Stats` and copies it, ready to paste into Discord
- **Today's session**: games, wins and losses since 5 AM, time played and LP gained or lost
  today, with an optional nudge to take a break after 3 losses in a row
- **Goals**: pick a rank to reach, CS per minute, KDA or win rate and watch the progress bars;
  each report card says how that game did against them
- **Augments** (ARAM: Mayhem, Arena): your most-picked augments with your win rate on each,
  the augment pairs that win the most for you, and your best augment on each champion. Next
  to your numbers: how often **players you've met** pick each augment and how often they win
  with it, plus the top Mayhem win rates among them. The engine builds this in the background
  from the recent games of everyone you've played with or against (thousands of games, read
  one player at a time from the League client, so the first pass takes about an hour; it pauses
  during champ select and games). In Arena, a top-4 finish counts as a win
- **Augment pages**: click any augment for your record with it, the champions that win most with
  it and the augments it pairs best with among players you've met. Champion pages list the best
  augments on that champion
- **Champ select helper**: while you hover or lock a champion, the scout panel shows your record
  on it and its three best augments among players you've met
- **Weekly recap**: in **Share**, a picture of your last 7 days (wins and losses, LP change, time
  played, champion of the week, most improved stat against the week before)
- **Export**: **Share > Export all games (CSV)** saves every saved game to `Documents\LoL Stats`
  as a spreadsheet (date, mode, champion, result, KDA, CS, damage, gold, vision, role, augments)
- **Duo partners**: the players who were on your team most often this season and how you do
  together (friends are marked). Click one to see their stats
- **You vs them**: when you look up another player, a side-by-side comparison with your own
  numbers
- **Augment review**: each report card in ARAM: Mayhem or Arena lists the augments you took with
  their win rate among players you've met, and up to three that win more often on that champion
- **Played with before**: in champ select and loading, a tag on each player you've shared games
  with ("with you 3x, won 2", "vs you 2x, you won 1"), from the games the scan has read
- **Leaderboard**: you and your friends ranked by Solo/Duo. Click a friend to see their stats
- **Champion pool**: your strongest and toughest champions (3+ games) against your overall win rate
- **Backup and restore**: **Settings > Back up now** saves your game history and players-you've-met
  data to a zip in `Documents\LoL Stats`. Restoring adds a backup's games to what you have and
  never removes any
- **Weekly recap on Discord** (off by default): paste a webhook from your own Discord server in
  Settings and a picture of your week is posted there every Monday
- A notification when the players-you've-met scan has read everyone
- **Instant start**: the window opens on your last saved dashboard right away and updates it as
  soon as the League client answers
- **Match history filters**: mode, wins or losses and champion, with the win rate of what's shown;
  your own history lists every saved game, 20 at a time
- **Champion pages** open on a full splash art with a mastery ring and your numbers on that
  champion as big tiles
- **Overlay**: a stat glows gold when it beats your usual in that mode, and **Size: Auto** grows
  the overlay with your screen like League's HUD
- **Settings** in tabs (Look, Overlay, Alerts, Discord, Your data)
- **Rank emblems**: the real ranked crests from the League client, with a glow in the tier colour
- **Match history rows** show your items and augments
- **Last session**: with no games yet today, the session panel shows the last day you played
- **Ranked LP panel** shows your emblem, LP to the next division and recent ranked games before
  the graph starts
- **Celebrations**: confetti for a Solo/Duo rank-up or a new kills record, a gold flash for a
  pentakill; shimmering placeholders while the client loads

The dashboard is animated (count-ups, staggered reveals, draw-in charts) and respects the
Windows "Animation effects" setting. It refreshes itself every minute without re-animating.

No login, password or API key is needed. The program talks to the League client that is
already running and logged in on your PC, over the same local connection the client uses
itself. Nothing is sent anywhere else, with two exceptions: the update check, which only asks
GitHub whether a newer version exists, and the weekly Discord recap, which is off unless you
turn it on and paste your own webhook.

## How to use

1. Run **`LoLStats-Setup-<version>.exe`**. It installs for your Windows account only (no
   admin prompt), adds LoL Stats to the Start menu, and can add a desktop shortcut and
   start LoL Stats with Windows. Uninstall from Windows Settings › Apps like any program.
   (Without installing, keep `LoLStats.exe` and `lolstats-engine.exe` in the same folder.)
2. Open League of Legends and log in (you can sit at the home screen).
3. Open LoL Stats. Closing the window keeps it running in the **system tray** (the icon
   by the clock): left-click the icon to bring the dashboard back, right-click it for the
   overlay switch and **Quit**. Opening LoL Stats again while it runs just brings the
   window forward. The window remembers its size and position.

Nothing else needs installing: the window and the overlay draw themselves with Direct3D, which
every Windows 10 and 11 PC has.

The dashboard refreshes itself every minute; the **Refresh** button updates it right away.
The **Live game** section appears by itself at the top during champ select and games.
For other players the client only reports ranked wins, not losses, so their ranked win
rate can't be shown; their last 10 games are exact.

The **Settings** button opens settings: the overlay
(turn on automatically when a game starts, position, size, Mayhem augments), whether
closing the window keeps LoL Stats in the tray, and notifications (match found alert,
report card after each game, with a button to test the notification). Settings are saved in
`%APPDATA%\LoLStats\settings.json` and kept when you update or uninstall.

**The look: a deep galaxy.** The background is a spiral galaxy rendered pixel by pixel at your
screen's full resolution: a glowing core, two arms of star clouds with dark dust lanes, pink
star-forming regions and blue young clusters, thousands of stars with real colours, soft nebula and
a few far-off galaxies. It's drawn once (a few seconds, in the background) and saved in
`%APPDATA%\LoLStats`, so later starts are instant. While the window is open the picture drifts very
slowly, the brighter stars twinkle and a shooting star crosses now and then; when Windows'
"Animation effects" setting is off it stands still.

The **Overlay** button turns on a slim in-game HUD strip just under League's top-right score
panel, with the numbers League's own HUD doesn't show: **CS/min, kill participation, KDA
ratio and vision score**. In **ARAM: Mayhem** a second plate lists the three augments most
often taken on your champion, counted from the recent Mayhem games of every player you've met
(or across all champions if your champion appeared fewer than 3 times). It shows pick rates
only, never win rates. It updates every 2 seconds, is invisible between games, and clicks
pass straight through it to the game. By default it turns itself on when a game starts and
off when it ends; click **Overlay: On/Off** (or the tray menu) to switch it by hand. Set League
to **Borderless** or **Windowed** in the game's video settings; a fullscreen game draws over
every other window.

When a new version is published, an **Update to x.y.z** button appears in the header and
opens the download page. It checks the Releases page of
[github.com/CandyCaneChoas/lol-stats](https://github.com/CandyCaneChoas/lol-stats) (set in
`updateRepo` in `update.go`) at most every 6 hours.

**Publishing a new version:** bump `appVersion` in `update.go`, run `build.ps1`, then on the
repository's Releases page choose *Draft a new release*, tag it `v` plus the version (for
example `v1.2.0`), and attach `dist\LoLStats-Setup-<version>.exe`.

The .exe is not code-signed, so antivirus "machine learning" checks can be jumpy about it.
Windows Defender flagged one test build of the overlay (`Trojan:Win32/Bearfoos.B!ml`, a
false positive); the shipped version is built to avoid that and scans clean.

To see another player, type their Riot ID (`Name#TAG`) in the search box and press Enter.
You get their profile, ranked and match history (the same things their in-client profile
shows; not their mastery, wallet or honor). Clear the box and press Enter to go back to
yourself. Friends can use the same installer on their own PC with their own client. Names and status messages in any script show properly
(Korean, Japanese, Chinese, emoji and more), using the fonts that come with Windows.

### Windows SmartScreen

The .exe is not code-signed, so Windows may show "Windows protected your PC" the first
time. Click **More info → Run anyway**.

### "League of Legends client not found"

The dashboard waits and keeps retrying until it can find the client. If it never
connects:

- Make sure the League **client** (not just the Riot launcher) is open and logged in.
- If League is installed in an unusual folder, point the program at it:
  create a shortcut to `LoLStats.exe` or run it from a command prompt with
  `set LOL_DIR=D:\Path\To\Riot Games\League of Legends` first.
- Advanced: you can set `LCU_PORT` and `LCU_TOKEN` directly (values from the
  `lockfile` in the League install folder).

## Building from source

Requires [Go](https://go.dev/dl/) 1.21 or newer, MinGW-w64 g++
(`winget install BrechtSanders.WinLibs.POSIX.UCRT`) and, for the installer,
[Inno Setup 6](https://jrsoftware.org/isinfo.php). From this folder, one command runs the
tests and builds `build\LoLStats.exe`, `build\lolstats-engine.exe` and
`dist\LoLStats-Setup-<version>.exe`:

```bash
powershell -ExecutionPolicy Bypass -File build.ps1
```

The version number lives in `appVersion` in `update.go`; bump it before each release.

What's where:

- `ui/` is the window in C++: `main.cpp` (window, tray, starting the engine), `dashboard.cpp`
  (everything you see), `core.cpp` (HTTP to the engine, background jobs, image loading).
  `ui/third_party/` holds Dear ImGui, nlohmann/json and stb_image, unchanged.
- `ui/overlay.cpp` is the in-game overlay (`LoLStats.exe --overlay <port>`, started by the
  engine): drawn offscreen with Direct3D and shown through a see-through, click-through window.
- The Go files are the engine (`lolstats-engine.exe --engine`): it finds the League client and
  serves its data to the window and overlay on a private `127.0.0.1` port. It uses only Go's
  standard library.

## Is this safe with Vanguard?

Yes, by design. The program:

- never opens the game process (`League of Legends.exe`) and never reads or writes any
  process memory;
- never injects code, loads drivers, hooks input, draws inside the game, or automates
  anything (every request it reads data with is a read-only GET; it cannot accept queues,
  change settings, or act on your behalf);
- only talks to the League client's own local API on `127.0.0.1`, authenticated with the
  client's own token — the same mechanism mainstream companion apps use — and, for the
  overlay, to Riot's official Live Client Data API that the game itself serves on
  `127.0.0.1:2999` during a match;
- the overlay is an ordinary separate window kept on top of the game (see-through and
  click-through, but never inside the game's own process), showing only your own live stats
  (nothing about enemies, no timers or advice);
- only reads your own account (including your friends list, as the client shows it), plus other players' public profile (ranked and match
  history) when you search for them or they're in your champ select or game — the same data
  the client's profile page shows (and that tools like Porofessor show); nothing hidden
  in-game: champ select shows only your own team, because the client hides the enemy team.
- the Mayhem augment plate shows which augments players you've met took (pick rates only; win
  rates stay on the dashboard, outside the game). Riot
  forbids in-game "decision aids"; whether augment pick rates count isn't spelled out, so
  turn the plate off in Settings if you'd rather not take the chance.

Riot's Vanguard enforcement that began on October 6, 2026 specifically targets third-party
apps that access **game memory**; Riot states that change "does not result in bans by
itself". Riot's third-party application policy lists "tracking your stats" as a legitimate
use and objects to scripting/botting, exposing hidden information, and in-game decision
aids — none of which this program does.

Caveats worth knowing:

- Riot describes the League Client API as "not officially supported", so a client patch can
  break the dashboard (not your account). If a section goes blank, build without
  `-H windowsgui` to get a console that logs which endpoint was skipped.
- If you distribute this to other players, Riot's developer policy says products that
  "serve players" must be registered on the Developer Portal.
- Riot's January 2019 policy update said League Client API apps were not permitted for
  players in Korea.

Sources: Riot's [Game Memory Access Removed for Third Party Apps](https://support.riotgames.com/en-us/riot/performance/game-memory-access-removed-for-third-party-apps)
(Sep 2026), [Riot Vanguard FAQ](https://support.riotgames.com/en-us/league-of-legends/performance/riot-vanguard-faq-league-of-legends),
[Third Party Applications](https://support-leagueoflegends.riotgames.com/hc/en-us/articles/225266848-Third-Party-Applications),
[League Client API developer docs](https://developer.riotgames.com/docs/lol#league-client-api),
and the [2019 LCU policy update](https://www.riotgames.com/en/DevRel/changes-to-the-lcu-api-policy).

## How it works

The League client exposes a local HTTPS API (the "LCU" API) on a random port, protected
by a token. `lolstats-engine.exe` finds the port and token from the running `LeagueClientUx.exe`
process (or the `lockfile` in the install folder), queries the client for your summoner,
ranked, mastery and match-history data, and hands it to the window over a local port on
`127.0.0.1` (never reachable from other computers). Champion and profile icons are proxied from
the client too; the window decodes and draws them with Direct3D.

This is an unofficial tool and is not endorsed by Riot Games.
