#!/bin/sh
set -eu

for dir in /usr/local/bin "$HOME/.bun/bin" "$HOME/.npm-global/bin" "$HOME/.local/bin"; do
    case ":${PATH:-}:" in
        *:"$dir":*) ;;
        *) PATH="$dir${PATH:+:$PATH}" ;;
    esac
done
export PATH

fallback() {
    case "$1" in
        agy) hint="Install the official AGY CLI as $HOME/.local/bin/agy." ;;
        codex) hint='Install with npm install -g @openai/codex.' ;;
        claude) hint='Install with npm install -g @anthropic-ai/claude-code.' ;;
        *) exit 2 ;;
    esac
    printf '%s\n' "$2" "$hint" "Run '$1' here and follow the sign-in prompts." >&2
    exec "${SHELL:-/bin/sh}" -l
}

layout() {
    count=$(tmux display-message -p -t "$1" '#{window_panes}') || return 0
    case "$count" in
        2|3) tmux select-layout -t "$1" even-horizontal ;;
        4) tmux select-layout -t "$1" tiled ;;
    esac
}

case "${1:-}" in
    pane)
        case "${2:-}" in agy|codex|claude) ;; *) exit 2 ;; esac
        command -v "$2" >/dev/null 2>&1 || fallback "$2" "$2 was not found in PATH."
        "$2" || fallback "$2" "$2 failed with exit status $?."
        ;;
    agy|codex|claude)
        session=$1
        directory=${XDG_RUNTIME_DIR:-$HOME/.cache}
        install -d -m 0700 "$directory" || fallback "$1" "Cannot prepare the tmux socket directory."
        sock=$directory/claw-ai-$session.sock
        export TERMINFO=/usr/share/terminfo
        exec 9>"${sock}.lock"
        flock 9
        if tmux -S "$sock" has-session -t "$session" 2>/dev/null; then
            exec 9>&-
            exec tmux -S "$sock" attach-session -t "$session"
        fi
        integration=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
        export CLAW_AI_SCRIPT="$integration/ai-panes.sh" CLAW_AI_CLIENT="$1"
        export CLAW_AI_PANE_COMMAND='"$CLAW_AI_SCRIPT" pane "$CLAW_AI_CLIENT"'
        case "$1" in agy) title=AGY ;; codex) title=Codex ;; claude) title='Claude Code' ;; esac
        tmux -S "$sock" -f "$integration/ai-panes.tmux.conf" \
            new-session -d -s "$session" -n "$title" "exec $CLAW_AI_PANE_COMMAND" 9>&- || {
            exec 9>&-
            fallback "$1" "Could not start tmux for $1. Check that tmux is installed."
        }
        trap 'tmux -S "$sock" kill-server 2>/dev/null || :' EXIT
        trap 'exit 1' HUP INT TERM
        tmux -S "$sock" set-option -gq @claw-ai-script "$CLAW_AI_SCRIPT"
        tmux -S "$sock" split-window -h -t "$session" "exec $CLAW_AI_PANE_COMMAND" \; \
            split-window -v -t "$session" "exec $CLAW_AI_PANE_COMMAND" \; \
            select-pane -L -t "$session" \; \
            split-window -v -t "$session" "exec $CLAW_AI_PANE_COMMAND" \; \
            select-layout -t "$session" tiled || :
        trap - EXIT HUP INT TERM
        exec 9>&-
        exec tmux -S "$sock" attach-session -t "$session"
        ;;
    add)
        pane=$2
        sock=$(tmux display-message -p -t "$pane" '#{socket_path}')
        exec 9>"${sock}.lock"
        flock 9
        window=$(tmux display-message -p -t "$pane" '#{window_id}')
        count=$(tmux display-message -p -t "$pane" '#{window_panes}')
        if [ "$count" -ge 4 ]; then
            tmux display-message 'Four sessions are already open.'
            exit 0
        fi
        if [ "$count" -eq 3 ]; then split=-v; else split=-h; fi
        tmux split-window "$split" -t "$pane" "exec $CLAW_AI_PANE_COMMAND"
        layout "$window"
        ;;
    remove)
        pane=$2
        window=$(tmux display-message -p -t "$pane" '#{window_id}')
        tmux kill-pane -t "$pane"
        layout "$window"
        ;;
    layout) layout "$2" ;;
    *) exit 2 ;;
esac
