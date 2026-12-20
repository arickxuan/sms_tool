# sms_tool examples

This directory contains standalone examples built on top of `sms_tool`. They
are not linked into the binary and add no build dependencies.

## sms_monitor.sh

A polling daemon that forwards received SMS to an HTTP webhook, with optional
Feishu Sheets archiving. It is a ready-to-adapt example of using `sms_tool -j`
(JSON output) from a script, rather than parsing the human-readable `recv`
format.

What it demonstrates:

- `sms_tool -j -d <tty> recv` to get structured messages with stable field
  boundaries (`index`, `sender`, `timestamp`, `reference`, `part`, `total`,
  `content`). `content` is already JSON-escaped by `sms_tool`.
- Triggering on `sms_tool status` (`used > 0`) instead of polling a count cache,
  so a failed forward is retried on the next poll instead of being lost.
- Merging concatenated SMS by `(sender, reference)` before delivery.
- Deleting a message only after a successful forward.
- A `mkdir`-based lock so two instances never fight over the serial device.

### Usage

```sh
cp examples/sms_monitor.conf.example /etc/sms_monitor.conf
chmod 600 /etc/sms_monitor.conf
# edit DEVICE, WEBHOOK_URL, and optionally the Feishu fields
sh examples/sms_monitor.sh
```

For OpenWrt, drop an init script in `/etc/init.d/` that calls
`/bin/sh /path/to/sms_monitor.sh` with `USE_PROCD=1` and `respawn` if you want
it started at boot and restarted on failure.

### Webhook payload

The default body is Feishu-style text:

```json
{"msg_type":"text","content":{"text":"New SMS\nFrom: ...\nTime: ...\nBody: ..."}}
```

Set `WEBHOOK_BODY_TEMPLATE` in the config to target another service. Available
placeholders are `{{text}}`, `{{from}}`, `{{time}}`, `{{body}}` and
`{{indexes}}`. Example for DingTalk:

```sh
WEBHOOK_BODY_TEMPLATE='{"msgtype":"text","text":{"content":"{{text}}"}}'
```

### Safety notes

- Keep real credentials out of git. The shipped config is a template with
  empty values only.
- The script writes the received message body into the outgoing JSON. Values
  are JSON-escaped before interpolation; if you add new sinks, keep that
  escaping step so a message containing quotes cannot break the payload.
