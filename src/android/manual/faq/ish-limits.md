# Shell 环境限制 / shell environment limits
keywords: PRoot, Arch Linux ARM, pacman, glibc, pacman-key, keyring, shell, bash, bashism, pip, 编译失败, wheel, numpy, matplotlib, Agg, Java, JDK, rg, ripgrep, grep 慢, 后台服务, background server, 1000 字符, globstar, 沙箱, rootfs, 重置 rootfs, 存储占用
kind: faq
platform: android
source: src/shared/network/README.md, src/android/app/src/main/java/com/openminis/app/sandbox/RootfsManager.kt, src/android/app/src/main/java/com/openminis/app/sandbox/PersistentShell.kt
see_also: platforms.md, concepts/directories.md

The shell is PRoot: Arch Linux ARM (aarch64, glibc), `/bin/sh` is bash in POSIX mode.
- Bash syntax (arrays, [[ ]], (( )), {1..9}) works; globstar (`**`) is off — use rg.
- Packages: `pacman -Syu --needed --noconfirm <pkg>` (sync and full upgrade together; never `pacman -Sy` alone). Search: `pacman -Ss <term>`. Which package has a command: `pacman -Fy` once, then `pacman -F <cmd>`. The first pacman run sets up the signing keyring (a few seconds).
- Not part of the base system: python, git, wget, vim, less — install them with pacman.
- One shell_execute command ≤ 1000 characters; write longer scripts with file_write and run the file.
- Write file contents with file_write / file_edit, not echo / heredoc (heredocs do work).
- Python: PyPI's manylinux aarch64 wheels work here, so `pip install` usually does (first `pacman -Syu --needed --noconfirm python python-pip`). Arch packages are an alternative: `pacman -Ss python-<name>`, e.g. python-numpy python-pandas python-matplotlib python-pillow python-scipy. matplotlib: `matplotlib.use('Agg')` (no display).
- Java: `pacman -Syu --needed --noconfirm jdk21-openjdk` (jdk17-openjdk / jdk11-openjdk / jdk8-openjdk too).
- Long-running work (builds, installs, servers): the agent's `background_job` tool runs it detached and keeps the log; interactive programs (REPLs, y/N prompts, TUIs) go in `agent_terminal` (concepts/background-jobs.md). A plain `cmd &` in shell_execute must redirect its output, or it dies with SIGPIPE: `python3 -m http.server 8765 > /dev/null 2>&1 &`.
- Search: `rg` (install once: `pacman -Syu --needed --noconfirm ripgrep`); it is much faster than `grep -r`.
- Search user files under /var/minis first, not the whole filesystem.
- Reset Rootfs (Settings → `minis://settings/rootfs`): reinstalls Arch Linux ARM — pacman/pip installs and files outside /var/minis are gone; /var/minis data stays. Updating from a build that shipped Alpine replaces the old rootfs the same way, but keeps /root.
- For work at a later time use minis-scheduled (cli/minis-scheduled.md), not crontab / at.

## 常见问法
- pip 装不上 / pip install fails
- shell 容器占用太大 / shell container is too big
- 后台启动的服务停了 / my background server died
- 能用 bash 吗 / can I use bash
