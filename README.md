# hio-zephyr-sdk

# Overview

This repository contains the necessary code and configuration to use the Hardwario Zephyr SDK within a Zephyr-based project.

# Dependencies

This repository depends on the [sdk-nrf](https://github.com/nrfconnect/sdk-nrf) repository for the necessary subsystems.

## Installation

Python dependencies of the SDK scripts (`west gen-codec`, `west serial-console`, `west flash-mcp`,
`cmake/app_codec.cmake`) are listed in `requirements.txt`:

```sh
pip install -r hio-zephyr-sdk/requirements.txt
```

## Flashing through the device console: `west flash-mcp`

When the device-console MCP server (`rttt`) holds the J-Link for RTT,
`west flash` would fight it for the probe. `west flash-mcp` asks the server to
flash instead and then reconnects RTT:

```sh
west flash-mcp                      # build dir as west flash, merged.hex
west flash-mcp -d build -f other.hex
west flash-mcp --url http://bench:8090/mcp
west flash-mcp --rtt-address elf    # attach RTT at _SEGGER_RTT of the new ELF
```

The server URL comes from `--url`, else from the `device-console` entry
(`--server` to pick another) of the nearest `.mcp.json` in the current
directory, its parents or the west workspace (`--mcp-json` to name the file).
`headers` of that entry and `${VAR}` references are honoured. A server on
another machine gets the firmware uploaded first (`--upload` / `--no-upload`
to force). The RTT address passed with `--rtt-address` is sticky on the
server; `--rtt-address auto` returns it to J-Link auto-search.

## CBOR codec

Applications sending data to HARDWARIO Cloud describe their message in
`codec/cbor-decoder.yaml` (optionally `codec/cbor-encoder.yaml`) and generate
`app_codec.h` at build time:

```cmake
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(application)
include(${ZEPHYR_HIO_ZEPHYR_SDK_MODULE_DIR}/cmake/app_codec.cmake)
```

Pass `CODEC_CLOUD_OPTIONS_STATIC(opts)` from `app_codec.h` to `hio_cloud_init()`;
see [`samples/lte_cloud`](samples/lte_cloud).

## Message spool

With `CONFIG_HIO_CLOUD_SPOOL=y`, data messages that `hio_cloud` cannot send
are stored in flash (`hio_spool`, one LittleFS file per message) and sent
later, or exported as signed hex lines that an integrator uploads to the
cloud. Without it, or with the `spool size` config item 0, `hio_cloud` works
as before. The full contract is in the "Spool" and "Export of the spool"
blocks of [`hio_cloud.h`](include/hio/hio_cloud.h).

### Configuration

| Kconfig | Default | |
|---|---|---|
| `CONFIG_HIO_CLOUD_SPOOL` | `n` | Enables the spool (selects `HIO_SPOOL`; needs `HIO_CONFIG`, `HIO_RTC` and `FILE_SYSTEM_LITTLEFS`, the application mounts the file system). |
| `CONFIG_HIO_SPOOL_LITTLEFS_DIR` | `"/lfs1/spool"` | Spool directory. |
| `CONFIG_HIO_SPOOL_DEFAULT_SIZE` | `10` | Default of `spool size`, 0 to 10000. The build fails when this many messages of one LittleFS block each (with the metadata of LittleFS) do not fit the partition of the `zephyr,fstab,littlefs` node: lower it, enlarge the partition or use smaller blocks (`CONFIG_SPI_NOR_FLASH_LAYOUT_PAGE_SIZE`). |
| `CONFIG_HIO_SPOOL_DEFAULT_ON_FULL_DROP_OLDEST` / `_DROP_NEW` | drop-oldest | Default of `spool on-full`. |
| `CONFIG_HIO_CLOUD_SPOOL_DEFAULT_MODE_WRITE_AHEAD` / `_ON_FAILURE` | write-ahead | Default of `cloud spool-mode`. |
| `CONFIG_HIO_CLOUD_SPOOL_SEND_TIMEOUT` | `300` | Default of `cloud spool-send-timeout` [s]. |
| `CONFIG_HIO_CLOUD_SPOOL_DRAIN_MAX` | `60` | Longest drain of the spool after a send [s]. |
| `CONFIG_HIO_CLOUD_SPOOL_EXPORT_HOLD_TIMEOUT` | `600` | Inactivity timeout of an export transaction [s], 10 to 86400; see "Export transaction". |

| Config item | Values | |
|---|---|---|
| `spool size` | -1 to 10000 | Maximum number of stored messages; 0 disables the spool, -1 stores as many as the storage holds. |
| `spool on-full` | `drop-oldest`, `drop-new` | What a save does with the spool or the storage full. |
| `cloud spool-mode` | `write-ahead`, `on-failure` | Store every message before its send and delete it once sent, or store it only after its send failed. Write-ahead costs a write and a delete per send, and with the spool full and `drop-oldest` it drops the oldest message also when the send succeeds. |
| `cloud spool-send-timeout` | 10 to 86400 | Timeout of `hio_cloud_send()` [s] while the spool is active. |

Sends: `hio_cloud_send_data*()` return `0` (sent), `HIO_CLOUD_SEND_SPOOLED`
(`1`, not sent but stored; still non-zero for a `ret != 0` test) or a negative
error (neither sent nor stored). While the spool is active, `K_FOREVER` is
refused with `-EINVAL` (a send without a signal would never return, so nothing
would be stored), and `hio_cloud_send()` uses `cloud spool-send-timeout`
instead. After a send whose message went out, the stored messages go out
too, oldest first, within the rest of its timeout and at most
`CONFIG_HIO_CLOUD_SPOOL_DRAIN_MAX`. The spool stores nothing while the RTC is
not set (before 2020-01-01).

Storage: every message is a LittleFS file, which takes at least one block
(100 messages of 300 B take about 110 blocks of 4 KiB); only a message no
longer than the LittleFS cache stays in the directory metadata. With `spool
size` -1, or one above what the file system holds, the spool can fill the
whole file system, so other files on it get `-ENOSPC`. Some costs grow with the number of stored
messages, as they read the spool directory: the first call that needs the
state of the spool (`hio_spool_preload()` in the init work of `hio_cloud`,
about 20 ms per message with 4 KiB blocks on SPI NOR flash) and the export,
which reads the directory up to each message it reads.

Stack: the spool calls run in the calling thread. `hio_spool_save()` needs
about 3.6 KiB and `hio_spool_load()` about 2.9 KiB (see
[`hio_spool.h`](include/hio/hio_spool.h)), so every thread that sends data
needs that on top of its own frames. `AT$SPOOL` runs in the ATCI thread and
`cloud spool` in the thread of the shell backend: with the spool enabled, the
build fails unless `CONFIG_HIO_ATCI_STACK_SIZE` (with `HIO_CLOUD_ATCI`) and
`CONFIG_SHELL_STACK_SIZE` (with the UART or RTT shell backend) are at least
4096.

### Export: `AT$SPOOL` and `cloud spool`

| Command | Response | |
|---|---|---|
| `AT$SPOOL?` | `$SPOOL: "<key>",<value>` lines, see below | State of the spool, and of the export transaction. |
| `AT$SPOOL="read"` | `$SPOOL: <id>,"<hex>"` | Line of the oldest message (but the one being sent); the message stays stored. |
| `AT$SPOOL="read",<id>` | `$SPOOL: <id>,"<hex>"` | Line of the oldest message newer than `<id>`. |
| `AT$SPOOL="export"[,<count>[,<id>]]` | `$SPOOL: <id>,"<hex>"` for each message | Page of lines of the oldest messages (newer than `<id>`), see below; the messages stay stored. |
| `AT$SPOOL="pop"` | `$SPOOL: <id>,"<hex>"` | Line of the oldest message, deleted once written out. |
| `AT$SPOOL="delete",<id>` | | Deletes the message. |
| `AT$SPOOL="clear"` | | Deletes all messages but the one being sent. |
| `AT$SPOOL="fake"[,<count>]` | | Stores `<count>` test messages (1 to 100, default 1); a drain sends them like any other. |
| `AT$SPOOL="begin"` | | Opens an export transaction, see "Export transaction". |
| `AT$SPOOL="commit"` | | Deletes the messages exported in the transaction; URCs `@SPOOL:`. |
| `AT$SPOOL="rollback"` | | Ends the transaction, nothing deleted. |
| `AT$SPOOL=?` | `$SPOOL: ("read","export","pop","delete","clear","fake","begin","commit","rollback")` | |

`AT$SPOOL?` answers key/value lines, always in this order, then `OK`:

```
AT$SPOOL?
$SPOOL: "state","ready"
$SPOOL: "count",1681
$SPOOL: "size",-1
$SPOOL: "export","open"
$SPOOL: "export-count",64
$SPOOL: "export-first",1797099337000
$SPOOL: "export-last",1797099341012
$SPOOL: "export-frozen",false
$SPOOL: "export-deleted",0
$SPOOL: "export-error",0
OK
```

| Key | Value |
|---|---|
| `state` | `"off"` when `spool size` is 0 (the spool is inactive), else `"held"` when the sends hold the spool (the export transaction is in any state but `idle`), else `"ready"`. |
| `count` | Number of stored messages; empty (`$SPOOL: "count",`) when it cannot be read (the command still ends with `OK`). |
| `size` | `spool size`. |
| `export` | State of the export transaction: `"idle"`, `"boot"`, `"open"`, `"deleting"` or `"error"`. |
| `export-count`, `export-first`, `export-last` | Number of lines and the first and last identifier of the window: the current one in `open` (0, 0, 0 before the first line), the one being deleted in `deleting` and `error`, the one of the last commit since the restart in `idle` (0, 0, 0 with none), 0, 0, 0 in `boot`. |
| `export-frozen` | `true` when a marker ended the window of the open transaction, else `false`. |
| `export-deleted` | Messages deleted by the running (`deleting`), failed (`error`) or last (`idle`) delete; 0 in `open` and `boot`. A commit again counts only its own deletes. |
| `export-error` | In `idle` and `error`, the error (negative `errno`) of the last commit, else 0. |

`<id>` is decimal. With the spool empty, or nothing newer than `<id>`, the
response is only `OK`. Only a line followed by `OK` is whole. An error is
`ERROR: "<errno>"` with the negative errno in decimal (e.g. `ERROR: "-16"`
for `-EBUSY`); the numbers here are those of the device (picolibc), a host
libc may differ (e.g. `EBADMSG`). An error that concerns a message, which
cannot be exported now, comes after `$SPOOL: <id>,""`, so that the message
can be skipped (`"read",<id>`); an error of the device does not:

- an error of its content (`-77` `-EBADMSG`, `-27` `-EFBIG`, `-34` `-ERANGE`
  for one stored before 2000-01-01): skip the message or delete it;
- a storage error (e.g. `-5` `-EIO`, `-14` `-EFAULT`), or `-16` `-EBUSY` for
  `pop` of the message being sent: skip it and try it again later;
- an error of the device, which every message would get, comes without the
  `$SPOOL:` line: the serial number (`-19`) or the claim token (`-13`) not
  available, the hash (`-22`), memory (`-12`).

A line cut short by an error is closed with `"` before the `ERROR`. The
commands wait at most 30 s for the spool lock (`ERROR: "-11"` after it).

`AT$SPOOL="export"` writes out a page: the lines of the oldest messages newer
than `<id>` (without it from the oldest one), oldest first, at most `<count>`
of them (1 or more, without it no limit) and at most 64. Go on with the
`<id>` of the last `$SPOOL:` line of the page; a page of only `OK` is the end
of the spool. The page lists the messages in one walk of the storage, then
writes them out one by one, and the sends get the spool lock in between. A
page that goes on from an `<id>` of the last walk takes its messages from
that walk, so a new walk comes once per min(`<count>`, 64) messages.

- The page ends 5 s after the end of its walk, or after its start when it
  does not walk (the line being written out is finished). Its first message
  waits up to 30 s for the spool lock (`ERROR: "-11"`), so a page is never
  empty for lack of time.
- A message that cannot be exported now gets `$SPOOL: <id>,""` as above and
  the page goes on; it counts toward `<count>`, and its `<id>` is a place to
  go on from. An error of the device ends the page with `ERROR` without it.
- Left out without a line: a message deleted since the walk (sent by the
  cloud, `"delete"`, `"clear"`), an empty one (deleted on the way) and the
  one sent but not yet deleted. The message the cloud is sending at that
  moment is exported (`"read"` skips it).
- On `ERROR` the last `$SPOOL:` line with hex right before it may be cut
  short: drop it and go on after the `<id>` before it. The other lines are
  whole.
- Send no other command before the `OK` or `ERROR` of a page. Wait for it
  `35 s + 20 ms × (D + min(<count>, 64))` plus one line (the longest one
  takes about 3 s at 115200 Bd), where D is the number of messages stored up
  to `<id>`, or a fixed 90 s; a `cloud spool export` running at the same
  time adds up to 30 s. This is the typical bound, not a strict one: in rare
  cases each message left out before the first line waits up to 30 s more
  for the spool lock, and a batch left out entirely repeats the walk (from
  the end of the last walk for a page that goes on with it: up to D + 127
  messages).
- The walk takes about 20 ms per stored message up to `<id>` (wimber,
  measured up to 100 messages) and holds the mutex of the spool library. A
  message the cloud stores meanwhile waits for it, so a write-ahead send may
  lack the time for its transfer and stay stored. A deep spool is therefore
  best exported with the deletes in between (below), so that each page
  starts near the oldest message; without them, the pages that go on with
  each other walk once per min(`<count>`, 64) messages, so such a spool is
  best read with a `<count>` of 64 or more, or without it.
- A message deleted ahead of the export (`"delete"`, a write-ahead send)
  costs a lookup; past the few out-of-order deletes the spool library
  remembers (see `hio_spool.h`) within the rest of a walk, each further one
  may cost a new scan of the storage, as long as the walk.
- A file added to the storage behind the spool among the messages of the
  last walk is not shown by the pages that go on with that walk.
- `<id>` is valid within one session only: after a restart of the device or
  of the application start without it (with an empty spool and the clock
  set back, identifiers can repeat).

| Shell command | Output | |
|---|---|---|
| `cloud spool count` | `count: <count>`, `size: <size>` | As `AT$SPOOL?`. |
| `cloud spool state` | `<key>: <value>` lines, then `command succeeded` | As `AT$SPOOL?`, without the quotes. |
| `cloud spool read [<id>]` | `<id> <hex>` | As `AT$SPOOL="read"[,<id>]`. |
| `cloud spool export [<count> [<id>]]` | `<id> <hex>` for each message | As `AT$SPOOL="export"[,<count>[,<id>]]`; a message that cannot be exported now gets a warning. |
| `cloud spool pop` | `<id> <hex>` | As `AT$SPOOL="pop"`. |
| `cloud spool delete <id>` | | As `AT$SPOOL="delete",<id>`. |
| `cloud spool clear` | | As `AT$SPOOL="clear"`. |
| `cloud spool fake [<count>]` | | As `AT$SPOOL="fake"[,<count>]`. |

On the dummy shell backend (`AT$SHELL`, the shell of the cloud) only
`cloud spool count` and `cloud spool state` run; the others fail with
`-ENOTSUP` (the dummy backend runs a command in the thread of its caller,
whose stack is not sized for the spool calls).

Line (version `0x01`), lowercase hex: version (1 B), serial number (u32 BE),
`stored_at` (u64 BE, UTC time of the save [s]), decoder hash (8 B), CBOR (1 to
16375 B), tag (8 B). The tag is SHA-256 over `"hio-spool"` (9 B), the claim
token (16 raw bytes) and the bytes of the line before the tag, folded to
8 bytes by XOR (`out[i] = d[i] ^ d[i + 8] ^ d[i + 16] ^ d[i + 24]`). Test
vector: token `98a8856ba6534bd5212176b22f3acbb3`, serial number 2159017985,
`stored_at` 1763461760, hash `0102030405060708`, CBOR `a10102` →
`0180b0000100000000691c4a800102030405060708a101025c2d4ffbec07c65d`. The
cloud takes a line with `POST /v2/spaces/{space_id}/messages`,
`{"type":"up.data.spool","raw":"<hex>"}` (HARDWARIO Cloud core,
`docs/plans/uplink-import-p3.md` §13).

Integrator procedure: a line is uploaded without a duplicate **only after
the delete of its message (`AT$SPOOL="delete",<id>`) returned `OK`**. Any
line uploaded without it may be a duplicate: the device can still send the
message itself. Read a page (`AT$SPOOL="export",<count>`), delete each of
its messages, upload the lines whose delete returned `OK`, then read the
next page from the last `<id>` (`"export",<count>,<id>`); `"read"` and
`"read",<id>` do the same one message at a time. The delete fails with
`-ENOENT` for a message the cloud has already: drop its line. It fails with
`-EBUSY` for the message the cloud is sending at that moment: keep its line
and repeat the delete later (`OK`: the send failed, upload the line;
`-ENOENT`: drop it). `pop` reads and deletes in one step: a line lost after
it is lost for good.

A message can still reach the cloud twice (accepted):

1. Write-ahead, the message of the send: a reset or power loss between its
   successful transfer and its delete leaves it stored; after the restart a
   drain sends it again, or it is exported.
2. A drain (both modes): a reset or power loss between the successful
   transfer of a stored message and its delete, the same.
3. A lost response (both modes, the message of the send and a drain): the
   cloud takes a message when its last fragment arrives, before it answers.
   When the answer does not come in time, the send fails and the message
   stays (write-ahead, drain) or gets (on-failure) stored; the next attempt,
   or its export, reaches the cloud again.

The cloud deduplicates repeated uploads of the same line, but not a line and
a message the device sent. A stored message goes out with the hash of the
decoder it was encoded with: one stored by firmware whose decoder never
reached the cloud (e.g. flashed over USB or SWD, and no session before the
next update) cannot be decoded there.

### Export transaction

A service application that reads out the whole spool (e.g. into a file on a
PC) uses a transaction instead of the deletes one by one: nothing goes to
the cloud from the spool while it is open, and the exported messages are
deleted only once the application confirms that it saved them.

1. `AT$SPOOL="begin"`: opens the transaction. From now on every send
   through the spool stores its message without a transfer (the send returns
   `HIO_CLOUD_SEND_SPOOLED`), and no drain runs. A message that cannot be
   stored is sent directly. A message being sent at the begin may still
   reach the cloud and be exported too (accepted).
2. `AT$SPOOL="export",<count>[,<id>]`: the pages as above, the first one
   from the oldest message, each next one from the `<id>` of the last line of
   the previous one. The transaction remembers the window from the first to
   the last exported line. A message that cannot be exported now
   (`$SPOOL: <id>,""`) ends the window: the commit does not delete it nor
   the messages after it. Messages stored during the transaction get newer
   identifiers and enter the window only when a page exports them.
3. Save the lines (e.g. write the file). Before the commit, read
   `AT$SPOOL?` and compare `export-count`, `export-first` and `export-last`
   with the unique identifiers of the whole lines in the file (up to the
   first marker): commit only on a match, else roll back. Only the pages of
   the owner change the window, so it cannot change between the check and the
   commit; a transaction that ended meanwhile (timeout, disconnect) makes the
   commit fail with `-2`. Then `AT$SPOOL="commit"`. Its
   `OK` comes once the window is stored in a record in the file system
   (`CONFIG_HIO_SPOOL_LITTLEFS_DIR` + `.mark`, by default `/lfs1/spool.mark`):
   **from the `OK` on, the messages of the window are deleted** even
   through a reset or power loss, so the application must keep the saved
   lines. On an error of the commit nothing is deleted yet: the transaction
   is open again (repeat the commit, or roll back), or, when the record
   could not be read back, in `error` (`AT$SPOOL?`, key `export`), where a
   commit again deletes the window.
4. The delete runs after the `OK` on the ATCI thread, oldest first, with
   URCs:
   - `@SPOOL: "deleting",<deleted>,<total>` at the start and then at most
     every 2 s; a gap of about 60 s without one means a stuck device;
   - `@SPOOL: "end",<deleted>` at the end; the spool sends again;
   - `@SPOOL: "end","error",<errno>` when the delete failed: the sends stay
     held (no duplicates), `AT$SPOOL="commit"` again finishes the delete and
     counts only its own deletes; a restart finishes it too, and
     `AT$SPOOL="clear"` (which deletes all messages) ends it.

   The ATCI runs no command before the `end`: send none (they wait in the
   receive buffer, which may overflow), and its log lines meanwhile are
   dropped. On wimber the delete takes about 30 ms per message (1681
   messages in 48 s).

`AT$SPOOL="rollback"` ends an open transaction without deleting anything;
after a commit it fails with `-1` (`-EPERM`). The transaction also ends as
with a rollback after `CONFIG_HIO_CLOUD_SPOOL_EXPORT_HOLD_TIMEOUT` (600 s)
without a `begin` or a page of the export (a `begin` again restarts the
timeout), when the ATCI backend reports a disconnect (the cable detect of
the UART backend), on `AT$SPOOL="clear"`, and at a restart: the state is in
RAM only, and only the record of a commit survives.

A restart during the delete: the cloud thread finishes it from the record
before its first send (`@BOOT`, then `@SPOOL: "deleting"` and `"end"` again,
counting the messages deleted after the restart); the state is `boot` until
then.

`AT$SPOOL?` (keys `export`, `export-deleted` and `export-error`) tells an
application that lost a URC where the transaction is and what the last
commit deleted or failed with. Errors: `begin` gives `-16` (`-EBUSY`) during a commit, a
restart or an open transaction of another ATCI instance; `commit` gives `-2`
(`-ENOENT`) with no open transaction (e.g. after the timeout): nothing was
deleted, export again. The transaction is AT only (no shell command).

## Supported versions

| Component | Version |
|-----------|---------|
| nRF Connect SDK (sdk-nrf) | `v3.4-branch` (primary, tested) |
| Zephyr SDK (toolchain) | 1.0.1 (see `zephyr/SDK_VERSION` in the NCS workspace) |
| Tested board | `nrf9151dk/nrf9151/ns` (samples), `native_sim` (tests) |

The `west.yml` of this repository intentionally does not pin sdk-nrf. The
application pins NCS in its own manifest and imports this module, for example:

```yaml
manifest:
  remotes:
    - name: ncs
      url-base: https://github.com/nrfconnect
    - name: hardwario
      url-base: https://github.com/hardwario
  projects:
    - name: sdk-nrf
      remote: ncs
      path: nrf
      revision: v3.4-branch   # prefer a fixed tag or SHA for releases
      import: true
    - name: hio-zephyr-sdk
      remote: hardwario
      revision: main
```

## Application requirements

- `hio_info` includes `<app_version.h>`, so the application must provide a
  [`VERSION`](https://docs.zephyrproject.org/latest/build/version/index.html)
  file next to its top-level `CMakeLists.txt`; otherwise the build fails with
  `app_version.h: No such file or directory`.
- SHA-256 for `hio_cloud` and the ATCI login defaults to PSA Crypto
  (`CONFIG_HIO_CLOUD_HASH_PSA`, `CONFIG_HIO_ATCI_LOGIN_HASH_PSA`). The mbedTLS
  legacy backend does not configure on NCS v3.4 and TinyCrypt is not shipped there.

## Migration notes

- **ATCI config module (`HIO_ATCI_CONFIG`)**: the `atci` hio_config module now
  holds both the `log` item and, with `HIO_ATCI_LOGIN`, `passphrase-hash`
  (settings keys unchanged, stored hashes are kept). It is enabled by default
  whenever `HIO_CONFIG` and the ATCI log backend are enabled, so `config show`
  / `AT$CONFIG` list the `atci` module also without login. Set
  `CONFIG_HIO_ATCI_CONFIG=n` to keep the previous behaviour (log output
  always on, no persistent switch).
- `CONFIG_HIO_ATCI_LOGIN_INIT_PRIORITY` is deprecated, use
  `CONFIG_HIO_ATCI_CONFIG_INIT_PRIORITY`. The old symbol still parses and its
  value is used as the default of the new one; a CMake warning is printed
  when it is changed.
- `g_hio_atci_login_config` (internal) was replaced by `g_hio_atci_config`.

## Samples

- [`samples/atci`](samples/atci) – AT command interface with login, shell and firmware update commands.
- [`samples/hio_log`](samples/hio_log) – logging via `hio_log`.
- [`samples/minimal_app`](samples/minimal_app) – clean application template with its own `west.yml` pinning NCS v3.4-branch.
- [`samples/lte_cloud`](samples/lte_cloud) – connect over LTE and send one message to HARDWARIO Cloud (PSA hash, flash-saving settings).

-----------------------------------------------------------------------------------------------------------

# License

This project is licensed under the [MIT License](https://opensource.org/licenses/MIT/) - see the [LICENSE](https://github.com/hardwario/hio_zephyr_cloud/blob/main/LICENSE) file for details.
