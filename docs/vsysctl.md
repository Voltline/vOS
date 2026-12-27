# `vsysctl` and `vsntpd` Interface

`vsysctl` (`/usr/sbin/vsysctl`, symlink `/usr/bin/vsysctl`) is the root system-control helper used
by System Settings (via `doas`) to read and change clock, hostname, NTP, and network settings.
Every command prints `key=value` lines on `stdout` and errors on `stderr` (`1` runtime/permission
error, `2` usage/validation error).

Read-only subcommands run as any user; mutating subcommands require `euid == 0`.

## Date & Time

| Command | Privileges | Output keys |
| --- | --- | --- |
| `vsysctl date` | any | `epoch`, `iso` (UTC `YYYY-MM-DDTHH:MM:SSZ`) |
| `vsysctl date set <SPEC>` | root | `epoch`, `iso` |

`<SPEC>` accepts `@<epoch>`, decimal `<epoch>`, `YYYY-MM-DDTHH:MM:SSZ`, or `YYYY-MM-DD HH:MM:SS`
(UTC). Valid range is `1000000000..4294967295`. Sets the kernel clock via `clock_settime(CLOCK_REALTIME)`.

## Hostname

| Command | Privileges | Output keys |
| --- | --- | --- |
| `vsysctl hostname` | any | `hostname` |
| `vsysctl hostname set <NAME>` | root | `hostname` |

`<NAME>` must be a valid RFC 1123 label (`1..63` chars, `[A-Za-z0-9-]`, no leading/trailing `-`).
Calls `sethostname()` and atomically updates `/etc/hostname`.

## NTP (`vsntpd`)

| Command | Privileges | Output keys |
| --- | --- | --- |
| `vsysctl ntp` | any | `enabled`, `server`, `state`, `last_sync` |
| `vsysctl ntp on [SERVER]` | root | `enabled`, `server` |
| `vsysctl ntp off` | root | `enabled`, `server` |

- Config file: `/etc/vos/ntp.conf` (`enabled=true|false`, `server=<host[:port]>`, `interval=3600`).
- Runtime state: `/run/vsntpd.state` (`status=ok|error`, `server`, `last_sync`, `offset_ms`).
- Service: `/usr/sbin/vsntpd` managed by `launchd` via `/etc/launchd/vsntpd.conf` (disabled by
  default). Supports `vsntpd --once <host[:port]>` for single-shot SNTPv4 sync.

## Network

| Command | Privileges | Output keys |
| --- | --- | --- |
| `vsysctl net show` | any | `iface`, `eth0.up`, `eth0.mode`, `eth0.addr`, `eth0.netmask`, `eth0.prefix`, `eth0.gateway`, `eth0.mac`, `eth0.mtu`, `lo.up`, `lo.addr`, `lo.prefix`, `dns` |
| `vsysctl net dhcp <IFACE>` | root | same as `net show` |
| `vsysctl net static <IFACE> <ADDR/PREFIX> [GW]` | root | same as `net show` |
| `vsysctl net apply` | root | (none; used by `/etc/rc` to restore `/etc/vos/net.conf`) |
| `vsysctl net dns <A> [B...]` | root | `dns` (comma-separated IPv4 list, max 4) |

Notes:
- Currently only `eth0` is configurable via `dhcp` / `static`.
- `net static` applies `SIOCSIFADDR` before `SIOCSIFNETMASK` (the kernel resets netmask on address
  change), replaces the default route via `SIOCDELRT` / `SIOCADDRT`, and persists to
  `/etc/vos/net.conf`.
- `net dns` atomically writes `/etc/resolv.conf`.

## Storage

| Command | Privileges | Output keys |
| --- | --- | --- |
| `vsysctl storage` | any | `mount.count`, and per mount `<i>`: `mount.<i>.target`, `mount.<i>.device`, `mount.<i>.fstype`, `mount.<i>.total_kb`, `mount.<i>.used_kb`, `mount.<i>.avail_kb`, `mount.<i>.files`, `mount.<i>.files_free` |

Reads `/proc/mounts` and queries each mount point with `statvfs()`.

## Services (`launchctl`)

| Command | Privileges | Output |
| --- | --- | --- |
| `launchctl list --kv` (or `--machine`) | any | One line per service: `name=<n> state=<s> pid=<p> restarts=<r> mode=<m> enabled=<true|false>` |
| `launchctl start <NAME>` | root | Starts the service (also sets `enabled=true` in memory so initially-disabled services can be started from Settings). |
| `launchctl stop <NAME>` | root | Stops the service and waits for it to settle. |
