# Security

## Reporting a problem

Please **don't open a public issue** for security problems. Use GitHub's private reporting instead: the
repository's **Security** tab > **Report a vulnerability**. We'll reply as soon as we can and credit you in the
release notes if you'd like.

Examples of what counts:
- a way for a web page, another device or the internet to control Lucia or the console through the bridge
- API keys or personal data leaking into logs, the web page, issues or AI requests
- the installer or updater fetching or running something it shouldn't
- a pull request or release that contains malicious code

## How Lucia protects you

- Keys live only in `.env` on your computer (owner-only permissions on macOS/Linux). They're never logged, shown on
  the web page or sent anywhere except to the service they belong to.
- The web page listens on `127.0.0.1` only, unless you turn on Tailscale access, which is limited to your own
  private network. It has no password: never forward port 8787 to the internet.
- The installer downloads the console files only from this repository's GitHub releases and checks them against
  the release's SHA256SUMS.
- AI command-line tools run with web search as their only tool where the tool allows it (Claude Code, Codex in a
  read-only sandbox, Antigravity with writes and commands denied), in an empty temporary folder.
- Web searches contain only game words.

## Supported versions

Only the newest release gets fixes.
