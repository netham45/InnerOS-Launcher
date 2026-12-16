# InnerOS manager

The manager’s web UI creates, boots, and manages Linux installations. On PS5 it listens on port 9640; open **InnerOS Linux** from the Media dashboard. Enable LAN access in Settings to connect from another device with the access code shown on the PS5.

The Create wizard lists profiles from the bundled installer. Arch Linux (GNOME)
appears when the installer includes the `arch` profile.
Kubuntu + Kodi (HTPC) and Kubuntu + RetroArch likewise appear when the
installer includes the `kodi` and `retroarch` profiles.

## Profiling subsystems

**Settings → Profiling** controls capture on the next launch. All eight
subsystems default to on in profiling-enabled builds; switch off individual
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
Each set has at least eight parts, each at most 8 GiB. A set records its own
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

When both installed components (core and frontend) advertise `disk_stripe_v1`, applying a nonzero size creates `/data/inneros/swap/stripe-*.img`. Swap uses a single set with its stripe size recorded in `swap/layout.json`, the same stripe-size options as root, and at least eight files no larger than 8 GiB each. An existing `/data/inneros/swap.img` still boots as-is until you apply a new size or reapply its current size. After a downgrade that does not support striping, reapply the desired size to create a single file, or set the size to `0` to boot without swap.

All installed systems use the same swap device, one at a time. The core writes a fresh swap header at boot; the installer itself does not use swap. If the core cannot enable swap, boot fails with the swap error. To boot without it, set Swap size to `0`.

On startup after upgrading from per-install swap, the manager renames the largest legacy swap image into place if a shared image does not already exist and saves its size. It deletes the remaining per-install `swap.img` files and drops `storage.swap_gib` from the install configs. If startup was interrupted after the rename, the next startup keeps the shared image and finishes cleanup. Root images are not changed.

Install archives contain configuration, state, and the sparse root image, not swap. The manager discards any legacy per-install swap when importing an old archive; import and deletion do not change shared swap.

The global `swap_gib` setting is stored in `manager.yaml`. The API reports it in `GET /api/settings`; update it with `POST /api/settings/swap` and a JSON body such as `{"swap_gib": 4}`. As with other mutations, send `X-InnerOS: 1`.

## CPU cores

**Settings → Use all CPU cores → Save settings** lets Linux use all 16 CPU threads, including those the PS5 reserves for the system. Off uses only the 13 game cores and is the default for new and upgraded configurations. You can save this setting while Linux is running; it takes effect on the next launch, including installer boots.

The global setting is stored in `manager.yaml` as `cpus: game` or `cpus: all`. Read it with `GET /api/settings`, or include `cpus` with `bind` and `wait_for_pc_collector` in `POST /api/settings` and send `X-InnerOS: 1`. Omitting `cpus` on save leaves the CPU setting unchanged.

## Shader cache folder

**Settings → Shader cache folder** selects the native Mesa cache folder for the
next launch. Use an unused name to start cold without changing the default
`cache` folder. Names must be 1–64 ASCII letters, digits, dots, underscores or
hyphens, and cannot be `.` or `..`.

The setting is stored as `mesa_cache` in `manager.yaml` and returned by
`GET /api/settings`. Include it with `bind` and `wait_for_pc_collector` in
`POST /api/settings` to change it; omitting it leaves the setting unchanged.

## Failed-unit diagnostic report

**Settings → Failed-unit diagnostic report (next runs)** is off by default.
Enable it before a diagnostic launch to have the compositor print a one-time,
read-only report on failing guest units to the console log. Turn it off after
the run; the setting stays enabled until you change it.

The boolean `failed_unit_diag` is stored in `manager.yaml` and returned by
`GET /api/settings`. Include it with `bind` and `wait_for_pc_collector` in
`POST /api/settings` to change it; omitting it leaves the setting unchanged.

## BFS batch writes (per-disk flag)

**Settings → Batch BFS disk writes** (`disk.bfs_batch`, **on by default**) lets
the core write several blocks per call into holes of the guest disks on /user
and sync BFS's allocation bitmap after each write. Off, the core keeps the safe
one-block-per-call split.

When it is on, the manager appends `:bfsbatch` to every writable `disk.N=` line
of `run/session.conf` (the root disk, plain or striped, the shared swap disk,
and the installer's `result.raw`; `:ro` disks are never changed). The frontend's
session parser turns the token into `LKL_BOOT_F_DISK_BFS_BATCH` (0x10) in that
disk's `lkl_ctl_boot_args.disks[n].flags`. The token is sent only when both
the core and the frontend list `disk_bfs_batch_v1` in the bundle's component
features (`component-features.json`), because older parsers reject unknown
suffixes and would refuse to boot. Every session start logs
`disk.bfs_batch=on|off effective=on|off`, and says why when the flag is not sent.

The setting is the `disk.bfs_batch` boolean in `manager.yaml`, returned by
`GET /api/settings` as `disk: {bfs_batch, bfs_batch_supported}` and changed with
`POST /api/settings` by including `disk: {"bfs_batch": true|false}`; omitting
`disk` leaves it unchanged. An existing `manager.yaml` without it is migrated to
on. It applies on the next launch.

## Metadata-only preallocation (`disk.prealloc`, written-map sidecar)

BFS allocates a file's holes one 64 KiB block per write, about 13 ms each, which caps bulk guest writes near 30 MiB/s. Sony's kernel has an ioctl that allocates the holes of a range
without writing data (`0x802066be`, 1 GiB per call here); a block allocated that way and never written reads back as an error (NVMe 0x87). So preallocation always comes with a
**written-map** (`root.written` in the installation directory, `swap.written` in the manager root): one fixed-size file per disk with a checksummed header (per part: inode, size,
`prealloc_complete`) and two bits per 64 KiB block (written, proven). The core (`disk_written_v1`) never reads a block the map does not list: it answers zeros, and a partial write
starts from zeros. The core persists new bits at guest FLUSH/FUA/teardown, after the part's fsync. The manager only ever replaces the map whole (temp file, fsync, rename), and a part is
allocated only after a map describing it is durable.

**Settings → Preallocate disks** (`disk.prealloc`, **off by default**) turns it on for disks created from then on: a new root disk (every part) and a new or resized shared swap (instead of zero-filling it
on PS5). It is active only if all of these hold: the setting is on; the startup probe (ioctl `0x801066a3`, `priv_check`) succeeded (logged once at startup as `manager: prealloc probe ...`); and
the core and the frontend both list `disk_written_v1`. `GET /api/settings` returns `disk: {prealloc, prealloc_supported}` and `GET /api/status` returns `prealloc_ok`. Each run logs
`manager: prealloc disk=<name> gib=<n> ms=<n> calls=<n>`.

**Allocate holes** (installation edit panel, `POST /api/installs/<id>/prealloc`, installation stopped) does the same for an existing root disk. A valid written-map is kept; otherwise the
extent query (`0xc03866a7`) seeds it: mapped blocks become *written, not proven*. The core zeros such a block in memory if BFS fails its read (a mapped block nobody had written) and a
later guest write proves it; a block it had proven that fails to read stays a real I/O error. The action also rebuilds a damaged or stale map.

A root disk that has a written-map is never launched without it: the session start refuses (with the reason) when the map does not describe the part files as they are, or when the core and
frontend do not both support it. Growing a striped disk extends the map; converting a legacy image to stripes reads through it and removes it. The map is a per-disk file named by
`disk.N.written=<path>` in `run/session.conf`.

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
