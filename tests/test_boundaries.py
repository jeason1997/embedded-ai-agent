"""Offline architecture checks. Read production source only, never run the apps."""

import ast
import os
import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CORE = ROOT / "firmware" / "core"


def sources(directory, extensions):
    for parent, dirs, files in os.walk(directory):
        dirs[:] = [d for d in dirs if not d.startswith(".") and d not in {
            "tests", "__pycache__", "build", "venv", "node_modules", "data"
        }]
        for name in files:
            path = Path(parent) / name
            if path.suffix in extensions:
                yield path, path.read_text(encoding="utf-8-sig")


def imports(tree):
    for node in ast.walk(tree):
        if isinstance(node, ast.Import):
            yield from (alias.name for alias in node.names)
        elif isinstance(node, ast.ImportFrom) and node.module:
            yield from (node.module + "." + alias.name for alias in node.names)


class Boundaries(unittest.TestCase):
    def reject(self, pattern, path, source, reason):
        match = re.search(pattern, source, re.IGNORECASE)
        if match:
            line = source.count("\n", 0, match.start()) + 1
            self.fail(f"{path.relative_to(ROOT)}:{line} {reason}")

    def test_cloud_endpoints_and_credentials_stay_off_the_pc(self):
        for app in ("web", "cli"):
            files = list(sources(ROOT / app, {".py", ".html", ".js", ".mjs"}))
            self.assertTrue(files, f"missing sources for {app}")
            for path, source in files:
                self.reject(
                    r"\b(?:doubao\.com|deepseek\.com|openai\.com|volces\.com|"
                    r"(?:dashscope|maas)\.aliyuncs\.com)\b|/chat/completions?\b|/sami/voicegenie",
                    path, source, "AI service endpoint in presentation code",
                )
                self.reject(
                    r"\b(?:\w+_)?api_?key\b|\bauthorization\b|\b(?:doubao_cookie|cookie|a_bogus|"
                    r"msToken|sessionid|document\.cookie)\b|(?:device_config\.h|har_session\.json)",
                    path, source, "provider credentials in presentation code",
                )

    def test_python_clients_have_no_cloud_or_speech_dependencies(self):
        blocked = {
            "requests", "http.client", "httpx", "aiohttp", "urllib.request", "urllib3",
            "playwright", "selenium", "openai", "dashscope", "ollama", "anthropic",
            "speech_recognition", "vosk", "whisper", "faster_whisper", "gtts", "pyttsx3", "edge_tts",
        }
        for app in ("web", "cli"):
            # Only the CLI uses a WebSocket client. The browser opens its own device socket.
            forbidden = blocked | ({"websocket", "websockets"} if app == "web" else set())
            for path, source in sources(ROOT / app, {".py"}):
                for module in imports(ast.parse(source)):
                    if any(module == dep or module.startswith(dep + ".") for dep in forbidden):
                        self.fail(f"{path.relative_to(ROOT)} imports {module}")

    def test_browser_leaves_speech_and_cloud_requests_to_the_device(self):
        browser = list(sources(ROOT / "web", {".html", ".js", ".mjs"}))
        self.assertTrue(browser, "missing browser sources")
        for path, source in browser:
            self.reject(
                r"\b(?:webkit)?(?:SpeechRecognition|SpeechSynthesis(?:Utterance)?)\b",
                path, source, "browser ASR or TTS",
            )
            self.reject(
                r"""\b(?:fetch|WebSocket|EventSource|sendBeacon)\s*\(\s*['"\x60](?:https?:|wss?:)?//[\w.]""",
                path, source, "hard-coded network destination",
            )

    def test_core_uses_portable_interfaces(self):
        standard = set("""
            assert complex ctype errno fenv float inttypes iso646 limits locale math setjmp
            signal stdalign stdarg stdatomic stdbool stddef stdint stdio stdlib stdnoreturn
            string tgmath threads time uchar wchar wctype
        """.split())
        core = list(sources(CORE, {".c", ".h"}))
        self.assertTrue(core, "missing firmware core")
        for path, source in core:
            code = re.sub(r"/\*.*?\*/|(?<!:)//[^\n]*", "", source, flags=re.DOTALL)
            for header in re.findall(r'^\s*#\s*include\s*[<"]([^>"]+)', code, re.MULTILINE):
                if header.endswith(".h") and header[:-2] in standard:
                    continue
                candidates = ((base / header).resolve() for base in (path.parent, CORE))
                if not any(file.is_relative_to(CORE) and file.is_file() for file in candidates):
                    self.fail(f"{path.relative_to(ROOT)} depends on {header} outside the core")
            self.reject(
                r"(?<![a-z0-9])(?:esp_|esp32|httpd_|i2s_|gpio_|xTask|vTask|FreeRTOS|WebSocket|"
                r"doubao|deepseek|qwen|voicegenie|dashscope|openai)",
                path, code, "concrete device, frontend or provider in firmware core",
            )


if __name__ == "__main__":
    unittest.main()
