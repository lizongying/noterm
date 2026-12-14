# noterm

一个用 [Nolang](https://github.com/lizongying/nolang) 写的多标签终端。

每个标签是一个独立的 PTY 会话（登录 shell）。输出由一个本地 C 写的 VT 引擎解析成真实的
屏幕网格，因此 `vim`、`less`、`ssh`、`top` 这类全屏程序可以正常工作，而不是只回放原始字节。

## 特性

- 多标签：`Ctrl+N` 新建，`Ctrl+W` 关闭，`Alt+1..9` 切换
- 每个标签独立 PTY + 登录 shell，互不干扰；关闭标签时按 `SIGHUP → SIGTERM → SIGKILL`
  清理进程组，不留僵尸
- 真实 VT 屏幕模型：UTF-8 / 中日韩宽字符 / emoji、SGR（16 色 / 256 色 / 真彩色）、
  光标移动、插入 / 删除、滚动区域、备用屏幕（`vim`、`less`）
- 回滚缓冲（默认 2000 行）：滚轮、`Shift+PgUp/PgDn`、`Shift/Ctrl+↑/↓` 浏览历史
- 鼠标：点击标签栏切换、拖拽选择文本、松开自动复制到系统剪贴板（macOS `pbcopy`、
  Linux `wl-copy` / `xclip`，无工具时退回 OSC 52）
- bracketed paste：应用开启时原样转发，否则剥掉标记再粘贴
- 窗口标题（OSC 0/2）显示在状态栏；缩放同步到所有会话（`TIOCSWINSZ` + `SIGWINCH`）
- 会话退出后保留最后画面，并追加 `[session ended]`
- 备用屏幕与 termios 在所有退出路径上恢复；信号退出也走同一清理路径
- 纯本地构建：Nolang + 两个单文件 C shim（`pty.c`、`vt.c`），不依赖外部预编译库

## 构建

依赖：

- `no`（Nolang 工具链）
- `clang`（macOS 自带 Command Line Tools 即可）
- `make`

若使用的是 plain 版 `no`，编译时还需要 `opt` / `llc`。Makefile 会按顺序探测
`PATH`、`/opt/homebrew/opt/llvm/bin`、`/usr/local/opt/llvm/bin`；也可以显式指定：

```bash
make build LLVM_BIN=/path/to/llvm/bin
```

（`no` 的 embedded 发行版自带 LLVM，不需要这一步。）

```bash
make build
```

产物：`noterm/dist/noterm`

运行：

```bash
./noterm/dist/noterm
# 或
make run
```

安装到 `/usr/local/bin`（可选）：

```bash
make install
```

未安装 `no` 时：

```bash
curl -fsSL https://raw.githubusercontent.com/lizongying/nolang/main/install.sh | sh
```

## 快捷键与鼠标

| 操作 | 作用 |
| --- | --- |
| `Ctrl+N` | 新建标签 |
| `Ctrl+W` | 关闭当前标签（最后一个关闭时退出） |
| `Alt+1` … `Alt+9` | 切换到第 N 个标签 |
| `Ctrl+Q` | 退出 noterm |
| `Shift+PgUp` / `Shift+PgDn` | 回滚一页 |
| `Shift/Ctrl+↑` / `Shift/Ctrl+↓` | 回滚一行 |
| 滚轮 | 回滚（应用未接管鼠标时） |
| 点击标签栏 | 切换标签 |
| 左键拖拽 + 松开 | 选择并复制到剪贴板 |

其余按键（包括 `Ctrl+C`、`Ctrl+D`、方向键、Tab 补全等）原样转发给当前 shell。
应用自己开启鼠标上报（如 `vim`、`htop`）时，鼠标事件整段转发给应用。

环境变量：`SHELL` 指定登录 shell（默认 `/bin/sh`）；`NOTERM_TERM` 覆盖向子进程报告的
`TERM`（默认 `xterm-256color`）；`NOTERM_SCROLLBACK` 设置回滚行数（默认 2000）。

## 结构

```text
noterm/
├── AGENTS.md             # AI agent 指南（结构 / 构建 / 约定 / 语言坑）
├── Makefile              # 编译 C shim + no build；test / vt-test / pty-test / sync-*
├── README.md
├── workspace.noml        # 工作区登记：noterm: './noterm'
├── .agents/              # 规则 / 技能 / 计划 / 规格（唯一权威）
│   ├── rules/
│   ├── plans/
│   ├── specs/
│   └── skills/
├── .github/              # CI：setup-nolang action + test / release workflows
├── scripts/
│   └── sync-agents.sh    # 把 .agents/ 同步到各工具目录（幂等）
├── tests/
│   ├── vt_test.c         # VT 引擎单元测试（无 TTY）
│   ├── pty_smoke.py      # pty 冒烟：标签栏 / 回显 / 新建标签 / 退出
│   └── pty_integration.py# pty 集成：宽字符 / SGR / 回滚 / 滚轮 / 缩放 / 标签
├── tmp/                  # 一次性暂存区（禁止采信，见 tmp/README.md）
├── lib/                  # 构建产物 pty.o / vt.o / libnoterm_{pty,vt}.a
└── noterm/
    ├── main.no           # 事件循环、标签、输入 / 鼠标、状态栏
    ├── package.noml      # 包清单（link-libs: noterm_pty, noterm_vt）
    ├── src/pty.c         # 原始终端模式 + PTY fork/exec/read/write/resize + 信号
    ├── src/vt.c          # VT 解析器与屏幕网格（回滚 / SGR / 备用屏幕 / 剪贴板）
    ├── src/vt.h
    └── dist/noterm       # 可执行文件
```

### 工作方式

1. `main.no` 用 `#{c}` 声明 C shim 的函数，启动时把 stdin 切到 raw mode，进入备用屏幕，
   开启鼠标（`?1002` + `?1006`）与 bracketed paste（`?2004`）。
2. 每个标签调用 `noterm_pty_new()`：`openpty()` + `fork()`，子进程 `setsid()`、把 slave
   端接到 0/1/2，然后 `exec` 登录 shell；同时为它创建一块 `nt_screen_new()` 屏幕。
3. 主循环轮询 stdin；PTY 输出不缓存原始字节，而是直接 `nt_screen_feed()` 进 VT 引擎。
   引擎维护网格、回滚与脏标记，`draw()` 只在需要时把可见区域渲染成 ANSI 序列写出。
4. 输入按字节分流：单字节快捷键、`ESC` 开头的 Alt / 功能键序列、SGR 鼠标上报分别处理，
   其余（含粘贴内容）原样写入当前标签的 PTY。
5. 退出时关闭所有 PTY 与屏幕，恢复 termios、鼠标模式、bracketed paste 与主屏幕。

### 关于 nohub 包

最初尝试直接依赖 [nohub](https://lizongying.github.io/nohub/) 上的 `noedit` 包来复用它的
终端边界；但该包的 AST 资产下载在当前网络下不稳定，而且它的预编译平台库会让工程依赖外部
路径。最终把 raw mode / poll / size / read / write 收进本地 `src/pty.c`，把屏幕模型收进
`src/vt.c`，保证 `make build` 离线、自包含。终端交互层的做法参考了 `noedit` 的
`terminal_posix.c`。

## 开发与自检

```bash
make test          # 构建 + vt 单元测试 + --version 冒烟 + no vet + 格式检查（无 TTY 也可）
make vt-test       # 只跑 VT 引擎单元测试
make pty-test      # 在真实 pty 上跑 smoke + 集成断言（需要 python3）
make vet           # 只跑 no vet
make fmt           # 检查格式
make fmt-w         # 应用格式
```

交互手感（`vim` 进入 / 退出、`Ctrl+C`、鼠标选择、滚轮）仍需在真实终端里手测：

```bash
make run
# 依次验证 Ctrl+N / Alt+1 / Ctrl+W / Ctrl+Q / Shift+PgUp / 拖拽复制
```

## Agent 配置

`.agents/` 是规则与技能的唯一权威来源，工具目录通过软链接指向它：

```bash
make sync-agents                    # 从 nolang 仓库拉取最新 skills / rules
make sync-agents NO_LANG_BRANCH=dev # 指定分支 / tag
make sync-links                     # 刷新各工具目录软链接
sh scripts/sync-agents.sh --check   # 只检查链接，不修改
```

`sync-agents` 只覆盖远端存在的文件，本地独有的 skills / rules 会保留，`plans/` 与
`specs/` 不受影响。详见 `AGENTS.md`。

## CI / Release

- push / PR：`.github/workflows/test.yml` 用 `setup-nolang` 安装 `no`，执行 `make test`
  与 `make pty-test`，并上传可执行文件与 `noterm-ast.zip`。
- 推送 `v*` tag：`.github/workflows/release.yml` 在 Linux / macOS 原生 runner 上构建，
  生成 `noterm-<platform>-v<version>` 与 checksums，发布到 GitHub Release。

## 平台

macOS 与 Linux。Linux 下 `posix_openpt()` 由 libc 提供，不需要额外链接 `libutil`。
不支持 Windows：PTY 是 POSIX 接口。