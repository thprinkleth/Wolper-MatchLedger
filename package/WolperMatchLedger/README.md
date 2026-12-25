# Wolper Match Ledger

Advanced stats, a cheat check and a full Replay for every match you play.
Also contains our long lost **Killcam** and **Play of the Game** features.

Press **Left Alt** and choose **Match Ledger**. Recording starts on its own when a match begins.

## Pages

- **Overview** – Huge menu for comparing player stats with each other
- **Stats** – everything for every player, best in each row in bold.
- **Replay** – Rewatch the match in the main menu, next draft or directly in the game. Also allows you to replay the current match with a 1-minute delay. **Photo mode** (or **P** in fullscreen) hides the HUD, outlines and circles for clean screenshots; scroll to zoom.
- **Cheat check** – flags players as **Cheater** or **Suspicious**. Everything is calculated locally so take every finding with a grain of salt.
- **History** – every saved match by day, your win rate and the players you keep meeting. Click a match to open it, or a column title (K / D / A, Damage, Healing, ...) to put your best matches first.
- **Settings** – switches for everything below.

## In-game extras

Each can be turned off in **Settings**:

- **Killcam** – see your death through your killer's eyes.
- **Cards** – **Players you know** before the first round, the **Death recap**, a card **between rounds** and the **Match report**. Hold **Caps Lock** to open the card that fits the moment any time in a match, a look at how you stand against each opponent included, and press **R** for the next card. Both keys can be changed on the Keybinds page.
- **Play of the round / game** – the best play, shown between rounds and after the match. Watch the play of the game again from Replay.

## Good to know

- Replay, killcam and plays need the **Direct3D 11** renderer.
- Through a player's eyes you see what they saw: stealthed opponents stay hidden unless revealed to them. The free camera shows everyone.
- Through a player's eyes the ammo count is exact for every player, and weapon lights and gauges follow it as in the game (Viktor's light turns red when low).
- When the player you watch dies, the replay shows what the game showed them: a white flash, their killer from behind in grey, then a teammate until they respawn.
- Champions and the weapon in your hands are lit as in the game: on most maps the light that falls on champions reaches them in shaded streets too.
- Matches are saved in `%APPDATA%\Wolper\match-ledger\matches`, each as one `.wls` file with its stats and its replay (about 2 MB). Turn off **Record matches** in **Settings** to save only the stats, from the next match on. **Saved data** at the end of **Settings** shows what the recordings, the stats and the loaded game files take on disk, and deletes all of one of them. Without their recordings, matches keep their stats.
- Players who joined the match as a party have a bar in the same colour beside them on the scoreboard. Matches saved by earlier versions don't know their parties.
- Shotgun blasts (Barik, Buck, Furia, Omen) replay pellet for pellet in matches recorded with this version. In older matches the pellets spread the same way but don't land exactly where they did.
- You can report people once marked as **Cheater** or **Suspicious**. If you do, the match and stats are uploaded to Wolper for review. 
