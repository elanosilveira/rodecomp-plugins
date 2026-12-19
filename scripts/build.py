"""Build Ragexe.exe from the rodecomp submodule with a native plugin loader, then RoPluginHost.dll and every plugin.

rodecomp/ is never modified:
  1. rodecomp/scripts/exe/build_exe.py compiles and links the exe in rodecomp/build/exe (skip with --no-exe).
  2. scripts/plugin_exe.py links rodecomp's objects again into build/exe with loader/RoLoaderEntry.cpp as entry
     point, an export table (/DEF) and a fixed base, then runs rodecomp's post-link patches on it. It writes
     Ragexe.lib (exe functions for plugins) and Ragexe.globals (exe globals at their fixed address).
  3. RoPluginHost.dll and every plugin Plugins/<Category>/<Name>/ (*.cpp plus plugin.toml) are compiled with the exe's own
     flags (data/compile.json shape 0) plus Plugins/SDK, so they share the exe's struct layouts, STL and CRT
     (msvcp140/vcruntime140, one heap). Each plugin *.rc is compiled with rc.exe to a .res linked into its DLL. A
     plugin with `rust = "<dir>"` also links the static library cargo builds from its <dir>/Cargo.toml
     (i686-pc-windows-msvc, release; needs `rustup target add i686-pc-windows-msvc`).

Every plugin lives in a category directory and has Plugins/<Category>/<Name>/plugin.toml (build/plugin-toml-spec.md):
    name = "MyEffects"
    category = "Graphics"
    version = "0.1.0"
    libs = ["d3d12.lib"]
    [dependencies]
    RendererDX12 = "^1.1.0"
    [settings.Strength]
    type = "float"
    default = 0.5
name equals the directory, category equals the parent directory (required), version is semver, dependencies map
plugin names to npm-style ranges (scripts/semver.py), settings are validated by scripts/plugin_toml.py. Names are
unique across categories. Dependencies are resolved against the local plugins (missing, out-of-range and cyclic
ones fail the build) and plugins build in dependency order. A plugin compiles with /D<NAME>_EXPORTS (upper case) for
its API macro and with /I on each dependency's directory, and links each dependency's import library. Next to each
DLL goes plugins/<Name>.toml, the file the host reads: plugin.toml with every range normalised to comparator sets
(`||`-separated, space-joined `op version`, e.g. ">=1.1.0 <2.0.0-0"). --install merges it with the client's
installed plugins/<Name>.toml: each user `value` still valid under the new declaration is kept, the others are
dropped and printed; a leftover <Name>.plugin of the old format is deleted. CashShop 3 also imports and retires
CashShopCustomization. If only one plugin was enabled, the disabled plugin's settings revert to defaults.

Third-party code compiled into a plugin (a git submodule under ThirdParty/) is declared in a [vendor] table, with
paths relative to the repository root:
    [vendor]
    sources = ["ThirdParty/lib/source/a.cpp"]   # compiled with the plugin's flags and linked into its DLL
    includes = ["ThirdParty/lib/include"]       # /I for the plugin's own sources and the vendored ones
    defines = ["LIB_OPTION=0"]                  # /D for both
    std = "c++17"                               # the vendored sources' language standard, when not the exe's c++20
Build only: it is not written to plugins/<Name>.toml. Vendored code is pinned by its submodule commit, so it is left
out of relsig.lock, and it cannot use exe functions or globals. Its sources compile in parallel into one static
library, linked whole (/WHOLEARCHIVE) and cached outside the output directory (%LOCALAPPDATA%\\rodecomp-plugins\\vendor,
or RO_VENDOR_CACHE): any later build, in any --out directory or checkout, reuses it while the toolchain, the flags,
the sources and the headers they include are unchanged.

Change detection: each plugin has a committed Plugins/<Category>/<Name>/relsig.lock (scripts/relsig.py) with the relsig
of every exe function it uses (the exe symbols its objects reference, the functions its ro::HookVirtual<&C::F>
calls resolve to through C's vtable, plus the decorated names its sources pass as string literals to ro::HookNamed /
Resolve / GetProcAddress), and the relsig of every function the plugin itself
compiles with a hash of its sources. Each build prints a warning per exe function changed or gone since the lock
(functions the plugin starts or stops using are only noted), and per own function that compiles differently while
its sources are unchanged, i.e. a rodecomp header changed under it. Then it rewrites the lock, so git shows the change.
--strict exits non-zero after the build if any plugin had such a warning.

Plugin texts: the plugin manager shows the plugins' own texts translated (scripts/plugin_texts.py). Each build warns
when that translation table is out of step with the plugin.toml files; it never fails the build.

    python scripts/build.py                       # everything into build/
    python scripts/build.py --no-exe              # reuse rodecomp/build/exe/Ragexe.exe
    python scripts/build.py --install DIR         # also copy exe, host and plugins into DIR
    python scripts/build.py --install DIR --exe-name Ragexe.plugins.exe   # install the exe under another name
    python scripts/build.py --plugin NAME         # only NAME and its dependencies (plus exe and host)
    python scripts/build.py --strict              # fail when an exe function a plugin uses changed (CI)

Optimized renderer builds (opt-in; without --optimize nothing changes). --optimize compiles the selected plugins
(--optimize-plugin NAME, repeatable; default every plugin named Renderer*) a second time with /GL into
build/obj-opt/<Name> and links their DLL with /LTCG. The normal objects still feed the symbol checks and relsig.lock,
so the lock and the plugin's exports and ABI are those of the default build. Flags are added, never removed: the exe's
compile shape (CRT, struct layout, calling conventions) is unchanged, and so is every other plugin.
    --optimize ltcg            /GL + /LTCG
    --optimize pgo-instrument  /GL + /LTCG /GENPROFILE:PGD=build/pgo/<Name>.pgd; --install also copies the
                               toolchain's pgort140.dll next to the exe. Each run writes <Name>!N.pgc next to the .pgd
                               when the DLL unloads (quit the client normally).
    --optimize pgo-use         /GL + /LTCG /USEPROFILE:PGD=build/pgo/<Name>.pgd; the linker merges the .pgc files.
                               Fails when a selected plugin has no .pgd. Relinks when the .pgd or a .pgc changes.
                               After changing a renderer's sources, delete build/pgo/<Name>!*.pgc and train again:
                               the linker drops profiles that no longer match the .pgd.
Reproducible PGO cycle and benchmark, scoped to the renderer plugins, with Plugins/Performance/BenchmarkScene fixing
the camera and hiding the HUD (same map, position and window size, 1440x900, on every run):
    python scripts/build.py --no-exe --optimize pgo-instrument --install DIR
    set RO_BENCH_HIDE_HUD=1 & set RO_BENCH_ROTATION=45 & set RO_BENCH_ZOOM=400 & set RO_BENCH_PITCH=-50
    (start DIR\\Ragexe.exe, log in to the benchmark map, play ~2 minutes, quit; repeat for other scenes)
    python scripts/build.py --no-exe --optimize pgo-use --install DIR
    (start DIR\\Ragexe.exe with the same variables; compare the renderer's "per frame at N FPS" lines in
     RoPluginHost.log against a default build installed the same way: python scripts/build.py --no-exe --install DIR)
An instrumented DLL is slower: never benchmark --optimize pgo-instrument.
"""

import argparse
import copy
import hashlib
import io
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import threading
import tomllib
from concurrent.futures import FIRST_COMPLETED, ThreadPoolExecutor, wait
from pathlib import Path

import plugin_exe
import plugin_texts
import plugin_toml
import relsig
import semver

ROOT = Path(__file__).resolve().parent.parent
RODECOMP = ROOT / "rodecomp"
sys.path.insert(0, str(RODECOMP / "scripts" / "exe"))
import build_exe  # noqa: E402
import postprocess  # noqa: E402

PLUGINS = ROOT / "Plugins"
LOADER = ROOT / "loader" / "RoLoaderEntry.cpp"
HOST_DIR = PLUGINS / "Host"
SDK_DIR = PLUGINS / "SDK"
IMAGE_SYM_ABSOLUTE = 0xFFFF
IMAGE_SYM_CLASS_EXTERNAL = 2
OPTIMIZE_MODES = ("ltcg", "pgo-instrument", "pgo-use")


def optimize_link_flags(tc, mode: str, pgd: Path) -> list:
    """Linker flags of an --optimize mode for a DLL whose PGO database is `pgd`."""
    if mode == "pgo-instrument":
        return ["/LTCG", f"/GENPROFILE:PGD={tc.path(pgd)}"]
    if mode == "pgo-use":
        return ["/LTCG", f"/USEPROFILE:PGD={tc.path(pgd)}"]
    return ["/LTCG"]


def object_symbols(tc, objects):
    """(undefined, vcall thunks) of the objects, from dumpbin /symbols: names referenced without a definition
    (UNDEF External), and the `??_9` vcall thunks they define."""
    result = tc.run("dumpbin.exe", ["/nologo", "/symbols", *map(tc.path, objects)])
    if result.returncode != 0:
        sys.exit(result.stdout)
    undefined, thunks = set(), set()
    for line in result.stdout.splitlines():
        if "| " not in line:
            continue
        name = line.split("| ", 1)[1].split(" ", 1)[0]
        if " UNDEF " in line and " External " in line:
            undefined.add(name)
        elif name.startswith("??_9"):
            thunks.add(line.split("| ", 1)[1])
    return undefined, thunks


# The symbol ro::VirtualTarget<&Class::Virtual>::target, whose template argument MSVC writes as the member pointer
# (`$MP8<class>@@<signature>`) to the vcall thunk `??_9<back-references>@$B<vtable byte offset>A<convention>`.
VIRTUAL_TARGET = "?target@?$VirtualTarget@"
VIRTUAL_MEMBER = re.compile(r"^\?target@\?\$VirtualTarget@\$MP8(.+?@@).*1\?\?_9\d+@\$B(\d|[A-P]+@)A[A-Z]@ro@@2DB$")


def mangled_number(text: str) -> int:
    """An MSVC encoded number: a digit d is d + 1, otherwise hex digits A-P (0-15) closed by `@`."""
    if text[0].isdigit():
        return int(text) + 1
    return int("".join("0123456789ABCDEF"["ABCDEFGHIJKLMNOP".index(c)] for c in text.rstrip("@")), 16)


class VirtualResolver:
    """Finds the exe function ro::HookVirtual<&Class::Virtual> designates: the entry of Class's vtable (`??_7Class@@6B@`
    in the plugin exe's map) at the vcall thunk's offset, read from the patched exe."""

    def __init__(self, exe: Path, exe_relsigs: dict):
        self.vtables = {}
        functions = {}
        for text in exe.with_suffix(".map").read_text(encoding="utf-8", errors="replace").splitlines():
            parts = text.split()
            if len(parts) < 4 or ":" not in parts[0] or ":" in parts[2]:
                continue
            if parts[1].startswith("??_7") and parts[1].endswith("@@6B@"):
                self.vtables[parts[1][4:-3]] = int(parts[2], 16)
            elif len(parts) > 3 and parts[3] == "f":
                functions.setdefault(int(parts[2], 16), []).append(parts[1])
        # A function has several names when /OPT:ICF folded it or it has an access alias: the one with a relsig.
        self.functions = {va: next((n for n in names if n in exe_relsigs), names[0]) for va, names in functions.items()}
        self.pe = postprocess.pefile.PE(str(exe), fast_load=True)
        self.base = self.pe.OPTIONAL_HEADER.ImageBase

    def resolve(self, symbol: str):
        """(VA, linker symbol of the function) for a VirtualTarget symbol, or an error text."""
        match = VIRTUAL_MEMBER.match(symbol)
        if not match:
            return f"{symbol}: not a virtual function of a single-inheritance class (use ro::Hook)"
        owner, offset = match[1], mangled_number(match[2])
        if owner not in self.vtables:
            return f"{symbol}: no vtable ??_7{owner}6B@ in the exe"
        va = self.pe.get_dword_at_rva(self.vtables[owner] + offset - self.base)
        if va not in self.functions:
            return f"{symbol}: vtable ??_7{owner}6B@ + {offset} holds {va:08x}, not an exe function"
        return va, self.functions[va]


def globals_object(globals_: dict, out: Path):
    """A COFF object defining exe globals as absolute symbols at their fixed VA (the exe is not relocatable once
    patched). The linker resolves plugin references to them without a base relocation. Only the globals a plugin
    references go in: link.exe /DEBUG:FULL hangs on some unreferenced absolute symbols (e.g. ?Rect@@3UtagRECT@@A)."""
    entries = sorted(globals_.items())
    strings = bytearray()
    symbols = bytearray()
    for name, value in entries:
        encoded = name.encode("ascii")
        if len(encoded) <= 8:
            field = encoded.ljust(8, b"\0")
        else:
            field = struct.pack("<II", 0, 4 + len(strings))
            strings += encoded + b"\0"
        symbols += field + struct.pack("<IHHBB", value, IMAGE_SYM_ABSOLUTE, 0, IMAGE_SYM_CLASS_EXTERNAL, 0)
    header = struct.pack("<HHIIIHH", 0x14C, 0, 0, 20, len(entries), 0, 0)
    out.write_bytes(header + symbols + struct.pack("<I", 4 + len(strings)) + strings)


def compile_flags(tc, config):
    flags = [tc.expand(a) for a in config["shapes"][0]]
    return [*flags, f"/I{tc.path(SDK_DIR)}", "/Z7", "/W3", "/wd4273"]


class OutputRouter:
    """sys.stdout while plugins build in parallel: a worker thread's prints go to its own buffer, printed whole when
    the plugin is done, so the log reads one plugin at a time; other threads write through."""

    def __init__(self, stream):
        self.stream = stream
        self.local = threading.local()

    def write(self, text):
        buffer = getattr(self.local, "buffer", None)
        return buffer.write(text) if buffer is not None else self.stream.write(text)

    def flush(self):
        self.stream.flush()

    def __getattr__(self, name):
        return getattr(self.stream, name)


_digests = {}
_digests_lock = threading.Lock()


def file_digest(path: Path) -> str | None:
    """SHA-1 of a file's content, memoised by (path, size, mtime); None when it is gone."""
    try:
        info = path.stat()
    except OSError:
        return None
    key = (str(path), info.st_size, info.st_mtime_ns)
    with _digests_lock:
        if key in _digests:
            return _digests[key]
    digest = hashlib.sha1(path.read_bytes()).hexdigest()
    with _digests_lock:
        _digests[key] = digest
    return digest


def inputs_key(args, files) -> str | None:
    """Hash of a command line and the content of its input files; None when one of them is gone."""
    digest = hashlib.sha1("\0".join(args).encode("utf-8"))
    for path in files:
        content = file_digest(Path(path))
        if content is None:
            return None
        digest.update(f"\0{path}\0{content}".encode("utf-8"))
    return digest.hexdigest()


def up_to_date(stamp: Path, output: Path, key: str | None) -> bool:
    return key is not None and output.exists() and stamp.exists() and stamp.read_text(encoding="utf-8") == key


def compile_sources(tc, env, flags, sources, obj_dir, jobs=1):
    """Incremental: a source recompiles only when its flags, its content or a header it included last time (recorded
    from /showIncludes in <obj>.deps) changed. `jobs` > 1 runs that many cl.exe at once; the compiler's messages are
    still printed in source order, from the calling thread."""
    obj_dir.mkdir(parents=True, exist_ok=True)

    def compile_one(source):
        """(object, compiler messages, failed)."""
        obj = obj_dir / (source.stem + ".obj")
        deps = obj.with_suffix(".deps")
        args = [*flags, f"/Fo{tc.path(obj)}", tc.path(source)]
        if deps.exists():
            key_line, *headers = deps.read_text(encoding="utf-8").splitlines()
            if obj.exists() and inputs_key(args, [source, *headers]) == key_line:
                return obj, [], False
        result = tc.run("cl.exe", [*args, "/showIncludes"], env=env, cwd=RODECOMP)
        headers, lines = [], []
        for line in result.stdout.splitlines():
            if line.startswith(build_exe.INCLUDE_NOTE):
                header = Path(line[len(build_exe.INCLUDE_NOTE):].strip())
                headers.append(str(header if header.is_absolute() else RODECOMP / header))
            elif line.strip() and line.strip() != source.name:
                lines.append(line)
        if result.returncode != 0:
            deps.unlink(missing_ok=True)
            return obj, lines, True
        headers = sorted(set(headers))
        key = inputs_key(args, [source, *headers]) if tc.kind == "native" else None
        if key is None:
            deps.unlink(missing_ok=True)
        else:
            deps.write_text("\n".join([key, *headers]), encoding="utf-8")
        return obj, lines, False

    if jobs > 1 and len(sources) > 1:
        with ThreadPoolExecutor(max_workers=min(jobs, len(sources))) as pool:
            results = list(pool.map(compile_one, sources))
    else:
        results = [compile_one(source) for source in sources]
    for source, (_, lines, failed) in zip(sources, results):
        if lines:
            print("\n".join(lines))
        if failed:
            sys.exit(f"compile failed: {source}")
    return [obj for obj, _, _ in results]


# Vendored libraries outlive any one output directory or checkout: a fresh --out, a new worktree or a release build
# reuses the library an earlier build made from the same sources, flags and headers.
VENDOR_CACHE = Path(os.environ.get("RO_VENDOR_CACHE") or
                    Path(os.environ.get("LOCALAPPDATA") or Path.home()) / "rodecomp-plugins" / "vendor")


def portable(text: str) -> str:
    """`text` with this checkout's root replaced, so cache keys match between checkouts."""
    return text.replace(str(ROOT), "${ROOT}").replace(str(ROOT).replace("\\", "/"), "${ROOT}")


def headers_key(headers) -> str | None:
    """Hash of the portable header names and their content (read from this checkout); None when one is gone."""
    digest = hashlib.sha1()
    for header in headers:
        content = file_digest(Path(header.replace("${ROOT}", str(ROOT))))
        if content is None:
            return None
        digest.update(f"\0{header}\0{content}".encode("utf-8"))
    return digest.hexdigest()


def vendor_library(tc, env, flags, sources, name, obj_dir):
    """A plugin's [vendor] sources as one static library, None without sources. Cached in VENDOR_CACHE under a hash of
    the toolchain, the flags and every source's content; reused while the headers those sources included hash as
    when it was made. Otherwise the sources compile in parallel (incrementally, into obj_dir) and lib.exe packs
    them. The DLL links it with /WHOLEARCHIVE, so every vendored object is kept as when they were linked one by one
    (static initialisers included) and /OPT:REF trims it the same way."""
    if not sources:
        return None
    if tc.kind != "native":
        objects = compile_sources(tc, env, flags, sources, obj_dir, jobs=os.cpu_count() or 4)
        lib = obj_dir / f"{name}.vendor.lib"
        result = tc.run("lib.exe", ["/nologo", "/MACHINE:X86", f"/OUT:{tc.path(lib)}", *map(tc.path, objects)])
        if result.returncode != 0:
            sys.exit(f"{name}: lib.exe failed:\n{result.stdout}")
        return lib
    base = hashlib.sha1("\0".join([portable(str(tc.msvc)), *map(portable, flags)]).encode("utf-8"))
    for source in sources:
        content = file_digest(source)
        if content is None:
            sys.exit(f"{name}: vendored source not found: {source}")
        base.update(f"\0{portable(str(source))}\0{content}".encode("utf-8"))
    entry = VENDOR_CACHE / name / base.hexdigest()[:20]
    lib = entry / f"{name}.vendor.lib"
    if lib.exists() and (entry / "headers").exists():
        key, *headers = (entry / "headers").read_text(encoding="utf-8").splitlines()
        if headers_key(headers) == key:
            print(f"cached {name} vendored library ({len(sources)} sources): {lib}")
            return lib
    objects = compile_sources(tc, env, flags, sources, obj_dir, jobs=os.cpu_count() or 4)
    headers = sorted({portable(h) for obj in objects
                      for h in obj.with_suffix(".deps").read_text(encoding="utf-8").splitlines()[1:]})
    # Built aside and moved in whole, so a concurrent build (another checkout) never reads half a library.
    staging = entry.with_name(f"{entry.name}.{os.getpid()}.{threading.get_ident()}")
    shutil.rmtree(staging, ignore_errors=True)
    staging.mkdir(parents=True)
    result = tc.run("lib.exe", ["/nologo", "/MACHINE:X86", f"/OUT:{tc.path(staging / lib.name)}", *map(tc.path, objects)])
    if result.returncode != 0:
        shutil.rmtree(staging, ignore_errors=True)
        sys.exit(f"{name}: lib.exe failed:\n{result.stdout}")
    (staging / "headers").write_text("\n".join([headers_key(headers), *headers]), encoding="utf-8")
    shutil.rmtree(entry, ignore_errors=True)
    try:
        os.replace(staging, entry)
    except OSError:
        # The old entry is still there (another build is linking it) or another build just moved its own in: link
        # the library built here, which matches these sources and headers; the next build replaces the entry.
        lib = staging / lib.name
    print(f"built {name} vendored library ({len(sources)} sources): {lib}")
    return lib


def link_dll(tc, objects, libs, out: Path, inputs=()):
    """/DEBUG:FASTLINK: link.exe's /DEBUG:FULL PDB writer hangs on the absolute symbols of RagexeGlobals.obj. A
    fastlink PDB references the debug info in the plugin's objects (build/obj), which debuggers read from there.
    /PDBALTPATH: the DLL records only its PDB's file name, not the build machine's path to it (the debugger finds it
    next to the DLL). Skipped when the arguments and every input (objects, .lib files given by path) are unchanged
    since the last link. `inputs`: further files whose content decides the output (PGO profiles)."""
    out.parent.mkdir(parents=True, exist_ok=True)
    # LTCG upgrades FASTLINK to FULL, which hangs on the absolute exe globals. Optimized
    # variants therefore ship without symbols; don't accidentally install a stale PDB.
    pdb = out.with_suffix('.pdb')
    debug = [] if '/LTCG' in libs else ['/DEBUG:FASTLINK', f'/PDB:{tc.path(pdb)}', '/PDBALTPATH:%_PDB%']
    args = ["/nologo", "/DLL", "/MACHINE:X86", *debug, "/INCREMENTAL:NO", "/OPT:REF", f"/OUT:{tc.path(out)}", *map(tc.path, objects), *libs]
    if not debug:
        pdb.unlink(missing_ok=True)
    stamp = out.with_suffix(".link")
    key = inputs_key(args, [*objects, *inputs])
    if up_to_date(stamp, out, key):
        print(f"up to date {out}")
        return
    stamp.unlink(missing_ok=True)
    result = tc.run("link.exe", args)
    if result.stdout.strip():
        print(result.stdout.strip())
    if result.returncode != 0 or 'LNK4256' in result.stdout:
        sys.exit(f"link failed: {out.name}")
    if key is not None:
        stamp.write_text(key, encoding="utf-8")
    print(f"built {out}")


RUST_TARGET = "i686-pc-windows-msvc"


def build_rust(plugin, target_dir: Path) -> Path:
    """Builds the plugin's Rust static library with cargo (it decides what is up to date) and returns its path.
    Source paths are remapped as release.py does for the manager (cargo home -> cargo/, repository ->
    rodecomp-plugins/), so panic messages in the DLL carry no path of the build machine."""
    crate = plugin.directory / plugin.rust
    command = ["cargo", "build", "--release", "--locked", "--quiet", "--target", RUST_TARGET,
               "--manifest-path", str(crate / "Cargo.toml"), "--target-dir", str(target_dir)]
    cargo_home = Path(os.environ.get("CARGO_HOME") or Path.home() / ".cargo").resolve()
    remap = [f"--remap-path-prefix={cargo_home}=cargo", f"--remap-path-prefix={ROOT}=rodecomp-plugins"]
    try:
        result = subprocess.run(command, capture_output=True, text=True, env=dict(os.environ, RUSTFLAGS=" ".join(remap)))
    except FileNotFoundError:
        sys.exit(f"{plugin.name}: needs Rust (https://rustup.rs) and `rustup target add {RUST_TARGET}`")
    if result.returncode != 0:
        sys.exit(f"{plugin.name}: cargo build failed:\n{result.stderr}")
    name = tomllib.loads((crate / "Cargo.toml").read_text(encoding="utf-8"))["package"]["name"].replace("-", "_")
    return target_dir / RUST_TARGET / "release" / f"{name}.lib"


def find_rc(tc) -> Path:
    """rc.exe of the toolchain's Windows SDK, else the newest x86 rc.exe of the installed Windows Kits."""
    candidate = tc.kits / "bin" / build_exe.SDK_VERSION / "x86" / "rc.exe"
    if candidate.exists():
        return candidate
    found = [rc for root in build_exe._windows_kits_roots() for rc in root.glob("bin/*/x86/rc.exe")]
    if not found:
        sys.exit(f"no rc.exe: not at {candidate} nor in any installed Windows Kits bin/*/x86 (install a Windows SDK)")
    return max(found, key=lambda rc: tuple(int(part) for part in rc.parent.parent.name.split(".") if part.isdigit()))


def compile_resources(tc, resources, obj_dir):
    """Each .rc runs from its own directory so relative file names (icon.ico) resolve. tc.run only runs tc.bin."""
    if not resources:
        return []
    rc = find_rc(tc)
    obj_dir.mkdir(parents=True, exist_ok=True)
    compiled = []
    for resource in resources:
        res = obj_dir / (resource.stem + ".res")
        command = [str(rc), "/nologo", "/fo", tc.path(res), tc.path(resource)]
        if tc.kind != "native":
            command = ["wine", *command]
        result = subprocess.run(command, env=tc.env, cwd=resource.parent, capture_output=True, text=True, errors="replace")
        if result.returncode != 0:
            sys.exit(f"rc failed: {resource}\n{result.stdout}{result.stderr}")
        compiled.append(res)
    return compiled


class Plugin:
    def __init__(self, directory: Path, data: dict, version, ranges: dict):
        self.directory = directory
        self.name = directory.name
        self.category = data["category"]
        self.data = data  # the plugin.toml document
        self.version = version
        self.ranges = ranges  # name -> range as written
        self.dependencies = {name: semver.parse_range(text) for name, text in ranges.items()}
        self.libs = data.get("libs", [])
        self.vendor = data.get("vendor", {})
        self.rust = data.get("rust")
        self.conflicts = sorted(set(data.get("conflicts", [])))


def load_manifest(directory: Path) -> Plugin:
    path = directory / "plugin.toml"
    where = path.relative_to(ROOT)
    if not path.exists():
        sys.exit(f"{where}: missing (every plugin needs a plugin.toml)")
    try:
        data = tomllib.loads(path.read_text(encoding="utf-8"))
    except tomllib.TOMLDecodeError as error:
        sys.exit(f"{where}: {error}")
    unknown = data.keys() - {"name", "category", "version", "description", "dependencies", "conflicts", "libs", "vendor",
                             "rust", "settings"}
    if unknown:
        sys.exit(f"{where}: unknown keys {sorted(unknown)}")
    if data.get("name") != directory.name:
        sys.exit(f"{where}: name {data.get('name')!r} must equal the directory name {directory.name!r}")
    if data.get("category") != directory.parent.name:
        sys.exit(f"{where}: category {data.get('category')!r} must equal the parent directory name {directory.parent.name!r}")
    if not isinstance(data.get("description", ""), str):
        sys.exit(f"{where}: description must be a string")
    dependencies = data.get("dependencies", {})
    libs = data.get("libs", [])
    conflicts = data.get("conflicts", [])
    if not isinstance(dependencies, dict) or not all(isinstance(text, str) for text in dependencies.values()):
        sys.exit(f"{where}: dependencies must map plugin names to version ranges")
    if not isinstance(libs, list) or not all(isinstance(lib, str) for lib in libs):
        sys.exit(f"{where}: libs must be a list of strings")
    if not isinstance(conflicts, list) or not all(isinstance(name, str) and name and " " not in name for name in conflicts):
        sys.exit(f"{where}: conflicts must be a list of plugin names")
    if set(conflicts) & dependencies.keys():
        sys.exit(f"{where}: {sorted(set(conflicts) & dependencies.keys())} both a dependency and a conflict")
    vendor = data.get("vendor", {})
    lists = {key: vendor[key] for key in ("sources", "includes", "defines") if key in vendor}
    if not isinstance(vendor, dict) or vendor.keys() - {"sources", "includes", "defines", "std"} or not all(
            isinstance(items, list) and all(isinstance(item, str) for item in items) for items in lists.values()):
        sys.exit(f"{where}: vendor must be a table of string lists (sources, includes, defines) and an optional std")
    if vendor.get("std", "c++20") not in ("c++17", "c++20"):
        sys.exit(f"{where}: vendor std must be \"c++17\" or \"c++20\"")
    for item in [*vendor.get("sources", []), *vendor.get("includes", [])]:
        if not (ROOT / item).exists():
            sys.exit(f"{where}: vendor path {item} does not exist (git submodule update --init --recursive?)")
    rust = data.get("rust")
    if rust is not None and not (isinstance(rust, str) and (directory / rust / "Cargo.toml").exists()):
        sys.exit(f"{where}: rust must name a directory of the plugin holding a Cargo.toml")
    settings = data.get("settings", {})
    if not isinstance(settings, dict):
        sys.exit(f"{where}: settings must be a table of [settings.<key>] tables")
    for key, declaration in settings.items():
        why = plugin_toml.check_declaration(declaration, allow_value=False)
        if why:
            sys.exit(f"{where}: setting {key}: {why}")
    why = plugin_toml.check_conditions(settings)
    if why:
        sys.exit(f"{where}: {why}")
    version = data.get("version")
    try:
        return Plugin(directory, data, semver.Version.parse(version if isinstance(version, str) else repr(version)),
                      dependencies)
    except semver.SemverError as error:
        sys.exit(f"{where}: {error}")


def resolve(plugins: dict, wanted: list) -> list:
    """`wanted` and their dependencies in dependency order; exits on a missing, out-of-range or cyclic dependency."""
    for plugin in plugins.values():
        for name, sets in plugin.dependencies.items():
            needs = f"{plugin.name} {plugin.version} needs {name} {plugin.ranges[name]}"
            if name not in plugins:
                sys.exit(f"dependency error: {needs}, which is not a plugin in Plugins/")
            found = plugins[name].version
            if not semver.satisfies(found, sets):
                sys.exit(f"dependency error: {needs} ({semver.normalise(sets)}), found {found}")
    order, done, path = [], set(), []

    def visit(name):
        if name in path:
            cycle = path[path.index(name):] + [name]
            sys.exit(f"dependency error: cycle {' -> '.join(cycle)}")
        if name in done:
            return
        path.append(name)
        for dependency in sorted(plugins[name].dependencies):
            visit(dependency)
        path.pop()
        done.add(name)
        order.append(plugins[name])

    # Every plugin is checked for cycles, even under --plugin, so a broken tree never builds partially.
    for name in sorted(plugins):
        visit(name)
    needed, stack = set(), list(wanted)
    while stack:
        name = stack.pop()
        if name not in needed:
            needed.add(name)
            stack += plugins[name].dependencies
    return [plugin for plugin in order if plugin.name in needed]


def installed_manifest(plugin: Plugin) -> dict:
    """build/plugins/<Name>.toml: plugin.toml with normalised ranges and the settings in source order (no values)."""
    data = plugin.data
    document = {"name": plugin.name, "category": plugin.category, "version": str(plugin.version)}
    for key in ("description", "conflicts", "libs"):
        if key in data:
            document[key] = data[key]
    document["dependencies"] = {name: semver.normalise(plugin.dependencies[name]) for name in plugin.ranges}
    document["settings"] = data.get("settings", {})
    return document


def undecorate(tc, names) -> dict:
    """decorated name -> undname.exe's C++ declaration, for the names that have one."""
    names = [name for name in names if name.startswith("?")]
    if not names:
        return {}
    result = tc.run("undname.exe", names)
    pairs = {}
    decorated = None
    for line in result.stdout.splitlines():
        if line.startswith('Undecoration of :- "'):
            decorated = line[20:-1]
        elif line.startswith('is :- "') and decorated:
            pairs[decorated] = line[7:-1]
    return {name: text for name, text in pairs.items() if text != name}


def update_lock(tc, plugin: Plugin, ident: str, current: dict, exe_relsigs: dict, source: str, own: dict,
                strict: bool) -> bool:
    """Compares the relsigs of the exe functions `plugin` uses (`current`) and of its own functions (`own`, compiled
    from sources hashing to `source`) with its relsig.lock, prints what changed, and rewrites the lock (under `strict`,
    not when that is a warning, so the failure repeats until reviewed). True when a function it locked changed or is
    gone from the exe, or when its own code changed while its sources did not.
    A lock from another relsig-id (compiler or compile shapes changed) is still compared: a shape change can be
    unrelated to the functions a plugin uses, and rewriting the lock unread would hide every change made with it."""
    path = plugin.directory / "relsig.lock"
    locked_id, locked, locked_source, locked_own = relsig.read_lock(path)
    warned = False
    if locked_id is None:
        print(f"{plugin.name}: relsig.lock created ({len(current)} exe functions)")
    else:
        if locked_id != ident:
            print(f"{plugin.name}: relsig.lock is from another toolchain or flags ({locked_id}, now {ident}); "
                  "compared anyway: a change below may come from the compiler or flags")
        changed, gone, new = relsig.compare(locked, current)
        missing = [name for name in gone if name not in exe_relsigs]
        unused = [name for name in gone if name in exe_relsigs]
        drifted = relsig.compare(locked_own, own)[0] if locked_source == source else []
        names = undecorate(tc, [*changed, *missing, *new, *unused, *(name.removeprefix("static:") for name in drifted)])
        label = lambda name: f"{name} ({names[name]})" if name in names else name
        for name in changed:
            print(f"warning: {plugin.name}: exe function changed since relsig.lock: {label(name)}")
        for name in missing:
            print(f"warning: {plugin.name}: exe function missing from the exe since relsig.lock: {label(name)}")
        for name in drifted:
            print(f"warning: {plugin.name}: compiles differently with its sources unchanged (a rodecomp header changed): "
                  f"{label(name.removeprefix('static:'))}")
        for name in new:
            print(f"{plugin.name}: now uses exe function {label(name)}")
        for name in unused:
            print(f"{plugin.name}: no longer uses exe function {label(name)}")
        warned = bool(changed or missing or drifted)
    if warned and strict:
        return True
    text = relsig.lock_text(ident, current, source, own)
    if not path.exists() or path.read_text(encoding="latin1") != text:
        path.write_text(text, encoding="latin1", newline="\n")
    return warned


def _cash_shop_upgrade(installed: Path, old: dict):
    """Combine disjoint settings before installing, but only retire the predecessor after installation succeeds."""
    legacy = installed.with_name("CashShopCustomization.toml")
    disabled = installed.with_name("disabled.txt")
    original = disabled.read_bytes() if disabled.exists() else b""
    lines = original.splitlines(keepends=True)

    def plugin(line):
        # Match the host's first word before '#', without re-encoding unrelated lines or comments.
        fields = line.partition(b"#")[0].split(None, 1)
        return fields[0].lower() if fields else b""

    off = {plugin(line) for line in lines}
    remove = {b"cashshopcustomization"}
    add_shop = False
    if legacy.exists():
        # Unlike a normal replacement, a parse failure must not discard the file we're about to retire.
        custom = tomllib.loads(legacy.read_text(encoding="utf-8")).get("settings", {})
        shop_on = installed.exists() and b"cashshop" not in off
        custom_on = b"cashshopcustomization" not in off
        if shop_on or custom_on:
            remove.add(b"cashshop")
            if not shop_on:
                old.clear()
        else:
            add_shop = b"cashshop" not in off
        if custom_on or not shop_on:
            old.update(custom)

    def finish():
        if remove & off or add_shop:
            updated = b"".join(line for line in lines if plugin(line) not in remove)
            if add_shop:
                updated = b"CashShop\n" + updated
            disabled.write_bytes(updated)
        for suffix in (".pdb", ".dll", ".toml"):
            legacy.with_suffix(suffix).unlink(missing_ok=True)

    return finish


def merge_installed(built: Path, installed: Path):
    """Return the new manifest with valid installed values and any post-install cleanup."""
    document = tomllib.loads(built.read_text(encoding="utf-8"))
    name = document["name"]
    old = {}
    if installed.exists():
        try:
            old = tomllib.loads(installed.read_text(encoding="utf-8")).get("settings", {})
        except tomllib.TOMLDecodeError as error:
            print(f"{name}: old {installed.name} is not valid TOML ({error}); its values are dropped")
        if not isinstance(old, dict):
            old = {}
    finish = None
    if name == "CashShop" and semver.Version.parse(document["version"]).major >= 3:
        finish = _cash_shop_upgrade(installed, old)
    settings = document.get("settings", {})
    for key, declaration in old.items():
        if not isinstance(declaration, dict) or "value" not in declaration:
            continue
        value = declaration["value"]
        if key not in settings:
            print(f"{name}: dropped value of setting {key}: the setting no longer exists")
            continue
        why = plugin_toml.check_value(settings[key], value)
        if why:
            print(f"{name}: dropped value of setting {key}: {why} under the new declaration")
            continue
        settings[key]["value"] = value
        print(f"{name}: kept value of setting {key}")
    return plugin_toml.dumps(document), finish


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--no-exe", action="store_true", help="reuse rodecomp/build/exe instead of rebuilding it")
    parser.add_argument("--out", default=str(ROOT / "build"), help="output directory")
    parser.add_argument("--install", help="client directory to copy Ragexe.exe, RoPluginHost.dll and plugins/ into")
    parser.add_argument("--toolchain", help="toolchain directory (td layout); default: RODECOMP_TOOLCHAIN, ...")
    parser.add_argument("--plugin", help="build only this plugin and its dependencies")
    parser.add_argument("--exe-name", default="Ragexe.exe",
                        help="file name of the installed exe (default Ragexe.exe); plugins bind to any name")
    parser.add_argument("--strict", action="store_true",
                        help="exit non-zero when an exe function a plugin's relsig.lock records changed or is gone")
    parser.add_argument("--optimize", choices=OPTIMIZE_MODES,
                        help="opt-in /GL + /LTCG (and PGO) build of the --optimize-plugin plugins; default: none")
    parser.add_argument('--pgo-tools', type=Path, help='Full MSVC toolset directory with x86 PGO support (VC/Tools/MSVC/<version>); optimized codegen only')
    parser.add_argument("--optimize-plugin", action="append", metavar="NAME",
                        help="plugin --optimize applies to (repeatable); default: every plugin named Renderer*")
    args = parser.parse_args()
    if args.optimize_plugin and not args.optimize:
        sys.exit("--optimize-plugin needs --optimize")

    plugins = {}
    for category in sorted(d for d in PLUGINS.iterdir() if d.is_dir() and d not in (HOST_DIR, SDK_DIR)):
        if (category / "plugin.toml").exists():
            sys.exit(f"{category.relative_to(ROOT)}: a plugin needs a category: move it to Plugins/<Category>/{category.name}/")
        for directory in sorted(d for d in category.iterdir() if d.is_dir()):
            plugin = load_manifest(directory)
            if plugin.name in plugins:
                sys.exit(f"{directory.relative_to(ROOT)}: plugin name {plugin.name} is also used by "
                         f"{plugins[plugin.name].directory.relative_to(ROOT)}")
            plugins[plugin.name] = plugin
    if args.plugin and args.plugin not in plugins:
        sys.exit(f"--plugin {args.plugin}: no such plugin (have {', '.join(sorted(plugins))})")
    order = resolve(plugins, [args.plugin] if args.plugin else list(plugins))
    print("plugins: " + ", ".join(f"{p.name} {p.version}" for p in order), flush=True)

    out = Path(args.out).resolve()
    optimized = set()
    if args.optimize:
        for name in args.optimize_plugin or []:
            if name not in plugins:
                sys.exit(f"--optimize-plugin {name}: no such plugin")
        wanted = set(args.optimize_plugin or (p.name for p in order if p.name.startswith("Renderer")))
        optimized = {p.name for p in order if p.name in wanted}
        if not optimized:
            sys.exit(f"--optimize {args.optimize}: none of the selected plugins is being built")
        if args.optimize == "pgo-use":
            missing = [name for name in sorted(optimized) if not (out / "pgo" / f"{name}.pgd").exists()]
            if missing:
                sys.exit(f"--optimize pgo-use: no profile for {', '.join(missing)}: build with --optimize "
                         f"pgo-instrument, install, run the client, quit it, then build again")
        print(f"optimize {args.optimize}: {', '.join(sorted(optimized))}", flush=True)
    try:
        tc = build_exe.find_toolchain(args.toolchain)
    except build_exe.ToolchainNotFound as error:
        sys.exit(str(error))
    codegen = tc
    if args.pgo_tools:
        if not args.optimize or tc.kind != 'native':
            sys.exit('--pgo-tools requires --optimize and a native Windows build')
        codegen = copy.copy(tc)
        codegen.msvc = args.pgo_tools.resolve()
        codegen.bin = codegen.msvc / 'bin' / 'Hostx64' / 'x86'
        codegen.env = dict(tc.env)
        if not (codegen.bin / 'cl.exe').exists():
            sys.exit(f'Missing x86 compiler in {codegen.bin}')
    if args.optimize in ('pgo-instrument', 'pgo-use'):
        pgort = codegen.msvc / 'bin' / 'Hostx86' / 'x86' / 'pgort140.dll'
        if not pgort.exists():
            pgort = codegen.bin / 'pgort140.dll'
        if not pgort.exists() or not (codegen.bin / 'pgodb140.dll').exists():
            sys.exit('This toolchain lacks x86 profiling support. Pass --pgo-tools <full MSVC toolset folder>.')
    config = json.loads((RODECOMP / "data" / "compile.json").read_text(encoding="utf-8"))
    if not args.no_exe:
        objects = RODECOMP / "build" / "exe"
        objects.mkdir(parents=True, exist_ok=True)
        _, failures, _ = build_exe.compile_units(tc, config, objects, os.cpu_count())
        if failures:
            sys.exit("rodecomp exe compilation failed")
        command = [sys.executable, str(RODECOMP / "scripts" / "exe" / "build_exe.py"), "--link-only"]
        if args.toolchain:
            command += ["--toolchain", args.toolchain]
        if subprocess.run(command, cwd=RODECOMP).returncode != 0:
            sys.exit("rodecomp exe build failed")
    env = dict(tc.env)
    for key, value in config["env"].items():
        env[key] = tc.expand(value)
    tc.env["LIB"] = tc.lib_env()
    opt_env = env
    if codegen is not tc:
        codegen.env['LIB'] = str(codegen.msvc / 'lib' / 'x86') + ';' + tc.env['LIB']
        opt_env = {**env, 'INCLUDE': str(codegen.msvc / 'include') + ';' + env['INCLUDE']}
    flags = compile_flags(tc, config)

    # The entry point runs before the CRT has set up the /GS security cookie.
    exe_dir = out / "exe"
    loader = compile_sources(tc, env, [*flags, "/GS-"], [LOADER], out / "obj" / "loader")
    try:
        _, exe_relsig_id, exe_relsigs, public_aliases = plugin_exe.build(tc, build_exe, postprocess,
                                                                         RODECOMP / "build" / "exe" / "Ragexe.exe",
                                                                         exe_dir, loader[0])
    except (RuntimeError, postprocess.PatchError) as error:
        (exe_dir / "Ragexe.exe").unlink(missing_ok=True)
        sys.exit(f"plugin exe failed: {error}")

    sdk = out / "sdk"
    sdk.mkdir(parents=True, exist_ok=True)
    shutil.copy2(exe_dir / "Ragexe.lib", sdk / "Ragexe.lib")
    listing = exe_dir / "Ragexe.globals"
    exe_globals = dict(reversed(line.split(" ", 1)) for line in listing.read_text(encoding="ascii").splitlines())
    virtuals = VirtualResolver(exe_dir / "Ragexe.exe", exe_relsigs)

    # MinHook is C: the exe's flags force C++ (/TP), so its sources build as C (/TC) with the same CRT.
    minhook = HOST_DIR / "minhook" / "src"
    c_flags = [flag for flag in flags if flag not in ("/TP", "-std:c++20")] + ["/TC"]
    host = compile_sources(tc, env, flags, sorted(HOST_DIR.glob("*.cpp")), out / "obj" / "Host")
    host += compile_sources(tc, env, c_flags, [*sorted(minhook.glob("*.c")), minhook / "hde" / "hde32.c"], out / "obj" / "Host")
    link_dll(tc, host, [], out / "RoPluginHost.dll")

    def build_plugin(plugin):
        """Compiles, checks the relsig.lock of and links one plugin; True when its lock warned."""
        directory = plugin.directory
        dependencies = [plugins[name] for name in sorted(plugin.dependencies)]
        # RoPluginAccess.h makes every member public: plugins only, the exe and the host keep C++ access.
        vendor = plugin.vendor
        plugin_flags = [*flags, f"/FI{tc.path(SDK_DIR / 'RoPluginAccess.h')}", f"/I{tc.path(directory)}",
                        f"/D{plugin.name.upper()}_EXPORTS", *(f"/I{tc.path(d.directory)}" for d in dependencies),
                        *(f"/I{tc.path(ROOT / d)}" for d in vendor.get("includes", [])),
                        *(f"/D{d}" for d in vendor.get("defines", []))]
        sources = [*sorted(directory.glob("*.cpp")), SDK_DIR / "RoPluginDelayLoad.cpp"]
        # In parallel within the plugin too: one large plugin (CustomUI's 58 sources) otherwise compiles on one core
        # while the others have finished.
        objects = compile_sources(tc, env, plugin_flags, sources, out / "obj" / plugin.name, jobs=os.cpu_count() or 4)
        # Vendored sources get the same flags (RoPluginAccess.h included), so a class has one name in every object;
        # only the language standard may differ (the STL's types have one layout in both).
        vendor_flags = [f"-std:{vendor['std']}" if flag == "-std:c++20" else flag for flag in plugin_flags] \
            if "std" in vendor else plugin_flags
        vendored = vendor_library(tc, env, vendor_flags, [ROOT / s for s in vendor.get("sources", [])], plugin.name,
                                  out / "obj" / plugin.name / "vendor")
        rust = [] if plugin.rust is None else [build_rust(plugin, out / "cargo")]
        dll = out / "plugins" / f"{plugin.name}.dll"
        # --optimize: /GL objects (link-time IL, which neither dumpbin /symbols nor relsig reads) for the link only.
        link_objects, link_flags, link_inputs = [*objects], [], []
        if vendored is not None:
            link_objects.append(vendored)
            link_flags.append(f"/WHOLEARCHIVE:{tc.path(vendored)}")
        if plugin.name in optimized:
            opt_dir = out / "obj-opt" / codegen.msvc.name / plugin.name
            # The client ships the older MSVCP140 runtime. Newer headers must call its
            # mutex constructor rather than assuming a constexpr-initialized mutex ABI.
            opt_flags = ['/GL', '/D_DISABLE_CONSTEXPR_MUTEX_CONSTRUCTOR']
            link_objects = [*compile_sources(codegen, opt_env, [*plugin_flags, *opt_flags], sources, opt_dir),
                            *compile_sources(codegen, opt_env, [*vendor_flags, *opt_flags], [ROOT / s for s in vendor.get("sources", [])],
                                             opt_dir / "vendor", jobs=os.cpu_count() or 4)]
            pgd = out / "pgo" / f"{plugin.name}.pgd"
            pgd.parent.mkdir(parents=True, exist_ok=True)
            link_flags = optimize_link_flags(tc, args.optimize, pgd)
            if args.optimize == "pgo-use":
                link_inputs = [pgd, *sorted(pgd.parent.glob(f"{plugin.name}!*.pgc"))]
        undefined, thunks = object_symbols(tc, objects)
        # A detour named after the virtual it hooks overrides it: its address is a vcall thunk, which jumps back
        # through the vtable to the head of the hook chain, recursing until the stack overflows.
        if thunks:
            sys.exit(f"{plugin.name}: vcall thunk (a detour named after the virtual it hooks? name it e.g. "
                     f"SendMsgDetour):\n  " + "\n  ".join(sorted(thunks)))
        referenced = {name: int(exe_globals[name], 16) for name in undefined & exe_globals.keys()}
        # ro::HookVirtual<&Class::Virtual>: each VirtualTarget symbol becomes the function in Class's vtable slot.
        hooked, errors = set(), []
        for name in sorted(n for n in undefined if n.startswith(VIRTUAL_TARGET)):
            found = virtuals.resolve(name)
            if isinstance(found, str):
                errors.append(found)
            else:
                referenced[name] = found[0]
                hooked.add(found[1])
        if errors:
            sys.exit(f"{plugin.name}: ro::HookVirtual target not found:\n  " + "\n  ".join(errors))
        # A private/protected member is referenced by its public-form alias; its relsig is the real symbol's.
        used = {public_aliases.get(name, name) for name in undefined | hooked | relsig.decorated_literals(sources)}
        used &= exe_relsigs.keys()
        headers = [*directory.glob("*.h"), *SDK_DIR.glob("*.h"), *(h for d in dependencies for h in d.directory.glob("*.h"))]
        own_files = [*sources, *headers, *directory.glob("*.inc")]
        warns = update_lock(tc, plugin, exe_relsig_id, {name: exe_relsigs[name] for name in used}, exe_relsigs,
                            relsig.source_hash(own_files), relsig.own_relsigs(objects), args.strict)
        globals_obj = out / "obj" / plugin.name / "RagexeGlobals.obj"
        globals_object(referenced, globals_obj)
        import_libs = [out / "plugins" / f"{d.name}.lib" for d in dependencies]
        resources = compile_resources(tc, sorted(directory.glob("*.rc")), out / "obj" / plugin.name)
        # Ragexe.exe is delay-loaded and bound by RoPluginDelayLoad.cpp to the running exe, whatever its file name
        # (LNK4199: a plugin may import nothing from the exe).
        link_dll(codegen if plugin.name in optimized else tc, [*link_objects, *resources, *rust, sdk / "Ragexe.lib", globals_obj, *import_libs],
                 [*plugin.libs, "delayimp.lib", "/DELAYLOAD:Ragexe.exe", "/IGNORE:4199", *link_flags], dll, link_inputs)
        manifest_text = plugin_toml.dumps(installed_manifest(plugin))
        dll.with_suffix(".toml").write_text(manifest_text, encoding="utf-8", newline="\n")
        return warns

    def run_plugin(plugin):
        router.local.buffer = io.StringIO()
        try:
            return build_plugin(plugin)
        finally:
            with print_lock:
                router.stream.write(router.local.buffer.getvalue())
                router.stream.flush()
            router.local.buffer = None

    # Plugins build in parallel, each once the plugins it depends on are linked (it links their import libraries).
    router = OutputRouter(sys.stdout)
    print_lock = threading.Lock()
    sys.stdout = router
    warns = {}
    pending = {plugin.name: plugin for plugin in order}
    running = {}
    try:
        with ThreadPoolExecutor(max_workers=os.cpu_count() or 4) as pool:
            while pending or running:
                for name, plugin in list(pending.items()):
                    if not (plugin.dependencies.keys() & (pending.keys() | {p.name for p in running.values()})):
                        running[pool.submit(run_plugin, plugin)] = plugin
                        del pending[name]
                done, _ = wait(running, return_when=FIRST_COMPLETED)
                for future in done:
                    plugin = running.pop(future)
                    try:
                        warns[plugin.name] = future.result()
                    except BaseException:
                        pending.clear()
                        for other in running:
                            other.cancel()
                        raise
    finally:
        sys.stdout = router.stream
    warned = [plugin.name for plugin in order if warns[plugin.name]]
    built = [out / "plugins" / f"{plugin.name}.dll" for plugin in order]

    if args.install:
        target = Path(args.install)
        (target / "plugins").mkdir(parents=True, exist_ok=True)
        exe_name = Path(args.exe_name)
        for name in (exe_name.name, exe_name.with_suffix(".pdb").name):
            shutil.copy2(exe_dir / ("Ragexe" + Path(name).suffix), target / name)
        shutil.copy2(out / "RoPluginHost.dll", target / "RoPluginHost.dll")
        if args.optimize == "pgo-instrument":
            # The instrumented DLLs import the PGO runtime; it must be loadable from the exe's directory.
            shutil.copy2(pgort, target / pgort.name)
        cleanup = []
        for dll in built:
            installed = target / "plugins" / f"{dll.stem}.toml"
            merged, finish = merge_installed(dll.with_suffix(".toml"), installed)
            shutil.copy2(dll, target / "plugins" / dll.name)
            pdb = dll.with_suffix('.pdb')
            if dll.stem in optimized:
                (target / 'plugins' / pdb.name).unlink(missing_ok=True)
            else:
                shutil.copy2(pdb, target / 'plugins' / pdb.name)
            installed.write_text(merged, encoding="utf-8", newline="\n")
            (target / "plugins" / f"{dll.stem}.plugin").unlink(missing_ok=True)
            if finish:
                cleanup.append(finish)
        for finish in cleanup:
            finish()
        print(f"installed into {target}")
    if warned:
        print(f"warning: exe functions or compiled plugin code changed for {', '.join(warned)}: review them")
    for line in plugin_texts.problems():
        print(f"warning: plugin texts: {line}")
    if warned and args.strict:
        sys.exit(f"--strict: {len(warned)} plugin(s) changed under rodecomp; their relsig.lock is kept")


if __name__ == "__main__":
    main()
