# AGENTS.md

## Scope

This repository contains `libppuc`, the host-side C++ library that configures
and communicates with PPUC IO Boards.

- Treat `src/`, `README.md`, `CMakeLists.txt`, and `platforms/` as the project.
- This repo is the counterpart to `../io-boards` and the layer below `../ppuc`.
- `libppuc` is **not** the protocol source of truth. The wire format lives in
  `../io-boards/src/PPUCProtocolV2.h`, whose headers are staged into
  `third-party/include/io-boards/` by `platforms/*/*/external.sh`, pinned by
  `IO_BOARDS_SHA` in `platforms/config.sh`.

## Project Overview

`libppuc` is a shared library that:

- loads and validates machine configuration from YAML
- configures attached IO boards over RS485
- derives dense `v2` bitmap mappings from sparse logical device numbers
- runs a background RS485 loop that pushes output snapshots and collects switch
  updates
- exposes a logical-number API so callers never deal with bitmaps

Main files:

- `src/PPUC.cpp` (~1.9k lines): YAML load + schema validation, board and device
  registration, config frame generation, mapping derivation, virtual-board
  handling, public API.
- `src/BusTransport.*`: the bus itself, libserialport or the board
  simulator's socket (see Transport below).
- `src/RS485Comm.cpp` (~2k lines): `v2`
  frame encode/decode, runtime output loop, token-ring switch polling, epoch
  session resync, timing constants.
- `src/RS485Comm.h`: transport state, runtime bitmaps, queueing, tuning macros.
- `src/PPUC.h`, `src/PPUC_structs.h`: the public API consumed by `../ppuc`.
  `PPUC.h` also carries the version macros parsed by CMake.

Host serial baud must come from the shared constant `ppuc::v2::kBaudRate`, not
from an independent host-only value.

## Build And Validation

```shell
platforms/macos/arm64/external.sh
cmake -DPLATFORM=macos -DARCH=arm64 -DCMAKE_BUILD_TYPE=Release -B build
cmake --build build
```

- `external.sh` stages the `io-boards` headers, builds `libserialport`
  (sigrok) and `yaml-cpp`, and copies artifacts into `third-party/`.
- Supported platform/arch combinations live under `platforms/`: `macos/{arm64,
  x64}`, `linux/{x64,aarch64}`, `win/{x64,x86}`, `win-mingw/x64`.
- CI is `.github/workflows/libppuc.yml`.
- Unit tests (`-DBUILD_TESTS=ON`, `ctest`) cover YAML validation, mapping
  derivation and the protocol helpers; `tests/test_simulator.cpp` runs the
  transport end to end against io-boards' board simulator (see Transport).
- On Linux, hardware RS485 mode is enabled automatically for `/dev/ttyAMA0` and
  `/dev/serial0`, or forced with `PPUC_RS485_HW=1`.
- Format with `.clang-format` before committing.
- A change here only reaches a `../ppuc` build after `LIBPPUC_SHA` in
  `../ppuc/platforms/config.sh` is bumped, or when building with
  `LIBPPUC_SOURCE_DIR=../libppuc`.

## Working Rules

- Keep host and firmware assumptions aligned when changing frame sizes, CRC
  rules, field endianness, token-ring switch polling, or runtime bitmap sizing.
  Validate `libppuc` and `../io-boards` together.
- Preserve the compatibility model: the public API exposes legacy event-like
  concepts (`SetSolenoidState`, `SetLampState`, …) while the wire transport is
  bitmap-based `v2`. Internal legacy `Event` objects still exist; legacy RS485
  event packets do not.
- Prefer extending `v2` over reviving legacy RS485 packets.

## Game YAML

`src/PPUC.cpp` owns both parsing and schema validation. Top-level sections:
`ppucVersion`, `rom`, `serialPort`, `platform`, `debug`, `boards`,
`dipSwitches`, `switches`, `switchMatrix`, `lampMatrix`, `switchGroups`,
`pwmOutput`, `ledStripes`, `cpuLedStripes`, `mechs`. Per-device `effects` blocks carry effect and trigger
configuration.

Optional metadata parsed and exposed here:

- `button: true` on switches → `PPUCSwitch::button`, so applications can treat
  cabinet/flipper controls differently from playfield/ball switches.
- `ballSearch: true` on PWM outputs/coils → `PPUCCoil::ballSearch`. `libppuc`
  does **not** fire ball-search coils itself; `../ppuc` decides.
- `pollEvents: true` on boards → registers the board as switch-capable.
- `holdWinding: true` on PWM outputs → the output is the hold winding of a
  pair the CPU drives separately (WPC Fliptronic flippers). It is wound to sit
  energised, so the coil validator accepts it with no bound at all. Not the
  same as `dualWinding`, which describes a single coil whose EOS contact
  transfers to its own hold winding mechanically.
- `stopSwitches: [n, ...]` on PWM outputs → up to two switches that cut the
  output the moment they close, sent as `CONFIG_TOPIC_STOP_SWITCH` and
  `CONFIG_TOPIC_STOP_SWITCH_2`. The opposite polarity to `fastFlipSwitch`,
  which runs an output *while* a switch is closed. A flipper's EOS, or the
  switch at each end of a motor's travel. **Sent before `CONFIG_TOPIC_TYPE`**,
  because the board registers the output when the type arrives and anything
  after it lands on the next output. Deliberately not counted as thermal
  protection: a stop switch can be unplugged or misadjusted, and WPC itself
  paired one with a timeout rather than trusting it alone. This is the only
  place an EOS goes: `eosSwitch` is reported as unused and ignored (it never
  reached a board), and a `dualWinding` coil with `stopSwitches` is refused,
  because cutting its one output drops the flipper. See `ValidateEosFields()`.
- `ignoreGameOn: true` on PWM outputs → the board's game-on gate does not apply
  to this coil or motor, sent as `CONFIG_TOPIC_IGNORE_GAME_ON` before
  `CONFIG_TOPIC_TYPE`. For what a ROM drives with no game running, such as Dirty
  Harry's gun search at boot. The coin door still cuts it.
- `coolDownTime: <ms>` on a solenoid or motor → the board keeps it off that
  long after every activation, however it ended, sent as
  `CONFIG_TOPIC_COOL_DOWN_TIME` before `CONFIG_TOPIC_TYPE` (always, 0 when
  absent, so a re-sent configuration clears it). A ROM or rules request in
  that time waits for its end; a fast-flip switch closing in it must reopen
  first. For a coil the game fires again and again, such as Road Show's eyes.
  Refused above 65535, on any other type, and on a flipper winding
  (`HoldsWhileSwitchClosed()`), which a player fires again at once. Not counted
  as thermal protection: it bounds how often, not how long. For a sling or a
  jet it is the re-fire lockout too: without one the board falls back to 100
  ms, and `WarnAboutKicksWithoutLength()` reports the missing value (the config
  tool proposes 100). Needs io-boards firmware 0.5.12; older firmware ignores
  the key.
- `maxPulseTime` on a flasher bulb (`type: flasher` on a PWM output) → the
  board cuts it there, and without one after 1000 ms (io-boards 0.5.12; before,
  nothing bounded a flasher). `WarnAboutUnprotectedSolenoids()` reports the
  missing value as that fallback, not with the coil's advice. A shaker is
  driven by the board's effects only and nothing bounds it; it is reported as
  such (deferred, ppuc `docs/STABILIZATION_PLAN.md` 4.10).
- `boardFlippers: true` at the root → the boards drive the flippers on their
  own. A flipper button is a `fastFlipSwitch` that holds at least one coil on
  while it is closed, by the board's own rule `FastSwitchOutputHolds()`. Every
  coil on such a button is sent `CONFIG_TOPIC_BOARD_FLIPPER` before
  `CONFIG_TOPIC_TYPE`: the hold winding, and the power winding with or without
  an EOS - without one it is a fixed pulse of its `maxPulseTime`, and a ball
  knocking the finger down no longer fires it again. Slings and jets have
  buttons of their own and never are. A game whose flipper button or EOS is on another board than the
  winding is refused. `ppuc` calls `SetFlippersEnabled()` at game start and
  game over; `RS485Comm` sends it as `EVENT_SOURCE_FLIPPER_ENABLE` in a
  `kFrameTrigger`, again after every session resync and every second. A bench
  test (`SetDisableFastFlipForTests`) turns the mode off. Needs io-boards
  firmware 0.5.0; older firmware ignores the topic and keeps gating the
  flippers on game-on.
- `romSpeed: true` on a motor → the ROM varies its speed by pulsing it. libppuc
  only reports them through `GetRomSpeedCoils`: `ppuc` measures the duty and calls
  `SetCoilPowerScale`, sent as `EVENT_SOURCE_POWER_SCALE` in a `kFrameTrigger`.
- `slowSwitches: true` on boards → the board carries nothing latency-critical
  (start button, coin door, tilt), so it is sorted to the front of the token
  ring and polled on every eighth chain instead of every chain. Skipping is
  lossless — boards queue a snapshot per transition — but slows how fast a
  burst of changes drains.
- `firstInChain: true` on boards → the board answers first among the boards
  polled every chain (after any `slowSwitches` boards). A switch change on it
  reaches the ROM early in the pass, so a coil fired in answer usually catches
  the next output frame instead of waiting a whole extra pass. For the board
  carrying the optos in front of a diverter. `slowSwitches` wins if both are set.
- `debounce` + `debounceMode` → `CONFIG_TOPIC_DEBOUNCE_TIME` /
  `CONFIG_TOPIC_MODE`.
- `type` on boards → the hardware the board is, by `ppuc::v2::BoardTypeName()`
  (`IO_16_8_1`, `IO_16x8_matrix`, `Out_8x10`, `Opto_16`). Optional, and
  `IO_16_8_1` when absent. A `port` is a GPIO number and what a GPIO is depends
  on the board, so `ValidateBoardHardware()` checks every switch, PWM output,
  LED string and matrix against the board's profile in
  `io-boards/PPUCBoardTypes.h` - staged from `../io-boards` like the protocol
  header, and the same table the firmware refuses a bad config from. It also
  refuses two PWM outputs of one board that share an RP2040 PWM channel (GPIOs
  sixteen apart). `GetConfiguredBoardType()` exposes the type so an application
  can compare it with what `QueryBoardVersions()` reports.
- `switchMatrix` → on an `IO_16_8_1` the 4-column matrix on its inputs (4 or 8
  rows); on an `IO_16x8_matrix` the strobed matrix of 8 columns by 1-16 rows,
  which takes all sixteen inputs and all eight outputs of that board. `port` is
  the position `column * rows + row` in both.
  - On an `IO_16_8_1`, optional `strobeTime` and `readDelay` (microseconds):
    how long each column is strobed and when in it the rows are read, sent as
    `CONFIG_TOPIC_STROBE_TIME` and `CONFIG_TOPIC_READ_DELAY` under
    `CONFIG_TOPIC_SWITCH_MATRIX`, and only when set. The ranges are io-boards'
    `SwitchMatrixTiming.h` (20-5000 us, the read by three quarters of the
    strobe), checked when the YAML loads. Not set, the board uses 250 us and
    100 us (firmware 0.5.13; before it ignores them). An `IO_16x8_matrix`
    refuses them: its scan has its own clock.
- `lampMatrix` → `board`, `rows` (1-10) and `lamps` (`description`, `port`,
  `number`), sent as `CONFIG_TOPIC_LAMP_MATRIX`. Only an `Out_8x10` drives one:
  8 high-side columns by up to 10 low-side rows, `port` again
  `column * rows + row`. A `pwmOutput` of type `lamp` on that board is a lamp
  wired to a single output and may not sit on a line the matrix uses; the board
  has no PWM, so `power` is ignored and no other output type is accepted.
- `ledStripes[].lamps`: an LED follows one lamp (`number`, `color`) or three
  (`red`, `green`, `blue`, all required, no `number` or `color` beside them).
  Three lamps are sent as `LED_TYPE_RGB_LAMPS`, packed into the one
  `CONFIG_TOPIC_NUMBER` value; the board lights each channel from its own
  lamp's bit in the output frame. Such an LED may have no other lamp, flasher
  or GI string. Needs io-boards firmware 0.5.16: an older one leaves the LED
  dark, and `QueryBoardVersions()` says so once per board. `GetLamps()` lists
  the three lamps singly for the lamp tests; `SetLampColor()` does not reach
  them.
- `mixColors: true` beside `red`, `green` and `blue`: `ppuc::LampMixer`
  (`src/LampMixer.h`) makes the LED's color of the three lamps' levels. The LED
  is one ordinary lamp on the bus, numbered from 65535 down inside libppuc, and
  its color goes out as `kAdminLampColor` (firmware 0.5.11 on every board, else
  it stays white). The host asks `GetMixedLamps()` which lamps need levels and
  gives them with `SetLampLevel()`, all changes of one sample between
  `BeginLamps()` and `EndLamps()`, or a color goes out per channel. Off never
  waits for a color. Measured: ppuc `docs/PLATFORMS.md`.
- `switchGroups` → named groups exposed to the Lua rules engine. The group
  `buttons` is built in from `button: true` switches and cannot be overridden.

`tools/check-schema-drift.py <exported-game.yml>...` compares a real
config-tool export against the keys this validator names, in both directions. A
key an export contains and the validator does not know is silently ignored -
which is what a typo in a game YAML looks like today. ppuc's CI runs it against
Time Warp's `tmwrp/io-boards.yaml` in `mkalkbrenner/ppuc_games`, the reference
export, which config-tool-qt writes from the project beside it. Pass `--new-export` when checking a single
freshly created game: the "validated but never exported" direction asks whether
*any* game uses a key, which one game cannot answer.

**Schema validation must be kept in sync with every config feature.** Whenever a
YAML section, field, accepted type, or optional key is added anywhere in the
stack, extend the validation pass so malformed files fail early with the
section path and YAML line/column — and check that `../config-tool` exports the
same shape.

## V2 Host Protocol

### Shared wire format

- UART baud `250000` (`ppuc::v2::kBaudRate`) since io-boards firmware 0.4.0;
  boards on earlier firmware run at `115200` and are flashed over USB once.
- Sync `0xA5`, 5-byte header (`sync`, `typeAndFlags`, `nextBoard`, `sequence`,
  `epoch`), CCITT-16 CRC over header + payload.
- All multibyte values are written big-endian: `SetupFrame` 16-bit counts,
  `MappingFrame` 16-bit `index`/`number`, `ConfigFrame` 32-bit `value`. That
  matches the current firmware parser.
- `OutputStateFrame` carries a dense coil bitmap, a dense lamp bitmap, and
  packed GI brightness for 5 fixed GI strings.

### Startup sequence (`PPUC::Connect()`)

1. Open the serial port through `RS485Comm::Connect()`.
2. Flush and send `RestartFrame`.
3. Wait briefly, then flush stale adapter bytes.
4. Parse YAML and emit `ConfigFrame`s for platform, switches, switch matrix,
   PWM outputs, LEDs, effects, and trigger rules.
5. Require addressed boards to acknowledge config with `ConfigAck`.
6. Register switch-capable boards and send `CONFIG_TOPIC_SWITCH_CHAIN` to define
   token handoff.
7. Derive dense coil/lamp/switch mappings from configured logical numbers.
8. Send `SetupFrame`, wait 100 ms.
9. Send all `MappingFrame`s, wait 1 s.
10. For non-WPC platforms, force GI string 1 to full brightness — older systems
    such as System 6 do not provide useful GI updates through PinMAME. The same
    reassertion happens in `StartUpdates()`. On Whitestar and SAM ppuc follows
    the ROM's GI relay from there (`src/GiString.h` in ppuc).
11. Start the `RS485Comm::Run()` background loop.

If config acknowledgments are missing after `RestartFrame`, the host logs the
condition and fails the connection. A hard `ResetFrame` retry is not automatic;
it only happens when the caller forces hard reset
(`SetForceHardReset()` / `ppuc-pinmame --hard-reset`).

Shutdown: stop the runtime thread, send `RestartFrame` as a best-effort
output-off/session-clear, drain and flush the adapter, close the port.

### The bus without a game (`PPUC::OpenBus()`)

`OpenBus()` opens the serial port (or `sim:<socket>`) and nothing else: no
configuration, no session, no worker thread, the runtime marked stopped so
`UpdateBoardFirmware()` is allowed. Only the admin channel works then:
`ScanBoards()` asks addresses 0...7 for their version one at a time, and
`QueryBoardVersionAt()`, `QueryBoardStatsAt()`, `QueryBoardDiagnosticsAt()` ask
one address, configured or not. `CloseBus()` sends the all-off frames like
`Disconnect()`. ppuc's `ppuc-bus` (the config tool's bus access) is built on
it; covered by `tests/test_simulator.cpp` ("the bus without a game"), including
a firmware transfer on the simulator.

### Runtime mapping model

- Coils, lamps, and switches are collected into sorted unique sets, which become
  dense index↔number mappings.
- `RuntimeConfig` bit counts are the mapping sizes, clamped to `kMax*Bits`
  (`kMaxCoilBits = 64`, `kMaxLampBits = 256`, `kMaxSwitchBits = 256`).
- `RS485Comm` keeps both directions: index→number vectors and number→index hash
  maps.
- Callers set lamps/coils by logical number; `QueueEvent()` converts them into
  bitmap bits. Numbers absent from the derived mapping are **silently ignored** —
  a known sharp edge.
- **Lamp numbers above 255** (PinMAME's for LED boards beside the matrix) do
  not fit the byte the boards keep. `src/LampNumbers.h` gives them free
  numbers for the bus: mapping frames, LED, matrix and output configs, effect
  triggers and `kAdminLampColor` carry those; everything the host sees keeps
  the configured number. Numbers up to 255 are never moved, but for lamp 0 of a
  Gottlieb System 80 or 3 on a lamp matrix or an output. More than 256
  lamps in one game are a configuration error. Debug output names the moved
  ones. Covered by `tests/test_lamp_numbers.cpp` and `tests/test_simulator.cpp`.
- Dense wire mappings do not need to preserve the highest logical number. 64
  coil slots are considered sufficient even when logical coil numbers are larger
  or sparse.

### Runtime output loop

`RS485Comm::Run()` is the steady-state loop.

- Lamp, GI, and solenoid events become local bitmap changes, not discrete
  packets.
- One `OutputStateFrame` per iteration carries the complete snapshot. Output
  state is **not** incremental.
- Default interval is 4 ms (`RS485_COMM_DEFAULT_OUTPUT_FRAME_INTERVAL_MS`),
  configurable through `SetOutputFrameIntervalMs()`. What the interval means
  depends on the pacing (`OutputPacing.h`, `SetOutputFrameFixedRate()`):
  - **after the chain** (default): the loop waits the whole interval after each
    switch chain. A cycle is interval + output frame on the wire + chain: about
    7.5 ms (~130 frames/s) with Dirty Harry's five boards, not 4 ms.
  - **fixed rate**: a frame every interval, from the start of the last one, the
    chain inside it, but never sooner than `SetOutputFrameMinGapUs()` (default
    500 us, `RS485_COMM_DEFAULT_OUTPUT_FRAME_MIN_GAP_US`) after the chain ended.
    Events and trigger frames wait out the gap too. A chain longer than the
    interval runs the bus back to back with that gap.
- On macOS the run thread asks for a time-constraint policy
  (`UseOnTimeTimersForThisThread()`): a normal thread's 4 ms wait takes ~5.8 ms
  there (timer leeway), which made a Mac measure the loop ~25 % slower than a
  Pi. Linux and Windows are unchanged.
- `header.nextBoard` is the first registered switch board, or `kNoBoard`.
- After each output frame the host immediately reads the chained switch replies.
- `SwitchRefreshFrame` is sent through the same chain when the
  application-configured idle timer expires.
- Host-injected runtime events reach board-local effects as `kFrameTrigger`.

### GI runtime state

GI is transmitted separately from lamps: 5 fixed strings, packed 4-bit values,
valid `0..8` with `0` = off. `QueueEvent(EVENT_SOURCE_GI, string, brightness)`
updates dedicated GI state, not the lamp bitmap. This matters because one
addressable LED string may mix lamps, GI, and flashers, and those domains must
stay independent in transport.

A coil's board-local **fast-flip** can be switched off and on at runtime:
`SetFastFlipEnabled(coil, enabled)`, for a coil with a `fastFlipSwitch` (false
otherwise). For modes - pop bumpers dead, flippers swapped or delayed by the
host, the buttons only inputs. `FastFlipTable` keeps the coils that are off;
the run loop sends each change at once as io-boards `EVENT_SOURCE_FAST_FLIP`
in a `kFrameTrigger`, and everything that is off again after every session
resync and about once a second, since a trigger is never answered. "On" is
not repeated: a restarted board has every fast-flip on anyway. Needs
io-boards firmware 0.5.10 on the coil's board; an older one, known from
`QueryBoardVersions()`, is logged when a coil on it is switched off. Covered
by `tests/test_fast_flips.cpp`.

GI **colors** are separate again: `SetGiColorProgram(string, colors, effect,
periodMs)` (custom games color the GI with their modes) resolves the call
(`ResolveGiColorProgram`: static with a color the string is configured with
means the default, one color or period 0 is static, at most four colors) and
hands it to `RS485Comm::SetGiProgram`. `GiProgramTable` keeps one program per
string and what is due; the run loop broadcasts each change once as io-boards
`kAdminGiProgram` (25 bytes) and again after every session resync. Nothing is
sent unless every board that answered `QueryBoardVersions()` runs firmware
0.5.9 or later. Covered by `tests/test_gi_programs.cpp`.

A lamp's **color** (an RGB insert) is runtime too: `SetLampColor(lamp, rgb)`
and `ResetLampColor(lamp)`, for a lamp with an LED under `ledStripes[].lamps`
(false otherwise; `GetConfiguredLampColors` lists them, and the one color all
of a lamp's LEDs are configured with means "configured"). `LampColorTable`
keeps the lamps given a color since the boards were restarted; the run loop
broadcasts a change as io-boards `kAdminLampColor` (15 bytes), **one lamp per
pass** so a burst never holds an output frame back by more than one frame,
and every lamp again after a session resync. The lamp's state stays in the
output frame. Nothing is sent unless every board that answered
`QueryBoardVersions()` runs firmware 0.5.11 or later. Covered by
`tests/test_lamp_colors.cpp`.

### LED strings on the PPUC/CPU

`cpuLedStripes` are strings on the PPUC/CPU's own four LED channels (ports 21
to 24). They have the fields of `ledStripes` without `board`, and only effects:
`lamps`, `flashers` and `gi` are configuration errors. Nothing about them goes
over RS485. `LedEffectScheduler` in `src/CpuLeds.h` decides what each segment
shows, by the rules of io-boards' `EffectsController`; **change one and the
other has to follow**. The host reads the strings with `GetCpuLedStrips()` and
gets every change through `SetCpuLedEffectCallback()`, from a thread of its
own, so that a slow callback holds up neither the bus nor the game. How the
effects reach the LEDs is the host's business. The plan is
`../ppuc/docs/DMD_BOARD_LEDS.md`.

Events are fed in at `SetLampState()`, `TriggerEvent()` and
`RS485Comm::PushSwitchState()`. A lamp that only triggers an effect here is not
reported as unmapped. `tests/test_cpu_leds.cpp` covers it, and runs the same
effects and triggers on a simulated IO board next to it.

### Switch polling and token ring

`ReceiveSwitchStateChain()` expects a `SwitchStateFrame` or
`SwitchNoChangeFrame` from the selected board; `header.nextBoard` in that reply
selects the next responder; the chain ends at `kNoBoard`.

- Sender identity is not verified beyond the chained `nextBoard` value, because
  frames carry no sender ID.
- A board that does not answer no longer ends the chain. After a miss the host
  drains the line and hands the token to the next board with a fresh poll
  frame. A board that sent nothing at all for three tokens in a row is
  suspended (`SwitchBoardSuspension` in `BusRecovery.h`): it is passed over,
  after a 3 ms listen in case it answers after all, and asked once a second
  until it does. Suspension also requests one resync, for a board silent
  because it is in another epoch. A garbled reply never suspends a board: it
  is alive, and passing it over would collide with it every chain.
- Only the first board of a chain is judged stale by its sequence
  (`SwitchReplyIsStale`), because only it got its token from the host.
- Switch changes are edge-diffed against `m_switchBitmap` and exposed as queued
  `PPUCSwitchState` objects.
- Replies carry status flags (`kStatusInSync`, `kStatusNeedsSetup`,
  `kStatusMappingIncomplete`, `kStatusSequenceGap`, `kStatusParserResynced`,
  `kStatusSwitchOverflow`) that feed the resync decision.
- Session resync bumps `m_epoch` and re-sends setup/mapping instead of resetting
  boards. A runtime resync paces mapping frames 1 ms apart, not the 5 ms of
  startup, and settles 20 ms after setup instead of 100: on Dirty Harry that is
  about 0.3 s instead of 0.9 s without outputs. It drops the output snapshots
  queued meanwhile, which would otherwise go out back to back; a pulse that
  came and went is still carried by the coil holdover, which now also lasts at
  least `holdFrames x outputFrameIntervalMs` of wall time. Resyncs that do not
  help back off (`ResyncBackoff`): the first goes at once, each further one
  within 5 s doubles the wait from 0.5 s up to 8 s, and the machine keeps
  running in between.

### Control-frame semantics to preserve

- `RestartFrame`: normal startup/shutdown path. Boards clear config/runtime
  state, turn outputs off, and stay alive on UART for immediate
  reconfiguration.
- `ResetFrame`: hard-reboot recovery path. Keep it for wedged boards and
  debugging.

## Transport

`RS485Comm` talks to the bus through `ppuc::BusTransport`
(`src/BusTransport.*`): blocking read and write with a timeout, bytes
waiting, drain, flush, close.

- `SerialTransport` is the USB-RS485 adapter or the Raspberry Pi UART through
  libserialport, opened 8N1 at `ppuc::v2::kBaudRate`, and left with flow
  control, RTS and DTR off and its old configuration restored when closed.
- `SocketTransport` is io-boards' board simulator (`../io-boards`
  `docs/SIMULATOR.md`): a serial port named `sim:<path>` connects to the
  simulator's bus socket at `<path>`, through `serialPort` in the YAML or
  `--serial` in ppuc-pinmame. The simulator paces the bytes at the wire's
  baud rate itself. Not on Windows.

A pseudo-terminal would have needed no second transport, but libserialport
cannot open one: 250000 baud needs `IOSSIOSPEED` on macOS, and `sp_open()`
reads the modem lines with `TIOCMGET`; a pty refuses both.

`tests/test_simulator.cpp` runs `PPUC::Connect()` and the run loop against the
simulator, the firmware of the pinned io-boards: configuration upload, a coil
bounded by the board, a sling fired from a switch on another board, switches
reaching `GetNextSwitchState()`, a missing board. It needs `PPUC_IO_SIM`, the
folder with `ppuc-io-sim` and its board programs (io-boards `sim/build.sh`),
and skips itself without it. CI builds the simulator from the staged io-boards
when that revision has one.

```shell
(cd external/io-boards/io-boards && pio run -e IO_16_8_1 && bash sim/build.sh)
PPUC_IO_SIM=$PWD/external/io-boards/io-boards/sim/bin build-tests/ppuc_tests -tc='simulator*'
```

## Transport Timing

Host switch-chain timing affects overall runtime quality, not only switch
diagnostics. Confirmed on real hardware: increasing the switch-reply receive
window, increasing the serial read timeout, flushing stale input after a missed
chain, and delaying session resync until several consecutive misses made lamp
attract-mode animation visibly correct again. Aggressive timeout/resync behavior
degrades normal output animation even when lamps still look generally active.

Current tuning points in `RS485Comm.h` / `RS485Comm.cpp`:

- `RS485_COMM_SERIAL_READ_TIMEOUT` (5), `RS485_COMM_SERIAL_WRITE_TIMEOUT` (20)
- `RS485_COMM_SWITCH_REPLY_MISS_THRESHOLD` (3)
- `RS485_COMM_SWITCH_POLL_STARTUP_HOLD_MS` (250)
- `RS485_COMM_CONFIG_ACK_TIMEOUT_US` (50000),
  `RS485_COMM_CONFIG_ACK_RETRIES` (3),
  `RS485_COMM_INITIAL_CONFIG_ACK_MISS_THRESHOLD` (10)
- `RS485_COMM_DEFAULT_OUTPUT_FRAME_INTERVAL_MS` (4), and the pacing: after the
  chain (default) or fixed rate with `RS485_COMM_DEFAULT_OUTPUT_FRAME_MIN_GAP_US`
  (500). ppuc.ini: `Runtime.OutputFrameIntervalMs`, `OutputFrameFixedRate`,
  `OutputFrameMinGapUs`. Fixed rate roughly doubles the bus load (Dirty Harry
  in the simulator: 0.35 → 0.77, 112 → 243 frames/s); it stays off until a
  cabinet has been measured with it (ppuc `docs/BUS_MEASUREMENT.md`).
- `RS485_COMM_EFFECT_EVENT_SPACING_US` (1000)
- the switch-reply receive window in `ReceiveSwitchStateFrame()`
- stale-input flush after a missed chain, short-write retry behavior

Best known-good evidence: Time Warp attract mode ran `1h40m4s` with no
communication errors. Treat these as **per-cabinet transport tuning
parameters**, not protocol constants — games with more switch boards will need
retuning. Do not casually retune them while working on unrelated features.

Protocol hardening must not cost throughput or latency: a full output snapshot
plus the complete switch chain runs every cycle (4 ms plus the chain by
default, 4 ms at a fixed rate). Sequence/loss detection,
heartbeats, and error reporting should ride in existing header/status fields or
idle time rather than adding runtime frames or round trips. Measure before and
after on hardware.

## Virtual Boards

- Board presence is determined by firmware-backed `ConfigAck` responses during
  startup config transmission; every `ConfigFrame` must be acknowledged by the
  addressed board.
- Configured boards that do not acknowledge become host-side virtual boards.
  Unacknowledged config frames are printed as startup errors with
  board/topic/index/key details.
- All switches owned by a virtual board are initialized to `open`, and host-side
  switch injection is limited to those switches.
- Runtime switch polling uses the full logical switch-board order including
  missing boards. Real boards hand off to the next logical board even if that
  board is missing; the host then emits a normal `SwitchState` or
  `SwitchNoChange` frame on the bus on behalf of the virtual board.
- A virtual board that is not polled (`pollEvents: false`, such as the
  host-owned board carrying only the tilt inhibit switch) is never reached by
  the token. Its state goes out between polls instead, as a `SwitchState`
  frame handing the token to no board (`OffChainVirtualSwitches`,
  `src/VirtualSwitches.h`): at once on a change and on the next two loop
  passes, after a session resync, and about once a second. Every board merges
  it like another board's reply; the switch round trip does not pay for it.
- `SetSkippedBoardsCsv()` lets `../ppuc` force boards virtual immediately
  (`--skip-boards`) without waiting for presence detection.
- This is the basis for bench setups where the cabinet board is absent, using
  one unmodified game config.

## Known Risks

- The runtime loop always restarts token polling from the first registered
  switch board on every output frame. Changing fairness or latency requires
  coordinated firmware changes.
- `sequence` is transmitted but not validated for loss, duplicate detection, or
  synchronization.
- `QueueEvent()` silently ignores lamp/coil numbers absent from the derived
  mappings.
- GI uses fixed runtime slots rather than the dynamic mapping tables used for
  coils, lamps, and switches.
- Reset/restart robustness remains the top unresolved transport problem;
  soft restart is the preferred path.

## Debugging Checklist

1. Re-test board restart/reset behavior first.
2. Verify mapping sizes equal the number of unique configured logical numbers,
   not raw port counts.
3. Check that `pollEvents: true` boards also receive
   `CONFIG_TOPIC_SWITCH_CHAIN`.
4. Run a single-board switch test first, then multi-board token chaining.
5. On Linux, test with and without `PPUC_RS485_HW=1` if direction control looks
   wrong.
6. When multi-board chaining mostly works but animation or switch latency looks
   wrong, tune timing before changing protocol semantics.
