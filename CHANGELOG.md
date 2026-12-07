# Changelog

All notable changes to this fork of mt-actions. Tags `v1.3.2` and `v1.3.3` reconstruct Maus-Tec's
releases; `v1.3.3-xb.N` are this fork's releases on top of upstream 1.3.3. `MTA_VERSION` stays
`1.3.3` while the plugin language and core API are unchanged. The README section
[How this fork differs](README.md#how-this-fork-differs-from-maus-tecs-mt-actions) summarises the
differences from Maus-Tec's runtime.

## [Unreleased]

### Fixed
- Builds for ESP-IDF 6.1 (and 5.x): the three `int32_t` values printed with `%d` use `PRId32`.
  The IDF 5+ toolchains make `int32_t` a `long` and treat the format warning as an error; on
  IDF 4.4 `PRId32` is still `%d`, so the 4.4 build is unchanged. CI gains an IDF 6.1 link test
  (`test/idf61`, PlatformIO `espressif32 @ 9.0.0`, ESP-IDF 6.1.1); an IDF 6 firmware takes cJSON from the
  component registry (`espressif/cjson`), as `test/idf61/src/idf_component.yml` does.

### Added
- `mta_load_plugin_stream()`: loads a plugin a part at a time (one function or event at a time)
  from a file or memory through a read callback, so the load holds the plugin plus its largest part
  instead of the whole parsed file (about 3.7 times its size). It builds the same plugin as
  `mta_load_plugin()`, which is unchanged for callers; texts it does not take (not an object,
  malformed, too deep) are reported for the caller to load the old way. `test/stream_test.c` holds
  the two loaders against each other (every cut length, damaged texts, every allocation and read
  failing; ASan/UBSan) and runs in CI. Used by the EOM3000 community firmware 2.1.1 for plugins
  installed over the network.

- `mta_defer_dispatch()`: for host code that sends one event to many plugins. Called from inside
  a handler, such a dispatch (on the EOM3000: `request_motor_control` sets the output mode, which
  sends `mode_set` to every plugin) ran the other plugins' handlers inside it, each starting every
  other afresh: two plugins whose `mode_set` handlers call `request_motor_control` ran 612
  handlers, four about two million, the stack growing with each (the per-plugin limits above
  count one plugin only). It is now kept, on the task that raised it, and made once that task's
  outermost handler has returned, before the host's loop goes on to its next plugin: that plugin
  still sees the event before its own handler runs, as when the dispatch was made at once. Kept
  dispatches run one after another, at most `MTA_DEFERRED_BUDGET` (16) per outermost handler (so
  about n × (1 + 16 n) handler runs for n plugins answering each other); the rest are dropped
  with one warning naming the plugin whose handler started it (a full list drops the newest).
  `mta_driver_instance_dispatch_all()` behaves the same. Task-local: 16 bytes on every task, and
  a 360-byte list while one waits.

### Fixed
- A plugin function that called itself, directly or through others, nested until the task's
  stack overflowed (on the device: a panic, with the motor possibly running). Actions now nest at
  most `MTA_EXEC_DEPTH_MAX` (10) levels per plugin, counting every action, if / while / unless
  block and function call: the depth limits the stack used (208 bytes a level on the ESP32), which
  a limit on calls alone would not, as one function body can nest about seven levels by itself.
  Past the limit nothing more of the plugin runs until its outermost action returns; then one
  `cycle-detected` error is raised and the handler fails. The deepest known plugin, smart-lock
  0.2.0, nests 7 levels. The firmware may set its own limit with `-DMTA_EXEC_DEPTH_MAX=n`.
- Events queued from inside a handler each drained the queue again when they ran, so a handler
  that raised its own event nested one level deeper per event until the stack overflowed. On the
  EOM3000 a `mode_set` handler calling `request_motor_control` does that: the call sets the output
  mode, which sends `mode_set` again. Queued events now run one after another from the dispatch
  that ran the first handler, at most `MTA_PENDING_EVENTS_BUDGET` (16) of them; the entries still
  queued after that are dropped with one `cycle-detected` error.
- A full re-entrant event queue logged one warning for every event dropped (at 115200 baud, a
  handler raising events in a loop spent most of its time logging). Now the first is logged, and
  the rest as one count when the queue is next drained.
- `MTA_EXEC_DEPTH_MAX` is checked at compile time to fit the 8-bit depth counter (1 to 254).

## [v1.3.3-xb.1] - 2026-12-04

First release of this fork's own changes. Plugins behave as with Maus-Tec's runtime (CI diffs
full traces against `@maustec/mt-runtimes` 1.0.1); the public header changed in comments only, and
Maus-Tec's firmware builds against it unchanged.

### Fixed
- A call with more than 255 arguments overflowed its argument array on the heap at load. Such a
  plugin is now refused; action lists, functions and events over 65,535 entries likewise (6bb81fd).
- When memory ran out during a load, the loader returned a plugin with parts missing, where a lost
  string could take another string's id. A plugin that cannot be loaded completely is now not
  loaded (22d7450). Also fixes a NULL write when the string pool's first array could not be
  allocated.
- An event queued from inside a running handler lost its run-time string arguments, or saw a later
  string instead. Queue entries now carry copies of them (3b6fa47).
- BLE driver instances: the instance list is locked, and instances are pinned while a dispatch or
  walk uses them, so a disconnect on another task can no longer free one in use. A slow handler no
  longer blocks dispatches to other drivers (1ec88a5, 43468c7, 6382714).
- A queued event's instance pin lives in its queue entry, so whichever task runs the entry holds
  it. A plugin freed with entries still queued releases their pins, so a later destroy cannot wait
  forever (6382714, 069125b).
- BLE match names, the display name and event names are cached at load. They were read through
  the string pool, which can move while a handler runs on another task (60e0df2, 6382714).
- Settings schema load: the two passes are cross-checked and the second is bounded by the first,
  so a mismatch refuses the load instead of writing past the block (4cbf0fb, c031659).

### Changed
- The re-entrant event queue is allocated on first use instead of inline: 316 bytes less per
  loaded plugin (5b5f568).
- The settings schema is kept in one compact block (28 bytes per field plus its texts) instead of
  a cJSON copy. Lookups and defaults behave as before (d9d24ff).
- Optional load arena: with `-DMTA_LOAD_ARENA=1` a plugin loads into 500-byte chunks freed
  together, instead of hundreds of small heap blocks. Off by default (57818f9, 448a507).
- Measured with a model of the ESP32 heap: smart-lock 0.2.0 loaded takes 27.0 KB with 1.3.3,
  23.8 KB with this release, and 21.2 KB with the arena on.
- The "plugin not loaded" log line now says "out of memory or over a limit".

### Tests
- Firmware-path host tests 134/134, and 136/136 with the arena; both run in CI under ASan/UBSan.

## [v1.3.3] - 2026-12-02

Reconstruction of Maus-Tec's v1.3.3 (firmware submodule `b561bcb`, "nothing changed, just
documentation"). The compiled code is the same as v1.3.2.

### Added
- Doc comments on every builtin, matching the published `api/core/1.3.3.json`.
- `gen_plugin_api.py --core`, which generates the core descriptor byte-identical to the published
  one; `@variadic` and upstream's tag-continuation rule.
- Upstream watch workflow: tracks npm, mt-runtimes, the firmware, eom-plugins and
  `MausTec/mt-actions`, one issue per drift (6e3418e).

### Fixed
- `gen_plugin_api.py` also scans event registrations in the firmware's actions directory (e261e17).
- Test host: free a captured string result; CI actions updated (70c10a0).

## [v1.3.2] - 2026-11-23

Reconstruction of Maus-Tec's runtime as pinned by firmware `v2.1.0-rc.1` (submodule `9b7d6ed`),
recovered from the official firmware image and the WASM build in `@maustec/mt-runtimes` 1.0.0.
Includes the `plugin-api.json` generator, a native test host, firmware-path tests and differential
tests against the official runtime.

[Unreleased]: https://github.com/Xboarder56/mt-actions/compare/v1.3.3-xb.1...HEAD
[v1.3.3-xb.1]: https://github.com/Xboarder56/mt-actions/compare/v1.3.3...v1.3.3-xb.1
[v1.3.3]: https://github.com/Xboarder56/mt-actions/compare/v1.3.2...v1.3.3
[v1.3.2]: https://github.com/Xboarder56/mt-actions/releases/tag/v1.3.2
