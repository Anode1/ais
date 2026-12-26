# Publishing the Android app

The runbook for getting a build onto a phone, into Play, and onto F-Droid. The
version numbers it uses come from the git tag; the release procedure that
produces the tag is in [`VERSIONING.md`](VERSIONING.md).

Order, and the test stage is not optional:

    build -> test on a real device -> Play closed test (14 days) -> production

## 0. The keystore, made once and kept forever

Without a keystore the release build falls back to gradle's debug key. That
installs, but it is **not upgradeable**: a fresh CI runner mints a new debug key
every run, so Android refuses to install one such release over another. A real
download needs your own key, and the same key forever.

    keytool -genkey -v -keystore ~/ais/PRIVATE/ais-signing/android/ais-release.jks -keyalg RSA -keysize 2048 \
            -validity 10000 -alias ais

Lose it and the app can never be updated again. Back it up off the machine, and
never commit it: `key.properties` and `*.jks` are git-ignored. Local release
builds read `app/flutter/android/key.properties`, copied from
`key.properties.example`.

For CI, four secrets under Settings -> Secrets and variables -> Actions, which
the `android` job turns back into `key.properties` at build time:

- `ANDROID_KEYSTORE_BASE64`, the keystore encoded with `base64 -w0
  ~/ais/PRIVATE/ais-signing/android/ais-release.jks` (macOS: `base64 -i`). Setting this one is what flips the job
  from debug to release signing.
- `ANDROID_STORE_PASSWORD`, `ANDROID_KEY_ALIAS` (e.g. `ais`), `ANDROID_KEY_PASSWORD`.

## 1. Get a release-signed bundle

**A. Take the one CI built (recommended).** Every tag attaches
`ais-<tag>-android.apk` (sideload, GitHub), `ais-<tag>-android-arm64-v8a.apk`
(IzzyOnDroid, which takes at most 30 MB) and `ais-<tag>-android.aab` (the Play
upload format), each with a `.sha256`, signed with the upload key from the
`ANDROID_*` secrets. Download and go to step 2.

**B. Build it locally:**

```sh
cd app/flutter
flutter build appbundle --release $(sh tool/version.sh)
# output: build/app/outputs/bundle/release/app-release.aab
flutter build apk --release $(sh tool/version.sh)   # the .apk step 2 installs
```

Two ways that goes wrong, both silent:

- **Without the version flags** the build takes pubspec's fallback versionCode,
  which is far below anything already uploaded, and Play rejects it or accepts it
  into a track you did not mean. `tool/version.sh` derives both numbers from the
  tag; see `VERSIONING.md`.
- **Without `android/key.properties`** the release build falls back to the debug
  keystore, and Play rejects the bundle as signed with the wrong key. Copy
  `android/key.properties.example` and point it at your keystore. Verify before
  uploading: `keytool -printcert -jarfile <the.aab> | grep SHA1` must show the
  upload cert.

Play App Signing holds the key that signs what users download; the upload key
only signs what you hand to Play.

## 2. Test on a real device

```sh
adb install -r build/app/outputs/flutter-apk/app-release.apk
```

Exercise recall, add, switching the store, and the mic. Device setup and the mic
permission flow are in [`../android-install.md`](../android-install.md). For
wider testers before Play, Firebase App Distribution or Play internal testing.

The CI android job fails if `lib/arm64-v8a/libais.so` is missing from the apk,
which is what a native build that dropped the engine looks like. A local build
has no such guard: check the apk if you built one by hand.

## 3. Create the app in the Play Console

- Create app: name `AIS`, package `com.aisindex.ais`, free.
- Store listing text, the icon, the feature graphic and which screenshots to use
  are in [`../public-text.txt`](../public-text.txt), ready to paste. When a
  listing change passes review, compare the public page with the files: on
  2026-12-25 Play still served the full description of 2026-10-09.
- Content rating, Data safety, target-API statement, and the privacy-policy URL
  (`PRIVACY.md` in this repo).

An account costs $25 once. A **personal** account created after late 2023 must
pass the closed test below before production unlocks; an **organization** account
skips it but needs D-U-N-S verification.

## 4. Closed testing: 12 testers, 14 continuous days

What Google counts is installs **through Play**, so the GitHub `.apk` is
invisible to this process and counts for nothing.

- Testing > Closed testing: create a track, upload the `.aab`.
- An upload alone is a draft. In the App bundle explorer it shows as Inactive
  until a release on the track carries it: on the track, Create new release (or
  open the draft), add the bundle, paste the tag's entry from
  `doc/RELEASE_NOTES.md` as the release notes, Next, then Save and publish (older
  consoles: Review release, Start rollout). The previous build stays Active until
  the new one rolls out; testers get the update from Play within hours.
- Publishing puts the release into review ("Changes in review"), which on a closed
  track takes hours to a couple of days. If the track then shows **Start full
  rollout**, the release went out at a percentage and only that share of testers
  gets it: press it. A staged rollout buys nothing on a track of 100 testers, and
  the tester who asked for a fix may be in the share that never receives it.
- Add the testers' Google-account emails (or a Google Group) and send them the
  opt-in link; each accepts and installs AIS from Play.
- Keep at least 12 opted in for 14 straight days. An opt-out drops the count and
  effectively pauses the clock, and opening the app a few times is the engagement
  the production review looks for.

12 is a hard floor (it was 20 when AIS passed): plan on recruiting 15 real
people, each on their own account and device. This is the Android twin of
TestFlight.

The test is over once Production unlocks, and enrolled testers see a Beta badge
on the listing for as long as they stay on the track's tester list. AIS's track
(Alpha, last release build 460) was paused and its tester list emptied on
2026-11-04; everyone updates from Production.

## 5. Production

The Console unlocks Production after the 14 days. The production questionnaire
this step expected never appeared: Production opened, and build 477 (0.3.27)
went to review there on 2026-09-15. The Console's own checklist is the source of
truth if any of this has moved.

Every later build is an update: Production > Create new release, upload that
tag's `ais-vX.Y.Z-android.aab`, publish, and it goes to review.

## 6. IzzyOnDroid and F-Droid, in parallel

Both read the listing from `fastlane/metadata/android/en-US/` in this
repository (text, icon, feature graphic, screenshots; `scripts/play-shots.sh`
builds the images).

**IzzyOnDroid** refused the app on 2026-09-30 (request 647 on its Codeberg
tracker): its AI policy has a threshold on LLM assistance, and the level
declared truthfully in the request ("Substantial") is above it. Do not re-file;
the policy, not the app, is the reason. The `…-arm64-v8a.apk` on each release
stays: Obtainium installs from the release page with no gatekeeper (README,
Download).

**F-Droid** builds **from source** on their own infrastructure, holding no key of
ours, so it needs the app and its dependencies to be FOSS (GPLv2 plus Monocypher
under CC0/BSD: fine). Submit the metadata recipe to `fdroiddata`, or self-host an
F-Droid repo and publish the `.apk` there. This is the free-software front door
and it is independent of Play. Its inclusion policy has no AI rule (read
2026-12-25), but [admin issue 710](https://gitlab.com/fdroid/admin/-/issues/710)
proposes a "VibeCoded" label and names `AGENTS.md` as a sign: check its state
before submitting.

## Appendix: automate the upload later

The Play Developer API can push the `.aab` from CI once the app exists in the
Console and has had one build uploaded by hand: the API updates an app, it cannot
create the first one or pass the tester gate.

- Play Console > Setup > API access: link a Google Cloud project, create a
  service account, grant it release permission on your tracks.
- Download its JSON key and add it as a CI secret, e.g.
  `PLAY_SERVICE_ACCOUNT_JSON`.

```sh
fastlane supply --package_name com.aisindex.ais \
  --aab dist/ais-<tag>-android.aab --track internal \
  --json_key "$PLAY_SERVICE_ACCOUNT_JSON_FILE"
```

Gate that step on the secret being present, as the keystore step is, so forks and
unconfigured runs skip it. The Gradle Play Publisher plugin
(`com.github.triplet.play`) is the same API configured in Gradle instead.

Never automatable: account ownership and identity verification, recruiting and
keeping the testers, and the first production review.
