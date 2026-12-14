---
description: noterm 项目红线：PTY 会话生命周期、VT 屏幕模型与回滚上限、构建自包含、终端恢复、tmp 纪律。
alwaysApply: true
enabled: true
---

# noterm 项目红线

> 通用红线见 `.agents/rules/nolang-red-lines.md`；语法与实现细节见 `AGENTS.md`。

## 1. 终端必须可恢复

- 🔴 任何退出路径（`Ctrl+Q`、最后一个标签关闭、启动失败）都必须恢复 termios、退出鼠标上报 /
  bracketed paste、离开备用屏幕（`ESC[?1049l`），并恢复光标。漏掉会留下坏终端。
- 🔴 不改写 `noterm_pty_close` / `atexit` 里的清理顺序来「简化」代码；`SIGHUP → SIGTERM →
  SIGKILL` 与 `waitpid` 回收是防僵尸进程的唯一保障。
- 🔴 信号（SIGINT/SIGTERM/SIGHUP）只置退出标志，真正的清理在主循环里做；不要在信号处理函数里
  调 `free` / `printf` / 关 fd。

## 2. 会话与屏幕

- 🔴 `NOTERM_MAX_SESSIONS`（16）是硬上限；`pty_new` / `nt_screen_new` 返回 `-1` 时 UI 必须提示，
  不能越界。屏幕槽位上限 `NT_MAX_SCREENS`（32）在 `vt.c`，两边都要尊重。
- 🔴 输出不再走「原始字节重放」：PTY 输出一律 `nt_screen_feed()` 进 VT 引擎，渲染只画可见网格。
  不要退回为在 `main.no` 里拼接/重放原始输出。
- 🔴 回滚缓冲是环形数组（`nt_screen_new` 的 scrollback 参数，默认 2000 行），不得改成无限增长。
- 🔴 标签状态是 `IDS` / `SCREENS` / `NAMES` / `DEAD` 四个并行数组，增删标签必须四个一起重建。
- 🔴 屏幕/网格尺寸与 PTY 尺寸必须同步：`nt_screen_resize()` 与 `_noterm-pty-size()` 成对调用。

## 3. 构建自包含

- 🔴 不引入外部预编译库、不依赖网络下载；`make build` 必须在离线环境成功。
- 🔴 `src/pty.c`、`src/vt.c` 保持单文件、无第三方头文件依赖；Linux 走 `posix_openpt`，macOS 走 `openpty`。
- 🔴 不支持 Windows；不要为跨平台加 `#ifdef _WIN32` 分支。

## 4. 验证门槛

- 改 `vt.c` / `vt.h`：`make vt-test` 必须通过；新增转义序列要补用例（`tests/vt_test.c`）。
- 改输入 / 标签 / 渲染：`make pty-test` 必须通过（真实 pty 上跑 smoke + 集成断言）。
- 改 `main.no`：`make vet` 与 `make fmt` 必须干净（0 error、0 warning）。
- 手测清单（真实终端 `make run`）：`vim` 进入/退出、`Ctrl+C`、缩放、滚轮回滚、鼠标选复制、
  关闭标签后 `ps` 无残留 shell。

## 5. tmp 与计划

- 临时探针、dump、ad-hoc 构建写项目根 `tmp/`，不写系统 `/tmp`。
- 可复用的测试放 `tests/`，不要留在 `tmp/`。
- 多步改动先落 `.agents/plans/`；规格与决策落 `.agents/specs/`。
- `tmp/` 里的内容不是基线，不采信、不引用。