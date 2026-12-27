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

Every release has two launchers of the same pins:

| File | |
|---|---|
| `inneros-launcher.elf` | records profiling data |
| `inneros-launcher-release.elf` | the same without any profiling, nothing measured and nothing slowed down by it |

`bash package/build.sh --profile release --out build/package-release` makes the second one. It takes the `release-` files of the pinned kernel and frontend releases; the loader, `usbipd` and the installer are the same in both. [What a profile leaves out](https://github.com/netham45/InnerOS-Kernel/blob/master/docs/BUILD_PROFILES.md).

Output is written under `build/package/`, including `inneros-launcher.elf` and `bundle-contents.json`. On a version tag, [GitHub Actions](.github/workflows/release.yml) runs the same packaging process and publishes the release.

The release is published only if the tag's message is a passing release-check result for exactly the kernel, frontend and launcher commits that were packaged in both launchers ([`package/release_check.py`](package/release_check.py)). Commit the pins, run the check for that commit, then tag it with the result:

```sh
# in the InnerOS-Kernel checkout
testbed/desktop/check.py --core REV --frontend REV --launcher REV --result release-check.json
# in this repository
git tag -a v0.1.0 -F release-check.json
```

A test build is published although the check does not allow a release: its tag's message is the line `Test build`, what you want to say about it, the line `Release check result:` and the result as the check wrote it. The pre-release is named a test build, and its notes list every failed check and every commit that differs from the checked one.

For a trial build that publishes nothing, run the [Package workflow](.github/workflows/package.yml) by hand or `package/build.sh` locally.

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
make test-usb    # USB device rules, API and helper supervision
```

Some tests use paths configured by `KERNEL` or `IMAGES` in the Makefile. See [`manager/tests/`](manager/tests/) for the test fixtures and [`package/test.py`](package/test.py) for packaging checks.

### Session startup

When an installation is launched, the manager prepares the session configuration, starts or reuses the production loader, initializes the Linux core, and launches the frontend compositor with the selected root filesystem and memory settings. Session shutdown returns control to GameOS and releases the foreground environment.
The manager refuses a new session while a compositor is still running, even after the manager restarts; it checks the PS5 process list before requesting loader re-initialization.

If the PS5 loader reports that it has no verified table for the running firmware (status 71), the manager runs `discover.elf`, waits up to two minutes for it to exit, and retries the loader once if discovery finished successfully. Proof that discovery ran comes from `/data/inneros/core/fw/last-run.json`, which `discover.elf` rewrites at the end of every run. Normal boots skip discovery. If the table is still unavailable, the PC log collector or manager log relay shows the exit code, state, error, and report from the last discovery run.

If the previous Linux session is still stopping when a new one is launched, the loader waits for it and checks again; the launch page shows "Waiting for the previous Linux session to finish stopping". If it never stops, the loader leaves it where it is and starts the new session in new memory, which keeps about 65 MiB of kernel memory occupied.

A loader that fails, or that an update has replaced, is ended and a new one takes over; a failed launch step is tried twice. What still fails is shown in plain words with what to do and the loader's status number, and the manager log records `Loader step N returned status S`. The log also has the state of a session that was left behind (`old-core-…` lines).

On PS5, the foreground profile is used to launch InnerOS. If the console has no valid foreground profile, the launcher uses the only signed-in profile if there is exactly one. If the manager asks you to select a PS5 profile, select one in GameOS and retry the launch.

For OSTree installations (including Bazzite), each start follows the default bootloader entry in `/boot/loader/entries`, rather than the deployment recorded at installation. Updates and rollbacks made with `rpm-ostree` take effect on the next start; `/etc` follows the selected deployment and `/var` remains shared by its stateroot. The kernel runtime writes `/run/ostree-booted` so OSTree tools can identify the running deployment.

---

## Credits

Uses components and build artifacts from the other InnerOS repositories, as well as the PS5 homebrew loader libraries credited in the source.

License: **GPL-3.0-or-later**. See [LICENSE](LICENSE) and the source headers.

