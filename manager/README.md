# InnerOS manager

The manager’s web UI creates, boots, and manages Linux installations. On PS5 it listens on port 9640; open **InnerOS Linux** from the Media dashboard. Enable LAN access in Settings to connect from another device with the access code shown on the PS5.

## Shared swap

Use **Settings → Swap size (GiB) → Apply swap size** to size `/data/inneros/swap.img`. Stop any running Linux or installer session first. Enter `0` to disable swap and remove the shared image. The manager preallocates the image and shows allocation progress; if the filesystem does not support `posix_fallocate`, the manager writes zeros instead. Resizing to a nonzero size needs room for the replacement before the old image is removed.

All installed systems use the same swap image, one at a time. The core writes a fresh swap header at boot; the installer itself does not use the image. If the core cannot enable swap, boot fails with the swap error. To boot without it, set Swap size to `0`.

On startup after upgrading from per-install swap, the manager renames the largest legacy swap image into place if a shared image does not already exist and saves its size. It deletes the remaining per-install `swap.img` files and drops `storage.swap_gib` from the install configs. If startup was interrupted after the rename, the next startup keeps the shared image and finishes cleanup. Root images are not changed.

Install archives contain configuration, state, and the sparse root image, not swap. The manager discards any legacy per-install swap when importing an old archive; import and deletion do not change the shared image.

The global `swap_gib` setting is stored in `manager.yaml`. The API reports it in `GET /api/settings`; update it with `POST /api/settings/swap` and a JSON body such as `{"swap_gib": 4}`. As with other mutations, send `X-InnerOS: 1`.

## CPU cores

**Settings → Use all CPU cores → Save settings** lets Linux use all 16 CPU threads, including those the PS5 reserves for the system. Off uses only the 13 game cores and is the default for new and upgraded configurations. You can save this setting while Linux is running; it takes effect on the next launch, including installer boots.

The global setting is stored in `manager.yaml` as `cpus: game` or `cpus: all`. Read it with `GET /api/settings`, or include `cpus` with `bind` and `wait` in `POST /api/settings` and send `X-InnerOS: 1`. Omitting `cpus` on save leaves the CPU setting unchanged.
