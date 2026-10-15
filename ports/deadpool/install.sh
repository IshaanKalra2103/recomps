#!/bin/zsh
# Build Deadpool Recompiled from your own copy of Deadpool (2013, PC/Steam).
# Nothing from the game is downloaded or shipped: the recompiler reads your Binaries/ folder and
# the build happens on this Mac.
#
# usage: ./install.sh [path to your Deadpool folder (the one containing Binaries/DP.exe)]
set -euo pipefail
cd "${0:A:h}"

game=${1:-}
if [[ -z $game ]]; then
    read "game?Path to your Deadpool folder (contains Binaries/DP.exe): "
fi
game=${game:A}
if [[ ! -f "$game/Binaries/DP.exe" ]]; then
    echo "error: $game/Binaries/DP.exe not found - point this at the PC game's install folder"
    exit 1
fi

if [[ $(uname -m) != arm64 ]]; then
    echo "error: Apple Silicon Mac required"
    exit 1
fi
if ! xcode-select -p >/dev/null 2>&1; then
    echo "error: install Xcode's command line tools first: xcode-select --install"
    exit 1
fi
missing=()
for tool in cmake ninja uv; do
    command -v $tool >/dev/null || missing+=($tool)
done
brew list sdl3 >/dev/null 2>&1 || missing+=(sdl3)
if (( ${#missing} )); then
    if ! command -v brew >/dev/null; then
        echo "error: missing ${missing[*]}; install Homebrew (https://brew.sh) or these tools"
        exit 1
    fi
    echo "Installing with Homebrew: ${missing[*]}"
    brew install ${missing[@]}
fi

echo "[1/3] Recompiling your game's code (a minute or so)..."
uv run python -I tools/recompile.py "$game/Binaries" generated
echo "[2/3] Building (a few minutes)..."
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo >/dev/null
ninja -C build
echo "[3/3] Packaging..."
DEADPOOL_GAME="$game" zsh tools/package.sh

# Remember the game folder for the app.
support=~/Library/Application\ Support/DeadpoolRecomp
mkdir -p "$support"
print -r -- "$game" > "$support/game_path.txt"
echo
echo "Done: $(pwd)/dist/Deadpool.app (move it to /Applications if you like)"
