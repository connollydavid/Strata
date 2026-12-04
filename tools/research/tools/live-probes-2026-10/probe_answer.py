#!/usr/bin/env python3
"""The one-requests probe used by the plan/0156 cutovers: a prompt against the
serving engine whose answer is asserted exact.

  python3 research/tools/live-probes-2026-10/probe_answer.py URL EXPECT [--max-tokens N]
  python3 research/tools/live-probes-2026-10/probe_answer.py http://127.0.0.1:18195/v1/chat/completions split-live

Prints PASS / FAIL with the reply, the stop reason and the wall time.  Exit 0 on PASS.
The completion budget sizes itself with reasoning headroom: the model thinks before
it writes (the engine caps thinking at 15360 of max_tokens so an answer has room), so
a small max_tokens measures nothing - the reply ends at "length" with empty content
and the finish-reason stats collect a fake length hit (the 2026-12-04 mistake this
tool exists to stop repeating: 4 of the cutover day's "finished at length" were
16-token-capped probes).  Default budget 512; pass --max-tokens to override.
"""
import json, sys, time, urllib.request

MAX_TOKENS_DEFAULT = 512

def finish_reason(j):
    ch = j["choices"][0]
    return ch.get("finish_reason") or (ch.get("delta") or {}).get("finish_reason") or "-"

def main():
    args = sys.argv[1:]
    budget = MAX_TOKENS_DEFAULT
    if "--max-tokens" in args:
        i = args.index("--max-tokens")
        budget = int(args[i + 1])
        del args[i:i + 2]
    url, expect = args[0], args[1]
    body = json.dumps({"messages": [{"role": "user", "content": f'Reply with exactly: {expect} (answer first, no preamble)'}],
                       "max_tokens": budget, "temperature": 0}).encode()
    t0 = time.time()
    with urllib.request.urlopen(urllib.request.Request(
            url, data=body, headers={"Content-Type": "application/json"}), timeout=900) as r:
        j = json.load(r)
    ms = (time.time() - t0) * 1000.0
    reply = j["choices"][0]["message"].get("content") or ""
    reason, usage = finish_reason(j), j.get("usage", {})
    ok = reply.strip() == expect and reason == "stop"
    print(f"{'PASS' if ok else 'FAIL'}: reply {reply.strip()!r} (stop: {reason}, {ms:.0f} ms, "
          f"{usage.get('completion_tokens')} completion tokens incl. {usage.get('completion_tokens_details', {}).get('reasoning_tokens', 0)} reasoning)")
    if not ok and reason != "stop":
        print(f"  hint: the budget ended before an answer; raise max_tokens (reasoning ran first)")
    return 0 if ok else 1

if __name__ == "__main__":
    sys.exit(main())
