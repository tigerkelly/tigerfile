# tigerfile

A lightweight, real-time file system monitor for Linux. `tigerfile` watches files and directories for access, modification, and deletion events using the kernel's native **inotify** API — zero runtime dependencies, minimal overhead.

```
  ████████╗██╗ ██████╗ ███████╗██████╗ ███████╗██╗██╗     ███████╗
     ██╔══╝██║██╔════╝ ██╔════╝██╔══██╗██╔════╝██║██║     ██╔════╝
     ██║   ██║██║  ███╗█████╗  ██████╔╝█████╗  ██║██║     █████╗
     ██║   ██║██║   ██║██╔══╝  ██╔══██╗██╔══╝  ██║██║     ██╔══╝
     ██║   ██║╚██████╔╝███████╗██║  ██║██║     ██║███████╗███████╗
     ╚═╝   ╚═╝ ╚═════╝ ╚══════╝╚═╝  ╚═╝╚═╝     ╚═╝╚══════╝╚══════╝
       File System Access Monitor  v2.3.0
```

---

## Features

- **Silent by default** — all stdout suppressed unless `-V` / `verbose = true`; ideal for daemons
- **UDP alert dispatch** — fires `tigeralert.sh` on every event; alert data passed via environment variables
- **Access detection** — reads, writes, deletes, moves, and attribute changes
- **Recursive directory watching** — automatically descends into subdirectories
- **Live tree expansion** — newly created subdirectories are watched immediately
- **Exclusion rules** — `nowatch` suppresses specific files, directories, or path component names
- **Configuration file** — all settings in `tigerfile.conf`
- **Daily log rotation** — `tigerfile_YYYYMMDD.log` opened each day automatically
- **Automatic log pruning** — files older than `max_log_days` removed on each rotation
- **Colour-coded console output** — events colour-coded by type (visible in verbose mode)
- **Graceful shutdown** — `Ctrl+C` flushes the log and prints a total event count

---

## Requirements

| Requirement | Details |
|---|---|
| OS | Linux (kernel 2.6.13 or later) |
| Compiler | GCC or Clang with GNU C11 support |
| Shell | Bash 4+ (for `tigeralert.sh` `/dev/udp` support) |
| Privileges | Standard user permissions (no root required) |

---

## Project Structure

```
tigerfile/
├── tigerfile.c      # C source — file system monitor
├── tigeralert.sh    # Bash alert script — sends UDP datagrams
├── tigerfile.conf   # Configuration file
├── Makefile         # Build system
└── README.md        # This file
```

---

## Build

```bash
make               # optimised release binary
make debug         # debug build with symbols (-g -O0)
make install       # install to /usr/local/bin  (sudo required)
make uninstall     # remove from /usr/local/bin
make clean         # remove build artefacts
make help          # list all targets
```

---

## Quick Start

```bash
# 1. Build
make

# 2. Generate a starter config
./tigerfile --init

# 3. Edit tigerfile.conf — add watch paths, enable alerts if wanted
nano tigerfile.conf

# 4. Run silently (events written to log file only)
./tigerfile

# 5. Run verbosely (events printed to stdout AND logged)
./tigerfile -V
```

---

## Configuration File

By default `tigerfile` looks for `tigerfile.conf` in the current directory.  
Use `-c <path>` to specify a different file. Run `./tigerfile --init` to generate a fully commented starter config.

### Format

```ini
# Lines starting with '#' are comments. Keys and values are separated by '='.

log_dir      = ./logs
max_log_days = 7
verbose      = false

# UDP alerting (comment out alert_script to disable)
alert_script = ./tigeralert.sh
alert_host   = 192.168.1.100
alert_port   = 5140

# Paths to monitor
watch = /etc
watch = /var/log
watch = /home/user/documents

# Paths/names to ignore inside watched trees
nowatch = .git
nowatch = __pycache__
nowatch = /var/log/audit
```

### Configuration Keys

| Key | Type | Default | Description |
|---|---|---|---|
| `log_dir` | path | `./logs` | Directory where log files are written |
| `max_log_days` | integer | `7` | Days of logs to keep before pruning |
| `verbose` | bool | `false` | Print events to stdout (`true`/`false`/`yes`/`1`) |
| `alert_script` | path | _(none)_ | Path to alert script; omit to disable UDP alerts |
| `alert_host` | string | `127.0.0.1` | UDP destination host (passed to script as `TIGER_ALERT_HOST`) |
| `alert_port` | integer | `5140` | UDP destination port (passed to script as `TIGER_ALERT_PORT`) |
| `watch` | path | _(none)_ | File or directory to monitor — repeatable |
| `nowatch` | path/name | _(none)_ | Path or name to exclude from monitoring — repeatable |

---

## UDP Alerts

When `alert_script` is set in the config, tigerfile forks a child process for every event and executes the script under `/bin/bash`. All alert data is passed as **environment variables** — the script itself handles the UDP transmission.

### Alert Script: `tigeralert.sh`

The bundled `tigeralert.sh` uses Bash's built-in `/dev/udp` pseudo-device to send a single datagram per event — no `netcat`, `socat`, or other tools required.

#### Environment Variables

The following variables are set by tigerfile before invoking the script:

| Variable | Example value | Description |
|---|---|---|
| `TIGER_TIMESTAMP` | `2026-04-23 14:02:11` | Date and time of the event |
| `TIGER_EVENT` | `MODIFY` | Event type |
| `TIGER_TYPE` | `[FILE]` | Target type (`[FILE]` or `[DIR] `) |
| `TIGER_PATH` | `/etc/passwd` | Full path of the affected file or directory |
| `TIGER_HOST` | `myserver` | Hostname of the machine running tigerfile |
| `TIGER_PID` | `12345` | PID of the tigerfile process |
| `TIGER_ALERT_HOST` | `192.168.1.100` | UDP destination host (from `alert_host` in config) |
| `TIGER_ALERT_PORT` | `5140` | UDP destination port (from `alert_port` in config) |

#### Datagram Format

A single pipe-delimited UTF-8 line is sent as one UDP datagram:

```
TIGERFILE|<timestamp>|<event>|<type>|<path>|<hostname>|<pid>
```

Example:

```
TIGERFILE|2026-04-23 14:02:11|MODIFY|[FILE]|/etc/passwd|myserver|12345
```

#### Testing the Alert Script Manually

```bash
chmod +x tigeralert.sh

# Listen for incoming datagrams in one terminal
nc -u -l 5140

# Fire a test alert in another terminal
TIGER_TIMESTAMP="2026-04-23 14:00:00" \
TIGER_EVENT="DELETE" \
TIGER_TYPE="[FILE]" \
TIGER_PATH="/tmp/secret.txt" \
TIGER_HOST="myserver" \
TIGER_PID="99999" \
TIGER_ALERT_HOST="127.0.0.1" \
TIGER_ALERT_PORT="5140" \
./tigeralert.sh
```

#### Receiving Alerts

Alerts can be received by any UDP listener on the configured host and port:

```bash
# netcat — print each datagram to stdout
nc -u -l 5140

# Log all incoming alerts to a file
while true; do nc -u -l -p 5140 >> /var/log/tigerfile-alerts.log; done

# Python one-liner receiver
python3 -c "
import socket
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.bind(('0.0.0.0', 5140))
while True:
    data, addr = s.recvfrom(4096)
    print(f'{addr[0]}: {data.decode()}')
"
```

#### Custom Alert Script

You can replace `tigeralert.sh` with any executable script. The same environment variables are set by tigerfile regardless of what script you point `alert_script` at. For example, a custom script could forward alerts to a Slack webhook, write to syslog, or send an email — as long as it reads from the `TIGER_*` environment variables.

---

## Exclusions (`nowatch`)

The `nowatch` key suppresses events for paths within a watched tree. Three matching forms are supported:

| Form | Example | Effect |
|---|---|---|
| **Bare name** (no slash) | `nowatch = .git` | Suppresses any path component named `.git` anywhere in the tree |
| **Full path** | `nowatch = /var/log/audit` | Suppresses that directory and everything beneath it |
| **Exact file** | `nowatch = /tmp/scratch.tmp` | Suppresses that single file only |

Prefix matching is strict: `nowatch = /tmp/cache` suppresses `/tmp/cache/old.db` but **not** `/tmp/cachefile.txt`.

Excluded directories are never registered with inotify, and events whose paths match an exclusion are silently dropped before any output, logging, or alert dispatch.

---

## Command-Line Options

```
tigerfile [OPTIONS]
```

| Option | Description |
|---|---|
| `-c, --config <file>` | Path to config file (default: `tigerfile.conf`) |
| `-l, --logdir <dir>` | Override `log_dir` from config |
| `-d, --days <n>` | Override `max_log_days` from config |
| `-V, --verbose` | Print events and status to stdout (overrides config) |
| `--init` | Write a starter `tigerfile.conf` and exit |
| `-h, --help` | Show help and exit |
| `-v, --version` | Show version and exit |

### Examples

```bash
./tigerfile                                      # silent; use ./tigerfile.conf
./tigerfile -V                                   # verbose output
./tigerfile -c /etc/tigerfile.conf               # custom config path
./tigerfile -c myconf.conf -l /var/log/tiger     # override log directory
./tigerfile -c myconf.conf -d 30 -V              # 30-day retention, verbose
./tigerfile --init                               # generate a starter config
./tigerfile --help                               # show full help
```

---

## Logging

Log files are written to `log_dir` and named by date:

```
logs/
├── tigerfile_20260421.log
├── tigerfile_20260422.log
└── tigerfile_20260423.log   ← current
```

Each file begins with a plain-text header:

```
# tigerfile v2.3.0 — log started 20260423
# TIMESTAMP            EVENT         TYPE    PATH
2026-04-23 14:02:11  CREATE        [FILE]  /tmp/foo.txt
2026-04-23 14:02:11  MODIFY        [FILE]  /tmp/foo.txt
2026-04-23 14:02:45  ACCESS        [FILE]  /tmp/foo.txt
2026-04-23 14:03:10  DELETE        [FILE]  /tmp/foo.txt
# tigerfile stopped — total events: 4
```

Log rotation happens automatically at midnight on the first event after the date changes. Files older than `max_log_days` are pruned on each rotation.

---

## Event Types

| Event | Console colour | Trigger |
|---|---|---|
| `ACCESS` | Green | File was read |
| `MODIFY` | Yellow | File contents changed |
| `WRITE-CLOSE` | Yellow | File closed after a write |
| `ATTRIB` | Yellow | Permissions or timestamps changed |
| `CREATE` | Cyan | New file or directory created |
| `DELETE` | Red | File or directory deleted |
| `DELETE-SELF` | Red | The watched path itself was deleted |
| `MOVED-FROM` | Magenta | File moved away from a watched directory |
| `MOVED-TO` | Magenta | File moved into a watched directory |

---

## Limits

| Setting | Default | Where to change |
|---|---|---|
| Max watch descriptors | 1024 | `MAX_WATCHES` in `tigerfile.c` |
| Max `watch` paths | 256 | `MAX_WATCH_PATHS` in `tigerfile.c` |
| Max `nowatch` paths | 256 | `MAX_NOWATCH_PATHS` in `tigerfile.c` |
| Kernel inotify limit | 8192 | `/proc/sys/fs/inotify/max_user_watches` |

To raise the kernel inotify limit:

```bash
echo 65536 | sudo tee /proc/sys/fs/inotify/max_user_watches
# Permanent — add to /etc/sysctl.conf:
# fs.inotify.max_user_watches = 65536
```

---

## Changelog

| Version | Changes |
|---|---|
| 2.3.0 | UDP alert dispatch via `tigeralert.sh`; `alert_script`, `alert_host`, `alert_port` config keys; all alert data passed as env vars |
| 2.2.0 | Silent by default; `-V` / `--verbose` flag; `verbose` config key |
| 2.1.0 | `nowatch` exclusion rules (bare name, full path, exact file) |
| 2.0.0 | Config file; daily log rotation with YYYYMMDD naming; log pruning; `--init`; `Ctrl+C` fix via `select()` |
| 1.0.0 | Initial release — inotify watching, recursive directories, colour output |

---

## License

MIT — use freely, modify freely, no warranty.
