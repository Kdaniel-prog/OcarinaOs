# Clock and time zone

`ocarina-time-sync` (`distribution/userspace/time_sync/`, built by `distribution/time.mk`) keeps the clock right over
SNTP and sets the time zone from the network location, as long as `/etc/ocarina/clock.conf` allows it. Init starts it
from `/etc/ocarina/services/time-sync` (`restart=on-failure`). The setup wizard's Time zone and Date and time pages
read its status and change its settings ([setup-wizard.md](setup-wizard.md)).

## Rounds
- **Clock:** an SNTP (RFC 4330) query to each server in turn; the first valid answer corrects `CLOCK_REALTIME` with
  `clock_adjtime` (slewed below 0.5 s, stepped above) and writes the hardware clock (`/dev/rtc0`, kept in UTC,
  [linux-abi.md](../kernel/linux-abi.md#real-time-clock)). Then once an hour.
- **Time zone:** one HTTP GET to the location service (default `http://ifconfig.co/json`, its `"time_zone"` field). A
  new zone is applied like `timedatectl` does: `/etc/timezone` holds the IANA name and `/etc/localtime` is a symbolic
  link to `/usr/share/zoneinfo/<zone>`, made beside the old one and renamed over it. Then every 6 hours, for a laptop
  that moved.
- A failed round is retried after 4 s, doubling up to an hour. Between rounds the daemon sleeps in `sigtimedwait`
  until the next one is due or a signal comes: no timer polling.

## Settings
| File | Keys |
|------|------|
| `/etc/ocarina/clock.conf` | `clock_automatic=1`, `time_zone_automatic=1` (both default to 1); the wizard also writes `clock_24_hour`, `date_format` and `first_weekday` here for the desktop |
| `/etc/ocarina/time-sync.conf` (optional) | `server=<host>` (up to 4, they replace the others), `location=<http URL>` |
| `/run/systemd/timesyncd.conf.d/ocarina-dhcp.conf` | `NTP=a b c`: the servers of DHCP option 42, written by the kernel's DHCP client |

Servers: `time-sync.conf` if it names any, otherwise the network's own (DHCP) before `time.cloudflare.com`.
`SIGHUP` reads the settings again and makes both rounds due at once; the wizard sends it through the PID file init
writes (`/run/ocarina/time-sync.pid`, `setup_time_sync_notify`).

## Status
`/run/ocarina/time-sync.status`, replaced after a round that changed it (the taskbar redraws on every write to `/run/ocarina`, so the retries of an offline machine write nothing):
```
clock=synchronized        # off, waiting, synchronized or unreachable
synchronized_at=1797667200
server=time.cloudflare.com
time_zone=Europe/Budapest # empty unless time_zone_automatic
```
The wizard reads it with `setup_time_sync_status_read`: "Synced from the internet a moment ago", the "Detected from your
network" chip, and "Online" in the summary. Log lines: `[time-sync] clock synchronized with <server>: offset <n> ms`,
`[time-sync] time zone from the network location: <zone>`.

## Time zone data
The zone files under `/usr/share/zoneinfo`, the zone table and the world map are built at build time; see
[setup-wizard.md](setup-wizard.md#time-zone-data). Licences and attributions are in [CREDITS.md](../../CREDITS.md).
