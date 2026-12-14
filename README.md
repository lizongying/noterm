# noterm

一个用 [Nolang](https://github.com/lizongying/nolang) 写的终端工具箱。项目拆成四个独立包，
共享同一套本地 C PTY / VT / GUI 底座：

| 包 | 作用 | 产物 |
| --- | --- | --- |
| `noterm-core` | 共享库：C shim（`pty.c` / `vt.c` / `gui.c`）与纯 Nolang 逻辑模块 | 静态库 `lib/*.a` |
| `noterm-tui` | 宿主终端内多路器；每个标签一个独立 PTY 会话 | `noterm-tui/dist/noterm-tui` |
| `noterm-desk` | SDL3 桌面 GUI 终端；复用同一套 PTY / VT 与交互逻辑 | `noterm-desk/dist/noterm-desk` |
| `noterm-agent` | 无头可编程会话服务，stdio + 行分隔 noml 协议 | `noterm-agent/dist/noterm-agent` |

不再生成旧的 `noterm` 命令。

## 构建

依赖：`no`、`clang`、`make`；`make pty-test` / `make agent-test` 另需 `python3`。

若使用 plain 版 `no`，编译时还需要 `opt` / `llc`。Makefile 会依次探测 `PATH`、
`/opt/homebrew/opt/llvm/bin`、`/usr/local/opt/llvm/bin`；也可显式指定：

```bash
make build LLVM_BIN=/path/to/llvm/bin
```

（embedded 版 `no` 自带 LLVM，不需要这一步。）

```bash
make build       # C shims + 三个前端
make run         # 运行 noterm-tui（需要交互终端）
make run-gui     # 用 SDL3 前端构建并运行 noterm-desk
make install     # 安装 noterm-tui / noterm-desk / noterm-agent 到 /usr/local/bin
```

未安装 `no` 时：

```bash
curl -fsSL https://raw.githubusercontent.com/lizongying/nolang/main/install.sh | sh
```

## noterm-tui

宿主终端里的多标签终端：

- 多标签：`Ctrl+N` 新建，`Ctrl+W` 关闭，`Ctrl+←/→` 循环切换（或 `Esc+1..9` 按序号切换）。macOS 终端里 Option 默认不发 ESC、Cmd 又传不进终端进程，所以用 `Ctrl+方向键` 作为通用切换键
- 每个标签独立 PTY + 登录 shell，互不干扰；关闭时按 `SIGHUP → SIGTERM → SIGKILL` 清理进程组
- 真实 VT 屏幕模型：UTF-8 / 中日韩宽字符 / emoji、SGR（16 / 256 / 真彩色）、光标与滚动区域、
  备用屏幕（`vim`、`less`）
- 回滚缓冲（默认 2000 行）：滚轮、`Shift+PgUp/PgDn`、`Shift/Ctrl+↑/↓`
- 鼠标：点击标签栏切换、拖拽选择、松开复制到系统剪贴板（macOS `pbcopy`、Linux
  `wl-copy` / `xclip`，无工具时退回 OSC 52）
- bracketed paste：应用开启时原样转发，否则剥掉标记再粘贴
- 窗口标题（OSC 0/2）显示在状态栏；缩放同步到所有会话
- 退出时恢复 termios、鼠标上报、bracketed paste 与主屏幕

其余按键（包括 `Ctrl+C`、`Ctrl+D`、方向键、Tab 补全）原样转发给当前 shell。应用自己开启
鼠标上报（如 `vim`、`htop`）时，鼠标事件整段转发。

环境变量：`SHELL` 指定登录 shell（默认 `/bin/sh`）；`NOTERM_TERM` 覆盖向子进程报告的 `TERM`
（默认 `xterm-256color`）；`NOTERM_SCROLLBACK` 设置回滚行数（默认 2000）。

## noterm-desk

独立 SDL3 窗口终端，复用 `noterm-tui` 的标签、PTY、VT、选择复制与回滚逻辑。默认构建链接
`gui_stub.c`，保持 `make build` 离线自包含；需要真正窗口时：

```bash
brew install sdl3 sdl3_ttf     # Linux: 装 SDL3 / SDL3_ttf 开发包
make build-gui
./noterm-desk/dist/noterm-desk # 或 make run-gui
```

macOS 原生键位：`⌘N` 新建、`⌘W` 关闭、`⌘Q` 退出、`⌘1..9` 按序号切换、`⌘V` 粘贴；
`Ctrl+←/→` 循环切换。GUI 窗口能收到 Cmd，所以这里用系统习惯的 Cmd 组合。

SDL3 / SDL3_ttf 只在运行时 `dlopen`，二进制没有新增链接依赖。无显示器可用
`SDL_VIDEODRIVER=dummy NOTERM_GUI_DUMP=...` 渲染一帧后退出。

## noterm-agent

无头 PTY 会话服务，专门给 LLM / 自动化使用：stdin 读取以空行结束的多行 noml 请求，
stdout 每个请求回一行紧凑 noml 响应。无 TTY、不进 raw mode、不写 ANSI 到 stdout。

```bash
make build-agent
python3 tests/agent_protocol.py noterm-agent/dist/noterm-agent
```

完整协议见 [noterm-agent/PROTOCOL.md](noterm-agent/PROTOCOL.md)。

## 测试

```bash
make test       # 构建 + VT 单元测试 + 三个 --version 冒烟 + agent 协议 + vet + fmt
make pty-test   # 在真实 pty 上驱动 noterm-tui（无需显示器）
make agent-test # stdio noml 协议冒烟
```

交互手感（`vim` 进入/退出、`Ctrl+C`、鼠标选择复制、滚轮）仍需 `make run` 手测；GUI 用
`make run-gui` 手测。

## 平台

macOS 与 Linux。Linux 下 `posix_openpt()` 由 libc 提供，不需要额外链接 `libutil`。
不支持 Windows：PTY 是 POSIX 接口。GUI 版还需要 SDL3 运行库与图形会话。

## 文档

- 主页：[docs/index.html](docs/index.html)
- 开发者指南：[CONTRIBUTING.md](CONTRIBUTING.md)
- AI 编码代理约定：[AGENTS.md](AGENTS.md)
- 四包规格：[.agents/specs/four-packages.md](.agents/specs/four-packages.md)
