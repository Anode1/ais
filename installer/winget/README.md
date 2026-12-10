# winget manifests

The package `Anode1.AIS` in the Windows Package Manager community repository
([microsoft/winget-pkgs](https://github.com/microsoft/winget-pkgs)), so users
can `winget install Anode1.AIS`. `scripts/winget.sh` writes a version's three
manifests from the published release and `scripts/winget-submit.sh` opens the
pull request; `release.yml` runs the second on every tag. The build does not
use these files.

From 0.3.48 the package is the Inno Setup installer,
`ais-v<x.y.z>-windows-x86_64-setup.exe` (`../ais.iss`): `InstallerType: inno`,
`Scope: user`, `ProductCode: '{BE2750EB-72A2-4016-AFD0-98818CBB51E7}_is1'`
(Inno's AppId plus `_is1`), no switches (winget knows Inno's silent ones).
winget runs it silently, so both of its tasks apply: the Start menu entry and
the Desktop icon for the launcher, and `ais` on the user's PATH. A GUI needs
the Start menu entry, and a portable package cannot create one.

0.3.36, the first version merged (2026-12-10), is the release zip as a
portable package: `ais` and the since-removed native window as command
aliases. winget refuses to upgrade across installer types, so a machine with
0.3.36 needs `winget uninstall Anode1.AIS` before installing a later version.

`0.3.36/` holds that version's manifests, written by hand, and `0.2.3/` an
installer manifest from before the Windows build was dropped and recovered,
its `InstallerUrl` dead. Both are kept as history; later versions have no
directory here.

## A new version

The `winget` job in `release.yml` opens the pull request after the release is
published. It needs the repository secret `WINGET_TOKEN`, a personal access
token of the fork's owner with `public_repo` scope, and skips with a notice
when the secret is absent. By hand, with `gh` logged in as that owner:

```
sh scripts/winget-submit.sh v<x.y.z>
```

It takes `InstallerSha256` from the release's `-setup.exe.sha256` asset and
`ReleaseDate` from the tag's commit, commits the three files at
`manifests/a/Anode1/AIS/<x.y.z>/` on top of Microsoft's master, on the fork's
branch `Anode1.AIS-<x.y.z>`, and opens the pull request. A version winget
already has is skipped; an open pull request is left alone when it holds the
same files and its branch is replaced when they differ. Microsoft's CI
downloads the installer, checks the hash and installs it. 0.3.48 (pull
request 502188), the first update and the one that changed the installer
type, needed a moderator's approval and merged 93 minutes after it was
opened; an update that changes nothing but the version has not been observed.

The package text (description, tags) is in `scripts/winget.sh`.

## Validate (on Windows, with winget installed)

```
sh scripts/winget.sh v<x.y.z> out
winget validate --manifest out
winget install  --manifest out
```

The installer is not code-signed; the roadmap's SignPath item covers that.
