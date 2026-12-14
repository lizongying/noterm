# noterm-agent protocol

`noterm-agent` is a headless PTY session service for LLMs and automation. It uses
stdin/stdout only: there is no TTY, no raw mode, and no ANSI output on stdout.

## Framing

A request is one noml object. noml requires members to be on separate lines, so
a frame spans multiple stdin lines and ends with a **blank line**:

```text
{
  op: 'new'
  shell: '/bin/sh'
}

```

Strings are single-quoted. Inside a string, escape `'` as `\'`, `\` as `\\`,
newline as `\n`, and carriage return as `\r`.

Each request produces exactly one response on stdout, as one compact line:

```text
{op: 'new', ok: true, id: 1, index: 1, name: 'sh'}
```

`ok` is a noml boolean. On failure, the response includes `err`. Unknown ops and
parse failures do not terminate the service.

At startup the service creates one session from `$SHELL` (falling back to
`/bin/sh`). `init` may be sent first to change grid parameters before more
sessions are created.

## Operations

| op | Request fields | Response fields | Description |
| --- | --- | --- | --- |
| `init` | `rows?`, `cols?`, `scrollback?` | `rows`, `cols` | Set grid size and scrollback limit. Defaults: 24x80, 2000 rows. |
| `new` | `shell?` | `id`, `index`, `name` | Create a session; `shell` defaults to `$SHELL` then `/bin/sh`. |
| `close` | `index?` | `index` | Close a session; defaults to the active index. |
| `switch` | `index` | `index` | Make a session active and reset its scroll offset. |
| `write` | `data` | `n` | Write bytes to the active PTY. Use `\n` for Enter. |
| `pump` | — | — | Read pending PTY output into all VT screens. |
| `screen` | `index?` | `text`, `rows`, `cols` | Return the visible grid of a session as plain text. |
| `scroll` | `delta` | `offset` | Scroll the active screen; positive is up. |
| `list` | — | `tabs` | List session names as a comma-suffixed string, e.g. `'zsh,sh,'`. |
| `status` | — | `active`, `count`, `rows`, `cols`, `dirty` | Report the active index, session count, grid size, and dirty flag. |
| `quit` | — | — | Close every session and exit. |

Every response echoes `op` and includes `ok`. Error responses look like:

```text
{op: 'close', ok: false, err: 'no such tab'}
{op: '', ok: false, err: 'invalid noml'}
```

## Example batch

```text
{
  op: 'new'
  shell: '/bin/sh'
}

{
  op: 'write'
  data: 'echo hello\n'
}

{
  op: 'pump'
}

{
  op: 'screen'
}

{
  op: 'quit'
}

```

Typical output:

```text
{op: 'new', ok: true, id: 1, index: 1, name: 'sh'}
{op: 'write', ok: true, n: 12}
{op: 'pump', ok: true}
{op: 'screen', ok: true, text: 'echo hello...', rows: 24, cols: 80}
{op: 'quit', ok: true}
```

## Testing

```sh
make agent-test
# or
python3 tests/agent_protocol.py noterm-agent/dist/noterm-agent
```
