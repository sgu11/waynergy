# waynergy-custom

Package `waynergy-custom 0.0.17-10` builds the root C source from
[sgu11/waynergy](https://github.com/sgu11/waynergy). `PKGBUILD` pins the full
source commit and its archive SHA-256. No behavior patches or nested source
checkout are required.

This release limits RFCOMM clipboard sharing to 1,024 bytes of UTF-8 plain
text in either direction. On network connections, Waynergy exchanges Wayland
PNG and Deskflow DIB clipboard images and prefers PNG in mixed offers on
compositors with ext-data-control-v1. Waynergy accepts 512 KiB Deskflow chunks
and honors transfer limits. It preserves wheel magnitude and coalesces
consecutive absolute pointer positions received together. For isolated
clipboard and input verification, see [the client README](../../../README.md).

## Build and verify

Install the dependencies listed in `PKGBUILD`, then run from this directory:

```sh
makepkg --cleanbuild --force
```

`makepkg` verifies the archive checksum, compiles the client, runs `check()`,
and creates the package. The verification scripts and C fixtures are included
in `source` with checksums, so `makepkg --source` produces a self-contained recipe. `check()` runs both verification helpers against the
actual prepared source. To repeat only those checks:

```sh
bash ./verify-fork.sh
bash ./verify-debounce.sh
```

`src/waynergy` points to the unpacked pinned source. An explicit source directory
can also be passed to either helper after its Meson build has generated headers.

The checks cover protocol 1.6 fallback and the 1.8 cap after reconnect, three
hello names, clipboard deferral, key events, secure-input/layout notifications,
CSEC callbacks and real command-child reaping, timeout boundaries, positive-PID
cleanup, display geometry and output removal, and wheel debounce regressions.
They invoke the upstream OS/configuration tests directly to propagate failures.
Native compositor lock and live Deskflow acceptance require a separate deployment
check; see [lock-sync.md](../../docs/lock-sync.md).

## Move an existing installation to waynergy-custom

The package name is separate from the AUR `waynergy` package, so AUR updates
for that name do not replace the fork. The package provides `waynergy` and
uses the same executables, configuration and systemd user service.

After building, install the regular package with `sudo pacman -U ./waynergy-custom-0.0.17-10-x86_64.pkg.tar.zst`.
If Pacman reports a conflict with an installed `waynergy` or `waynergy-git`,
accept its removal in the same transaction. The Omarchy installer
(`--packages`) uses the same package transaction. Then run
`systemctl --user try-restart waynergy.service` to apply the new binary if
Waynergy was running.

## Update the source

1. Commit and push reviewed root source changes to GitHub.
2. Set `_commit` in `PKGBUILD` to that full commit ID and increment `pkgrel`.
3. Download its archive from `sgu11/waynergy` and update `sha256sums`.
4. Run `makepkg --cleanbuild --force` and compare the prepared C source with the intended commit.
5. Commit the recipe and documentation update after the source commit.

Keep the source commit reachable when merging a PR. Use a merge commit, or
update the pin and checksum to the resulting commit after a squash/rebase.
Do not point the recipe at a moving branch or add behavior patches alongside it.

The former release-archive patches and wheel-only package are available in Git
history before this migration.

For the real client handshake check, run from the repository root in an active
Wayland session with Python 3 available:

```sh
python3 test/protocol-handshake.py build/waynergy
```

This starts isolated clients against loopback servers, checks protocol 1.6–1.8
negotiation, rejection of unsupported versions, and reconnect after an
idle timeout. It also checks screen command completion and fatal exit
policies without sending input or lock events.
