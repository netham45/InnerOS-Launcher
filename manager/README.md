# InnerOS manager

The manager’s web UI creates, boots, and manages Linux installations. On PS5 it listens on port 9640; open **InnerOS Linux** from the Media dashboard. Enable LAN access in Settings to connect from another device with the access code shown on the PS5. The browser remembers the code in a cookie and stays signed in until the code is changed.

While Linux is running, Ctrl+Alt+Backspace (or Options+Create on the controller) and then M or Triangle opens the same page. Linux keeps running in the background; go back to it from the PS5's home screen. The menu does this with `POST /api/open`.

The Create wizard lists profiles from the bundled installer. Arch Linux (GNOME)
appears when the installer includes the `arch` profile.
Kubuntu + Kodi (HTPC) and Kubuntu + RetroArch likewise appear when the
installer includes the `kodi` and `retroarch` profiles.

## Profiling subsystems

**Settings → Profiling** controls capture on the next launch. All eight
subsystems default to on in profiling-enabled builds (`inneros-launcher.elf`;
`inneros-launcher-release.elf` has none and ignores them); switch off individual
subsystems to isolate a crash without disabling the rest of the capture.
The global booleans in `manager.yaml` are `profiling.core_rec` (core PF recorder
and banks), `profiling.core_prof` (core profiler/task sampler),
`profiling.core_coord` (core coordinator/printer threads), `profiling.comp`
(compositor recorder), `profiling.gpud` (GPU daemon recorder), `profiling.radv`
(RADV GPU timestamps), `profiling.venus` (Venus PF), `profiling.hcpu`
(compositor host-CPU/hardware sampler), `profiling.core_hostwait` (where disk host
calls wait inside the kernel) and `profiling.gasp` (last-gasp UDP datagrams to the
PC collector: core vitals every 50 ms, the crash detector, clocks and temperatures;
the PC collector must say hello on UDP 9535, ps5/gasp_collector.py). Absent keys
default to true.

`GET /api/settings` returns the values under `profiling`. Include a `profiling`
object with any subset of these boolean names in `POST /api/settings`, together
with the usual `bind` and `wait_for_pc_collector` fields and `X-InnerOS: 1`.
Omitted names retain their previous values. On the next compositor launch the
manager passes `INNEROS_PF` containing the comma-separated enabled names;
an empty value means none enabled. An unset variable outside the manager
means all enabled. These toggles do not override the `LKL_PF`/`PS5WL_PF`
compile-in switches.

`profiling.targets` is a string, not a toggle: the comma-separated process
(Linux `comm`) names whose guest tasks get detailed traces. Default
`kwin_wayland,Xwayland,Borderlands4.exe` (the compositor, X bridge and the BL4 lane); absent key means the default. Each name must be 1–63 characters
from `A-Z a-z 0-9 . _ -`, with no empty entries and at most 255 characters in total
(the kernel's `pf_targets` buffer). Names longer than 15 characters are valid: the
kernel matches every name by its first 15 characters (the Linux comm length). An invalid
value in `manager.yaml` is a startup error and `POST /api/settings` answers 400.
The **Settings → Profiling** text field edits it, `GET`/`POST /api/settings`
carry it as `profiling.targets`, and on the next compositor launch the manager
passes `INNEROS_PF_TARGETS=<value>` (the core forwards it as `pf_targets=`).
An empty value omits the variable, which leaves the kernel default list
(`wineserver,Xwayland,kwin_wayland`).

## Share the PS5's localhost

Off by default. **Edit installation → Share the PS5’s localhost** lets programs in that installation reach the PS5's own localhost services (elfldr, Payload Manager, the InnerOS manager) at `127.0.0.1`.

**Security warning:** with it on, any program in Linux can run code as root on the PS5. The web page asks for confirmation before turning it on.

The setting is stored in the installation's YAML as `boot.share_localhost: true` (absent means off) and applies on the next launch. Set it with the boolean `share_localhost` in `POST /api/installs/<id>/edit`; omitting it leaves it unchanged. The manager writes `net.merge_loopback=1` into the session recipe, never into the installer's. Importing an archive turns it off.

## Automatic login

Off by default. **Create installation → Log in automatically** makes the installed Linux go straight to the
desktop without asking for the password, for every profile the bundled installer offers. The installer sets the
display manager's own option (GDM, SDDM or Plasma Login), so the desktop's settings show and change the same choice.
The password is still needed for the lock screen, `sudo` and the desktop's keyring.

**Edit installation → Log in automatically** changes it later: the next launch applies the change to the installed
system, once. A choice made inside Linux afterwards is left alone, and the switch keeps showing the last choice made
here. A launch that does not end in a clean shutdown applies the change again the next time. This needs systemd 256
or later in the installation, which every current profile has.

The setting is `user.autologin: true` in the installation's YAML (absent means off). Set it with the boolean
`autologin` in `POST /api/installs` (default off) and `POST /api/installs/<id>/edit`; omitting it there leaves it
unchanged. The page shows the switch, and the API accepts `true`, when the profile in the bundled installer's
`profiles.json` has `autologin_config`, the display manager settings file. The value last applied is `autologin` in
`state/<id>.json`; when the two differ, the manager adds a `systemd.unit-dropin.display-manager.service` credential
to that launch's kernel command line. It takes up to about 460 characters there, so a long additional command line
is refused at launch until it is shortened.

## Pinned apps

**Pinned apps** on an installation's entry gives its programs tiles of their own on the PS5 dashboard: everything in
the Linux menu (Flatpaks and Snaps included) and installed Steam games. The list is read from the installation's
disk, so Linux doesn't have to run for it. The name can be changed, and the program's icon becomes the tile's picture.

Pressing a tile:

- **Linux is stopped:** it starts, and the app follows as soon as a desktop is on the screen. Without automatic login that is
  after you have logged in, however long that takes.
- **This installation is running:** the app starts in the desktop that is open, for whoever is logged in. A locked
  screen stays locked.
- **Another installation is running, or InnerOS is busy:** the page says so, and nothing else happens.

**When the app quits** is a choice of each pin: stay in Linux, or go back to the PS5 dashboard. Linux keeps running in
the background then. Only the tile pressed last is waited for and followed. Closing the desktop together with the app never leaves Linux.

On an OSTree system such as Bazzite, the list is that of the deployment that starts next, also after updates and rollbacks.

A Snap's icon is inside the Snap, so its tile shows the distribution's picture.

Nothing is written into Linux. The app starts as a unit of the logged-in user's own systemd (without systemd, like a
program of the open desktop). A game starts through Steam, which may want a login or an update first.

Tiles are added, changed and removed while nothing is running. Deleting an installation removes its tiles. An export
has no pins. The pins (at most 32) are in `configs/<id>.yaml`, which a manager without this feature can't read:
remove them before a downgrade.

```yaml
pins:
  - {title_id: "INOS20000", kind: "desktop", app: "org.kde.kate.desktop", name: "Kate", on_quit: "stay"}
  - {title_id: "INOS20001", kind: "steam", app: "750920", name: "Shadow of the Tomb Raider", on_quit: "dashboard"}
```

`kind` is `desktop` (`app` is the `.desktop` file's path below its `applications` folder), `steam`, or `steam-flatpak` for the
Flatpak Steam's games. The tile's picture is in `tiles/<title_id>.png`.

API: `GET /api/installs/<id>/apps`, `GET /api/installs/<id>/icon/<kind>/<app>` (the app URL-encoded),
`POST /api/installs/<id>/pins`, and `POST /api/pins/<title_id>/start`, `/edit` and `/delete`. Adding and editing take one line of
JSON (`kind`, `app`, `name`, `on_quit`; for an edit only the last two), then optionally the picture as 512 × 512 RGB
pixels. `GET /api/status` has the pin started last under `pin`. Test: `make test-pins`.

## Per-install Venus profiling

**Edit installation → Venus profiling (diagnostic)** is off by default.
Use `0 1 0` for PC samples only, `64 1 0` to also time every 64th batch,
or `0 0 0 1` for the pool census alone.

The string is `EVERY PC CONTEXT [POOL]`: `EVERY` is 0 (no timing) or 2–65536,
`PC` is 0 or 1, and `CONTEXT` is the unsigned 32-bit native renderer context
ID (0 selects any active ring). `POOL` is optional: 0 (off), 1 (serial
pool-width census), or 2 (experimental two workers). The manager writes
the fourth value only if it is nonzero. Leave the field empty or enter
all zeros to turn profiling off. A nonzero context requires at least one
of timing, PC sampling, or pool profiling to be enabled.

The `venus_profile` key lives in `/data/inneros/configs/<id>.yaml`. Include
the string field `venus_profile` in `POST /api/installs/<id>/edit` to
change it; omitting the field leaves it unchanged. Before launching the
compositor the manager writes `/data/inneros/venus-profile` for enabled
installs or removes it for disabled installs. The frontend reads it at
startup; it is not a guest setting.

## Start InnerOS with Payload Manager

**Settings → Start InnerOS with Payload Manager** uses Payload Manager 0.6.x
(0.5.x is not supported). Turning it on adds the `local/inneros-manager-autoload`
entry and enables Payload Manager's autoload list. Turning it off removes only
InnerOS's entry and its copy of the manager.

InnerOS refreshes that copy when the manager starts, including after a launcher
upgrade. To migrate an existing setting, start the updated launcher once so it
can replace the old InnerOS symlink entry.

## USB devices

Off by default. **Settings → USB devices for Linux** (`usb.enabled` in `manager.yaml`)
turns USB support on. Each installation then has its own **USB devices** page, opened from its
entry, also while it runs: changes apply at once to a running installation and at the next
start otherwise. The page lists what is
plugged in; **Attach** on a device adds a rule for that one device (by serial number, when
it has one), for every device of its model, or for whatever is in its port, and **Detach**
turns its rules off. A device matched by an enabled rule is attached while that
installation runs and given back when the rule is disabled or deleted, the device is
unplugged, or the session ends. The PS5's own controllers, Bluetooth, hubs and network
uplink are never offered, and a drive the PS5 has mounted is attached only after you
confirm it.

Rules belong to the installation (`usb.rules` in `configs/<id>.yaml`, at most 32) and
travel with its export:

```yaml
usb:
  rules:
    - {name: "Keyboard", enabled: true, match: {vid: "046d", pid: "c31c"}}
    - {name: "Stick", enabled: true, match: {vid: "0781", pid: "5581", serial: "AB12"}, allow_mounted: true}
    - {name: "Front port", enabled: false, match: {slot: "1-3.2"}}
```

Quote the values in hand-written rules. API: `GET /api/usb` (current devices and state),
`GET`/`POST /api/installs/<id>/usb` (`{"rules": [...]}`, replaces the list, at any time), `POST /api/usb/rescan`, and `usb: {"enabled": …}` in
`/api/settings`.

The claiming and USB/IP serving is done by `usbipd` (`bin/usbipd.elf`, from the
separate inneros-usbipd project). The manager starts it for an open USB page or a
session with rules, controls it on `127.0.0.1:9643` and restarts it if it dies. It is
bundled once [`deps/pins.json`](../deps/pins.json) pins a release; until then the page
says it is not included. Only a `usbipd` listed in the running bundle's
`bundle-contents.json` is used: a copy left by another bundle is ignored.
Test: `make test-usb`.

## OSTree installs

When launching an OSTree install such as Bazzite, the manager mounts its
composefs deployment as the root overlay and binds the installed ext4 `/boot`
onto `/boot` in that root. This exposes the install's actual kernel and
bootloader files and keeps `/boot` writable, rather than leaving the
composefs-provided directory read-only.

## Root disks

When the core and frontend both advertise `disk_stripe_v1`, new installations
and imports use sparse parts in `disks/<id>/root/set-0/`. Growing a striped
disk appends one new set for the added space; it does not rewrite old sets.
Each set has at least eight parts. With `disk_stripe_v2` in both components a new
set has parts of **2 GiB** (so a 40 GiB disk has 20 parts) as long as the session's part files stay
within budget: Sony's BFS keeps map caches for only 128 files volume-wide, and a session that opened
160 part files (a 320 GiB root as 2 GiB parts) wedged every host write in BFS. A new root therefore
uses at most 96 part files (a 320 GiB root is 96 parts of about 3.3 GiB), shared swap at most 16, and a
grown disk may add files up to 104 in all; the part size grows (up to 8 GiB) to fit, and a disk that
needs more files even as 8 GiB parts (over 768 GiB) is refused at create, import and grow. The
core refuses to boot a session with more than 120 part files, and the manager refuses to start it,
with a message naming the count. Without v2
(and in every set made before v2) parts are at most 8 GiB. Sony's BFS keeps
only two 1 GiB block-map windows per file, so a random read inside a file of
more than 2 GiB re-reads map blocks from the SSD (the core's
`docs/PS5_SWAP_LATENCY.md` section 3, from a static reading of the 10.60 kernel,
not yet measured on a console); a 2 GiB part fits both windows (the cache holds
128 files, about 256 GiB of parts). A set records its own part size as `part` (bytes) next to
`bytes` and `stripe` in `storage.root_sets[]` of the install configuration
and in `swap/layout.json`. A layout without `part` is an 8 GiB layout, and
`part` is written only when it changes the part count (a 12 GiB set has eight
parts either way, so it keeps the old record and boots on any bundle). A set
records its own
round-robin stripe size (64 KiB, 256 KiB, or 1 MiB; new root sets use 1 MiB so the core can send several 64 KiB BFS blocks of one stripe in a single host write; swap sets and existing sets keep their saved width, 64 KiB for swap).
The manager checks the parts and refuses disks that cannot fit in the boot
recipe or within the file-descriptor budget.

Existing `root.img` disks continue to boot and grow as single files. To change
an existing disk, stop the guest and use **Edit → Convert to stripes**, or
send `POST /api/installs/<id>/convert` with `X-InnerOS: 1`. Conversion needs
space for a sparse copy and is deferred if space is unavailable. The original
is kept until the replacement and configuration are committed. If interrupted,
the same action can safely be retried. A converted disk needs a compatible
bundle to boot; to move it to a bundle without striping, export and import it.
Archives always contain one logical sparse `root.img`, regardless of layout.

## Host read error map

When the core logs `ps5: blk hosterr disk=vdX ... op=read` (a host read of a disk part file failed), the manager opens that part file read-only and logs one ring line (source `manager`):

`hosterr-map disk=vdX part=P file=<path> off=0x.. blk=B state=hole|mapped|partial|beyond-file|seek-failed nb=-2:<s>,-1:<s>,+1:<s>,+2:<s> row=<s per part of the set> st_blocks=N st_size=N seek_errno=E`

`state` is the 64 KiB block at `off` by `lseek(SEEK_DATA)` / `lseek(SEEK_HOLE)` on the part file (`hole` no data, `mapped` all data, `partial` both); `nb` the same for the blocks two before to two after (`-` outside the file) and `row` one letter per part of the set at the same offset (`H` hole, `D` mapped, `P` partly mapped, `-` beyond the file, `E` failed). The host file system sets the granularity (ZFS reports 128 KiB records; a file system without hole support reports everything mapped), so `st_blocks` and `st_size` of the whole part file are logged too. The part files come from the last launched session (`session_recipe` registers them; unregistered disks log `state=unmapped-part`). At most 64 maps per session, one per distinct (disk, part, block); the line is exempt from the console rate limit like the other capture receipts. This is the manager's only action: it reads extent state and never changes the part files.

## Open descriptors

Every 15 seconds the manager's log relay thread logs its own open descriptors to the ring (source `manager`; the PC collector relays them as `manager info: manager: own-fds ...`):

`manager: own-fds status=0 total=N vnode=N socket=N pipe=N kqueue=N shm=N other=N special=N vnode_paths=N nofile_soft=N`

followed by up to five `manager: own-fds vnode-top rank=R count=N path=<path>` lines, the vnode paths held by the most descriptors (`-`: the kernel gave no path). On the PS5 the table is `kern.proc.filedesc`, whose handler (raw `0x74b940` in the 10.60 kernel) returns `ENOENT` unless bit 62 of `sceCaps[0]` (`ucred+0x60`) is set; the manager sets that one bit at start. If the first sample still fails, it logs the failure line once and stops sampling. A Linux host build reads `/proc/self/fd`. `total` counts descriptors and equals the sum of the six kinds (pipes include fifos); `special` counts the cwd/root/text vnode references, which have no descriptor number; `nofile_soft` is the `RLIMIT_NOFILE` soft limit (-1 unlimited). A leak is a growing `total` or a growing count under one path. A failed read prints `manager: own-fds status=<errno> required=<bytes>`. The compositor prints the same lines with the prefix `host-memory:`. `make test-fds` runs the parser/formatter tests and a live `/proc/self/fd` check.

## Shared swap

Use **Settings → Swap size (GiB) → Apply swap size** to resize shared swap. Stop any running Linux or installer session first. Enter `0` to disable and remove swap. The manager shows preallocation progress over the whole swap device. On the console it zero-fills the image with plain writes: `posix_fallocate` is syscall 530, which is nosys on firmware 10.60 and raises SIGSYS (the manager also ignores SIGSYS, so any other nosys stub returns `ENOSYS` instead of killing it). The Linux host build uses `posix_fallocate`. Resizing to a nonzero size needs room for the replacement before the old storage is removed.

**BFS write rule.** Sony's BFS (`/user`, so `/data/inneros`) maps the blocks of a write call that covers more than one 64 KiB block and contains a hole without persisting the free bitmap; an unclean stop then forces fsck and may factory-reset the console. Every manager write that can allocate (new files, extended files, appends, zero-fill) therefore stays inside one aligned 64 KiB block per call: `fd_write` splits sequential writes at block edges (from the end for `O_APPEND`), and `io_write_bfs_safe(fd,buf,len,off)` does the same for positional writes. Swap zero-fill, bundle extract (`atomic_write`), root-image import (`root_write`) and the platform copies all use them. Swap and root parts are written one at a time on purpose: BFS serialises allocation, so a writer per part cannot go faster than one writer. `make test-bfs` records every `write`/`pwrite` on a fresh file and fails on a call that crosses a block boundary.

**Free-space reserve.** `/data/inneros` is on the console's user volume, which also holds saves, the system database and update staging. The manager refuses a swap resize, a root-disk grow, a new or restored root disk, or a part allocation that would leave less than the reserve free on that volume: the larger of `reserve_gib` GiB and `reserve_percent` percent of the volume (default `max(32 GiB, 5%)`). A new root disk is sparse, but guest writes can fill it later without the manager seeing them, so its full size counts. Set both in `manager.yaml` (`reserve_gib: 32`, `reserve_percent: 5`) or with `POST /api/settings` fields of the same names; `0` and `0` turn the check off. While a session runs the manager logs `manager: volume free=<bytes> total=<bytes> reserve=<bytes>` every 60 seconds (level `error` and a `BELOW_RESERVE` suffix once free space is under the reserve); it does not stop the session.

When both installed components (core and frontend) advertise `disk_stripe_v1`, applying a nonzero size creates `/data/inneros/swap/stripe-*.img`. Swap uses a single set with its stripe size and part size recorded in `swap/layout.json`, the same stripe-size options as root, and at least eight files, each at most 2 GiB with `disk_stripe_v2` and 8 GiB without (a swap of 16 GiB or less has the same eight files either way). An existing `/data/inneros/swap.img` still boots as-is until you apply a new size or reapply its current size. After a downgrade that does not support striping, reapply the desired size to create a single file, or set the size to `0` to boot without swap.

**Existing installs stay as they are.** Nothing rewrites an existing set: an install made before `disk_stripe_v2` keeps its 8 GiB parts, boots on any bundle with `disk_stripe_v1`, and a grown disk gets its new set in the new layout (that install then needs v2 to boot, and the session refuses with "2 GiB part files" on a bundle without it). To move an old install to 2 GiB parts, export it and import the archive: an archive holds one logical `root.img`, so import re-creates the disk in the current layout. The core accepts every part count from that of 8 GiB parts to that of 2 GiB parts (`lkl_boot_stripe_parts_ok`) and refuses a session with more than 120 part files.

All installed systems use the same swap device, one at a time. The core writes a fresh swap header at boot; the installer itself does not use swap. If the core cannot enable swap, boot fails with the swap error. To boot without it, set Swap size to `0`.

On startup after upgrading from per-install swap, the manager renames the largest legacy swap image into place if a shared image does not already exist and saves its size. It deletes the remaining per-install `swap.img` files and drops `storage.swap_gib` from the install configs. If startup was interrupted after the rename, the next startup keeps the shared image and finishes cleanup. Root images are not changed.

Install archives contain configuration, state, and the sparse root image, not swap. The manager discards any legacy per-install swap when importing an old archive; import and deletion do not change shared swap.

The global `swap_gib` setting is stored in `manager.yaml`. The API reports it in `GET /api/settings`; update it with `POST /api/settings/swap` and a JSON body such as `{"swap_gib": 4}`. As with other mutations, send `X-InnerOS: 1`.

## CPU cores

**Settings → Use all CPU cores → Save settings** lets Linux use all 16 CPU threads, including those the PS5 reserves for the system. Off uses only the 13 game cores and is the default for new and upgraded configurations. You can save this setting while Linux is running; it takes effect on the next launch, including installer boots.

The global setting is stored in `manager.yaml` as `cpus: game` or `cpus: all`. Read it with `GET /api/settings`, or include `cpus` with `bind` and `wait_for_pc_collector` in `POST /api/settings` and send `X-InnerOS: 1`. Omitting `cpus` on save leaves the CPU setting unchanged.

## Compress swap in RAM (zswap)

zswap is **off by default**: the guest's boot command line carries `zswap.enabled=0` when a swap disk is configured. **Settings → Compress swap in RAM (zswap) → Save settings** turns it on (the pool is capped at 20% of the guest's RAM and takes memory from its page cache and the GPU). It applies on the next launch and does nothing without a swap size above 0.

The setting is stored in `manager.yaml` as `zswap: false` or `zswap: true`, next to `swap_gib`. Read it with `GET /api/settings`, or include `zswap` (a boolean) in `POST /api/settings` with `X-InnerOS: 1`; omitting it on save leaves it unchanged. The manager writes `swap.zswap=1` into the session recipe; the core adds `zswap.enabled=1`. A `zswap.` argument of your own in the installation's extra command line wins over the setting, and nothing is added then.

## Shader cache folder

**Settings → Shader cache folder** selects the native Mesa cache folder for the
next launch. Use an unused name to start cold without changing the default
`cache` folder. Names must be 1–64 ASCII letters, digits, dots, underscores or
hyphens, and cannot be `.` or `..`.

The setting is stored as `mesa_cache` in `manager.yaml` and returned by
`GET /api/settings`. Include it with `bind` and `wait_for_pc_collector` in
`POST /api/settings` to change it; omitting it leaves the setting unchanged.

## Rest mode check

The PS5's menu can refuse rest mode with "debug suspending", as if a debugger had stopped an app.
**Settings → Rest mode check → Check processes** lists every process on the PS5 with the kernel's marks for that
(probably the ones the menu asks for), the marked ones first. It only reads, asks for no rest, and can be used while Linux runs. Nothing is read until you press the button.

`GET /api/debug-marks` returns `apps`, each with `app_id` (0: processes that belong to no app; null: unreadable), `title_id`, `marks`
and `processes` (`pid`, `parent`, `name`, `stopped`, `tracer`). The kernel answers per app, so a mark is on at least one of the
app's processes. `marks` is null, with the PS5's error code in `error`, when the kernel didn't answer.

| Mark | Set by |
|---|---|
| `suspended` | a debugger that stopped the app, or a crash |
| `gpu` | a graphics error, or a graphics debug dump |
| `coredump` | a request for a crash dump when the app closes |

`tracer` is the debugger attached at that moment. The kernel doesn't record who set a mark that was left behind.

## Developer diagnostics

**Settings → Developer diagnostics → Download diagnostics** downloads a
`tar.gz` containing the in-memory manager log ring, boot and last-session
results, system and installed bundle versions, a redacted snapshot of manager
settings, and regular firmware-discovery files directly under `core/fw/`.
On PS5 it also includes a live, read-only raw kernel image (`kernel/kernel.bin`), relative to
`kernel/layout.json`'s `text_base`. The launcher locates its size using the
preload module-info record and caps it at 128 MiB. `kernel/error.json` reports
missing records or incomplete dumps; `bytes_written` and `complete` in the
layout distinguish a truncated image from the padded archive member.
For firmware sig-scans use `tools/ps5-fw-import-diag.py` from lkl-kernel.

Authentication files, guest disks, passwords and password hashes, and raw
session configuration are not included. The access code is redacted.
**The archive may contain sensitive data, including a live kernel image.
NEVER share it publicly.** Review it before sending it privately to a trusted
developer. The manager streams one archive at a time on its HTTP client
thread. It refuses exports above 256 MiB of selected on-disk data plus the
kernel image or 256 selected files and applies a 30-second deadline to
collection and streaming (a filesystem operation already in progress must
return before it can stop). If it reports a size error, remove old diagnostics
you no longer need and retry.
The API is `POST /api/settings/diagnostics` with `X-InnerOS: 1` and the normal
manager session. Older bundles may not have installed component metadata.

## Guest network services

TCP and UDP services bind the same ports on the PS5 as they request in Linux.
Guest SSH is reachable on TCP 22 when sshd is enabled and the PS5 port is free.
The old SSH forwarding setting is removed, including for existing installations.
To disable or restrict SSH access, configure sshd inside Linux. Use a trusted
network if guest services listen on wildcard addresses.

## PC log collector

**Settings → Wait for the PC log collector → Save settings** makes launches wait until the PC log collector connects to TCP 9634: `python3 ps5/loader_ack_collector.py --host <ps5-ip> --log <file> --follow`. The manager still acknowledges the loader locally; the PC receives manager and Linux logs and loader progress. Loader step records and manager runtime records go to TCP 9634, never to local `logs/*.log` files. Early manager startup records use ps5log/TCP 9645 (`python3 ps5/console.py logs --port 9645`).
Oversized loader ACK payloads are split into numbered `PHASE3_RAW` records in
the in-memory ring; WebSocket clients can replay and concatenate their payloads
after reconnecting. The PC collector on TCP 9634 receives the original ACK records.

The TCP relay has no access code. Only enable it on a trusted network. The setting takes effect immediately; turning it off disconnects remote relay clients and resumes any waiting launch without a PC. Off is the default and the relay is loopback-only in that mode. The old WebSocket wait setting is removed on upgrade without enabling the LAN relay.

The setting is saved as `streamer.wait_for_pc_collector` in `manager.yaml`. Send `wait_for_pc_collector` with `bind` in `POST /api/settings`.

On TCP 9634, manager log records are queued separately from the in-memory
ring. If the roughly 1 MiB queue fills, new relay records are dropped and the
next connection reports the loss. If sending stops making progress for 10
seconds, the manager closes the connection so the PC can reconnect.

## Boot forensics

Once per boot (marker `/data/inneros/run/forensics-boot` holds the boot id) the PS5 manager logs, read-only, to the port 9645 stream:

- Sony's SCEEVENT event log: one 512 KiB `O_RDONLY` read of `/dev/ssd0.swapx1`. Each entry newer than the last reported one is logged as
  `manager: sceevent t=<sec>.<frac> text=<text>` (the first run logs the newest 64). The last reported timestamp and the number of
  entries already reported at that second are kept in `/data/inneros/state/sceevent-last` (atomic, fsynced). A summary line gives the
  entry count and the `KERNEL CRASH` count and newest crash.
- `manager: shutdown-cause=0x..` (kernel data `0x38dc5f1`) and `manager: fcram-dump-flag=0x..` (`0x38b51cc`), read with `kernel_copyout`
  at offsets from the kernel image base. The kernel only copies the cause byte from the ICC (4,0) reply and never compares it, so no
  value names exist.
- A listing of `/user/devlog/system/sce_coredumps.0/` (name, size, mtime).

Failures to open or read are logged with the errno and startup continues. Parser and the log layout: `src/boot_forensics.h`;
test: `make test-forensics` (optionally `SCEEVENT_DUMP=<kernel-10.60-data.bin>` to also parse the full dump copy).

### Panic dump in FCRAM

If the core left a panic dump at FCRAM `[0x1fa00000, +4 MiB)` (format `src/ps5_panicdump_fmt.h`, a copy of
`core/target/ps5_diag/ps5_panicdump_fmt.h`), boot forensics reads it with `kernel_copyout` only (softc at kernel text + `0x3c63420`, BAR
KVA at softc + `0x30`; both must be kernel pointers, and every read stays inside the region), checks magic, state, header and data CRC,
and logs `manager: fcram-dump seq=… tsc=… mode=… total_len=… sections(type:len)=… s2: …`. An unconsumed intact dump is then served on
TCP 9632 (the manager listens for 30 minutes) in the `ps5/receive-fcram.py` framing: run
`receive-fcram.py dump.bin --host <ps5>` (`--offset/--len` save a slice). The dump counts as received only after the receiver closes the
stream; its seq/tsc/crc go to `/data/inneros/state/fcram-dump-consumed`. FCRAM is never written. 9645 is not used for the file: it is a
256-line text backlog that drops slow readers.
