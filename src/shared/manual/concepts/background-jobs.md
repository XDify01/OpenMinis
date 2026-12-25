# 后台任务与终端 / Background jobs and agent terminals
keywords: 后台任务, 后台运行, 长任务, 编译, 构建, background job, background_job, job_id, 长时间命令, long-running, detached, nohup, 日志, log, offloads/jobs, 终端, 交互式, 交互终端, agent_terminal, PTY, REPL, TUI, y/N, 密码提示, prompt, vim, htop, 服务器控制台, server console, kill, 超时, timeout, Stop 按钮
kind: concept
platform: android
source: src/android/app/src/main/java/com/openminis/app/sandbox/jobs/BackgroundJobRegistry.kt, src/android/app/src/main/java/com/openminis/app/sandbox/jobs/SandboxJobRunner.kt, src/android/app/src/main/java/com/openminis/app/sandbox/terminals/AgentTerminals.kt, src/android/app/src/main/java/com/openminis/app/tools/BackgroundJobTool.kt, src/android/app/src/main/java/com/openminis/app/tools/AgentTerminalTool.kt, src/android/app/src/main/java/com/openminis/app/tools/AgentToolSwitch.kt
see_also: faq/ish-limits.md, concepts/directories.md

Two agent tools for work that one blocking `shell_execute` handles badly. Both are switched together in Settings → Agent Runtime → Tools → "Background Jobs & Terminals" (on by default; off removes both tools from every chat).

## background_job
- `start` runs a command detached (fresh PRoot process, same files, packages and environment as shell_execute, stdin empty) and returns a `job_id` at once. Then `output` (newest lines), `wait` (blocks up to `wait_seconds`, returns as soon as the job ends), `list`, `kill` (the whole process tree).
- Full log: `/var/minis/offloads/jobs/<job_id>.log` (capped at 16 MB; `output` keeps following the tail after that).
- States: RUNNING, COMPLETED (exit 0), FAILED, KILLED, TIMED_OUT (default timeout 4 h, max 24 h).
- Limits: 4 running jobs per chat, 8 in the app (each job is a process tree and Android limits an app's processes).
- When a job ends, the next tool result in that chat says so once.

## agent_terminal
- `open` starts an interactive shell on a real PTY (optionally typing a first command); `send` types text and key names (enter, tab, escape, up/down/left/right, ctrl_c ... ctrl_z, f1 ...); `read` returns new output since the last read (waits at most `wait_ms`, returns early when output goes quiet; while a full-screen program runs it returns the visible screen); `snapshot` returns the screen, cursor and optional scrollback; `signal`, `resize`, `close`, `list`.
- Limits: 3 open terminals per chat, 6 in the app.

## Lifetime
- Jobs and terminals keep running across turns, and the Stop button does not stop them. They end when they finish, on `kill` / `close`, on their timeout, or when the chat is closed. An app restart ends them all; their ids are gone after it.

## 常见问法
- 编译太久把对话卡住了 / a long build blocks the chat
- 后台任务还在跑吗, 怎么看日志 / is my background job still running, where is its log
- 让 agent 操作交互式程序 (python REPL, ssh 密码, vim) / let the agent drive an interactive program
