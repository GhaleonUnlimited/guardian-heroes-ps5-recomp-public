#!/bin/sh
# Generates src/ps5/gh_ps5_title_patch.inc and gh_ps5_trig_patch.inc from YOUR OWN game files.
# Usage: tools/ps5/gen-patches.sh <path to the game's media folder>
# The generated files contain bytes of the game's textures: they are git-ignored, never commit or share them.
set -e
media="${1:?usage: gen-patches.sh <game>/media}"
here="$(cd "$(dirname "$0")" && pwd)"
out="$here/../../src/ps5"
python3 "$here/gentitle.py" --media "$media" --out "$out"
python3 "$here/gentrig.py" --media "$media" --out "$out"
