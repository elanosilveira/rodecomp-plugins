# Writing your first plugins

A step-by-step guide. Each step adds **one** new idea, with a picture and a real plugin from this repository you
can open next to it. Start at step 1, even if you know C++: the steps build on each other.

You need: some C++ (functions, structs, `if`), the repository checked out, and a Ragnarok client folder to test in.
For the full list of options and file formats, see [reference.md](reference.md). This page only teaches.

---

## Step 1. The big picture

![Three pieces work together](images/writing-plugins/01-big-picture.png)

- **The game** (`Ragexe.exe`) is Gravity's client, rebuilt from the `rodecomp/` folder. You never edit it.
- **The host** (`RoPluginHost.dll`) starts first. It finds the plugins, checks them, and loads them.
- **Your plugin** is a small DLL. It changes one behaviour of the game while the game runs.

That's the whole idea: **you don't change the game's files; you change what the game does while it runs.**

---

## Step 2. What a plugin is made of

![A plugin is a folder with two files](images/writing-plugins/02-plugin-folder.png)

A plugin is one folder, `Plugins/<Category>/<Name>/`, with two files:

- **`plugin.toml`**: the ID card. Its name, its category, its version, and one sentence that players read.
- **`Plugin.cpp`**: the code.

Here is the smallest plugin in the repository, [BerserkChat](../Plugins/Interface/BerserkChat). Its ID card:

```toml
name = "BerserkChat"
category = "Interface"
version = "1.0.0"
description = "Lets you chat on every channel while Berserk is active; only the client-side block is removed, the server may still drop the message."
```

Rules: `name` is the folder's name, `category` is the parent folder's name. Categories are Audio, Camera, Character,
Chat, Data, Graphics, Interface, Login, Network, System and Window.

---

## Step 3. When your code runs

![When does your code run?](images/writing-plugins/03-startup-timeline.png)

Your plugin has two kinds of code, and they run at very different moments:

1. **`RoPlugin_Init`** runs **once**, very early, before the game has built anything. At that moment there is no
   player, no map, no window. So in `RoPlugin_Init` you only:
   - read your settings,
   - connect your hooks (step 4),
   - write a line to the log if you want.
2. **Your detours** (step 4) run **later, while you play**, each time the game calls them. There, everything exists:
   use it freely.

> If you remember one rule from this page: **never use the game's things inside `RoPlugin_Init`.**

---

## Step 4. What a hook is

![A hook is a detour on the road](images/writing-plugins/04-hook-detour.png)

The game is made of functions that call each other. A **hook** puts *your* function in front of one of the game's
functions. From then on, every time the game calls that function, **your function runs instead**.

Your function is called a **detour**. The game's function is called the **original**. Inside your detour, you
choose:

- call the original (the game does its normal job), or not,
- do something before it, after it, or instead of it.

Everything in this guide is just different ways of making that choice.

---

## Step 5. Your first plugin: chat while Berserk is on

![Chat while Berserk is on](images/writing-plugins/05-fixed-answer.png)

**The goal:** in the normal game, you can't chat while your character is in Berserk. We want chat to always work.

**How the game does it:** before sending a chat line, the game asks `CSession::IsBerserkActive()`. If the answer is
"yes", the line is blocked.

**What the plugin does:** it hooks that question and always answers "no". The game's own function never runs, so the
chat is never blocked:

```cpp
#include "RoPlugin.h"
#include "Client/Session/Session.h"

namespace {
  constexpr const char* kName = "BerserkChat";

  int (CSession::*g_original)() const;          // the note (see the picture below)

  struct SessionHook : CSession {               // your detour lives here
    int IsBerserkActive() const {
      return 0;                                 // "no", always
    }
  };
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  return ro::Hook(host, &CSession::IsBerserkActive, &SessionHook::IsBerserkActive, g_original, kName);
}
```

This is the full plugin: about twenty lines. Now let's see how its pieces connect.

---

## Step 6. How a hook is wired

![How a hook is wired](images/writing-plugins/06-hook-pieces.png)

Follow the arrows:

- **Before**, the game called its own function directly (grey dashed arrow).
- **`ro::Hook(...)`**, in `RoPlugin_Init`, changes that once and for all: the call now **comes to your function**
  (arrow 1).
- It also fills in **`g_original`**, a note that says where the real function is. If your detour wants the game's
  normal behaviour, it reads that note to call the real one (arrow 2). BerserkChat never does: it skips the game's function.

Three things to copy every time:

| Piece | Looks like | Why |
| --- | --- | --- |
| The note | `int (CSession::*g_original)() const;` | the same shape as the game's function |
| The detour | a function inside `struct Something : CSession { ... }` | it is "part of" the game class, so it can use `this` |
| The connection | `ro::Hook(host, &Game::Fn, &Yours::Fn, g_original, kName)` | done once, in `RoPlugin_Init` |

If your function's parameters or return type don't match the game's, **the build stops with an error**. That's
good: you can't connect a hook the wrong way by accident.

Where do you find `CSession::IsBerserkActive`? In the game's source, `rodecomp/Source/`. Its header
(`Client/Session/Session.h`) is what you `#include`.

---

## Step 7. Build, run, read the log

![The test loop](images/writing-plugins/07-build-loop.png)

```sh
python scripts/build.py --no-exe --plugin BerserkChat --install <client folder> --toolchain <dir>
```

Then start the game from the client folder, and open `<client folder>/RoPluginHost.log`. You want:

- a line `BerserkChat 1.0.0: loaded`,
- one `hooked ...` line for each hook you connected,
- no line saying `failed` or `refused` for your plugin.

`plugins/status.txt` also shows each plugin's state in one line. Build one plugin at a time: two builds at once
fail.

---

## Step 8. Let the game work, then fix the result

![Pattern 2: let the game work, then fix the result](images/writing-plugins/08-after-original.png)

Most of the time you don't want to replace the game's work, only correct one small detail. Call the original
first, then change what it produced. From [DisableDoram](../Plugins/Interface/DisableDoram/Plugin.cpp):

```cpp
struct SessionHook : CSession {
  void LoadExternalSettingsDetour() {
    (this->*g_original)();            // 1. the game loads its settings, as usual
    this->m_makeableDoram = false;    // 2. then we turn off one of them
  }
};
```

`(this->*g_original)()` is how you call the original from a detour. The odd syntax is always the same; just copy it
and put the arguments inside the last parentheses.

Tip: name your detour `SomethingDetour`. It avoids a nasty problem you'll meet in step 15.

---

## Step 9. Your detour can open private members

![Your detour can use everything in the game class](images/writing-plugins/13-private-members.png)

In step 8, `m_makeableDoram` is a **private** member of `CSession`. Normally C++ refuses to let you touch it. In
plugins it works anyway: every private and protected member is opened for you. Just write `this->member`.

Never compute addresses by hand (`*(int*)((char*)this + 0x1C4)`). Use the member's name: if the game changes, the
build tells you.

---

## Step 10. Make the guild flags wave again

![Make the guild flags wave again](images/writing-plugins/09-before-original.png)

**The goal:** in the normal game, the War of Emperium guild flags stand still. We want them to wave again.

**How the game does it:** at start, the game loads the flag's animation file by calling
`GrannyAnimationLibrary::Load(file, job, action)`. It passes the number `5` as `job`, but the waving animation is
stored under `1`. So the game loads nothing that moves.

**What the plugin does:** it catches that call, and **only for the flag file** it replaces `5` with `1` before
letting the game load it. The game does all the loading work; the plugin only fixes one number on the way. From
[GuildFlags](../Plugins/Interface/GuildFlags/Plugin.cpp):

```cpp
struct LibraryHook : GrannyAnimationLibrary {
  bool LoadDetour(const char* name, int job, int action) {
    if (name != nullptr && _stricmp(name, "model\\3dmob\\guildflag90_1.gr2") == 0) {
      job = 1;                                          // only for this one file
    }
    return (this->*g_load)(name, job, action);          // everything else passes untouched
  }
};
```

Notice the `if`: **change only the call you care about, and let every other call pass unchanged.** That rule shows
up in almost every plugin.

---

## Step 11. Let players choose the camera angle

![How the player's choice reaches your code](images/writing-plugins/10-settings-flow.png)

**The goal:** let each player choose the starting camera angle, instead of the game's fixed -45 degrees. That
choice is a **setting**: you declare it in `plugin.toml`, the player picks a value in the plugin manager, and your
code reads it.

Declare it in `plugin.toml`:

```toml
[settings.Pitch]
type = "float"
label = "Starting camera angle"
description = "Starting pitch in degrees: -65 is the lowest, -35 the highest, -45 the game's own."
min = -65
max = -35
default = -45
```

Read it in `RoPlugin_Init`, and keep it in a global for your detours. From
[CamAngle](../Plugins/Camera/CamAngle/Plugin.cpp):

```cpp
float g_pitch;

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  if (host->version < 6) {                    // older hosts have no settings
    host->Log("%s: needs RoPluginHost API 6 for settings, found %u", kName, host->version);
    return false;
  }
  g_pitch = static_cast<float>(host->SettingFloat(kName, "Pitch"));
  ...
}
```

There is one reader per kind of setting. Each one takes your plugin's name and the setting's name, and gives back
the player's value (or the `default`):

| Reader | For `type =` | Gives you | Example |
| --- | --- | --- | --- |
| `SettingBool` | `"bool"` | `true` / `false` | `bool on = host->SettingBool(kName, "NoBgm");` |
| `SettingInt` | `"int"` | a whole number (`long long`) | `int ms = static_cast<int>(host->SettingInt(kName, "WalkDelay"));` |
| `SettingFloat` | `"float"` | a decimal number (`double`) | `float a = static_cast<float>(host->SettingFloat(kName, "Pitch"));` |
| `SettingString` | `"string"`, `"enum"`, `"path"` | text (`const char*`, valid until the game closes) | `const char* mode = host->SettingString(kName, "Mode");` |
| `SettingCount` + `SettingItem` | `"list"` of text | how many items, then item number `i` | `host->SettingItem(kName, "Archives", i)` |
| `SettingCount` + `SettingItemInt` | `"list"` of numbers | how many items, then item number `i` | `host->SettingItemInt(kName, "WindowIds", i)` |
| `SettingPath` / `SettingPathItem` | `"path"` / `"list"` of paths | the full path as `const wchar_t*` (API 7) | `LoadImageW(nullptr, host->SettingPath(kName, "Icon"), …)` |

For an `enum`, compare the text: `std::strcmp(mode, "Custom") == 0`. For a `path`, open the file with
`SettingPath`/`SettingPathItem` and a `…W` Windows function, so it works in any folder; the text from
`SettingString`/`SettingItem` is the same path in UTF-8, for your log lines.

The host checks every value for you: a missing or wrong value gives you the `default`. So your code always gets
something valid.

Write the text for players: plain words, what it does, and the game's own value ("the game uses 600"). **The
`default` should be the game's normal behaviour**, so installing your plugin changes nothing until the player asks.

---

## Step 12. Hook only what is needed

![Hook only what a setting really needs](images/writing-plugins/11-hook-when-needed.png)

A plugin with several settings connects only the hooks that the enabled settings need. You'll see this shape
everywhere. From [SkipLoading](../Plugins/Data/SkipLoading/Plugin.cpp):

```cpp
const bool signBoard = host->SettingBool(kName, "SignBoard");
const bool townInfo  = host->SettingBool(kName, "TownInfo");
if (!signBoard && !townInfo) {
  host->Log("%s: every switch is off, nothing to do", kName);
  return true;                                  // loaded, but touches nothing
}
return (!signBoard || ro::Hook(host, ...SignBoard...)) &&
       (!townInfo  || ro::Hook(host, ...TownInfo...));
```

Read each line as **"either this setting is off, or its hook must succeed."** If any hook fails, the whole thing
is `false` and the plugin is turned off (the log says why).

---

## Step 13. Choices and settings that only show up sometimes

![A setting that appears only for one choice](images/writing-plugins/12-enum-when.png)

For "pick one of these", use an `enum`. Explain each choice in `choices`. A setting with `when` only shows up for
one choice. From [ChatRepeat](../Plugins/Chat/ChatRepeat/plugin.toml):

```toml
[settings.Mode]
type = "enum"
label = "Repeat limit"
values = ["Default", "Unlimited", "Custom"]
default = "Default"

[settings.Mode.choices]
Default = { label = "As the game does", description = "The game's own limit on repeating a line." }
Unlimited = { label = "No limit", description = "The same line can be sent again and again." }
Custom = { label = "My limit", description = "Refused once the Custom limit below is reached." }

[settings.Limit]
type = "int"
label = "Custom limit"
when = { Mode = "Custom" }
default = 2
min = 0
max = 127
```

In the code, an enum comes back as text: `std::strcmp(host->SettingString(kName, "Mode"), "Custom") == 0`.

---

## Step 14. Borrow a value, give it back

![Pattern 4: borrow a value, give it back](images/writing-plugins/14-borrow-give-back.png)

Sometimes the game decides something by reading a global value, like the service type (which country's client it
is). You can **change that value only while one function runs**, then put it back. Nobody else sees the change.

From [ServiceFixes](../Plugins/System/ServiceFixes/Plugin.cpp):

```cpp
void LoadExternalSettingsDetour() {
  const int saved = g_serviceType;        // 1. save
  g_serviceType = ServiceKorea;           // 2. change
  (this->*g_loadExternalSettings)();      // 3. the game sees "Korea"
  g_serviceType = saved;                  // 4. give it back
}
```

Game globals such as `g_serviceType` can be used directly: include their header, as the game's own code does.

---

## Step 15. Virtual functions

![Virtual functions: hook them by their full name](images/writing-plugins/17-hook-virtual.png)

Many window functions are **virtual** (`Paint`, `OnCreate`, `SendMsg`...). For those, `ro::Hook` can't find the
right function on its own. Use `ro::HookVirtual` with the function's full name, which you copy from
`build/exe/Ragexe.map`:

```cpp
ro::HookVirtual(host, "?Paint@UIStatusWnd@@UAEXXZ", &StatusHook::PaintDetour, g_paint, kName);
```

And here is why step 8 said to name detours `...Detour`: **if your detour has the same name as the virtual
function (`Paint`), the build refuses it**, because it would end up calling itself forever.

---

## Step 16. A flag that says "now is the moment"

![Pattern 5: a flag that says "now is the moment"](images/writing-plugins/15-flag-in-time.png)

Some functions are used by many parts of the game. You want to change them **only when one particular caller uses
them**. The trick: hook the caller too, and raise a flag while it runs.

From [PetTalkMarker](../Plugins/Chat/PetTalkMarker/Plugin.cpp):

```cpp
bool g_inPetAct;

// Outer hook: a pet talks.
void ReceivePetActDetour(unsigned char* packet) {
  g_inPetAct = true;
  (this->*g_receivePetAct)(packet);
  g_inPetAct = false;
}

// Inner hook: builds "<name> : <line>" for monsters, NPCs... and pets.
void FormatDetour(char* text, char* output, std::uint32_t aid, int feminine) {
  (this->*g_format)(text, output, aid, feminine);
  if (!g_inPetAct) {
    return;                    // not a pet: leave it alone
  }
  // ... insert "(pet)" after the name ...
}
```

This is much safer than guessing the caller from the text.

---

## Step 17. Pick one message from a big mailbox

![Pattern 6: pick one message from a big mailbox](images/writing-plugins/16-sendmsg-switch.png)

Big game classes receive orders through one function, `SendMsg(event, ...)`, which is a huge `switch` with
hundreds of cases. To change one case, hook `SendMsg`, handle your `event`, and pass every other one to the
original. From [KoreanNotices](../Plugins/Interface/KoreanNotices/Plugin.cpp):

```cpp
int SendMsgDetour(int event, int a1, int a2, int a3, int a4) {
  if (g_inInitializeState && event == MM_BILLING_INFO && a1 == 0) {
    return 0;                                      // drop this one message
  }
  return (this->*g_sendMsg)(event, a1, a2, a3, a4);  // all the others: unchanged
}
```

`SendMsg` is virtual, so it is hooked with `ro::HookVirtual` (step 15).

---

## Step 18. Several plugins on the same function

![Several plugins can hook the same function](images/writing-plugins/18-hook-chain.png)

Two plugins may hook the same game function. They form a line: the call goes through each detour in turn, and
**each one passes it on by calling its `original`.** If your detour doesn't call it, everyone after you in the line
is skipped, including the game's own function. Only skip it on purpose, as BerserkChat does.

---

## Step 19. Base plugins: share one hook

![Base plugins: one hook, shared by many](images/writing-plugins/19-base-plugin.png)

When several plugins need the same hook, one **base plugin** owns it and offers a small API. Other plugins use the
API instead of hooking again. Existing bases:

| Base | What it lets you do |
| --- | --- |
| [LuaFiles](../Plugins/System/LuaFiles/LuaFilesApi.h) | replace a Lua file, load an extra one after it, ignore a failed load |
| [TextDrawHooks](../Plugins/Interface/TextDrawHooks/TextDrawHooksApi.h) | change or hide a text a window draws |
| [ClientInfo](../Plugins/Login/ClientInfo/ClientInfoApi.h) | ask which login server is used |
| [WindowFrame](../Plugins/Window/WindowFrame/WindowFrameApi.h) | react when the player resizes the window |
| [RendererDX12](../Plugins/Graphics/RendererDX12/RendererDX12Api.h) | draw on the screen every frame (DirectX 12) |

To use one, add it to your `plugin.toml`, include its header, and call it:

```toml
[dependencies]
LuaFiles = "^1.0.0"
```

```cpp
#include "LuaFilesApi.h"
LuaFiles_LoadAfter("Lua Files\\DataInfo\\jobName_F", "Lua Files\\DataInfo\\ShieldTable");
```

The base is always loaded before your plugin. If it is missing or turned off, your plugin is turned off too.

---

## Step 20. Hooking a Windows function

![Hooking a Windows function: keep only the game's calls](images/writing-plugins/20-hook-system.png)

Rarely, the behaviour you want is a call to Windows itself (`Sleep`, `MessageBoxA`, `CreateWindowExA`...) written
directly inside a big game function. Then use `ro::HookSystem`. **But it catches every caller in the process**, not
only the game, so always check who called. From [SleepDelays](../Plugins/System/SleepDelays/Plugin.cpp):

```cpp
void WINAPI SleepDetour(DWORD milliseconds) {
  if (milliseconds <= 1 && CalledByExe(_ReturnAddress())) {   // only the game's own calls
    milliseconds = milliseconds == 0 ? g_inputDelay : g_gameLoopDelay;
  }
  g_original(milliseconds);
}

// in RoPlugin_Init:
ro::HookSystem(host, "kernel32.dll", "Sleep", &SleepDetour, g_original, kName);
```

Copy `CalledByExe` from that file. Use this only when no game function can be hooked instead.

---

## Step 21. When a function can't be hooked

![When a function cannot be hooked](images/writing-plugins/21-cannot-hook.png)

Sometimes the function you found in the source isn't really there in the finished game:

- **Inlined**: the compiler copied its code into its callers. Hook the caller instead.
- **Folded**: it shares its code with other functions. Hook its callers, or one level higher.
- **Dropped**: the game never calls it, so it was removed. Write the code yourself, in your plugin.

Check before you start:

```sh
grep IsBerserkActive build/exe/Ragexe.def
```

No result means you can't hook or call it. If you try anyway, the host refuses the hook and explains why in
`RoPluginHost.log`.

---

## Your checklist

Before you share a plugin:

1. `name`, `category`, `version` and a plain-English `description` in `plugin.toml`.
2. A `kName` constant equal to the name, used in every `Log` and setting call.
3. One comment at the top of `Plugin.cpp`: for each setting, which function is hooked and why.
4. Settings read in `RoPlugin_Init`; nothing from the game is used there.
5. With every setting at its default, the game behaves exactly as before.
6. Detours named `...Detour`; they call the original unless skipping it is the point.
7. The log shows `loaded`, one `hooked` line per hook, and no `failed`.
8. The `relsig.lock` the build writes is committed with your plugin.

## Where to go next

Open these plugins in this order, each one a bit bigger than the last:

1. [FreeIndoorCamera](../Plugins/Camera/FreeIndoorCamera/Plugin.cpp): one hook, skips the game's function.
2. [DisableDoram](../Plugins/Interface/DisableDoram/Plugin.cpp): after the original.
3. [ChatRepeat](../Plugins/Chat/ChatRepeat): an enum and a `when` setting.
4. [SkipLoading](../Plugins/Data/SkipLoading/Plugin.cpp): several settings, hooks only when needed.
5. [Zoom](../Plugins/Camera/Zoom/Plugin.cpp): borrow and give back, wrapped in a small class.
6. [PetTalkMarker](../Plugins/Chat/PetTalkMarker/Plugin.cpp): the flag.
7. [NumberFormats](../Plugins/Interface/NumberFormats/Plugin.cpp): a base plugin plus flags.
8. [MessageBoxes](../Plugins/Interface/MessageBoxes/Plugin.cpp): a Windows function, filtered.
9. [ClientInfo](../Plugins/Login/ClientInfo/Plugin.cpp): a big one, for when you feel ready.

Then read [AGENTS.md](../AGENTS.md) for the finer rules, and [reference.md](reference.md) for every option.
