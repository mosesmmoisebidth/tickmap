#!/usr/bin/env bash
# Publishes web/ (the app, with the prebuilt .wasm) to the gh-pages branch, which GitHub
# Pages serves at https://<user>.github.io/tickmap/. Cross-origin isolation on Pages comes
# from web/coi-serviceworker.js, since Pages cannot send custom headers.
set -euo pipefail
cd "$(dirname "$0")/.."
git subtree split --prefix web -b gh-pages-tmp >/dev/null
git push origin gh-pages-tmp:gh-pages --force
git branch -D gh-pages-tmp >/dev/null
