# mt-actions

Plugin action runtime for the [Edge-o-Matic 3000](https://github.com/MausTec/edge-o-matic-3000)
firmware. It loads `plugin.json` files (built by [mt-sdk](https://github.com/MausTec/mt-sdk) from
`.mtp` sources, e.g. [eom-plugins](https://github.com/MausTec/eom-plugins)), runs their event
handlers and functions, and dispatches calls to host functions registered by the firmware
(`src/actions/*.c` in the firmware repo).

The upstream repository (`MausTec/mt-actions`) is no longer published, which leaves the firmware
unbuildable. This is a reconstruction of the exact version pinned by firmware tag
**`v2.1.0-rc.1`** (submodule commit `9b7d6ed`, "Bump action runtime to v1.3.2"), recovered from:

* the official `v2.1.0-rc.1` firmware image (ESP32 / Xtensa), which is authoritative for the
  firmware-only parts (FreeRTOS event serialization, driver instances, plugin getters), and
* the WASM build of the same runtime in [`@maustec/mt-runtimes@1.0.0`](https://www.npmjs.com/package/@maustec/mt-runtimes)
  (`wasm/mtp-core.core.wasm`, published the same day, with a function-name section).

### v1.3.3

On 2026-12-01 the firmware's `main` bumped the submodule to `b561bcb` ("Bump mt-actions to v1.3.3
(nothing changed, just documentation)"), and `@maustec/mt-runtimes@1.0.1` shipped the matching
runtime and core API descriptor. The evidence agrees with that commit message:

* The compiled runtime is unchanged. `wasm/mtp-core.wasm` in 1.0.1 is byte-identical to 1.0.0
  (sha256 `9dea924e…`, the fingerprint in upstream's "mtp-core runtime v1.3.3" PR). Only the jco
  JS glue was regenerated.
* The difference is the builtins' doc comments, which upstream's CI turns into
  `api/core/1.3.3.json`. Every builtin gained a description, and the `module` fields of `div` and
  `mod` no longer contain stray prose.

v1.3.3 here adds those doc comments to `src/mta_builtins.c`. It also adds a `--core` mode to
`scripts/gen_plugin_api.py` that generates the core descriptor, byte-identical to the published
`api/core/1.3.3.json`. The compiled code is identical to v1.3.2.

## How this fork differs from Maus-Tec's mt-actions

Tags `v1.3.2` and `v1.3.3` are faithful reconstructions: same behaviour, same compiled logic as
Maus-Tec's releases. Everything after them is this fork's own work, tagged **`v1.3.3-xb.N`**
(`xb` = this fork; `N` counts its releases on top of upstream 1.3.3). `MTA_VERSION` stays
`1.3.3`, because it names the plugin language and core API, which have not changed.
See [CHANGELOG.md](CHANGELOG.md) for each change.

**What stays the same**

* The plugin language, every builtin, the core API descriptor and the public header
  (`include/mt_actions.h`, comments only). Plugins built for Maus-Tec's runtime run unchanged.
* For any plugin that loads, behaviour is identical to the official runtime. CI replays every
  eom-plugins plugin and the edge-case suites against `@maustec/mt-runtimes` and diffs the full
  traces.
* Maus-Tec's own firmware builds against this fork without changes (checked with firmware
  `v2.1.0-rc.1` in CI and with `main` at `ff599b6`). The load arena is off unless a build asks for it.

**Where it deliberately differs**

| Area | Maus-Tec 1.3.3 | This fork |
| --- | --- | --- |
| Out of memory while loading | Loading carries on and can return a plugin with parts missing; a lost string takes the next string's id, so a name can point at the wrong function | The plugin is not loaded at all (`*out` is NULL, the firmware logs "Failed to load plugin") |
| A call with more than 255 arguments, or a list over 65,535 entries | The count wraps, a short array is allocated and written past its end (heap overflow) | The plugin is refused at load |
| Settings schema with inconsistent text sizes | Not applicable (kept as a cJSON copy) | Compact block, bounded and cross-checked; a mismatch refuses the load |
| String arguments of an event queued from inside a handler | Can name nothing, or a later string, by the time the event runs | Copied with the entry; the handler sees the string that was passed |
| BLE driver instances used from several tasks | Unguarded list; a disconnect can free an instance another task is using | List locked, instances pinned while in use; destroy waits for the last user, and a freed plugin releases its queued entries' pins |
| A plugin function that calls itself (directly or through others) | Nests until the stack overflows (on the device, a panic) | Actions nest at most `MTA_EXEC_DEPTH_MAX` (10) levels; past it the handler stops with one `cycle-detected` error |
| A handler that raises its own event again (on the EOM3000: `mode_set` calling `request_motor_control`) | Each queued event drains the queue again inside itself, one level deeper per event, until the stack overflows | Queued events run one after another, at most 16 per dispatch; the rest are dropped with one `cycle-detected` error |
| Plugins answering each other's event through the host (on the EOM3000: `mode_set` handlers calling `request_motor_control`, which sends `mode_set` to every plugin) | Each handler starts every other plugin's afresh, inside itself: 2 plugins run 612 handlers, 4 about 2 million, the stack growing with each | The host defers such a dispatch with `mta_defer_dispatch()`: it runs after the raising handler has returned (before the host's loop reaches the next plugin), one after another, at most 16 per outermost handler; the rest are dropped with one warning |
| BLE match names, display name, event names | Read through the string pool, which can move while a handler runs | Cached at load |
| Memory per loaded plugin | Re-entrant event queue inline (about 320 B); settings schema as a cJSON copy (about 350 to 450 B per field); one heap block per part | Queue made on first use; schema in one compact block (28 B per field plus its texts); optional load arena (`-DMTA_LOAD_ARENA=1`) with 500-byte chunks. Smart-lock 0.2.0: 27.0 KB to 21.2 KB loaded with the arena (23.8 KB without) |

The internal structures in `include/mt_actions_internal.h` differ from the shipped build. The
firmware only uses the public header, so this matters only to code that reaches into those
structures.

## Status

| Check | Result |
| --- | --- |
| Firmware `v2.1.0-rc.1` builds with this library | Yes |
| Behavior vs official runtime, all 10 eom-plugins (20 scenarios) | Identical traces |
| Behavior vs official runtime, edge-case suites (~230k trace lines) | Identical* |
| Firmware-only paths (event lock / re-entrant queue, driver instances and their lifetime, permissions, settings schema, load arena, load limits, nesting limit, deferred dispatch) | 144/144 host tests; 146/146 with `MTA_LOAD_ARENA=1` (`make -C test fwtest-arena`) |
| Machine code vs official image (98 functions) | 45 identical, ~82% mean similarity |
| Generated `plugin-api.json` vs published `api/edge-o-matic/eom3k/2.1.0-rc.1.json` | Byte-identical |
| Generated core descriptor (`gen_plugin_api.py --core`) vs published `api/core/1.3.3.json` | Byte-identical |
| On hardware (EOM3K, Lovense Hush via `drivers/lovense`, `features/hw-api-smoke-test`) | Working |

\* float→int overflow (e.g. `round(3e9)`) is undefined in C and differs by platform (the WASM build
yields INT_MIN, the ESP32 saturates to INT_MAX), so it is excluded from the suites.

## Layout

| Path | Contents |
| --- | --- |
| `include/mt_actions.h` | Public API used by the firmware |
| `include/mt_actions_internal.h` | Data structures. Actions, conditions, arguments and scopes have the layouts of the shipped runtime; the plugin, its string pool and its settings schema were changed to save memory |
| `src/mt_actions.c` | Plugin lifecycle, config-save hook, builtin registration |
| `src/mta_args.c` | `mta_read_args`, argument coercion, variadic iterator |
| `src/mta_builtins.c` | `eq neq gt lt gte lte set add sub inc dec strcmp strlen charat getbyte setbyte mul div mod round chr to_string concat get_config set_config` |
| `src/mta_driver.c` | Driver instances (one persistent scope per connected BLE device) |
| `src/mta_exec.c` | Interpreter, variable resolution, errors, host dispatch, event invocation |
| `src/mta_parse.c` | Plugin JSON loader, config schema, action and condition parsing |
| `src/mta_arena.c` | Load arena: what the loader builds comes from a few chunks instead of one heap block each (off unless built with `MTA_LOAD_ARENA=1`) |
| `src/mta_pool.c`, `mta_scope.c`, `mta_hash.c`, `mta_value.c` | String pool, scopes, accessors, return helpers |
| `scripts/gen_plugin_api.py` | PlatformIO post-build step that writes `plugin-api.json` and `.sha256`; `--core` describes the builtins |
| `.github/scripts/upstream_watch.py` | Upstream change detector run by the *Upstream watch* workflow |
| `test/` | Native test host, firmware-path tests, differential tests against the official runtime |

File names and function order follow the original: the WASM build preserves source order, and
the firmware's link order matches this alphabetical file list.

## Building the firmware with this library

### Prerequisites

* Git, Python **3.11** (what the upstream CI uses; very new Pythons break the ESP-IDF 4.4 tooling)
* About 2 GB of disk for PlatformIO's ESP-IDF 4.4.6 toolchain (downloaded on first build)
* **A checkout path without spaces.** ESP-IDF 4.4 refuses to build from paths containing spaces
  (for example `~/Documents/AI Projects/...`). Symlinks don't help, because PlatformIO resolves
  the real path.

### 1. Get the firmware at the matching tag

```sh
git clone https://github.com/MausTec/edge-o-matic-3000.git
cd edge-o-matic-3000
git checkout v2.1.0-rc.1
```

### 2. Point the `lib/mt-actions` submodule at this repository

```sh
git submodule set-url lib/mt-actions https://github.com/Xboarder56/mt-actions.git
git submodule set-branch --branch main lib/mt-actions
git submodule sync
git submodule update --init --recursive --remote lib/mt-actions
git submodule update --init --recursive        # the other submodules are still upstream
```

(To pin a release instead of tracking `main`, run `git -C lib/mt-actions checkout <tag>` and
commit the submodule change in your firmware fork. `v1.3.2` is what the `v2.1.0-rc.1` tag itself
pins, and `v1.3.3` compiles to the same code; both match Maus-Tec's runtime exactly. `main` and the
`v1.3.3-xb.N` tags carry this fork's fixes, described in
[How this fork differs](#how-this-fork-differs-from-maus-tecs-mt-actions).)

### 3. Build

```sh
python3.11 -m venv .venv
.venv/bin/pip install platformio
.venv/bin/pio run -e eom3k
```

Outputs, in `.pio/build/eom3k/`:

* `firmware.bin`: the application image (OTA / app partition)
* `bootloader.bin`, `partitions.bin`: only needed for a full flash
* `plugin-api.json`, `plugin-api.sha256`: host API descriptor generated by `scripts/gen_plugin_api.py`

The firmware embeds its version from `git describe` (`bin/pio/build_flags.py`). Building from a
detached checkout of the tag (as above) produces `2.1.0-rc.1+HEAD`, the same string as the official
release; building from a branch gives `2.1.0-rc.1` plus metadata.

### 4. Flash

With the device on USB:

```sh
.venv/bin/pio run -e eom3k -t upload          # app only
.venv/bin/pio run -e eom3k -t monitor         # serial console, 115200 baud
```

You can also install `firmware.bin` with the device's own update mechanism (SD card or OTA), the
same way as an official release.

### Installing plugins

Copy a plugin's `plugin.json` to the SD card as `/plugins/<name>/plugin.json` (or
`/plugins/<name>.json`). Per-plugin settings edited on the device are saved to
`/plugincfg/<name>.json`. Driver plugins (`"type": "ble_driver"`) attach automatically to BLE
devices whose advertised name matches their `match.ble_name` / `match.ble_name_prefix`.

## Running the tests

### Host tests (native, seconds)

Needs a C compiler and cJSON 1.7.15. ESP-IDF's copy or [upstream v1.7.15](https://github.com/DaveGamble/cJSON/tree/v1.7.15) both work.

```sh
make -C test CJSON_DIR=/path/to/cJSON                   # test/build/mta_host (trace replayer)
make -C test fwtest CJSON_DIR=/path/to/cJSON
test/build/fwtest /path/to/eom-plugins/drivers/lovense/plugin.json
```

```sh
make -C test streamtest streamtest-arena CJSON_DIR=/path/to/cJSON
test/build/streamtest /path/to/eom-plugins/*/*/dist/plugin.json     # and streamtest_arena
```

`streamtest` holds the part-by-part loader (`mta_load_plugin_stream()`) against the whole-tree
loader: the two plugins written out in full must be the same, for each file given, the file cut
at every length, 20,000 damaged copies of it (`-n` sets the number), and texts cJSON reads in
ways of its own. It also fails every allocation and every read of a load in turn and checks that
nothing is left allocated. It runs under ASan/UBSan.

`fwtest` exercises the paths that only exist on the device (per-plugin event lock and re-entrant
event queue, using a pthread FreeRTOS shim; driver instances; host-function permissions; missing
return detection; `to` captures). If `CJSON_DIR` is omitted, the Makefile uses
`~/.platformio/packages/framework-espidf/components/json/cJSON`.

### Differential test against the official runtime

Needs Node 20+, the official runtime package and the reference plugins:

```sh
mkdir -p /tmp/mtr && npm pack --pack-destination /tmp/mtr @maustec/mt-runtimes@1.0.1
tar xzf /tmp/mtr/maustec-mt-runtimes-1.0.1.tgz -C /tmp/mtr
git clone https://github.com/MausTec/eom-plugins.git /tmp/eom-plugins

# every reference plugin
python3 test/difftest.py --mta-host test/build/mta_host --runtimes /tmp/mtr/package \
    --work /tmp/mta-diff --plugins /tmp/eom-plugins

# edge-case suites (~160 single-action events, all builtins and error kinds)
python3 test/gen_atomic.py /tmp/mta-edge
python3 test/scenarios_edge.py /tmp/mta-edge
python3 test/difftest.py --mta-host test/build/mta_host --runtimes /tmp/mtr/package \
    --work /tmp/mta-edge /tmp/mta-edge/*.json
```

Each scenario is replayed through `test/mta_host.c` (this code) and `test/wasm_host.mjs` (the
official WASM runtime). The full traces are then diffed: every action enter/exit, condition, loop
iteration, host call with arguments, error message, return value and global variable.

`mta_host` also accepts `MTA_HOST_REGISTER=1` (route host calls through registered system
functions with the firmware's permissions instead of the unresolved-function handler). Build
`test/build/mta_host_rtos` and set `MTA_HOST_FIRMWARE_EVENTS=1` to also replay the firmware's
synchronous `mode_set` events on motor claim/release through the real event queue.

### Core API descriptor

```sh
python3 scripts/gen_plugin_api.py --core --out /tmp/core.json      # version from MTA_VERSION
diff /tmp/mtr/package/api/core/1.3.3.json /tmp/core.json
```

## Tracking upstream

The *Upstream watch* workflow (`.github/workflows/upstream-watch.yml`) runs every 6 hours and on
demand. It compares MausTec's current state against the pins in this repository:

| Check | Upstream | Pinned here |
| --- | --- | --- |
| `mt-runtimes-npm` | latest `@maustec/mt-runtimes` | `MT_RUNTIMES_VERSION` in `ci.yml` |
| `core-api` | `core` version marked current in mt-runtimes' `api/catalog.json`, and its fingerprint | `MTA_VERSION`; `core_api_fingerprint` in `.github/upstream-watch.json` |
| `firmware-release` | highest-versioned edge-o-matic-3000 release | `FIRMWARE_REF` in `ci.yml` |
| `firmware-submodule` | `lib/mt-actions` commit on the firmware's default branch | `.github/upstream-watch.json` |
| `eom-plugins` | eom-plugins default branch | `EOM_PLUGINS_REF` in `ci.yml`, or a head reviewed and deliberately not adopted (`eom_plugins_acknowledged_head`) |
| `mt-actions-repo` | whether `MausTec/mt-actions` is reachable again | (expected 404) |

The workflow keeps one issue per drifted check, labelled `upstream-watch`. When upstream moves
again it updates that issue, and once the pin matches it closes it. Closing an issue by hand marks
that value as handled. Run `python3 .github/scripts/upstream_watch.py` locally (needs an
authenticated `gh`) to print the same report without touching issues.

Scheduled workflows run only from the default branch. GitHub also disables them in public
repositories after 60 days without activity. If that happens, re-enable the workflow from the
Actions tab.

## Behavior notes

* **Event serialization.** Events for one plugin are serialized with a mutex. An event raised
  from inside a running handler on the same task (for example `mode_set` fired by
  `release_motor_control()`) is queued, up to 4 events with 4 args each, and runs right after the
  current handler. eom-plugins' `hw-api-smoke-test` trips over this: its queued `mode_set(0)`
  immediately undoes its own `lock_controls()`. The official firmware behaves the same way.
* **Plugin load memory.** `mta_load_plugin()` takes the whole `plugin.json` as a cJSON tree, so
  a large plugin needs several times its file size in free heap while loading (the text, then
  the tree). `mta_load_plugin_stream()` reads the text through a callback instead and parses one
  member at a time (one function or event at a time), which needs the plugin itself plus its
  largest part. Both give the same plugin: every part is still parsed by cJSON, and both run the
  same loading steps in the same order (`mta_parse.c`). The part-by-part loader is not part of
  the upstream runtime; it is this fork's own.
* **Comparison builtins.** `eq`, `gt` and the other comparisons set `_` and also return 0 (true)
  or 1 (false). A bare comparison used as a statement in a function body therefore ends that body
  when false, because a status of 1 is treated as `return`.

## Differences from the shipped build

* The official image links its own copy of cJSON 1.7.15 ahead of the project libraries. This
  build uses ESP-IDF's identical `json` component, so cJSON sits elsewhere in flash. There is no
  behavioral difference.
* `plugin-api.sha256` is the sha256 of the generated file. The `fingerprint` values in the
  mt-runtimes catalog are computed by Maus-Tec's (unpublished) publishing step.
* Some functions where the original duplicated code inline use shared helpers here. That affects
  instruction-level similarity only.

## License

MIT, as the original (see `LICENSE`). mt-actions was created by Mau Abata / Maus-Tec LLC.
This repository is an independent reconstruction and is not affiliated with Maus-Tec.
