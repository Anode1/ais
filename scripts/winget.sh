#!/bin/sh
# winget.sh -- write the three winget manifests for a published release into
# OUTDIR. The package is the Inno Setup installer (installer/winget/README.md):
#   sh scripts/winget.sh v0.3.48 OUTDIR                 # hash from the release's .sha256
#   sh scripts/winget.sh v0.3.48 OUTDIR FILE.sha256     # local sidecar
# ReleaseDate is the tag's commit date, so the tag must exist in this checkout.
# scripts/winget-submit.sh opens the pull request from what this writes.
set -e
[ $# -ge 2 ] || { echo "usage: winget.sh vX.Y.Z OUTDIR [SHA256FILE]" >&2; exit 2; }
tag=$1; version=${tag#v}; out=$2
case $version in
  *[!0-9.]*|.*|*.|*..*|"") echo "winget: $tag is not vX.Y.Z" >&2; exit 2;;
esac
url="https://github.com/Anode1/ais/releases/download/$tag/ais-$tag-windows-x86_64-setup.exe"
if [ -n "$3" ]; then sha=$(cut -d' ' -f1 < "$3"); else sha=$(curl -fsSL "$url.sha256" | cut -d' ' -f1); fi
[ ${#sha} -eq 64 ] || { echo "winget: no sha256 in ${3:-$url.sha256}" >&2; exit 1; }
sha=$(printf %s "$sha" | tr a-f A-F)
date=$(git log -1 --format=%cs "$tag")
mkdir -p "$out"

cat > "$out/Anode1.AIS.yaml" <<EOF
# yaml-language-server: \$schema=https://aka.ms/winget-manifest.version.1.12.0.schema.json
PackageIdentifier: Anode1.AIS
PackageVersion: $version
DefaultLocale: en-US
ManifestType: version
ManifestVersion: 1.12.0
EOF

cat > "$out/Anode1.AIS.installer.yaml" <<EOF
# yaml-language-server: \$schema=https://aka.ms/winget-manifest.installer.1.12.0.schema.json
PackageIdentifier: Anode1.AIS
PackageVersion: $version
InstallerType: inno
Scope: user
UpgradeBehavior: install
Commands:
  - ais
ProductCode: '{BE2750EB-72A2-4016-AFD0-98818CBB51E7}_is1'
ReleaseDate: $date
Installers:
  - Architecture: x64
    InstallerUrl: $url
    InstallerSha256: $sha
ManifestType: installer
ManifestVersion: 1.12.0
EOF

cat > "$out/Anode1.AIS.locale.en-US.yaml" <<EOF
# yaml-language-server: \$schema=https://aka.ms/winget-manifest.defaultLocale.1.12.0.schema.json
PackageIdentifier: Anode1.AIS
PackageVersion: $version
PackageLocale: en-US
Publisher: Vasili Gavrilov
PublisherUrl: https://github.com/Anode1
PublisherSupportUrl: https://github.com/Anode1/ais/issues
PackageName: AIS
PackageUrl: https://github.com/Anode1/ais
License: GPL-2.0-or-later OR MIT
LicenseUrl: https://github.com/Anode1/ais/blob/main/COPYING
Copyright: Copyright (C) Vasili Gavrilov
ShortDescription: Save links, notes and passwords under your own tags. Offline, no account.
Description: >-
  AIS files a link, a note, a file path or a password under the keys you
  choose and recalls it by any of them. The store is plain text on your own
  machine: no server, no account, nothing leaves the computer. One native
  engine, under a megabyte, with a command line (ais) and a GUI in the
  browser, opened from the Start menu. The same index syncs with the Android
  and iPhone apps over the local network, and an MCP server (ais --mcp) gives
  an AI agent read access to it.
Moniker: ais
Tags:
  - notes
  - bookmarks
  - search
  - index
  - plain-text
  - pkm
  - offline
  - mcp
ReleaseNotesUrl: https://github.com/Anode1/ais/releases/tag/$tag
ManifestType: defaultLocale
ManifestVersion: 1.12.0
EOF
