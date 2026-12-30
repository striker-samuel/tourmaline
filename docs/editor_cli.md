# Headless .tour editor

Use Python 3.10+ from the repository root. This edits the UTF-8 command log
directly, preserving existing bytes including comments and unknown verbs.
It needs no display, GPU or project import. Use a copy first. Prefer an existing
node UUID when available. A numeric index must refer to the intended node
in the source hierarchy. This tool
cannot verify that binding, resolve references or show evaluated transforms.
For a running GUI use [Editor TCP](editor_tcp.md), a separate protocol.

## Local session

Pass an existing regular file. Only an explicit save with --write changes
the file. The examples use Bash.

```bash
python tools/editor_cli.py local room.tour --write <<'JSON'
{"op":"status"}
{"op":"rename","node":45,"value":"West wall"}
{"op":"translate","node":45,"value":[1,2.5,-3]}
{"op":"undo"}
{"op":"redo"}
{"op":"save"}
JSON
```

Each edit takes either `node` (an integer) or `uuid` (the node’s existing
32 hexadecimal digits, case preserved). Copy the node UUID from the overlay,
not the GUID of a referenced asset. For example, a rename followed by a
translation can target the same node even if an import reorders the hierarchy.

```jsonl
{"op":"rename","uuid":"35712de9204b4cde8febaf73e90131c1","value":"CopperTent"}
{"op":"translate","uuid":"35712de9204b4cde8febaf73e90131c1","value":[-7691.25,543.5,-4084]}
```

A UUID edit omits the numeric fallback. Strict replay fails when the
target cannot be resolved. Syntax validation alone cannot detect this.

With a configured editor build, run
`cmake --build <build-dir> --target EditorValidate` and add
`--validator /absolute/path/to/EditorValidate` to local or serve.
This runs the engine's LoadTourFromString on the candidate before each save
and on request. Parser errors and warnings both fail the check. Diagnostics
go to the host's stderr. Without the helper only new request fields are checked.

## Server and client

Use a trusted private network. The server handles one client at a time,
so a busy or slow connection can block others. Keep the port firewalled to
intended clients. All holders of the shared secret can read the entire file
and, with --write, save edits. Keep the private key on the server.

Generate the token once on the server. Transfer it separately via a secret
manager and set the same environment variable on the client. Never put it
in command arguments. Restart with a fresh token to revoke access.

```bash
export TOURMALINE_EDITOR_CLI_TOKEN="$(python tools/editor_cli.py token)"
# Example private IP. Replace it in both the certificate and commands.
openssl req -x509 -newkey rsa:3072 -nodes -days 30 -subj /CN=editor \
  -addext 'subjectAltName=IP:192.168.1.20,IP:127.0.0.1' \
  -keyout editor.key -out editor.crt
python tools/editor_cli.py serve room.tour --cert editor.crt --key editor.key \
  --bind 192.168.1.20 --port 8443 --write
```

The default bind address is 127.0.0.1 and port 0 chooses a free port.
Read the bound address and port from the first stdout JSON line.
The client verifies the certificate and IP or hostname before sending the
token. Copy the public certificate through a trusted channel for --ca,
or omit --ca for a certificate trusted by the system.

```bash
python tools/editor_cli.py connect 192.168.1.20 8443 --ca editor.crt <<'JSON'
{"op":"status"}
{"op":"line","index":0}
{"op":"rotate","node":45,"value":[0,90,0]}
{"op":"save"}
JSON
```

## Session contract

Over TLS the client sends the 64 lowercase hex token plus LF, waits for
`{"ok":true,"protocol":1}`, then sends the same UTF-8 JSON Lines as local.
Each request gets one reply. The first failure ends the session with a
nonzero client exit. A framing or transport failure may close the socket
without a reply. Limit each line to 65536 bytes including LF. The server
uses a 5 second authentication and 60 second session I/O timeout.
The client defaults to --timeout 45 seconds. Reconnect and inspect the file
after a lost save reply before retrying.

| op | Arguments and effect |
| --- | --- |
| status | Returns saved line count, pending and redo counts, write and validator flags |
| line | Zero-based index across saved lines followed by pending statements |
| rename | Node or UUID and a printable name up to 256 characters. No leading dash, slash or semicolon |
| translate, rotate, scale | Node or UUID and three numbers in value, XYZ degrees for rotate |
| undo, redo | Move one pending edit, up to 4096 pending edits |
| validate | Run the configured native check |
| save | Check for external changes, atomically replace the file and clear history |

The server requires a terminating LF before it processes a request.
Disconnect or EOF drops pending changes. Earlier saves persist. New commands
follow the last complete line’s LF or CRLF convention. A read-only file
stays read-only even with `--write`.

Avoid concurrent writers. Another process can still change the file
between comparison and replacement. Use a trusted directory. Replacement preserves permission
bits but can change ownership, ACLs and hard links.
