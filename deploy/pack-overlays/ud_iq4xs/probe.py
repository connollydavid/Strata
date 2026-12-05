#!/usr/bin/env python3
"""Check the ud_iq4xs overlay's rendering contract.

Run from the engine worktree with its venv:

    .venv/bin/python deploy/pack-overlays/ud_iq4xs/probe.py \
        deploy/pack-overlays/ud_iq4xs/chat_template.jinja
"""
from __future__ import annotations

import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "terminal"))

from serve.frontend import ChatTemplate, parser_for_template  # noqa: E402
from serve.toolformat import tool_format  # noqa: E402

OPEN = "<" + "think" + ">"
CLOSE = "</" + "think" + ">"


def segment(prompt: str) -> str:
    return prompt.split("<|im_start|>assistant\n", 1)[1].split("<|im_end|>", 1)[0]


def counts(text: str) -> tuple[int, int]:
    return text.count(OPEN), text.count(CLOSE)


def main() -> int:
    template = ChatTemplate(sys.argv[1] if len(sys.argv) > 1
                            else Path(__file__).with_name("chat_template.jinja"))
    history = [{"role": "user", "content": "q1"},
               {"role": "assistant", "content": OPEN + "real reasoning" + CLOSE + "final"},
               {"role": "user", "content": "q2"}]
    inline = counts(segment(template.render(history)))

    history[1] = {"role": "assistant", "content": "final", "reasoning_content": "real reasoning"}
    field = counts(segment(template.render(history)))

    history[1] = {"role": "assistant", "content": "final"}
    empty = counts(segment(template.render(history)))

    source = template.source
    failures = []
    if inline != (1, 1):
        failures.append(f"inline reasoning rendered {inline}, want (1, 1)")
    if field != (1, 1):
        failures.append(f"reasoning_content rendered {field}, want (1, 1)")
    if empty != (1, 1):
        failures.append(f"no reasoning rendered {empty}, want (1, 1) (cache-safe block)")
    if tool_format(source) != "xml":
        failures.append(f"tool format {tool_format(source)!r}, want 'xml'")
    if parser_for_template(source).__name__ != "OutputParser":
        failures.append(f"parser {parser_for_template(source).__name__}, want OutputParser")

    for failure in failures:
        print("FAIL:", failure)
    if failures:
        return 1
    print("PASS: inline 1/1, reasoning_content 1/1, no-reasoning 1/1, XML/OutputParser")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
