# Wolper Match Ledger

Match Ledger collects statistics automatically during a Paladins match and keeps
the last match visible until the next starts: a scoreboard with every player's
talent, cards and items, damage and healing by ability and by player pair,
kills, a replay with killcams and the play of the game, and a saved match
history. Every finished match is saved as one `.wls` file under
`%APPDATA%\Wolper\match-ledger\matches` and can be reopened from History. With
Record matches off, that file holds the stats without a replay.

The game's damage-taken score is an average per life; Match Ledger reconstructs
an approximate total as `score * (deaths + 1)` and keeps observed hit-event
damage separate. See the [product guide](package/WolperMatchLedger/README.md)
and [native data evidence](docs/NativeTelemetry.md) for field meanings and
collection limits. [`AGENTS.md`](AGENTS.md) describes the source layout.

Match Ledger is a product of [Wolper](https://github.com/thprinkleth/Wolper),
at `runtime/products/matchledger` there. Its settings are kept in
`%APPDATA%\Wolper\match-ledger.json`; `web` holds its browser viewer.

The cheat check is kept in a private repository and is not part of this one.
Without it Match Ledger runs as usual, but checks no one and sends no reports.

## License

Pull requests are welcome: [`LICENSE`](LICENSE) lets you fork, change, build and
test the code to contribute, without asking first. Any other use, including
releasing your own version, needs the author's permission.
