"""Real RPC, loopback provider, stdio mock MCP, no cloud services."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

base = Path(__file__).resolve().parents[1]
seen = []


class Model(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        seen.append(request)
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        e = dict(id="test", object="chat.completion.chunk", model="test",
                 choices=[dict(index=0, delta=dict(role="assistant", content="OK"),
                               finish_reason="stop")])
        self.wfile.write(("data: " + json.dumps(e) + "\n\ndata: [DONE]\n\n").encode())


def call(cmd, *, error=None, **kwargs):
    global seq
    seq += 1
    proc.stdin.write(json.dumps(dict(id=seq, type=cmd, **kwargs)) + "\n")
    proc.stdin.flush()
    data = None
    while True:
        line = proc.stdout.readline()
        assert line, proc.poll()
        row = json.loads(line)
        if row["type"] == "response":
            assert row["id"] == seq, row
            assert row["success"] == (error is None), row
            if error:
                assert row["code"] == error, row
            data = row.get("data")
            if cmd != "prompt":
                return data
        if row["type"] == "agent_settled":
            assert row["disposition"] == "completed", row
            return seen[-1]


seq = 0
with tempfile.TemporaryDirectory() as p, ThreadingHTTPServer(("127.0.0.1", 0), Model) as http:
    threading.Thread(target=http.serve_forever, daemon=True).start()
    root = Path(p)
    cfg = root / "config" / "abird" / "agentc"
    cfg.mkdir(parents=True)
    log = root / "idle.log"
    (cfg / "mcp.jsonc").write_text(json.dumps({"servers": {"mock": {
        "command": sys.executable, "args": [str(base / "tests/mcp_mock.py")],
        "env": {"MCP_MOCK_IDLE_NOTIFY_MS": "750", "MCP_MOCK_LOG": str(log)},
        "timeout_ms": 5000}}}))
    env = dict(HOME=p, XDG_CONFIG_HOME=str(root / "config"),
               AGENTC_MCP_CONNECT_TIMEOUT_MS="5000", PATH=os.environ["PATH"])
    skill = root / "skills" / "local"
    skill.mkdir(parents=True)
    (skill / "SKILL.md").write_text("---\nname: local\ndescription: LOCAL_INDEX\n---\nBODY_ONLY")
    args = [sys.argv[1] if len(sys.argv) > 1 else base / "build/agentc", "--mode", "rpc",
            "--no-approve", "--offline", "--no-session", "--tools", "read,mcp__mock__echo",
            "--managed-mcp", "mock", "--provider", "openai", "--api-key", "localmock",
            "--model", "test", "--base-url", f"http://127.0.0.1:{http.server_port}/v1",
            "--system", "explicit"]
    with subprocess.Popen(args, cwd=root, env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          text=True, bufsize=1) as proc:
        try:
            assert "managed_capabilities_v1" in call("hello")["capabilities"]
            before = call("prompt", text="hello")
            assert "LOCAL_INDEX" not in json.dumps(before)
            state = call("apply_capabilities", expected_revision=0, mode="compose",
                         system="keep me", skill_roots=[str(root / "skills")], skill_count=1,
                         tools=["read", "mcp__mock__echo"], max_tokens=500, reserve=999, keep=321)
            assert state["skills"] == ["local"] and state["revision"] == 1
            assert state["max_tokens"] == 500 and state["reserve"] == 999
            call("set_active_tools", tools=["bash"], error="inactive_tool")
            call("set_system_prompt", system="no", expected_revision=0, error="revision_conflict")
            call("apply_capabilities", skill_count=2, error="invalid_capabilities")
            assert call("list_skills")["revision"] == 1
            import time
            for _ in range(100):
                if log.exists() and log.read_text().count("tools/list") >= 4:
                    break
                time.sleep(0.04)
            table = ["read", "mcp__mock__fresh"]
            state = call("apply_capabilities", tools=table, refresh="mock", expected_revision=1)
            assert state["tools"] == table
            after = call("prompt", text="after")
            assert [t["function"]["name"] for t in after["tools"]] == table
            assert "LOCAL_INDEX" in json.dumps(after) and "BODY_ONLY" not in json.dumps(after)
            assert "keep me" in json.dumps(after) and "hello" in json.dumps(after)
            call("apply_capabilities", skill_roots=[], tools=[], expected_revision=2)
            after = call("prompt", text="removed")
            assert not after.get("tools") and "LOCAL_INDEX" not in json.dumps(after)
            assert call("get_context_usage")["revision"] == 3
            print("PASS stdio capabilities: real MCP refresh, next request, pinned tools, Skill index, CAS, history")
        finally:
            proc.stdin.close()
            proc.wait(timeout=5)
            http.shutdown()
