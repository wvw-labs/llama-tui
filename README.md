# llama-tui

A lean TUI chat client for [llama.cpp](https://github.com/ggml-org/llama.cpp)'s
`llama-server` – written in pure C++17. All HTTP traffic (`http://` and
`https://` alike) runs through **statically linked libcurl** (with OpenSSL,
zlib, zstd, …): the binaries stay fully static, with no runtime dependency
and no external processes. `make deps` fetches the static libs once.

The project builds **two standalone static binaries** that share the same
`http`/`json` libraries (no code duplication):

- **`llama-tui`** – the TUI chat client (this README, below).
- **`llama-stats`** – a read-only TUI dashboard for server status and
  performance (see [llama-stats](#llama-stats-dashboard) below).

## Screenshots

**Chat** – a turn with a tool call, the streamed answer and the live
performance stats in the bottom bar:

![Chat with tool call and live stats](docs/screenshots/chat.png)

**`/tools`** – built-in tools first, then the MCP servers with their tool
counts:

![/tools listing](docs/screenshots/tools.png)

**Direct tool call** – `/tools <server> <tool>` asks for one value per
parameter, then executes the tool and shows the result:

![Direct tool call with parameter prompts](docs/screenshots/tool-call.png)

**`/set`** – runtime overrides of the `LLAMA_TUI_*` settings and the
settings listing:

![/set settings listing](docs/screenshots/set.png)

**`/run` + `/queue`** – queued prompts, each running with a fresh context;
`/queue` lists the waiting ones (`/queue rm <n>` removes one):

![/run prompt queue and /queue listing](docs/screenshots/queue.png)

**`/help`** – the key and command overlay:

![/help overlay](docs/screenshots/help.png)

**`/save`** – exports the chat to `chats/<date>/`:

![/save export](docs/screenshots/save.png)

All screenshots are generated from real pty runs – against the mock
servers by default (`make screenshots`), or against a live llama-server
with `make screenshots-live` / `python3 test/tools/capture_screenshots.py
--live` (server URL via `LLAMA_LIVE_URL`, default `http://llama:8080`).

## Features

- **Chat via OpenAI API**: `POST /v1/chat/completions` with SSE streaming
  (tokens are displayed live, including `reasoning_content` of reasoning models).
  Streaming is event-driven (wake-up pipe) with frame pacing, so the display
  keeps up with servers producing 250+ tokens/s.
- **Tool support**: the client fetches `GET /tools` from the server and passes
  the `definition` fields (already OpenAI-compatible) into the chat request.
  When the model wants to call a tool (`tool_calls`), the client executes it
  via `POST /tools` (`{"tool": ..., "params": {...}}`) and returns the result
  as a `role: "tool"` message. The conversation then continues automatically
  (up to `LLAMA_TUI_MAX_TOOL_ROUNDS` rounds, default 300).
- **Context compaction / session restart**: when a request uses more than
  `COMPACT_THRESHOLD` percent (default 80%) of the context window (tokens used
  reported via `timings.prompt_n` or `usage.prompt_tokens`), `COMPACT` decides
  what happens. The window size comes from the llama.cpp server's `/props`;
  plain OpenAI-compatible APIs do not expose it, so `LLAMA_TUI_CONTEXT_SIZE`
  (or `/set CONTEXT_SIZE=...`, in tokens; default 512K, `0` = no fallback)
  serves as the fallback. With no window known at all, compaction stays
  reactive (`COMPACT=0` behaviour: trim + retry once the server rejects).
  `COMPACT` values: `0` = compact only on context overflow (nothing
  proactively; on a server-side rejection the client trims harder and
  retries), `1` = simple (old messages dropped between turns and between tool
  rounds, keeping the system prompt and the most recent messages),
  `2` = **intelligent session restart** (default): the model
  documents the project state (TODO.md, agentsboard, notes - wherever the
  project keeps it), writes a short continuation prompt, and llama-tui clears
  the session and continues with that prompt, `3` = LLM-summarized (the dropped
  messages are summarized first and the summary is kept as a system message -
  so a 2-hour session does not forget why a file was modified 40 tool rounds
  ago). The two restart instructions are customizable via
  `LLAMA_TUI_COMPACT_PROMPT` / `LLAMA_TUI_COMPACT_RESUME` (or
  `/set COMPACT_PROMPT=...`, `/set COMPACT_RESUME=...`).
- **Self-healing requests**: a request the server rejects (HTTP 400/5xx parse
  error, dangling `tool_calls` without results) is repaired automatically: the
  poisoned newest message is dropped and the round retried (bounded, 8 per
  turn), so a session heals instead of staying broken until `/clear`. Media
  markers (`<__media_…__>`) that llama-server publishes via `/props` (llama.cpp
  #27249) are scrubbed from tool results and from every outgoing message (also
  echoed reasoning and tool-call arguments) before sending - otherwise one
  `curl /props` tool result wedged the session with a permanent `400 Failed to
  tokenize prompt`. Resending an identical message replaces the previous
  identical turn instead of stacking a duplicate.
- **Headless / pipe mode**: `llama-tui -p "PROMPT"` (or piped stdin) skips
  the raw terminal, reads stdin as context, runs the full agentic
  tool-calling turn and streams the assistant response to stdout - the agent
  loop as a shell primitive:

  ```sh
  git diff | llama-tui -p "Review this diff and fix any bugs using edit_file"
  ```

- **Session resume**: `/save` writes a `.json` state file next to the
  markdown export; `llama-tui --load <file>` (or `/load <file>` at runtime)
  picks the session up again - from the JSON state file or from the markdown
  export - after a closed terminal or a reboot.
- **Thinking-loop guard**: the client reads along with the streamed
  `reasoning_content` and watches for repetition. When the same sentence
  shows up `LLAMA_TUI_LOOP_REPEAT` times (default 4, `0` = off) within a
  window of recent reasoning units, the stream is cut off and the model is
  nudged (default: *"Enough thinking - get to work. Answer directly and
  briefly, no further reasoning."*, configurable via `LLAMA_TUI_LOOP_NUDGE`
  / `/set LOOP_NUDGE=...`) – after which it answers directly (up to 3
  nudges per turn).
- **Client-side skills**: Claude-compatible skills (`.claude/skills/<name>/SKILL.md`
  with YAML frontmatter) in the current working directory are merged into the
  server's skills list result, and the read tool is answered from disk first –
  the server is only asked when the skill is not present locally. This applies
  both to tool calls made by the model and to the interactive `/tools <server>
  <tool>` path. Tool names may carry or omit the MCP server prefix (`skills_list`
  vs `list`) – the grouping already conveys the server, so both work.
- **Skills over MCP (SEP-2640)**: MCP servers from `mcp.json` that declare the
  `io.modelcontextprotocol/skills` extension are part of the skill registry:
  `skills_list` merges their `skills/list` entries (name, description, server,
  `SKILL.md` uri), `skills_read` loads a skill via `resources/read` on the
  origin server (by `server`+`uri`, or `server`+`name` resolved through the
  listing), and `skill_exec` fetches a supporting file (a script) via
  `resources/read` and runs it in the `LLAMA_TUI_MCP_DOCKER` container
  (script via stdin, `args` become `$@`). The client only issues `skills/list`
  after observing the server's capability declaration (`server/discover` /
  `initialize`, cached per server; `/mcp reload` clears the cache).
- **Image attachments**: `/img [filter]` opens a directory browser over the
  image files in the working directory (or `/img <path>` attaches a file
  directly); the attached images ride along with the next message as
  `image_url` parts (needs a server with an `mmproj`, e.g. `llama-server
  -m model.gguf --mmproj mmproj.gguf`). Formats are detected by magic bytes;
  gif/webp are transcoded to png and images over 4 MP are downscaled
  (ImageMagick), capped at 16 MB each. `/img clear` drops the pending images.
  The client also injects a built-in `read_image` tool that is answered
  locally: the model can read an image from the working directory and gets it
  back as a multimodal tool result (text + `image_url` part). The path is
  resolved against the CWD and must stay inside it (symlink escapes included)
  – the tool runs on the host, so it cannot be pointed at arbitrary files.
- **Activity indicator**: while the LLM is working, the bottom stats line
  shows an animated spinner ("⠋ working") next to the performance stats –
  also while waiting for the first token.
- **Direct tool calls**: `/tools` lists the built-in tools (the ones the
  llama.cpp server offers without an MCP server, e.g. `read_file`,
  `edit_file`, `exec_shell_command`), then the MCP servers with their tool
  counts; `/tools <server>` lists a server's tools, and `/tools <server>
  <tool>` calls a tool directly – the client asks for one value per parameter
  (values are parsed as JSON when possible, otherwise taken as strings;
  `CTRL+C` cancels).
- **Built-in tools without a `/tools` endpoint**: when the llama-server
  offers no built-in tools (no `/tools` endpoint, or only MCP tools),
  llama-tui provides its own – `read_file`, `write_file`, `edit_file`,
  `exec_shell_command`, `file_glob_search`, `grep_search`, `get_info` –
  executed per call inside the `LLAMA_TUI_MCP_DOCKER` container (`docker
  exec -i <container> sh -c …`; `write_file`/`edit_file` pipe their content
  through stdin and write **atomically** – temp file + `mv`, so a dying
  write cannot truncate or corrupt the target). `file_glob_search` searches
  recursively under its `path` parameter (default: the container's cwd).
  Like the MCP stdio servers they never run directly on the host; the only
  locally answered tool remains the injected `read_image`.
- **Client-side MCP servers (`mcp.json`)**: besides the MCP servers of the
  llama.cpp server, llama-tui speaks MCP itself: servers are configured in an
  `mcp.json` (Claude-Desktop style, see
  [MCP servers](#mcp-servers-mcpjson)), their tools join every tool list as
  `<server>_<tool>` and are called by the model like any other tool.
  `http` servers use the streamable-HTTP transport (or SSE when the URL ends
  in `/sse`); `stdio` servers run **per call in a fresh process inside an
  already-running Docker container** (`docker exec -i <container> …`,
  container via the one global `LLAMA_TUI_MCP_DOCKER`, required). `/mcp` shows
  the configured servers, `/mcp <server>` lists a server's tools live, `/mcp
  reload` re-reads the file.
- **Live performance stats** (own thread, bottom bar):
  - while generating: the *current* tokens/s over a sliding ~1 s window
    (`live: …`) – it tracks the present speed, so it does not creep up when
    the server's rate changes (warm-up, reasoning → content transition),
  - after a turn: a summary of the turn's stream counters (`last: N tok ·
    X t/s · prompt P tok @ Y t/s`) from the `usage` chunk (`stream_options:
    include_usage`) and the `timings` object. All stats come from the
    OpenAI stream itself – no `/metrics` endpoint needed.
- **Scrollback buffer**: `PGUP`/`PGDN` scroll through the whole chat history;
  the buffer is bounded (`LLAMA_TUI_SCROLLBACK`, default 50000 lines) so long
  sessions do not grow without bound.
- **Long agentic sessions**: when the context window is exceeded (the last
  request used more than `COMPACT_THRESHOLD` percent, default 80%, of the
  window), old messages are dropped automatically (system prompt and recent
  messages are kept) so sessions can run for hours - see the compaction
  section above for the modes.
- **Project context** (`CLAUDE.md` / `AGENTS.md`): at startup both files are
  read from the working directory (if present) and injected as a leading
  system message – like Claude Code does with its `CLAUDE.md`. Each loaded
  file is announced with a local line (`Loaded CLAUDE.md (3.2 KB) from …`)
  that is never sent to the model. The context survives context trimming,
  `/run` fresh contexts and `/clear`. `LLAMA_TUI_CONTEXT_FILE` overrides the
  lookup with a single file (`/dev/null` disables the feature); files are
  capped at 64 KB each.
- **Prompt queue** (`/run`): queue several prompts at once (`/run <prompt>`
  per prompt). Each queued prompt runs as its own chat turn with a fresh
  context - the history is reset between prompts (a leading system message
  is kept) - so long agentic runs do not pollute each other. A multi-line
  paste queues one prompt per line (a leading `/run ` is optional on each
  line). `/queue` lists the waiting prompts, `/queue rm <n>` removes one,
  `CTRL+C` kills the whole queue and `/clear` clears history, queue and screen.
- **Chat export** (`/save`): saves the chat to `chats/<date>/` in the working
  directory (one folder per chat day). `/save` exports the whole conversation
  as markdown (role headers, tool calls and tool results included), `/save X`
  the last `X` messages and `/save X code` the last `X` code blocks found in
  the chat (extracted from fenced ``` regions). Every save writes one
  timestamped file (`chat-<hh-mm-ss>.md` / `code-<hh-mm-ss>.md`).
- **Performance display**:
  - `/props`: model path, build info, slots, `n_ctx`.
  - Throughput stats come exclusively from the OpenAI stream (`usage` and
    `timings` chunks) – the server does not need `--metrics`.

## Build

```sh
# one-time, on the build machine (Alpine):
apk add gcc g++ make perl curl-static curl-dev openssl-dev \
       zlib-static zstd-static c-ares-dev libidn2-static libunistring-static \
       libpsl-static nghttp2-static brotli-static

make deps       # once: populate .deps/lib (system libs first, APK fallback;
                # libpsl always from source, OpenSSL from source if not system)
make            # both static binaries: llama-tui + llama-stats (default)
make release    # static + stripped (smaller)
make dynamic    # dynamically linked (for development only)
```

Requires `g++` (C++17) and `make`; `make deps` populates `.deps/lib/` -
preferably from system-installed static libs (the `apk add` list below),
falling back to fetching Alpine packages. OpenSSL is taken from the system
(`libssl.a`, e.g. via `openssl-dev`) when present, otherwise built from
source (needs `perl`); libpsl is always built from source. See
`scripts/fetch-deps.sh`. On other distros drop the equivalent static `.a`
files into `.deps/lib/`.

The default build is **statically linked** (`-static-pie`): the binary has
no runtime dependencies and therefore runs on any Linux distribution – not just
Alpine/musl. It is built against musl, which has no NSS modules, so
`getaddrinfo()` works even in a static binary (a known pitfall of statically
linked glibc binaries does not apply here). `-static-pie` keeps the binary
position-independent, so the kernel can still apply ASLR (a plain
`-static -no-pie` ELF is loaded at a fixed address). If your toolchain lacks
static-PIE support, fall back to the classic non-ASLR static ELF:

```sh
make STATIC_FLAGS="-static -no-pie"
```

### Build with Docker

No toolchain on the host needed - the `Dockerfile` builds both binaries in an
Alpine container (same `make deps && make release` pipeline as above) and
ships them in a minimal runtime image (only `ca-certificates`, since the
binaries are static):

```sh
docker build -t llama-tui .

# chat client (the default URL 127.0.0.1:8080 is the container itself,
# so pass the server URL - or use --network=host and the default)
docker run --rm -it --network=host llama-tui http://192.168.1.5:8080
docker run --rm -it -e LLAMA_TUI_URL=http://192.168.1.5:8080 llama-tui

# dashboard (llama-stats is a second binary in the image; override the entrypoint)
docker run --rm -it --entrypoint llama-stats llama-tui http://192.168.1.5:8080
```

A prebuilt `.deps/` in the build context is reused by `make deps` (idempotent),
so repeat builds skip the dependency fetch. `.dockerignore` keeps `.deps/`
and drops binaries, screenshots and `__pycache__` from the context.

GitHub Actions (`.github/workflows/build.yml`) builds the image **and runs the
full test suite** (Docker `test` stage) on every push/PR; a `v*` tag additionally extracts the static binaries from the image
into `llama-tui-linux-x86_64.zip` (binaries + LICENSE + README + sha256) and
attaches it to a GitHub Release.

Build hardening is **always on**, on top of whatever flags you pass:
`-fstack-protector-strong`, `-D_FORTIFY_SOURCE=2` and full RELRO
(`-Wl,-z,relro,-z,now`).

## Run

```sh
./llama-tui                            # default: http://127.0.0.1:8080
./llama-tui http://llama-cpp:8080      # URL as argument
LLAMA_TUI_URL=http://host:8080 ./llama-tui
LLAMA_TUI_API_KEY=*** ./llama-tui      # if llama-server runs with an API key
./llama-tui --help                     # show help

# headless / pipe mode (no terminal needed):
git diff | ./llama-tui -p "Review this diff and fix any bugs using edit_file"

# resume a saved session:
./llama-tui --load chats/2026-06-01/chat-14-22-08.json
```

### Configuration (environment variables)

| Variable                    | Default | Meaning                                |
|-----------------------------|---------|----------------------------------------|
| `LLAMA_TUI_URL`             | `http://127.0.0.1:8080` | server URL (CLI argument overrides) |
| `LLAMA_TUI_API_KEY`         | –       | bearer token                           |
| `LLAMA_TUI_HTTP_TIMEOUT`    | `10`    | info fetch timeout in s (`/props`, `/v1/models`, `/tools`) |
| `LLAMA_TUI_TOOL_TIMEOUT`    | `120`   | tool execution timeout in s (`POST /tools`) |
| `LLAMA_TUI_TOOL_READ_KB`   | `128`   | max size of a tool result in KB – read_file, grep_search, exec_shell_command output, MCP and the server's own tools alike (`0` = unlimited) |
| `LLAMA_TUI_TOOL_WRITE_KB`  | `128`   | max content size `write_file` accepts and `edit_file`'s `new_text` – rejected before the container is spawned (`0` = unlimited) |
| `LLAMA_TUI_IMAGE_KB`      | `8192`  | max image size (encoded) for `read_image` and `/img` – own cap, much larger than the text caps (`0` = unlimited) |
| `LLAMA_TUI_MAX_TOOL_ROUNDS` | `300`   | tool-call rounds per chat turn         |
| `LLAMA_TUI_CONTEXT_SIZE`    | `524288` (512K) | fallback context window in tokens for servers that do not report `n_ctx` via `/props` (plain OpenAI-compatible APIs do not expose the window size); `0` = no fallback |
| `LLAMA_TUI_COMPACT_THRESHOLD` | `80`  | percentage of the context window that triggers compaction (`1`-`100`) |
| `LLAMA_TUI_CONNECT_TIMEOUT` | `30`    | TCP connect timeout in s               |
| `LLAMA_TUI_SSE_TIMEOUT`     | `1800`  | overall deadline of one chat stream in s |
| `LLAMA_TUI_SCROLLBACK`      | `50000` | max chat lines kept in the scrollback (`0` = unlimited) |
| `LLAMA_TUI_LOOP_REPEAT`     | `4`     | thinking-loop guard: same reasoning sentence this often cuts the thinking off (`0` = off) |
| `LLAMA_TUI_LOOP_NUDGE`      | –       | message sent to the model when the loop guard cuts off looping reasoning (default: "Enough thinking - get to work. …") |
| `LLAMA_TUI_CA_BUNDLE`       | –       | PEM CA bundle (or a single cert) for TLS verification; overrides the system store |
| `LLAMA_TUI_INSECURE`        | –       | `1` = skip TLS verification (self-signed servers; `curl -k` semantics) |
| `LLAMA_TUI_DEBUG_REQUESTS`  | –       | append every chat request (JSON per line) to this file |
| `LLAMA_TUI_CONTEXT_FILE`    | –       | load this file as project context instead of `CLAUDE.md` + `AGENTS.md` (`/dev/null` disables it) |
| `LLAMA_TUI_COMPACT`         | `2`     | compaction mode at the context threshold: `0` = compact only on context overflow, `1` = simple (drop old messages), `2` = intelligent session restart via `COMPACT_PROMPT` + `COMPACT_RESUME`, `3` = LLM auto-compaction (the dropped messages are summarized first and kept as a system message) |
| `LLAMA_TUI_COMPACT_PROMPT`  | built-in | instruction for the model at the context threshold: secure/document the state (default: German built-in prompt) |
| `LLAMA_TUI_COMPACT_RESUME`  | built-in | instruction for the model to write the prompt the fresh session continues with |
| `LLAMA_TUI_MCP_CONFIG`      | –       | additional MCP server config, merged last (after `~/.config/llama-tui/mcp.json` and `./mcp.json`; later files override earlier ones) |
| `.env` files                | –       | `KEY=VALUE` files for the `LLAMA_TUI_*` settings, loaded from `~/.config/llama-tui/.env` and `./.env` (project overrides home; real environment variables win) |
| `LLAMA_TUI_MCP_DOCKER`      | –       | docker container the stdio MCP servers run in (required for stdio; per call `docker exec -i <container> …`) |

### MCP servers (mcp.json)

llama-tui acts as an MCP client for the servers listed in `mcp.json` files.
All sources are loaded and **merged**, in this order (later ones complement
the earlier ones; a server defined in several files is taken from the latest,
with a warning on screen):

1. `~/.config/llama-tui/mcp.json` – user home
2. `./mcp.json` (or `./.mcp.json`) – project directory
3. `LLAMA_TUI_MCP_CONFIG=<path>` – explicit override

Their tools are merged into the tool lists
(`<server>_<tool>` naming, like llama.cpp's own MCP servers) and are available
to the model and to `/tools <server> <tool>`:

```json
{
  "mcpServers": {
    "fetch": {
      "command": "python",
      "args": ["-m", "mcp_server_fetch"],
      "env": {"HTTP_PROXY": "http://proxy:3128"}
    },
    "lightpanda": {
      "type": "http",
      "url": "http://127.0.0.1:9222/mcp",
      "headers": {"Authorization": "Bearer …"}
    },
    "old-sse": {
      "url": "http://127.0.0.1:9300/sse"
    }
  }
}
```

- `type` may be omitted: an entry with `url` is a remote server – streamable
  HTTP (`http`), or SSE transport (`sse`) when the type says so or the URL
  ends in `/sse` (the emergent standard, e.g. FastMCP); one with `command`
  is `stdio`.
- **stdio**: always via the one global docker setting
  `LLAMA_TUI_MCP_DOCKER=<container>` (required for stdio servers): every call
  – and the tool list at connect time – runs
  `docker exec -i <container> [-e K=V …] <command> <args…>`: a fresh process
  per call inside the already-running container. Without the env var the
  stdio servers refuse to run – llama-tui never executes them directly on
  the host (the only locally answered tool is the built-in `read_image`).
- **http**: streamable HTTP (JSON-RPC over POST, `application/json` or SSE
  answers; `Mcp-Session-Id` is handled).
- **sse**: the HTTP+SSE transport (GET the URL as an event stream, the first
  event names the message endpoint, requests are POSTed there, responses
  arrive on the stream).
- Every call is a fresh MCP session (`initialize` → `notifications/initialized`
  → request), so stdio servers need nothing persistent.

The server must be started with `--jinja` (for tool calls) and optionally
`--tools all`, e.g.:

```sh
llama-server -m model.gguf --jinja --tools all
```

## Usage

| Key / Command        | Action                                        |
|----------------------|-----------------------------------------------|
| `ENTER`              | send message                                  |
| `CTRL+C`             | abort the current processing and clear the `/run` queue |
| `CTRL+D`             | exit the app (when the input line is empty)   |
| `/quit`              | exit the app                                  |
| `←` / `→`            | move cursor in the input line                 |
| `↑` / `↓`            | previous/next input (history; `/commands` join it too, except `/set API_KEY=...`) |
| `HOME` / `END`, `CTRL+A` / `CTRL+E` | cursor to start/end of input |
| `CTRL+K` / `CTRL+U` / `CTRL+W` | delete to end / clear line / delete word |
| `DEL`                | delete codepoint at cursor                    |
| `PGUP` / `PGDN`      | scroll the chat back/forward                  |
| `/help`              | show help                                     |
| `/tools`             | list built-in tools, then the MCP servers with their tool counts |
| `/tools <server>`    | list all tools of that MCP server             |
| `/tools <server> <tool>` | call a tool directly; the client asks for the parameter values |
| `/mcp`             | list the MCP servers from `mcp.json` (`/mcp <server>` lists a server's tools, `/mcp reload` re-reads the file) |
| `/props`             | show server properties                        |
| `/connect`           | (re)connect to the llama.cpp server           |
| `/connect <url>`     | (re)connect to a different server, e.g. `/connect http://host:8080` (a bare `host:port` gets `http://` prepended) |
| `/run <prompt>`      | queue a prompt; each queued prompt runs as its own chat turn with a fresh context (multi-line paste queues one prompt per line) |
| `/queue`             | list the queued prompts (`/queue rm <n>` removes one) |
| `/img`               | attach an image to the next message: `/img` (browser over the CWD), `/img <filter>` (filtered browser), `/img <path>` (attach directly), `/img clear` (drop pending images) |
| `/save`              | save the chat to `chats/<date>/` as `.md` + resumable `.json` state file (`/save X`: last `X` messages, `/save X code`: last `X` code blocks, `/save code`: all code blocks) |
| `/compact`           | compact the history now; `/compact <focus>` steers the LLM summary (`COMPACT=3`) |
| `/load <path>`       | resume a session: load a `/save` `.json` state file or a markdown chat export |
| `/set`               | list the current settings                     |
| `/set NAME=value`    | change a setting at runtime: `URL`, `API_KEY`, `HTTP_TIMEOUT`, `TOOL_TIMEOUT`, `TOOL_READ_KB`, `TOOL_WRITE_KB`, `IMAGE_KB`, `MAX_TOOL_ROUNDS`, `CONNECT_TIMEOUT`, `SSE_TIMEOUT`, `SCROLLBACK`, `LOOP_REPEAT`, `LOOP_NUDGE`, `CA_BUNDLE`, `INSECURE`, `CONTEXT_SIZE`, `COMPACT` (0-3), `COMPACT_THRESHOLD`, `COMPACT_PROMPT`, `COMPACT_RESUME` (case-insensitive, optional `LLAMA_TUI_` prefix; `URL` reconnects, `/set API_KEY=` stays out of the input history) |
| `/clear`             | delete chat history, `/run` queue and screen; re-load `.env`, `mcp.json` and `CLAUDE.md`/`AGENTS.md` like a fresh start |
| `/quit` `/q` `/exit` | exit the app                                  |

## Tests

Without a real llama-server everything can be tested with mocks. The whole
suite runs with a single command - it builds the binaries and runs every
suite (chat client **and** dashboard):

```sh
make test
```

The test tree is organised by concern:

```
test/
  run_tests.py        master runner (make test)
  framework.py        shared library: Server, TuiApp, Checks, live_url()
  tui_screen.py       terminal emulator for the chat-client tests
  term_emul.py        terminal emulator for the dashboard tests
  suites/
    tui/              llama-tui suites (chat client)
    stats/            llama-stats suites (dashboard)
  mocks/              mock llama-server implementations
  tools/              debug helpers: capture_frame, capture_screenshots,
                      live_perf_probe
```

Each suite is **self-contained**: it starts the mock servers it needs on
free ports (via `framework.Server`) and tears them down afterwards, so there
is no global server management and no fixed-port juggling. Suites run as
separate processes (isolation) and exit non-zero when a check fails. Every
suite can also be run directly (`python3 test/suites/tui/tui_pty_test.py`).

The shared test framework lives in `test/framework.py`:

- `Server` - runs a mock server script (from `test/mocks/`) on a free port,
  waits until it is up (context manager, terminates it on exit).
- `TuiApp` - runs a TUI binary in a pty: `send()`/`send_line()`, `pump()`,
  `text`/`screen()`, `wait_for()`, `resize()`, and clean-up on exit.
- `Checks` - collects pass/fail results and prints a summary.
- `live_url()` - the live llama-server URL when reachable (else `None`).

### Live-server testing

When a real llama-server is reachable the suite **also** runs against it:
`suites/tui/live_server_test.py` checks connection, `/props` and one full
chat turn. It defaults to `http://llama:8080` and is skipped (not failed)
when no server is reachable, so `make test` stays green without one. Point
it elsewhere with `LLAMA_LIVE_URL`:

```sh
LLAMA_LIVE_URL=http://myhost:8080 make test
```

### Thread Sanitizer

`make tsan` builds `llama-tui-tsan` (TSan, dynamically linked). The suite
`suites/tui/tui_tsan_test.py` runs a short session through it and fails on
any data race report.

### Suites

| Suite | Covers |
|-------|--------|
| `suites/tui/tui_pty_test.py`        | basic chat, tools, props, stream stats, input editing |
| `suites/tui/tui_overflow_test.py`   | input/history visible when the chat overflows the screen |
| `suites/tui/tui_features_test.py`   | `/connect <url>`, activity spinner, live/engine perf stats, scrollback |
| `suites/tui/tui_edge_cases_test.py` | context trimming, tool-round limit, mid-stream drop, Ctrl+C mid-stream, resize, connection failure, env-var and `/connect` edge cases |
| `suites/tui/tui_scrollback_cap_test.py` | scrollback buffer stays bounded and the app survives heavy trimming |
| `suites/tui/tui_live_rate_test.py`  | live tokens/s tracks the present speed (reasoning → answer transition) |
| `suites/tui/tui_loop_guard_test.py` | thinking-loop guard: cut off looping reasoning, nudge, direct answer |
| `suites/tui/tui_context_compaction_test.py` | context compaction: server-side context-exhausted retry, history trimmed between turns |
| `suites/tui/tui_badrequest_test.py` | bad-request self-healing: HTTP 400 parse error drops the poisoned message, retries, session keeps working |
| `suites/tui/tui_mediamarker_test.py` | media-marker wedge regression: a `/props` tool result quoting the server's `media_marker` is scrubbed from the history, the turn completes without a single `400 Failed to tokenize prompt` (llama.cpp #27249) |
| `suites/tui/tui_resend_test.py` | resending an identical message replaces the previous identical turn (no stacked duplicates), also for image messages |
| `suites/tui/tui_tools_format_test.py` | `/tools` output: descriptions cut to 2 lines, ellipsised, no dangling dash |
| `suites/tui/tui_tools_call_test.py` | `/tools` grouping (servers → tools) and direct tool calls with parameter prompts |
| `suites/tui/tui_tools_legacy_test.py` | `/tools` on older llama.cpp builds without the `mcp_server` field (servers derived from `<server>_<tool>` names) |
| `suites/tui/tui_auth_test.py` | API key: 401 without it, `LLAMA_TUI_API_KEY` and `/set API_KEY=...` + reconnect work, chat stream authenticated |
| `suites/tui/tui_log_test.py` | logging: sinks (file/stderr/off), default `XDG_STATE_HOME` location, `-v`/`-vv` verbosity, log content (startup, turn start/end, tool calls) |
| `suites/unit/json_test.py` | unit tests for the hand-rolled JSON parser/serializer: escapes, surrogates, NUL/control chars, invalid UTF-8, depth/node caps, fuzz |
| `suites/tui/tui_mcp_test.py` | client-side MCP via `mcp.json`: http (streamable HTTP, incl. `isError` results), sse (HTTP+SSE transport, type inferred from the `/sse` URL and explicit `"type": "sse"`), stdio servers (per-call `docker exec` in the `LLAMA_TUI_MCP_DOCKER` container with a fake docker – incl. `-e` env passthrough – and the refusal without it), invalid configs (parse error, missing `mcpServers`, stdio without `command`, http without `url`, unknown type), the config merge (home + project + `LLAMA_TUI_MCP_CONFIG`, later files override duplicates with a warning, `./.mcp.json` accepted), `./.env` feeding `LLAMA_TUI_MCP_DOCKER`, `/clear` reinstating the servers, tool lists merged into `/tools`, direct calls, `/mcp`, `/mcp reload` |
| `suites/tui/tui_builtin_tools_test.py` | the client's own built-ins when the server offers none: `read_file`/`write_file`/`edit_file`/`exec_shell_command`/`file_glob_search`/`grep_search`/`get_info`, all executed via `docker exec` in the container |
| `suites/tui/tui_skills_test.py` | client-side skills: `.claude/skills` merge into list result, read from disk first, server fallback |
| `suites/tui/tui_skills_mcp_test.py` | SEP-2640 skills over MCP: skills/list merge, skills_read via resources/read (uri and name resolution), skill_exec runs the script in the container, capability-declaration errors |
| `suites/tui/tui_skills_cache_test.py` | the skills-extension probe caches only unambiguous answers: a transient failure (server briefly down) is re-probed after recovery instead of being cached as "not declared" |
| `suites/tui/tui_badrequest_history_test.py` | a permanent HTTP 400 does not destroy the chat history: heals on the working copy, commits only on a successful retry, `/save` still holds the loaded messages |
| `suites/tui/tui_dotenv_settings_test.py` | `LLAMA_TUI_*` settings from the `.env` files apply at startup and are re-applied on `/clear` |
| `suites/tui/tui_compact_restart_guard_test.py` | a failed COMPACT=2 restart (empty continuation prompt) resets the in-restart flag via RAII – compaction keeps working on later turns |
| `suites/tui/tui_readimage_cwd_test.py` | `read_image` is confined to the working directory: absolute paths, `../` escapes and symlink escapes are refused, plain relative paths work |
| `suites/tui/tui_tool_abort_test.py` | CTRL+C ends running tool calls: the container process is killed and the turn ends instead of running to the tool timeout |
| `suites/tui/tui_img_test.py` | `/img`: selector, directory navigation, direct path, `/img clear`, `read_image` tool with multimodal result, webp/downscale transcoding - including the real photos `test/data/slash.jpeg` (JPEG as-is) and `test/data/linus.webp` (WebP → png 2000x1267); the `IMAGE_KB` cap (rejection names it), the 8-images-per-message limit and the >8 MB multimodal regression |
| `suites/tui/tui_idle_silence_test.py` | idle rewrites no screen rows (selection-safe); busy streams do |
| `suites/tui/tui_stream_timeout_test.py` | long silent prefill does not trip the SSE deadline (no idle kill while the server processes the prompt) |
| `suites/tui/tui_tls_test.py`        | HTTPS end-to-end with a self-signed cert: `LLAMA_TUI_CA_BUNDLE`, `LLAMA_TUI_INSECURE=1`, clear SSL error without a CA |
| `suites/tui/tui_context_test.py`    | project context: `CLAUDE.md`/`AGENTS.md` injection, `LLAMA_TUI_CONTEXT_FILE` override, kept across `/clear` |
| `suites/tui/tui_set_test.py`        | `/set NAME=value`: confirmation, listing, prefix/case tolerance, validation |
| `suites/tui/tui_queue_test.py`      | `/run` prompt queue: fresh contexts, `/queue`, `/queue rm`, CTRL+C, `/clear` |
| `suites/tui/tui_save_test.py`       | `/save`: whole chat, last X messages, last X code blocks, `chats/<date>/` folder, argument validation |
| `suites/tui/tui_headless_test.py`   | headless / pipe mode: `-p PROMPT`, piped stdin, `git diff \| llama-tui -p`, exit codes, `--load` |
| `suites/tui/tui_compact_test.py`    | `/compact` and `COMPACT`: simple vs LLM auto-compaction, focus forwarding, summary kept as system message, `CONTEXT_SIZE` fallback when `/props` reports no `n_ctx` |
| `suites/tui/tui_compact_restart_test.py` | session restart at the context threshold (`COMPACT=2`): state documented via built-in write_file, continuation prompt starts the fresh session, `COMPACT=1` falls back to trimming |
| `suites/tui/tui_load_test.py`       | session resume: `/save` JSON state file, `--load` at startup, `/load` for `.json` and `.md` |
| `suites/tui/tui_toolrounds_compact_test.py` | compaction inside a long tool turn: the turn's tool results stay together, the cut lands on a turn boundary |
| `suites/tui/tui_skill_deadlock_test.py` | `docker exec` skill: a big stdin payload no longer deadlocks against the unread stdout pipe |
| `suites/tui/tui_sse_timeout_test.py` | SSE transport errors report a real HTTP status, not `HTTP 0` |
| `suites/tui/tui_stream_error_test.py` | a `data: {"error":…}` mid-stream fails the round with its message; a stream without `[DONE]`/`finish_reason` is reported truncated |
| `suites/tui/tui_headless_escape_test.py` | headless output: a tty gets sanitized (no ESC/BEL from hostile servers), a pipe keeps the raw bytes, UTF-8 survives chunk boundaries, stderr is always sanitized |
| `suites/tui/tui_mcp_reload_tools_test.py` | `/mcp reload` rebuilds the tool list the model sees (new server's tools in the next request, removed ones gone) |
| `suites/tui/tui_mcp_route_test.py`   | MCP routing by the exact `<server>_<tool>` map (servers `a`/`a_b` no longer collide); a server whose prefixed tool name hits a built-in is rejected |
| `suites/tui/tui_sse_origin_test.py`  | an SSE endpoint event pointing at a foreign origin is refused (the auth headers stay home) |
| `suites/tui/tui_tsan_test.py`        | a ThreadSanitizer session (`make tsan`) comes up without a data race |
| `suites/tui/tui_compact_ui_test.py`  | the UI stays responsive while COMPACT=3 summarizes (no lock held during the LLM call) |
| `suites/tui/tui_slowllm_compact_test.py` | the non-streaming summary runs with SSE_TIMEOUT, not TOOL_TIMEOUT |
| `suites/tui/tui_cabundle_runtime_test.py` | `/set CA_BUNDLE` applies at runtime (the override is read per request) |
| `suites/tui/tui_md_heading_test.py`  | the markdown re-import keeps `## …` content headings as content (only `## system/user/assistant/tool` separate messages) |
| `suites/tui/tui_grep_include_test.py` | `grep_search`: extended regex with an `include` filter, and a file as `path` |
| `suites/tui/live_server_test.py`    | connection, `/props` and a chat turn against a **real** server (skipped if unreachable) |
| `suites/tui/stress_pty_test.py`     | measures the render rate while streaming (informational) |
| `suites/stats/smoke_test.py`        | llama-stats CLI modes (`--plain`/`--json`/`--watch`), exit codes, edge cases |
| `suites/stats/live_stats_test.py`   | llama-stats live rate and `/slots` parsing (array + object `next_token`) |
| `suites/stats/stats_layout_test.py` | llama-stats TUI layout: no wrapping, sections, centered help box |
| `suites/stats/stats_pty_test.py`    | llama-stats TUI in a pty: alternate screen, keys, clean exit |

The mock servers (`test/mocks/*_server.py`) each take an optional port
argument and default to a fixed port, so they can also be started by hand for
interactive use:

```sh
python3 test/mocks/mock_server.py 8099 &   # general-purpose mock
LLAMA_TUI_URL=http://127.0.0.1:8099 ./llama-tui
```

## Logging

llama-tui logs to a file by default: `$XDG_STATE_HOME/llama-tui/llama-tui.log`
(fallback `~/.local/state/...`), rotating once at 5 MB (`<name>.1`).

| Setting | Values | Meaning |
|---------|--------|---------|
| `LLAMA_TUI_LOG` | path (default), `stderr`, `syslog`, `off` | sink |
| `LLAMA_TUI_LOG_LEVEL` | `ERROR`/`WARN`/`INFO`/`DEBUG`/`TRACE` | level; the `-v` flags override |
| `-v` / `-vv` / `-vvv` | – | DEBUG / TRACE / TRACE + wire dump (HTTP lines, raw SSE data) |

Default level is INFO. Logged at INFO: startup (URL, cwd), connects and
failures, MCP config loads, every tool call (name, param/result size,
duration), turn start/end (message count, completion/prompt tokens, t/s),
context-pressure drops. WARN: bad-request self-healing drops, tool-round
limit. DEBUG: HTTP requests (method, URL, status, duration, size). TRACE:
every SSE data line.

## llama-stats dashboard

A lean, read-only **TUI dashboard** for `llama-server`, built from the same
project and sharing the `http`/`json` libraries – its own standalone static
binary. Unix philosophy: it does one thing – show what your server is doing –
and gets out of the way. It never mutates server state; every output mode is
pipe-friendly.

Data sources: `GET /health`, `/props`, `/slots`, `/metrics` (requires the
server's `--metrics`), `/lora-adapters`. `/props` and `/lora-adapters` rarely
change, so they are fetched once and cached; every poll only hits `/health`,
`/slots` and `/metrics`. Live token rates are computed from `/slots` samples,
so they work without `--metrics`.

`/metrics` coverage: all metrics documented in the llama.cpp server README -
the token/second counters, the `prompt_tokens_seconds` /
`predicted_tokens_seconds` throughput gauges (preferred over the derived
averages when present), `requests_processing`/`requests_deferred`,
`n_tokens_max`, `n_decode_total`, `n_busy_slots_per_decode`, the three
`spec_decode_*` counters plus the per-position accepted tokens, and the
ten `prompt_cache_disk_*` metrics (the cache line only shows when something
happened). Missing metrics degrade gracefully - nothing is faked as 0.

Uptime: the **tool uptime** (exact - seconds since `llama-stats` started).
No estimates. Shown in the SERVER section and in the JSON snapshot
(`uptime.tool_sec`).

```sh
./llama-stats                            # TUI, default http://127.0.0.1:8080
./llama-stats http://llama-cpp:8080      # URL as argument
LLAMA_TUI_URL=http://host:8080 ./llama-stats
LLAMA_TUI_API_KEY=*** ./llama-stats
LLAMA_TUI_CA_BUNDLE=/path/ca.pem ./llama-stats   # TLS: custom CA bundle
LLAMA_TUI_INSECURE=1 ./llama-stats               # TLS: skip verification
./llama-stats --help
```

Modes – the Unix part:

| Mode                        | Behavior                                              |
|-----------------------------|-------------------------------------------------------|
| *(default on a TTY)*        | full-screen TUI, polls every `--interval` seconds     |
| `--plain`                   | one plain-text snapshot, then exit                    |
| `--json`                    | one JSON snapshot, then exit (pipe into `jq`)         |
| `--watch`                   | plain-text snapshots every `--interval` (like `watch`) |
| *stdout not a TTY, no flag* | automatically behaves like `--plain`                  |

```sh
llama-stats --json | jq '.derived.live_tps'          # current generation rate
llama-stats --json | jq '.uptime'                    # exact tool uptime (uptime.tool_sec)
llama-stats --plain | grep throughput                # one-liner check
watch -n 2 llama-stats --plain --no-color            # classic watch loop
```

Options: `URL`/`--url`, `--interval S` (default 1.0), `--window S` (sliding
window for live rates, default 3.0), `--timeout S` (default 5), `--api-key-file
F` (read the bearer token from the first line of file `F`), `--no-color`. The
API key is taken from `--api-key-file` or the `LLAMA_TUI_API_KEY` environment
variable - never from `--api-key` on the command line, because argv is visible
to other local users via the process list. Exit status: `0` reachable,
`1` unreachable, `2` usage error. Keys in the TUI: `q`/Ctrl-C quit, `r` refresh,
`p` pause, `h`/`?` help.

## Structure

```
src/json.hpp      minimal JSON parser/serializer (header-only) - shared
src/http.hpp      HTTP client over statically linked libcurl (TLS, chunked,
                  content-encoding, SSE; abort callback) - shared
src/http.cpp
src/main.cpp      llama-tui: TUI (rendering, input, chat/tool logic)
src/sanitize.hpp  terminal-escape sanitiser + llama-server media-marker
                  scrubber - shared by both binaries
src/skills.hpp    Claude-compatible skills: .claude/skills scan + frontmatter parse
src/stats_main.cpp llama-stats: dashboard entry point
src/prom.cpp/hpp  Prometheus text-format parser (llama-stats)
src/stats.cpp/hpp server/slot state collection (llama-stats)
src/render.cpp/hpp dashboard rendering (llama-stats)
src/tui.cpp/hpp   dashboard TUI loop (llama-stats)
test/             mock servers and tests
```

The `http`/`json` libraries exist exactly once and are linked into both
binaries.

## Notes

- HTTP is libcurl, statically linked - `http://` and `https://` take the same
  code path. TLS verification uses the system CA bundle (probed at runtime:
  Debian/Ubuntu/Alpine/Arch, RHEL/Fedora, openSUSE paths; overridable with
  `SSL_CERT_FILE`/`CURL_CA_BUNDLE`, `LLAMA_TUI_CA_BUNDLE` or `/set CA_BUNDLE=`).
  Self-signed server? `LLAMA_TUI_INSECURE=1` or `/set INSECURE=1` skips
  verification (`curl -k` semantics). The static libs are fetched once with
  `make deps` (Alpine packages + source builds for OpenSSL/libpsl; see
  `scripts/fetch-deps.sh`).
- Secrets stay out of argv and the input history: `llama-stats` takes the API
  key from `--api-key-file` or `LLAMA_TUI_API_KEY` (never `--api-key` on the
  command line), and `/set API_KEY=...` is kept out of the input history so
  the up arrow cannot reveal it. Server output is sanitised (control/escape
  sequences stripped) identically in both binaries (`src/sanitize.hpp`).
- The `/tools` endpoint format follows the internal server documentation
  (`tools/server/README-dev.md` in the llama.cpp repo); this endpoint is
  unstable and may change.