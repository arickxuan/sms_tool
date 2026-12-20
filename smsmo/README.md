# smsmo

`smsmo` is a drop-in fork of [obsy/sms_tool](https://github.com/obsy/sms_tool)
with a built-in `monitor` subcommand. The original `send / recv / delete /
status / ussd / at` commands are unchanged; `monitor` adds:

- in-process polling of the modem (no shell, awk, sed or `sms_tool` subprocess)
- multipart SMS reassembly by `(sender, reference)`
- HTTP delivery through **libcurl** (generic webhook and/or Feishu sheet)
- delete-from-modem only after successful delivery, automatic retry otherwise
- single-instance lock and `syslog` logging

Licensed under Apache-2.0, same as upstream.

## Build

Native (macOS / Linux, needs libcurl headers):

```sh
make
```

OpenWrt MIPS (from an SDK or buildroot staging dir):

```sh
make CROSS=mipsel-openwrt-linux-musl- STAGING_DIR=/path/to/staging_dir
make CROSS=mipsel-openwrt-linux-musl- STAGING_DIR=/path/to/staging_dir strip
```

The resulting binary is `smsmo`. In an OpenWrt package, add `+libcurl` to
`DEPENDS` and install `files/smsmo.init` as `/etc/init.d/smsmo`.

## Usage

```sh
# original sms_tool commands still work
smsmo -d /dev/ttyUSB2 status
smsmo -d /dev/ttyUSB2 -j recv
smsmo -d /dev/ttyUSB2 delete 3

# monitor
cp smsmo.conf.example /etc/smsmo.conf
chmod 600 /etc/smsmo.conf
smsmo monitor                       # uses /etc/smsmo.conf
smsmo -C /tmp/test.conf monitor     # alternate config
/etc/init.d/smsmo enable
/etc/init.d/smsmo start
```

## Configuration

See `smsmo.conf.example`. Key points:

| Key | Meaning |
|---|---|
| `DEVICE` / `BAUDRATE` / `STORAGE` | modem serial settings |
| `POLL_INTERVAL` | seconds between polls (default 5) |
| `WEBHOOK_URL` | Feishu bot / DingTalk / Telegram / any JSON webhook |
| `WEBHOOK_BODY_TEMPLATE` | `{{from}} {{time}} {{body}} {{indexes}}` placeholders |
| `BITABLE_ENABLE` | 1 to also append a row to a Feishu sheet |
| `APP_ID` / `APP_SECRET` / `APP_TOKEN` / `TABLE_ID` | Feishu credentials, only when `BITABLE_ENABLE=1` |
| `LOCK_DIR` | single-instance lock directory, default `/tmp/smsmo.lock` |

Credentials live only in `/etc/smsmo.conf` (mode 600), never in the binary.
If you have exposed a Feishu secret before, rotate it in the Feishu console.

## Delivery semantics

- `used > 0` triggers a poll; no "message count changed" state to go stale.
- A single-part message is delivered at once; a multipart message is buffered
  in memory until every segment of its group arrives (segments stay in the
  modem while incomplete, so a restart does not lose them).
- Feishu sheet append is attempted first when enabled; webhook is best-effort
  in that case. With only a webhook configured, the webhook must succeed.
- Only after a successful delivery are the corresponding modem indexes deleted.
- Modem timeouts are caught with `siglongjmp`, logged, and retried next poll —
  the process does not exit.

## Upstream quirks fixed while refactoring

Two latent bugs in `sms_main.c` only show up when commands are chained in one
process (which is what `monitor` does):

- `status` stopped reading at the `+CPMS:` line and left the trailing `OK` in
  the serial buffer; the next `recv` then exited on that stale `OK` and
  returned an empty `{"msg":[]}`. It now drains through `OK`.
- `recv` passed the CR/LF from `fgets` into the hex decoder, corrupting the
  last PDU byte. Line endings are stripped before decoding.

## Why C + libcurl

The router this was written for is a MIPS OpenWrt box with no on-device
compiler and limited flash. A single statically-linked-against-musl C binary
using the existing `pdu_lib` avoids the shell/awk/sed process storm and keeps
the cross-compile output small. libcurl is already a standard OpenWrt package.
