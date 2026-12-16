# Choosing Lucia's AI

Set it with `lucia setup` (or `LUCIA_LLM` in `.env`). `LUCIA_MODEL` overrides the model for any option.

Lucia needs three things from a model: a JSON reply in a fixed shape, reading a screenshot (for "look" and the
pause-map reader) and web search (for "check online"). Replies should come back in a few seconds, so the defaults
are fast models at low effort.

| `LUCIA_LLM` | Account | Default model | Screenshots | Web search | Status |
|---|---|---|---|---|---|
| `claude-cli` | Claude Pro / Max subscription | `claude-opus-5-5` | yes | yes | tested |
| `anthropic-api` | Anthropic API key | `claude-opus-5-5` | yes | yes | tested |
| `openai-api` | OpenAI API key | `gpt-6.2-sol` | yes | yes | experimental |
| `codex-cli` | ChatGPT Plus / Pro subscription | `gpt-6.2-sol` | yes | yes | experimental |
| `gemini-api` | Gemini API key | `gemini-4-hydrogen` | yes | yes | experimental |
| `antigravity-cli` | Google account (free, Google AI Pro / Ultra) | the CLI's default | **no** | no | experimental |

*Experimental* = written from the provider's official documentation (December 2026) but not yet confirmed in-game.
If you try one, please open an issue saying how it went.

## Subscriptions (sign in once, no key stored)

### Claude (`claude-cli`)
1. Install Claude Code: https://claude.com/claude-code
2. Run `claude` in a terminal and sign in with your Claude Pro or Max account.
3. Check: `claude -p "say hi"` prints a reply.

Lucia runs `claude -p` with tools off except web search when she needs it, no MCP servers, no saved sessions.

### ChatGPT (`codex-cli`)
1. Install Node.js 18+ and then `npm install -g @openai/codex` (or `brew install --cask codex`).
2. Run `codex login` and choose **Sign in with ChatGPT**.

Lucia runs `codex exec` in a read-only sandbox, in an empty temporary folder, with approvals off and no saved
sessions. Change the model with `LUCIA_MODEL` (e.g. `gpt-6.3-astra` if your plan has it).

### Google account (`antigravity-cli`)
In June 2026 Google moved sign-in with personal accounts and Google AI Pro/Ultra plans from Gemini CLI to
**Antigravity CLI**.
1. Install it: https://antigravity.google/docs/install
2. Run `agy login` once and continue with Google.
3. `agy models` lists the models your plan has; set one with `LUCIA_MODEL` if you like.

Limits: Antigravity's headless mode can't attach images, so Lucia can't look at your screen with this option, and
its web tool needs approvals Lucia doesn't give, so she can't search online. Lucia runs it in an empty temporary
folder with file writes and commands denied.

## API keys (pay per use, key saved in `.env`)

| Option | Get a key | Notes |
|---|---|---|
| `anthropic-api` | https://console.anthropic.com > Settings > API keys | `ANTHROPIC_API_KEY` |
| `openai-api` | https://platform.openai.com/api-keys | `OPENAI_API_KEY`; uses the Responses API |
| `gemini-api` | https://aistudio.google.com/apikey | `GEMINI_API_KEY`; Google Search grounding counts against Google's search quota |

## Cost

A typical session sends a few hundred short requests (each turn carries the game state, about 3-6k tokens in and
a short reply out). With pay-per-use keys, check your provider's pricing and set a monthly spending limit in its
console. Subscriptions are limited by your plan's usage limits instead.

## Adding a provider

Add a class to `bridge/backends.py` with `name`, `can_see` and an async `reply(system, messages, image_jpeg_b64,
schema, web)` that returns a dict matching the schema, add it to `BACKENDS`, the wizard (`bridge/lucia_cli.py`) and
this page. Pull requests welcome.
