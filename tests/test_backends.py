import asyncio
import json
import base64
import unittest
from unittest import mock

import helpers  # noqa: F401
import backends

SCHEMA = {"type": "object", "properties": {"say": {"type": "string"}, "actions": {"type": "array"}},
          "required": ["say", "actions"], "additionalProperties": False}
MSGS = [{"role": "user", "content": "Player: hi"}, {"role": "assistant", "content": "hey"},
        {"role": "user", "content": "<game_state>...</game_state>\n\nPlayer: where am I?"}]


def run(coro):
    return asyncio.run(coro)


class ParseTest(unittest.TestCase):
    def test_plain_json(self):
        self.assertEqual(backends.parse_json_reply('{"say": "hi", "actions": []}')["say"], "hi")

    def test_fenced_and_wrapped(self):
        self.assertEqual(backends.parse_json_reply('```json\n{"say": "a", "actions": []}\n```')["say"], "a")
        self.assertEqual(backends.parse_json_reply('Sure! {"say": "b", "actions": []} done')["say"], "b")

    def test_not_json_becomes_say(self):
        self.assertEqual(backends.parse_json_reply("just words")["say"], "just words")


class PickTest(unittest.TestCase):
    def test_every_option_constructs(self):
        for kind in backends.BACKENDS:
            if kind == "anthropic-api":
                continue  # needs the SDK's credentials at construction
            b = backends.pick_backend(kind, "", "low", SCHEMA)
            self.assertEqual(b.name, kind)

    def test_unknown(self):
        with self.assertRaises(SystemExit):
            backends.pick_backend("nope", "", "low", SCHEMA)


class OpenAITest(unittest.TestCase):
    def test_request_shape_and_answer(self):
        sent = {}

        async def fake_post(url, body, headers, timeout=90):
            sent.update(url=url, body=body, headers=headers)
            return 200, {"output": [{"type": "web_search_call"},
                                    {"type": "message", "content": [
                                        {"type": "output_text", "text": '{"say": "on Ocean Drive", "actions": []}'}]}]}

        b = backends.OpenAIApiBackend("", "low", SCHEMA)
        with mock.patch.dict("os.environ", {"OPENAI_API_KEY": "test"}), \
                mock.patch.object(backends._Http, "post", fake_post):
            out = run(b.reply("SYSTEM", MSGS, image_jpeg_b64=base64.b64encode(b"x").decode(), web=True))
        self.assertEqual(out["say"], "on Ocean Drive")
        body = sent["body"]
        self.assertEqual(body["instructions"], "SYSTEM")
        self.assertEqual(body["text"]["format"]["type"], "json_schema")
        self.assertTrue(body["text"]["format"]["strict"])
        self.assertEqual(body["tools"], [{"type": "web_search"}])
        self.assertEqual(body["input"][-1]["content"][1]["type"], "input_image")
        self.assertEqual(sent["headers"]["Authorization"], "Bearer test")


class GeminiTest(unittest.TestCase):
    def test_request_shape_and_fallback(self):
        calls = []

        async def fake_post(url, body, headers, timeout=90):
            calls.append(json.loads(json.dumps(body)))
            if len(calls) == 1:
                return 400, {"error": {"message": "schema not supported with search"}}
            return 200, {"candidates": [{"content": {"parts": [{"text": "thinking", "thought": True},
                                                                {"text": '{"say": "yo", "actions": []}'}]}}]}

        b = backends.GeminiApiBackend("", "low", SCHEMA)
        with mock.patch.dict("os.environ", {"GEMINI_API_KEY": "test"}), \
                mock.patch.object(backends._Http, "post", fake_post):
            out = run(b.reply("SYSTEM", MSGS, web=True))
        self.assertEqual(out["say"], "yo")
        self.assertEqual(calls[0]["contents"][1]["role"], "model")
        self.assertIn("responseJsonSchema", calls[0]["generationConfig"])
        self.assertIn("JSON schema", calls[1]["systemInstruction"]["parts"][0]["text"])


class CliTest(unittest.TestCase):
    def test_codex_args(self):
        seen = {}

        async def fake_run(args, stdin, timeout=120, cwd=None):
            seen.update(args=args, stdin=stdin, cwd=cwd)
            return '{"say": "ok", "actions": []}'

        b = backends.CodexCliBackend("", "low", SCHEMA)
        with mock.patch.object(backends, "run_cli", fake_run):
            out = run(b.reply("SYSTEM", MSGS, web=True))
        self.assertEqual(out["say"], "ok")
        a = seen["args"]
        self.assertIn("--sandbox", a)
        self.assertEqual(a[a.index("--sandbox") + 1], "read-only")
        self.assertIn('web_search="live"', a)
        self.assertIn("--ephemeral", a)
        self.assertIn("<recent_conversation>", seen["stdin"])

    def test_antigravity_cant_see(self):
        b = backends.AntigravityCliBackend("", "low", SCHEMA)
        self.assertFalse(b.can_see)
        with self.assertRaises(backends.CantSee):
            run(b.reply("S", MSGS, image_jpeg_b64="eA=="))


if __name__ == "__main__":
    unittest.main()
