# OmniTrader

Generic, multi-exchange market-listener / trader framework in C++23, generalized
from `kis_cpp`. The exchange-agnostic core lives under the `Omni::` namespace;
exchange adapters live under `Omni::<Exchange>::` (`Omni::Binance::`, `Omni::KIS::`,
`Omni::Bithumb::`)
and are extendible to new exchanges.

Four executables:

- **listener** — connects to an exchange's market data (and, where applicable,
  user-data) feeds, normalizes everything into a common message model, CSV-logs
  market data, and broadcasts normalized JSON to traders over an internal TCP
  server.
- **pricer** — subscribes to the listener like a trader does, computes a live
  **fair price** per product, and serves it on its own TCP server. This is where the
  fair-price definition lives, so one process serves every trader on the feed and a
  new definition is deployed by restarting it alone.
- **trader** — connects to the listener's TCP server, consumes normalized
  market/execution/position data, runs a strategy, and places/amends/cancels via
  an exchange order gateway. It takes top-of-book from the listener and fair price
  from the pricer, on a second, independent link.
- **cross_trader** — trades one coin across two venues: post-only quotes on one, every
  fill hedged at once on the other. Connects to a listener per venue. See
  [Run (Binance perp maker, Bithumb taker)](#run-binance-perp-maker-bithumb-taker).

## Architecture

```
                 ┌──────────── listener ────────────┐
exchange feeds → │ IExchangeListener adapter         │ → normalized events
                 │   (Binance: market WS + user WS   │      │
                 │    + REST snapshot resync;        │      ▼
                 │    KIS: single market WS)         │   TcpServer ──┬──────┐
                 └───────────────────────────────────┘               │ TCP  │ TCP
                 ┌──────────── pricer ──────────────┐                 │      │
                 │ Pricer ← MarketFeedClient ─────────┼────────────────┼──────┘
                 │   FairPriceCalculator (MID/VWAP/   │                │
                 │     FACTOR → BaseFactor.compute)   │                │
                 │   → TcpServer ───────────────────────┐              │
                 └───────────────────────────────────┘  │ TCP (fair px)│
                 ┌──────────── trader ──────────────┐    │              │
                 │ OrderHandler ← MarketFeedClient ───┼────┼──────────────┘
                 │              ← FairPriceClient ────┼────┘
                 │   Strategy.make_decision           │
                 │   → IOrderGateway                  │ → exchange orders
                 │   (Binance: WS-API + REST fallback;
                 │    KIS, Bithumb: REST)            │
                 └───────────────────────────────────┘
```

The **pricer → strategy → order_handler** flow of `orderbook-backtest` is split
across two processes here. [src/pricer/](src/pricer/) is the pricer half:
`FairPriceCalculator` turns the accumulated `MarketState` into a fair price and
publishes it. In the trader, [strategy/](src/trader/strategy/)
(`BaseStrategy`/`GeuantStrategy` with `make_decision`) decides orders in tick/lot
units from the `PriceInfo` it is handed, and
[order_handler/](src/trader/order_handler/) assembles that `PriceInfo` — top-of-book
and mid from its own L1, fair price from the pricer feed — then maps decisions to the
`IOrderGateway` and tracks per-product position/outstanding state. CLI parsing uses
the `argparse` library.

### Fair price and factors

Fair price is computed **once, in the pricer**, and travels to traders as a plain
number. A trader never derives it: it keeps its own top-of-book (straight from the
listener, in ticks/lots) and asks the pricer for the rest.

`--fair_price_mode` on the pricer mirrors the backtest's `PricerConfig::Mode`:

| mode | `fair_price` |
|---|---|
| `MID` (default) | mid |
| `VWAP` | size-weighted top-of-book |
| `FACTOR` | `factor * mid` |

The default needs no configuration at all, so `build/pricer` with nothing but its
ports is a working mid publisher. Adding a fair-price mode is an enum value plus a
case in [fair_price.cpp](src/pricer/fair_price/fair_price.cpp); anything that needs
its own params or per-product state should be written as a factor instead.

The factor module mirrors the trader's strategy module one-for-one:

| strategy | factor |
|---|---|
| `MarketConfig` (common config) | `FactorConfig` (`--factor_ema_alpha`, `--factor_cap_bp`) |
| `BaseStrategy` + protected tick/lot helpers | `BaseFactor` + protected `clamp_factor` / `apply_ema` |
| `GeuantParams` / `GeuantStrategy` | `MicropriceParams` / `MicropriceFactor` |
| `init_strategy` on `--strategy_name` | `init_factor` on `--factor_name` |

So smoothing and clamping are handled once in `BaseFactor`
([base_factor.hpp](src/pricer/factor/base_factor.hpp)) and an implementation only
produces a raw multiplier on mid from a `MarketState` (top-of-book plus latest trade
print, in raw exchange units — a factor is dimensionless, so the pricer needs no
tick/lot info). One instance is held per product, so a factor may keep per-product
state. The shipped `Microprice` factor is the size-weighted top-of-book as a ratio to
mid, with `--imbalance_exponent` on the size weights.

In the backtest `FACTOR` reads `(ts, factor)` rows from a per-date gzip CSV of
pre-computed factors; here the same pairs are computed live, and `fair = factor * mid`
is applied identically.

### When the pricer is unavailable

The trader falls back to its own mid whenever a fair price is missing or stale, so a
pricer that is down, restarting, or never started at all degrades pricing rather than
stopping the trader. Three things make that reliable, none of which has a backtest
counterpart (a file of factors cannot go stale or disappear mid-run):

- The fair price ages out after `--fair_price_max_age_ms` (default 1000). The decision
  log prints the factor actually applied, `nan` once the fallback is in effect.
- The pricer **stops publishing** while its own listener link is down. Otherwise it
  would stamp frozen prices with a fresh timestamp, which is exactly what would defeat
  the check above.
- Both links reconnect on a 5s retry, so any process can be restarted independently
  and the others pick it back up. Each link drives its own retry from its own io
  thread, so one peer being away neither delays the other nor stalls the decision
  loop. The trader likewise holds off decisions while its listener link is down,
  rather than quoting off a book that is no longer updating.

Key generic seams: `Omni::Listener::IExchangeListener`
([exchange_listener.hpp](src/market_listener/exchange/exchange_listener.hpp)) and
`Omni::OrderGateway::IOrderGateway`
([order_gateway.hpp](src/trader/order_gateway/order_gateway.hpp)). The normalized
wire model is in [market_msg_types.hpp](src/common/market_msg_types.hpp).

### Internal feed clients

Both internal links are the same protocol, so everything they share — dialling, the
reconnect timer, line framing, the write queue and the subscribe handshake — lives in
`Connection::TcpClientBase`
([tcp_client_base.hpp](src/connection_handlers/tcp/tcp_client_base.hpp)). A subclass
supplies only which feeds its own link carries and what to put on its consumer's
queue: `MarketFeedClient` for the listener's market/user feed, `FairPriceClient` for
the pricer's. The base knows nothing about either consumer, so adding a third feed
does not touch it.

Each client owns its socket, io_context and thread. That keeps the links independent
(a burst on one cannot delay reads on another, and reconnection never runs on the
decision loop), and it makes the two links produce *different task types* rather than
one type carrying a source tag — so a consumer holding both dispatches them by
`std::visit` with no branching. The tasks are defined in
[feed_msg_types.hpp](src/common/feed_msg_types.hpp).

## Build

```bash
bash build.sh    # conan install + cmake + build  → build/{listener,pricer,trader,cross_trader}
```

Requires conan and cmake. Dependencies (boost, fmt, quill, nlohmann_json, glaze,
libcurl, websocketpp, concurrentqueue, openssl) are resolved by conan.

### Amazon Linux 2023 (EC2) setup

A fresh instance has none of this. The toolchain, gcc-14 (the distro default is too
old for the C++23 this builds with), and the symlinks that give conan the compiler
names it expects:

```bash
sudo dnf update
sudo dnf install git cmake gcc-c++ make
sudo dnf install gcc14 gcc14-c++
sudo ln -s /usr/bin/gcc14-gcc /usr/local/bin/gcc-14
sudo ln -s /usr/bin/gcc14-g++ /usr/local/bin/g++-14
export CC=/usr/local/bin/gcc-14
export CXX=/usr/local/bin/g++-14
```

The two `export`s last only for the current shell — append them to `~/.bashrc` as
well, or the next login builds with the wrong compiler.

Python and conan:

```bash
sudo dnf install python3 python3-pip
sudo dnf install -y python3.11 python3.11-pip
echo 'alias python=python3.11' >> ~/.bashrc
source ~/.bashrc
pip install conan
conan profile detect
```

Check that the generated `~/.conan2/profiles/default` names `compiler.version=14`
and `compiler.cppstd=gnu23`. That combination matches no prebuilt binary in
ConanCenter, so every dependency is compiled from source on this box — which is what
makes the two items below matter.

OpenSSL's build is driven by perl scripts, and Amazon Linux ships perl split into
per-module packages, so a minimal instance is missing several of them. `./Configure`
needs `FindBin`, and the FIPS provider's `mk-fipsmodule-cnf.pl` needs `Digest::SHA`;
they fail one at a time, each costing another build attempt:

```bash
sudo dnf install -y perl-FindBin perl-IPC-Cmd perl-Data-Dumper perl-File-Compare perl-File-Copy
sudo dnf install -y perl-core
```

`perl-core` pulls the full distribution and supersedes the explicit list — installing
it alone is enough, and it also covers whatever the *next* dependency's build scripts
reach for.

Useful on a headless box, since a dependency build is long enough to want to detach
from and watch:

```bash
sudo dnf install htop
sudo dnf install tmux
```

**Memory.** Building the dependencies needs more RAM than running the binaries does.
Boost's `read_graphviz_new.cpp` alone wants well over a gigabyte in a Debug/C++23
build, and conan hands b2 one job per core, so on a 2 GB instance the compiler is
killed by the OOM killer — which surfaces as `g++-14: fatal error: Killed signal
terminated program cc1plus`, not as an out-of-memory message. Confirm with
`dmesg | grep -i "killed process"`. Any of these fixes it: build the dependencies in
Release even when building this project in Debug
(`-s "boost/*:build_type=Release"`), serialise the build
(`-c tools.build:jobs=1`), or add swap. The last is the most reliable:

```bash
sudo fallocate -l 8G /swapfile && sudo chmod 600 /swapfile
sudo mkswap /swapfile && sudo swapon /swapfile
```

All of this is a one-time cost per machine. Once one build has succeeded, preserve
`~/.conan2` — bake it into an AMI, or push the packages to a conan remote — and the
instance only ever compiles OmniTrader itself afterwards.

## Configuration

Credentials and launch configuration are kept in separate trees: `account/` holds
secrets and is gitignored, `config/` holds launch configs and is committed.

- `domain/<exchange>.json` — flat `{name: url}` map of endpoints (committed).
- `account/<exchange>/auth_keys.json` — `{"key","secret"}` API credentials
  (gitignored; see the `*.example.json` templates).
- KIS additionally uses `account/kis/account_info.json` and runtime-written
  `account/kis/rest_access.json` / `websocket_access.json`.
- `config/<exchange>/*.json` — launch configs, the file-based alternative to the CLI
  (committed).

### Launch configs

Every process can be started either from flags or from JSON files; the two forms are
equivalent and cannot be mixed on one command line. Each config struct that has
`set_parser()`/`init()` also has a `parse_json()` reading the same fields.

```
config/<exchange>/
  listener0.json   { "listener_config": { ... } }
  pricer0.json     { "pricer_config":   { ... } }
  factor0.json     { "factor_config":   { ... }, "factor_params": { ... } }
  trader0.json     { "trader_config":   { ... } }
  market0.json     { "market_config":   { ... } }
  strategy0.json   { "strategy_params": { ... } }
```

```bash
build/listener config/binance/listener0.json
build/pricer   config/binance/pricer0.json config/binance/factor0.json
build/trader   config/binance/trader0.json config/binance/market0.json \
               config/binance/strategy0.json
```

The trailing `0` is the default file name; further variants (`trader1.json`, …) are
added alongside and named explicitly. The files are split by what changes together:
wiring (listener/pricer/trader), the venue's price/quantity units (market, shared by
every trader on that exchange) and the strategy's parameters (swapped per run).

The pricer's factor file is only required in `FACTOR` mode — `MID` and `VWAP` need no
factor configuration, exactly as on the CLI. The market file may omit `exchange` and
inherit it from the trader config; if it states one, the two must agree.

Field names match the CLI flags without the `--` prefix, with two exceptions in
`factor_config`, where the flag prefix is dropped: `--factor_ema_alpha` is
`ema_alpha` and `--factor_cap_bp` is `cap_bp`. Any field may be omitted to take its
default, but an *unrecognized* field is an error rather than being ignored — a
misspelled `order_lts` would otherwise leave the trader silently running at zero size.

### Product arguments

`--products`, `--trade_products`, and `--subscribe_products` take space-separated
tokens of the form `SYMBOL[:category]`, where `category` is one of `futures`
(default if omitted), `asset`, or `spot`. The category determines how the listener
sources data per symbol:

- `futures` — market streams + order book + `product_info`, with positions seeded
  from `positionRisk` on (re)connect.
- `asset` — no book/stream; the wallet balance is fetched (`/fapi/v2/balance`) and
  broadcast as a `position` feed keyed by the asset symbol (e.g. `USDT`).
- `spot` — implemented for Bithumb (see [Run (Bithumb spot)](#run-bithumb-spot)). On
  Binance it is plumbed but not implemented; it logs a warning and is skipped.

Positions and balances now share one subscription-based `position` feed (an asset
balance is just a position keyed by the asset symbol).

## Run (Binance USDⓈ-M, testnet)

```bash
# terminal 1  (BTCUSDT futures market/position + USDT wallet balance)
build/listener --exchange binance --domain_type test \
    --products BTCUSDT:futures USDT:asset --broadcast_port 8888
# terminal 2  (--min_tick_size/--default_lot_size are required: they are the units
#              every internal price and quantity is a count of)
build/trader --exchange binance --domain_type test \
    --trade_products BTCUSDT:futures --subscribe_products BTCUSDT:futures USDT:asset \
    --min_tick_size 0.1 --default_lot_size 0.001 \
    --broadcast_port 8888
```

`--subscribe_products` defaults to `--trade_products` when omitted.

### Stopping the trader

The trader traps `SIGINT` and `SIGTERM`. It does not just exit: whatever it had
resting at the exchange would stay resting, and whatever it was holding would stay
held, with nothing watching either. So on a stop -- Ctrl-C, a supervisor's `SIGTERM`,
or the configured market close -- it runs a bounded shutdown:

1. **Cancel everything.** Unconditional. Repeated rather than fired once, because an
   order placed moments before the stop has no exchange order id yet and cannot be
   cancelled until its place ack arrives.
2. **Get flat, passively.** The strategy's liquidation branch quotes the whole
   position one tick inside the touch, which gets out at the top of the book without
   paying the spread.
3. **Cross if it has to.** If the passive quote has not filled by
   `shutdown_flatten_timeout_ms`, the resting quote is pulled and the remainder goes
   out as a `reduceOnly` market order.
4. **Report.** Anything it could not finish is logged as
   `[Shutdown] EXITING WITH A POSITION`, with the residual.

Nothing the process placed is left working, on any path -- including the one where
flattening is turned off or gives up.

Ctrl-C prints what it is doing **to the console**, and so does the finish. The trader
otherwise logs only to a file, so a silent Ctrl-C reads as a hang -- and the reflex
that follows is another Ctrl-C, landing in the middle of the cancel sequence.

For the same reason a **repeat signal inside the first 5 seconds is ignored** (it is
almost always the same keystroke twice). After that, a repeat restores the default
disposition and re-raises, so a shutdown that really is hanging can always be cut
short. That leaves orders working at the exchange, which is the operator's call to
make once they have actually waited -- the console says as much before it exits.

| Setting | Default | What it does |
| --- | --- | --- |
| `flatten_on_shutdown` | `true` | Off = cancel only, leave the position on. |
| `shutdown_cancel_timeout_ms` | `5000` | How long to chase cancel acks. Cancels go out one at a time (see below), so this scales with how many orders are resting. |
| `shutdown_flatten_timeout_ms` | `5000` | How long to work the position passively before crossing. |
| `shutdown_market_flatten` | `true` | Off = never cross; exit with the residual and say so. |
| `shutdown_reduce_only` | `true` | Tags the flattening orders `reduceOnly`. **Turn off for a Binance futures account in Hedge Mode**, which rejects the flag. |

On the CLI the three defaults-on switches are `--no_flatten_on_shutdown`,
`--no_shutdown_market_flatten` and `--no_shutdown_reduce_only`, since a flag can only
turn something on; in JSON they are stated positively.

Orders leave a gateway **in the order the trader issued them**: the WS-API gateway
writes to one socket, and the REST gateways run one worker thread rather than a thread
per request. That is what makes cancel-then-place safe -- a place that overtook its
cancel would rest at both prices at once. The cost is that a burst of REST requests
costs one round trip each rather than overlapping, which is why the cancel timeout
above is sized the way it is.

**Stop the trader before the listener.** Position and fills both reach the trader over
the listener link, so with the listener already gone the trader cannot work the
position out passively and cannot confirm that a market order filled. It says so
rather than guessing -- the report is tagged *"listener link is down -- this is the
last state we were told, not confirmed"* -- but it is a worse shutdown. The listener
and pricer do not trap signals; they are stateless at the venue and safe to Ctrl-C.

### Two grids, on purpose

The trader runs on two different notions of tick and lot, and keeping them apart is
what lets one process trade several products safely.

| | source | scope | used for |
|---|---|---|---|
| `--min_tick_size` / `--default_lot_size` | trader CLI, required | process-global, fixed for the run | normalizing every price to an `int64` tick count and every quantity to an `int32` lot count |
| `product_info` (`tick_size`, `lot_size`) | listener, per product, refreshed | one product, may change mid-session | snapping an order's price and quantity on the way to the exchange |

Everything the trader holds — L1, positions, outstanding orders, the strategy's own
limits and arithmetic — is denominated in the **global** units. They are read once
from the CLI and never rewritten, because a venue can change a product's filter
under a live session and rebasing the unit would silently reinterpret every number
already recorded in it: a position of 50 lots means something different the instant
the lot changes underneath it. The trader refuses to start if either is missing or
non-positive; there is no sane default for a unit.

**`--min_tick_size` must be at least as fine as the finest product you trade.** It is
the resolution of every internal price, so a product whose real tick is finer cannot
be represented: prices quantize coarser than the venue's own grid, and tick-based
ladder levels merge into a single order before anything downstream can separate them.
The trader logs a warning naming the product and the value to drop to when it sees
this, but it cannot fix it — only a lower `--min_tick_size` can.

The **per-product** grid is applied at order submission, in `snap_to_product_grid`,
which rounds price and quantity to the *nearest* grid point — the goal is the order
the strategy actually asked for, and directional rounding would bias every order
away from the decided price by up to a tick and shave every size by up to a lot. An
order whose quantity rounds away to nothing, or whose price rounds to zero, is
dropped rather than sent. The outstanding-order record keeps the *pre-snap* values,
so the strategy's next decision compares like with like instead of churning a
cancel/replace every tick.

`order_interval_ticks` counts **that product's** ticks, not global min ticks. Spacing
a ladder on the global unit collapses it onto one price the moment the handler snaps
to a coarser venue grid — the strategy would believe it had a ladder the exchange
never saw. Spacing on the real increment survives the snap: N real ticks apart before
it, N after it, because both levels shift by the same fraction of a tick.

The same grid is pushed into the order gateway, which formats the outgoing request
against its own copy of the exchange's filters. Without that push the gateway would
keep formatting against the copy it loaded when it was constructed, so a filter
change mid-session would reach the snapping but not the decimal precision on the
wire. `IOrderGateway::set_product_grid` is a defaulted no-op, so a gateway that does
not format against a per-product grid (KIS) ignores it.

A product with no `product_info` (KIS, or the window before the first message)
simply stays on the global grid. For a venue whose tick is a function of price rather
than a per-product constant, `get_tick_func` ([tick_configs.cpp](src/utils/tick_configs.cpp))
supplies the schedule instead, and orders are snapped onto that.

### Product info is the listener's to own

The listener is the process that talks to the exchange, so it is the one that can
know the grids. `MarketListener` publishes them once at startup and then every
`--product_info_refresh_sec` (default 300, `<= 0` for startup-only), on its own
context and thread so a blocking REST fetch never sits in front of the broadcast
server's work. Each message goes only to the clients subscribed to that product,
and is replayed to each newly subscribed trader.

The schedule lives in `MarketListener`, not in any adapter, because it is identical
for every exchange; only what gets fetched differs.
`IExchangeListener::publish_product_info()` is a defaulted no-op, so an exchange
with nothing to publish says so by not overriding it:

| exchange | overrides `publish_product_info` | why |
|---|---|---|
| Binance | yes — `exchangeInfo` filters | per-product tick/step size, and a filter can change |
| KIS | no — inherits the no-op | tick size is a function of price, not a product constant |
| Bithumb | no — inherits the no-op | same; the schedule is in [tick_configs.cpp](src/utils/tick_configs.cpp) |

### With the pricer

Start the pricer between the listener and the trader. It takes `--broadcast_port`
(the listener it reads from) and `--publish_port` (the server traders read from);
the trader points at the latter with `--pricer_port` (default 8889, so the example
above already dials it and simply prices off mid when nothing answers).

```bash
# terminal 1
build/listener --exchange binance --domain_type test \
    --products BTCUSDT:futures --broadcast_port 8888
# terminal 2  (reads the listener on 8888, serves fair prices on 8889)
build/pricer --products BTCUSDT:futures \
    --broadcast_port 8888 --publish_port 8889 \
    --fair_price_mode FACTOR --factor_name Microprice \
    --factor_ema_alpha 0.2 --publish_interval_ms 100
# terminal 3
build/trader --exchange binance --domain_type test \
    --trade_products BTCUSDT:futures --broadcast_port 8888 \
    --pricer_port 8889
```

The pricer subscribes to the trade products it is configured with, so its
`--products` should cover every trader's `--trade_products`. The trader needs no
fair-price arguments beyond where to find the pricer: the mode, the factor and their
parameters are all the pricer's, which is what lets one definition serve every trader.

## Run (KIS)

```bash
build/listener --exchange kis --region korea --market_type derivatives --products 101W12
build/trader  --exchange kis --region korea --market_type stock --trade_products 005930

# or, equivalently, from launch configs
build/listener config/kis/listener0.json
build/trader   config/kis/trader0.json config/kis/market0.json config/kis/strategy0.json
```

KIS has no spot/futures/asset distinction, so the `:category` suffix is unnecessary
(symbols default to `futures`); positions are derived from execution deltas.

## Run (Bithumb spot)

```bash
# account/bithumb/auth_keys.json: {"key": "<access key>", "secret": "<secret key>"}
build/listener config/bithumb/listener0.json
build/pricer   config/bithumb/pricer0.json      # optional; MID by default
build/trader   config/bithumb/trader0.json config/bithumb/market0.json \
               config/bithumb/strategy0.json
```

**There is no test environment.** Every run with credentials is live. Without them the
listener still serves market data, and the trader refuses to start.

Products are written `KRW-BTC:spot`, plus `BTC:asset` / `KRW:asset` for balances. Only
KRW markets are supported. The `_dollar` strategy fields are in the quote currency, so
here they are KRW.

**Position is this run's net fills, not the coin balance.** It starts at zero, so the
shutdown flatten unwinds what this run traded and never sells coins the account already
held. The cost is that inventory left behind by a crash is not remembered. With
`short_sell_unable` on (the default in `market0.json`) the trader only sells what it has
bought; turn it off to also quote out of coins already in the account.

Because of that, one lost or repeated fill would leave the position wrong for good. The
listener's [OrderTracker](src/market_listener/exchange/bithumb/order_tracker.hpp) reports
each order's fills by cumulative quantity, and reconciles against REST whenever the
private socket reconnects. Two limits:

- It covers a dropped socket, not a restarted listener: a new listener takes the account
  as it finds it. **If the listener restarts mid-session, restart the trader too.**
- While the private socket is down the trader keeps quoting on the last position it was
  told, and can exceed its limit by whatever fills in the meantime.

Orders go over REST; the venue has no order amend. A shutdown buy-back is sent as an
immediate-or-cancel limit up to 1% through the ask, because Bithumb's own market buy takes
an amount of KRW rather than a quantity. The KRW tick schedule is not in Bithumb's API
docs and was inferred from its live books, so repeated `invalid_price` rejections mean it
has changed.

## Status / scope

- Binance USDⓈ-M: market WS (bookTicker / diff depth + REST snapshot resync /
  aggTrade), user WS (ORDER_TRADE_UPDATE / ACCOUNT_UPDATE) with REST position &
  open-order snapshots on (re)connect, and order placement over the WS-API with
  REST fallback (HMAC-SHA256 signing).
- KIS: korean_derivatives market listener and korean_stock REST order gateway,
  ported onto the generic interfaces.
- Bithumb: KRW spot market WS (orderbook / trade), private WS (myOrder / myAsset) with
  REST reconciliation, and a REST order gateway (JWT signing). Exercised against the live
  public feed and a mock of the private API, **not yet with real orders**.
- Pricer: `MID`/`VWAP`/`FACTOR` fair price over the listener's L1, served to traders
  on its own TCP server, with a `Microprice` factor behind `FACTOR`. `MarketState`
  already carries the latest trade print, so trade-flow factors can be added without
  touching the transport.

Out of scope for now: KIS us_stock, Binance COIN-M/options/batch orders, Binance
order amend `side` param, and Ed25519/session.logon (HMAC only).

The pricer is exchange-agnostic (it only consumes the normalized feed) but is
untested against KIS. It also holds no persistence: fair prices are computed from live
state only, with no warm start after a restart, and are not written to disk for the
backtest to replay. Link loss is detected from the socket, so a half-open connection
(no data, no FIN) would not trip the staleness guards; that needs a heartbeat.

## Run (Binance perp maker, Bithumb taker)

```bash
./cross.sh start dry     # live prices, no order leaves the process
./cross.sh status
./cross.sh log
./cross.sh stop          # pulls the quotes, finishes the hedges, keeps the position
./cross.sh start live    # real orders; asks first
```

`cross.sh` runs two listeners and the [cross trader](src/cross_trader/). The strategy is the
one in `binance-research/xvbt`: fair is an EWMA of ln(Bithumb mid / Binance mid); quote
Binance `x_bp` past it to open and `e_bp` past it the other way to close.

| file | what |
|---|---|
| `config/cross/listener_{binance,bithumb}.json` | one listener per venue; add a pair's products to both |
| `config/cross/trader_{dry,live}.json` | links, limits, and the dry run's assumed latencies |
| `config/cross/strategy0.json` | fees and the pairs, with `x_bp`, `e_bp`, `half_life_sec`, `unit_krw` |

**Position range.** `min_units`, `max_units` and `center_units` are in perp units, and the perp
never goes above zero because spot cannot be sold short. `-1, 0, 0` starts flat and needs only
KRW and margin. `-2, 0, -1` holds one hedged unit of coins and trades one unit either way; it
builds that unit itself.

**Fees and the rebate.** `taker_fee_bp` is charged on every hedge, `taker_rebate_bp` is the part
the venue pays back later. The limits and the headline P&L use the net; the account pays the
gross. Trading stops when `rebate_volume_cap_krw` is reached. Bithumb holds
`taker_reserve_fee_bp` of a buy when it accepts it (its default 25 bp, also with the 4 bp discount),
so quotes are sized to leave that much cash free. The fee is computed from these settings, not read
from the venue: if the discount lapses, change `taker_fee_bp`.

**The account.** The trader owns its symbol on Binance: it cancels every open order there when it
starts, and takes the whole position as its own. One-way mode only. Coins that were on Bithumb
before it started, or that arrive from outside later, are left alone.

### When something goes wrong

The hedger works on the position, not on events: what it trades is always what the two legs
leave open less what is already on its way, so a fill found out about late is closed like any
other.

| what | what it does |
|---|---|
| a book goes quiet, a listener or one of its sockets drops | pulls the quotes until it is back |
| unhedged for `max_unhedged_ms` | pulls the quotes, keeps hedging |
| Bithumb refuses hedges, or is silent, for `hedge_unwind_ms` | closes the open part on Binance at market, halts |
| a hedge's reply never comes | asks for the order, then for the balance; never sends it again blind |
| an order's reply never comes | cancels everything on the symbol over REST |
| a fill is never reported | the account snapshot shows it (every 30 s, `user_state_refresh_sec`); hedged once a second one agrees |
| this process dies | Binance cancels its orders 30 s after the last heartbeat (`countdownCancelAll`) |
| `max_daily_loss_krw`, `max_prepaid_fee_krw` | halts |

Halted means no quotes and still hedging; it stays that way until restarted. The position record
is `logs/cross/<name>/<mode>/state.json`. On a restart the trader compares it with both accounts
and hedges a small difference; on a big one it refuses to start until you have looked and set
`adopt_position`.

`status.json` next to it is rewritten every second, for monitoring
([TelegramPnL](../TelegramPnL) reads it). `logs/cross/fills/<name>/<mode>/` and `logs/cross/hedges/...` hold one csv row per
maker fill and per hedge, with the hedge's latency and slippage.
