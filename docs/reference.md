# rodecomp-plugins reference

Plugins for the decompiled Ragnarok Online client ([rodecomp](https://github.com/rodecomp/rodecomp)): a plugin
loader patched into the rebuilt exe, a host DLL that resolves plugin dependencies, an SDK, and plugins such as a
renderer for DirectX 12, OpenGL and Vulkan.

## Layout

| Path | What |
| --- | --- |
| `rodecomp/` | upstream decompilation (git submodule). Read-only here: never edit it. |
| `ThirdParty/reshade/` | [ReShade](https://github.com/crosire/reshade) (git submodule, BSD-3-Clause). Read-only here. `RenderLayer` compiles its per-API `reshade::api` implementations and its FX shader compiler into its DLL; ReShade itself (its injection, its overlay) is not used. Of its own submodules only `deps/d3d12`, `deps/utfcpp` and `deps/spirv` are needed. |
| `loader/RoLoaderEntry.cpp` | the plugin exe's entry point: loads `RoPluginHost.dll`, then starts the CRT. `scripts/plugin_exe.py` links it with rodecomp's objects, an export table and a fixed base. |
| `Plugins/Host/` | `RoPluginHost.dll`: reads manifests, resolves dependencies, loads plugins, writes `plugins/status.txt`. |
| `Plugins/SDK/` | `RoPlugin.h` (the `RoHostApi`, file formats) and `RoPluginDelayLoad.cpp` (compiled into every plugin). |
| `Plugins/<Category>/<Name>/` | one plugin: `plugin.toml` plus `*.cpp`. Every plugin is in a category. |
| `scripts/build.py` | builds the exe, the host and every plugin into `build/`, and installs them into a client. |
| `tools/plugin-manager/` | `ro-plugins`: plugin manager for an installed client, a GUI and a CLI (Rust; see its README). |
| `scripts/semver.py` | semver versions and npm-style ranges for the build (ported to the manager's core crate). |

## Graphics API

Enable `RendererCore` and whichever drivers you want: `RendererDX12`, `RendererOpenGL` (OpenGL 4.5 core)
and `RendererVulkan`. Only enabled drivers appear alongside DirectX 7 and 9 under **Settings > Graphics >
Graphics API**. Applying a different API restarts the client. The 32-bit client needs a graphics driver
with 32-bit support.

Upgrading from RendererDX12 2.2? Install the separate plugin for your selected API. `RendererCore` imports
the previous selection on first use. If the driver is disabled, missing or cannot start, the game uses
DirectX 9. Check `RoPluginHost.log` for the API that actually started.

`LiveResolution` and `VSync` work with all three plugin renderers. The separate render thread and
DirectX 12 command-list effects require DirectX 12. For the effects below, select DirectX 9 or 12.

### Comparing rendering performance

Enable **Accelerate world and sprite rendering** in `RendererCore` to try GPU geometry caching and sprite
batching. Restart the client. The optimization is off by default. Some visual plugins need individual draw
commands, and some scenes have no eligible geometry. Check the **Renderer** card on `PerfMonitor`'s page
(default `http://127.0.0.1:27190/`) for how many meshes and sprites actually take the accelerated path.
For DirectX 12 GPU timings, set `RENDERERDX12_GPUTIME=1` before launching.

To compare, keep the same map, camera, resolution, HUD and effects. Set `VSync` off and `SleepDelays`' game
loop delay to zero in **both** runs, let the map settle, and record a sample with the setting off and on:

```sh
python scripts/renderer_benchmark.py quiet-town --windows 5 > quiet-town.jsonl
```

The label describes the scene you set up; it doesn't move your character. Repeat with a rotating camera,
crowds, spell effects and an open inventory. Each JSON line includes the game update rate and the renderer's
latest one-second sample. Renderer windows and update windows are independent. Present requests can be queued
by a driver; they do not measure displayed frames. The 1% and 0.1% low update rates are reciprocals of the
99th and 99.9th percentile update durations. For 15,000 updates per second the average budget is 66.7 µs.

## Graphics effects

On renderers that support graphics effects, `GraphicsCore` shares the rendering hooks and the `/graphics` panel. It does not
change the picture by itself. Turn on the effects you want in RO Plugins. The panel saves live changes
to the corresponding plugin's settings file.

- `PostProcessing`: sharpening, bloom, vignette, tilt-shift and colour grading.
- `WeatherEffects`: weather presets, rain and snow. `EnhancedWater` reflects the active weather and sky.
- `SmoothMapAnimations` and `SmoothSprites`: GameControl groups both switches under **Graphics** (`GraphicsCore` in MCP), one for moving map objects and one for characters and monsters.
- `DeathGrayscale`: fade to grey on death, stay in colour, or always use grey.
- `RealTimeShadows`: use the map's own light or follow `DayNightCycle` when active.
- `DayNightCycle`: choose Real time or Fast cycle in the manager. `LitWindows` needs this cycle to light buildings at dusk.

Upgrading from `EnhancedGraphics`? Disable it before enabling `GraphicsCore` to avoid loading two sets
of rendering hooks. Copy any custom values from the old settings to their new plugins in the manager.

## Build

```sh
python scripts/build.py --toolchain <toolchain dir>                    # everything into build/
python scripts/build.py --no-exe ...                                   # reuse rodecomp/build/exe
python scripts/build.py --plugin RendererDX12 ...                      # one plugin and its dependencies
python scripts/build.py --install C:/Games/Ragnarok ...
python scripts/build.py --install <client> --exe-name Ragexe.plugins.exe ...
python scripts/build.py --strict ...                                   # fail when a used exe function changed (CI)
```

Two compilers, both as rodecomp pins them:

- **MSVC 14.29 (v142) + Windows SDK 10.0.19041**, for everything: `--toolchain <dir>` (or `RODECOMP_TOOLCHAIN`), a
  td-layout directory such as one from `td toolchain install`. Without it, `build.py` offers to install them with the
  Visual Studio Installer.
- **Visual C++ 2008 SP1 (VC9 x86)**, for the few rodecomp files the original game built with it: set
  `RODECOMP_VC90_TOOLCHAIN` to the kit's root (the folder with `VC/bin/cl.exe`, `VC/include` and `WinSDK/Include`;
  the "Visual C++ for Python 2.7" kit has this layout), or `runners.ragnarok-vc90.toolchainRoot` in rodecomp's
  `.td/config.json`. Its `cl.exe` must match `rodecomp/data/toolchain.lock.json`; a missing or different kit stops
  the exe build.

`--install` copies the patched exe (as `Ragexe.exe` by default), `RoPluginHost.dll`, `plugins/<Name>.dll/.pdb` and
`plugins/<Name>.toml` (merged with the installed copy, see below), and deletes a leftover `plugins/<Name>.plugin`.
The exe can have any file name: `--exe-name Ragexe.plugins.exe` installs it next to your own `Ragexe.exe`
without overwriting it. Plugins link `Ragexe.lib` with `/DELAYLOAD:Ragexe.exe`, and the SDK's
`RoPluginDelayLoad.cpp` has a delay-load hook (`__pfnDliNotifyHook2`) that binds that import to the running exe
(`GetModuleHandleA(nullptr)`) while the DLL loads, before `RoPlugin_Init`. Exe globals are absolute symbols at
their fixed address, so the exe name does not matter for them.

### Changed game functions (`relsig.lock`)

Plugins ship with the exe they were built against, so the check is at build time. Each plugin has a committed
`Plugins/<Category>/<Name>/relsig.lock`, written by `build.py` and never edited by hand: a header with the
`relsig-id` (compiler and flags), then `<decorated name> <relsig>` for every exe function the plugin uses (the exe
symbols it links against, its `ro::HookVirtual` targets, plus the decorated names it passes as string literals to `ro::HookNamed`, `Resolve` or
`GetProcAddress`), then `# source <hash>` (the plugin's sources and headers, the SDK's and its dependencies' headers)
and `@ <symbol> <relsig>` for every function the plugin compiles. A relsig (`scripts/relsig.py`) is the function's
machine code with relocated fields zeroed plus what each call/reference points at: comments and renamed locals don't
change it, logic, callees, strings and constants do.

Each build compares a plugin with its lock and prints one line per difference:

```
warning: Zoom: exe function changed since relsig.lock: ?InitializeCamera@CGameMode@@QAEXXZ (public: void __thiscall CGameMode::InitializeCamera(void))
warning: Zoom: exe function missing from the exe since relsig.lock: ?Old@@YAXXZ (void __cdecl Old(void))
warning: CaseInsensitiveSearch: compiles differently with its sources unchanged (a rodecomp header changed): ?Search@CashShopHook@?A@@QAEHXZ (...)
Zoom: now uses exe function ...                       (informational)
```

then rewrites the lock, so the change shows in `git diff` with the plugin. On a changed exe function, look at its
change in rodecomp and check the plugin's hooks and assumptions (arguments, struct offsets, what it replaces) still
hold. The third kind only fires when the plugin's sources hash as in the lock: its own code then changed because of a
rodecomp header (a message ID, enum value, field offset or inline function moved), which no exe function shows;
check what the named function takes from those headers. A lock from another toolchain or flags (another `relsig-id`)
is still compared, with a note saying so: a changed compiler or compile shape can change relsigs by itself, so a
warning then may only reflect the new code generation, but a real change is never hidden. `--strict` exits non-zero
on any of these warnings and leaves those locks as they were, so CI keeps
failing until someone rebuilds without it.

At run time, a plugin that imports an exe function the running exe does not export (built for another exe) is
`failed-load` with the reason `built for a different Ragexe.exe: missing <decorated name>`: the host checks the
DLL's delay imports before `LoadLibrary`, and logs every missing name.

## plugin.toml

One TOML file per plugin holds the manifest, the setting declarations and, once installed, the user's values
(full rules: `build/plugin-toml-spec.md`).

```toml
name = "MyEffects"
category = "Graphics"
version = "0.1.0"
description = "Extra Direct3D 12 effects."
conflicts = ["OtherEffects"]
libs = ["d3d12.lib"]

[dependencies]
RendererDX12 = "^1.1.0"

[settings.Strength]
type = "float"
label = "Effect strength"
description = "0 turns the effect off."
default = 0.5
min = 0.0
max = 1.0
```

- `name` equals the directory name, and is unique across categories.
- `category` is required and equals the parent directory name (`Plugins/<Category>/<Name>/`). A `plugin.toml`
  directly under `Plugins/` fails the build.
- `version` is semver: `MAJOR.MINOR.PATCH[-prerelease]`.
- `dependencies` map plugin names to npm-style ranges: `1.2.3`, `^1.2.3`, `~1.2`, `>=1.0.0 <2.0.0`, `*`, `a || b`.
  The build fails on a missing, out-of-range or cyclic dependency and builds in dependency order.
- `conflicts` (optional) lists plugins that must not run with this one, e.g. two camera-angle presets. One side
  listing it is enough.
- `libs` are extra import libraries. Any `*.rc` in the plugin directory is compiled with rc.exe (the toolchain's,
  else the newest installed Windows Kits x86 one) and its `.res` is linked into the DLL, e.g. an icon.
- `[vendor]` (optional, build only) compiles third-party code from a `ThirdParty/` submodule into the plugin's DLL.
  Paths are relative to the repository root: `sources` (compiled with the plugin's flags), `includes` (`/I` for the
  plugin's own sources and the vendored ones, in this order, before the toolchain's headers), `defines` (`/D` for
  both) and `std` (`"c++17"` when the vendored sources do not build as the exe's C++20). Vendored code is pinned by
  its submodule commit, so it is left out of `relsig.lock`; it cannot use exe functions or globals. The sources
  compile in parallel into one static library, linked whole, and cached in `%LOCALAPPDATA%\rodecomp-plugins\vendor`
  (or `RO_VENDOR_CACHE`): any later build, in another `--out` directory or checkout, reuses it while the toolchain,
  flags, sources and the headers they include are unchanged. Delete that folder to force a rebuild.
- `rust = "<dir>"` (optional) links a Rust static library into the DLL: the build runs `cargo build --release
  --locked --target i686-pc-windows-msvc` on the plugin's `<dir>/Cargo.toml` (target directory `build/cargo`) and
  links the crate's `.lib`. The crate commits its `Cargo.lock`, uses `panic = "abort"` and exports `extern "C"`
  functions; the system libraries Rust needs go in `libs`. Like vendored code it is left out of `relsig.lock`.
- `[settings.<Key>]` tables declare user settings, in display order. `type` is `bool`, `int` (optional `min`,
  `max`), `float` (optional `min`, `max`, `step`), `string`, `path` (optional `kind = "file" | "directory"`,
  `filter = ["*.ico"]`; relative to the client folder), `enum` (required `values`, optional `choices`) or `list`
  (required `of = "string" | "path" | "int"`). `default` is required and must be valid; `label`, `description` and
  `when` are optional. Any other key fails the build. The source never has `value` keys.
- An enum's `values` are what is stored. Its optional `[settings.<Key>.choices]` table gives a value the text players
  see: `<value> = { label = "…", description = "…" }`, both optional. Every key must be one of `values`; a value
  without an entry shows its raw name. The manager lists every choice with its label and description, so put what
  each value does in its choice and keep the setting's `description` to context:

  ```toml
  [settings.Source]
  type = "enum"
  label = "Archives from"
  values = ["DataIni", "List", "DataGrf"]
  default = "DataIni"
  [settings.Source.choices]
  DataIni = { label = "DATA.INI", description = "The archives listed under [Data] in DATA.INI." }
  List = { label = "My list", description = "The archives in GRF archives below." }
  DataGrf = { label = "data.grf only", description = "Only data.grf, like the original game." }
  ```
- `when` (optional) makes a setting apply only for some values of an enum setting of the same plugin:
  `when = { Source = "List" }` or `when = { Mode = ["Beep", "Icon"] }`. Exactly one key, naming another enum
  setting; every listed value must be one of its `values` (the build and the manager check this, the host the
  shape). The manager hides the setting while the enum holds another value and shows it right after that enum, so
  its description needs no "With X:" prefix. The plugin must ignore it then; its stored `value` is kept.

The build writes `build/plugins/<Name>.toml`, the same file with every range normalised to comparator sets
(`RendererDX12 = ">=1.1.0 <2.0.0-0"`). The user sets a setting by adding `value = ...` under its `[settings.<Key>]`
in the installed `<client>/plugins/<Name>.toml` (or through the plugin manager). `--install` (and the manager's
install) merge: the new file is the build's, plus each old `value` that is valid under the new declaration; values
whose setting is gone or no longer validates are dropped and printed. build.py regenerates the file, so comments in
it are lost.

At start the host reads every `plugins/*.toml` and refuses a DLL with no valid `.toml` (unparsable TOML, an unknown
key, a missing `name`/`category`/`version`, a bad range or setting declaration, or `name` not the file stem), logging
the reason. An invalid `value` (wrong type, out of `min`/`max`, not in `values`, an ill-typed list element) is logged
once as `<Name>: setting <Key>: <why>, using the default` and the default is used. It disables a plugin whose
dependency is missing, out of range, in a cycle, disabled or turned off, logs why to `RoPluginHost.log`, then loads
the rest in dependency order. Two enabled plugins in conflict: the one first by name loads, the other is `disabled`
with `conflicts with X`, and its dependents with it. A plugin turned off in `disabled.txt` conflicts with nothing.

## Plugin manager

`<client>/plugins/disabled.txt` holds one plugin name per line, with `#` comments. A listed plugin is `off` and is
not loaded. Its dependents are `disabled` with the reason `needs X, which is turned off`.

A launcher can choose the plugin set of one run without editing any file, through the game's environment (names
separated by commas, semicolons or spaces, case-insensitive). They apply on top of `disabled.txt`, in this order:

| Variable | Effect |
|---|---|
| `RO_PLUGINS_ONLY` | Only the listed plugins run; every other one is `off` (`not in RO_PLUGINS_ONLY`). List their dependencies too. |
| `RO_PLUGINS_ON` | The listed plugins run even if `disabled.txt` lists them. |
| `RO_PLUGINS_OFF` | The listed plugins are `off` (`turned off by RO_PLUGINS_OFF`). |

`RoPluginHost.log` notes when any is set. Benchmarks and tests use them to run a fixed set beside the user's own.

`<client>/plugins/status.txt` is written by the host atomically (a temp file, then `MoveFileEx`) after the load
pass and after every `RoPlugin_Init`. It is tab-separated:

```
RoPluginHost  1.4.0  api 6  pid 52768  started 2026-11-15T21:57:25  exe Ragexe.exe
RendererDX12  1.1.0  loaded        <reason>
MyEffects     0.1.0  loaded        <reason>  RendererDX12=1.1.0
```

The state is one of `loaded`, `disabled`, `failed-init`, `failed-load`, `refused` (no manifest), `off` (in
disabled.txt) or `pending` (not initialised yet). The reason uses the same wording as the log. Plugins can read the
same text in game through `RoHostApi::PluginStatus` (API v3).

`ro-plugins` (in `tools/plugin-manager/`, details in its [README](../tools/plugin-manager/README.md)) is one binary:
without a command it opens the window, with one it is the CLI.

```sh
cd tools/plugin-manager
cargo run --release -p ro-plugins                       # the GUI
cargo run --release -p ro-plugins -- list               # the CLI
target/release/ro-plugins list|info|enable|disable|install|uninstall [--client DIR] [--build DIR] [--force]
```

`--client DIR` defaults to `C:/Games/Ragnarok`; `--build DIR` defaults to `<repo>/build`
(its `plugins/` directory, the scripts/build.py output).

| Command | Does |
| --- | --- |
| `list` | Shows each plugin's name, version, dependencies, the state recorded in status.txt, and the state predicted offline with the host's own resolution rules. Flags a mismatch, and says whether status.txt is live or stale (files changed since it was written, or the game exited). |
| `info NAME` | Shows the manifest, files, dependents, disabled.txt entry, the recorded and predicted state with the reason, and the resolved dependency versions. |
| `disable NAME` | Adds NAME to disabled.txt and warns about the dependents that will be disabled. |
| `enable NAME` | Removes NAME and the dependencies it needs from disabled.txt. |
| `install [NAME...]` | Copies from the build output and also installs missing dependencies. Refuses an unsatisfied dependency unless `--force`. |
| `uninstall NAME` | Removes the .dll, .pdb and .toml files (and a leftover .plugin). Refuses when other plugins depend on NAME; `--force` lists them and removes them too. |
| `setup` / `update` / `restore` | Make an exe without the plugin loader use the plugin build (`<stem>.original.exe` keeps the original), refresh exe + host + plugins from the build, or put the original back. Elevates through UAC only when the folder isn't writable. See the manager's README. |

Mutating commands refuse while the game runs from the client dir. That means any process whose image is in that
folder and is the exe named in status.txt or any `*.exe`, because the game holds the DLLs and reads disabled.txt
only at start. Exit codes: `0` ok, `1` refused or failed, `2` usage error, `3` game running.

```
$ ro-plugins list
host 1.4.0, api 6, exe Ragexe.exe, pid 32060, started 2026-11-15T21:58:00
status.txt: live: written by Ragexe.exe pid 32060, still running
NAME          VERSION  DEPENDS                        RECORDED  PREDICTED  REASON
MyEffects     0.1.0    RendererDX12 >=1.1.0 <2.0.0-0  disabled  disabled   needs RendererDX12, which is turned off
RendererDX12  1.1.0    -                              off       off        turned off in plugins\disabled.txt
```

### Languages of the manager

The window speaks English (`en`), Spanish (`es`), Brazilian Portuguese (`pt-BR`) and European Portuguese (`pt-PT`);
the CLI stays in English (scripts read its output).

- **Choice:** the first start follows the Windows display language (`GetUserPreferredUILanguages`, else the regional
  format's locale) when it is one of the four, else English; Portuguese outside Brazil reads as `pt-PT`. The gear
  menu's **Language** stores a pick (`language` in eframe storage) that wins from then on; "System language" clears
  it. `RO_PLUGINS_SYSTEM_LOCALE=es-ES` stands in for the system's language, to try one.
- **The window's texts:** `tools/plugin-manager/crates/ro-plugins/lang/<code>.lang`, embedded in the binary: one
  `key=value` per line, `#` comments, `\n` for a line break, `{name}` placeholders, `.one` / `.other` plurals. Code
  reads them only through `t!("key")`, `t!("key", name = value)` and `tn!("key", count)` (`key!` marks a key kept to
  be shown later). A key missing from a language falls back to English, then to the key. The tests check that the
  four files share keys and placeholders, that every key the code names exists and every key is used.
- **The plugins' own texts** (plugin.toml descriptions, setting and choice labels and descriptions) are in
  `lang/plugins/<code>.lang`. `lang/plugins/en.lang` is a snapshot of the English they translate, written by
  `python scripts/plugin_texts.py`; a translation shows only while the plugin's English equals the snapshot's, so a
  changed text shows its new English, never an outdated translation. After changing plugin texts, run the script: it
  rewrites the snapshot and drops the outdated translations, listing what is left to translate; `--check` only says
  whether the snapshot is current.
- **Core messages:** `ro-plugins-core` gives what the window shows as data (`Refused::reason` / `ops::Reason`,
  `PlanProblem`, `settings::ValueError`, `status::Note`, `profile::Skipped`), with `Display` and `Refused::message`
  printing the CLI's English as before; the elevated run carries a refusal's reason in its result file. Paths, the
  operating system's error text, TOML parser messages and plugin.toml declaration errors stay as given.
- **A new language:** a `lang/<code>.lang` with every key of `en.lang` and a `lang/plugins/<code>.lang`, then a
  `Lang` variant in `i18n.rs` (its code, its own name, its files and the locales that map to it).

## GameControl extensions

Enable GameControl only on a test client. Enter a map, press Pause/Break, and select a page. Click a section
heading to fold it. **Save settings** and **Restore** apply only to their section. Use `/graphics` to save
Graphics previews, including weather and overall water strength. MCP still uses the original extension IDs.
A separate plugin window is never required to read data through MCP.

Plugins can export `RO_PLUGIN_EXPORT const wchar_t* GameControl_PageV1()` returning a shared page title
(e.g. `L"Vegetation"`) or `L"Interface/Chat"` to group across categories. Otherwise the manifest category
and panel title are used. Registry panels may export `GameControl_ControlOwnerV1(unsigned index)` returning
the contributing plugin name, paired with `GameControl_RestoreControlV1(unsigned index)` for scoped resets.
Each control appears once. Page names do not affect MCP property paths.
`game_describe` includes the player-facing `page` for each property. Colour grade and weather choices
blend from the current picture, including when a second preset is selected during a transition.

Opening **Video recorder** shows a draggable toolbar above the recording area. It stays available when you hide
GameControl. Hover over a button for a short explanation. **Open Folder** beside the status bar opens the video directory.
The outline is yellow when idle and red while recording. The game window is the default area. The rectangle next
to Record clears the previous crop so you can draw a new one. To adjust an existing crop instead, use **Select
recording area** in GameControl. Choose **Apply** or **Cancel**. The X on the outline restores full screen.

Use the timer arrow to select a delay of 1–5 seconds. Click the timer to switch the delay off or back on. Click
Record to start. During recording, Pause and Resume control both tracks. Click the red square to stop and save
the clip, even while paused. During a countdown it stops the timer instead. A crossed-out speaker or pointer means
that source is excluded. The speaker toggles game audio before recording (on by default,
requires Windows build 20348 or later). It never records the microphone or the desktop mix. The pointer button
controls whether the game cursor appears in the clip; when off, a Windows pointer stays visible to the player.

In Scene Inspector drag the hierarchy scrollbar to browse models,
click a texture for a preview, or toggle vertices and triangle edges independently on the selected model.

GameControl 2 replaces `game_panels`, `game_panel_set` and plugin-specific tool registrations. Reconnect MCP
after upgrading. Upgrade MapDebug to 3 and VideoRecorder to 2 with it. Core gameplay tools are unchanged.
Use `game_extensions {}` to find loaded plugin IDs and `game_describe {"extension":"MapDebug"}` to discover
property names, actions, datasets, fields and parameter types. Use the returned IDs, not translated labels.

```text
game_invoke {"extension":"MapDebug","action":"open_explorer","arguments":{"page":"models"}}
game_get    {"extension":"MapDebug","path":"explorer"}
game_get    {"extension":"CustomUI"}
game_set    {"extension":"CustomUI","values":{"size":110,"opacity":90},"save":false}
game_query  {"extension":"MapDebug","dataset":"models","filter":{"file":{"contains":"palm"}},"fields":["index","name","file"],"sort":"index","offset":0,"limit":25}
game_get    {"extension":"MapDebug","path":"models/142"}
game_invoke {"extension":"MapDebug","action":"select_model","arguments":{"index":142}}
game_invoke {"extension":"VideoRecorder","action":"start","arguments":{"x":320,"y":180,"width":1280,"height":720}}
game_wait   {"until":"property","extension":"VideoRecorder","path":"status.frames","operator":">=","value":60}
game_invoke {"extension":"VideoRecorder","action":"stop"}
game_wait   {"until":"property","extension":"VideoRecorder","path":"status.state","equals":"idle"}
game_query  {"extension":"PerfMonitor","dataset":"flamegraph","arguments":{"seconds":10},"sort":"samples","descending":true}
```

Queries return `items`, `offset` and the filtered `total`. Pages default to 50 rows (maximum 256). Use `search`
for free text or combine field comparisons in `filter`. Live datasets can change between calls. Use `game_set`
with `values:{}` and `save:true` to persist current settings without editing them. Batch inputs are validated
before applying controls; plugin side effects are not transactions. Wait on a scalar property or status path,
not a dataset, to avoid rebuilding a table each frame.

For plugin authors: the V1 panel getter remains the single declaration for generated property editors and
simple actions. Existing panels are exposed automatically. For structured status, actions with arguments or
datasets, export `GameControl_GetExtensionV2` from the plugin (see `Plugins/System/GameControl/ExtensionApi.h`).
Use stable local IDs, not MCP tool names. Descriptors must live for the process lifetime. Callbacks run on the
game thread; return UTF-8 JSON, never pointers to game objects or C++ containers. Dataset callbacks return an
array of named records; GameControl handles filtering, ordering, projection and paging. An optional `index`
parameter can return one detailed record for `game_get`. Avoid blocking calls, especially in status callbacks.

## Writing a plugin

1. Create `Plugins/<Category>/<Name>/plugin.toml` and one or more `.cpp` files. Include `RoPlugin.h` and any `rodecomp/Source`
   headers: exe functions and globals are callable as if they were your own (`Ragexe.lib` + `RagexeGlobals.obj`).
2. Export the entry point:

   ```cpp
   RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
     return host->Replace(ro::Address(&RenderSystemHolder::Initialize),
                          ro::Address(&RenderSystemHolderDX12::Initialize), "RendererDX12");
   }
   ```

   It runs from the exe's entry point, before the CRT and the exe's static constructors. Install replacements
   there and touch no exe global. Returning `false` disables the plugin and its dependents.
3. `RoHostApi` (check `host->version` before using a field added later):
   - `Hook(target, detour, &original, plugin)` (v4) chains `detour` in front of an exe function. Several plugins
     may hook one function: the last one hooked (load order) runs first, and each calls `original` to continue
     to the previous detour and finally the original code. A detour that skips `original` skips everything behind
     it. The host builds the trampoline with [MinHook](../Plugins/Host/minhook/VERSION.txt) and patches the exe once
     per function. Prefer it to `Replace`.
     In C++ use the typed helpers of `RoPlugin.h`, which stop compiling when rodecomp changes a hooked signature:
     ```cpp
     void (CGameMode::*g_original)();
     struct CameraHook : CGameMode { void InitializeCamera() { (this->*g_original)(); /* then adjust the camera */ } };
     ro::Hook(host, &CGameMode::InitializeCamera, &CameraHook::InitializeCamera, g_original, "Zoom");
     ```
     `ro::HookVirtual<&Class::Virtual>(host, detour, original, plugin)` does the same for a virtual function: the
     build resolves `&Class::Virtual` through `Class`'s vtable in the exe and links the function's address into the
     plugin. `ro::HookNamed` takes a decorated name instead, for a constructor.
   - `HookSystem(module, function, detour, &original, plugin)` (v5, typed as `ro::HookSystem`) hooks a function a
     system DLL exports. It is the exception, for behaviour the exe inlines where no exe hook reaches it (e.g.
     `AllowMultipleInstances` on `kernel32!CreateMutexA`); it sees every caller, so the detour filters.
   - `Replace(target, replacement, plugin)` patches an exe function with a jmp; the original never runs. Both
     refuse a function shared by `/OPT:ICF` or too small to patch, and a function can be replaced once or hooked,
     not both.
   - `Resolve(decorated)` returns the address of an exe symbol by its map name.
   - `Log` writes to the log; `PluginVersion(name)` (v2) returns the version of a loaded plugin; `PluginStatus()`
     (v3) returns the status.txt text.
   - `SettingBool`, `SettingInt`, `SettingFloat`, `SettingString`, `SettingCount`, `SettingItem`, `SettingItemInt`
     (v6) return a setting of `plugins/<plugin>.toml` (`value`, else `default`), read before any plugin loads, so
     they work in `RoPlugin_Init`; strings stay valid for the process. `SettingString` serves string, enum and path
     (absolute); `SettingCount`/`SettingItem`/`SettingItemInt` serve lists. Text is UTF-8. A wrong key or type logs and
     returns the zero value (`""` for text). E.g. `WindowFrame` reads `host->SettingString(kName, "Title")` after
     checking `host->version >= 6`.
   - `SettingPath`, `SettingPathItem` (v7) return a path setting, or an item of a list of paths, as an absolute
     UTF-16 path. Open files with it through the W APIs (`LoadLibraryExW`, `LoadImageW`) so any folder name works;
     the UTF-8 form from `SettingString`/`SettingItem` is for logs.
4. Depend on another plugin's API. A plugin `MyEffects` declares `RendererDX12 = "^1.1.0"` and includes
   `RendererDX12Api.h`. The build compiles RendererDX12 with `RENDERERDX12_EXPORTS`, so its `RENDERERDX12_API`
   functions are `dllexport`. MyEffects gets `/I Plugins/RendererDX12` and links `RendererDX12.lib`, so it calls
   `RendererDX12_AddFrameCallback(Draw, nullptr)` directly to draw each frame on the scene. At run time the host
   loads RendererDX12 first and skips MyEffects if RendererDX12 is not loaded.
