"""The AI models that can run Lucia.

Every backend has the same job: take Lucia's system prompt and the recent conversation (the last message is the
current turn, with the live game state in it), optionally one JPEG screenshot, optionally permission to search the
web, and return Lucia's reply as a dict matching the reply schema: {"say": str, "actions": [...]}.

    claude-cli     the signed-in Claude Code CLI (Claude Pro/Max subscription)            tested
    anthropic-api  the Anthropic API (ANTHROPIC_API_KEY)                                  tested
    openai-api     the OpenAI API (OPENAI_API_KEY)                                        experimental
    codex-cli      the signed-in OpenAI Codex CLI (ChatGPT subscription)                  experimental
    gemini-api     the Gemini API (GEMINI_API_KEY)                                        experimental
    antigravity-cli  the signed-in Google Antigravity CLI (Google AI Pro/Ultra or free)   experimental
                   (Google moved personal and Google AI subscription sign-in from Gemini CLI to Antigravity CLI
                   in June 2026; it can't attach screenshots in headless mode, so "look" is off with it)

Pick one with LUCIA_LLM in .env (`lucia setup`). LUCIA_MODEL overrides the model.
"""

from __future__ import annotations

import asyncio
import base64
import json
import os
import re
import shutil
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent

DEFAULT_MODELS = {
    "claude-cli": "claude-opus-5-5",
    "anthropic-api": "claude-opus-5-5",
    "openai-api": "gpt-6.2-sol",
    "codex-cli": "gpt-6.2-sol",
    "gemini-api": "gemini-4-hydrogen",
    "antigravity-cli": "",  # the CLI's own default for your plan (`agy models` lists them)
}


class CantSee(RuntimeError):
    """This backend can't take a screenshot: the bridge tells the player instead of failing."""


def parse_json_reply(text: str) -> dict:
    """The reply object from a model's text: the whole text if it's JSON, else the last {...} block in it."""
    text = (text or "").strip()
    if text.startswith("```"):
        text = re.sub(r"^```[a-z]*\s*|\s*```$", "", text)
    try:
        v = json.loads(text)
        if isinstance(v, dict):
            return v
    except json.JSONDecodeError:
        pass
    for m in sorted(re.finditer(r"\{.*\}", text, re.S), key=lambda m: -m.start()):
        try:
            v = json.loads(m.group(0))
            if isinstance(v, dict):
                return v
        except json.JSONDecodeError:
            continue
    return {"say": text[:400], "actions": []}


def fold_history(messages: list[dict]) -> str:
    """Single-turn CLIs: the short history goes in front of the current turn as plain text."""
    parts = [f"{'Player' if m['role'] == 'user' else 'You'}: {m['content']}" for m in messages[:-1]]
    prompt = ""
    if parts:
        prompt += "<recent_conversation>\n" + "\n".join(parts) + "\n</recent_conversation>\n\n"
    return prompt + messages[-1]["content"]


def json_instructions(schema: dict) -> str:
    return ("\n\nAnswer with ONLY one JSON object (no markdown, no other text) that matches this JSON schema:\n"
            + json.dumps(schema))


async def run_cli(args: list[str], stdin: str, timeout: float = 120, cwd: str | None = None) -> str:
    proc = await asyncio.create_subprocess_exec(
        *args, stdin=asyncio.subprocess.PIPE, stdout=asyncio.subprocess.PIPE, stderr=asyncio.subprocess.PIPE,
        cwd=cwd or str(HERE))
    try:
        out, err = await asyncio.wait_for(proc.communicate(stdin.encode()), timeout=timeout)
    except asyncio.TimeoutError:
        proc.kill()
        raise RuntimeError(f"{Path(args[0]).name} timed out after {timeout:.0f} s")
    if proc.returncode != 0:
        raise RuntimeError(f"{Path(args[0]).name} exit {proc.returncode}: {err.decode(errors='replace')[-400:]}")
    return out.decode(errors="replace")


class Backend:
    name = "?"
    can_see = True  # takes a screenshot (the "look" action and the pause-menu reader)

    def __init__(self, model: str, effort: str, schema: dict):
        self.model = model or DEFAULT_MODELS.get(self.name, "")
        self.effort, self.schema = effort, schema

    async def reply(self, system: str, messages: list[dict], image_jpeg_b64: str = "", schema: dict | None = None,
                    web: bool = False) -> dict:
        raise NotImplementedError


# ----------------------------------------------------------------------------- Anthropic


class AnthropicApiBackend(Backend):
    name = "anthropic-api"

    def __init__(self, model: str, effort: str, schema: dict):
        super().__init__(model, effort, schema)
        import anthropic
        self.client = anthropic.AsyncAnthropic(timeout=60.0)

    async def reply(self, system, messages, image_jpeg_b64="", schema=None, web=False):
        if image_jpeg_b64:
            last = messages[-1]
            messages = messages[:-1] + [{"role": "user", "content": [
                {"type": "image", "source": {"type": "base64", "media_type": "image/jpeg", "data": image_jpeg_b64}},
                {"type": "text", "text": last["content"]}]}]
        resp = await self.client.messages.create(
            model=self.model,
            max_tokens=4000,
            system=system,
            messages=messages,
            output_config={"effort": self.effort, "format": {"type": "json_schema", "schema": schema or self.schema}},
            **({"tools": [{"type": "web_search_20260209", "name": "web_search", "max_uses": 3}]} if web else {}),
        )
        if resp.stop_reason == "refusal":
            return {"say": "Not touching that one. Ask me something else.", "actions": []}
        texts = [b.text for b in resp.content if b.type == "text"]
        return json.loads(texts[-1] if texts else "{}")


class ClaudeCliBackend(Backend):
    """The signed-in Claude Code CLI (`claude -p`): runs on a Claude Pro/Max subscription, no key stored."""

    name = "claude-cli"

    def __init__(self, model: str, effort: str, schema: dict):
        super().__init__(model, effort, schema)
        self.exe = shutil.which("claude") or str(Path.home() / ".local/bin/claude")

    async def reply(self, system, messages, image_jpeg_b64="", schema=None, web=False):
        prompt = fold_history(messages)
        args = [self.exe, "-p", "--model", self.model, "--effort", self.effort, "--system-prompt", system,
                "--tools", "WebSearch" if web else "", *(["--allowedTools", "WebSearch"] if web else []),
                "--json-schema", json.dumps(schema or self.schema),
                "--no-session-persistence", "--strict-mcp-config", "--setting-sources", ""]
        if image_jpeg_b64:
            # an image goes in as a stream-json user message (image block + text)
            args += ["--input-format", "stream-json", "--output-format", "stream-json", "--verbose"]
            stdin = json.dumps({"type": "user", "message": {"role": "user", "content": [
                {"type": "image", "source": {"type": "base64", "media_type": "image/jpeg", "data": image_jpeg_b64}},
                {"type": "text", "text": prompt}]}}) + "\n"
        else:
            args += ["--output-format", "json"]
            stdin = prompt
        out = await run_cli(args, stdin)
        if image_jpeg_b64:
            env = {}
            for ln in out.splitlines():
                try:
                    o = json.loads(ln)
                except json.JSONDecodeError:
                    continue
                if o.get("type") == "result":
                    env = o
        else:
            env = json.loads(out)
        so = env.get("structured_output")
        if isinstance(so, dict):
            return so
        return parse_json_reply(env.get("result", ""))


# ----------------------------------------------------------------------------- OpenAI (experimental)


class _Http:
    _session = None

    @classmethod
    async def post(cls, url: str, body: dict, headers: dict, timeout: float = 90) -> tuple[int, dict]:
        import aiohttp
        if cls._session is None:
            cls._session = aiohttp.ClientSession()
        async with cls._session.post(url, json=body, headers=headers, timeout=aiohttp.ClientTimeout(total=timeout)) as r:
            try:
                data = await r.json(content_type=None)
            except Exception:  # noqa: BLE001
                data = {"error": {"message": (await r.text())[:300]}}
            return r.status, data


def _err(data: dict) -> str:
    e = data.get("error")
    return (e.get("message") if isinstance(e, dict) else str(e or data))[:300]


class OpenAIApiBackend(Backend):
    """OpenAI Responses API over HTTPS (OPENAI_API_KEY). Strict JSON-schema output, image input, web_search tool."""

    name = "openai-api"
    URL = "https://api.openai.com/v1/responses"

    async def reply(self, system, messages, image_jpeg_b64="", schema=None, web=False):
        key = os.environ.get("OPENAI_API_KEY", "")
        if not key:
            raise RuntimeError("OPENAI_API_KEY isn't set (run `lucia setup`)")
        inp = [{"role": m["role"], "content": m["content"]} for m in messages[:-1]]
        last = [{"type": "input_text", "text": messages[-1]["content"]}]
        if image_jpeg_b64:
            last.append({"type": "input_image", "image_url": f"data:image/jpeg;base64,{image_jpeg_b64}", "detail": "high"})
        inp.append({"role": "user", "content": last})
        body = {"model": self.model, "instructions": system, "input": inp,
                "text": {"format": {"type": "json_schema", "name": "lucia_reply", "strict": True,
                                    "schema": schema or self.schema}},
                "reasoning": {"effort": self.effort}}
        if web:
            body["tools"] = [{"type": "web_search"}]
            body["max_tool_calls"] = 3
        headers = {"Authorization": f"Bearer {key}"}
        status, data = await _Http.post(self.URL, body, headers)
        if status == 400 and "reasoning" in _err(data).lower():  # a model without reasoning settings
            body.pop("reasoning", None)
            status, data = await _Http.post(self.URL, body, headers)
        if status != 200:
            raise RuntimeError(f"OpenAI HTTP {status}: {_err(data)}")
        texts = [c.get("text", "") for item in data.get("output", []) if item.get("type") == "message"
                 for c in item.get("content", []) if c.get("type") == "output_text"]
        if not texts and any(c.get("type") == "refusal" for item in data.get("output", [])
                             for c in item.get("content", []) if isinstance(c, dict)):
            return {"say": "Not touching that one. Ask me something else.", "actions": []}
        return parse_json_reply(texts[-1] if texts else "")


class CodexCliBackend(Backend):
    """The signed-in OpenAI Codex CLI (`codex exec`): runs on a ChatGPT Plus/Pro subscription, no key stored.
    Read-only sandbox, no approvals, no saved sessions, in an empty temporary folder."""

    name = "codex-cli"

    def __init__(self, model: str, effort: str, schema: dict):
        super().__init__(model, effort, schema)
        self.exe = shutil.which("codex") or "codex"

    async def reply(self, system, messages, image_jpeg_b64="", schema=None, web=False):
        with tempfile.TemporaryDirectory(prefix="lucia_codex_") as d:
            dp = Path(d)
            (dp / "schema.json").write_text(json.dumps(schema or self.schema), encoding="utf-8")
            args = [self.exe, "exec", "-", "--sandbox", "read-only", "--ephemeral", "--skip-git-repo-check",
                    "-c", 'approval_policy="never"', "-c", f'web_search="{"live" if web else "disabled"}"',
                    "-c", f'model_reasoning_effort="{self.effort}"',
                    "-c", "developer_instructions=" + json.dumps(system),
                    "--output-schema", str(dp / "schema.json"), "-o", str(dp / "last.json")]
            if self.model:
                args += ["-m", self.model]
            if image_jpeg_b64:
                (dp / "screen.jpg").write_bytes(base64.b64decode(image_jpeg_b64))
                args += ["-i", str(dp / "screen.jpg")]
            out = await run_cli(args, fold_history(messages), timeout=150, cwd=d)
            last = dp / "last.json"
            text = last.read_text(encoding="utf-8") if last.exists() else out
        return parse_json_reply(text)


# ----------------------------------------------------------------------------- Google (experimental)


class GeminiApiBackend(Backend):
    """Gemini API generateContent over HTTPS (GEMINI_API_KEY). JSON-schema output, image input, Google Search."""

    name = "gemini-api"

    async def reply(self, system, messages, image_jpeg_b64="", schema=None, web=False):
        key = os.environ.get("GEMINI_API_KEY", "")
        if not key:
            raise RuntimeError("GEMINI_API_KEY isn't set (run `lucia setup`)")
        contents = [{"role": "user" if m["role"] == "user" else "model", "parts": [{"text": m["content"]}]}
                    for m in messages[:-1]]
        last = [{"text": messages[-1]["content"]}]
        if image_jpeg_b64:
            last.append({"inlineData": {"mimeType": "image/jpeg", "data": image_jpeg_b64}})
        contents.append({"role": "user", "parts": last})
        body = {"systemInstruction": {"parts": [{"text": system}]}, "contents": contents,
                "generationConfig": {"responseMimeType": "application/json",
                                     "responseJsonSchema": schema or self.schema}}
        if web:
            body["tools"] = [{"googleSearch": {}}]
        url = f"https://generativelanguage.googleapis.com/v1beta/models/{self.model}:generateContent"
        headers = {"x-goog-api-key": key}
        status, data = await _Http.post(url, body, headers)
        if status == 400:
            # an older model (or search + schema not allowed together): ask for the JSON in words instead
            body["generationConfig"] = {}
            body["systemInstruction"]["parts"][0]["text"] = system + json_instructions(schema or self.schema)
            status, data = await _Http.post(url, body, headers)
        if status != 200:
            raise RuntimeError(f"Gemini HTTP {status}: {_err(data)}")
        cands = data.get("candidates") or []
        if not cands:
            return {"say": "Not touching that one. Ask me something else.", "actions": []}
        parts = (cands[0].get("content") or {}).get("parts") or []
        return parse_json_reply("".join(p.get("text", "") for p in parts if not p.get("thought")))


class AntigravityCliBackend(Backend):
    """Google's Antigravity CLI (`agy -p`), signed in once with your Google account (`agy login`): runs on a
    Google AI Pro/Ultra plan (or the free tier). Headless mode can't attach images, so "look" is unavailable.
    Runs in an empty temporary folder with file writes and commands denied."""

    name = "antigravity-cli"
    can_see = False
    DENY = {"permissions": {"deny": ["write_file(*)", "command(*)", "execute_url(*)"]}}

    def __init__(self, model: str, effort: str, schema: dict):
        super().__init__(model, effort, schema)
        self.exe = shutil.which("agy") or "agy"

    async def reply(self, system, messages, image_jpeg_b64="", schema=None, web=False):
        if image_jpeg_b64:
            raise CantSee("Antigravity CLI can't take a screenshot")
        prompt = f"<instructions>\n{system}\n</instructions>\n\n{fold_history(messages)}"
        with tempfile.TemporaryDirectory(prefix="lucia_agy_") as d:
            args = [self.exe, "-p", "--input-format", "stream-json", "--output-format", "json",
                    "--json-schema", json.dumps(schema or self.schema), "--effort", self.effort,
                    "--settings", json.dumps(self.DENY)]
            if self.model:
                args += ["--model", self.model]
            stdin = json.dumps({"event": "user", "message": {"content": prompt}}) + "\n"
            proc_out = await run_cli(args, stdin, timeout=150, cwd=d)
        env = {}
        for ln in [proc_out] + proc_out.splitlines():
            try:
                o = json.loads(ln)
            except json.JSONDecodeError:
                continue
            if isinstance(o, dict) and ("structured_output" in o or "response" in o):
                env = o
        if isinstance(env.get("structured_output"), dict):
            return env["structured_output"]
        if env.get("error"):
            raise RuntimeError(f"agy: {str(env['error'])[:300]}")
        return parse_json_reply(env.get("response", proc_out))


BACKENDS: dict[str, type[Backend]] = {
    "claude-cli": ClaudeCliBackend,
    "anthropic-api": AnthropicApiBackend,
    "openai-api": OpenAIApiBackend,
    "codex-cli": CodexCliBackend,
    "gemini-api": GeminiApiBackend,
    "antigravity-cli": AntigravityCliBackend,
}


def pick_backend(kind: str, model: str, effort: str, schema: dict) -> Backend:
    cls = BACKENDS.get(kind)
    if cls is None:
        raise SystemExit(f"Unknown LUCIA_LLM {kind!r}. Choose one of: {', '.join(BACKENDS)}")
    return cls(model, effort, schema)
