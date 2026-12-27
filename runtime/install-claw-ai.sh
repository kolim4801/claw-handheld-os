#!/bin/sh
set -eu

[ "$#" -eq 1 ] || exit 2
target=$(realpath "$1")
case "$target" in /var/lib/claw-graphics/buildroot-nvme.*/ai-update.*) ;; *) exit 2 ;; esac
case "$(findmnt -nro SOURCE --mountpoint "$target")" in /dev/loop[0-9]*) ;; *) exit 2 ;; esac

printf '%s\n' \
    'Install the desired local clients as claw in the app runtime.' \
    'AGY: install the official agy executable in /home/claw/.local/bin.' \
    'Codex: npm install -g @openai/codex' \
    'Claude Code: npm install -g @anthropic-ai/claude-code' \
    'Ensure agy, codex and claude are in PATH or /home/claw/.local/bin.'
