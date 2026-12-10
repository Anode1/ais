#!/bin/sh
# winget-submit.sh -- open the microsoft/winget-pkgs pull request that adds a
# published release's manifests (scripts/winget.sh writes them):
#   sh scripts/winget-submit.sh v0.3.48
#   sh scripts/winget-submit.sh v0.3.48 FILE.sha256     # local sidecar
# Needs gh logged in (or GH_TOKEN, scope public_repo) as the owner of a fork of
# winget-pkgs, and jq. It makes one commit on top of Microsoft's master, on the
# fork's branch Anode1.AIS-X.Y.Z, through the API, so nothing is cloned and the
# fork's own master may be stale. A version winget already has is skipped, and
# so is one whose open pull request holds these same files, so a re-run cannot
# fail here; when the files differ the open pull request's branch is replaced.
set -e
[ $# -ge 1 ] || { echo "usage: winget-submit.sh vX.Y.Z [SHA256FILE]" >&2; exit 2; }
tag=$1; version=${tag#v}
up=microsoft/winget-pkgs
path=manifests/a/Anode1/AIS/$version
branch=Anode1.AIS-$version
title="New version: Anode1.AIS version $version"

dir=$(mktemp -d); trap 'rm -rf "$dir"' EXIT
sh "$(dirname "$0")/winget.sh" "$tag" "$dir" $2

if gh api "repos/$up/contents/$path" >/dev/null 2>&1; then
  echo "winget already has Anode1.AIS $version"; exit 0
fi
user=$(gh api user --jq .login); fork=$user/winget-pkgs
open=$(gh pr list -R "$up" --author "$user" --head "$branch" --state open --json url --jq '.[].url')
if [ -n "$open" ]; then
  same=1
  for f in "$dir"/*.yaml; do
    gh api -H 'Accept: application/vnd.github.raw' "repos/$fork/contents/$path/${f##*/}?ref=$branch" 2>/dev/null \
      | cmp -s - "$f" || same=0
  done
  [ $same -eq 0 ] || { echo "already open: $open"; exit 0; }
fi

base=$(gh api "repos/$up/git/ref/heads/master" --jq .object.sha)
basetree=$(gh api "repos/$up/git/commits/$base" --jq .tree.sha)
tree=$(for f in "$dir"/*.yaml; do
         jq -n --arg p "$path/${f##*/}" --rawfile c "$f" '{path:$p,mode:"100644",type:"blob",content:$c}'
       done | jq -s --arg b "$basetree" '{base_tree:$b,tree:.}' \
            | gh api -X POST "repos/$fork/git/trees" --input - --jq .sha)
commit=$(jq -n --arg m "$title" --arg t "$tree" --arg p "$base" '{message:$m,tree:$t,parents:[$p]}' \
         | gh api -X POST "repos/$fork/git/commits" --input - --jq .sha)
if [ -n "$open" ]; then
  gh api -X PATCH "repos/$fork/git/refs/heads/$branch" -f sha="$commit" -F force=true >/dev/null
  echo "updated: $open"; exit 0
fi
gh api -X DELETE "repos/$fork/git/refs/heads/$branch" >/dev/null 2>&1 || true
gh api -X POST "repos/$fork/git/refs" -f ref="refs/heads/$branch" -f sha="$commit" >/dev/null

cat > "$dir/body.md" <<EOF
## 📖 Description

$title: the Inno Setup installer, per user. https://github.com/Anode1/ais/releases/tag/$tag

Generated from the release by https://github.com/Anode1/ais/blob/main/scripts/winget.sh; the hash is the release's own .sha256 asset.

## ✅ Checklist

- [x] Signed the [Contributor License Agreement](https://cla.opensource.microsoft.com)
- [ ] Linked to an issue (if applicable)

## 📦 Manifest Checklist

- [x] Checked that there aren't other open [pull requests](https://github.com/microsoft/winget-pkgs/pulls) for the same manifest update/change
- [x] This PR only modifies one (1) manifest
- [ ] Validated manifest locally with \`winget validate --manifest <path>\`
- [ ] Tested manifest locally with \`winget install --manifest <path>\`
- [x] Manifest conforms to the [1.12 schema](https://github.com/microsoft/winget-pkgs/tree/master/doc/manifest/schema/1.12.0)
EOF
gh pr create -R "$up" --base master --head "$user:$branch" --title "$title" --body-file "$dir/body.md"
