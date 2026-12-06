#!/usr/bin/env bash
# Moves this branch's HA-HMI commits onto an upstream release (default: the newest screens-v* tag) and checks the config.
#   ./ha-hmi-update.sh [screens-vX.Y.Z] [--compile] [--push]
set -euo pipefail

target="" compile=0 push=0
for arg in "$@"; do
  case "$arg" in
    --compile) compile=1 ;;
    --push) push=1 ;;
    screens-v*) target="$arg" ;;
    *) echo "unknown argument: $arg" >&2; exit 2 ;;
  esac
done

cd "$(git rev-parse --show-toplevel)"
if ! git diff --quiet || ! git diff --cached --quiet; then
  echo "Commit or stash your changes first." >&2; exit 1
fi

git remote get-url upstream >/dev/null 2>&1 ||
  git remote add upstream https://github.com/MaxGramser/homeassistant_espscreen.git
git fetch -q upstream --tags

base=$(git describe --tags --abbrev=0 --match 'screens-v*' HEAD)
target=${target:-$(git tag -l 'screens-v*' --sort=-v:refname | head -1)}
version() { git show "$1:packages/core.yaml" | sed -nE 's/^ *SCREEN_FIRMWARE_VERSION: *"([^"]+)".*/\1/p' | head -1; }
echo "On $base (firmware $(version "$base")), moving to $target (firmware $(version "$target"))."
if [[ "$base" == "$target" ]]; then
  echo "Already there."
  (( push || compile )) || exit 0
else
  backup="ha-hmi-on-$base"
  git branch -f "$backup" HEAD
  echo "Old branch kept as $backup. Commits to move:"
  git log --oneline "$base..HEAD"

  if ! git rebase --onto "$target" "$base"; then
    echo
    echo "A conflict: fix the files git names, then 'git add <file>' and 'git rebase --continue'."
    echo "To give up: 'git rebase --abort' (the branch goes back to $backup's state)."
    exit 1
  fi
fi

esphome=${ESPHOME:-$(command -v esphome || echo "$HOME/.local/share/io.esphome.builder/python/bin/esphome")}
"$esphome" config ha-hmi-espscreens.yaml >/dev/null
echo "Config valid on $target."
if (( compile )); then "$esphome" compile ha-hmi-espscreens.yaml; fi

# origin/ha-hmi only ever moves forward: one commit on top of it with exactly this branch's files, so no force-push.
publish() {
  git fetch -q origin ha-hmi
  local commit
  commit=$(git commit-tree "HEAD^{tree}" -p origin/ha-hmi -m "ha-hmi: $target (the tree of $(git rev-parse --short HEAD))")
  git push origin "$commit:refs/heads/ha-hmi"
}
if (( push )); then
  publish
  echo "Pushed. Press Update in Tessera."
else
  echo "Publish with: $0 $target --push"
fi
