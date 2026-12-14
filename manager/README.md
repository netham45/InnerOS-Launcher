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
(RADV GPU timestamps), `profiling.venus` (Venus PF), and `profiling.hcpu`
(compositor host-CPU/hardware sampler). Absent keys default to true.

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
`Borderlands4.exe`; absent key means the default. Each name must be 1–63 characters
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
and imports use preallocated parts in `disks/<id>/root/set-0/`. Growing a striped
disk appends one new set for the added space; it does not rewrite old sets.
Each set has at least eight parts, each at most 8 GiB. A set records its own
round-robin stripe size (64 KiB, 256 KiB, or 1 MiB; new sets default to 64 KiB).
The manager checks the parts and refuses disks that cannot fit in the boot
recipe or within the file-descriptor budget.

Root disks are fully preallocated, never sparse, so the guest cannot later run
the console's volume out of space. Creating, importing, growing, converting or
resizing swap first checks free space and refuses unless the new storage plus a
fixed reserve fits. The reserve is the larger of 32 GiB and 5% of the volume,
and it is kept for the console's own data. After allocating, the manager checks
with `fstat` that the blocks are really there (`st_blocks * 512 >= size`); if
the filesystem cannot be shown to have allocated them, the operation fails
instead of falling back to a sparse file. Both errors are returned through the
API and shown in the web UI.

Existing `root.img` disks continue to boot and grow as single files. To change
an existing disk, stop the guest and use **Edit → Convert to stripes**, or
send `POST /api/installs/<id>/convert` with `X-InnerOS: 1`. Conversion needs
space for a full preallocated copy and is deferred if space is unavailable. The original
is kept until the replacement and configuration are committed. If interrupted,
the same action can safely be retried. A converted disk needs a compatible
bundle to boot; to move it to a bundle without striping, export and import it.
Archives always contain one logical sparse `root.img`, regardless of layout.

## Shared swap

Use **Settings → Swap size (GiB) → Apply swap size** to resize shared swap. Stop any running Linux or installer session first. Enter `0` to disable and remove swap. The manager shows preallocation progress over the whole swap device; if the filesystem does not support `posix_fallocate`, it writes zeros instead. Resizing to a nonzero size needs room for the replacement before the old storage is removed.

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
