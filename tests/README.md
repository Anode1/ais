# Tests

`make ut` runs everything, in two groups. The layers also have their own targets
(`codeut`, `cliut`, `uiut`) for a fast, isolated run.

## Groups

**CORE: the commit gate. Keep it green.**

| Layer | What it covers | Where |
|-------|----------------|-------|
| engine (codeut) | the `ais.h` API directly: key/store/get/add/del, compact, find, timeline, due keys, crypto + secret marker | `c/tests.c` (`make codeut`) |
| ffi stack budget | that the save, import and tag sync paths still fit the ~512 KB stack a Dart isolate gives the engine | `tests/stack/` |
| damaged files | every byte of every file of a small index zeroed or cut in turn, as a power cut or a full disk leaves them: a save, a delete, an edit and two compactions later only the damaged line is lost, and the timeline lists what is there | `tests/damage/` |
| banned names (grep) | seven rules, each a defect that was found: a fixed 64-bit type in the Dart binding (crashed build 627 on armeabi-v7a), a strict UTF-8 decode of an engine string, an undeclared FFI symbol, `atol` on a CLI operand, an unguarded `time_t` cast, a `rename()` without the Windows shim | `tests/ffi-abi.sh` |
| upgrade from a release | an index a PREVIOUS release made, opened, written and compacted by this build, plus the mixed old/new mesh a staggered rollout creates | `tests/upgrade.sh` (set `AIS_OLD`; SKIPs without it) |
| cli (cliut) | the real binary: streaming stdin (`-v -`), pipelines, argv, index discovery | `tests/cli.sh` (`make cliut`) |
| two-way sync (loopback) | two CLI peers on 127.0.0.1: the transport, and a wrong `--token` refused | `tests/sync.sh` |
| tag sync (loopback) | `--sync --just TAG` between two CLI peers: only the tag's records cross, nothing is deleted, a peer not told the tag fails the handshake, the previous release included (built from its tag, cached under `$TMPDIR`) | `tests/tagsync.sh` |
| mesh sync (four devices) | the merge across a four-device topology with saves, edits, deletes, detaches and re-attaches between legs | `tests/mesh.sh` |
| encrypt over a pty | the CLI `-e` prompts end to end over a real pseudo-terminal | `tests/pty/encrypt.sh` |
| due hint over a pty | the one-line `N due` hint a recall or `--timeline` prints only at a terminal | `tests/pty/due.sh` |
| engine on a 32-bit ABI | codeut, cliut and the web API suite built and run in an i386 Debian container, where `long`, `size_t` and `time_t` are 32 bits as on an armeabi-v7a phone; SKIPs without Docker | `tests/abi32/` |

**GUI: the front-ends over the one engine. May lag; absent toolchain SKIPs.**

| Layer | What it covers | Where | Runs here? |
|-------|----------------|-------|-----------|
| web api (uiut) | `ais --serve` endpoints incl. the encrypt save + reveal round-trip | `tests/gui/serve.sh` | yes (needs curl + crypto) |
| web render (uiut) | the `--serve` page in headless Chrome: it loads and its controls exist by id (post-JS DOM) | `tests/gui/ui.sh` | yes (needs Chrome); else SKIP |
| web interact (uiut) | click-and-assert: type a query, press Enter, assert the seeded record renders, driven by a C CDP client | `tests/gui/inter.sh` (+ `cdp.c`, `cdptest.c`) | yes (needs Chrome + cc); else SKIP |
| windows cross-build | that `ais.exe` (CLI, web GUI, Winsock sync) and `ais-gui.exe` (the launcher, `gui/win/`) still cross-compile, the launcher without a warning; running them is `native-windows.yml`'s job on a Windows runner | `tests/gui/windows.sh` | only with MinGW-w64; else SKIP |
| windows launcher | `ais-gui.exe` on Windows: it starts `ais --serve`, a second start exits at once, `--quit` ends both | `tests/gui/windows-launcher.sh` | only on Windows (Git Bash); else SKIP |
| windows installer | the setup exe from `installer/ais.iss` on Windows: silent install, the two exes, "AIS" in the Start menu and on the Desktop, the PATH entry, the installed launcher, silent uninstall leaves none of it | `tests/gui/windows-installer.sh` | only on Windows with the setup exe built; else SKIP |
| flutter app | `flutter analyze` of `app/flutter/lib` (FFI binding + widgets); `flutter test`: the widget tests, which pin each view's RESTING behaviour through the page's injected hooks (tag cloud, recall, find, tag lookup), not only the last change. The Tags view once had none, a design change filtered it by stale search text, and a reader found it, not a gate. On Linux also the app's background calls against a real `libais.so` (`engine_isolate_test.dart`) | `tests/gui/flutter.sh` | analyze if Dart present; else SKIP |
| flutter sync ui | the real Host/Join UI on the **Linux desktop** build, against a CLI peer | `tests/gui/flutter-sync.sh` | needs bash, flutter, xdotool, ImageMagick `import`, xvfb-run, clang, ninja, libgtk-3-dev; else SKIP |
| flutter add/edit/delete | the everyday loop on the **shipped APK**: add a record through the Add sheet, change its tags, delete it, each step asserted against the app's own index; then a locked note, whose password fields must be above the on-screen keyboard | `tests/gui/flutter-crud-android.sh` | needs adb + an attached device; else SKIP |
| flutter sets (android) | on the **shipped APK**: a CLI peer hosts "Sync one tag" and the app joins by its `ais://tag` link; then Remove tag, Synonyms (added, searched, taken out), Rename tag (to a new name, and into a tag that has items) and Delete all these items, and the tag line of a search row. 28 checks, each on the app's index copied off the device and asked with the CLI | `tests/gui/flutter-sets-android.sh` | needs adb + an attached device; else SKIP |
| flutter on 32-bit ARM | the same loop with the **armeabi-v7a** build, on an x86_64 emulator image that translates ARM: the app as a 32-bit phone runs it. Then the armeabi-v7a **release** build opens the index that pass left and must stay up. With a C `long` bound as 64 bits both die at launch | `tests/gui/flutter-crud-android32.sh` | needs the device `emulator-5556` or the AVD `ais_test32` (setup in the script); else SKIP. `make ut` runs it only when `ais_ffi.dart`, `c/embed.h` or `c/embed.c` differ from the last tag, or with `AIS_UT_ANDROID32=1` |
| flutter sync (android) | the real Host/Join UI on the **shipped APK**: `ais://` pairing link, then records cross both ways | `tests/gui/flutter-sync-android.sh` | needs adb + an attached device; else SKIP |
| flutter host (android) | the app as the sync HOST: a CLI peer joins from the address and token it shows | `tests/gui/flutter-host-android.sh` | needs adb + an attached device; else SKIP |

## Running

    make codeut   # engine tests only (fast inner loop)
    make cliut    # CLI black-box only (the binary through the shell)
    make uiut     # web GUI: --serve HTTP api + rendered page + click-and-assert (SKIPs absent)
    make ut       # EVERYTHING, every layer PASS / FAIL / SKIP, with a summary -- run before commit

Or a single GUI layer directly, e.g. `sh tests/gui/serve.sh ./c/ais`.

The three device-driving layers are opt-in beyond a plain run. All three take
`AIS_ANDROID_BOOT`; the sync and host layers also take `AIS_ANDROID_CLEAR`:

    AIS_ANDROID_BOOT=1  sh tests/gui/flutter-sync-android.sh   # boot an AVD headlessly first
    AIS_ANDROID_CLEAR=1 sh tests/gui/flutter-sync-android.sh   # wipe the app's index first (DESTRUCTIVE)

How to write one of these is in `doc/dev/GUI_TESTING.md`: driving Flutter by
deep link and keyboard rather than by pixel, reaching the host from an
emulator, reading a device's private index back.

`make ut` prints two groups and a final line like:

    CORE: PASS    GUI: PASS    (skipped: 1)

It exits non-zero iff a **non-skipped** layer FAILS. The point of the split: a
green CORE with a red or skipped GUI is fine to commit. The CLI/engine is the
contract; a GUI can be merged once its own layer goes green.

## Conventions

- **Throwaway index.** Tests run ais against a `mktemp -d` (or `/tmp`) index,
  never the repo's own `.ais` or a personal `~/.ais`.
- **Headless serve.** GUI/serve tests start the server with `AIS_NO_OPEN=1` so
  `--serve` does not pop a browser window.
- **SKIP = exit 77.** A layer whose toolchain is absent exits 77; the runner
  counts it as skipped, not failed. (Same convention as automake.)

## Adding a test

- engine behaviour -> a case in `c/tests.c` (`make codeut`).
- binary / streaming / argv behaviour -> `tests/cli.sh` (`make cliut`).
- a `--serve` endpoint or page element -> `tests/gui/serve.sh` / `tests/gui/ui.sh` (`make uiut`).
- a `--serve` *interaction* (type, press a key, assert the result) -> a case in
  `tests/gui/cdptest.c`, driven by the C CDP client (`make uiut`).
- a whole new front-end layer -> a `tests/gui/<name>.sh` (exit 0/1/77) and one
  `layer fail_gui ...` line in `tests/run.sh`. Wire it in the SAME day
  (`doc/dev/GUI_TESTING.md`, "Making a GUI test worth having", has the
  harness that was not).
- a Flutter interaction on a real device -> `tests/gui/flutter-sync-android.sh`,
  and read `doc/dev/GUI_TESTING.md` first.

## Click-and-assert: the C CDP client

`tests/gui/cdp.c` + `cdptest.c` drive the live `--serve` page over the Chrome
DevTools Protocol. What it is and how to extend it: `doc/dev/GUI_TESTING.md`.

Not covered anywhere yet: visual/screenshot diffing, and any browser other than
Chrome. For a still image of the GUI, `tests/shot/shot.sh` lets an agent see it.
