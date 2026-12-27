#include <stdio.h>
#include <string.h>
#include <unistd.h>

static const struct client {
    const char *name;
    const char *title;
    const char *hint;
} clients[] = {
    {"agy", "--title=AGY", "Install the official AGY CLI (agy)."},
    {"codex", "--title=Codex", "Install Codex with: npm install -g @openai/codex"},
    {"claude", "--title=Claude Code", "Install Claude Code with: npm install -g @anthropic-ai/claude-code"},
};

static const char pane_script[] =
    "bin=$(command -v \"$1\") || bin=\"$HOME/.local/bin/$1\"\n"
    "if [ -f \"$bin\" ] && [ -x \"$bin\" ]; then exec \"$bin\"; fi\n"
    "printf '%s\\n' \"$1 was not found.\" \"$2\" "
    "\"Put $1 in PATH or $HOME/.local/bin, then reopen this pane.\"\n"
    "exec /bin/sh -i";

int main(int argc, char **argv) {
    const int pane = argc == 3 && strcmp(argv[1], "--pane") == 0;
    if (argc == 2 || pane) {
        for (size_t i = 0; i < sizeof clients / sizeof *clients; ++i) {
            const struct client *client = &clients[i];
            if (strcmp(argv[pane ? 2 : 1], client->name) != 0) continue;
            if (pane) {
                execl("/bin/sh", "sh", "-lc", pane_script, "claw-ai-terminal",
                      client->name, client->hint, (char *)NULL);
                perror("/bin/sh");
            } else {
                execl("/usr/bin/foot", "foot", "--config=/opt/claw-sdl-launcher/integration/foot.ini",
                      "--app-id=claw-terminal", client->title, "--fullscreen", "--term=xterm-256color",
                      "--override=font=DejaVu Sans Mono:pixelsize=24",
                      "/opt/claw-sdl-launcher/integration/ai-panes.sh", client->name, (char *)NULL);
                perror("/usr/bin/foot");
            }
            return 1;
        }
    }
    fputs("Usage: claw-ai-terminal [--pane] agy|codex|claude\n", stderr);
    return 2;
}
