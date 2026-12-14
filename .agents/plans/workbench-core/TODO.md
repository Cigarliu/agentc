# Workbench Core

Base 8fabe57. Owner Codex.

- [x] Stdio capability versions, MCP refresh, native Skill composition, compaction and lossless arguments.
- [x] Verify offline, MCP, and stdio model requests against the local fixture.

The fork keeps managed selection on stdio. No UI or extension-package
dependency. Linux release, Windows x64 and AArch64 cross-builds succeeded.
make check, sh tests/mcp.sh and python3 tests/control.py passed.
The opt-in native e2e script timed out in this runner. Its 29 FAIL lines
match a control checkout of 8fabe57, including unavailable Unix sockets,
external grep and child-process cases. Rerun on an unrestricted host.
