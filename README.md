<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="assets/logo-dark.svg">
    <img src="assets/logo-light.svg" alt="clil" width="260">
  </picture>
</p>
<p align="center"><b>C</b>ommand <b>L</b>ine, <b>I</b>ntelligence <b>L</b>ocal<br>A tiny terminal coding agent for LM Studio, Ollama and other local servers</p>

`clil` (Command Line, Intelligence Local) is a coding agent for your terminal that runs entirely on local models
served by [LM Studio](https://lmstudio.ai), [Ollama](https://ollama.com) or another OpenAI- or
Anthropic-compatible server ([how](#other-servers)). It is written in plain C++17 with
no dependencies (no libcurl, no JSON library, no readline), so it stays out of
the way of the model that needs your laptop's RAM and GPU.

```
▀█▄        ██ ▀▀ ██
  ██  ▄█▀▀ ██ ██ ██   clil 0.4.0 · LM Studio 127.0.0.1:1234
▄█▀   ▀█▄▄ ██ ██ ██   qwen/qwen3-coder-30b (ctx 32k) · tools · /help

› add a --verbose flag to main.cpp and make sure it still builds
● read  src/main.cpp
  └ 212 lines
● edit  src/main.cpp
  - static bool quiet = false;
  + static bool quiet = false, verbose = false;
  allow edit? [Y]es / [n]o / [a]lways, or type instructions: y
  └ line 14: -1 +1
● bash  make
  └ exit 0 · 3 lines
Added `--verbose` (sets `verbose`), build passes.
  412 tok · 38.6 tok/s · ctx 3.1k/8k
```

## Why it is light

**On your Mac**
- One binary of about 210 KB. It uses about 10 MB of RAM and no CPU while it waits.
- It talks plain HTTP to the server over raw sockets and streams tokens straight
  to the terminal.
- No runtime and no interpreter. The only background process is an MCP host, and only
  while a shared MCP server is in use (see below).

**On the model**
- Four short tools (`bash`, `read`, `write`, `edit`) and a short system prompt
  keep the fixed prompt to about 500 tokens.
- Tool output is cut down before the model sees it: ANSI colours and progress
  bars are stripped, and long output keeps only its head and tail. Each result
  is capped at about 20% of the context window.
- The history is append-only, so LM Studio's prompt cache keeps working and
  nothing gets re-processed between turns. When the context gets about 75%
  full, clil trims old tool output in one go. If that is not enough, it has
  the model summarize the conversation.
- Reasoning that arrives as `reasoning_content` is sent back with the history, so
  the prompt cache still matches; it is dropped from old messages when the context
  fills up. `<think>…</think>` inside the answer text is shown but not sent back.

## Download

Ready-made binaries for macOS (Apple Silicon) and Linux (amd64 and arm64, glibc 2.38 or newer) are on the
[releases page](https://github.com/SilFopma4h2/clil/releases/latest). Or build it yourself:

## Install (macOS)

```sh
xcode-select --install        # once, for the C++ compiler
make                          # builds ./clil
sudo make install             # → /usr/local/bin/clil   (PREFIX=… to change)
make universal                # optional: one binary for Apple Silicon + Intel
```

## Install (Linux)

```sh
sudo apt install build-essential     # Debian/Ubuntu: g++, gcc, make
# sudo dnf install gcc-c++ make      # Fedora
# sudo pacman -S base-devel          # Arch
make                                 # builds ./clil (C11 + C++17, no other dependencies)
make test                            # optional
sudo make install                    # → /usr/local/bin/clil   (PREFIX=… to change)
```

- Use `make CXX=clang++ CC=clang` to build with clang instead of gcc.
- `make universal` is macOS only. For another CPU, build on that machine.
- Built and unit-tested on Ubuntu 24.04 (amd64) and Debian 13 on a Raspberry Pi (arm64).

## Start

1. Start the LM Studio server (for Ollama and others, see [Other servers](#other-servers)). In the app, open **Developer** and turn on
   **Start server**, or run `lms server start`. You can also do this from clil
   with `/server start`.
2. Run `clil`. It picks the model that is already loaded. If none is loaded,
   use `/models` and `/load <name>`; Tab completes model names.

```sh
clil                                   # interactive session
clil -m qwen3-coder -c 16384           # pick a model (fuzzy) and context length for loading
clil "why does make fail?"             # one-shot
git diff | clil "write a commit message"
cat main.c | clil --no-tools "review this, bugs only"
clil /models                           # any slash command works one-shot too
```

## Commands

| command | |
|---|---|
| `/models` | downloaded models (● = loaded), with size, quantization, max context, tool support |
| `/ps` | loaded models and their context length |
| `/model [name]` | show or switch the chat model (fuzzy match, Tab completes) |
| `/load <name> [ctx]` | load a model into LM Studio, optionally with a context length |
| `/unload [name\|all]` | unload a model (default: the current one); refuses while another clil uses it, `--force` overrides |
| `/get <name\|url>` | download a model (LM Studio catalog id or Hugging Face link) with progress |
| `/server [start\|stop\|status]` | control the LM Studio server through `lms` |
| `/lms <args>` | run any `lms` command, e.g. `/lms log stream` |
| `/peers` | other clil's on this machine: server, model, idle / queued / generating |
| `/host [n\|host:port]` | list or switch the LM Studio servers |
| `/clear` | new conversation (re-picks the least loaded server) |
| `/compact` | have the model summarize the conversation to free context |
| `/ctx` | context usage |
| `/system [text\|off]` | extra system instructions |
| `/temp [x\|off]` | temperature |
| `/draft [name\|off]` | draft model for speculative decoding: faster replies, same output |
| `/check [cmd\|off]` | command run after the model changed files (e.g. `make -s`); a failure goes back to the model, twice at most |
| `/status` | server, model, context, slots, MCP servers, other clil's and working directory |
| `/stats` | replies, tokens, tok/s and generation time this session |
| `/copy` | copy the last reply to the clipboard (`pbcopy`, `wl-copy` or `xclip`) |
| `/init` | have the model write an `AGENTS.md` and create a `CLIL.md` template for your own instructions (never overwrites) |
| `/cd [dir]` | show or change the working directory |
| `/tools` | toggle tools; off means plain chat with the smallest prompt |
| `/yes` | toggle auto-approve for `bash` / `write` / `edit`; destructive commands still ask |
| `/think` | show or hide the model's reasoning |
| `/subagents <task>` | the model plans 1-4 sub-agents, you approve the plan (or say what to change), then you watch them work |
| `/undo` | restore the files the last `write` / `edit` calls changed (not `bash`) |
| `/diff` | show the working directory's changes (`git diff`) |
| `/save [file]` | save the conversation as Markdown; a `.json` copy is written next to it for `/resume` |
| `/resume [file]` | continue a saved conversation (default: the newest `clil-*.json` in this directory) |
| `/retry` | drop the last reply and send your last message again |
| `/exit` | quit (Ctrl-D also works) |
| `!cmd` | run a shell command yourself |
| `@path` | attach a file to your message (Tab completes paths) |

If a model is selected but not loaded, clil loads it through LM Studio's REST
API when you send your next message. It uses `-c` as the context length when
you set one.

## Inside SF-IDE

[SF-IDE](https://github.com/SilFopma4h2/SF-IDE) bundles clil in its side panel. It starts clil with
`SFIDE_SOCKET` set; clil then reads files through the editor (unsaved edits included) and hands its
`write` / `edit` changes to the editor, which shows them live in the open tab, keeps them undoable and saves
them. Each message also gets a short note about the file, cursor line and selection the user has open.
Without `SFIDE_SOCKET` nothing changes.

## Several clil's at once

Open as many as you like. They find each other through `/tmp/clil-<uid>` (a private
directory on local disk with a few `flock`ed files and one 4 KB shared file,
written in C in `src/state.c`); there is no daemon. If that directory is not
yours or not private, clil works without coordination.

- **Queue.** LM Studio gets one request at a time per server, first come first
  served, so one clil cannot starve the others. A waiting clil shows
  "waiting for 1 other clil". By default it allows as many at once as the loaded model's `parallel` setting
  in LM Studio; `--slots N` (env `CLIL_SLOTS`) overrides that.
  A slot is held only while a reply streams, not while you read or approve.
- **Models.** Loading is serialized per server, so two clil's never load the same
  model twice, and `/unload` refuses a model another clil is using.
- **Servers.** `--host a:1234,b:1234` balances over several servers: the one that
  already has the model and the least work wins. The choice sticks for a
  conversation (the prompt cache lives on that server) and is made again on `/clear`.
- **Skills.** `.claude/skills/<name>/SKILL.md` (and `~/.claude/skills`) are listed in the system prompt; the model reads one when it fits. `/skills` lists them, `/skills <name>` shows one.
- **MCP.** `/mcp connect` reads the tool list from `~/.clil/mcp-cache.json` and
  starts nothing until the model first calls a tool. If a server then fails to
  start, the cache entry is dropped, so `/mcp disconnect` + `/mcp connect` starts it
  right away and shows the error. Then one `clil --mcp-host`
  process per server is started and shared by every clil; it quits after 5 idle
  minutes (`CLIL_MCP_IDLE` seconds). Set `"clil_share": false` on a server in
  `mcp.json` (or `CLIL_MCP_SHARE=0`) if it keeps per-client state.

## Tools and approval

| tool | does | asks first |
|---|---|---|
| `read` | read a file (with `offset` / `limit`) or list a directory | no |
| `write` | create or overwrite a file (creates parent directories) | yes |
| `edit` | replace one exact, unique snippet (or several at once with `edits`, all or none); tolerates indentation drift | yes |
| `bash` | run `sh -c` in the working directory, non-interactive, with a timeout | yes |
| `agent` | run up to 4 tasks at once, each in a sub-agent (see below) | its sub-agents ask |

**Sub-agents.** `agent` starts one `clil` process per task on the same server and
model instance, so the model is not loaded again. They run side by side up to the
model's `parallel` setting (the rest wait in the queue) and share its context.
They have the same tools and permissions (`-y`, `--sandbox`, plan mode, "always",
MCP); their questions reach your terminal one at a time. They cannot start agents
themselves, "always" and `n` given to a sub-agent count for that one only,
`/undo` does not cover their changes, and two that edit the same file
can overwrite each other.

Before asking, clil shows the change: a diff for `edit`, the start of the
file for `write`, the command for `bash`. Your answer can be:

- **Enter** or `y`: allow it.
- `a`: always allow this for the rest of the session. The question shows what
  that covers: a tool (`write`), or for `bash` one command with any arguments
  (`bash:ls`), for git one subcommand (`bash:git status`). It is not offered for
  destructive commands (`rm`, `git push`, `git reset`), commands that run other
  commands (`find`, `env`, `sh`, `python`), pipes and chains, git flags before the
  subcommand (`git -C`), or writes outside the working directory.
- `n`: deny it and stop.
- Anything else: deny it and pass your text to the model as an instruction.

`-y` / `--yes` (or `/yes`) skips the questions, except for destructive commands:
`rm`, `rmdir`, `dd`, `mkfs`, `shred`, `sudo`, `doas`, `find -delete` and
`git push` / `reset` / `clean` / `restore`. This catches accidents; it is not a
security boundary, a script can still delete things.

In one-shot runs without a terminal, nothing that changes files or runs
commands is allowed unless you pass `-y`. Destructive commands are refused even then.
With a terminal, `-y` still waits for your answer to such a command, also in a script.

`--sandbox` lets the model change files only in the working directory and the
temp directories. It covers `write`, `edit`, `bash` and `--check`; for commands it
uses `sandbox-exec` on macOS and Landlock on Linux, and if that cannot be set up,
the command does not run. It combines well with `-y`.

- It guards against accidents, not hostile code. Reading and network stay open, and
  MCP servers and your own `!cmd` are not covered. Landlock does not stop changes to
  permissions or timestamps of existing files elsewhere.
- Linux needs kernel 5.13 or newer with Landlock enabled, as in Ubuntu. The Raspberry Pi OS
  kernel is built without it, so there `--sandbox` refuses every command.
- Tools that write caches elsewhere (`npm`, `cargo`, `swiftc`, …) can fail, and so do
  `sudo`, commands that use `sandbox-exec` themselves, and `git commit` when `.git` lies
  outside the working directory (a subdirectory or a worktree).

If `AGENTS.md` or `CLIL.md` exists in the working directory, clil adds it to
the system prompt as project instructions. `~/.clil/CLIL.md` is added the same
way in every project. `/init` creates a `CLIL.md` template for your own instructions.

## Keys

Enter sends. Ctrl-J or a trailing `\` starts a new line (Option-Enter too,
when Option acts as Meta), and pasting multi-line text just works. ↑/↓ browse history (`~/.clil_history`)
and Tab completes. Ctrl-A/E, Ctrl-W/U/K and Option-←/→ edit the line.
Ctrl-C stops a reply or a running command. Press Ctrl-C twice, or Ctrl-D, to
quit.

## Options

```
-m, --model NAME     model (env LMSTUDIO_MODEL; default: the loaded one)
-H, --host HOST:PORT[,…] server(s) (env LMSTUDIO_HOST; default 127.0.0.1:1234)
--slots N             requests per server that all clil's run at once (env CLIL_SLOTS; default: the loaded model's `parallel`)
-c, --ctx N          context length when clil loads a model
-s, --system TEXT    extra system instructions
-t, --temp X         temperature
-n, --max-tokens N   cap each reply
-y, --yes            run tools without asking, except destructive commands (rm, sudo, git push, ...)
    --no-tools       plain chat
    --no-think       hide reasoning (shows a spinner with a token count instead)
    --timeout SEC    limit per shell command (default 180)
    --sandbox        change files only in the working directory and temp directories
    --check CMD      run CMD after the model changed files; failures go back to it (env CLIL_CHECK)
    --draft NAME     draft model for speculative decoding (same model family; LM Studio refuses it for batched MLX models)
-q, --quiet          no status line or tool output previews
    --no-color       no colours (NO_COLOR is honoured too)
```

`LM_API_TOKEN` is sent as a bearer token (`x-api-key` for `anthropic://`) if the server
requires authentication.

## LM Studio compatibility

- **Chat** uses the OpenAI-compatible `/v1/chat/completions` endpoint with
  streaming and tool calls. Any model works. Models that LM Studio marks as
  tool-trained (Qwen, Llama 3.x, Mistral, gpt-oss, …) handle tools best.
- **Model management** uses the native REST API (`/api/v1/models`,
  `/models/load`, `/models/unload`, `/models/download`) from LM Studio 0.4.
  On older versions clil falls back to `/api/v0/models` for listing and to the
  `lms` CLI for loading and unloading.

## Other servers

```sh
clil -H 127.0.0.1:11434 -m qwen3               # Ollama
clil -H 127.0.0.1:8000                         # OpenAI-compatible: vLLM, llama.cpp, …
clil -H anthropic://127.0.0.1:8080 -m NAME     # Anthropic Messages API (/v1/messages)
```

- **Ollama** is detected. `/models`, `/ps`, `/load` and `/unload` work; download with
  `!ollama pull NAME`. Ollama itself sets the context length: start it with
  `OLLAMA_CONTEXT_LENGTH=16384` or so, because its default can be small for an agent.
- **OpenAI-compatible** servers are detected too. If the server does not report its
  context length, pass it with `-c` so clil knows when to trim.
- **Anthropic** needs the `anthropic://` prefix. The model's thinking is shown but not
  sent back.
- Plain HTTP only: clil has no TLS, so `https://api.openai.com` and
  `https://api.anthropic.com` need a local proxy in between.

## Benchmarks

Ten small tasks against a real model, each in a fresh directory with `-y`. A script checks the
result afterwards; the model does not see that check. Three runs on a MacBook with an Apple M5 and
32 GB, with Ornith 1.5 35B A3B (MLX, 4-bit, 128k context) in LM Studio, December 2026:

| task | | passed | time (median) | tool calls (median) |
|---|---|---|---|---|
| `create` | write a one-line file | 3/3 | 4 s | 2 |
| `rename` | rename a C function everywhere | 3/3 | 17 s | 5 |
| `insert` | add a C function after another one | 3/3 | 14 s | 5 |
| `fix` | fix a wrong comparison | 3/3 | 15 s | 3 |
| `find` | find where a constant is defined | 3/3 | 5 s | 2 |
| `roman` | Roman numerals in Python, with range check | 3/3 | 22 s | 2 |
| `lru` | write an LRU cache that passes a given test | 3/3 | 21 s | 4 |
| `wc` | count lines, words and bytes in C | 2/3 | 19 s | 3 |
| `list` | find the bugs in a C linked list | 3/3 | 169 s | 11 |
| `option` | add an option with validation to a C program | 3/3 | 79 s | 6 |

Together 29 of 30, in 396 to 473 seconds per run. The one miss was the model's: its `wc` counted a
line in empty input. One extra run with `--sandbox` passed 10 of 10 in 315 seconds.

Times vary a lot between runs (`list` took 168 to 315 seconds), mostly with how long the model
thinks, and three runs are few: read this as an indication, not as a ranking. Run it with your own model:

```sh
tests/bench/run.sh -m MODEL     # needs cc and python3; clil options are passed on, e.g. --sandbox
```

## Development

```sh
make test     # unit tests: JSON, streaming over chunked HTTP (local fake server), tools
```

The code is in `src/`:

| file | contents |
|---|---|
| `json` | JSON value, parser and serializer |
| `http` | socket HTTP/1.1 client with chunked decoding |
| `lmstudio` | REST and streaming chat client (LM Studio, Ollama, OpenAI, Anthropic) |
| `tools` | the tools |
| `ide` | SF-IDE bridge: read / edit files through the editor |
| `agent` | the turn loop, context budget and streaming printer |
| `commands` | slash commands |
| `term` | line editor and spinner |
| `main` | options and the REPL |

## License

GPL-3.0-or-later, see [LICENSE](LICENSE). Copyright (C) 2026 Sil Fopma. Free to use and modify, as long as it stays open source and credits Sil Fopma.
