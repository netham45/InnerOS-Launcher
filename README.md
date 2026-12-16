# InnerOS Launcher

![InnerOS Banner](https://i.imgur.com/dEPe7Hf.png)

---

## About InnerOS

[InnerOS](https://netham45.org/inneros.html) runs unmodified x86-64 Linux distributions and applications on PlayStation 5 without replacing GameOS. A modified Linux Kernel Library (LKL) provides Linux syscalls, process semantics, and memory management while GameOS handles scheduling and hardware access. Linux code executes directly on the console's x86-64 processor.

The PS5 configuration runs as a foreground game session, with a Linux desktop, graphics, audio, input, storage, and networking provided through the InnerOS components. FreeBSD is also supported as a development host. InnerOS releases are free; [Patreon](https://www.patreon.com/InnerOS) is an optional way to support development.


---

## About This Repo

**InnerOS-Launcher** is the installation and session manager for InnerOS on PS5. It installs the required runtime files, manages Linux installations and storage, and starts and stops Linux sessions from a web interface.

The launcher brings together release artifacts from [InnerOS-Kernel](https://github.com/netham45/InnerOS-Kernel), [InnerOS-Frontend](https://github.com/netham45/InnerOS-Frontend), and [InnerOS-Images](https://github.com/netham45/InnerOS-Images). Its manager handles configuration, provisioner sessions, Linux startup, logging, and the foreground compositor. The web interface lets users create, import, configure, launch, and manage Linux installations.

If the compositor exits without writing a session result, the manager log includes its process exit status when available and recovers recent, checksummed lines and fatal records from that compositor run's on-disk flight recorder.

---

## Technical Usage

### Build the manager on Linux

A local build needs a C toolchain and development libraries for `libyaml`, `json-c`, OpenSSL, `libarchive`, and zlib.

```sh
make
./build/host/inneros-manager --root /tmp/inneros-dev
```

The manager serves its local web interface on port **9640** by default. The host platform backend is used for development and testing; it does not run PS5 kernel components.

### Package a PS5 release

The release bundle uses exact component versions from [`deps/pins.json`](deps/pins.json). The packaging script downloads and verifies the corresponding release artifacts, builds the manager, and creates the installable launcher ELF.

Packaging runs in a rootless Podman image based on Ubuntu 26.04 LTS. The
image installs packages from the standard Ubuntu mirrors and LLVM 23 from
the signed apt.llvm.org repository. The base digest is in
[`configs/env.lock.json`](configs/env.lock.json); the image records the
installed package versions in `/etc/inneros-launcher-packages.txt`.

The runner prefetches the sources locked in [`configs/deps.lock`](configs/deps.lock)
and uses the `deps-cache` pre-release first for the SDK and LLVM key as well.
All archive hashes are checked against the pins, including restored caches;
only a missing mirror asset falls back to upstream. To rotate a pin, upload
the new versioned asset and update `SHA256SUMS` without removing older assets.

The launcher, embedded manager and close helper, and their PS5 C dependencies are built with `-O2 -DNDEBUG` and no `-g`. Host test builds keep debug information and assertions enabled by default.

```sh
bash package/build.sh --tag v0.1.0
```

Output is written under `build/package/`, including `inneros-launcher.elf` and `bundle-contents.json`. On a version tag, [GitHub Actions](.github/workflows/release.yml) runs the same packaging process and publishes the release.

GitHub CI shares the verified Ubuntu/LLVM build image and the installed PS5
cross-libraries in `ghcr.io/netham45/inneros-launcher-ci-cache`. Every run still
builds the manager and bundles the selected inputs. Downloaded components,
generated bundle tables, and final Launcher files are not cached.

The bundle contains the kernel core, its production module loader and firmware discovery payload, the compositor and runtime libraries, the Linux provisioner, and the manager. The runtime files are installed under `/data/inneros` on the PS5. `bundle-contents.json` records SHA-256 for every component; startup verifies the embedded and installed bytes against each digest, atomically replacing stale files even when their sizes match. The bundle and manager startup network logs report build tags and each staged file's SHA-256 and path. The compositor loads libraries only from `/data/inneros/native/lib`.

### Run tests

```sh
make test-b7     # HTTP/WebSocket and log tests
make test-b8     # Session lifecycle tests
make test-b11    # Installation workflow tests
make test-b12    # Bundle extraction tests
make test-prealloc  # prealloc probe harness (host emulation)
```

Some tests use paths configured by `KERNEL` or `IMAGES` in the Makefile. See [`manager/tests/`](manager/tests/) for the test fixtures and [`package/test.py`](package/test.py) for packaging checks.

### BFS preallocation probe payload

`bin/prealloc-probe.elf` (installed under `/data/inneros/bin`) is a PS5-only console probe for BFS preallocation timing, built from `probes/prealloc_probe.c` by CI together with the manager (`make ps5-manager`, SDK build via `package/build.sh`). It is bundled but never started by the launcher or the manager; you run it yourself.

The PS5 payload loader starts an ELF with no arguments, so first write the probe's command line, one line, to `/data/inneros/probe/prealloc.args` (create the folder if needed), for example one of:

```
/user/pp-test priv
/user/pp-test fill -w 2 -g 8 -m hole
```

The form is `DIR command [options]` with commands `priv`, `matrix`, `scale`, `extent`, `fill`, `verify` and `clean`; the options are listed at the top of `probes/prealloc_probe.c` (`DIR` must be on /user to measure BFS; it creates `pp-*.img` files there and `clean` removes them). Then start it through the payload loader on TCP 9021, the same loader the manager uses for `close.elf` and `discover.elf`. Either send the file itself, or ask the loader to run the installed copy by sending its `file://` line (the manager's own launches use this form with `?pipe=0`, which discards the output; leave that off to read the output on the connection):

```sh
nc PS5_IP 9021 < prealloc-probe.elf
printf 'file:///data/inneros/bin/prealloc-probe.elf\n' | nc PS5_IP 9021
```

With no args file the payload prints its usage and exits without touching any disk. Rewrite the args file for each run. `make test-prealloc` smoke-tests the harness on a Linux host with the probe's `-E` emulation.

### Session startup

When an installation is launched, the manager prepares the session configuration, starts or reuses the production loader, initializes the Linux core, and launches the frontend compositor with the selected root filesystem and memory settings. Session shutdown returns control to GameOS and releases the foreground environment.
The manager refuses a new session while a compositor is still running, even after the manager restarts; it checks the PS5 process list before requesting loader re-initialization.

If the PS5 loader reports that it has no verified table for the running firmware (status 71), the manager runs `discover.elf`, waits up to two minutes for it to exit, and retries the loader once if discovery finished successfully. Proof that discovery ran comes from `/data/inneros/core/fw/last-run.json`, which `discover.elf` rewrites at the end of every run. Normal boots skip discovery. If the table is still unavailable, the PC log collector or manager log relay shows the exit code, state, error, and report from the last discovery run. Loader statuses 72–74 mean the table exists but the loader could not use it; reboot the PS5 and try again.

If an update replaces the loader while the previous copy is still running, reboot the PS5 before starting another Linux session.

On PS5, the foreground profile is used to launch InnerOS. If the console has no valid foreground profile, the launcher uses the only signed-in profile if there is exactly one. If the manager asks you to select a PS5 profile, select one in GameOS and retry the launch.

For OSTree installations (including Bazzite), each start follows the default bootloader entry in `/boot/loader/entries`, rather than the deployment recorded at installation. Updates and rollbacks made with `rpm-ostree` take effect on the next start; `/etc` follows the selected deployment and `/var` remains shared by its stateroot. The kernel runtime writes `/run/ostree-booted` so OSTree tools can identify the running deployment.

---

## Credits

Uses components and build artifacts from the other InnerOS repositories, as well as the PS5 homebrew loader libraries credited in the source.

License: **GPL-3.0-or-later**. See [LICENSE](LICENSE) and the source headers.

