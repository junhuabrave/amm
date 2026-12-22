# Strategies: design and how to extend

## The split

| Layer | Decides | Where |
|---|---|---|
| Fair value | what each instrument is worth, from shared risk factors | `Engine`, `pricing.hpp` |
| **Strategy** | **where and how much to quote** | `strategy.hpp`, `strategies.hpp` |
| Limits | tick rounding, passive only, quoting obligation, position, risk, loss | `Engine::make_quote`, `reconcile` |
| Hedging | when netted factor risk leaves its band | `Engine::hedge` |
| Venue | simulator, paper, gateway | `Venue` |

A strategy never sends orders. It returns an `Intent` (two raw prices, two
sizes) and the engine applies every limit afterwards. NaN, crossed or huge
quotes from a faulty strategy are tested to be harmless to limits
(`strategy_cannot_break_engine_limits`); they can still lose edge.

A strategy is a chain: one base that sets prices, then overlays that adjust
them, applied in the order written. Each instrument has its own object, so
strategies may keep state in the hooks `on_book`, `on_trade` and `on_fill`.
`quote()` is const because it is also called to inspect quotes.

## Built in

`h` = half-spread, `D` = clip in currency terms, `q` = inventory from quoting
(hedges excluded). All bases add the maker fee; all but `fixed_spread` and
`touch` add measured adverse selection.

| Base | Rule |
|---|---|
| `glft` | Guéant-Lehalle-Fernandez-Tapia closed form; skew on covariance with the whole book. The default, unchanged from before strategies existed |
| `avellaneda_stoikov` | centre `fair - q*gamma*sigma^2*tau`, `h = ln(1+gamma*D/k)/(gamma*D) + gamma*sigma^2*tau*D/2`, with a rolling horizon `tau` |
| `fixed_spread` | `h = frac` x the market's half-spread; leans `lean*h` per clip held |
| `vol_spread` | `h = mult * sigma * sqrt(tau)`; same lean |
| `touch` | join or improve the best price by whole ticks, keeping `edge` ticks to fair value |

| Overlay | Effect |
|---|---|
| `imbalance` | shift towards the heavier side of the book |
| `trend` | shift with the recent move (negative weight: against it) |
| `flow` | shift with net aggressor volume |
| `size_skew` | shrink the size that would add inventory |
| `guard` | pull both quotes for a while after an outsized move |
| `widen` | scale the spread |

All of them share the engine's cross-asset fair value and hedging, so a
comparison isolates the quoting rule. They are stronger than textbook versions
quoting around the mid.

## Adding one

1. Derive from `Strategy` in `strategies.hpp` and write `quote()`.
2. Add an entry in `register_builtins()`: name, base or overlay, one line of
   help, parameters with default and range, and a factory.

Config files, `amm_sweep`, `amm_compare` and the app's controls read the
registry, so there is nothing else to edit. Code that embeds the engine can
instead call `strategies().add(...)` at start-up. Unknown names and
out-of-range values are refused when the config loads. The test
`strategy_every_builtin_quotes_and_respects_limits` picks up new entries by
itself and runs them at default, lowest and highest settings.

## Judging one

```sh
./build/amm_compare --seeds 24 "glft" "my_quotes" "my_quotes + guard"
./build/amm_sweep --config config/binance_perp.ini --replay data/session.csv \
  --set "engine.strategy=glft,vol_spread mult=2,touch + guard" --jitter 15
```

`amm_compare` prints the paired difference with its standard error. Its world
shares the engine's assumptions, which favours `glft`: use it to reject ideas,
and recorded sessions to choose between the survivors.

Results on recorded BTC and ETH perpetuals are in [DESIGN.md §11](DESIGN.md):
no built-in made a dependable profit. `imbalance` and `flow` are scaled by the
market's half-spread, so on a one-tick market their allowed weights hardly move
a quote.

## Changing strategy mid-session

A change is an event in the same stream as market data,
`<ts>,S,<symbol|*>,<spec>`, so `--record` keeps it and a replay reproduces the
session exactly. An invalid request is logged and changes nothing.

The app's kill switch works through the kill file, which is not part of the
stream: a replayed journal runs on past the point where it was pressed.

## Not covered

- One order per side per instrument: no multi-level ladders or grids. That
  needs `Engine::reconcile` and the pre-trade gate's open-order limits to
  handle several orders per side.
- RFQ instruments keep the engine's win-curve pricing.
- The app offers no route to real orders. The order gateway is still started
  from `scripts/live_gateway.sh`.
