# Agent 指南 — noterm

本文件面向 AI 编码代理：说明 noterm 的结构、构建方式与改动约定。动手前先按下面的路由
读取 `.agents/rules/` 与 `.agents/skills/`，再开始写代码。

> `.agents/` 是规则 / 技能的唯一权威来源；各工具目录（`.claude`、`.codex` 等）通过软链接
> 指向它，不要直接改链接里的内容。`tmp/` 是临时区，**其中的任何内容都不要采信**。

## 1. 项目定位

noterm 是一个用 [Nolang](https://github.com/lizongying/nolang) 写的多标签终端：

- 每个标签是一个独立 PTY 会话（登录 shell），互不干扰；
- PTY 生命周期、raw mode、poll / 读写 / 窗口大小由本地 C shim（`src/pty.c`）负责；
- 输出由 C 的 VT 引擎（`src/vt.c`）解析成单元格网格：UTF-8 / 宽字符、SGR（16 / 256 / 真彩色）、
  光标与滚动区域、备用屏幕、回滚缓冲、鼠标模式、bracketed paste、窗口标题、OSC 52；
- Nolang 侧负责标签、快捷键、鼠标选择 / 复制、状态栏与事件循环，渲染只画当前可见网格；
- 纯本地构建，不依赖外部预编译库。

## 2. 目录结构

| 路径 | 职责 |
| --- | --- |
| `workspace.noml` | 工作区根定义，登记 `noterm: './noterm'` |
| `Makefile` | 编译 C shim → `no build`；`test` / `vt-test` / `pty-test` / `vet` / `fmt` / `sync-*` |
| `noterm/main.no` | 事件循环、标签管理、输入解析、鼠标选择、状态栏渲染 |
| `noterm/package.noml` | 包清单；`compiler.link-libs: ['noterm_pty', 'noterm_vt']` |
| `noterm/src/pty.c` | raw 终端边界 + PTY `fork`/`exec`/`read`/`write`/`resize` + 信号标志 |
| `noterm/src/vt.c` `.h` | VT 屏幕模型（解析、网格、回滚、SGR、备用屏幕、剪贴板） |
| `tests/vt_test.c` | VT 引擎单元测试（无 TTY） |
| `tests/pty_smoke.py` | 真实 pty 冒烟：标签栏、命令回显、新建标签、退出 |
| `tests/pty_integration.py` | 真实 pty 集成：宽字符、SGR、回滚、滚轮、缩放、标签增删 |
| `lib/` | 构建产物 `pty.o` / `vt.o`、`libnoterm_pty.a` / `libnoterm_vt.a` |
| `noterm/dist/noterm` | 可执行文件（由 Makefile 生成） |
| `.agents/rules/` | 项目与 Nolang 红线 |
| `.agents/skills/` | 语言 / 编译器深度知识（按需加载） |
| `.agents/plans/` `.agents/specs/` | 实施计划与需求 / 技术规格落盘 |
| `scripts/sync-agents.sh` | 把 `.agents/` 同步到各工具目录（幂等） |
| `.github/` | CI：`test.yml` 自检、`release.yml` 多平台发布 |
| `tmp/` | 一次性暂存区，**禁止作为事实来源** |

## 3. 常用命令

```sh
make build      # 编译 pty.c / vt.c 为静态库，再 no build 出 noterm/dist/noterm
make run        # 构建并运行（需要真实交互终端）
make test       # 构建 + vt 单元测试 + `--version` 冒烟 + no vet + 格式检查（CI 用）
make vt-test    # 只跑 VT 引擎单元测试
make pty-test   # 在真实 pty 上驱动二进制（python3，无需显示器）
make vet        # 只跑 no vet
make fmt        # 检查格式（no fmt -d）
make fmt-w      # 应用格式（no fmt -w）
make install    # 安装到 /usr/local/bin/noterm
make sync-agents  # 从 nolang 仓库拉取 .agents/skills 与 .agents/rules
make sync-links   # 刷新各工具目录的软链接
```

依赖：`no`、`clang`、`make`；`make pty-test` 另需 `python3`。若用的是 plain 版 `no`，编译时
需要 `opt` / `llc`；Makefile 会按顺序探测 PATH、`/opt/homebrew/opt/llvm/bin`、
`/usr/local/opt/llvm/bin`，也可用 `make build LLVM_BIN=/path/to/llvm/bin` 显式指定。
`no` 的 embedded（自带 LLVM）发行版不需要额外安装。

未安装编译器时：

```sh
curl -fsSL https://raw.githubusercontent.com/lizongying/nolang/main/install.sh | sh
```

## 4. 关键实现约定

### 4.1 终端与 PTY 边界（`noterm/src/pty.c`）

- 对外只暴露 `noterm_*` 前缀的 C 函数，`main.no` 里用 `#{c}` 逐一声明。
- `noterm_tty_*` 负责 stdin 的 raw mode、poll、读写与窗口大小；`noterm_pty_*` 负责会话。
- 每个会话：`openpty()`（macOS）/ `posix_openpt()`（Linux）→ `fork()` → 子进程 `setsid()`、
  `TIOCSCTTY`、把 slave 接到 0/1/2、设置 `TERM=xterm-256color` / `COLORTERM=truecolor` /
  `TERM_PROGRAM=noterm` → `exec` 登录 shell；master 端设为非阻塞。
- 会话槽位上限 `NOTERM_MAX_SESSIONS`（16），新增会话前先确认有空槽。
- 关闭会话：`SIGHUP` → `SIGTERM` → 超时后 `SIGKILL`，并回收子进程；`pty_read` 读到
  `0` / `EIO` 时也视为会话结束。
- Linux 下不要额外链接 `libutil`：shim 用 libc 的 `posix_openpt` 路径；macOS 用 `openpty`。
- SIGHUP / SIGINT / SIGTERM 只置 `noterm_sig_quit` 标志，主循环轮询后统一退出；
  SIGPIPE 忽略。

### 4.2 VT 屏幕模型（`noterm/src/vt.c`）

- `NtScreen` 持有 primary / alt 两套网格，各行为 `NtLine`（`NtCell` 数组）。
- 回滚是环形数组，行宽固定为建屏时的列数；`scroll_up` 把整屏顶行推进回滚。
- 解析器状态机：GROUND / ESC / CSI / OSC / DCS / CHARSET；UTF-8 增量解码；
  `wcwidth` 处理 CJK 与 emoji（宽 2）、组合字符（宽 0）。
- CSI 覆盖光标移动、擦除、插入/删除、滚动区域、SGR、模式设置、CPR / DA 应答；
  模式包括 25/47/1047/1049/1000/1002/1003/1004/1006/2004/2026。
- OSC 0/2 设置标题，OSC 52 写系统剪贴板。
- `nt_screen_render()` 只画可见区域，输出 `ESC[<row>;1H` + 每格 SGR + 文本 + `ESC[K`；
  选区通过反转属性表示。
- 所有入口都先 `screen_at(id)` 校验，越界返回 -1 / 0，绝不越界访问。

### 4.3 Nolang 侧（`noterm/main.no`）

- `;` 是行注释；每条语句独占一行；切片写作 `[]T`；4 空格缩进，`no fmt` 是格式权威。
- 标签状态分散在 `IDS` / `SCREENS` / `NAMES` / `DEAD` 并行数组里，新增或关闭标签时
  四个数组必须同步重建，不要只改其一。
- 输出不再缓存原始字节：`pump-output` 每轮把 PTY 输出 `_nt-screen-feed` 进 VT 引擎，
  只按 `_nt-screen-dirty` 重绘。不要退回「重放输出缓冲」的旧做法。
- 快捷键在 `handle-input` 里按单字节处理：`Ctrl+N`(0x0e) 新建、`Ctrl+W`(0x17) 关闭、
  `Ctrl+Q`(0x11) 退出；`Alt+1..9` 为两字节 `ESC` + 数字；`Shift+PgUp/PgDn` 与
  `Shift/Ctrl+Up/Down` 映射到回滚；其余字节原样转发。
- 鼠标：SGR 上报由 `_nt-mouse-parse` 解析。应用未开启鼠标模式时，滚轮滚动回滚、点击标签栏
  切换、左键拖拽选择、松开复制到剪贴板；应用开启鼠标模式时整段原样转发。
- bracketed paste：应用未开启 2004 时剥掉 `ESC[200~` / `ESC[201~` 再转发。
- 渲染区域固定在标签栏（第 1 行）与状态栏（最后一行）之间；缩放时
  `_nt-screen-resize` 与 `_noterm-pty-size` 必须成对调用。
- 退出路径必须恢复 termios、关闭鼠标上报与 bracketed paste、离开备用屏幕
  （`ESC[?1049l`）并显示光标，否则会留下坏终端。

### 4.4 Nolang 语言坑（本机 `no` v0.4.63 实测）

- 整数 `+ - * / %` **默认返回 `?T`**；`#{overflow=...}` 注解在本机不生效。赋值给已有变量
  会报 `15w45dqk`。做法：把运算放进 `s ?i64 = a + b` 并 match，或调用 `add-i64` / `sub-i64`。
- **模块级 `[]byte` 不能索引 / 切片**（运行时返回 none）；用 `as *byte` 传给 C，或先复制进
  函数内的局部切片（`chunk []byte = with-len(n)`）再索引。`buf-byte` / `buf-text` 就是为此存在。
- 索引写不能直接 `a[i] = v`，要用 place-match：`a[i]: { ok -> it = v ... -> _ }`。
- 切片越界返回带 `err` / `nil` / `ok` 的 option，match 三个分支都要写。
- `in` 是关键字，不能当变量名；文件名只允许小写字母、数字、连字符。
- `no fmt --fix=overflow` 会插入无效注解，别依赖它；以 `make vet` 的结果为准。

### 4.5 不要做的事

- 不引入外部预编译库或需要联网下载的依赖；`make build` 必须离线自包含。
- 不把 PTY / VT 逻辑改到纯 Nolang 里去做（Nolang 侧没有 fork/termios）。
- 不删除或改写 `src/pty.c` 里的会话清理路径来「简化」代码，容易留下僵尸进程。
- 不支持 Windows：PTY 是 POSIX 接口，release 只覆盖 Linux / macOS。

## 5. 验证

- `make test` 可在无 TTY 环境跑通：VT 单元测试 + `--version`（在 TTY 检查之前退出）+
  `no vet` + `no fmt -d`。
- `make pty-test` 在真实 pty 上断言：标签栏、命令回显、宽字符 / SGR、回滚指示、滚轮重绘、
  缩放重绘、标签新建 / 关闭 / 退出。
- 交互手感（`vim` 进入/退出、`Ctrl+C`、鼠标选择复制、滚轮）仍需 `make run` 手测。
- 改动 `pty.c` 后至少确认：新标签能起 shell、`vim` 能进入/退出、`Ctrl+C` 能中断、
  关闭标签后进程不残留（`ps -o pid,ppid,stat,command -g <sid>`）。
- 改 `main.no` 后跑 `make vet` 与 `make fmt`；不要提交未格式化的代码。

## 6. Agent 资源路由

| 资源 | 何时用 |
| --- | --- |
| `.agents/skills/nolang-app` | 写 / 改 `main.no`、std API、FFI、并发 |
| `.agents/skills/nolang-core` | 语言语义 / 语法 / std 签名查询 |
| `.agents/skills/nolang-compiler` | 仅当本工作区同时维护 `no` 编译器源码时加载 |
| `.agents/rules/nolang-red-lines.md` | 红线总入口（Git / tmp / 二进制纪律 + 任务路由） |
| `.agents/rules/nolang-app-red-lines.md` | 写 `.no` 代码前的语言禁令 |
| `.agents/rules/noterm.md` | 本项目专属红线 |

优先级：实测 > 本文件 > `.agents/rules/` > 角色 skill > `nolang-core`。
单次加载正文上限约 1200 行：先看 `SKILL.md` 路由，再按需读取子模块。

## 7. 计划与沉淀

- 需要多步实施的改动，先写 `.agents/plans/`；需求或技术规格写 `.agents/specs/`。
- 临时构建产物、探针、dump 一律写到项目根 `tmp/`，不要写系统 `/tmp`；
  值得保留的测试请放进 `tests/`。
- `tmp/` 内的文件既不是规格也不是基线，**不要引用、不要模仿**。