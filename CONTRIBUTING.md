# 为 noterm 做贡献

本文面向开发者：四包结构、内部工作方式、构建细节、测试、Agent 配置、CI 与提交约定。
安装和使用请看 [README.md](README.md)。

## 环境要求

- `no`（Nolang 工具链）
- `clang`（macOS 自带 Command Line Tools 即可）
- `make`
- `make pty-test` / `make agent-test` 需要 `python3`（只用标准库）
- 可选：SDL3 + SDL3_ttf 开发包（只有 `make build-gui` 需要，`brew install sdl3 sdl3_ttf`）

plain 版 `no` 编译时需要 `opt` / `llc`；Makefile 会按顺序探测 `PATH`、
`/opt/homebrew/opt/llvm/bin`、`/usr/local/opt/llvm/bin`，也可以用
`make build LLVM_BIN=/path/to/llvm/bin` 显式指定。embedded 发行版自带 LLVM。

## 目录结构

```text
noterm/
├── AGENTS.md             # AI agent 指南（结构 / 构建 / 约定 / 语言坑）
├── CONTRIBUTING.md       # 本文件：开发者指南
├── README.md             # 用户指南：四个包、构建、快捷键
├── docs/index.html       # 主页（单文件，GitHub Pages 入口）
├── Makefile              # C shims + 三个前端；test / pty-test / agent-test / sync-*
├── workspace.noml        # 登记 core / tui / desk / agent 四个包
├── .agents/              # 规则 / 技能 / 计划 / 规格（唯一权威）
├── .github/              # CI：setup-nolang action + test / release workflows
├── scripts/
│   └── sync-agents.sh    # 把 .agents/ 同步到各工具目录（幂等）
├── tests/
│   ├── vt_test.c         # VT 引擎单元测试（无 TTY）
│   ├── pty_smoke.py      # pty 冒烟：标签栏 / 回显 / 新建标签 / 退出
│   ├── pty_integration.py# pty 集成：宽字符 / SGR / 回滚 / 滚轮 / 缩放 / 标签
│   └── agent_protocol.py # agent stdio noml 协议
├── tmp/                  # 一次性暂存区（禁止采信）
├── lib/                  # libnoterm_{pty,vt,gui}.a 与 .gui-mode
├── noterm-core/
│   ├── lib.no            # 纯逻辑导出入口
│   ├── src/*.no          # 一模块一导出的叶子函数
│   └── src/{pty.c,vt.c,gui.c,gui_stub.c,...}
├── noterm-tui/
│   ├── main.no
│   ├── package.noml
│   └── dist/noterm-tui
├── noterm-desk/
│   ├── main.no
│   ├── package.noml
│   └── dist/noterm-desk
└── noterm-agent/
    ├── main.no
    ├── package.noml
    ├── PROTOCOL.md       # stdio noml 协议权威说明
    └── dist/noterm-agent
```

> `noterm-desk/` 下没有 `PROTOCOL.md`；协议文档属于 `noterm-agent/`。

## 工作方式

1. 各前端 `main.no` 用 `#{c}` 声明 C shim；FFI 不放在 `noterm-core`，避免跨包 codegen 的
   `unknown callee`。
2. `noterm-tui` 启动时把 stdin 切到 raw mode，进入备用屏幕，开启鼠标（`?1002` + `?1006`）
   与 bracketed paste（`?2004`）。`noterm-desk` 用 SDL 事件代替 stdin，但归一化后走同一套
   `handle-input`。
3. 每个标签调用 `noterm_pty_new()`：`openpty()` + `fork()`，子进程 `setsid()`、把 slave
   接到 0/1/2，然后 `exec` 登录 shell；同时创建一块 `nt_screen_new()` 屏幕。
4. PTY 输出不缓存原始字节，直接 `nt_screen_feed()` 进 VT 引擎；引擎维护网格、回滚与脏标记，
   `draw()` 只渲染可见区域。`noterm-agent` 不画屏幕，而是按请求返回纯文本快照。
5. 退出时关闭所有 PTY 与屏幕，恢复 termios、鼠标模式、bracketed paste 与主屏幕。C 层使用
   有界 `waitpid(WNOHANG)` 回收，禁止无超时阻塞等待。

### GUI 前端（`noterm-core/src/gui.c`）

- 提供 `nt_gui_*` 一组 C 函数，由 `noterm-desk/main.no` 声明：`display-size()` 取窗口行列、
  `draw()` 走 `nt_gui_draw()`、主循环用 `nt_gui_pump()` 代替 `tty-poll`。
- 渲染读 `nt_screen_cell_info()` 的单元格（已考虑回滚偏移与备用屏幕），GUI 不需要自己解析 VT。
- 输入"归一化"：SDL 事件翻译成终端字节流（UTF-8 文本、`ESC[A`、SGR 鼠标，坐标含标签栏行），
  再交给 `handle-input` / `handle-mouse`。
- SDL3 / SDL3_ttf 用 `dlopen` 加载，默认构建链接 `gui_stub.c`，`make build-gui` 才链接
  `gui.c`；`lib/.gui-mode` 记录当前静态库版本，`no build` 前会删旧二进制强制重链。

### 关于 nohub 包

最初尝试直接依赖 [nohub](https://lizongying.github.io/nohub/) 上的 `noedit` 包复用终端边界；
但该包的 AST 资产下载不稳定，且预编译平台库会引入外部路径。最终把 raw mode / poll / size /
read / write 收进本地 `src/pty.c`，把屏幕模型收进 `src/vt.c`，保证 `make build` 离线自包含。

## 测试与自检

```bash
make test          # 构建 + vt 单元测试 + 三个 --version + agent 协议 + vet + 格式检查
make vt-test       # 只跑 VT 引擎单元测试
make pty-test      # 在真实 pty 上跑 smoke + 集成断言（需要 python3）
make agent-test    # noterm-agent stdio noml 协议断言（需要 python3）
make build-gui     # 用真实 SDL3 前端构建 noterm-desk
make vet           # 只跑 no vet
make fmt           # 检查格式
make fmt-w         # 应用格式
```

GUI 的无显示器检查：`make build-gui` 后跑

```bash
SDL_VIDEODRIVER=dummy NOTERM_GUI_DUMP=/tmp/frame.bmp ./noterm-desk/dist/noterm-desk
```

交互手感仍要在真实窗口里看：`make run-gui`，验证标签栏点击、滚轮、拖拽复制、缩放。

TUI 交互手感（`vim` 进入 / 退出、`Ctrl+C`、鼠标选择、滚轮）需在真实终端里手测：

```bash
make run
# 依次验证 Ctrl+N / Ctrl+←→ / Ctrl+W / Ctrl+Q / Shift+PgUp / 拖拽复制
# GUI 版（make build-gui）另验证 ⌘N / ⌘1 / ⌘W / ⌘Q / ⌘V
```

改 `vt.c` 时补 `tests/vt_test.c`；改输入 / 标签 / 渲染时补 `tests/pty_integration.py`；
改协议时补 `tests/agent_protocol.py`。`tests/` 里的测试是项目资产，不要留在 `tmp/`。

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
  生成三个 `noterm-<front-end>-<platform>-v<version>` 产物与 checksums。
- CI 没有交互终端，`make pty-test` 用 Python 的 `pty` 驱动真实二进制；不要用「能编译」
  代替行为验证。

## 提交约定

- 分支 `main`；小步提交，提交信息用 `feat:` / `fix:` / `chore:` / `docs:` / `test:` 前缀，中文正文。
- 提交前跑 `make test`；涉及输入 / 渲染 / 缩放时再跑 `make pty-test`；涉及协议时跑 `make agent-test`。
- 不把构建产物（`lib/*.a`、`*/dist/`）、`tmp/`、密钥或本机路径写进提交。
- PR 描述写清楚：动机、行为变化、验证方式（跑了哪些命令、结果如何）。

## 语言与红线

写 `.no` 之前先读 `AGENTS.md` 与 `.agents/rules/`。本机 Nolang（v0.4.63）的几个实测坑：
整数 `+ - * / %` 默认返回 `?T`（`#{overflow=...}` 在本机不生效）、模块级 `[]byte` 不能索引
（用局部切片或交给 C）、索引写要用 place-match、`in` 是关键字。细节见 `AGENTS.md` §4.4。
