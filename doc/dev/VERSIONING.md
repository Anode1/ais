# Versioning

Four things version independently here, and confusing them is how a two-week-old
engine shipped inside the app unnoticed.

| What | Where | Breaks when |
| --- | --- | --- |
| The release | git tag (`v0.3.9`) | never |
| The library ABI | `AIS_VERSION` / `ais_version()` | the FFI changes |
| The on-disk format | `AIS_FORMAT_VERSION`, `INDEX/version` | a store line changes shape |
| The sync wire | `AIS_SYNC_PROTO`, `AIS_FRAME_VER` | a verb or a frame changes |

## One source of truth: the git tag

`c/Makefile` derives `AIS_VERSION` from `git describe --tags` and stamps it into
every object of the CLI binary with `-D` (the `%.o` rule; `libais.so`, the test
binary and the sanitizer binaries do not get it and report `0.0.0-dev`). A source copy with no `.git` falls back to
`0.0.0-dev`, which is visibly wrong rather than silently wrong.

`app/flutter/tool/version.sh` derives the Flutter build's version from the same
tag:

    flutter build appbundle --release $(sh tool/version.sh)

`--build-name` is the tag without the `v` (both stores require a plain dotted
number, so no `-dirty`/`-gSHA` can ride along) and `--build-number` is
`git rev-list --count HEAD`, monotonic on a single trunk, which is what Play
demands of `versionCode`. `pubspec.yaml` keeps a version line as a FALLBACK for
a bare `flutter run`; it is not the source of truth and will drift if trusted.

**DECIDED (v0.3.10): `versionCode` is `git rev-list --count HEAD`.** The first
release under this rule uploaded from the `v0.3.10` tag, in the 240s; run
`tool/version.sh` at the tag for the exact number rather than trusting a figure
written down here, since every commit moves it. Play never accepts a
versionCode at or below one already uploaded, so this is one-way: every number
below the last upload is now spent, and the alternative (a small sequential
counter) is no longer available. Always build a release with the flags:

    flutter build appbundle --release $(sh tool/version.sh)

A flagless `flutter build` silently uses pubspec's fallback, which is a SMALLER
number than any real upload and will be rejected by Play, or, worse, accepted
into a track you did not mean. Treat a release built without the flags as
unusable rather than trying to reconcile it.

## Compile-time vs runtime: the pair that catches a stale library

    AIS_VERSION        what you were COMPILED against   (ais.h)
    ais_version()      what you are RUNNING             (the loaded libais)
    ais_version_number()  the same as an integer: major*1000000 + minor*1000 + patch

This is the same pair SQLite exposes (`SQLITE_VERSION` / `sqlite3_libversion()`)
and zlib exposes (`ZLIB_VERSION` / `zlibVersion()`), and for the same reason:
a shared library is not necessarily the one you built against.

It exists because it already went wrong. The Flutter bundle linked a `libais.so`
from 15 July against engine sources from 30 July, the About screen showed no
version at all, and two acceptance testers filed bugs that had been fixed
a fortnight earlier. Nothing in the product could have told them.

Two defences, and both are wanted:

- **The build dependency**: the Flutter bundle must not be able to link a stale
  `libais.so` in the first place. This is the real fix.
- **The runtime check**: the app reads `ais_version()` and shows it. This is the
  backstop, because it fires for people who run the app rather than build it.

The Dart binding looks the symbol up **lazily, inside the method, in a
try/catch** rather than as a `static final`. An eager binding throws at field
initialisation and takes the whole class down when the symbol is absent, which
would make an old library a crash instead of a message. Absent means the About
screen says `engine: unknown`.

## The on-disk format is versioned separately

`AIS_FORMAT_VERSION` (`c/common.h`) is written to `INDEX/version`. `store_open`
refuses an index newer than it understands, loudly, rather than misreading it,
and stamps an older one forward.

Data outlives code, so this number moves only when the canonical store line
changes shape, not when the library or the release moves. It is currently 4
(v1 had no `ts`, v2 added a local `ts`, v3 made it UTC with a trailing `Z`, v4
added the per-record clocks `mts`/`sts`/`katt` that decide what a delete means).
Blob names carrying a random tag did NOT move it: the store line keeps its shape,
a longer string in the value field reads correctly on any binary, and bumping
would lock un-upgraded devices out of a shared index directory for no gain.

Two things follow that are easy to get wrong:

- The stamp is applied **on open**, so the moment one binary touches a shared
  index directory, older binaries are locked out of it. That only bites a shared
  directory (no sync path transports `INDEX/version`), but it means "upgrade one
  device to try it" is not safe for a Syncthing'd index.
- Anything that changes the *encoding* of a field, not just its meaning, is a
  format change even if the line still has four parts. Appending a counter to the
  timestamp is the worked example: `store_looks_like_ts` requires `p[20]` to be
  `|` or NUL, so an older reader takes the timestamp for the keys field, every
  field shifts right, the value absorbs the real keys, its content hash changes,
  and the next compaction rebuilds `idx/` from the corrupted field and destroys
  the user's tags. One such line reaching one un-upgraded device is silent,
  permanent loss. See `MERGE.md`.

## The wire is versioned separately again

`AIS_SYNC_PROTO` (`c/sync.h`) and `AIS_FRAME_VER` (`c/sync.c`) gate the sealed payload and the
bundle frame. A mismatch fails loudly with "update both", which is the correct
shape: a sync that silently does less than asked is worse than one that refuses.

For the merge STREAM there is no version byte: extensibility comes from
`--import` refusing verbs it does not know, and the release rule that follows
is in `MERGE.md`.

## Where the version shows

- `ais --version`
- `/api/version` (`serve.c`); both web pages fetch it into the version line of their menu
- Flutter's About: `AIS 0.3.10 (249) · engine: … · index format: v4`, copyable,
  because the first thing a bug report needs is which of the four numbers moved.

## Cutting a release

The tag is the release. Everything below exists because the tag is also what
five other files quote, and a tag pushed before they agree ships a build that
names the previous version.

**1. Gate.** `AIS_UT_ANDROID32=1 make ut` green (the variable adds the app on
32-bit ARM, which an everyday run skips while the FFI seam is unchanged), then `make codeut-asan` and `make codeut-ubsan`
(the pre-push hook and `sanitizers.yml` run the last two, `make hooks` installs
the hook). Build from a clean tree: `AIS_VERSION` is stamped at compile time, and only
`main.o` is rebuilt when it changes (`version.stamp`), so `ais.o`, which holds
`ais_version()` behind `/api/version` and the MCP `serverInfo`, keeps the old
string and `./ais --version` would not show it. `make clean` first.

**2. The bump commit,** `release: vX.Y.Z`, moving the six places that carry the
number in text:

| File | What |
| --- | --- |
| `app/flutter/lib/version.dart` | the `APP_VERSION` / `APP_BUILD` defaults |
| `app/flutter/pubspec.yaml` | `version: X.Y.Z+BUILD` |
| `doc/dev/PACKAGING.md` | the `make AIS_VERSION=` line and the tarball URL |
| `packaging/aur/PKGBUILD` | `pkgver` |
| `packaging/obs/` | `sh packaging/obs/release.sh X.Y.Z` rewrites `ais.spec`, `ais.dsc` and both changelogs once the tag tarball exists |
| `doc/ROADMAP.md` | the "Known gaps, as of" heading and the release chores under it |

`flutter.yml` fails the build if the first two disagree with each other. Nothing
checks the other four.

The same commit carries the release notes: `scripts/release-notes.sh vX.Y.Z`
prepends the commit subjects since the previous tag to `doc/RELEASE_NOTES.md`;
edit them down. `release.yml` publishes that entry as the GitHub release body,
and falls back to the raw commit subjects when the tag has none.

**3. The tag,** annotated, its body in three sections: FIX (what was broken),
PARITY (what one front end gained that another already had), DESIGN (what
changed on screen). `git push --follow-tags`.

**4. What the tag does.** `release.yml` builds and publishes: Linux x86_64 and
arm64, macOS arm64, Windows x86_64 (cross-compiled with MinGW-w64), each a zip
plus `.sha256`, the Windows `-setup.exe` (built by `iscc` on a Windows runner)
plus `.sha256`, the Android `.apk`, `-arm64-v8a.apk` and `.aab`, and
`ais-vX.Y.Z.mcpb`, the MCP Bundle made from those zips by `scripts/mcpb.sh`.
Both workflows pin Flutter deliberately (currently 3.44.1); raise that pin and
`android/`'s Gradle wrapper together, never one alone. The same tag runs
`flutter.yml`'s `ios-release` job, which signs an ipa and uploads it to
TestFlight; it is not attached to the GitHub release.

**The artifacts are stamped from the tag, not from `git describe`.** Describe adds
`-dirty` whenever anything in the checkout has been touched, and the suite the
release job runs resolves Dart packages, which can rewrite a tracked lockfile.
v0.3.19 shipped as `ais 0.3.19-dirty`, in a directory named after it, so its
binaries could not name the commit they came from. `release.yml` passes
`AIS_VERSION` from `GITHUB_REF_NAME`, `scripts/dist.sh` honours it, and the
Flutter layer now resolves with `--enforce-lockfile` so a moved transitive
version fails the build instead of quietly editing a tracked file.

**If the tagged build fails,** fix the cause, move the tag onto the fix commit
(`git tag -f`, `git push -f origin vX.Y.Z`) and let it rebuild. Both v0.3.17 and
v0.3.19 needed that, which is the reason the toolchain is pinned at all. Check
the run rather than assuming: `gh run list --workflow=release.yml`.

One failure shape needs no fix: a macOS job (the macOS build, the signed iOS
upload) shown as cancelled after exactly fifteen minutes with no log. GitHub had
no macOS runner to give it and gave up; the Linux jobs finished. v0.3.31 hit
this on both workflows at once. `gh run rerun <id> --failed` reruns only those
jobs, and the publish step then runs with the artifacts the first attempt kept.

**5. What stays manual.** Uploading the `.aab` to Play (`ANDROID_RELEASE.md`);
submitting the iPhone build to the App Store, which is one command after the
What's New text is committed (`IOS_RELEASE.md`, "The App Store");
and the AUR: the reference `PKGBUILD` moves with this repo, the copy users
install lives in the AUR repository and needs the same `pkgver`, `pkgrel=1` and a
regenerated `.SRCINFO`; and the OBS checkout, which takes the files
`packaging/obs/release.sh` wrote (`packaging/obs/README.md`).

The official MCP Registry is not manual: the release job's last step publishes
the tag's entry from the `.mcpb` sidecar it just built, logging in by GitHub
OIDC, and skips a version the registry already lists, so a re-run cannot fail
there. If that step is red the GitHub release is still up, and the entry is
published by hand: `sh scripts/registry.sh vX.Y.Z > server.json`, then
`MCP_GITHUB_TOKEN=$(gh auth token) mcp-publisher login github` (as Anode1) and
`mcp-publisher publish`. The token form is the one that works at a terminal:
the plain device-code login fails with `incorrect_device_code` on every try
here (registry issue 1543). The entry names the `.mcpb` by URL and SHA-256,
so it is published after the file exists, never before.

winget is not manual either once the repository secret `WINGET_TOKEN` exists:
the `winget` job opens the update pull request to microsoft/winget-pkgs from
the published `-setup.exe` (`installer/winget/README.md`). If it is red or the
secret is absent, `sh scripts/winget-submit.sh vX.Y.Z` does the same by hand.
