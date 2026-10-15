#!/bin/zsh
# Run the recompiled game with a wall-clock limit; output goes to build/run.log too.
# usage: tools/run.sh [seconds] [extra args...]
secs=${1:-60}; shift
# Game folder: $DEADPOOL_GAME, else the one the app/installer remembered.
game=${DEADPOOL_GAME:-$(cat ~/Library/Application\ Support/DeadpoolRecomp/game_path.txt 2>/dev/null)}
[[ -f $game/Binaries/DP.exe ]] || { echo "set DEADPOOL_GAME to your Deadpool folder"; exit 1; }
./build/DeadpoolRecomp --game $game "$@" > build/run.log 2>&1 &
pid=$!
( sleep $secs; kill -9 $pid 2>/dev/null ) &
killer=$!
wait $pid
code=$?
kill $killer 2>/dev/null
echo "exit code: $code"
