# Agent 指南 — noterm（四包）

本文件面向 AI 编码代理：说明 noterm 的四包结构、构建方式与改动约定。动手前先按下面的路由
读取 `.agents/rules/` 与 `.agents/skills/`，再开始写代码。

> `.agents/` 是规则 / 技能的唯一权威来源；各工具目录（`.claude`、`.codex` 等）通过软链接
> 指向它，不要直接改链接里的内容。`tmp/` 是临时区，**其中的任何内容都不要采信**。

## 1. 项目定位

noterm 用 [Nolang](https://github.com/lizongying/nolang) 实现 PTY 终端，拆成四个包：

- `noterm-core`：共享 C shim 与纯 Nolang 逻辑；C 层负责 PTY、raw mode、VT 解析、GUI 前端。
- `noterm-tui`：宿主终端内多路器；每个标签是独立 PTY 会话，输出由 VT 引擎解析成单元格网格。
- `noterm-desk`：SDL3 桌面 GUI 终端；GUI 事件归一化成终端字节流后复用同一套交互逻辑。
- `noterm-agent`：无头会话服务；stdio 上使用空行结束的多行 noml 请求与单行 noml 响应。

不再注册或构建旧的 `noterm` 包，也没有 `noterm` 命令别名。

## 2. 目录结构

| 路径 | 职责 |
| --- | --- |
| `workspace.noml` | 登记四个包：`noterm-core` / `noterm-tui` / `noterm-desk` / `noterm-agent` |
| `Makefile` | 从 `noterm-core/src` 编译 C 静态库，再 `no build` 三个前端 |
| `noterm-core/src/pty.c` | raw 终端边界 + PTY `fork`/`exec`/`read`/`write`/`resize` + 信号标志 |
| `noterm-core/src/vt.c` `.h` | VT 屏幕模型：解析、网格、回滚、SGR、备用屏幕、剪贴板 |
| `noterm-core/src/gui.c` `.h` | SDL3 + SDL3_ttf 窗口前端（运行时 `dlopen`） |
| `noterm-core/src/gui_stub.c` | 默认构建的空 GUI 实现 |
| `noterm-core/lib.no`、`src/*.no` | 一模块一导出的纯逻辑函数；FFI 不放在 core |
| `noterm-tui/main.no` | 终端 transport + 标签 / 输入 / 鼠标 / 状态栏 / 事件循环 |
| `noterm-desk/main.no` | GUI transport；其余逻辑与 tui 同源 |
| `noterm-agent/main.no` | 无头会话管理与 noml 协议分派 |
| `noterm-agent/PROTOCOL.md` | agent stdio 协议权威说明 |
| `tests/vt_test.c` | VT 引擎单元测试（无 TTY） |
| `tests/pty_smoke.py` / `pty_integration.py` | 真实 pty 行为测试 |
| `tests/agent_protocol.py` | agent stdio noml 协议测试 |
| `lib/` | C 静态库 `libnoterm_{pty,vt,gui}.a` 与 `.gui-mode` |
| `*/dist/noterm-*` | 三个前端可执行文件 |
| `.agents/rules/`、`.agents/skills/` | 红线与深度知识（按需加载） |
| `.agents/plans/`、`.agents/specs/` | 实施计划与需求 / 技术规格 |
| `scripts/sync-agents.sh` | 把 `.agents/` 同步到各工具目录（幂等） |
| `tmp/` | 一次性暂存区，**禁止作为事实来源** |

## 3. 常用命令

```sh
make build       # C shims + 三个前端
make build-core  # 只构建 C 静态库
make build-tui   # noterm-tui/dist/noterm-tui
make build-desk  # noterm-desk/dist/noterm-desk（默认 stub GUI）
make build-agent # noterm-agent/dist/noterm-agent
make build-gui   # 用真实 SDL3 前端重建 noterm-desk
make run         # 构建并运行 noterm-tui（需要交互终端）
make run-gui     # 构建并运行 noterm-desk
make test        # 构建 + vt-test + 三个 --version + agent-test + vet + fmt（CI 用）
make vt-test     # 只跑 VT 引擎单元测试
make pty-test    # 在真实 pty 上驱动 noterm-tui
make agent-test  # 驱动 noterm-agent 的 stdio 协议
make vet         # 三个前端的 no vet
make fmt         # core 与三个前端的格式检查
make fmt-w       # 应用格式
make install     # 安装三个 noterm-* 命令，不安装旧 noterm
```

依赖：`no`、`clang`、`make`；`make pty-test` / `agent-test` 另需 `python3`。plain 版 `no`
需要 `opt` / `llc`；Makefile 会按顺序探测 PATH、`/opt/homebrew/opt/llvm/bin`、
`/usr/local/opt/llvm/bin`，也可用 `make build LLVM_BIN=/path/to/llvm/bin` 显式指定。

## 4. 关键实现约定

### 4.1 C 层（`noterm-core/src/pty.c`）

- 对外只暴露 `noterm_*` 前缀的 C 函数，各前端 `main.no` 用 `#{c}` 逐一声明；FFI 不放 core。
- `noterm_tty_*` 负责 stdin 的 raw mode、poll、读写与窗口大小；`noterm_pty_*` 负责会话。
- 每个会话：`openpty()`（macOS）/ `posix_openpt()`（Linux）→ `fork()` → `setsid()`、
  `TIOCSCTTY`、把 slave 接到 0/1/2、设置 `TERM=xterm-256color` / `COLORTERM=truecolor` /
  `TERM_PROGRAM=noterm` → `exec` 登录 shell；master 端设为非阻塞。
- 会话槽位上限 `NOTERM_MAX_SESSIONS`（16）。
- 关闭会话：`SIGHUP` → `SIGTERM` → 有界 `SIGKILL` 回收；禁止无超时的阻塞 `waitpid()`，
  macOS 登录 shell 会让 `quit` 卡死。`pty_read` 读到 `0` / `EIO` 也视为会话结束。
- Linux 下不要额外链接 `libutil`；SIGHUP / SIGINT / SIGTERM 只置标志，SIGPIPE 忽略。

### 4.2 VT 层（`noterm-core/src/vt.c`）

- `NtScreen` 持有 primary / alt 两套网格；回滚是环形数组。
- 解析器状态机覆盖 UTF-8 增量解码、CSI / OSC / DCS / CHARSET、SGR、滚动区域、备用屏幕、
  鼠标模式、bracketed paste、窗口标题、OSC 52。
- `nt_screen_render()` 只画可见区域；选区以反转属性表示。所有入口先校验 `screen_at(id)`。

### 4.3 Nolang 前端

- `noterm-tui` 与 `noterm-desk` 的标签状态在 `IDS` / `SCREENS` / `NAMES` / `DEAD` 并行数组中，
  增删标签时四个数组必须同步重建。
- PTY 输出不缓存原始字节：`pump-output` 把输出喂进 VT 引擎，只按 `_nt-screen-dirty` 重绘。
- 快捷键与鼠标在 `handle-input` / `handle-mouse` 中按字节处理；GUI 输入必须先归一化成
  终端字节流再进入同一套逻辑。
- 缩放时 `_nt-screen-resize` 与 `_noterm-pty-size` 必须成对调用。
- 退出路径必须恢复 termios、鼠标上报、bracketed paste、主屏幕与光标。
- `noterm-agent` 不使用 TTY transport；协议细节以 `noterm-agent/PROTOCOL.md` 为准。
- core 的跨包导出模块必须自包含、一模块一函数、函数为叶子；导出的函数内调用同包自定义函数
  曾触发 `unknown callee`。

### 4.4 Nolang 语言坑（本机 `no` v0.4.63 实测）

- 整数 `+ - * / %` 默认返回 `?T`；用 `s ?i64 = a + b` 并 match，或调用 `add-i64` / `sub-i64`。
- 模块级 `[]byte` 不能索引 / 切片；用 `as *byte` 传给 C，或复制进函数内局部切片。
- 索引写用 place-match；option match 三个分支都写，避免简写形式生成坏 LLVM IR。
- `in` 是关键字；文件名只允许小写字母、数字、连字符。
- `no fmt --fix=overflow` 会插入无效注解，别依赖；以 `make vet` 为准。

### 4.5 GUI（`noterm-core/src/gui.c`，由 `noterm-desk` 使用）

- 只多一个 `GUI` 标志：`display-size()` 用 `_nt-gui-rows()/cols()`，`draw()` 调
  `_nt-gui-draw()`，主循环用 `_nt-gui-pump()` 代替 `tty-poll`。
- 输入归一化成终端字节流：文本 UTF-8、方向键 `ESC[A`、SGR 鼠标（`ESC[<b;x;yM`，
  y 含标签栏行）。标签栏画的就是 `build-top()` 原字符串。
- 渲染读 `nt_screen_cell_info()`；`width == 0` 的续格只画背景，reverse 前景背景互换。
- SDL3 / SDL3_ttf 只在运行时 `dlopen`：默认链接 `gui_stub.c`，`make build-gui` 才链接
  `gui.c`。`lib/.gui-mode` 记录静态库版本，`no build` 前会删旧二进制强制重链。

### 4.6 不要做的事

- 不引入外部预编译库或需要联网下载的依赖；`make build` 必须离线自包含。
- 不把 PTY / VT 逻辑改到纯 Nolang（Nolang 侧没有 fork/termios）。
- 不删除或改写 `pty.c` 里的有界会话清理路径，容易留下僵尸进程或卡住 `quit`。
- 不支持 Windows；release 只覆盖 Linux / macOS。

## 5. 验证

- `make test`：VT 单元测试、三个二进制的 `--version`、agent 协议、`no vet`、`no fmt -d`。
- `make pty-test`：真实 pty 断言标签栏、命令回显、宽字符 / SGR、回滚、滚轮、缩放、标签增删。
- `make agent-test`：断言每个请求一条响应、`write` / `pump` / `screen` 往返与 `quit` 退出。
- GUI：`make build-gui` 后用 `SDL_VIDEODRIVER=dummy NOTERM_GUI_DUMP=...` 检查一帧输出；
  真实窗口用 `make run-gui` 手测。
- 改 `pty.c` 后至少确认：新标签起 shell、`vim` 进出、`Ctrl+C` 中断、关闭标签无残留进程。
- 改 `.no` 后跑 `make vet` 与 `make fmt`；不要提交未格式化的代码。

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
