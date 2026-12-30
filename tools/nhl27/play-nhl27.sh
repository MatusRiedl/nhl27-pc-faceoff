#!/usr/bin/env bash
# Starts NHL 27 on Linux and macOS (experimental): the emulator next to this file, with the settings in nhl27.env.
#   ./play-nhl27.sh [game folder]        the folder that holds eboot.bin; it is remembered in game_path.txt
# Your own settings: a file my.env with KEY=VALUE lines. Log: play_log.txt, the run before it: play_log_previous.txt.
set -u
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$here" || exit 1
saved="$here/game_path.txt"
game="${1:-}"
[ -z "$game" ] && [ -f "$saved" ] && IFS= read -r game < "$saved"
if [ -z "$game" ]; then
	printf 'NHL 27 game folder (the one that holds eboot.bin): '
	IFS= read -r game || exit 1
fi
[ "$(basename "$game")" = "eboot.bin" ] && game="$(dirname "$game")"
game="$(cd "$game" 2>/dev/null && pwd)" || { echo "This folder was not found."; exit 1; }
[ -f "$game/eboot.bin" ] || { echo "No eboot.bin in $game."; exit 1; }
printf '%s\n' "$game" > "$saved"

size=1920x1080
for file in nhl27.env my.env; do
	[ -f "$file" ] || continue
	while IFS= read -r line || [ -n "$line" ]; do
		line="${line%$'\r'}"
		case "$line" in
			"" | \#*) ;;
			SCREEN=[0-9]*x[0-9]*) size="${line#SCREEN=}" ;;
			[A-Z]*=*) export "${line?}" ;;
		esac
	done < "$file"
done
# macOS: the graphics layer (Vulkan on Metal) comes with the package.
if [ "$(uname -s)" = "Darwin" ] && [ -f "$here/libMoltenVK.dylib" ]; then
	export SDL_VULKAN_LIBRARY="$here/libMoltenVK.dylib"
fi
[ -f play_log.txt ] && mv -f play_log.txt play_log_previous.txt
echo "Starting NHL 27 from $game. The log goes to play_log.txt."
"$here/kyty_emulator" --game "$game" --screen-width "${size%x*}" --screen-height "${size#*x}" --redzone > play_log.txt 2> play_log_errors.txt
code=$?
[ $code -eq 0 ] || echo "The game stopped with code $code. Please add play_log.txt and play_log_errors.txt to your report."
exit $code
